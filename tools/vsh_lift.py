#!/usr/bin/env python3
"""Lift the next retail 4.93 VSH startup functions to native C++."""
import argparse
import hashlib
from collections import deque
from pathlib import Path
import re
import struct
import sys

from vsh_audit import EXPORTS, Image, VSH_SHA256, libraries
from vsh_modules import BOOT_UTILITY, BOOT_UTILITY_SHA256, boot_utility_layout, ds_relocations

RANGES = (
    (0x010200, 0x01022C),  # Dispatch executable constructors.
    (0x010390, 0x01050C),  # Startup after libc returns.
    (0x0105A8, 0x010618),  # Optional pre-constructor hook.
    (0x010618, 0x010684),  # Walk the constructor descriptor table.
    (0x0A7D48, 0x0A7E40),  # Initialize VSH stream objects.
    (0x0AE450, 0x0AE4B4),  # Initialize the descriptor bookkeeping table.
    (0x0AE5E8, 0x0AE6BC),  # Shell-local memset.
    (0x0AE958, 0x0AE9AC),  # Initialize stream locks.
    (0x0AE9AC, 0x0AE9E8),  # Initialize the stream library lock.
    (0x0BB0B8, 0x0BB154),  # VSH application entry.
    (0x0C94A4, 0x0C94C4),  # LV2 memory allocation wrapper.
    (0x0C94C4, 0x0C94E4),  # LV2 memory-container allocation wrapper.
    (0x0CA054, 0x0CA06C),  # Set the startup allocator attributes.
    (0x5FBE60, 0x5FBE9C),  # Initialize the shell arena once.
    (0x6022D4, 0x602410),  # Publish and initialize the shell arena.
    (0x602740, 0x6027A4),  # Shell arena defaults.
    (0x6027A4, 0x602800),  # Shell arena first free chunk.
    (0x602800, 0x602830),  # Shell arena bin links.
    (0x6029FC, 0x602A08),  # Resolve the shell arena lock.
    (0x602D38, 0x602D7C),  # Create the shell arena lock.
    (0x602D7C, 0x602E74),  # Initialize the shell arena header.
    (0x602E74, 0x602EEC),  # Initialize the shell arena allocator.
    (0x604D08, 0x604D94),  # Construct the shell arena over guest memory.
    (0x609030, 0x609174),  # Allocate the startup callback table.
    (0x609330, 0x609348),  # Install the first startup hook.
    (0x609348, 0x609360),  # Install the second startup hook.
    (0x60BE14, 0x60BF38),  # Register the initial process object.
    (0x60C710, 0x60C78C),  # Finish the first TLS slot and enter libc.
    (0x60CC34, 0x60CD7C),  # Additional libc synchronization objects.
    (0x60D078, 0x60D13C),  # Lightweight mutex initialization.
    (0x60D2A0, 0x60D32C),  # Uncontended lightweight mutex unlock.
    (0x60D7A0, 0x60D828),  # Uncontended lightweight mutex lock.
    (0x60D828, 0x60D8C0),  # Compute the startup timestamp.
    (0x60ED28, 0x60ED8C),  # Heap mutex creation.
    (0x60ED8C, 0x60EE44),  # One-time heap initialization.
    (0x60EE44, 0x60EEA8),  # Create an arena's lightweight mutex.
    (0x60EF14, 0x60EF48),  # Lock an arena.
    (0x60EF48, 0x60EF78),  # Unlock an arena.
    (0x60F0F4, 0x60F180),  # Free into an arena under its lock.
    (0x60F180, 0x60F230),  # Allocate from an arena under its lock.
    (0x60F448, 0x60F5C0),  # Create the process heap.
    (0x60F738, 0x60F79C),  # Initialize the first free chunk.
    (0x60F79C, 0x60F7CC),  # Initialize the arena bins.
    (0x60F838, 0x60F85C),  # Resolve an arena's lightweight mutex.
    (0x60FB44, 0x60FBF4),  # Initial allocator configuration.
    (0x60FBF4, 0x60FCEC),  # Allocate and initialize the arena header.
    (0x60FCEC, 0x60FD7C),  # Heap arena setup.
    (0x60FD7C, 0x61069C),  # Free a guest arena allocation.
    (0x61069C, 0x611880),  # Guest arena allocation.
    (0x611880, 0x6118F4),  # Name and publish the arena.
    (0x611A44, 0x6127C8),  # Guest memcpy.
    (0x613978, 0x613A90),  # Guest memset.
    (0x614DC4, 0x614E78),  # Guest bounded string copy.
    (0x615BA4, 0x615C5C),  # libc heap entry.
    (0x615C5C, 0x615C8C),  # Free from the default arena.
    (0x615CC4, 0x615CF8),  # Allocate from the default arena.
    (0x615D4C, 0x615D60),  # Read a nonzero guest timebase value.
    (0x634E48, 0x634EE4),  # Allocate the shell arena.
)


