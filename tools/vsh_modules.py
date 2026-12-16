#!/usr/bin/env python3
"""Relocate original XMB modules and inventory their bindings for the native host."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

from vsh_audit import EXPORTS, Image, VSH_SHA256, libraries

MODULES = (
    ("explore_plugin", 0x08000000),
    ("xmb_plugin", 0x08400000),
    ("vshmain_ext", 0x08600000),
    ("vshmain_util", 0x08700000),
)
BOOT_UTILITY = ("libfs_utility2", 0x08800000)
BOOT_UTILITY_SHA256 = "bfc50fd50d6a79c140d8cc433e7fbfc90aad7b2b7850532525f461d5434c28b1"
RELOCATION = struct.Struct(">QHBBIQ")
ADDR64 = 38
ADDR16_LO_DS = 57


def ds_relocations(prx, base):
    """Extend the pinned SDK's common relocation pass with ADDR64 and the low DS form."""
    offset, length = prx.rela
    source = prx.data
    records = source[offset:offset + length]
    if len(records) != length or length % RELOCATION.size:
        raise ValueError("truncated PRX relocation section")
    common = bytearray()
    ds = {}
    addr64 = {}
    touched = set()
    widths = {1: 4, 4: 2, 5: 2, 6: 2, ADDR64: 8, 44: 8, ADDR16_LO_DS: 2}
    for position in range(0, len(records), RELOCATION.size):
        target, _, value_index, address_index, kind, addend = RELOCATION.unpack_from(records, position)
        width = widths.get(kind)
        if width is None:
            raise ValueError(f"unsupported PRX relocation {kind} at record {position // RELOCATION.size}")
        if address_index >= len(prx.loads) or (
                value_index != 0xff and value_index >= len(prx.loads)):
            raise ValueError("invalid PRX relocation segment")
        _, address, _, size = prx.loads[address_index]
        if target + width > size:
            raise ValueError("out-of-range PRX relocation")
        target += address
        locations = set(range(target, target + width))
        if locations & touched:
            raise ValueError(f"overlapping PRX relocation at {target:#x}")
        touched.update(locations)
        if kind == ADDR64:
            value = (addend + (0 if value_index == 0xff else base + prx.loads[value_index][1])) & 0xffffffffffffffff
            addr64[target] = value
            continue
        if kind != ADDR16_LO_DS:
            common.extend(records[position:position + RELOCATION.size])
            continue
        value = addend + (0 if value_index == 0xff else base + prx.loads[value_index][1])
        if value & 3 or target % 4 != 2:
            raise ValueError(f"invalid DS instruction relocation at {target:#x}")
        ds[target] = value & 0xfffc

    prx.data = source[:offset] + common + source[offset + length:]
    prx.rela = (offset, len(common))
    try:
        image, counts = prx.build_image(base)
    finally:
        prx.data, prx.rela = source, (offset, length)
    if not ds and not addr64:
        return image, counts
    fixed = bytearray(image)
    for target, bits in ds.items():
        original, = struct.unpack_from(">H", image, target)
        struct.pack_into(">H", fixed, target, bits | (original & 3))
    for target, value in addr64.items():
        struct.pack_into(">Q", fixed, target, value)
    if ds:
        counts[ADDR16_LO_DS] = len(ds)
    if addr64:
        counts[ADDR64] = len(addr64)
    return bytes(fixed), counts


