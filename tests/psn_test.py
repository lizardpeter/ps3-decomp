#!/usr/bin/env python3
"""Tests services/psn with consoles of its own making: python3 tests/psn_test.py"""

from __future__ import annotations

import asyncio
import base64
import hashlib
import hmac
import http.client
import ssl
import struct
import sys
import tempfile
import urllib.parse
import xml.etree.ElementTree as ET
from pathlib import Path

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "services" / "psn"))

import accounts  # noqa: E402
import chat  # noqa: E402
import community  # noqa: E402
import ticket  # noqa: E402
import trophies  # noqa: E402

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
        self.say("<presence type='unavailable'/></stream:stream>")
        await self.hear("</stream:stream>")
        self.writer.close()
        await asyncio.sleep(0.2)


async def friends(state: Path, first: dict, second: dict, tickets: list[bytes]):
    one, two = [await Console.online(state, data) for data in tickets]
    a, b = community.jid(first), community.jid(second)
    await one.quiet()
    one.say("\n")
    assert await one.quiet() == "\n"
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


def trophy_sync(state: Path, tickets: list[bytes]):
    def call(name: str, inside: str, data: bytes = tickets[0]) -> ET.Element:
        body = f"<nptrophy platform='ps3' sv='1.00'><ticket>{base64.b64encode(data).decode()}</ticket>{inside}</nptrophy>"
        reply, answer = post(state, trophies.HOST, f"/trophy/sec/{name}", body.encode())
        assert reply.status == 200
        return ET.fromstring(answer)

    def title(name: str, *earned: tuple[int, int, int]) -> str:
        inside = "".join(f"<trophy id='{i}' type='{kind}'>2026-01-{day:02d}T10:00:00.00Z</trophy>" for i, kind, day in earned)
        return f"<list><info npcommid='{name}'><trophies>{inside}</trophies></info></list>"

    assert call("get_title_list_privacy", "").findtext("title") == "0"
    call("sync_trophies", title("NPWR00001_00", (0, 3, 9), (1, 2, 5)))
    # The second console has one that is older, one that is new, and three that are wrong.
    both = call("sync_trophies", title("NPWR00001_00", (1, 2, 3), (2, 0, 7), (500, 0, 7), (3, 9, 7), (4, 0, 40)))
    assert [(t.get("id"), t.text[8:10]) for t in both.iter("trophy")] == [("0", "09"), ("1", "03"), ("2", "07")]
    call("sync_trophies", title("../etc/passwd", (0, 0, 1)) + title("NPWR00002_00", (0, 1, 20)))
    assert [i.get("npcommid") for i in call("get_title_list_privacy", "<start>1</start><max>10</max>").iter("info")] \
        == ["NPWR00002_00", "NPWR00001_00"]
    # Another player can ask, and sees 180 + 90 + 15 + 30 points: level 2.
    who = call("get_multi_user_info_privacy", "<jid>FirstPlayer@a1.us.np.playstation.net</jid>", tickets[1]).find("list/info")
    assert who.findtext("point") == "315" and who.findtext("level") == "2"
    assert who.find("types").attrib == {"platinum": "1", "gold": "1", "silver": "1", "bronze": "1"}
    latest = call("get_latest_trophies_privacy", "<max>2</max>")
    assert [t.get("npcommid") for t in latest.iter("trophy")] == ["NPWR00002_00", "NPWR00001_00"]


def search(state: Path):
    def find(name: str) -> ET.Element:
        body = f"<searchjid><online-id>{name}</online-id></searchjid>".encode()
        return ET.fromstring(post(state, "getprof.us.np.community.playstation.net", "/basic_view/func/search_jid", body)[1])

    assert find("second-player").findtext("jid") == "Second-Player@a1.us.np.playstation.net"
    assert find("Nobody").get("result") == "1b"


