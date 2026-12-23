"""The HTTP side: sign-in, and the feeds and lists that the XMB loads."""

from __future__ import annotations

import asyncio
import logging
import re
import urllib.parse

import chat
import community
import feeds
import store as shop
import profile
import ticket
import trophies

LOG = logging.getLogger("psn")


class Request:
    def __init__(self, method: str, host: str, target: str, headers: dict[str, str], body: bytes):
        self.method, self.host, self.headers, self.body = method, host, headers, body
        self.path, _, self.query = target.partition("?")
        if self.path.startswith("http"):  # a proxy style request
            parts = urllib.parse.urlsplit(self.path)
            self.host, self.path = parts.hostname or host, parts.path

    def form(self) -> dict[str, str]:
        return dict(urllib.parse.parse_qsl(self.body.decode("latin-1"), keep_blank_values=True))


class Reply:
    def __init__(self, status: int = 200, body: bytes = b"", kind: str = "text/plain", headers: dict[str, str] | None = None):
        self.status, self.body, self.kind, self.headers = status, body, kind, headers or {}


REASONS = {200: "OK", 400: "Bad Request", 403: "Forbidden", 404: "Not Found"}


def update_list() -> bytes:
    """Which system software each kind of console (Dest) has to run. It is the one that VSH is from, so there is
    nothing to download: VSH (0x24b818) signs in when the newest image is not newer than its own."""
    lines = ["# The project's own service"]
    for dest in range(0x82, 0x8d):
        lines += [f"Dest={dest:02x};CompatibleSystemSoftwareVersion=4.9300-;",
                  f"Dest={dest:02x};ImageVersion=00000001;SystemSoftwareVersion=4.9300;CDN=http://dus01.ps3.update.playstation.net/none.PUP;CDN_Timeout=30;"]
    return ("\r\n".join(lines) + "\r\n").encode()


class Web:
    def __init__(self, store, key: bytes, document_key: bytes):
        self.store, self.key, self.document_key = store, key, document_key

    async def connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter, first: bytes = b""):
        try:
            while (request := await self.read(reader, first)) is not None:
                first = b""
                try:
                    reply = self.answer(request)
                except Exception:  # one bad request must not stop the service
                    LOG.exception("%s %s failed", request.host, request.path)
                    reply = Reply(400)
                LOG.info("%s %s%s -> %d, %d bytes", request.method, request.host, request.path, reply.status, len(reply.body))
                LOG.debug("query %s\nheaders %s\nbody %r", request.query, request.headers,
                          re.sub(rb"((?:password|cardNumber|securityCode)=)[^&]*", rb"\1...", request.body[:4000]))
                head = [f"HTTP/1.1 {reply.status} {REASONS[reply.status]}", f"Content-Type: {reply.kind}",
                        f"Content-Length: {len(reply.body)}", *(f"{k}: {v}" for k, v in reply.headers.items())]
                writer.write("\r\n".join(head).encode() + b"\r\n\r\n" + (b"" if request.method == "HEAD" else reply.body))
                await writer.drain()
                if request.headers.get("connection", "").lower() == "close":
                    break
        except (ConnectionError, asyncio.IncompleteReadError, OSError) as error:
            LOG.info("connection ended: %r", error)
        finally:
            writer.close()

    @staticmethod
    async def read(reader: asyncio.StreamReader, first: bytes = b"") -> Request | None:
        first += await reader.readline()
        if not first.strip():
            return None
        method, target, _ = first.decode("latin-1").split(" ", 2)
        headers = {}
        while (line := (await reader.readline()).decode("latin-1").strip()):
            key, _, value = line.partition(":")
            headers[key.lower()] = value.strip()
        body = await reader.readexactly(int(headers.get("content-length", 0)))
        return Request(method, headers.get("host", "").partition(":")[0].lower(), target, headers, body)

    def answer(self, request: Request) -> Reply:
        if request.path == "/nav/auth":
            return self.sign_in(request)
        if request.path.endswith("/ps3-updatelist.txt"):
            return Reply(200, update_list())
        if request.path.startswith("/networktest/"):
            # The connection test in Settings: is there an answer, and how fast do 2 MB arrive and some data leave?
            name = request.path[len("/networktest/"):]
            if name == "get_2m":
                return Reply(200, bytes(2 << 20), "application/octet-stream")
            if name in ("trial.txt", "post", "post_128"):
                return Reply(200, b"ok")
        if reply := profile.answer(request, self.store, self.key):
            return Reply(*reply)
        if document := trophies.status(request.path) or chat.status(request.path):
            return Reply(200, community.signed(document, self.document_key), "text/xml;charset=UTF-8")
        if ".community." in request.host:
            if reply := trophies.answer(request, self.store, self.key) or community.answer(request, self.store, self.key):
                return Reply(*reply)
        if reply := shop.answer(request, self.store):
            return Reply(*reply)
        if request.path.startswith("/nsx/"):
            if reply := feeds.answer(request, self.store.path.parent):
                return Reply(*reply)
        return Reply(404)

    def sign_in(self, request: Request) -> Reply:
        """VSH's request is built at 0x22e45c, and the answer read at 0x22eda4."""
        form = request.form()
        version = tuple(int(part) for part in request.headers.get("x-i-5-version", "3.0").split("."))
        account = self.store.check(form.get("loginid", ""), form.get("password", ""))
        LOG.info("sign-in for %s as %s: %s", form.get("serviceid"), form.get("loginid"), "accepted" if account else "refused")
        if not account:
            return Reply(200, headers={"X-I-5-Status": "NG; reason=20", "X-I-5-Version": "%d.%d" % version})
        body = ticket.build(account, form.get("serviceid", ""), version, self.key, form.get("cookie", "").encode("latin-1"))
        return Reply(200, body, "application/x-i-5-ticket", {"X-I-5-Status": "OK", "X-I-5-Version": "%d.%d" % version})
