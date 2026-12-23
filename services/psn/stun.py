"""STUN (RFC 3489): tells the console which address its packets come from."""

from __future__ import annotations

import asyncio
import logging
import socket
import struct

LOG = logging.getLogger("psn")
CONSOLE, SERVICE = "10.37.0.100", "10.37.0.2"


def address(kind: int, host: str, port: int) -> bytes:
    return struct.pack(">HHBBH", kind, 8, 0, 1, port) + socket.inet_aton(host)


class Stun(asyncio.DatagramProtocol):
    def __init__(self, port: int):
        self.port = port

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data: bytes, peer):
        if len(data) < 20 or struct.unpack_from(">H", data)[0] != 1:
            return
        # The virtual router does not translate addresses, so the console sees its own.
        body = address(1, CONSOLE, peer[1]) + address(4, SERVICE, self.port) + address(5, SERVICE, 3479)
        self.transport.sendto(struct.pack(">HH", 0x101, len(body)) + data[4:20] + body, peer)
        LOG.info("stun %d: binding request answered", self.port)
