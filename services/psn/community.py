"""Profiles and avatars: the *.community.playstation.net hosts.

VSH builds these addresses in one table (0x220f94). A reply is a small document whose root has a `result`, "00" for
success."""

from __future__ import annotations

import base64
import binascii
import hashlib
import hmac
import logging
import struct
import xml.etree.ElementTree as ET
import zlib

import ticket

LOG = logging.getLogger("psn")
AVATARS = "http://static-resource.np.community.playstation.net/avatar/"


def jid(account: dict) -> str:
    return f"{account['online_id']}@a1.{account['region']}.np.playstation.net"


def document(root: ET.Element) -> bytes:
    return b'<?xml version="1.0" encoding="UTF-8"?>' + ET.tostring(root)


def failure(root: str, code: str) -> bytes:
    return document(ET.Element(root, result=code))


def signed(body: bytes, key: bytes) -> bytes:
    """The documents on static-resource start with an HMAC of the rest, filled up to 64 byte blocks (0x22c698)."""
    digest = hmac.new(key, body + bytes(-len(body) % 64), hashlib.sha1).hexdigest()
    return f"<!--Sce-Np-Signature: {digest}-->\n".encode() + body


def languages(account: dict) -> list[int]:
    return account.get("languages") or [account["language"]]


def profile(account: dict) -> bytes:
    """Read at 0x213360. All but the last have to be there; a language that isn't set is empty."""
    root = ET.Element("profile", result="00")
    ET.SubElement(root, "jid").text = jid(account)
    ET.SubElement(root, "onlinename", upd="0").text = account.get("name") or account["online_id"]
    ET.SubElement(root, "country").text = account["region"]
    spoken = [str(language) for language in languages(account)]
    for number in (1, 2, 3):
        ET.SubElement(root, f"language{number}").text = "".join(spoken[number - 1:number])
    ET.SubElement(root, "aboutme").text = account.get("about", "")
    chosen = account.get("avatar")      # one of profile.py's, or else the one that belongs to the online ID
    ET.SubElement(root, "avatarurl", id=str(chosen or 1)).text = f"{AVATARS}{f'l/{chosen}' if chosen else account['online_id']}.png"
    ET.SubElement(root, "plusicon").text = "0"
    ET.SubElement(root, "ptlp").text = "0"
    ET.SubElement(root, "ucbgp").text = account.get("color", "")
    return document(root)


def avatar(name: str, size: int = 240) -> bytes:
    """A picture of this project's own: a symmetric 5 x 5 pattern made from the name."""
    seed = zlib.crc32(name.lower().encode()) | zlib.crc32(name.lower().encode()[::-1]) << 32
    color = bytes(96 + (seed >> shift & 0x7f) for shift in (40, 47, 54))
    back, cell = bytes((28, 32, 44)), size // 6

    def lit(x: int, y: int) -> bool:
        row, column = (y - cell // 2) // cell, (x - cell // 2) // cell
        return 0 <= row < 5 and 0 <= column < 5 and bool(seed >> (row * 3 + min(column, 4 - column)) & 1)
    return png(size, size, (part for y in range(size) for x in range(size) for part in (color if lit(x, y) else back)))


def png(width: int, height: int, colors) -> bytes:
    """`colors`: red, green and blue of each pixel, from the top left."""
    pixels = bytes(colors)
    rows = b"".join(b"\0" + pixels[i:i + 3 * width] for i in range(0, len(pixels), 3 * width))

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def who(document_root: ET.Element, store, key: bytes, tag: str = "ticket") -> dict | None:
    """The account that a request's ticket belongs to."""
    try:
        data = base64.b64decode(document_root.findtext(tag, ""), validate=True)
        if not ticket.genuine(data, key):
            return None
        return store.by_online_id(ticket.read(data)["online_id"])
    except (binascii.Error, ValueError, struct.error, IndexError):
        return None


def answer(request, store, key: bytes) -> tuple[int, bytes, str] | None:
    """The status, body and type of the reply, or None when nothing here answers the address."""
    if request.path.startswith("/avatar/") and request.path.endswith(".png"):
        account = store.by_online_id(request.path[8:-4])
        return (200, avatar(account["online_id"]), "image/png") if account else None
    call = request.path.rpartition("/")[2]
    if call not in ("get_self_profile", "get_profile", "search_jid"):
        return None
    try:
        root = ET.fromstring(request.body)
    except ET.ParseError:
        return 400, b"", "text/plain"
    if call == "search_jid":  # an online ID that the user typed (0x214490); 1b is an ID that nobody has
        account = store.by_online_id(root.findtext("online-id") or "")
        found = ET.Element("searchjid", result="00" if account else "1b")
        if account:
            ET.SubElement(found, "jid").text = jid(account)
        return 200, document(found), "text/xml;charset=UTF-8"
    if call == "get_self_profile":
        account = who(root, store, key)
    else:
        account = store.by_online_id((root.findtext("jid") or "").partition("@")[0])
    return 200, profile(account) if account else failure("profile", "01"), "text/xml;charset=UTF-8"
