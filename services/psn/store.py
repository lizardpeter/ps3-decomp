"""PlayStation Store: a catalogue of this project's own, in which nothing can be bought.

The store's screens are in newstore_plugin.sprx (addresses below are in it). It asks two places:

- The pages of /nsx/sec. GLOBAL decides which store opens (0x25e40): with skin_version 3 the console installs and
  starts a separate store title, and with any other the module's own screens are used. A category without a page
  is shown as a list.
- The commerce calls, /native/store/<call>.action on native-ps3 (0xc3de0). The question is a form. The answer has a
  head of 4 bytes, the second of which is the result (0 for success, else error 0x80023100 + result, 0xb39f4), and
  then fields: type, length and content, both numbers with 16 bits (0xbe738). A type 1 field is a list and a type 2
  field one page of a longer list (0xbe898, 0xbea00)."""

from __future__ import annotations

import base64
import calendar
import functools
import json
import logging
import math
import re
import struct
import xml.etree.ElementTree as ET
import zlib
from pathlib import Path

LOG = logging.getLogger("psn")
PICTURES = "http://nsx.np.dl.playstation.net/nsx/store/"
ROOT = re.compile(r"PN\.P3\.\w\w-PN\.P3\.GAME\.\w\w(-BASE)?\Z")  # the games part of the store (0x2e0b8, 0x2e9ac)
GAMES = 1  # the parts are 1 games, 2 video and 3 comics
NO_ITEM, WRONG_PASSWORD, REFUSED, NO_FUNDS, WRONG_CODE = 0x04, 0x12, 0x13, 0x2d, 0x2f  # texts at 0xe2130
LEGAL = "This is the ps3-decomp project's own sample store. Nothing is sold here, and no payment is possible."

# Written to store.json in the state directory, when it isn't there yet.
CATALOGUE = [
    {"name": "Sample Games", "text": "Invented games, to show what a category looks like.", "items": [
        {"name": "Harbor Lights", "maker": "ps3-decomp", "released": "2026-12-01",
         "text": "Guide the evening ferries home before the fog closes in. An invented sample entry."},
        {"name": "Copper Orchard", "maker": "ps3-decomp", "released": "2026-11-12",
         "text": "Grow a garden of clockwork trees and keep it wound. An invented sample entry."},
        {"name": "Nine Small Planets", "maker": "ps3-decomp", "released": "2026-10-03", "price": 499,
         "text": "A puzzle about orbits that never quite line up. An invented sample entry, with a price that nobody can pay."},
    ]},
    {"name": "Sample Themes", "text": "Invented themes for the XMB.", "items": [
        {"name": "Quiet Rain", "maker": "ps3-decomp", "released": "2026-09-21", "text": "Soft greys and slow ripples. An invented sample entry."},
        {"name": "Paper Kites", "maker": "ps3-decomp", "released": "2026-08-15", "text": "Folded colors on a pale sky. An invented sample entry."},
    ]},
    {"name": "About This Store", "text": LEGAL + " Put your own entries in store.json, next to the service's accounts.", "items": []},
]


# The catalogue

def mark(name: str) -> int:
    return zlib.crc32(name.encode())


def catalogue(state: Path) -> list[dict]:
    path = state / "store.json"
    try:
        if not path.exists():
            path.write_text(json.dumps(CATALOGUE, indent=2) + "\n")
        found = json.loads(path.read_text())
    except (OSError, ValueError) as error:
        LOG.info("store.json cannot be used: %s", error)
        found = CATALOGUE
    result = []
    for category in found if isinstance(found, list) else []:
        if isinstance(category, dict) and isinstance(category.get("name"), str):
            items = category.get("items")
            items = [i for i in items if isinstance(i, dict) and isinstance(i.get("name"), str)] if isinstance(items, list) else []
            # 0xab678 finds the product of a SKU by the third "-", so the IDs have to look like the usual ones.
            result.append({**category, "id": f"LOCAL-{mark(category['name']):08X}",
                           "items": [{**i, "id": f"LC0001-LOCL00001_00-{mark(i['name']):016X}"} for i in items]})
    return result


# The fields

def field(kind: int, content: bytes) -> bytes:
    if len(content) > 0xffff:
        raise ValueError("a field is too long")
    return struct.pack(">HH", kind, len(content)) + content


def text(kind: int, value: object, limit: int = 200) -> bytes:
    """The console uses texts in place, so each ends with a zero."""
    return field(kind, str(value).encode()[:limit].decode(errors="ignore").encode() + b"\0")


def fixed(value: str, size: int) -> bytes:
    return value.encode()[:size - 1].ljust(size, b"\0")


def number(kind: int, value: int) -> bytes:
    return field(kind, struct.pack(">I", value))


def several(kind: int, entries: list[bytes]) -> bytes:
    return field(1, struct.pack(">HH", kind, len(entries)) + b"".join(field(kind, e) for e in entries))


def page(kind: int, entries: list[bytes], start: int = 0, total: int = 0) -> bytes:
    return field(2, struct.pack(">HHHH", kind, len(entries), start, total) + b"".join(field(kind, e) for e in entries))


