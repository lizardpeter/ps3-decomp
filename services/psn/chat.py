"""Text chat rooms: the matching service ("matching2") behind Start New Chat.

VSH's text chat is the title NPXS01005. A room is joined and left here, and its messages pass through here too.
Invitations do not: those are ordinary messages (messaging.py) with the room in an attachment (0x2e3724).

VSH reads where the service is from a status document (0x219a38), and connects with TCP. Everything after that is a
4 byte head (0x1, 1, what it is, and the whole length) with one of

- a single 0 instead, every 8 s. The console gives up after 20 s of silence (0x28eedc, 0x28ef6c);
- a request, its answer, or a notification: a 28 byte head (0x2bb164) and fields (tag, length, value; 0x2b9010). The
  head ends in the start of an HMAC-SHA1 of all of it.

The console logs in once with TLS at port 443 (request 1002) and gets a session. All other requests come without TLS.
A room has a connection of its own, so a console that drops out is one whose connection ends."""

from __future__ import annotations

import asyncio
import hashlib
import hmac
import logging
import re
import secrets
import struct
import time
import xml.etree.ElementTree as ET
from pathlib import Path

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

import ticket
from accounts import ROOT
from community import document

LOG = logging.getLogger("psn")
TITLE = "NPXS01005_00"
HOST, PORT = "matching.np.ac.playstation.net", 3478
SERVER = WORLD = 1
REQUEST, REPLY, NOTICE = 1, 2, 4
SILENCE = 30
LIFETIME = 3600             # of a session, in seconds. The console asks for a new one after 80% (0x2a1428).
MEMBERS, MESSAGE_LIMIT = 64, 1024

# Results (0x80022b00 + n in VSH)
BAD_REQUEST, UNAVAILABLE, FORBIDDEN, INVALID_TICKET, INVALID_SIGNATURE, NO_SESSION = 1, 2, 7, 10, 11, 14
NO_WORLD, NO_ROOM, WRONG_PASSWORD, ROOM_FULL, NO_USER, WRONG_PASSPHRASE = 0x11, 0x13, 0x17, 0x19, 0x1c, 0x1e

# Why a member is gone
LEFT, KICKED, GRANTED, DISAPPEARED = 1, 2, 3, 5

OWNER = OWNER_FOLLOWS = 0x80000000      # flags of a member, and of a room that lives on when its owner leaves

# Fields that are used more than once
DATA, LIST, ENTRIES, ATTRIBUTE, HOSTS, NPID, NAME, AVATAR = 1, 2, 3, 5, 0x0a, 0x0b, 0x0c, 0x0d
MEMBER, CHAT, MESSAGE, TICKET, SESSION, ROOM_KEY, REASON = 0x16, 0x1a, 0x1b, 0x20, 0x23, 0x24, 0x28
WORLD_NUMBER, ROOM_TOKEN, ROOM_NUMBER, FLAGS, GROUPS, SLOTS, ROOM = 0x29, 0x3a, 0x3d, 0x40, 0x41, 0x44, 0x45
PASSWORD, ONE_MEMBER, OWN_DATA, SESSION_KEY, CAUSE, SENDER, ROOM_DATA = 0x46, 0x4b, 0x59, 0x5d, 0x62, 0x64, 0x71
INTEGERS, BINARIES, INTERNAL = range(0x4c, 0x54), (0x54, 0x55, 0x56), (0x57, 0x58)


class Refused(Exception):
    """A request that gets a result other than 0."""


def field(tag: int, *values: bytes) -> bytes:
    data = b"".join(values)
    return struct.pack(">HH", tag, len(data)) + data


def listing(kind: int, item: int, entries: list[bytes], between: bytes = b"") -> bytes:
    """A field with a number of entries of one kind (0x2ba300)."""
    return field(kind, struct.pack(">HH", item, len(entries)), between, *(field(item, entry) for entry in entries))


def fields(data: bytes) -> list[tuple[int, bytes]]:
    """The upper 4 bits of a tag are the type of its value."""
    found, at = [], 0
    while at + 4 <= len(data):
        tag, length = struct.unpack_from(">HH", data, at)
        if at + 4 + length > len(data):
            raise Refused(BAD_REQUEST)
        found.append((tag & 0xfff, data[at + 4:at + 4 + length]))
        at += 4 + length
    return found


