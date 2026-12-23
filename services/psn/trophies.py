"""Trophies: what each account has earned, by title.

VSH asks a status document for the name of the trophy server (0x21920c), and np_trophy_plugin.sprx sends it `nptrophy`
documents and reads the same kind back (0x45944 there). A console uploads what it has with `sync_trophies` and gets the
title's whole list, so that two consoles of one account end up the same."""

from __future__ import annotations

import re
import xml.etree.ElementTree as ET
from datetime import datetime, timezone

from community import document, failure, jid, who

HOST = "trophy.us.np.community.playstation.net"
GRADES = {"0": ("bronze", 15), "1": ("silver", 30), "2": ("gold", 90), "3": ("platinum", 180)}
TITLE = re.compile(r"NP[A-Z]{2}\d{5}_\d\d")
EVERY = 1000


def level_start(level: int) -> int:
    """The points at which a level begins on this console."""
    first = [0, 200, 600, 1200, 2400, 4000, 6000, 8000, 10000, 12000, 14000, 16000]
    if level <= 12:
        return first[level - 1]
    return 16000 + 8000 * (min(level, 26) - 12) + 10000 * max(0, level - 26)


def counts(trophies: list[dict]) -> dict[str, str]:
    return {name: str(sum(t["type"] == kind for t in trophies)) for kind, (name, _) in reversed(GRADES.items())}


def text(parent: ET.Element, tag: str, value, **attributes) -> ET.Element:
    child = ET.SubElement(parent, tag, attributes)
    child.text = str(value)
    return child


def newest(trophies: list[dict]) -> str:
    return max((t["time"] for t in trophies), default="")


def summary(parent: ET.Element, account: dict):
    """One player's points, level and totals."""
    everything = [t for title in account.get("trophies", {}).values() for t in title.values()]
    points, level = sum(GRADES[t["type"]][1] for t in everything), 1
    while level < 100 and points >= level_start(level + 1):
        level += 1
    info = ET.SubElement(parent, "info", jid=jid(account))
    text(info, "point", points)
    text(info, "level", level, base=str(level_start(level)), next=str(level_start(min(level + 1, 100))))
    ET.SubElement(info, "types", counts(everything))


def title_info(parent: ET.Element, name: str, trophies: dict[str, dict], each: bool):
    info = ET.SubElement(parent, "info", npcommid=name, hidden="false")
    ET.SubElement(info, "types", counts(list(trophies.values())))
    if trophies:
        text(info, "last-updated", newest(list(trophies.values())))
    if each:
        earned = ET.SubElement(info, "trophies")
        for number, trophy in sorted(trophies.items(), key=lambda item: int(item[0])):
            text(earned, "trophy", trophy["time"], id=number, type=trophy["type"])


def number(root: ET.Element, tag: str, default: int) -> int:
    value = root.findtext(tag) or ""
    return min(int(value), EVERY) if value.isdecimal() else default


def valid_time(value: str) -> bool:
    try:
        return datetime.fromisoformat(value.replace("Z", "+00:00")).astimezone(timezone.utc).year >= 2006
    except (ValueError, OverflowError):
        return False


def merge(account: dict, root: ET.Element, store) -> list[str]:
    """Adds what the console has. A trophy that is already known keeps its first time."""
    owned = {name: dict(title) for name, title in account.get("trophies", {}).items()}
    names = []
    for info in root.findall("list/info"):
        name = info.get("npcommid", "")
        if not TITLE.fullmatch(name):
            continue
        names.append(name)
        title = owned.setdefault(name, {})
        for trophy in info.findall("trophies/trophy"):
            ident, kind, time = trophy.get("id", ""), trophy.get("type"), (trophy.text or "").strip()
            if not (ident.isdecimal() and int(ident) < 128 and kind in GRADES and valid_time(time)):
                continue
            known = title.get(str(int(ident)))
            if not known or time < known["time"]:
                title[str(int(ident))] = {"type": kind, "time": time}
    store.change(account["online_id"], trophies=owned)
    return names


def reply(call: str, root: ET.Element, account: dict, store) -> ET.Element | None:
    out = ET.Element("nptrophy", result="00")
    # Another player can be named; without one it is about the account itself.
    targets = [store.by_online_id((e.text or "").partition("@")[0]) for e in root.iter("jid")]
    targets = [t for t in targets if t] or ([] if root.find(".//jid") is not None else [account])
    start, most = max(1, number(root, "start", 1)), number(root, "max", EVERY)
    names = [info.get("npcommid", "") for info in root.findall("list/info")]

    if call == "get_multi_user_info":
        found = ET.SubElement(out, "list")
        for target in targets:
            summary(found, target)
        return out
    if call == "set_privacy_level":
        store.change(account["online_id"], trophy_privacy=number(root, "level", 0))
        return out
    if call == "get_privacy_level":
        text(out, "level", account.get("trophy_privacy", 0))
        return out
    if call == "set_title_setting":
        return out
    if call == "sync_trophies":
        names = merge(account, root, store)
        targets = [store.by_online_id(account["online_id"])]
    owned = targets[0].get("trophies", {}) if targets else {}
    if call == "get_latest_trophies":
        recent = [(t["time"], name, number_) for name, title in owned.items() for number_, t in title.items()]
        earned = ET.SubElement(out, "trophies")
        for time, name, ident in sorted(recent, reverse=True)[start - 1:start - 1 + most]:
            text(earned, "trophy", time, npcommid=name, id=ident, type=owned[name][ident]["type"])
        return out
    if call in ("get_title_list", "get_modified_title"):
        since = root.findtext("since") or ""
        titles = sorted((n for n, t in owned.items() if newest(list(t.values())) >= since),
                        key=lambda n: newest(list(owned[n].values())), reverse=True)
        text(out, "title", len(titles))
        names, each = titles[start - 1:start - 1 + most], False
    elif call in ("sync_trophies", "get_trophies", "get_title_status"):
        each = call != "get_title_status"
    else:
        return None
    found = ET.SubElement(out, "list")
    for name in names:
        if name in owned:
            title_info(found, name, owned[name], each)
    return out


def status(path: str) -> bytes | None:
    """Where the services are, and that they are open. VSH looks for the service's tag below the root."""
    top = ET.Element("np")
    if path == "/np/resource/trophy/trophy-status.xml":
        root = ET.SubElement(top, "nptrophy", status="alive")
        ET.SubElement(root, "trophy-fqdn").text = HOST
        ET.SubElement(root, "interval").text = "86400"
    elif path == "/np/resource/friendlist/friendlist-status.xml":
        root = ET.SubElement(top, "npfriend")
        ET.SubElement(root, "update", status="alive")
        ET.SubElement(root, "view", status="alive")
    elif path.startswith("/np/resource/basic/") and path.endswith("_searchjid.xml"):
        region = path.rpartition("/")[2].removesuffix("_searchjid.xml")
        root = ET.SubElement(top, "searchjid")
        ET.SubElement(root, "searchjid-fqdn").text = f"getprof.{region}.np.community.playstation.net"
    else:
        return None
    return document(top)


def answer(request, store, key: bytes) -> tuple[int, bytes, str] | None:
    # A title's names and pictures are asked with GET, from trophy01. This service does not have them.
    if request.method != "POST" or not request.path.startswith("/trophy/"):
        return None
    try:
        root = ET.fromstring(request.body)
    except ET.ParseError:
        return 400, b"", "text/plain"
    account = who(root, store, key)
    result = reply(request.path.rpartition("/")[2].removesuffix("_privacy"), root, account, store) if account else None
    return 200, document(result) if result is not None else failure("nptrophy", "01"), "text/xml;charset=UTF-8"