def boot_utility_layout(module, data, base):
    """Return the regular export/import ranges and the module lifecycle descriptors."""
    toc, export_start, export_end, import_start, import_end = struct.unpack_from(
        ">5I", module.data, module.modinfo_off + 0x20)
    if not 0 <= export_start < export_end <= import_start <= import_end <= len(data):
        raise ValueError("invalid boot utility table ranges")
    stride, attributes = data[export_start], struct.unpack_from(">H", data, export_start + 4)[0]
    _, _, exports, _ = module.parse_modinfo(data, base)
    text_address, text_size = module.text_extent()
    syslib = exports.get("!syslib", {})
    lifecycle = {}
    for role, nid in (("start", "0xBC9A0086"), ("stop", "0xAB779874")):
        if nid not in syslib:
            lifecycle[role] = {"descriptor": "0x0", "entry": "0x0", "toc": "0x0"}
            continue
        descriptor = int(syslib[nid], 16)
        offset = descriptor - base
        if offset < 0 or offset + 8 > len(data):
            raise ValueError(f"invalid boot utility {role} descriptor")
        code, entry_toc = struct.unpack_from(">II", data, offset)
        if (code % 4 or not base + text_address <= code < base + text_address + text_size
                or entry_toc != base + toc):
            raise ValueError(f"invalid boot utility {role} entry or TOC")
        lifecycle[role] = {"descriptor": hex(descriptor), "entry": hex(code), "toc": hex(entry_toc)}
    if stride == 0x1c and attributes == 0x8000:
        export_start += stride
    return (base + export_start, export_end - export_start,
            base + import_start, import_end - import_start, lifecycle)


def make_manifest(vsh, inputs, output, prx_type, boot_utility=None):
    with vsh.open("rb") as handle:
        shell = Image(handle, VSH_SHA256)
    providers = {
        (lib["library"], int(entry["nid"], 16)): ("vsh", entry["target"])
        for lib in libraries(shell, EXPORTS) for entry in lib["entries"]
        if entry["kind"] == "function"
    }
    runtime = []
    sources = [(name, base, inputs / f"{name}.elf") for name, base in MODULES]
    if boot_utility is not None:
        sources.append((*BOOT_UTILITY, boot_utility))
    for name, base, path in sources:
        module = prx_type(path)
        source_hash = hashlib.sha256(module.data).hexdigest()
        if name == BOOT_UTILITY[0] and source_hash != BOOT_UTILITY_SHA256:
            raise ValueError("libfs_utility2 ELF differs from the retail 4.93 boot utility")
        data, counts = ds_relocations(module, base)
        identity, toc, exports, imports = module.parse_modinfo(data, base)
        entry = {
            "module": identity, "base": hex(base), "size": len(data),
            "toc": hex(base + toc), "sha256": hashlib.sha256(data).hexdigest(),
            "input_sha256": source_hash,
            "relocations": counts, "exports": exports, "imports": imports,
        }
        if name == BOOT_UTILITY[0]:
            *_, entry["lifecycle"] = boot_utility_layout(module, data, base)
        runtime.append((name, base, data, entry))
        for library, entries in exports.items():
            if library != "!syslib":
                for nid, address in entries.items():
                    providers.setdefault((library, int(nid, 16)), (name, address))

    # These bases are offline choices and must leave whole module images disjoint.
    ordered = sorted(runtime, key=lambda item: item[1])
    for prior, current in zip(ordered, ordered[1:]):
        if prior[1] + len(prior[2]) > current[1]:
            raise ValueError(f"module images overlap: {prior[0]} and {current[0]}")

    output.mkdir(parents=True, exist_ok=True)
    manifest = {}
    for name, _, data, entry in runtime:
        bindings, unresolved = [], []
        for library, entries in entry["imports"].items():
            for nid, stub in entries.items():
                provider = providers.get((library, int(nid, 16)))
                item = {"library": library, "nid": nid, "guest_stub": stub}
                if provider:
                    bindings.append({**item, "provider": provider[0], "export": provider[1]})
                else:
                    unresolved.append(item)
        image_name = f"{name}.bin"
        (output / image_name).write_bytes(data)
        manifest[name] = {**entry, "image": image_name, "binding_candidates": bindings,
                          "unresolved": unresolved}
        print(f"{name}: {sum(entry['relocations'].values())} relocations, "
              f"{len(bindings)} candidate bindings, {len(unresolved)} unresolved")
    (output / "modules.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vsh_elf", type=Path)
    parser.add_argument("module_elf_dir", type=Path)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--boot-utility-elf", type=Path,
                        help="include the decrypted retail 4.93 libfs_utility2 boot dependency")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str((args.sdk / "tools").resolve()))
    from lift_prx import Prx
    make_manifest(args.vsh_elf, args.module_elf_dir, args.output, Prx, args.boot_utility_elf)


if __name__ == "__main__":
    main()
