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


def get(state: Path, host: str, path: str) -> bytes:
    link = http.client.HTTPSConnection("127.0.0.1", 443 + OFFSET, context=context(state), timeout=10)
    link.request("GET", path, headers={"Host": host})
    reply = link.getresponse()
    data = reply.read()
    link.close()
    assert reply.status == 200, path
    return data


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
    # The Block List's own menu changes one player at a time.
    change = "<iq type='set' id='{}'><query xmlns='http://playstation.net/np/rt/iq/privacy'><list name='block'>{}</list></query></iq>"
    two.say(change.format("s", f"<item value='{a}' type='jid' action='remove'/>"))
    assert "type='result'" in await two.hear("id='s'")
    one.say(f"<message to='{b}' id='4'><body>welcome back</body></message>")
    await two.hear("welcome back")
    two.say(change.format("t", f"<item value='{a}' type='jid' action='deny' order='1'/>"))
    assert "type='result'" in await two.hear("id='t'")
    one.say(f"<message to='{b}' id='5'><body>blocked again</body></message>")
    assert "blocked again" not in await two.quiet()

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


def shop(state: Path, account: dict):
    """The store's calls, read the way newstore_plugin.sprx reads them."""
    def find(data: bytes, kind: int, least: int = 0) -> bytes:  # 0xbe738
        at = 0
        while True:
            assert len(data) >= at + 4, f"no field {kind:x}"
            found, size = struct.unpack_from(">HH", data, at)
            if found == kind:
                assert least <= size <= len(data) - at - 4
                return data[at + 4:at + 4 + size]
            at += 4 + size

    def entries(data: bytes, kind: int, least: int = 0, outer: int = 1) -> tuple[list[bytes], int, int]:  # 0xbe898, 0xbea00
        head = 4 if outer == 1 else 8
        at, result = 0, []
        while True:
            inside = find(data[at:], outer, head)
            if struct.unpack_from(">H", inside)[0] == kind:
                break
            at = data.index(inside, at) + len(inside)
        count, start, total = struct.unpack_from(">HHH", inside + bytes(4), 2)
        at = head
        for _ in range(count):
            result.append(find(inside[at:], kind, least))
            at += 4 + len(result[-1])
        return result, start, total

    def words(data: bytes, kind: int) -> str:
        found = find(data, kind)
        assert found.endswith(b"\0")
        return found[:-1].decode()

    def ask(name: str, code: int = 0, part: str = "store", **form) -> bytes:
        reply, data = post(state, "native-ps3.np.ac.playstation.net", f"/native/{part}/{name}.action", urllib.parse.urlencode(form).encode())
        assert reply.status == 200 and len(data) >= 4 and data[1] == code, (name, data[:4])
        return data[4:]

    news = get(state, "nsx.sec.np.dl.playstation.net", "/nsx/sec/Xz78TMQ1Uf31VCYr/c/NSXWSV/NSXWSV-PN.P3.US-WHATSNEW00000001.xml")
    assert ET.fromstring(news).findtext("spc/mtrl/name")  # What's New is next to the store's pages
    # What opens the store.
    for name, spaces in (("GLOBAL", ["32769"]), ("LEGALTEXT", ["402", "403", "404", "405", "406"])):
        root = ET.fromstring(get(state, "nsx.sec.np.dl.playstation.net", f"/nsx/sec/Xz78TMQ1Uf31VCYr/c/NSXVID/NSXVID-PN.P3.US-{name}.xml"))
        assert [space.get("id") for space in root.iter("spc")] == spaces
        data = base64.b64decode(root.findtext("spc/mtrl/data"), validate=True).decode()
        assert name != "GLOBAL" or ET.fromstring(data).get("skin_version") not in (None, "3")
    places = entries(ask("getCountries"), 0x5b, 0xf)[0]
    assert b"us\0" in [place[:3] for place in places]
    for place in places:
        assert struct.unpack_from(">I", place, 7)[0] == 1 and entries(place[11:], 0x5c)[0] == [b"en\0"] and entries(place[11:], 0x9b, 0x47)
    ask("crSess", 0x12, username=account["login"], password="wrong")
    opened = ask("crSess", version="1", username=account["login"], password=account["password"], consoleId="0")
    who, order = find(opened, 0x5e, 0x3c), struct.unpack_from(">15I", find(opened, 0x5f, 0x3c))
    assert struct.unpack_from(">Q", who)[0] == account["account_id"] and who[8:25].rstrip(b"\0") == b"FirstPlayer" and words(who[0x38:], 0x5d) == ""
    assert order[10] == 0 and find(opened, 0x57, 4) == bytes(4)
    wallet = entries(opened, 0x16, 0x2a)[0][0]
    assert wallet[:4] == b"USD\0" and struct.unpack_from(">HI", wallet, 8) == (2, 0) and entries(wallet[0x1e:], 0x15)[0] == []

    # The front page, a category, and a product.
    def page(category: str, start: int = 0, count: int = 10):
        return entries(ask("getCat", storeType=1, categoryId=category, startPosition=start, maxCountOfResults=count), 0x2a, 4, outer=2)

    front, start, total = page("PN.P3.US-PN.P3.GAME.US-BASE")
    assert (len(front), start, total) == (3, 0, 3) and page("PN.P3.US-PN.P3.GAME.US-BASE", 2, 10)[1:] == (2, 3)
    assert all(struct.unpack_from(">I", entry)[0] == 1 for entry in front)
    category = find(front[0][4:], 0x1a, 0x4d)
    assert words(category[0x41:], 6) == "Sample Games" and words(category[0x41:], 0x10).startswith("http://")
    assert len(find(category[0x41:], 0x18, 0x19)) >= 0x19
    ask("getCat", 4, categoryId="nothing", startPosition=0, maxCountOfResults=10)
    listed = page(category[:0x39].rstrip(b"\0").decode())[0]
    assert len(listed) == 3
    for entry in listed:
        assert struct.unpack_from(">I", entry)[0] == 2
        inside = find(entry[4:], 0x28, 4)
        assert struct.unpack_from(">I", inside)[0] == 1
        short = find(inside[4:], 0x21, 0x61)
        only = find(short[0x51:], 0x1c, 0xa5)
        find(short[0x51:], 0x18, 0x19)
        product, sku = short[:0x31].rstrip(b"\0").decode(), only[:0x39].rstrip(b"\0").decode()
        assert len(product) == 36 and sku == product + "-E001" and struct.unpack_from(">I", short, 0x31)[0] == 1
        shown = find(ask("getProd", storeType=1, productId=sku), 0x29, 4)
        full = find(shown[4:], 0x22, 0x65)
        assert full[:0x31] == short[:0x31] and [words(full[0x51:], kind) for kind in (7, 0xc)] == [words(short[0x51:], kind) for kind in (7, 0xc)]
        skus = entries(full[0x51:], 0x1d, 0xa5)[0]
        assert len(skus) == 1 and struct.unpack_from(">I", skus[0], 0x45)[0] == 0 and skus[0][:0xa1] == only[:0xa1]
    assert struct.unpack_from(">I", skus[0], 0x55)[0] == 499
    assert get(state, "nsx.np.dl.playstation.net", urllib.parse.urlsplit(words(full[0x51:], 0x10)).path).startswith(b"\x89PNG")
    found = entries(ask("srchProd", queryKey="gameAll", queryValue="ferries", startPosition=0, maxCountOfResults=10), 0x28, 4, outer=2)
    assert found[2] == 1 and words(find(found[0][0][4:], 0x21, 0x61)[0x51:], 7) == "Harbor Lights"

    # Nothing can be bought, and what fails still has a cart to show.
    for name, code, form in (("addCart", 0x13, {"skuIds": sku}), ("purch", 0x13, {}), ("regCC", 0x2d, {"cardNumber": "1"}), ("vchrRed", 0x2f, {}), ("getCart", 0, {})):
        cart = ask(name, code, **form)
        assert find(cart, 0x2d, 4) == bytes(4) and entries(find(cart, 0x2f, 0x10)[12:], 0x2e)[0] == []
    ask("submitReg", 0x13, part="reg")
    # A catalogue that somebody wrote by hand.
    (state / "store.json").write_text('[{"name": "Mine & <yours>", "text": "a < b", "items": [{"name": "x"}, 5]}, 7]')
    front, _, total = page("PN.P3.US-PN.P3.GAME.US")
    assert total == 1 and words(find(front[0][4:], 0x1a)[0x41:], 0xb) == "a &lt; b"
    (state / "store.json").write_text("{")
    assert page("PN.P3.US-PN.P3.GAME.US")[2] == 3


