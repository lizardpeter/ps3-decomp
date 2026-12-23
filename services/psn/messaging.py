"""Friends, presence and messages: XMPP (RFC 3920 and 3921) with NP-TICKET-AUTH as the login.

VSH's client starts TLS at once, logs in with its ticket, and binds a resource. Its friends are a roster, and the
list of blocked players is a privacy list."""

from __future__ import annotations

import asyncio
import base64
import binascii
import logging
import secrets
import xml.etree.ElementTree as ET

import ticket
from community import jid

LOG = logging.getLogger("psn")
CLIENT, STREAM = "jabber:client", "http://etherx.jabber.org/streams"
SASL, BIND = "urn:ietf:params:xml:ns:xmpp-sasl", "urn:ietf:params:xml:ns:xmpp-bind"
SESSION = "urn:ietf:params:xml:ns:xmpp-session"
ROSTER, PRIVACY, STANZAS = "jabber:iq:roster", "jabber:iq:privacy", "urn:ietf:params:xml:ns:xmpp-stanzas"
MECHANISM = "NP-TICKET-AUTH"
PRIVACY_CHANGE = "http://playstation.net/np/rt/iq/privacy"
STANZA_LIMIT = 1 << 20
STORED_LIMIT = 100


def write(element: ET.Element, parent: str = CLIENT) -> str:
    """Like ET.tostring, but with default namespaces, which is how VSH's parser wants them."""
    namespace, _, name = element.tag.rpartition("}")
    namespace = namespace[1:] or parent
    out = [f"<{name}"]
    if namespace != parent:
        out.append(f" xmlns='{escape(namespace)}'")
    for key, value in element.attrib.items():
        out.append(f" {key.replace('{http://www.w3.org/XML/1998/namespace}', 'xml:')}='{escape(value)}'")
    inside = escape(element.text or "") + "".join(write(child, namespace) + escape(child.tail or "") for child in element)
    return "".join(out) + (f">{inside}</{name}>" if inside else "/>")


def escape(text: str) -> str:
    for old, new in (("&", "&amp;"), ("<", "&lt;"), (">", "&gt;"), ("'", "&apos;"), ('"', "&quot;")):
        text = text.replace(old, new)
    return text


def bare(address: str) -> str:
    return address.partition("/")[0].lower()


class Session:
    """One console's connection."""

    def __init__(self, hub: "Hub", writer: asyncio.StreamWriter):
        self.hub, self.writer = hub, writer
        self.account: dict | None = None
        self.resource = ""
        self.presence: ET.Element | None = None
        self.opened = False

    @property
    def address(self) -> str:
        return f"{jid(self.account)}/{self.resource}"

    def send(self, text: str):
        LOG.debug("messaging -> %s", text)
        self.writer.write(text.encode())

    def open(self, element: ET.Element):
        domain = element.get("to", "a1.us.np.playstation.net")
        self.send(f"<?xml version='1.0'?><stream:stream xmlns='{CLIENT}' xmlns:stream='{STREAM}' from='{escape(domain)}' "
                  f"id='{secrets.token_hex(8)}' version='1.0'><stream:features>"
                  + (f"<bind xmlns='{BIND}'/><session xmlns='{SESSION}'/>" if self.account else
                     f"<mechanisms xmlns='{SASL}'><mechanism>{MECHANISM}</mechanism></mechanisms>") + "</stream:features>")

    def log_in(self, element: ET.Element) -> bool:
        try:
            data = base64.b64decode(element.findtext(f"{{{SASL}}}ticket", ""))
            if ticket.genuine(data, self.hub.key):
                self.account = self.hub.store.by_online_id(ticket.read(data)["online_id"])
        except (binascii.Error, ValueError):
            pass
        LOG.info("messaging: login by %s: %s", element.get("mechanism"), self.account["online_id"] if self.account else "refused")
        self.send(f"<success xmlns='{SASL}'/>" if self.account else f"<failure xmlns='{SASL}'><not-authorized/></failure>")
        return self.account is not None


