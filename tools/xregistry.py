#!/usr/bin/env python3
"""Read and change settings in a guest xRegistry.sys.

    xregistry.py FILE                                   list every value
    xregistry.py FILE /setting/display/0/modeid         print one value
    xregistry.py FILE --set /setting/display/0/port=1   change an integer
    xregistry.py FILE --hdmi auto                       select the HDMI output

The display keys are bitmasks, as read by the VSH video-out manager:

    port    1 = HDMI, 4 = AV Multi, 0xff = detect. 0x44e6dc enables each output.
    modeid  modes the output may use, 0 = whatever the monitor's EDID offers.
            0x6fded4 maps each bit to EDID resolution bits.
"""
import argparse
from pathlib import Path
import struct

NAMES = 0x10
VALUES = 0x10000
SIZE = 0x40000
VALUES_END = b"\xaa\xbb\xcc\xdd\xee"
VALUE = struct.Struct(">HHHHB")  # flags, name offset, checksum, length, type
CHECKSUM_SEED = 0x10fa
INTEGER = 1
DISPLAY = "/setting/display/0/"

# modeid bits at 60 Hz. The 50 Hz modes are the same bits shifted left by 8.
MODES = {"480i": 0x01, "480p": 0x02, "1080i": 0x10, "720p": 0x20, "1080p": 0x40}


def checksum(data):
    """CRC-16/CCITT as computed at 0x537318. The VSH rejects records that fail it."""
    crc = CHECKSUM_SEED
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = (crc << 1 ^ (0x1021 if crc & 0x8000 else 0)) & 0xffff
    return crc


class Registry:
    def __init__(self, data):
        if len(data) != SIZE:
            raise ValueError("not an xRegistry.sys")
        self.data = bytearray(data)
        self.values = {}
        position = VALUES
        while self.data[position:position + len(VALUES_END)] != VALUES_END:
            _, name, _, length, kind = VALUE.unpack_from(self.data, position)
            stored, size = struct.unpack_from(">HH", self.data, NAMES + name)
            key = bytes(self.data[NAMES + name + 5:NAMES + name + 5 + size])
            if checksum(key) != stored or self.record_checksum(position) != self.stored_checksum(position):
                raise ValueError(f"damaged record at {position:#x}")
            self.values[key.decode("ascii")] = (kind, position, length)
            position += VALUE.size + length + 1

    def stored_checksum(self, position):
        return VALUE.unpack_from(self.data, position)[2]

    def record_checksum(self, position):
        length = VALUE.unpack_from(self.data, position)[3]
        record = bytearray(self.data[position:position + VALUE.size + length + 1])
        record[4:6] = bytes(2)
        return checksum(record)

    def get(self, key):
        kind, position, length = self.values[key]
        offset = position + VALUE.size
        raw = bytes(self.data[offset:offset + length])
        return int.from_bytes(raw, "big") if kind == INTEGER else raw

    def set(self, key, value):
        kind, position, length = self.values[key]
        offset = position + VALUE.size
        if kind != INTEGER:
            raise ValueError(f"{key} is not an integer")
        self.data[offset:offset + length] = value.to_bytes(length, "big")
        struct.pack_into(">H", self.data, position + 4, self.record_checksum(position))

    def set_text(self, key, value):
        """Changes a string of fixed size. The rest of its space is filled with zeros."""
        kind, position, length = self.values[key]
        data = value.encode("utf-8")
        if kind == INTEGER or len(data) >= length:
            raise ValueError(f"{key} has no room for {len(data)} bytes of text")
        offset = position + VALUE.size
        self.data[offset:offset + length] = data.ljust(length, b"\0")
        struct.pack_into(">H", self.data, position + 4, self.record_checksum(position))


def assignment(text):
    key, _, value = text.rpartition("=")
    if not key:
        raise argparse.ArgumentTypeError("expected KEY=VALUE")
    return key, int(value, 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("file", type=Path)
    parser.add_argument("key", nargs="?")
    parser.add_argument("--set", type=assignment, action="append", default=[], metavar="KEY=VALUE")
    parser.add_argument("--hdmi", choices=("auto", *MODES),
                        help="use the HDMI output, in one mode or in the best mode of the monitor")
    args = parser.parse_args()
    try:
        registry = Registry(args.file.read_bytes())
    except (OSError, ValueError) as error:
        parser.exit(1, f"{args.file}: {error}\n")
    changes = list(args.set)
    if args.hdmi:
        changes += [(DISPLAY + "port", 1), (DISPLAY + "modeid", MODES.get(args.hdmi, 0))]
    try:
        for key, value in changes:
            registry.set(key, value)
        if changes:
            args.file.write_bytes(registry.data)
        shown = [args.key] if args.key else [key for key, _ in changes] or sorted(registry.values)
        for key in shown:
            value = registry.get(key)
            print(f"{key} = {value:#x}" if isinstance(value, int) else f"{key} = {value!r}")
    except KeyError as error:
        parser.exit(1, f"{args.file} has no {error.args[0]}\n")


if __name__ == "__main__":
    main()