KNOWN_PRX = {
    "libfs_utility2.elf": ("libfs_utility2", "/dev_flash/sys/internal/libfs_utility2.sprx",
                           BOOT_UTILITY[1], BOOT_UTILITY_SHA256, 15000),
    "sys_audio.elf": ("sys_audio", "/dev_flash/sys/internal/sys_audio.sprx",
                      0x08900000, "5ba5d0a05c98b5a000933705d2edd8c3b3dc5fec38a88c1fe11f907986a1e653",
                      95000),
    "libsre.elf": ("libsre", "/dev_flash/sys/external/libsre.sprx",
                   0x08a00000, "9e7ee6edc99b1d372686cf927b883b18f19ed4d32d1faf35e214cca4ae0737b6",
                   60000),
    "libadec.elf": ("libadec", "/dev_flash/sys/external/libadec.sprx",
                    0x08b00000, "88a8f75b97f59930c88695e4436383300f2112badfa44ea4e6dccad6eda60f61",
                    20000),
    "libac3dec.elf": ("libac3dec", "/dev_flash/sys/external/libac3dec.sprx",
                      0x08c00000, "e6f24d86856b0b2ff50f4b8e904ec8810bc7ab18beb98c11457ccd07e516b2bd",
                      35000),
    "paf_ext.elf": ("paf_ext", "/dev_flash/vsh/module/paf_ext.sprx",
                    0x08d00000, "6201c866ba2876de20e353edb80da3392645f756ceb89c176bfa4bb03263be46",
                    80000),
    "qglbase.elf": ("qglbase", "/dev_flash/vsh/module/qglbase.sprx",
                    0x08e00000, "ae4dff29840c96e2e71e9662fff68fbec9cba1c64abfba6bdefcb1fcfe06a9ef",
                    140000),
    "vshmain_ext.elf": ("vshmain_ext", "/dev_flash/vsh/module/vshmain_ext.sprx",
                        0x08600000, "91c3a2c1f0bc069e136f3fbeca0a2da60ab4f52337cccd0534454269b6eca37d",
                        30000),
    "libfs_utility_init.elf": ("libfs_utility_init", "/dev_flash/sys/internal/libfs_utility_init.sprx",
                               0x08f00000, "6fdcb1ab4a25c29230dbd5fdf0f2594ee8c9c5187ee3c13dbd384128c2504b9a",
                               60000),
    "vshmain_util.elf": ("vshmain_util", "/dev_flash/vsh/module/vshmain_util.sprx",
                         0x08700000, "808eabb8181d74c13167577e522c859a804e6236d10a1298d772de76dbb06916",
                         15000),
    "xmb_plugin.elf": ("xmb_plugin", "/dev_flash/vsh/module/xmb_plugin.sprx",
                       0x08400000, "553b3e212cb4b343f98f20f52664a4ffd8993b75318a003d892284b18f0462c9",
                       55000),
    "mms.elf": ("mms", "/dev_flash/vsh/module/mms.sprx",
                0x09000000, "3b16fc41131fca40d058e790e517e8a43ca947f2ec5083d06afd54a7c4cb373f",
                160000),
    "custom_render_plugin.elf": ("custom_render_plugin", "/dev_flash/vsh/module/custom_render_plugin.sprx",
                                 0x09200000, "63cdee01a142bd4b4cf565da7a866513bc94e5f58e5bf2ece5b630007c3aa088",
                                 160000),
    "explore_plugin.elf": ("explore_plugin", "/dev_flash/vsh/module/explore_plugin.sprx",
                           0x08000000, None, 15000),
}


class LiftImage:
    def __init__(self, vsh):
        self.vsh = vsh
        self.modules = []
        self.executable_sections = list(vsh.executable_sections)

    def add_module(self, module, base, data):
        start, size = module.text_extent()
        self.modules.append((base, data))
        self.executable_sections.append((base + start, base + start + size))

    def read(self, address, size):
        for base, data in self.modules:
            offset = address - base
            if 0 <= offset and offset + size <= len(data):
                return data[offset:offset + size]
        return self.vsh.read(address, size)

    def u32s(self, address, count):
        return struct.unpack(f">{count}I", self.read(address, count * 4))