class Hub:
    def __init__(self, store, key: bytes):
        self.store, self.key = store, key
        self.sessions: dict[str, Session] = {}      # by bare address

    async def connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        session = Session(self, writer)
        try:
            await self.converse(session, reader)
        except (ConnectionError, asyncio.IncompleteReadError, OSError, ET.ParseError) as error:
            LOG.info("messaging: connection ended: %r", error)
        except Exception:  # one console's mistake must not stop the service
            LOG.exception("messaging failed")
        finally:
            self.leave(session)
            writer.close()

    async def converse(self, session: Session, reader: asyncio.StreamReader):
        parser, depth, size = ET.XMLPullParser(("start", "end")), 0, 0
        while data := await reader.read(65536):
            if data == b"\n":
                # Sent every 40 s (0x1ce200). The console expects the same back (0x1cbfd0): it leaves after 120 s of silence.
                session.send("\n")
            LOG.debug("messaging <- %r", data[:3000])
            size += len(data)
            if size > STANZA_LIMIT:
                raise ValueError("a stanza is too long")
            # A new stream follows a login, in the same connection.
            if depth == 1 and data.lstrip().startswith(b"<?xml") or depth == 0:
                parser, depth = ET.XMLPullParser(("start", "end")), 0
            parser.feed(data)
            root = None
            for event, element in parser.read_events():
                if event == "start":
                    depth += 1
                    if depth == 1:
                        root = element
                        session.open(element)
                    continue
                depth -= 1
                if depth == 0:  # signing off: the console waits for the same from this side
                    self.leave(session)
                    session.send("</stream:stream>")
                    await session.writer.drain()
                    return
                if depth == 1:
                    size = 0
                    self.stanza(session, element)
            await session.writer.drain()

    def stanza(self, session: Session, element: ET.Element):
        namespace, _, name = element.tag[1:].partition("}")
        if name == "auth" and namespace == SASL:
            session.log_in(element)
        elif not session.account:
            raise ConnectionError("not logged in")
        elif name == "iq":
            self.query(session, element)
        elif name == "presence":
            self.change_presence(session, element)
        elif name == "message":
            self.message(session, element)

    # Queries

    def query(self, session: Session, element: ET.Element):
        kind, child = element.get("type"), element[0] if len(element) else None
        if kind not in ("get", "set"):
            return
        if element.get("to") and bare(element.get("to")) in self.sessions and bare(element.get("to")) != bare(session.address):
            self.route(session, element)
            return
        handlers = {(BIND, "set"): self.bind, (SESSION, "set"): self.begin, (ROSTER, "get"): self.roster, (ROSTER, "set"): self.change_roster,
                    (PRIVACY, "get"): self.privacy, (PRIVACY, "set"): self.change_privacy,
                    (PRIVACY_CHANGE, "set"): self.change_blocked}
        namespace = child.tag[1:].partition("}")[0] if child is not None else ""
        handler = handlers.get((namespace, kind))
        reply = ET.Element(f"{{{CLIENT}}}iq", type="result", id=element.get("id", ""))
        if handler:
            answer = handler(session, child)
            if answer is not None:
                reply.append(answer)
        else:
            LOG.info("messaging: no answer for %s %s", kind, child.tag if child is not None else "an empty query")
            reply.set("type", "error")
            error = ET.SubElement(reply, f"{{{CLIENT}}}error", type="cancel", code="501")
            ET.SubElement(error, f"{{{STANZAS}}}feature-not-implemented")
        if session.resource:
            reply.set("to", session.address)
        session.send(write(reply))
        if handler == self.begin:
            for stored in self.store.take_messages(session.account["online_id"]):
                session.send(stored)

    def bind(self, session: Session, child: ET.Element) -> ET.Element:
        session.resource = child.findtext(f"{{{BIND}}}resource") or secrets.token_hex(4)
        old = self.sessions.get(bare(session.address))
        if old and old is not session:
            old.send(f"<stream:error><conflict xmlns='urn:ietf:params:xml:ns:xmpp-streams'/></stream:error></stream:stream>")
            self.leave(old)
            old.writer.close()
        self.sessions[bare(session.address)] = session
        LOG.info("messaging: %s is online", session.address)
        answer = ET.Element(f"{{{BIND}}}bind")
        ET.SubElement(answer, f"{{{BIND}}}jid").text = session.address
        return answer

    def begin(self, session: Session, _):
        """The console asks for its session after the binding. What was kept for it follows."""

    def item(self, account: dict, friend: str) -> dict[str, str] | None:
        """A roster entry: friends, or a request that one of the two has yet to answer."""
        other = self.store.by_online_id(friend)
        if not other:
            return None
        mine, theirs = friend in account["friends"], account["online_id"] in other["friends"]
        entry = {"jid": jid(other), "subscription": "both" if mine and theirs else "none"}
        if mine and not theirs:
            entry["ask"] = "subscribe"
        return entry

    def roster(self, session: Session, _) -> ET.Element:
        answer = ET.Element(f"{{{ROSTER}}}query")
        for friend in self.store.by_online_id(session.account["online_id"])["friends"]:
            if entry := self.item(self.store.by_online_id(session.account["online_id"]), friend):
                ET.SubElement(answer, f"{{{ROSTER}}}item", entry)
        return answer

    def push(self, owner: str, friend: str, removed: bool = False):
        """Tells a console that is online about one changed entry."""
        account = self.store.by_online_id(owner)
        session = self.sessions.get(bare(jid(account)))
        other = self.store.by_online_id(friend)
        if session and other:
            entry = {"jid": jid(other), "subscription": "remove"} if removed else self.item(account, friend)
            iq = ET.Element(f"{{{CLIENT}}}iq", type="set", id=secrets.token_hex(4), to=session.address)
            ET.SubElement(ET.SubElement(iq, f"{{{ROSTER}}}query"), f"{{{ROSTER}}}item", entry)
            session.send(write(iq))

    def change_roster(self, session: Session, child: ET.Element):
        mine = session.account["online_id"]
        for item in child:
            friend = self.store.by_online_id(item.get("jid", "").partition("@")[0])
            if not friend:
                continue
            if item.get("subscription") == "remove":
                self.store.unfriend(mine, friend["online_id"])
                self.push(mine, friend["online_id"], removed=True)
                self.push(friend["online_id"], mine, removed=True)
            else:
                self.push(mine, friend["online_id"])

    def privacy(self, session: Session, child: ET.Element) -> ET.Element:
        blocked = self.store.by_online_id(session.account["online_id"]).get("blocked", [])
        answer = ET.Element(f"{{{PRIVACY}}}query")
        wanted = child.find(f"{{{PRIVACY}}}list")
        if wanted is None:
            ET.SubElement(answer, f"{{{PRIVACY}}}default", name="block")
            ET.SubElement(answer, f"{{{PRIVACY}}}list", name="block")
            return answer
        entries = ET.SubElement(answer, f"{{{PRIVACY}}}list", name=wanted.get("name", "block"))
        for order, name in enumerate(blocked, 1):
            if other := self.store.by_online_id(name):
                ET.SubElement(entries, f"{{{PRIVACY}}}item", type="jid", value=jid(other), action="deny", order=str(order))
        return answer

    def change_privacy(self, session: Session, child: ET.Element):
        entries = child.find(f"{{{PRIVACY}}}list")
        if entries is not None:
            names = [item.get("value", "").partition("@")[0] for item in entries if item.get("action") == "deny"]
            self.store.change(session.account["online_id"], blocked=[n for n in names if self.store.by_online_id(n)])

    def change_blocked(self, session: Session, child: ET.Element):
        """The Block List's menu names only the player that it adds or removes (0x1bc7ec)."""
        mine = session.account["online_id"]
        blocked = list(self.store.by_online_id(mine).get("blocked", []))
        for item in child.iter(f"{{{PRIVACY_CHANGE}}}item"):
            other = self.store.by_online_id(item.get("value", "").partition("@")[0])
            if not other:
                continue
            blocked = [name for name in blocked if name.lower() != other["online_id"].lower()]
            if item.get("action") == "deny":
                blocked.append(other["online_id"])
        self.store.change(mine, blocked=blocked)

    # Presence

    def friends_online(self, online_id: str) -> list[Session]:
        account = self.store.by_online_id(online_id)
        both = [f for f in account["friends"] if online_id in (self.store.by_online_id(f) or {"friends": []})["friends"]]
        return [s for f in both if (s := self.sessions.get(bare(jid(self.store.by_online_id(f)))))]

    def change_presence(self, session: Session, element: ET.Element):
        kind, to = element.get("type"), element.get("to")
        mine = session.account["online_id"]
        if to and kind in ("subscribe", "subscribed", "unsubscribe", "unsubscribed"):
            friend = self.store.by_online_id(to.partition("@")[0])
            if not friend or mine in friend.get("blocked", []):
                return
            other = friend["online_id"]
            if kind in ("subscribe", "subscribed"):
                self.store.befriend(mine, other)
            else:
                self.store.unfriend(mine, other)
            self.push(mine, other)
            self.push(other, mine)
            self.route(session, element, store=kind == "subscribe")
            if kind == "subscribed" and (there := self.sessions.get(bare(jid(friend)))):
                self.show(session, there)
                self.show(there, session)
            return
        if to:
            self.route(session, element)
            return
        first = session.presence is None
        session.presence = None if kind == "unavailable" else element
        for friend in self.friends_online(mine):
            self.show(session, friend)
            if first:
                self.show(friend, session)

    @staticmethod
    def show(source: Session, target: Session):
        """Tells one console how the other one is."""
        presence = ET.Element(f"{{{CLIENT}}}presence")
        if source.presence is None:
            presence.set("type", "unavailable")
        else:
            presence.attrib.update(source.presence.attrib)
            presence.extend(list(source.presence))
        presence.set("from", source.address)
        presence.set("to", target.address)
        target.send(write(presence))

    def leave(self, session: Session):
        if session.account and session.resource and self.sessions.get(bare(session.address)) is session:
            del self.sessions[bare(session.address)]
            session.presence = None
            for friend in self.friends_online(session.account["online_id"]):
                self.show(session, friend)
            LOG.info("messaging: %s is offline", session.address)

    # Messages

    def route(self, session: Session, element: ET.Element, store: bool = False):
        account = self.store.by_online_id(element.get("to", "").partition("@")[0])
        if not account or session.account["online_id"] in account.get("blocked", []):
            return
        element.set("from", session.address)
        text = write(element)
        if target := self.sessions.get(bare(jid(account))):
            target.send(text)
        elif store:
            self.store.keep_message(account["online_id"], text, STORED_LIMIT)

    def message(self, session: Session, element: ET.Element):
        LOG.info("messaging: message from %s to %s", session.account["online_id"], element.get("to"))
        self.route(session, element, store=element.get("type") not in ("groupchat", "error"))
