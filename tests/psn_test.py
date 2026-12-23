#!/usr/bin/env python3
"""Tests services/psn with two consoles of its own making: python3 tests/psn_test.py"""

from __future__ import annotations

import asyncio
import base64
import http.client
import ssl
import struct
import sys
import tempfile
import urllib.parse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "services" / "psn"))

import accounts  # noqa: E402
import community  # noqa: E402
import ticket  # noqa: E402

OFFSET = 31000
AUTH = "iv0001-npxs01001-00.auth.np.ac.playstation.net"


def context(state: Path) -> ssl.SSLContext:
    trust = ssl.create_default_context(cafile=state / "ca.pem")
    trust.check_hostname = False
    trust.verify_flags &= ~ssl.VERIFY_X509_STRICT  # the certificates are as simple as those of the time
    return trust


def post(state: Path, host: str, path: str, body: bytes, headers: dict[str, str] | None = None):
    link = http.client.HTTPSConnection("127.0.0.1", 443 + OFFSET, context=context(state), timeout=10)
    link.request("POST", path, body, {"Host": host, **(headers or {})})
    reply = link.getresponse()
    data = reply.read()
    link.close()
    return reply, data


def sign_in(state: Path, account: dict, password: str | None = None):
    form = urllib.parse.urlencode({"serviceid": "IV0001-NPXS01001_00", "loginid": account["login"],
                                   "password": password or account["password"]})
    return post(state, AUTH, "/nav/auth", form.encode(), {"X-I-5-Version": "4.0"})


class Console:
    """Just enough of an XMPP client."""

    def __init__(self, reader, writer):
        self.reader, self.writer = reader, writer

    @classmethod
    async def online(cls, state: Path, data: bytes) -> "Console":
        self = cls(*await asyncio.open_connection("127.0.0.1", 5223 + OFFSET, ssl=context(state)))
        hello = ("<?xml version='1.0'?><stream:stream xmlns='jabber:client' xmlns:stream='http://etherx.jabber.org/streams' "
                 "to='a1.us.np.playstation.net' version='1.0'>")
        self.say(hello)
        await self.hear("NP-TICKET-AUTH")
        self.say(f"<auth mechanism='NP-TICKET-AUTH' xmlns='urn:ietf:params:xml:ns:xmpp-sasl'><ticket>{base64.b64encode(data).decode()}</ticket></auth>")
        await self.hear("<success")
        self.say(hello)
        await self.hear("xmpp-session")
        self.say("<iq type='set' id='bind_1'><bind xmlns='urn:ietf:params:xml:ns:xmpp-bind'><resource>ps3</resource></bind></iq>")
        await self.hear("</iq>")
        self.say("<iq type='set' id='session_1'><session xmlns='urn:ietf:params:xml:ns:xmpp-session'/></iq><presence/>")
        await self.hear("session_1")
        return self

    def say(self, text: str):
        self.writer.write(text.encode())

    async def hear(self, *wanted: str) -> str:
        """Reads until each text has come."""
        text = getattr(self, "rest", "")
        while not all(part in text for part in wanted):
            data = await asyncio.wait_for(self.reader.read(65536), 5)
            assert data, f"closed before {wanted}: {text}"
            text += data.decode()
        self.rest = ""
        return text

    async def quiet(self) -> str:
        try:
            self.rest = (await asyncio.wait_for(self.reader.read(65536), 0.3)).decode()
        except asyncio.TimeoutError:
            self.rest = ""
        return self.rest

    async def leave(self):
        self.say("</stream:stream>")
        self.writer.close()
        await asyncio.sleep(0.2)