def success(*fields: bytes) -> bytes:
    return bytes(4) + b"".join(fields)


def released(item: dict) -> bytes:
    """Milliseconds since 1970, or 0 for none (0xb9a3c)."""
    found = re.fullmatch(r"(\d{4})-(\d\d)-(\d\d)", str(item.get("released", "")))
    if not found:
        return bytes(8)
    year, month, day = map(int, found.groups())
    try:
        return struct.pack(">Q", max(0, calendar.timegm((year, month, day, 0, 0, 0))) * 1000)
    except (ValueError, OverflowError):
        return bytes(8)


def rich(item: dict) -> str:
    """Descriptions are shown as rich text."""
    return str(item.get("text", "")).replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace("\n", "<br>")


NO_RATING = field(0x18, bytes(0x11) + text(0x10, "") + several(0x17, []))  # 0xb57b8: no age rating


def picture_address(name: str) -> str:
    return f"{PICTURES}{mark(name):08x}.png"


def category_entry(category: dict) -> bytes:
    """0xbc974"""
    return struct.pack(">I", 1) + field(0x1a, fixed(category["id"], 0x39) + released(category) + text(6, category["name"])
                                        + text(0xb, rich(category), 1000) + text(0x10, picture_address(category["name"])) + text(4, "") + NO_RATING)


def sku(item: dict, detail: bool) -> bytes:
    """0xba8dc. It is not marked as something that can be bought, was bought, or can be downloaded."""
    price = item.get("price", 0)
    price = min(max(price, 0), 99999999) if isinstance(price, int) else 0
    content = bytearray(0xa1)
    content[:0x39] = fixed(item["id"] + "-E001", 0x39)
    struct.pack_into(">I", content, 0x55, price)
    content[0x6d:0x75] = released(item)
    return bytes(content) + text(8, "") + (text(0x38, "") if detail else b"")


def product(item: dict, detail: bool) -> bytes:
    """0xbbe80: a short form for lists, with its only SKU, and a longer one for the product's own page."""
    content = (fixed(item["id"], 0x31) + struct.pack(">I", 1) + released(item) + bytes(12) + struct.pack(">II", 0, 0)
               + text(7, item["name"]) + text(0xc, rich(item), 2000) + text(0x10, picture_address(item["name"]))
               + text(4, item.get("maker", "")))
    if detail:
        content += text(0xd, LEGAL) + several(0x1d, [sku(item, True)])
    else:
        content += field(0x1c, sku(item, False))
    return struct.pack(">I", GAMES) + field(0x22 if detail else 0x21, content + NO_RATING)


# The calls

EMPTY_CART = number(0x2d, 0) + number(0x15, 0) + field(0x2f, bytes(12) + several(0x2e, [])) + field(0x2c, bytes(12))


def failure(code: int) -> bytes:
    """The console looks at the cart again after some errors (0x6b004)."""
    return bytes((0, code, 0, 0)) + EMPTY_CART


def session(account: dict) -> bytes:
    """What 0x6d0e4 needs before the store opens."""
    region = account["region"].lower()
    who = (struct.pack(">Q", account["account_id"]) + fixed(account["online_id"], 0x11) + fixed(region, 3) + fixed("en", 6)
           + struct.pack(">IIIQH", 18, 0, 0, 0, 0) + text(0x5d, ""))
    # Its state: a master account (1) in order (1), and not a subscriber (0x2f0d0).
    state = struct.pack(">15I", 1, 1, *[0] * 13)
    # The wallet: currency, sign, decimals, balance (0xb7e24, 0x2df18).
    wallet = (b"USD\0" + b"$\0\0\0" + struct.pack(">HIIIII", 2, 0, 0, 1, 0, 0) + several(0x15, []) + text(0x7d, ",") + text(0x7e, "."))
    return success(several(0x16, [wallet]), field(0x5e, who), number(0x57, 0), field(0x5f, state))


def countries(store) -> bytes:
    """Where there is a store (0x26bd8): the countries of this service's accounts, with games only. Account Management
    asks too, and takes the languages from it (0xd9208 in regcam_plugin)."""
    languages = several(0x5c, [text(0x5c, "en")[4:]])
    regions = sorted({item["region"].lower() for item in store.items.values()} | {"us"})
    return success(several(0x5b, [fixed(r, 3) + struct.pack(">II", 0, 1) + languages + several(0x9b, []) for r in regions]))


def cut(entries: list[bytes], form: dict[str, str], kind: int) -> bytes:
    """The part of a list that was asked for, as far as it fits: the console's buffer has 64 KB (0x29e5c)."""
    def value(name: str) -> int:
        return int(form[name]) if re.fullmatch(r"\d{1,5}", form.get(name, "")) else 0
    start, part, size = value("startPosition"), [], 0
    for entry in entries[start:start + value("maxCountOfResults")]:
        size += len(entry) + 4
        if size > 50000:
            break
        part.append(entry)
    return success(page(kind, part, start, len(entries)))


def search(state: Path, form: dict[str, str]) -> list[dict]:
    words = form.get("queryValue", "").lower().split()
    items = {i["id"]: i for c in catalogue(state) for i in c["items"]}
    return [i for i in items.values() if words and all(w in f"{i['name']} {i.get('text', '')}".lower() for w in words)]


