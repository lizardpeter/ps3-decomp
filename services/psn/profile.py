"""Changing a profile: avatars, the online name, languages, the comment, the color, and who may send messages. Also
the sign-in of Account Management, and the reports that a console sends by itself.

Account Management is regcam_plugin.sprx (its addresses are relative to the module), which calls VSH's profile client.
In system software 4.93 its pages for the sign-in ID, password, name, address and new accounts only show a QR code
(0x15484 and 0x565d4 there), so there is nothing to answer for those."""

from __future__ import annotations

import colorsys
import functools
import logging
import math
import re
import struct
import xml.etree.ElementTree as ET

import community
import feeds
from community import document, failure, who

LOG = logging.getLogger("psn")
XML = "text/xml;charset=UTF-8"

# Avatars. An ID is 100 * category + number.
CATEGORIES = {1: "Patterns", 2: "Planets", 3: "Waves", 4: "Rings"}
EACH = 16
SIZES = {"l": 240, "m": 128, "s": 64}


def exists(avatar: int) -> bool:
    return avatar // 100 in CATEGORIES and 1 <= avatar % 100 <= EACH


def address(avatar: int, size: str) -> str:
    return f"{community.AVATARS}{size}/{avatar}.png"


@functools.lru_cache(256)
def picture(avatar: int, size: int) -> bytes:
    kind, number = divmod(avatar, 100)
    if kind == 1:
        return community.avatar(f"pattern {number}", size)
    hue = number / EACH
    dark, mid, light = ([int(255 * part) for part in colorsys.hsv_to_rgb(hue + shift, strength, value)]
                        for shift, strength, value in ((0, 0.6, 0.22), (0.04, 0.7, 0.62), (0.1, 0.4, 0.95)))

    def color(x: float, y: float) -> list[int]:     # both from -1 to 1
        far = math.hypot(x, y)
        if kind == 2:
            band = math.sin(9 * (y + 0.12 * math.sin(4 * x + number)) + number)
            return dark if far > 0.78 else light if band > 0.45 else mid
        if kind == 3:
            crest = 0.25 * math.sin(3.2 * x + number)
            return light if y > crest + 0.45 else mid if y > crest - 0.05 else dark
        return (dark, mid, light)[int(far * (3 + number % 4)) % 3]

    steps = [2 * i / size - 1 for i in range(size)]
    return community.png(size, size, (part for y in steps for x in steps for part in color(x, y)))


def number(root: ET.Element, tag: str, default: int) -> int:
    value = root.findtext(tag) or ""
    return int(value) if re.fullmatch(r"\d{1,9}", value) else default


def categories(root: ET.Element) -> ET.Element:
    """Read at 0x212b58, which refuses more entries than it asked for."""
    out = ET.Element("profile", result="00")
    ET.SubElement(out, "categories").text = str(len(CATEGORIES))
    listed, start = ET.SubElement(out, "list"), max(1, number(root, "start", 1))
    for ident, name in list(CATEGORIES.items())[start - 1:start - 1 + number(root, "max", len(CATEGORIES))]:
        ET.SubElement(listed, "category", id=str(ident), avatars=str(EACH)).text = name
    return out


def avatars(root: ET.Element) -> ET.Element:
    """Read at 0x2125b0. The request is made at 0x215ce4."""
    wanted = root.find("avatar")
    attributes = wanted.attrib if wanted is not None else {}
    category, size = attributes.get("category", ""), attributes.get("size", "l")
    known = category.isdecimal() and int(category) in CATEGORIES
    idents = [100 * int(category) + i for i in range(1, EACH + 1)] if known else []
    out = ET.Element("profile", result="00")
    ET.SubElement(out, "avatars").text = str(len(idents))
    listed, start = ET.SubElement(out, "list"), max(1, number(root, "start", 1))
    for ident in idents[start - 1:start - 1 + number(root, "max", EACH)]:
        ET.SubElement(listed, "avatarurl", id=str(ident)).text = address(ident, size if size in SIZES else "l")
    return out


