#!/usr/bin/env python3
"""Inspect the 4.93 VSH descriptor, startup code, and module tables."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

from capstone import CS_ARCH_PPC, CS_MODE_64, CS_MODE_BIG_ENDIAN, Cs
from elftools.elf.elffile import ELFFile

VSH_SHA256 = "54f6216dd498da243132377b830fa17c74cbe564ec8b8ebd40c0a2b071a525fa"
LV2_SHA256 = "d7f9d4de3683a18bafb9669b10413cb5580bd38f1045b1021b98bdcf625d6121"

# Measured virtual addresses for the pinned VSH build. Its PT_PROC_PRX_PARAM
# header has no file-backed payload, so the normal executable parser misses these.
EXPORTS = (0x641CF8, 0x642008, 0x1C)
IMPORTS = (0x642010, 0x642430, 0x2C)
LIB_HEADER = struct.Struct(">BBHHHHHIIII")
VSH_CODE = {
    "entry": (0x10230, 0x10254),
    "startup": (0x10338, 0x1050C),
    "first_startup_callee_prefix": (0x60C5C0, 0x60C6E4),
    "tls_allocation_request": (0x60C474, 0x60C4AC),
    "tls_allocation_syscall": (0x60BF9C, 0x60C030),
    "tls_pool_init": (0x60A140, 0x60A3B0),
    "tls_list_lock_init": (0x60D078, 0x60D13C),
    "tls_pool_take_slot": (0x60A4D4, 0x60A5AC),
    "tls_copy_template": (0x60C554, 0x60C5C0),
    "first_thread_tls_handoff": (0x60C6F0, 0x60C720),
}


class Image:
    def __init__(self, source, digest):
        if hashlib.file_digest(source, "sha256").hexdigest() != digest:
            raise ValueError("ELF does not match the audited 4.93 build")
        source.seek(0)
        elf = ELFFile(source)
        self.entry = elf.header.e_entry
        self.executable_sections = [
            (section["sh_addr"], section["sh_addr"] + section["sh_size"])
            for section in elf.iter_sections()
            if section["sh_flags"] & 4 and section["sh_type"] != "SHT_NOBITS"
        ]
        self.segments = [
            (segment["p_vaddr"], segment.data())
            for segment in elf.iter_segments(type="PT_LOAD")
            if segment["p_filesz"]
        ]

    def read(self, address, size):
        for base, data in self.segments:
            offset = address - base
            if 0 <= offset and offset + size <= len(data):
                return data[offset:offset + size]
        raise ValueError(f"range is not file-backed at {address:#x} ({size} bytes)")

    def u32s(self, address, count):
        return struct.unpack(f">{count}I", self.read(address, count * 4))

    def cstring(self, address):
        data = self.read(address, 64)
        end = data.find(b"\0")
        if end <= 0:
            raise ValueError(f"invalid library name at {address:#x}")
        return data[:end].decode("ascii")


def libraries(image, limits):
    start, end, stride = limits
    result = []
    for address in range(start, end, stride):
        size, _, version, flags, functions, variables, tls, _, name, nids, slots = (
            LIB_HEADER.unpack(image.read(address, LIB_HEADER.size))
        )
        if size != stride:
            raise ValueError(f"unexpected library record size at {address:#x}")
        entries = []
        for index, kind in enumerate(["function"] * functions + ["variable"] * variables + ["tls"] * tls):
            nid_address = nids + index * 4
            slot_address = slots + index * 4
            nid, = image.u32s(nid_address, 1)
            target, = image.u32s(slot_address, 1)
            entries.append({
                "kind": kind, "nid": hex(nid), "slot": hex(slot_address), "target": hex(target),
            })
        result.append({
            "library": image.cstring(name),
            "descriptor": hex(address),
            "version": version,
            "flags": hex(flags),
            "entries": entries,
        })
    return result


def decode(image, start, end):
    engine = Cs(CS_ARCH_PPC, CS_MODE_64 | CS_MODE_BIG_ENDIAN)
    instructions = list(engine.disasm(image.read(start, end - start), start))
    if sum(instruction.size for instruction in instructions) != end - start:
        raise ValueError(f"incomplete disassembly from {start:#x} to {end:#x}")
    return [
        {"address": hex(insn.address), "mnemonic": insn.mnemonic, "operands": insn.op_str}
        for insn in instructions
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vsh_elf", type=Path)
    parser.add_argument("lv2_elf", type=Path)
    parser.add_argument("--lift-input", type=Path, help="write a bounded input for ps3recomp")
    args = parser.parse_args()
    with args.vsh_elf.open("rb") as source:
        vsh = Image(source, VSH_SHA256)
    with args.lv2_elf.open("rb") as source:
        lv2 = Image(source, LV2_SHA256)
    pc, toc = vsh.u32s(vsh.entry, 2)
    if pc != VSH_CODE["entry"][0]:
        raise ValueError(f"unexpected VSH entry PC {pc:#x}")
    if args.lift_input is not None:
        start = pc
        end = VSH_CODE["startup"][1]
        ranges = [(start, 0x10254), (0x10254, 0x1027C), VSH_CODE["startup"]]
        args.lift_input.mkdir(parents=True, exist_ok=True)
        (args.lift_input / "startup.bin").write_bytes(vsh.read(start, end - start))
        (args.lift_input / "ranges.json").write_text(json.dumps([
            {"start": hex(first), "end": hex(last)} for first, last in ranges
        ], indent=2) + "\n", encoding="utf-8")
    print(json.dumps({
        "vsh": {
            "entry_descriptor": hex(vsh.entry),
            "entry_pc": hex(pc),
            "toc": hex(toc),
            "startup_instructions": {
                name: decode(vsh, *region) for name, region in VSH_CODE.items()
            },
            "imports": libraries(vsh, IMPORTS),
            "exports": libraries(vsh, EXPORTS),
        },
        "lv2": {
            "entry_pc": hex(lv2.entry),
            "entry_instructions": decode(lv2, lv2.entry, lv2.entry + 16),
        },
    }, indent=2))


if __name__ == "__main__":
    main()