def prx_images_source(prepared):
    lines = ['#include "vsh_prx.h"', ""]
    entries = []
    for index, (name, guest_path, module, base, data, layout) in enumerate(prepared):
        exports, export_size, imports, import_size, lifecycle = layout
        lines.append(f"static constexpr uint8_t prx_bytes_{index}[] = {{")
        for offset in range(0, len(data), 16):
            lines.append("    " + ", ".join(f"0x{b:02x}" for b in data[offset:offset + 16]) + ",")
        lines.append("};")
        segments = ", ".join(f"{{0x{base + address:08x}u, {size}u}}"
                             for _, address, _, size in module.loads)
        entries.append(
            f'    {{"{name}", "{guest_path}", prx_bytes_{index}, 0x{base:08x}u, {{{segments}}}, '
            f'0x{exports:08x}u, {export_size}u, 0x{imports:08x}u, {import_size}u, '
            f"{lifecycle['start']['descriptor']}u, {lifecycle['stop']['descriptor']}u}},"
        )
    lines.append("")
    lines.append('extern "C" const PrxModuleImage *vsh_aot_prx_modules(size_t *count) {')
    if entries:
        lines.append("    static constexpr PrxModuleImage modules[] = {")
        lines.extend(entries)
        lines.append("    };")
        lines.append("    if (count) *count = sizeof(modules) / sizeof(modules[0]);")
        lines.append("    return modules;")
    else:
        lines.append("    if (count) *count = 0;")
        lines.append("    return nullptr;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def prepare_prx_module(image, vsh, path, prx_type, providers):
    info = KNOWN_PRX.get(path.name)
    if not info:
        raise ValueError(f"unsupported PRX module {path.name}")
    name, guest_path, base, expected_sha256, budget = info
    module = prx_type(path)
    if expected_sha256 and hashlib.sha256(module.data).hexdigest() != expected_sha256:
        raise ValueError(f"{name} ELF differs from the retail 4.93 module")
    if len(module.loads) != 2:
        raise ValueError(f"expected text and data segments in {name}")
    data, _ = ds_relocations(module, base)
    layout = boot_utility_layout(module, data, base)
    _, _, module_exports, module_imports = module.parse_modinfo(data, base)
    image.add_module(module, base, data)
    entries = {
        addr for addr in (
            int(layout[4]["start"]["entry"], 16),
            int(layout[4]["stop"]["entry"], 16),
        ) if addr
    }
    if name == "libfs_utility2":
        entries.update(
            image.u32s(int(descriptor, 16), 1)[0]
            for library in module_exports.values()
            for descriptor in library.values()
        )
    if name == "sys_audio":
        toc = base + struct.unpack_from(">I", module.data, module.modinfo_off + 0x20)[0]
        end, = struct.unpack_from(">I", data, toc - 0x7fe0 - base)
        for index in range(1, 257):
            descriptor, = struct.unpack_from(">I", data, end - index * 4 - base)
            if descriptor == 0xffffffff:
                break
            code, _ = struct.unpack_from(">II", data, descriptor - base)
            entries.add(code)
        text_start, text_size = module.text_extent()
        for off in range(0, len(data) - 7, 4):
            code, fn_toc = struct.unpack_from(">II", data, off)
            if fn_toc == toc and base + text_start <= code < base + text_start + text_size and code % 4 == 0:
                entries.add(code)
        entries.update(
            image.u32s(int(descriptor, 16), 1)[0]
            for library in module_exports.values()
            for descriptor in library.values()
        )
        entries.update((
            0x089009d4, 0x089009e0, 0x089009f4, 0x08900a08, 0x08900a64,
            0x08900ac8, 0x08900b18, 0x08900c14, 0x08900c1c, 0x08900d64,
            0x0890117c, 0x089011f4, 0x089012a8, 0x089014a0, 0x0890155c,
            0x0890165c, 0x089017e0, 0x08901884, 0x0890193c, 0x08901e58,
            0x08901ea0, 0x08901f30, 0x08901f84, 0x08903950, 0x08904dec,
            0x08905ce8, 0x08905cec, 0x08905d14, 0x08905d44, 0x08905d84,
            0x08918dac, 0x0891e6d0, 0x089244ac, 0x089298c0, 0x08929920,
            0x0892d580, 0x0893ca70, 0x08952b04, 0x089561c0,
        ))
    elif name != "libfs_utility2":
        toc = base + struct.unpack_from(">I", module.data, module.modinfo_off + 0x20)[0]
        text_start, text_size = module.text_extent()
        for off in range(0, len(data) - 7, 4):
            code, fn_toc = struct.unpack_from(">II", data, off)
            if fn_toc == toc and base + text_start <= code < base + text_start + text_size and code % 4 == 0:
                entries.add(code)
        entries.update(
            image.u32s(int(descriptor, 16), 1)[0]
            for library in module_exports.values()
            for descriptor in library.values()
        )
    for library, nids in module_imports.items():
        for nid in nids:
            provider = providers.get((library, int(nid, 16)))
            if provider is not None:
                entries.add(vsh.u32s(provider, 1)[0])
    return (name, guest_path, module, base, data, layout), entries, budget


def branch_successors(address, word):
    """Return (direct target, falls through, ends basic block)."""
    opcode, link = word >> 26, word & 1
    if opcode in (16, 18):
        width = 16 if opcode == 16 else 26
        delta = word & ((1 << width) - 4)
        if delta & (1 << (width - 1)):
            delta -= 1 << width
        target = delta if word & 2 else address + delta
        conditional = opcode == 16 and (word >> 21) & 0x14 != 0x14
        return target, bool(link or conditional), True
    if opcode == 19 and (word >> 1) & 0x3ff in (16, 528):
        conditional = (word >> 21) & 0x14 != 0x14
        return None, bool(link or conditional), True
    return None, True, False


def jtable_targets(image, bctr_addr):
    if bctr_addr < 8:
        return []
    prev, = image.u32s(bctr_addr - 4, 1)
    if prev != 0x7c0903a6:  # mtctr r0
        return []
    base = bctr_addr + 4
    if not any(start <= base and base + 4 <= end for start, end in image.executable_sections):
        return []
    first_rel, = struct.unpack(">i", image.read(base, 4))
    if not (4 <= first_rel <= 0x1000) or first_rel % 4:
        return []
    min_t = base + first_rel
    targets = set()
    off = 0
    while base + off < min_t:
        if not any(start <= base + off and base + off + 4 <= end
                   for start, end in image.executable_sections):
            return []
        rel, = struct.unpack(">i", image.read(base + off, 4))
        t = base + rel
        if not (base < t < base + 0x10000) or t % 4:
            break
        if t < min_t:
            min_t = t
        targets.add(t)
        off += 4
    return sorted(targets)


def discover_blocks(image, fixed_ranges, seeds, instruction_limit, walk_fixed=False):
    fixed = {address for start, end in fixed_ranges for address in range(start, end, 4)}
    leaders = set(seeds)
    pending = deque(seeds)
    discovered = {}
    visited_fixed = set()
    while pending and len(discovered) < instruction_limit:
        address = pending.popleft()
        if address in discovered or address in visited_fixed:
            continue
        in_fixed = address in fixed
        if in_fixed and not walk_fixed:
            continue
        if address % 4 or not any(start <= address and address + 4 <= end
                                  for start, end in image.executable_sections):
            continue
        word, = image.u32s(address, 1)
        target, follow, terminal = branch_successors(address, word)
        if in_fixed:
            visited_fixed.add(address)
        else:
            discovered[address] = terminal
        if follow:
            pending.append(address + 4)
            if terminal:
                leaders.add(address + 4)
        if target is not None:
            leaders.add(target)
            pending.append(target)
        elif walk_fixed and word == 0x4e800420:  # bctr
            for jt in jtable_targets(image, address):
                leaders.add(jt)
                pending.append(jt)

    blocks = []
    for address in sorted(discovered):
        if not blocks or address != blocks[-1][1] or address in leaders or discovered[address - 4]:
            blocks.append((address, address + 4))
        else:
            blocks[-1] = (blocks[-1][0], address + 4)
    return blocks


def constructor_targets(image):
    # VSH's loop at 0x10618 follows the pointers backwards to the -1 sentinel.
    end, = image.u32s(0x6f5558 - 0x7fb0, 1)
    targets = []
    for index in range(1, 257):
        descriptor, = image.u32s(end - index * 4, 1)
        if descriptor == 0xffffffff:
            return targets
        code, toc = image.u32s(descriptor, 2)
        if toc != 0x6f5558 or not any(lo <= code < hi for lo, hi in image.executable_sections):
            raise ValueError(f"invalid constructor descriptor {descriptor:#x}")
        targets.append(code)
    raise ValueError("VSH constructor list has no terminator")


def fingerprint(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--boot-utility-elf", type=Path)
    parser.add_argument("--prx-elf", type=Path, action="append", default=[],
                        help="include an additional verified retail 4.93 PRX ELF")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--expand", type=lambda value: int(value, 0), action="append", default=[],
                        help="include direct control flow of an additional guest entry")
    args = parser.parse_args()
    sys.path.insert(0, str((args.sdk / "tools").resolve()))
    from ppu_lifter import PPULifter, disassemble_bytes

    class CheckedLifter(PPULifter):
        def _translate(self, insn, func):
            code = super()._translate(insn, func)
            # These advisory prefetches have no required architectural effect.
            if insn.mnemonic in ("nop", "dcbt", "dcbtst"):
                return code
            if not code or code.lstrip().startswith("/*"):
                return f'vsh_aot_stop(ctx, 0x{insn.addr:08x}u, "unsupported instruction");'
            return f"ctx->cia = 0x{insn.addr:08x}u; {code}"

    with args.elf.open("rb") as source:
        vsh = Image(source, VSH_SHA256)
    prx_paths = []
    if args.boot_utility_elf:
        prx_paths.append(args.boot_utility_elf)
    for path in args.prx_elf:
        if path not in prx_paths:
            prx_paths.append(path)

    constructors = constructor_targets(vsh)
    # The trace reached these helper entries through a call or an indirect branch.
    startup_entries = {
        0x09A548, 0x09B870, 0x0D3688, 0x2E2A50, 0x304118,
        0x352884, 0x352898, 0x352958,
        0x6021EC, 0x60265C, 0x602684, 0x604AB4, 0x617838,
    }
    # Follow worker startup separately so its graph cannot consume the constructor budget.
    worker_entries = {0x0C51E4, 0x352970, 0x352E2C, 0x42C864, *args.expand}
    if prx_paths:
        worker_entries.update((
            0x3688B4, 0x60DA80, 0x618A74, 0x618AA4, 0x618C5C, 0x618DC8, 0x618DF8,
            0x618E28, 0x618F08, 0x618FD4, 0x619028, 0x619050, 0x61A500, 0x624740,
            0x625C88, 0x625CDC,
        ))
    seeds = [*sorted(startup_entries), *constructors[:24]]
    blocks = discover_blocks(vsh, RANGES, seeds, 14000)
    for start in range(24, len(constructors), 40):
        blocks.extend(discover_blocks(vsh, (*RANGES, *blocks), constructors[start:start + 40], 8000))
    blocks.extend(discover_blocks(vsh, (*RANGES, *blocks), sorted(worker_entries), 12000))
    ranges = sorted([*RANGES, *blocks])
    # A discovery budget can leave a block ending mid-function. Continue those
    # real fallthroughs without displacing any code recovered in earlier passes.
    continuations = [
        end for index, (_, end) in enumerate(ranges)
        if (index + 1 == len(ranges) or end != ranges[index + 1][0])
        and branch_successors(end - 4, vsh.u32s(end - 4, 1)[0])[1]
    ]
    blocks.extend(discover_blocks(vsh, ranges, continuations, 12000))
    ranges = sorted([*RANGES, *blocks])
    vsh_ranges = ranges
    image = LiftImage(vsh)
    prepared_prx = []
    prx_entries = set()
    post_audio_entries = set()
    if prx_paths:
        from lift_prx import Prx
        providers = {
            (library["library"], int(entry["nid"], 16)): int(entry["target"], 16)
            for library in libraries(vsh, EXPORTS)
            for entry in library["entries"]
            if entry["kind"] == "function"
        }
        for path in prx_paths:
            meta, entries, budget = prepare_prx_module(image, vsh, path, Prx, providers)
            prepared_prx.append(meta)
            prx_entries.update(entries)
            prx_blocks = discover_blocks(image, ranges, sorted(entries), budget)
            ranges = sorted([*ranges, *prx_blocks])
        prx_continuations = [
            end for index, (_, end) in enumerate(ranges)
            if (index + 1 == len(ranges) or end != ranges[index + 1][0])
            and branch_successors(end - 4, image.u32s(end - 4, 1)[0])[1]
        ]
        ranges = sorted([*ranges, *discover_blocks(image, ranges, prx_continuations, 20000)])
        post_audio_entries = {
            0x5427EC, 0x52A988, 0x0CA630, 0x0CA654, 0x5433EC, 0x5253A0, 0x5252F8,
            0x511D90, 0x512010, 0x512498, 0x5124C4, 0x512560, 0x524940,
            0x5249A4, 0x5249F0, 0x524A14, 0x524A44, 0x524A70, 0x524AA0, 0x524D48,
            0x524E98, 0x524EA8, 0x524EB8, 0x524EE8, 0x524F18, 0x524F64, 0x524FA8,
            0x524FEC, 0x52501C, 0x525048, 0x525074, 0x5251D4,
            0x528058, 0x528C30, 0x528C5C,
        }
        post_audio = discover_blocks(vsh, ranges, sorted(post_audio_entries), 35000)
        ranges = sorted([*ranges, *post_audio])
        post_continuations = [
            end for index, (_, end) in enumerate(ranges)
            if (index + 1 == len(ranges) or end != ranges[index + 1][0])
            and branch_successors(end - 4, image.u32s(end - 4, 1)[0])[1]
        ]
        ranges = sorted([*ranges, *discover_blocks(image, ranges, post_continuations, 30000)])
        late_boot_entries = {
            0x4B3EB4, 0x541904, 0x541914, 0x541A44, 0x541AE4, 0x541B44, 0x541BA4,
            0x541C3C, 0x541CD4, 0x541DE0, 0x541E8C, 0x541F1C, 0x541FC4, 0x542070,
            0x542164, 0x542298, 0x5422E4, 0x542320, 0x5423DC, 0x5424F8, 0x5425BC,
            0x5426E8, 0x542858,
            0x0AB3E0, 0x0AB4A0, 0x0AB4DC, 0x0AB6F8, 0x0AB778, 0x0AB7D0, 0x0AB808,
            0x0ABA58, 0x0ABBE4, 0x0ABC58, 0x0AA244,
            0x5445DC, 0x54467C, 0x544730, 0x5447DC, 0x5448A4, 0x544964, 0x5449B8, 0x544A24,
            0x4B265C, 0x4B2860, 0x4B293C, 0x4B29A0, 0x4B29A4, 0x4B29A8, 0x4B29AC,
            0x4B29B0, 0x4B29D0, 0x4B29F4, 0x4B2A0C, 0x4B2A10, 0x4B2A1C, 0x4B2CE0,
            0x4B2E68, 0x4B356C, 0x4B35BC, 0x4B35CC, 0x4B39C4,
            0x541224, 0x541458, 0x5414EC, 0x541544, 0x54159C, 0x541630, 0x541798, 0x5417A8,
            0x5428EC, 0x542B54, 0x542C58, 0x542F04, 0x542FB0,
            0x51D20C, 0x51D484, 0x51D718, 0x51D9FC, 0x51DDAC, 0x51E178, 0x51E450,
            0x51E784, 0x51ED3C, 0x51EFCC,
            0x6259DC, 0x6259E8, 0x625A08, 0x625A28, 0x625A3C, 0x625A50, 0x625A70,
            0x625A84, 0x625A98, 0x625AAC, 0x625AB8, 0x625AC4, 0x625AD0, 0x625ADC,
            0x625AE8, 0x625AF4, 0x625B00, 0x625B0C, 0x625B18, 0x625B24, 0x625B30,
            0x625B3C, 0x625B48, 0x625B54, 0x625B60, 0x625B6C, 0x625B7C, 0x625BB4,
            0x625BE4, 0x625C14, 0x625C20, 0x625C54, 0x625D74, 0x625D80, 0x625D8C,
            0x625DC8, 0x625EEC, 0x625F00, 0x625F14, 0x625F70, 0x625FCC, 0x626010,
            0x51A638, 0x51A6CC, 0x51A6F4, 0x51A71C, 0x51A730, 0x51A754, 0x51A798,
            0x51A7DC, 0x51A820, 0x51A864, 0x51A8A8, 0x51A8D8, 0x51A910, 0x51A980,
            0x51A9A4, 0x51AA10, 0x51AC28, 0x51ACA4, 0x51AFEC, 0x51B408, 0x51B5B8,
            0x51B84C, 0x51BB7C, 0x51BC5C, 0x51BD3C, 0x51C0E4, 0x51C1E4, 0x51C5B4,
            0x51C6D4, 0x51C7F4, 0x51C81C, 0x51CB04, 0x51CD94,
            0x545970, 0x545A64, 0x545AC0, 0x545B30, 0x545BD8, 0x545C44, 0x545D04,
            0x545DA0, 0x545DAC, 0x545DB4, 0x546250, 0x546308, 0x546314, 0x546658,
            0x546708, 0x5468C8, 0x546908, 0x5469A8, 0x5469B0, 0x5469B8, 0x5469C0,
            0x546A08, 0x546ACC, 0x546AD4, 0x546ADC, 0x546AE4, 0x546AEC, 0x546AF4,
            0x546B74, 0x546BF8, 0x546C4C, 0x546CEC, 0x546D2C, 0x548968, 0x548978,
            0x548998, 0x5489B8, 0x548D28, 0x548EF8, 0x548F6C, 0x0A2F30,
        }
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(late_boot_entries), 60000, walk_fixed=True)])
        covered = {a for s, e in ranges for a in range(s, e, 4)}
        unresolved_vsh = sorted({
            target for s, e in ranges if s < 0x08000000
            for a in range(s, e, 4)
            for target in (branch_successors(a, vsh.u32s(a, 1)[0])[0],)
            if target is not None and target not in covered
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, unresolved_vsh, 40000, walk_fixed=True)])
        covered = {a for s, e in ranges for a in range(s, e, 4)}
        xreg_cont = sorted({
            e for s, e in ranges if 0x500000 <= s < 0x560000
            and e not in covered
            and branch_successors(e - 4, vsh.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, xreg_cont, 30000, walk_fixed=True)])
        xreg_post_entries = {
            0x51F260, 0x51F4F0, 0x51F7B8, 0x51FA48, 0x51FD30,
            0x52002C, 0x520328, 0x5206F4, 0x52096C, 0x520D98,
            0x0A81DC,
            0x0A219C, 0x0A21AC, 0x0A22B4, 0x0A22DC, 0x0A2344, 0x0A24F0, 0x0A2510,
            0x0A2550, 0x0A25B4, 0x0A25E0, 0x0A260C, 0x0A26B0, 0x0A2718, 0x0A2864,
            0x0A2910, 0x0A29F4, 0x0A2CCC, 0x0A2CD4, 0x0A2D3C, 0x0A2D7C, 0x0A2EC0,
            0x0A2FB4,
            0x0B0DB4, 0x0B0E30, 0x0B0E4C, 0x0B0E54, 0x0B0E7C, 0x0B0F1C, 0x0B0F2C,
            0x0B0F40, 0x0B0F54,
            0x0BBD88, 0x0BBD90, 0x0BBD98, 0x0BBDAC, 0x0BBDB4,
        }
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(xreg_post_entries), 45000, walk_fixed=True)])
        covered = {a for s, e in ranges for a in range(s, e, 4)}
        libc_cont = sorted({
            e for s, e in ranges if 0x090000 <= s < 0x0d0000
            and e not in covered
            and branch_successors(e - 4, vsh.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, libc_cont, 30000, walk_fixed=True)])
        covered = {a for s, e in ranges for a in range(s, e, 4)}
        vsh_main_cont = sorted({0x0183AC} | {
            e for s, e in ranges if 0x010000 <= s < 0x040000
            and e not in covered
            and branch_successors(e - 4, vsh.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, vsh_main_cont, 35000, walk_fixed=True)])
        vsh_subsys_entries = {
            0x44C028, 0x44C0A0, 0x44C10C, 0x44C118, 0x44C140, 0x44C168, 0x44C190,
            0x44C1B8, 0x44C1E4, 0x44CB48, 0x44CB78, 0x44CB98, 0x44CBD8, 0x44CC08,
            0x44CC38, 0x44CC58, 0x44CC98, 0x44CCC8, 0x44CCF8, 0x44CD18, 0x44CD58,
            0x47D40C, 0x47D414, 0x47D41C, 0x47D424, 0x47D42C, 0x47D434, 0x47D43C,
            0x47D444, 0x47D44C, 0x47D454, 0x47D45C, 0x47D464, 0x47D46C, 0x47D474,
            0x47D47C, 0x544B30, 0x48F140, 0x48ED8C,
            0x0AA008, 0x0AA0B8, 0x0AA148, 0x0AA1B8, 0x0AA2C8, 0x0AA344, 0x0AA380,
            0x0AA40C, 0x0AA49C, 0x0AA510, 0x0AA580, 0x0AA5F8, 0x0AA668, 0x0AA6C4,
        }
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_subsys_entries), 40000, walk_fixed=True)])
        avset_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x5DA000 <= code < 0x5E8000 and code % 4 == 0:
                    avset_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(avset_entries), 60000, walk_fixed=True)])
        video_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x5D0000 <= code < 0x5DA000 and code % 4 == 0:
                    video_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(video_entries), 50000, walk_fixed=True)])
        av_post_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x470000 <= code < 0x490000 and code % 4 == 0:
                    av_post_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(av_post_entries), 120000, walk_fixed=True)])
        hid_sys_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x450000 <= code < 0x470000 and code % 4 == 0:
                    hid_sys_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(hid_sys_entries), 180000, walk_fixed=True)])
        vsh_core_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x440000 <= code < 0x450000 and code % 4 == 0:
                    vsh_core_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_core_entries), 120000, walk_fixed=True)])
        vsh_index_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x0c0000 <= code < 0x100000 and code % 4 == 0:
                    vsh_index_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_index_entries), 160000, walk_fixed=True)])
        vsh_boot2_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x080000 <= code < 0x0c0000 and code % 4 == 0:
                    vsh_boot2_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_boot2_entries), 120000, walk_fixed=True)])
        paf_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x400000 <= code < 0x440000 and code % 4 == 0:
                    paf_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(paf_entries), 200000, walk_fixed=True)])
        gcm_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x030000 <= code < 0x080000 and code % 4 == 0:
                    gcm_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(gcm_entries), 160000, walk_fixed=True)])
        paf_ui_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x180000 <= code < 0x1c0000 and code % 4 == 0:
                    paf_ui_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(paf_ui_entries), 160000, walk_fixed=True)])
        paf_text_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x380000 <= code < 0x3a0000 and code % 4 == 0:
                    paf_text_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(paf_text_entries), 120000, walk_fixed=True)])
        sysutil_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x5e8000 <= code < 0x650000 and code % 4 == 0:
                    sysutil_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(sysutil_entries), 160000, walk_fixed=True)])
        covered = {a for s, e in ranges for a in range(s, e, 4)}
        all_cont = sorted({
            e for s, e in ranges
            if e not in covered
            and any(es <= e and e + 4 <= ee for es, ee in image.executable_sections)
            and branch_successors(e - 4, image.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(image, ranges, all_cont, 40000, walk_fixed=True)])
    else:
        late_boot_entries = set()
        xreg_post_entries = set()
        vsh_subsys_entries = set()
        avset_entries = set()
        video_entries = set()
        av_post_entries = set()
        hid_sys_entries = set()
        vsh_core_entries = set()
        vsh_index_entries = set()
        vsh_boot2_entries = set()
        paf_entries = set()
        gcm_entries = set()
        paf_ui_entries = set()
        paf_text_entries = set()
        sysutil_entries = set()
    lifter = CheckedLifter()
    lifter.function_entries = {start for start, _ in ranges}
    instructions = [
        instruction
        for start, end in ranges
        for instruction in disassemble_bytes(image.read(start, end - start), start)
    ]
    by_address = {instruction.addr: instruction for instruction in instructions}

    def lift(start, end):
        function = lifter.lift_function(instructions, start, end)
        last = by_address[end - 4]
        _, follows, _ = branch_successors(last.addr, last.raw)
        function.fallthrough_to = end if follows else 0

    for start, end in ranges:
        lift(start, end)
    while True:
        emitted = {function.start_addr for function in lifter.functions}
        continuations = {
            function.fallthrough_to for function in lifter.functions if function.fallthrough_to
        }
        refs = (lifter.call_targets | lifter.branch_targets | continuations | startup_entries | worker_entries | prx_entries | post_audio_entries | late_boot_entries | xreg_post_entries | vsh_subsys_entries | avset_entries | video_entries | av_post_entries | hid_sys_entries | vsh_core_entries | vsh_index_entries | vsh_boot2_entries | paf_entries | gcm_entries | paf_ui_entries | paf_text_entries | sysutil_entries) - emitted
        entries = [
            (target, end) for target in sorted(refs)
            for start, end in ranges if start < target < end
        ]
        if not entries:
            break
        for start, end in entries:
            lift(start, end)

    emitted = {function.start_addr for function in lifter.functions}
    missing = sorted((lifter.call_targets | lifter.branch_targets) - emitted)
    header = lifter.emit_header()
    header = re.sub(
        r"#define VM_RAW_LD\(T, ea\)[^\n]*",
        'extern void vm_raw_read_bytes(uint64_t, void*, size_t);\n'
        'extern void vm_raw_write_bytes(uint64_t, const void*, size_t);\n'
        '#define VM_RAW_LD(T, ea) ({ T _v; vm_raw_read_bytes((ea), &_v, sizeof(T)); _v; })',
        header,
        count=1,
    )
    header = re.sub(
        r"#define VM_RAW_ST\(T, ea, val\)[^\n]*",
        '#define VM_RAW_ST(T, ea, val) do { T _v = (val); vm_raw_write_bytes((ea), &_v, sizeof(T)); } while (0)',
        header,
        count=1,
    )
    code = lifter.emit_source()
    code = code.replace(
        '#include "ppu_recomp.h"',
        '#include "ppu_recomp.h"\n#include "vsh_aot.h"\n#include "vsh_prx.h"\n'
        'extern "C" [[noreturn]] void vsh_aot_stop(ppu_context*, uint64_t, const char*);\n'
        'extern "C" uint8_t* vm_host_ptr(uint64_t, size_t, bool);',
        1,
    )
    code = code.replace(
        'uint8_t* m = vm_base + (uint32_t)(ea & ~0xFULL); const uint8_t* s =',
        'uint8_t* m = vm_host_ptr((uint32_t)(ea & ~0xFULL), 16, true); const uint8_t* s =',
    )
    code = code.replace(
        'uint8_t* m = vm_base + (uint32_t)(ea & ~0xFULL);',
        'uint8_t* m = vm_host_ptr((uint32_t)(ea & ~0xFULL), 16, false);',
    )
    code = code.replace(
        'memset(vm_base + (uint32_t)ea, 0, 128);',
        'memset(vm_host_ptr((uint32_t)ea, 128, true), 0, 128);',
    )
    code = re.sub(
        r"/\* missing continuation 0x([0-9A-F]+): halt \*/ return;",
        r'vsh_aot_stop(ctx, 0x\1u, "unlifted continuation");',
        code,
    )
    code += "\n" + "\n".join(
        f'void func_{target:08X}(ppu_context* ctx) {{ '
        f'vsh_aot_stop(ctx, 0x{target:08x}u, "unlifted branch target"); }}'
        for target in missing
    ) + "\n"
    checks = [
        f"        {{0x{start:08x}u, 0x{end-start:x}u, "
        f"UINT64_C(0x{fingerprint(image.read(start, end-start)):016x})}},"
        for start, end in vsh_ranges
    ]
    code += '\nextern "C" bool vsh_aot_verify_image(guest_image* image) {\n'
    code += '    static constexpr struct { uint32_t address, size; uint64_t hash; } ranges[] = {\n'
    code += "\n".join(checks) + "\n    };\n"
    code += (
        "    for (const auto &range : ranges)\n"
        "        if (!guest_match_code(image, range.address, range.size, range.hash))\n"
        "            return false;\n"
        "    return true;\n}\n"
    )
    args.output.mkdir(parents=True, exist_ok=True)
    lifter.write_if_changed(str(args.output / "ppu_recomp.h"), header)
    lifter.write_if_changed(str(args.output / "ppu_recomp.cpp"), code)
    lifter.write_if_changed(str(args.output / "prx_images.cpp"), prx_images_source(prepared_prx))
    print(f"Read {len(constructors)} constructor descriptors and recovered {len(blocks)} basic blocks.")
    print(f"Lifted {len(emitted)} VSH functions, with {len(missing)} unresolved branch targets tracked.")


if __name__ == "__main__":
    main()