def change(root: ET.Element, account: dict, store) -> str | None:
    """What update_self_profile holds (0x215854): only what the user changed. Returns the code of a mistake."""
    values: dict = {}
    if (name := root.findtext("onlinename")) is not None:
        if not name.strip() or len(name.encode()) > 48:
            return "1f"
        values["name"] = name
    if root.find("aboutme") is not None:
        values["about"] = root.findtext("aboutme") or ""
        if len(values["about"].encode()) > 63:
            return "21"
    if root.find("language1") is not None or root.find("language2") is not None:
        old = [*community.languages(account), None, None][:3]
        spoken = [number(root, f"language{i}", -1) if root.find(f"language{i}") is not None else old[i - 1] for i in (1, 2, 3)]
        values["languages"] = [language for language in spoken if language is not None and 0 <= language < 64]
    if color := root.findtext("ucbgp"):
        if not re.fullmatch(r"[0-9a-fA-F]{16}", color):
            return "01"
        values["color"] = color.lower()
    chosen = root.find("avatar")
    if chosen is not None and (ident := chosen.get("id")):
        if ident.isdecimal() and exists(int(ident)):
            values["avatar"] = int(ident)
        elif ident != "1":      # the one that belongs to the online ID
            return "01"
    store.change(account["online_id"], **values)
    return None


def message_settings(root: ET.Element, account: dict, store) -> ET.Element:
    """Who may send friend requests (type 11) and messages (type 10): 99 anybody, 20 or 10 friends of friends or
    friends, 1 nobody (0x62b80 in regcam_plugin). A question has settings without a value, and wants as many back."""
    kept = dict(account.get("message_settings", {}))
    out = ET.Element("message-setting", result="00")
    asked = [s for s in root.findall("setting") if re.fullmatch(r"\d{1,4}", s.get("type", ""))]
    for setting in asked:
        if re.fullmatch(r"\d{1,4}", setting.text or ""):
            kept[setting.get("type")] = int(setting.text)
        ET.SubElement(out, "setting", type=setting.get("type")).text = str(kept.get(setting.get("type"), 99))
    if kept != account.get("message_settings", {}):
        store.change(account["online_id"], message_settings=kept)
    return out


# The `native` calls of Account Management. A reply is four bytes, the second of them the code of a mistake
# (0xddce0), and then parts with a type, a length and content (0xddf38).

def part(kind: int, content: bytes) -> bytes:
    return struct.pack(">HH", kind, len(content)) + content


def several(kind: int, parts: list[bytes]) -> bytes:
    return part(1, struct.pack(">HH", kind, len(parts)) + b"".join(parts))     # 0xde098


def words(*values: str) -> bytes:
    return b"".join(value.encode() + b"\0" for value in values)


def account_data(account: dict) -> bytes:
    """Read at 0x6b1e0: the account, its settings and its wallet. The settings say that it has no Store, no sub
    accounts and nothing to pay with, so Account Management leaves those pages out."""
    who_ = struct.pack(">Q17s3s6sIIIQH", account["account_id"], account["online_id"].encode(), account["region"].encode(), b"en",
                       1, 0, 0, 0, 0) + part(0x5d, words(account["login"]))        # 1: not a sub account; 0xdd9ac
    wallet = (struct.pack(">4s4sHIIIII", b"USD", b"$", 2, 0, 0, 0, 0, 0) + several(0x15, [])
              + part(0x7d, words(".")) + part(0x7e, words(",")))                   # 0xda04c
    return several(0x16, [part(0x16, wallet)]) + part(0x5e, who_) + part(0x5f, bytes(60))


SERVICES, GAMES, VIDEOS = 0x71, 1, 2
managed: dict[str, str] = {}     # the online ID that Account Management is open for