def packet(kind: int, code: int, result: int, number: int, who: bytes, body: bytes, key: bytes) -> bytes:
    def build(mark: bytes) -> bytes:
        return struct.pack(">BBHHBBI4s16s", 0x11, kind, 32 + len(body), code, result, 0, number, who, mark) + body
    return build(sign(build(bytes(16)), key))


def sign(data: bytes, key: bytes) -> bytes:
    return hmac.new(key, data, hashlib.sha1).digest()[:16]


def passphrase(state: Path, shell: Path = ROOT / "work" / "vsh.elf") -> bytes:
    """The first 16 bytes of the chat's passphrase sign request 1001 and its answer, before there is a session. They are
    in the user's own VSH (0x68a5b4), so this service has no copy, and keeps what it finds with its accounts."""
    kept = state / "matching.key"
    if kept.exists():
        return kept.read_bytes()
    try:
        data = shell.read_bytes()
        start, = struct.unpack_from(">Q", data, 32)
        for at in range(start, start + 56 * struct.unpack_from(">H", data, 56)[0], 56):
            kind, _, offset, address, _, size = struct.unpack_from(">IIQQQQ", data, at)
            if kind == 1 and address <= 0x68a5b4 < address + size - 16:
                kept.write_bytes(data[offset + 0x68a5b4 - address:][:16])
                return kept.read_bytes()
    except (OSError, struct.error):
        pass
    LOG.info("no chat rooms: %s is not there", shell)
    return b""


def status(path: str) -> bytes | None:
    """Where the service is. The id is the server's number, which is also the start of every room's number."""
    if not re.fullmatch(rf"/np/resource/title/{TITLE}/matching/{TITLE}-matching\.xml", path):
        return None
    top = ET.Element("np")
    entry = ET.SubElement(top, "matching2", status="alive", titleid=TITLE)
    ET.SubElement(entry, "agent-fqdn", id=str(SERVER), status="alive", port=str(PORT)).text = HOST
    return document(top)


class Session:
    """A console that logged in."""

    def __init__(self, npid: bytes, name: bytes, avatar: bytes):
        self.npid, self.name, self.avatar = npid, name, avatar
        self.token, self.key, self.secret = secrets.token_bytes(4), secrets.token_bytes(16), secrets.token_bytes(16)
        self.renewed = time.time()

    @property
    def user(self) -> bytes:
        return field(NPID, self.npid) + field(NAME, self.name) + field(AVATAR, self.avatar)


class Member:
    def __init__(self, session: Session, link: "Link", slot: int, asked: dict[int, bytes]):
        self.session, self.link = session, link
        self.id = slot << 4 | 1     # the lower bits are what the room's slots show (0x29ec18)
        self.joined = int(time.time() * 1000)
        self.team, self.nat = asked.get(0x1c, b"\0")[:1], asked.get(0x13, b"\0")[:1]
        self.data, self.extra = asked.get(OWN_DATA, bytes(8) + field(DATA))[8:], asked.get(0x6e, b"")

    def describe(self, owner: bool) -> bytes:
        return (struct.pack(">HQI", self.id, self.joined, OWNER if owner else 0) + self.team + self.nat + self.session.user
                + field(OWN_DATA, struct.pack(">Q", self.joined), self.data) + field(0x6e, self.extra))


