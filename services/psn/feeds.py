"""What the XMB shows from the network: What's New and the columns of each category.

VSH's reader of these documents is at 0xb8980 in explore_category_psn.sprx. A `mtrl` is one entry. It is shown between
`from` and `until`, in the languages and countries that it names, and has one picture. An entry can have a target
(`p` a product, `c` a category, `u` an address), which this service leaves out: the Store and the browser are not
part of the build."""

from __future__ import annotations

import json
import logging
import math
import re
import struct
import xml.etree.ElementTree as ET
import zlib
from pathlib import Path

LOG = logging.getLogger("psn")
FEED = re.compile(r"/NSXWSV-(?:PN\.P3\.)?(?:(GAME|VIDEO)\.)?(\w\w)-(WHATSNEW|XMB_COLUMN_|BILLBOARD|XMB_TV_INSTALL)(\w*)\.xml\Z")
PICTURES = "http://nsx.np.dl.playstation.net/nsx/picture/"
SIZE = (320, 176)

# Used until the state directory has a news.json of the same form.
NEWS = [
    {"name": "Welcome to your own network", "text": "This console is signed in to the project's own service. Nothing leaves this computer."},
    {"name": "Friends", "text": "Add another account of this service as a friend, and see when it is online."},
    {"name": "Your news here", "text": "Put your own entries in news.json, next to the service's accounts."},
]


def entries(state: Path) -> list[dict]:
    try:
        found = json.loads((state / "news.json").read_text())
        return [e for e in found if isinstance(e, dict) and isinstance(e.get("name"), str)][:20]
    except FileNotFoundError:
        return NEWS
    except (OSError, ValueError, TypeError) as error:
        LOG.info("news.json cannot be used: %s", error)
        return NEWS


def feed(path: str, state: Path) -> bytes | None:
    found = FEED.search(path)
    if not found:
        return None
    root = ET.Element("nsx", {"anno": "max-age=3600", "min-sys-ver": "1", "rev": "1", "ver": "1.0", "lt-id": "131"})
    space = ET.SubElement(root, "spc", anno="", id="1", multi="o", rep="t")
    for number, entry in enumerate(entries(state) if found[3] == "WHATSNEW" else [], 1):
        item = ET.SubElement(space, "mtrl", {"anno": "", "from": "2006-11-11T00:00:00.000Z", "until": "2037-12-31T00:00:00.000Z",
                                             "id": str(1000 + number), "lastm": "2006-11-11T00:00:00.000Z"})
        ET.SubElement(item, "lang").text = "all"
        ET.SubElement(item, "cntry", agelmt="0").text = "all"
        ET.SubElement(item, "name").text = entry["name"][:39]
        ET.SubElement(item, "owner").text = "ps3-decomp"
        ET.SubElement(item, "desc").text = str(entry.get("text", ""))[:255]
        ET.SubElement(item, "url").text = f"{PICTURES}{number}.png"
    return b'<?xml version="1.0" encoding="UTF-8"?>' + ET.tostring(root)


def picture(number: int) -> bytes:
    """A wave in a color of its own for each entry."""
    width, height = SIZE
    base = [0.5 + 0.5 * math.cos(2 * math.pi * (number * 0.21 + part / 3)) for part in range(3)]
    rows = bytearray()
    crest = [[height * (0.35 + 0.2 * band) + 14 * math.sin(x / (38 + 9 * band) + number + band) for x in range(width)] for band in range(3)]
    for y in range(height):
        rows.append(0)
        for x in range(width):
            light = 0.28 + 0.3 * y / height + sum(0.14 for band in crest if y > band[x])
            rows += bytes(min(255, int(255 * light * (0.35 + 0.65 * part))) for part in base)

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def answer(request, state: Path) -> tuple[int, bytes, str] | None:
    if found := re.fullmatch(r"/nsx/picture/(\d{1,2})\.png", request.path):
        return 200, picture(int(found[1])), "image/png"
    body = feed(request.path, state)
    return (200, body, "text/xml") if body else None