class Chatter:
    """A console in a chat room. It checks what VSH checks: every signature, and the fields that have to be there."""

    def __init__(self, state: Path, name: str, data: bytes, passphrase: bytes):
        self.state, self.name, self.ticket, self.passphrase = state, name, data, passphrase
        self.npid = name.encode().ljust(16, b"\0") + b"us\0\0ps3\0"
        self.number, self.who, self.key = 0, bytes(4), passphrase
        self.link = self.room = None

    async def open(self, port: int = chat.PORT):
        return await asyncio.open_connection("127.0.0.1", port + OFFSET, ssl=context(self.state) if port == 443 else None)

    async def ask(self, link, code: int, body: bytes = b"", *needed: int, key: bytes | None = None, result: int = 0) -> dict[int, bytes]:
        self.number += 1
        key = key or self.key
        head = lambda mark: struct.pack(">BBHHBBI4s", 0x11, 1, 32 + len(body), code, 0, 0, 4 << 28 | self.number, self.who) + mark  # noqa: E731
        link[1].write(head(hmac.new(key, head(bytes(16)) + body, hashlib.sha1).digest()[:16]) + body)
        while True:
            kind, got, values = await self.hear(link, None if code == 0x1002 else key)
            if kind == 2:
                break
            self.notices.append((got, values))
        assert got == (code, result, 4 << 28 | self.number), f"{code:x}: {got}"
        assert all(tag in values for tag in needed), f"{code:x}: {values}"
        return values

    async def hear(self, link, key: bytes | None):
        while (first := await asyncio.wait_for(link[0].readexactly(1), 5)) == b"\0":
            pass
        data = first + await link[0].readexactly(3)
        data += await link[0].readexactly(struct.unpack(">H", data[2:])[0] - 4)
        code, result, _, number, who, mark = struct.unpack_from(">HBBI4s16s", data, 4)
        if key and result not in (0x0e, 0x1e):
            assert mark == hmac.new(key, data[:16] + bytes(16) + data[32:], hashlib.sha1).digest()[:16], f"{code:x} has a wrong signature"
        if data[1] == 4:
            assert number >> 28 in (0, 4) and who[:2] == self.room
        return data[1], (code, result, number) if data[1] == 2 else (code, int.from_bytes(who[2:], "big")), dict(chat.fields(data[32:]))

    async def log_in(self):
        self.notices, self.main = [], await self.open()
        assert (await self.ask(self.main, 0x1001, chat.field(0x10, b"NPXS01005_00") + chat.field(0x73, b"\0\1")))[0x1d] == b"\0\1\1"
        safe = await self.open(443)
        body = (chat.field(0x0f, b"np") + chat.field(0x10, b"NPXS01005_00") + chat.field(0x73, b"\0\1") + chat.field(0x0b, self.npid)
                + chat.field(0x0c, self.name.encode().ljust(48, b"\0")) + chat.field(0x15, self.passphrase + bytes(112))
                + chat.field(0x11, self.ticket) + chat.field(0x6f, bytes(16)))
        got = await self.ask(safe, 0x1002, body, 0x14, 0x23, 0x22, 0x5d, 0x74)
        safe[1].close()
        self.who, self.key, self.secret, self.pass_on = got[0x14], got[0x22], got[0x23], got[0x5d]
        world = await self.ask(self.main, 0x1008, b"", 2)
        assert struct.unpack_from(">HHHHH", world[2]) == (0x2a, 1, 0x2a, 18, 1)

    async def enter(self, name: bytes, number: int | None = None, result: int = 0, flags: int = 0x80000000, limit: int = 3):
        """0x31154c: searches, then joins or makes the room."""
        way = chat.field(0x29, b"\0\1") + (chat.field(0x2e, b"\0\0") + chat.field(0x3d, struct.pack(">H", number)) if number else b"")
        got = await self.ask(self.main, 0x1209, way, *(() if result == 0x13 else (0x20, 0x1f, 0x3d, 2)), result=result if result == 0x13 else 0)
        if result == 0x13:
            return
        assert got[0x1f][4:] == chat.field(10, chat.Rooms.host())
        link = await self.open()
        await self.ask(link, 0x2001, chat.field(0x23, self.secret) + chat.field(0x5d, self.pass_on) + chat.field(0x19, b"\2"), 2)
        link[1].close()
        link = await self.open()
        mine = chat.field(0x59, bytes(8), chat.field(1, struct.pack(">I", 2)))
        body = chat.field(0x23, self.secret) + chat.field(0x5d, self.pass_on) + chat.field(0x20, got[0x20]) + chat.field(0x13, b"\2") + mine
        if number:
            got = await self.ask(link, 0x3201, body + chat.field(0x3e, struct.pack(">H", number)), *(() if result else (0x16, 0x24, 0x3a, 0x21, 0x71, 2)), result=result)
            if result:
                return
            assert struct.unpack_from(">HH", got[2])[0] == 0x4b
            people = [value for _, value in chat.fields(got[2][4:])]
            assert struct.unpack_from(">HH", got[2])[1] == len(people)
        else:
            got = await self.ask(link, 0x3200, body + chat.field(0x0b, self.npid) + chat.field(0x40, struct.pack(">I", flags))
                                 + chat.field(0x3f, struct.pack(">H", limit)), 0x24, 0x3a, 0x21, 0x71, 0x4b)
            people = [got[0x4b]]
        self.members = {}
        for person in people:
            member, _, mark, _, _ = struct.unpack_from(">HQIBB", person)
            info = dict(chat.fields(person[16:]))
            assert {0x0b, 0x0c, 0x0d, 0x59, 0x6e} <= set(info) and info[0x59][8:] == chat.field(1, struct.pack(">I", 2))
            self.members[member] = info[0x0b][:16].rstrip(b"\0").decode()
            if mark >> 31:
                self.owner = member
        room = dict(chat.fields(got[0x71][32:]))
        assert {0x41, 0x57, 0x58, 0x6d, 2} <= set(room) and room[2] == struct.pack(">HH", 0x47, 0)
        slots = int.from_bytes(got[0x71][8:24], "big")
        assert {n << 4 | slots >> 128 - 2 * n & 3 for n in range(1, 65) if slots >> 128 - 2 * n & 3} == set(self.members)
        self.id = next(n for n, who in self.members.items() if who == self.name)
        self.room, self.link = got[0x71][:2], link
        self.room_key = Cipher(algorithms.AES(self.key[:16]), modes.ECB()).decryptor().update(got[0x24])
        if number:
            await self.ask(self.main, 0x1203, chat.field(0x3a, got[0x3a]))
        else:
            await self.ask(self.main, 0x1202, chat.field(0x3a, got[0x3a]))
            await self.ask(self.main, 0x1207, chat.field(0x29, b"\0\1") + chat.field(0x3d, self.room) + chat.field(0x54, name))
        return struct.unpack(">H", self.room)[0]

    async def find(self, name: bytes) -> list[int]:
        got = await self.ask(self.main, 0x1200, chat.field(0x29, b"\0\1") + chat.field(4, struct.pack(">HH", 1, 1))
                             + chat.field(6, bytes(4), chat.field(0x40, bytes(4))) + chat.field(8, b"\1", chat.field(0x54, name))
                             + chat.field(5, b"\0\x54"), 3)
        assert struct.unpack_from(">H", got[3])[0] == 0x45
        return [struct.unpack_from(">H", value, 4)[0] for _, value in chat.fields(got[3][8:])]

    async def ask_room(self, code: int, body: bytes = b"", *needed: int, result: int = 0) -> dict[int, bytes]:
        who, self.who = self.who, self.room + struct.pack(">H", self.id)
        try:
            return await self.ask(self.link, code, body, *needed, key=self.room_key, result=result)
        finally:
            self.who = who

    async def say(self, text: bytes, to: bytes = b""):
        info = chat.field(0x64, chat.field(1, b"\3" if to else b"\1"), chat.field(0x0b, bytes(24)))
        await self.ask_room(0x3208, (chat.field(0x44, to) if to else b"") + chat.field(0x1a, text) + info, 0x44, 0x75)

    async def notice(self, code: int, about: int) -> dict[int, bytes]:
        if not self.notices:
            kind, got, values = await self.hear(self.link, self.room_key)
            assert kind == 4
            self.notices.append((got, values))
        got, values = self.notices.pop(0)
        assert got == (code, about), f"{self.name}: {got[0]:x} about {got[1]:x} in place of {code:x} about {about:x}"
        return values

    async def hears(self, sender: "Chatter", text: bytes):
        got = await self.notice(0x3209, sender.id)
        info = dict(chat.fields(got[0x64]))
        assert got[0x1a] == text and got[0x16] == struct.pack(">H", sender.id) and got[0x75] == b"\0"
        assert info[0x0b] == sender.npid

    async def silent(self) -> bool:
        try:
            await asyncio.wait_for(self.link[0].readexactly(1), 0.2)
        except asyncio.TimeoutError:
            return not self.notices
        return False