class Room:
    def __init__(self, number: int):
        self.number, self.key, self.token = number, secrets.token_bytes(16), secrets.token_bytes(16)
        self.members: dict[int, Member] = {}    # by number, in the order in which they came
        self.owner = 0
        self.flags, self.limit, self.password, self.locked = 0, 16, b"", bytes(8)
        self.public: dict[int, bytes] = {}      # what a search finds
        self.inside: dict[int, bytes] = {}
        self.listed = False
        self.made = time.time()

    @property
    def slots(self) -> bytes:
        """Two bits for each member's slot."""
        return sum(1 << 128 - 2 * (number >> 4) for number in self.members).to_bytes(16, "big")

    @property
    def data(self) -> bytes:
        made = struct.pack(">HQ", self.owner, int(self.made * 1000))
        return field(ROOM_DATA, struct.pack(">HIH", self.number, self.flags, self.limit), self.slots, self.locked,
                     field(GROUPS, bytes(32)), *(field(tag, made, self.inside.get(tag, field(DATA))) for tag in INTERNAL),
                     field(0x6d), listing(LIST, 0x47, []))

    def entry(self, wanted: list[int]) -> bytes:
        """What a search shows of it."""
        owner = self.members[self.owner].session
        shown = {**self.public, NPID: owner.npid, NAME: owner.name, AVATAR: owner.avatar}
        return (struct.pack(">HHHIH", WORLD, 0, self.number, self.flags, self.limit) + self.slots + self.locked
                + field(GROUPS, bytes(32)) + b"".join(field(tag, shown[tag]) for tag in wanted if tag in shown))

    def matches(self, asked: list[tuple[int, bytes]]) -> bool:
        for kind, value in asked:
            if kind == 6 and len(value) >= 12:
                mask, wanted = struct.unpack(">I", value[:4])[0], struct.unpack(">I", value[8:12])[0]
                if self.flags & mask != wanted & mask:
                    return False
            elif kind in (7, 8) and value:
                (tag, wanted), = fields(value[1:])[:1] or [(0, b"")]
                mine = self.public.get(tag, b"")
                if not {1: mine == wanted, 2: mine != wanted, 3: mine < wanted, 4: mine <= wanted, 5: mine > wanted,
                        6: mine >= wanted}.get(value[0], False):
                    return False
        return True

    def tell(self, code: int, about: Member, body: bytes, to: list[Member] | None = None, number: int = 0):
        """A notification. The first bits of its number say which part of VSH it is for, and 0 is all (0x2877ec)."""
        who = struct.pack(">HH", self.number, about.id)
        for member in list(self.members.values()) if to is None else to:
            member.link.writer.write(packet(NOTICE, code, 0, number, who, body, self.key))


class Link:
    """One connection. One that carries a room belongs to a member."""

    def __init__(self, writer: asyncio.StreamWriter):
        self.writer = writer
        self.room: Room | None = None
        self.member: Member | None = None