def native(call: str, form: dict[str, str], store) -> bytes | None:
    if call == "authenticate":
        account = store.check(form.get("username", ""), form.get("password", ""))
        if account:
            managed["online_id"] = account["online_id"]
        LOG.info("account management for %s: %s", form.get("username"), "accepted" if account else "refused")
        return bytes(4) + account_data(account) if account else bytes((0, 0x14, 0, 0))
    if call == "delSess":
        managed.clear()
        return bytes(4)
    account = store.by_online_id(managed.get("online_id", ""))
    if not account:
        return None
    if call == "getOptIn":      # mail from the network, and from its partners (0xd8b18)
        return bytes(4) + part(0x68, struct.pack(">II", *account.get("mail_from", (0, 0))))
    if call == "setOptIn":
        store.change(account["online_id"], mail_from=[int(form.get(flag, "").lower() in ("true", "1", "yes"))
                                                      for flag in ("scexOptinFlag", "affiliatesOptinFlag")])
        return bytes(4)
    if call == "getWalOpt":     # adding money to the wallet by itself: off (0xd89f0)
        return bytes(4) + part(0x69, bytes(8))
    if call == "getCnslAct":
        # How many consoles are activated for each kind of content, and whether this one is (0xd83dc). None are:
        # there is nothing to buy here that would need it.
        return bytes(4) + several(0x74, [part(0x74, struct.pack(">IIIII", kind, 0, 0, 0, 0)) for kind in (GAMES, VIDEOS)])
    if call == "getTranHist":   # the periods that have purchases (0xdc860)
        return bytes(4) + several(0x6b, [])
    if call == "getSrvs":       # services that renew themselves (0xdd350)
        return bytes(4) + part(2, struct.pack(">HHHH", SERVICES, 0, 0, 0))
    return None


def xml(root: ET.Element) -> tuple[int, bytes, str]:
    return 200, document(root), XML


def report(request) -> tuple[int, bytes, str] | None:
    """What a console sends or asks by itself."""
    call = request.path.rpartition("/")[2]
    if call in ("update_ptl", "update_ci", "update_mi"):
        # How long each game was played, and what is in the console. VSH forgets what it reported when the answer has
        # the right name (0x218118, 0x216a14, 0x217660), and sends it all again when there is none. Nothing is kept.
        return xml(ET.Element({"update_ptl": "userplaytime", "update_ci": "consoleinfo", "update_mi": "mediainfo"}[call], result="00"))
    if request.path == "/netstart/ps3" or request.host.startswith("nsx-e.") or request.host.startswith("xmb-e."):
        return 200, b"", "text/plain"       # counters: VSH does not look at the answer (0x24a0b4)
    if request.path == "/adproxy/getmanifest":
        return 200, feeds.feed("/NSXWSV-PN.P3.US-BILLBOARD0000001.xml", None), "text/xml"      # like the other feeds, and empty
    if re.fullmatch(r"/cdn/video/\w\w/g", request.path):
        # Is the video store open in this country? explore_plugin (0x212e50) looks at the status only. It is not.
        return 403, b"", "text/plain"
    return None


def answer(request, store, key: bytes) -> tuple[int, bytes, str] | None:
    if reply := report(request):
        return reply
    call = request.path.rpartition("/")[2]
    if found := re.fullmatch(r"/avatar/([lms])/(\d{3})\.png", request.path):
        return (200, picture(int(found[2]), SIZES[found[1]]), "image/png") if exists(int(found[2])) else None
    if request.host.startswith("native") and request.path.startswith("/native/") and call.endswith(".action"):
        body = native(call.removesuffix(".action"), request.form(), store)
        return (200, body, "application/octet-stream") if body else None
    if request.method != "POST" or call not in CALLS:
        return None
    try:
        root = ET.fromstring(request.body)
    except ET.ParseError:
        return 400, b"", "text/plain"
    if call in ("get_avatar_category", "get_avatar_category_list"):
        return xml(categories(root))
    if call == "get_avatar_list":
        return xml(avatars(root))
    if call == "get_available_avatar_list":     # bought ones: there are none
        return xml(avatars(ET.Element("profile")))
    account = who(root, store, key, "avatarticket" if call == "update_self_avatar" else "ticket")
    if not account:
        return 200, failure(root.tag, "01"), XML
    if call.endswith("message_setting"):
        return xml(message_settings(root, account, store))
    if mistake := change(root, account, store):
        return 200, failure("profile", mistake), XML
    return 200, community.profile(store.by_online_id(account["online_id"])), XML


CALLS = ("get_avatar_category", "get_avatar_category_list", "get_avatar_list", "get_available_avatar_list", "update_self_profile",
         "update_self_avatar", "get_message_setting", "set_message_setting")
