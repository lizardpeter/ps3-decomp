"""NP tickets, as VSH reads them (0x230dec, and the field table at 0x684558).

A ticket is a version, then a section with two parts: 0x3000 with the fields, and 0x3002 with the issuer's signature.
VSH only reads tickets and passes them on, so the signature is this service's own HMAC."""

from __future__ import annotations

import hashlib
import hmac
import os
import struct
import time

EMPTY, INTEGER, WIDE, TEXT, TIME, BINARY = 0, 1, 2, 4, 7, 8
BODY, FOOTER, ENTITLEMENTS, BIRTH, COOKIE = 0x3000, 0x3002, 0x3010, 0x3011, 0x3012
LIFETIME = 3600


def field(kind: int, data: bytes) -> bytes:
    return struct.pack(">HH", kind, len(data)) + data


def section(kind: int, data: bytes, version: tuple[int, int]) -> bytes:
    """Version 4 has 32-bit sizes for the whole ticket, the body and the entitlements (0x22f700)."""
    return struct.pack(">HI" if version >= (4, 0) else ">HH", kind, len(data)) + data


def build(account: dict, service_id: str, version: tuple[int, int], key: bytes, cookie: bytes = b"", now: float | None = None) -> bytes:
    issued = int((now or time.time()) * 1000)
    year, month, day = map(int, account["birth"].split("-"))
    today = time.gmtime(issued / 1000)
    age = max(0, today.tm_year - year - ((today.tm_mon, today.tm_mday) < (month, day)))
    fields = [
        field(BINARY, os.urandom(10).hex().encode()),            # 0: serial number
        field(INTEGER, struct.pack(">I", 0x100)),                 # 1: issuer
        field(TIME, struct.pack(">Q", issued)),                   # 2
        field(TIME, struct.pack(">Q", issued + LIFETIME * 1000)), # 3
        field(WIDE, struct.pack(">Q", account["account_id"])),    # 4
        field(TEXT, account["online_id"].encode().ljust(32, b"\0")),
        field(BINARY, account["region"].encode().ljust(2, b"\0") + struct.pack(">H", account["language"])),
        field(TEXT, b"a1\0\0"),                                   # 7: the domain
        field(BINARY, service_id.encode().ljust(24, b"\0")[:24]), # 8
    ]
    if version >= (3, 0):
        fields.append(field(BIRTH, struct.pack(">HBB", year, month, day)))
    fields.append(field(INTEGER, struct.pack(">I", age << 24)))   # 9: age and status, without restrictions
    if version >= (4, 0):
        fields.append(field(TIME, bytes(8)))                      # 10: only used with a bit of the status
        fields.append(section(ENTITLEMENTS, b"", version))
        if cookie:
            fields.append(field(COOKIE, cookie))
        fields.append(field(BINARY, bytes(8)))                    # 13
        fields.append(field(BINARY, bytes(64)))                   # 14: which console the account is tied to: none
    else:
        if cookie:
            fields.append(field(BINARY, cookie))
        fields += [field(EMPTY, b""), field(EMPTY, b"")]
    body = section(BODY, b"".join(fields), version)
    mark = field(BINARY, b"PS3D")
    body += field(FOOTER, mark + field(BINARY, hmac.new(key, body, hashlib.sha256).digest()))
    return struct.pack(">BBH", version[0] << 4 | 1, version[1], 0) + section(EMPTY, body, version)


def body_range(ticket: bytes) -> tuple[int, int]:
    """Where the body starts and ends."""
    form = ">HI" if ticket[0] >> 4 >= 4 else ">HH"
    head = struct.calcsize(form)
    kind, size = struct.unpack_from(form, ticket, 4 + head)
    if kind != BODY or 4 + 2 * head + size > len(ticket):
        raise ValueError("not a ticket")
    return 4 + 2 * head, 4 + 2 * head + size


def read(ticket: bytes) -> dict:
    """The fields that this service needs from a ticket that it issued."""
    (at, _), values = body_range(ticket), []
    for _ in range(9):
        kind, length = struct.unpack_from(">HH", ticket, at)
        values.append(ticket[at + 4:at + 4 + length])
        at += 4 + length
    return {"account_id": struct.unpack(">Q", values[4])[0], "online_id": values[5].rstrip(b"\0").decode(),
            "service_id": values[8].rstrip(b"\0").decode(), "expires": struct.unpack(">Q", values[3])[0] / 1000}


def genuine(ticket: bytes, key: bytes) -> bool:
    """VSH may append a section of its own, so the signature is looked up behind the body."""
    try:
        start, end = body_range(ticket)
    except (ValueError, IndexError, struct.error):
        return False
    head = 6 if ticket[0] >> 4 >= 4 else 4
    return hmac.compare_digest(hmac.new(key, ticket[start - head:end], hashlib.sha256).digest(), ticket[end + 16:end + 48])