class Rooms:
    def __init__(self, key: bytes, state: Path):
        self.key, self.passphrase = key, passphrase(state)
        self.sessions: dict[bytes, Session] = {}        # by token
        self.rooms: dict[int, Room] = {}
        self.tickets: dict[bytes, int] = {}             # the way into a room, from the first request to the second
        self.last = 0

    async def connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter, first: bytes = b""):
        link = Link(writer)
        try:
            while True:
                head = first or await asyncio.wait_for(reader.readexactly(1), SILENCE)
                first = b""
                if head == b"\0":
                    writer.write(b"\0")
                    continue
                head += await asyncio.wait_for(reader.readexactly(3), SILENCE)
                kind, size = head[1], struct.unpack(">H", head[2:])[0]
                if head[0] >> 4 != 1 or kind != REQUEST or size < 32:
                    raise ConnectionError(f"not a request: {head.hex()}")
                self.request(link, head + await asyncio.wait_for(reader.readexactly(size - 4), SILENCE))
                await writer.drain()
        except (ConnectionError, asyncio.IncompleteReadError, asyncio.TimeoutError, OSError) as error:
            LOG.debug("chat: connection ended: %r", error)
        except Exception:  # one console's mistake must not stop the service
            LOG.exception("chat failed")
        finally:
            if link.member:
                self.leave(link, DISAPPEARED)
            writer.close()

    def request(self, link: Link, data: bytes):
        code, _, _, number, who, mark = struct.unpack_from(">HBBI4s16s", data, 4)
        LOG.debug("chat <- %04x %08x %s %s", code, number, who.hex(), "..." if code == 0x1002 else data[32:].hex())
        result, body, key = 0, b"", b""
        try:
            asked = fields(data[32:])
            values = dict(asked)
            if code == 0x1001:
                session, key = None, self.passphrase
            elif code == 0x1002:
                session = None
            elif code in (0x3200, 0x3201):  # the first request on a room's connection
                session = next((s for s in self.sessions.values() if s.secret == values.get(SESSION)), None)
            elif code >> 8 == 0x32:
                session = link.member and link.member.session
                key = link.room.key if link.room else b""
            else:
                session = self.sessions.get(who)
            if code not in (0x1001, 0x1002) and not session:
                raise Refused(NO_SESSION)
            key = key or (session.key if session else b"")
            if code != 0x1002 and not hmac.compare_digest(sign(data[:16] + bytes(16) + data[32:], key), mark):
                raise Refused(WRONG_PASSPHRASE if code == 0x1001 else INVALID_SIGNATURE)
            handler = self.HANDLERS.get(code)
            if not handler:
                raise Refused(UNAVAILABLE)
            body = handler(self, link, session, values, asked, number) or b""
        except Refused as error:
            result, = error.args
        except (struct.error, ValueError, IndexError):
            result = BAD_REQUEST
        LOG.info("chat: request %04x -> %#x, %d bytes", code, result, len(body))
        link.writer.write(packet(REPLY, code, result, number, who, body, key))

    # The service, its world, and logging in

    def server(self, *_) -> bytes:
        return field(0x1d, struct.pack(">HB", SERVER, 1))   # 1 is open (0x310664)

    def log_in(self, link: Link, _, values: dict[int, bytes], *__) -> bytes:
        proof, npid = values.get(0x11, b""), values.get(NPID, b"")
        if values.get(0x10, b"").rstrip(b"\0") != TITLE.encode() or not self.passphrase \
                or values.get(0x15, b"")[:16] != self.passphrase:
            raise Refused(WRONG_PASSPHRASE)
        if not ticket.genuine(proof, self.key) or len(npid) != 24 \
                or npid[:16].rstrip(b"\0").decode("latin-1").lower() != ticket.read(proof)["online_id"].lower():
            raise Refused(INVALID_TICKET)
        for old in [s for s in self.sessions.values() if s.renewed + 2 * LIFETIME < time.time()]:
            del self.sessions[old.token]
        session = Session(npid, values.get(NAME, b"")[:0x30], values.get(AVATAR, b"")[:0x7f])
        self.sessions[session.token] = session
        LOG.info("chat: login by %s", npid[:16].rstrip(b"\0").decode("latin-1"))
        return (field(0x14, session.token) + field(SESSION, session.secret) + field(0x22, session.key)
                + field(SESSION_KEY, session.secret) + field(0x74, struct.pack(">H", LIFETIME)))

    def renew(self, link: Link, session: Session, *_) -> bytes:
        session.renewed = time.time()
        return field(SESSION_KEY, session.secret)

    def worlds(self, *_) -> bytes:
        rooms = [room for room in self.rooms.values() if room.listed]
        return listing(LIST, 0x2a, [struct.pack(">HHIIHI", WORLD, 0, 0, 0, len(rooms), sum(len(r.members) for r in rooms))])

    # Rooms

    def search(self, link: Link, session: Session, values: dict[int, bytes], asked: list[tuple[int, bytes]], _) -> bytes:
        start, most = struct.unpack(">HH", values[4]) if 4 in values else (1, 20)
        wanted = [struct.unpack(">H", value)[0] for tag, value in asked if tag == ATTRIBUTE]
        found = [room for room in self.rooms.values() if room.listed and room.matches(asked)]
        page = found[max(start, 1) - 1:][:min(most, 20)]
        return listing(ENTRIES, ROOM, [room.entry(wanted) for room in page], struct.pack(">HH", start, len(found)))

    def way_in(self, link: Link, session: Session, values: dict[int, bytes], *_) -> bytes:
        """To make a room (without a number), or to join one: a ticket, and where to take it."""
        if struct.unpack(">H", values.get(WORLD_NUMBER, b"\0\0"))[0] != WORLD:
            raise Refused(NO_WORLD)
        if ROOM_NUMBER in values:
            number, = struct.unpack(">H", values[ROOM_NUMBER])
            room = self.rooms.get(number)
            if not room or not room.members:
                raise Refused(NO_ROOM)
        else:
            taken = {*self.rooms, *self.tickets.values()}
            number = next(n for n in (*range(self.last + 1, 0x10000), *range(1, self.last + 1)) if n not in taken)
            self.last = number
        while len(self.tickets) > 1000:
            del self.tickets[next(iter(self.tickets))]
        proof = secrets.token_bytes(16)
        self.tickets[proof] = number
        host = self.host()
        return (field(ROOM_NUMBER, struct.pack(">H", number)) + field(0x1f, bytes(4), field(HOSTS, host)) + field(TICKET, proof)
                + listing(LIST, HOSTS, [host]))

    @staticmethod
    def host() -> bytes:
        return struct.pack(">H", PORT) + field(9, HOST.encode())

    def hosts(self, *_) -> bytes:
        return listing(LIST, HOSTS, [self.host()])

    def create(self, link: Link, session: Session, values: dict[int, bytes], *_) -> bytes:
        room = Room(self.redeem(link, values))
        if room.number in self.rooms:
            raise Refused(BAD_REQUEST)
        room.flags, = struct.unpack(">I", values.get(FLAGS, bytes(4)))
        room.limit = min(MEMBERS, struct.unpack(">H", values.get(0x3f, b"\0\x10"))[0]) or 1
        room.password, room.locked = values.get(PASSWORD, b""), values.get(0x6a, bytes(8))
        room.inside = {tag: values[tag][10:] for tag in INTERNAL if tag in values}
        self.rooms[room.number] = room
        member = self.enter(link, session, room, values)
        room.owner = member.id
        LOG.info("chat: room %d is made, for %d members", room.number, room.limit)
        return self.keys(session, room) + room.data + field(ONE_MEMBER, member.describe(True))

    def join(self, link: Link, session: Session, values: dict[int, bytes], *_) -> bytes:
        room = self.rooms.get(self.redeem(link, values))
        if not room:
            raise Refused(NO_ROOM)
        if room.password and values.get(PASSWORD) != room.password:
            raise Refused(WRONG_PASSWORD)
        for old in [m for m in room.members.values() if m.session.npid[:16] == session.npid[:16]]:
            self.leave(old.link, DISAPPEARED)   # it lost its connection, and came back before that was noticed
        if room.number not in self.rooms:
            raise Refused(NO_ROOM)
        member = self.enter(link, session, room, values)
        room.tell(0x320c, member, field(ONE_MEMBER, member.describe(False)) + self.reason(values),
                  [m for m in room.members.values() if m is not member])
        LOG.info("chat: room %d has %d members", room.number, len(room.members))
        return (field(MEMBER, struct.pack(">H", member.id)) + self.keys(session, room) + room.data
                + listing(LIST, ONE_MEMBER, [m.describe(m.id == room.owner) for m in room.members.values()]))

    def redeem(self, link: Link, values: dict[int, bytes]) -> int:
        number = self.tickets.pop(values.get(TICKET, b""), None)
        if number is None or link.member:
            raise Refused(BAD_REQUEST)
        return number

    @staticmethod
    def enter(link: Link, session: Session, room: Room, values: dict[int, bytes]) -> Member:
        slot = next((n for n in range(1, room.limit + 1) if n << 4 | 1 not in room.members), None)
        if slot is None:
            raise Refused(ROOM_FULL)
        link.room, link.member = room, Member(session, link, slot, values)
        room.members[link.member.id] = link.member
        return link.member

    @staticmethod
    def keys(session: Session, room: Room) -> bytes:
        """The room's own key signs what follows. It is encrypted with the session's (0x2903a8)."""
        cipher = Cipher(algorithms.AES(session.key), modes.ECB()).encryptor()
        return field(ROOM_KEY, cipher.update(room.key)) + field(ROOM_TOKEN, room.token) + field(0x21, room.token)

    @staticmethod
    def reason(values: dict[int, bytes]) -> bytes:
        """A few bytes that the console adds for the others."""
        return field(REASON, values[REASON][:16]) if REASON in values else b""

    def describe(self, link: Link, session: Session, values: dict[int, bytes], *_):
        """What a search finds: once from the one who made the room, which opens it, and later from its owner."""
        if ROOM_TOKEN in values:
            room = next((r for r in self.rooms.values() if r.token == values[ROOM_TOKEN]), None)
        else:
            room = self.rooms.get(struct.unpack(">H", values.get(ROOM_NUMBER, b"\0\0"))[0])
        if not room:
            raise Refused(NO_ROOM)
        if room.members[room.owner].session is not session:
            raise Refused(FORBIDDEN)
        room.public.update({tag: value[:256] for tag, value in values.items() if tag in INTEGERS or tag in BINARIES})
        room.listed = True

    def agree(self, *_):
        """The console repeats to the directory what the room told it. This service is both."""

    # Inside a room

    def say(self, link: Link, session: Session, values: dict[int, bytes], number: int, code: int, tag: int) -> bytes:
        """A message for all, or for some slots. Its sender gets it as well: VSH shows only what comes in (0x2e6c9c sends
        it and keeps no copy, 0x2f3c68 adds it to the log)."""
        room, member, text = link.room, link.member, values[tag]
        if not 0 < len(text) <= MESSAGE_LIMIT:
            raise Refused(BAD_REQUEST)
        slots = values.get(SLOTS, room.slots)
        wanted = int.from_bytes(slots, "big")
        to = [m for m in room.members.values() if wanted >> 128 - 2 * (m.id >> 4) & 3]
        sender = dict(fields(values.get(SENDER, b"")))
        about = field(DATA, sender.get(DATA, b"\1")[:1]) + (session.user if NPID in sender else b"")
        room.tell(code, member, field(MEMBER, struct.pack(">H", member.id)) + (field(SLOTS, slots) if SLOTS in values else b"")
                  + field(tag, text) + field(SENDER, about) + (field(0x75, b"\0") if tag == CHAT else b""), to, number)
        return field(SLOTS, slots)

    def chat(self, link: Link, session: Session, values: dict[int, bytes], _, number: int) -> bytes:
        return self.say(link, session, values, number, 0x3209, CHAT) + field(0x75, b"\0")   # 2 would be "filtered" (0x299434)

    def message(self, link: Link, session: Session, values: dict[int, bytes], _, number: int) -> bytes:
        return self.say(link, session, values, number, 0x320b, MESSAGE)

    def go(self, link: Link, session: Session, values: dict[int, bytes], *_):
        self.leave(link, LEFT, self.reason(values))

    def target(self, link: Link, values: dict[int, bytes]) -> Member:
        """The member that an owner wants something of."""
        if link.member.id != link.room.owner:
            raise Refused(FORBIDDEN)
        target = link.room.members.get(struct.unpack(">H", values[MEMBER])[0]) if MEMBER in values else None
        if not target or target is link.member:
            raise Refused(NO_USER)
        return target

    def kick(self, link: Link, session: Session, values: dict[int, bytes], *_):
        self.leave(self.target(link, values).link, KICKED, self.reason(values))

    def grant(self, link: Link, session: Session, values: dict[int, bytes], *_):
        self.new_owner(link.room, self.target(link, values), GRANTED, self.reason(values))

    @staticmethod
    def new_owner(room: Room, member: Member, cause: int, reason: bytes = b"", to: list[Member] | None = None):
        old, room.owner = room.members[room.owner], member.id
        room.tell(0x3212, old, field(MEMBER, struct.pack(">H", member.id)) + field(NPID, member.session.npid)
                  + field(CAUSE, bytes([cause])) + reason, to)

    def leave(self, link: Link, cause: int, reason: bytes = b""):
        """The others learn who follows an owner first: both notifications name a member that is still there."""
        room, member = link.room, link.member
        link.room = link.member = None
        others = [m for m in room.members.values() if m is not member]
        if others and member.id == room.owner:
            if not room.flags & OWNER_FOLLOWS:
                room.tell(0x3213, member, field(CAUSE, bytes([cause])) + reason, others)
                for other in others:
                    other.link.room = other.link.member = None
                others = []
            else:
                self.new_owner(room, others[0], cause, to=others)
        room.tell(0x320f, member, field(MEMBER, struct.pack(">H", member.id)) + field(NPID, member.session.npid)
                  + field(CAUSE, bytes([cause])) + reason, [*others, member] if cause == KICKED else others)
        room.members.pop(member.id)
        LOG.info("chat: room %d has %d members", room.number, len(others))
        if not others:
            self.rooms.pop(room.number, None)

    HANDLERS = {0x1001: server, 0x1002: log_in, 0x1003: renew, 0x1008: worlds,
                0x1200: search, 0x120c: search, 0x1209: way_in, 0x2001: hosts,
                0x3200: create, 0x1202: describe, 0x1207: describe, 0x3201: join, 0x1203: agree, 0x1204: agree, 0x1205: agree,
                0x120b: agree, 0x3208: chat, 0x320a: message, 0x3202: go, 0x3210: grant, 0x3211: kick}