def tlv(data: bytes, kind: int, nth: int = 0) -> bytes:
    """One part of a native reply, found the way regcam_plugin.sprx does it."""
    while data:
        found, length = struct.unpack_from(">HH", data)
        inside, data = data[4:4 + length], data[4 + length:]
        assert len(inside) == length
        if found == 1 and struct.unpack_from(">H", inside)[0] == kind:
            count, inside = struct.unpack_from(">H", inside, 2)[0], inside[4:]
            for _ in range(nth):
                inside = inside[4 + struct.unpack_from(">H", inside, 2)[0]:]
            return tlv(inside, kind) if nth < count else b""
        if found == kind:
            return inside
    raise AssertionError(hex(kind))


def profiles(state: Path, first: dict, tickets: list[bytes]):
    getprof, update = "getprof.us.np.community.playstation.net", "profile.us.np.community.playstation.net"

    def call(host: str, path: str, inside: str, data: bytes | None = tickets[0], root: str = "profile", tag: str = "ticket") -> ET.Element:
        proof = f"<{tag}>{base64.b64encode(data).decode()}</{tag}>" if data is not None else ""
        reply, answer = post(state, host, path, f"<{root} platform='ps3' sv='4.93'>{proof}{inside}</{root}>".encode())
        assert reply.status == 200, path
        return ET.fromstring(answer)

    def get(path: str) -> tuple[int, bytes]:
        link = http.client.HTTPConnection("127.0.0.1", 80 + OFFSET, timeout=10)
        link.request("GET", path, headers={"Host": "static-resource.np.community.playstation.net"})
        reply = link.getresponse()
        return reply.status, reply.read()

    # The lists: first one entry, to learn how many there are, and then all.
    path = "/basic_view/func/get_avatar_category_list"
    one = call(getprof, path, "<start>1</start><max>1</max><lang>1</lang>", None)
    assert len(one.findall("list/category")) == 1 and int(one.findtext("categories")) == 4
    every = call(getprof, path, "<start>1</start><max>4</max><lang>1</lang>", None).findall("list/category")
    assert [c.get("id") for c in every] == ["1", "2", "3", "4"] and all(c.text and c.get("avatars") == "16" for c in every)
    path = "/basic_view/func/get_avatar_list"
    shown = call(getprof, path, "<start>9</start><max>64</max><avatar category='2' size='m'/>", None)
    urls = shown.findall("list/avatarurl")
    assert shown.findtext("avatars") == "16" and [u.get("id") for u in urls] == [str(n) for n in range(209, 217)]
    assert all(len(u.text) < 128 for u in urls)
    status, picture = get(urls[0].text.removeprefix("http://static-resource.np.community.playstation.net"))
    assert status == 200 and picture[:8] == b"\x89PNG\r\n\x1a\n" and struct.unpack_from(">II", picture, 16) == (128, 128)
    assert get("/avatar/l/999.png")[0] == 404 and get("/avatar/FirstPlayer.png")[0] == 200
    assert call(getprof, "/basic_view/sec/get_available_avatar_list", "<start>1</start><max>1</max>", None).findtext("avatars") == "0"

    path = "/basic_update/sec/update_self_profile"
    changed = call(update, path, "<env>np</env><onlinename>Peter &amp; co</onlinename><language1>1</language1><language2>4</language2>"
                   "<language3/><aboutme>I like &lt;chess&gt;</aboutme><avatar size='l' id='203'/><ucbgp>00000002ff8040c0</ucbgp>")
    assert changed.get("result") == "00" and changed.find("avatarurl").get("id") == "203"
    # Each change leaves the rest alone, and mistakes change nothing.
    assert call(update, path, "<avatar size='l'/><ucbgp>0000000200000001</ucbgp>").get("result") == "00"
    assert call(update, path, f"<aboutme>{'x' * 64}</aboutme><avatar size='l'/>").get("result") == "21"
    assert call(update, path, "<onlinename> </onlinename><avatar size='l'/>").get("result") == "1f"
    assert call(update, path, "<avatar size='l' id='999'/>").get("result") == "01"
    assert call(update, path, "<aboutme>forged</aboutme>", b"A" * 40).get("result") == "01"
    seen = call(getprof, "/basic_view/func/get_profile", "<jid>FirstPlayer@a1.us.np.playstation.net</jid><avatar size='l'/>", None)
    assert seen.findtext("onlinename") == "Peter & co" and seen.findtext("aboutme") == "I like <chess>"
    assert [seen.findtext(f"language{n}") for n in (1, 2, 3)] == ["1", "4", ""] and seen.findtext("ucbgp") == "0000000200000001"
    assert seen.findtext("avatarurl").endswith("/avatar/l/203.png")
    call(update, "/basic_update/sec/update_self_avatar", "<ticketjid>x</ticketjid><avatar size='l' id='101'/>", tag="avatarticket")
    assert call(getprof, "/basic_view/sec/get_self_profile", "").findtext("avatarurl").endswith("/avatar/l/101.png")

    def settings(inside: str, name: str = "get") -> list[tuple[str, str]]:
        out = call(f"friend-list-{'view' if name == 'get' else 'update.ww'}.np.communication.playstation.net",
                   f"/friend_list/sec/{name}_message_setting", inside, root="message-setting")
        assert out.get("result") == "00"
        return [(s.get("type"), s.text) for s in out.findall("setting")]

    assert settings("<setting type='11'/><setting type='10'/>") == [("11", "99"), ("10", "99")]
    settings("<setting type='11'>1</setting>", "set")
    assert settings("<setting type='11'/><setting type='10'/>") == [("11", "1"), ("10", "99")]

    # Account Management
    def native(call: str, **form: str) -> bytes:
        reply, data = post(state, "native-ps3.np.ac.playstation.net", f"/native/cam/{call}.action", urllib.parse.urlencode(form).encode())
        assert reply.status == 200 and len(data) >= 4
        return data

    assert native("authenticate", version="25", username=first["login"], password="wrong", consoleId="0") == b"\0\x14\0\0"
    data = native("authenticate", version="25", username=first["login"], password=first["password"], consoleId="0")
    assert data[1] == 0
    who = tlv(data[4:], 0x5e)
    assert struct.unpack_from(">Q", who)[0] == first["account_id"] and who[8:25].rstrip(b"\0") == b"FirstPlayer"
    assert who[0x19:0x1c] == b"us\0" and struct.unpack_from(">I", who, 0x22)[0] == 1
    assert tlv(who[0x38:], 0x5d) == first["login"].encode() + b"\0" and len(tlv(data[4:], 0x5f)) == 60
    wallet = tlv(data[4:], 0x16)
    assert wallet[:4] == b"USD\0" and tlv(wallet[0x1e:], 0x7d) == b".\0" and tlv(wallet[0x1e:], 0x7e) == b",\0"
    country = tlv(native("getCountries", version="25")[4:], 0x5b)
    assert country[:3] == b"us\0" and tlv(country[11:], 0x5c) == b"en\0"
    assert tlv(native("getOptIn")[4:], 0x68) == bytes(8) and native("setOptIn", scexOptinFlag="true", affiliatesOptinFlag="false") == bytes(4)
    assert struct.unpack(">II", tlv(native("getOptIn")[4:], 0x68)) == (1, 0) and tlv(native("getWalOpt")[4:], 0x69) == bytes(8)
    activations = tlv(native("getCnslAct")[4:], 1)
    assert struct.unpack_from(">HH", activations) == (0x74, 2) and struct.unpack_from(">II", activations, 8) == (1, 0)
    assert tlv(native("getTranHist")[4:], 1) == b"\0\x6b\0\0" and tlv(native("getSrvs")[4:], 2) == b"\0\x71" + bytes(6)
    assert native("delSess") == bytes(4)

    # What the console reports by itself
    for name, tag in (("update_ptl", "userplaytime"), ("update_ci", "consoleinfo"), ("update_mi", "mediainfo")):
        done = call("updptl.us.np.community.playstation.net", f"/basic_update/sec/{name}", "<list/>", root=tag)
        assert done.tag == tag and done.get("result") == "00"
    status, manifest = get("/adproxy/getmanifest?aid=1&cc=us")
    assert status == 200 and ET.fromstring(manifest).find("spc") is not None and not list(ET.fromstring(manifest).iter("mtrl"))
    assert get("/netstart/ps3?ver=4.93") == (200, b"") and get("/cdn/video/US/g")[0] == 403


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
            await asyncio.to_thread(shop, state, first)
            await asyncio.to_thread(profiles, state, first, tickets)
            await friends(state, first, second, tickets[:2])
            await rooms(state, [first["online_id"], second["online_id"], third["online_id"]], tickets, passphrase)
        finally:
            server.terminate()
            await server.wait()
        assert b"Traceback" not in (log := await drain), log.decode()
    print("The PlayStation Network service passes.")


if __name__ == "__main__":
    asyncio.run(main())
