#!/usr/bin/env python3
"""The project's own PlayStation Network service.

VSH reaches it through the host's virtual network (src/vsh_net.cpp): every PlayStation name resolves to one address,
and a connection to a port there arrives here at that port + offset. The service answers what VSH's own client code
asks, and never contacts Sony.

Usage: server.py [--host 127.0.0.1] [--port-offset 20000] [--state work/psn] [--log psn.log] [--trace]
"""

from __future__ import annotations

import argparse
import asyncio
import logging
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import accounts  # noqa: E402
import chat  # noqa: E402
import messaging  # noqa: E402
import stun  # noqa: E402
import tls  # noqa: E402
import web  # noqa: E402

LOG = logging.getLogger("psn")


def secret(state: Path) -> bytes:
    """Signs the tickets, and is kept so that they stay valid when the service restarts."""
    path = state / "ticket.key"
    if not path.exists():
        path.write_bytes(os.urandom(32))
    return path.read_bytes()


async def serve(args):
    authority = tls.Authority(args.state)
    store = accounts.Accounts(args.state)
    key = secret(args.state)
    context = authority.server("auth.np.ac.playstation.net")
    loop = asyncio.get_running_loop()
    for port in (3478, 3479):
        await loop.create_datagram_endpoint(lambda port=port: stun.Stun(port), local_addr=(args.host, port + args.port_offset))
    site = web.Web(store, key, authority.document_key)
    hub = messaging.Hub(store, key)
    rooms = chat.Rooms(key, args.state)

    async def shared(reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        """The chat logs in at the web's port, with a packet that starts with 0x11."""
        try:
            first = await reader.read(1)
        except OSError:
            first = b""
        await (rooms if first == b"\x11" else site).connection(reader, writer, first)

    friends = authority.server("a1.us.np.communication.playstation.net")
    for port, handler, secure in ((80, site.connection, None), (443, shared, context), (5223, hub.connection, friends),
                                  (chat.PORT, rooms.connection, None)):
        await asyncio.start_server(handler, args.host, port + args.port_offset, ssl=secure)
    LOG.info("listening on %s, ports + %d, %d accounts", args.host, args.port_offset, len(store.items))
    await asyncio.Event().wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port-offset", type=int, default=20000)
    parser.add_argument("--state", type=Path, default=accounts.DEFAULT_STATE)
    parser.add_argument("--log", type=Path)
    parser.add_argument("--trace", action="store_true", help="also log what each request holds, and failed TLS handshakes")
    args = parser.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s", filename=args.log)
    LOG.setLevel(logging.DEBUG if args.trace else logging.INFO)
    try:
        asyncio.run(serve(args), debug=args.trace)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