async def friends(state: Path, first: dict, second: dict, tickets: list[bytes]):
    one, two = [await Console.online(state, data) for data in tickets]
    a, b = community.jid(first), community.jid(second)
    one.say(f"<presence to='{b}' type='subscribe'/>")
    assert f"from='{a}/ps3'" in await two.hear("type='subscribe'")
    await one.hear("ask='subscribe'")
    two.say(f"<presence to='{a}' type='subscribed'/>")
    await one.hear("subscription='both'", f"from='{b}/ps3'")
    await two.hear("subscription='both'", f"from='{a}/ps3'")
    one.say(f"<message to='{b}' id='1'><body>Hello &amp; welcome &lt;there&gt;</body></message>")
    assert "Hello &amp; welcome &lt;there&gt;" in await two.hear("</message>")
    one.say(f"<presence><status>Playing &apos;chess&apos;</status></presence>")
    await two.hear("Playing &apos;chess&apos;")

    await two.leave()
    await one.hear("type='unavailable'")
    one.say(f"<message to='{b}' id='2'><body>for later</body></message>")
    await asyncio.sleep(0.2)
    two = await Console.online(state, tickets[1])
    assert "for later" in await two.hear("</message>", "</presence>")

    two.say(f"<iq type='set' id='p'><query xmlns='jabber:iq:privacy'><list name='block'><item type='jid' value='{a}' action='deny'/></list></query></iq>")
    await two.hear("id='p'")
    one.say(f"<message to='{b}' id='3'><body>blocked</body></message>")
    assert "blocked" not in await two.quiet()
    two.say("<iq type='get' id='q'><query xmlns='jabber:iq:privacy'><list name='block'/></query></iq>")
    assert a in await two.hear("</iq>")

    one.say(f"<iq type='set' id='r'><query xmlns='jabber:iq:roster'><item jid='{b}' subscription='remove'/></query></iq>")
    await two.hear("subscription='remove'")
    await one.leave()
    await two.leave()


async def main():
    with tempfile.TemporaryDirectory() as name:
        state = Path(name)
        store = accounts.Accounts(state)
        first, second = store.add("FirstPlayer"), store.add("Second-Player")
        for wrong in ("x", "1abc", "has space", "FIRSTplayer"):
            try:
                store.add(wrong)
            except ValueError:
                continue
            raise AssertionError(wrong)
        server = await asyncio.create_subprocess_exec(sys.executable, str(ROOT / "services/psn/server.py"), "--state", name,
                                                      "--port-offset", str(OFFSET), stderr=asyncio.subprocess.PIPE)
        try:
            while b"listening" not in (line := await asyncio.wait_for(server.stderr.readline(), 20)):
                assert line, "the service did not start"
            drain = asyncio.create_task(server.stderr.read())
            pin = (state / "ca.pin").read_text().splitlines()
            assert len(pin[0].split()[0]) == 40 and len(pin[1]) == 17

            tickets = []
            for account in (first, second):
                reply, data = await asyncio.to_thread(sign_in, state, account)
                assert reply.getheader("X-I-5-Status") == "OK"
                assert data[0] == 0x41 and struct.unpack_from(">I", data, 6)[0] == len(data) - 10
                assert ticket.read(data)["online_id"] == account["online_id"]
                tickets.append(data)
            reply, data = await asyncio.to_thread(sign_in, state, first, "wrong")
            assert reply.getheader("X-I-5-Status").startswith("NG") and not data

            ask = lambda data: f"<profile platform='ps3'><ticket>{base64.b64encode(data).decode()}</ticket></profile>".encode()  # noqa: E731
            host, path = "getprof.us.np.community.playstation.net", "/basic_view/sec/get_self_profile"
            # VSH adds a section of its own behind the ticket.
            _, data = await asyncio.to_thread(post, state, host, path, ask(tickets[0] + bytes(40)))
            assert b'result="00"' in data and b"FirstPlayer@a1.us.np.playstation.net" in data
            forged = bytearray(tickets[0])
            forged[60] ^= 1
            for bad in (bytes(forged), b"", b"\x41" * 20):
                _, data = await asyncio.to_thread(post, state, host, path, ask(bad))
                assert b'result="00"' not in data
            await friends(state, first, second, tickets)
        finally:
            server.terminate()
            await server.wait()
        assert b"Traceback" not in (log := await drain), log.decode()
    print("The PlayStation Network service passes.")


if __name__ == "__main__":
    asyncio.run(main())