async def rooms(state: Path, names: list[str], tickets: list[bytes], passphrase: bytes):
    reply, data = await asyncio.to_thread(post, state, "static-resource.np.community.playstation.net",
                                          "/np/resource/title/NPXS01005_00/matching/NPXS01005_00-matching.xml", b"")
    where = ET.fromstring(data.partition(b"-->\n")[2]).find("matching2")
    assert where.attrib == {"status": "alive", "titleid": "NPXS01005_00"} and where[0].get("status") == "alive"
    one, two, three = people = [Chatter(state, name, data, passphrase) for name, data in zip(names, tickets)]
    for person in people:
        await person.log_in()
    wrong = Chatter(state, names[0], tickets[1], passphrase)
    wrong.notices, link = [], await wrong.open()
    await wrong.ask(link, 0x1001, key=bytes(16), result=0x1e)
    await wrong.ask(link, 0x1008, result=0x0e)          # a session that the service does not know
    body = chat.field(0x10, b"NPXS01005_00") + chat.field(0x15, passphrase) + chat.field(0x11, tickets[1]) + chat.field(0x0b, wrong.npid)
    await wrong.ask(link, 0x1002, body, result=0x0a)    # somebody else's ticket
    link[1].close()

    assert await one.find(b"room of one") == []
    number = await one.enter(b"room of one")
    assert one.members == {one.id: names[0]} and one.owner == one.id
    assert await two.find(b"room of one") == [number] and await two.find(b"another") == []
    await two.enter(b"", number)
    assert two.members == {one.id: names[0], two.id: names[1]} and two.owner == one.id
    assert (await one.notice(0x320c, two.id))[0x4b][:2] == struct.pack(">H", two.id)
    await three.enter(b"", number)
    assert sorted(three.members.values()) == sorted(names)
    for person in (one, two):
        await person.notice(0x320c, three.id)
    await two.say(b"Hello \xc3\xa9")
    for person in people:       # the one who wrote it, too
        await person.hears(two, b"Hello \xc3\xa9")
    await one.say(b"just you", (1 << 128 - 2 * (three.id >> 4)).to_bytes(16, "big"))
    await three.hears(one, b"just you")
    assert await two.silent()
    three.link[1].write(b"\0")
    assert await asyncio.wait_for(three.link[0].readexactly(1), 1) == b"\0"

    # Only the owner puts somebody out.
    out = chat.field(0x16, struct.pack(">H", three.id)) + chat.field(0x28, b"bye")
    await two.ask_room(0x3211, out, result=7)
    await one.ask_room(0x3211, out)
    for person in people:
        got = await person.notice(0x320f, three.id)
        assert got[0x16] == struct.pack(">H", three.id) and got[0x62] == b"\2" and got[0x28] == b"bye"
    three.link[1].close()
    await three.enter(b"", number)
    for person in (one, two):
        await person.notice(0x320c, three.id)

    # The owner's console drops out: the next one takes over. Then that one leaves.
    one.link[1].close()
    for person in (two, three):
        assert (await person.notice(0x3212, one.id))[0x16] == struct.pack(">H", two.id)
        assert (await person.notice(0x320f, one.id))[0x62] == b"\5"
    await one.enter(b"", number)
    assert one.owner == two.id
    await two.notice(0x320c, one.id)
    await three.notice(0x320c, one.id)
    await two.ask_room(0x3202, chat.field(0x28, b"see you"))
    for person in (one, three):
        await person.notice(0x3212, two.id)
        assert (await person.notice(0x320f, two.id))[0x62] == b"\1"
    two.link[1].close()
    await three.ask_room(0x3210, chat.field(0x16, struct.pack(">H", one.id)))
    for person in (one, three):
        assert (await person.notice(0x3212, three.id))[0x62] == b"\3"
    for person in (one, three):
        await person.ask_room(0x3202)
        person.link[1].close()
        if person is one:
            await three.notice(0x3212, one.id)
            await three.notice(0x320f, one.id)
    assert await two.find(b"room of one") == []
    await two.enter(b"", number, result=0x13)

    # A room for two, which ends with its owner.
    small = await one.enter(b"small", flags=0, limit=2)
    await two.enter(b"", small)
    await three.enter(b"", small, result=0x19)
    await one.notice(0x320c, two.id)
    await one.ask_room(0x3202)
    await two.notice(0x3213, one.id)
    assert await three.find(b"small") == []
    await two.ask(two.main, 0x1003, b"", 0x5d)


async def main():
    with tempfile.TemporaryDirectory() as name:
        state = Path(name)
        store = accounts.Accounts(state)
        first, second, third = store.add("FirstPlayer"), store.add("Second-Player"), store.add("Third_Player")
        (state / "matching.key").write_bytes(passphrase := b"0123456789abcdef")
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
            for account in (first, second, third):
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
            await asyncio.to_thread(trophy_sync, state, tickets)
            await asyncio.to_thread(search, state)
            await friends(state, first, second, tickets[:2])
            await rooms(state, [first["online_id"], second["online_id"], third["online_id"]], tickets, passphrase)
        finally:
            server.terminate()
            await server.wait()
        assert b"Traceback" not in (log := await drain), log.decode()
    print("The PlayStation Network service passes.")


if __name__ == "__main__":
    asyncio.run(main())