def call(name: str, form: dict[str, str], store) -> bytes:
    state = store.path.parent
    categories = catalogue(state)
    items = {i["id"]: i for c in categories for i in c["items"]}
    if name == "getCountries":
        return countries(store)
    if name == "crSess":
        account = store.check(form.get("username", ""), form.get("password", ""))
        LOG.info("store session for %s: %s", form.get("username"), "accepted" if account else "refused")
        return session(account) if account else failure(WRONG_PASSWORD)
    if name in ("delSess", "eventLog"):
        return success()
    if name == "getCat":
        wanted = form.get("categoryId", "")
        if ROOT.match(wanted):
            return cut([category_entry(c) for c in categories], form, 0x2a)
        for category in categories:
            if category["id"] == wanted:
                return cut([struct.pack(">I", 2) + field(0x28, product(i, False)) for i in category["items"]], form, 0x2a)
        return failure(NO_ITEM)
    if name == "getProd":
        item = items.get("-".join(form.get("productId", "").split("-")[:3]))
        return success(field(0x29, product(item, True))) if item else failure(NO_ITEM)
    if name == "srchProd":
        return cut([product(i, False) for i in search(state, form)], form, 0x28)
    if name in ("getCart", "clearCart", "remCart"):
        return success(EMPTY_CART)
    if name in ("getDrm", "getProdIds", "getProdList", "recomProds"):  # nothing was bought, and nothing is recommended
        return success(several(0x38, []), several(0x28, []), page(0x28, []), page(0x2b, []))
    if name.startswith("vchr"):
        return failure(WRONG_CODE)
    # There is no buying and no money here: neither the cart nor cards, funds and addresses.
    LOG.info("store call %s is refused", name)
    return failure(REFUSED if name in ("addCart", "purPrev", "purch") else NO_FUNDS)


# The pages

def document(number_: int, spaces: dict[int, str]) -> bytes:
    """The form of What's New, with data in base64."""
    root = ET.Element("nsx", {"anno": "", "lt-id": str(number_), "st-id": "1", "rev": "1", "ver": "1.0"})
    for space, data in spaces.items():
        entry = ET.SubElement(ET.SubElement(root, "spc", anno="", id=str(space)), "mtrl",
                              {"id": str(space), "from": "2006-11-11T00:00:00.000Z", "until": "2037-12-31T00:00:00.000Z"})
        ET.SubElement(entry, "lang").text = "all"
        ET.SubElement(entry, "cntry", agelmt="0").text = "all"
        ET.SubElement(entry, "data").text = base64.b64encode(data.encode()).decode()
    return b'<?xml version="1.0" encoding="UTF-8"?>' + ET.tostring(root)


def pages(path: str) -> bytes | None:
    if path.endswith("-GLOBAL.xml"):  # read at 0x25e40 and 0x71700; skin 2 is the module's default look
        off = {f"{part}_rating": "false" for part in ("game", "video", "comic")}
        return document(1, {0x8001: ET.tostring(ET.Element("cntryinfo", {"skin_version": "2", **off})).decode()})
    if path.endswith("-LEGALTEXT.xml"):  # 0x22238
        return document(151, {space: LEGAL for space in range(402, 407)})
    return None


@functools.lru_cache(64)
def picture(seed: int, size: int = 240) -> bytes:
    """Rings around a point, in two colors that belong to the entry."""
    def color(shift: float) -> list[float]:
        return [0.5 + 0.5 * math.cos(2 * math.pi * ((seed & 0xff) / 256 + shift + part / 3)) for part in range(3)]
    first, second = color(0), color(0.4)
    x0, y0, width = size * (seed >> 8 & 0xff) / 255, size * (seed >> 16 & 0xff) / 255, 14 + (seed >> 24) % 20
    shades = [bytes(int(40 + 190 * ((a * (r // 4 % (2 * width) < width) + b * (r // 4 % (2 * width) >= width)) * (1 - r / (12 * size))))
                    for a, b in zip(first, second)) for r in range(6 * size)]
    rows = bytearray()
    for y in range(size):
        rows.append(0)
        for x in range(size):
            rows += shades[int(4 * math.hypot(x - x0, y - y0))]

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def answer(request, store) -> tuple[int, bytes, str] | None:
    if found := re.fullmatch(r"/native/(\w+)/(\w+)\.action", request.path):
        # Only the store's own calls: accounts are made with accounts.py.
        body = call(found[2], request.form(), store) if found[1] == "store" or found[2] == "getCountries" else failure(REFUSED)
        return 200, body, "application/octet-stream"
    if found := re.fullmatch(r"/nsx/store/([0-9a-f]{8})\.png", request.path):
        return 200, picture(int(found[1], 16)), "image/png"
    if request.path.startswith("/nsx/sec/"):
        if request.path == "/nsx/sec/R9MD3C3K":  # what was looked at (0x6e1c4); it is not kept
            return 200, b"", "text/plain"
        body = pages(request.path)
        return (200, body, "text/xml") if body else None
    return None
