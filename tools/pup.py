#!/usr/bin/env python3
"""Verify and inventory the pinned retail PS3 firmware."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import tarfile
import tempfile
import urllib.request

FIRMWARE = Path(__file__).resolve().parents[1] / "firmware" / "4.93-retail.json"
HEADER = struct.Struct(">8s5Q")
ENTRY = struct.Struct(">4Q")
VERSION = 0x100
UPDATE_ARCHIVE = 0x300


def verify(source, manifest):
    size = source.seek(0, 2)
    source.seek(0)
    digest = hashlib.file_digest(source, "sha256").hexdigest()
    if size != manifest["size"] or digest != manifest["sha256"]:
        raise ValueError(f"firmware does not match the pin ({size} bytes, SHA-256 {digest})")
    source.seek(0)
    return digest


def download(path, manifest):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temp:
        temp_path = Path(temp.name)
    try:
        with urllib.request.urlopen(manifest["url"], timeout=60) as response:
            with temp_path.open("w+b") as output:
                shutil.copyfileobj(response, output)
                verify(output, manifest)
        temp_path.replace(path)
    finally:
        temp_path.unlink(missing_ok=True)


def read_index(source, size):
    magic, package, image, count, start, length = HEADER.unpack(source.read(HEADER.size))
    if magic != b"SCEUF\0\0\0" or package != 1:
        raise ValueError("unsupported PUP header")
    if start + length != size or HEADER.size + count * ENTRY.size * 2 + 32 > start:
        raise ValueError("invalid PUP header or data length")
    entries = {}
    for _ in range(count):
        section, offset, length, _ = ENTRY.unpack(source.read(ENTRY.size))
        if section in entries or offset < start or offset + length > size:
            raise ValueError(f"invalid or duplicate PUP section {section:#x}")
        entries[section] = {"offset": offset, "size": length}
    end = start
    for entry in sorted(entries.values(), key=lambda item: item["offset"]):
        if entry["offset"] < end:
            raise ValueError("overlapping PUP sections")
        end = entry["offset"] + entry["size"]
    return image, entries


def read_update_members(source, entry, output):
    start = entry["offset"]
    end = start + entry["size"]
    source.seek(start)
    members = []
    if output is not None:
        output.mkdir(parents=True, exist_ok=True)
    with tarfile.open(fileobj=source, mode="r:") as archive:
        for member in archive:
            name = Path(member.name)
            offset = member.offset_data
            if not member.isfile() or name.name != member.name or not name.name:
                raise ValueError(f"unexpected update archive entry {member.name!r}")
            if offset < start or offset + member.size > end:
                raise ValueError(f"update archive member outside its section: {name}")
            members.append({"name": name.name, "offset": offset, "size": member.size})
            if output is not None:
                with archive.extractfile(member) as data, (output / name).open("xb") as target:
                    shutil.copyfileobj(data, target)
    return members


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pup", type=Path)
    parser.add_argument("--download", action="store_true", help="fetch the pin if the input is missing")
    parser.add_argument("--extract-update", type=Path, help="write inner packages to a fresh directory")
    args = parser.parse_args()
    manifest = json.loads(FIRMWARE.read_text(encoding="utf-8"))
    try:
        if args.download and not args.pup.exists():
            download(args.pup, manifest)
        with args.pup.open("rb") as source:
            digest = verify(source, manifest)
            image, entries = read_index(source, manifest["size"])
            version = entries[VERSION]
            source.seek(version["offset"])
            release = source.read(version["size"]).decode("ascii").strip()
            if release != manifest["version"]:
                raise ValueError(f"unexpected firmware version {release!r}")
            members = read_update_members(source, entries[UPDATE_ARCHIVE], args.extract_update)
    except (OSError, ValueError, KeyError, struct.error, tarfile.TarError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps({
        "version": release,
        "sha256": digest,
        "image_version": image,
        "sections": {f"{key:#05x}": value for key, value in entries.items()},
        "update_members": members,
    }, indent=2))


if __name__ == "__main__":
    main()
