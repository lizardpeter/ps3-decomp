#!/usr/bin/env python3
"""Accounts of the project's own PlayStation Network service.

    accounts.py add ONLINE_ID [--region us] [--state DIR] [--registry work/flash2/etc/xRegistry.sys] [--user 1]

makes an account and, with --registry, writes it into the settings of a console user, like signing in once with a
new account would. VSH then signs in by itself. The password is random and is worth nothing anywhere else."""

from __future__ import annotations

import argparse
import json
import re
import secrets
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_STATE = ROOT / "work" / "psn"
ONLINE_ID = re.compile(r"[A-Za-z][A-Za-z0-9_-]{2,15}\Z")


class Accounts:
    def __init__(self, state: Path):
        self.path = state / "accounts.json"
        self.items: dict[str, dict] = json.loads(self.path.read_text()) if self.path.exists() else {}

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(json.dumps(self.items, indent=2) + "\n")

    def add(self, online_id: str, region: str = "us", language: int = 1) -> dict:
        if not ONLINE_ID.match(online_id):
            raise ValueError("an Online ID has 3 to 16 letters, digits, - or _, and starts with a letter")
        if any(item["online_id"].lower() == online_id.lower() for item in self.items.values()):
            raise ValueError(f"{online_id} exists already")
        login = f"{online_id.lower()}@psn.invalid"
        self.items[login] = {"online_id": online_id, "password": secrets.token_hex(8), "region": region, "language": language,
                             "account_id": secrets.randbits(60) | 1 << 60, "birth": "1990-01-01", "created": int(time.time()),
                             "friends": []}
        self.save()
        return {"login": login, **self.items[login]}

    def check(self, login: str, password: str) -> dict | None:
        item = self.items.get(login.lower())
        return {"login": login.lower(), **item} if item and secrets.compare_digest(item["password"], password) else None

    def by_online_id(self, online_id: str) -> dict | None:
        for login, item in self.items.items():
            if item["online_id"].lower() == online_id.lower():
                return {"login": login, **item}
        return None

    def change(self, online_id: str, **values):
        for item in self.items.values():
            if item["online_id"].lower() == online_id.lower():
                item.update(values)
        self.save()

    def befriend(self, online_id: str, friend: str):
        """One side of a friendship. Two people are friends when both sides are there."""
        friends = self.by_online_id(online_id)["friends"]
        if friend not in friends:
            self.change(online_id, friends=[*friends, friend])

    def unfriend(self, online_id: str, friend: str):
        for one, other in ((online_id, friend), (friend, online_id)):
            self.change(one, friends=[name for name in self.by_online_id(one)["friends"] if name != other])

    def keep_message(self, online_id: str, text: str, limit: int):
        """For somebody who isn't online."""
        self.change(online_id, waiting=[*self.by_online_id(online_id).get("waiting", []), text][-limit:])

    def take_messages(self, online_id: str) -> list[str]:
        waiting = self.by_online_id(online_id).get("waiting", [])
        if waiting:
            self.change(online_id, waiting=[])
        return waiting


def provision(account: dict, registry_path: Path, user: int):
    """Writes the account into a user's settings."""
    sys.path.insert(0, str(ROOT / "tools"))
    from xregistry import Registry
    registry = Registry(registry_path.read_bytes())
    base = f"/setting/user/{user:08d}/npaccount/"
    registry.set_text(base + "loginid", account["login"])
    registry.set_text(base + "password", account["password"])
    registry.set_text(base + "accountid", f"{account['account_id']:016x}")
    registry.set(base + "autoSignInEnable", 1)
    registry_path.write_bytes(registry.data)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("add", "list"))
    parser.add_argument("online_id", nargs="?")
    parser.add_argument("--region", default="us")
    parser.add_argument("--state", type=Path, default=DEFAULT_STATE)
    parser.add_argument("--registry", type=Path, help="xRegistry.sys to write the account into; VSH must not be running")
    parser.add_argument("--user", type=int, default=1)
    args = parser.parse_args()
    accounts = Accounts(args.state)
    if args.command == "list":
        for login, item in accounts.items.items():
            print(f"{item['online_id']}  {login}  region {item['region']}")
        return
    if not args.online_id:
        parser.error("add needs an Online ID")
    try:
        account = accounts.by_online_id(args.online_id) if args.registry else None
        account = account or accounts.add(args.online_id, args.region)
        if args.registry:
            provision(account, args.registry, args.user)
    except (ValueError, KeyError, OSError) as error:
        parser.exit(1, f"{error}\n")
    print(f"{account['online_id']} is ready" + (f", and user {args.user} signs in with it" if args.registry else ""))


if __name__ == "__main__":
    main()
