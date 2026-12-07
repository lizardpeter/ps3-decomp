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


class LiftImage:
    def __init__(self, vsh, module, base, data):
        self.vsh = vsh
        self.base = base
        self.data = data
        start, size = module.text_extent()
        self.executable_sections = [*vsh.executable_sections, (base + start, base + start + size)]

    def read(self, address, size):
        offset = address - self.base
        if 0 <= offset and offset + size <= len(self.data):
            return self.data[offset:offset + size]
        return self.vsh.read(address, size)

    def u32s(self, address, count):
        return struct.unpack(f">{count}I", self.read(address, count * 4))


def boot_utility_source(module, base, data, layout):
    exports, export_size, imports, import_size, lifecycle = layout
    rows = [
        "    " + ", ".join(f"0x{byte:02x}" for byte in data[i:i + 16]) + ","
        for i in range(0, len(data), 16)
    ]
    segments = ", ".join(f"{{0x{base + address:08x}u, {size}u}}"
                         for _, address, _, size in module.loads)
    return (
        "\nconst BootUtilityImage *vsh_aot_boot_utility() {\n"
        "    static constexpr uint8_t bytes[] = {\n"
        + "\n".join(rows) + "\n    };\n"
        f"    static constexpr BootUtilityImage image{{bytes, 0x{base:08x}u, {{{segments}}},\n"
        f"        0x{exports:08x}u, {export_size}u, 0x{imports:08x}u, {import_size}u, "
        f"{lifecycle['start']['descriptor']}u, {lifecycle['stop']['descriptor']}u}};\n"
        "    return &image;\n}\n"
    )


def prepare_boot_utility(vsh, path, prx_type):
    module = prx_type(path)
    if hashlib.sha256(module.data).hexdigest() != BOOT_UTILITY_SHA256:
        raise ValueError("libfs_utility2 ELF differs from the retail 4.93 boot utility")
    _, base = BOOT_UTILITY
    if len(module.loads) != 2:
        raise ValueError("expected text and data segments in libfs_utility2")
    data, _ = ds_relocations(module, base)
    layout = boot_utility_layout(module, data, base)
    _, _, module_exports, module_imports = module.parse_modinfo(data, base)
    image = LiftImage(vsh, module, base, data)
    entries = {
        image.u32s(int(descriptor, 16), 1)[0]
        for library in module_exports.values()
        for descriptor in library.values()
    }
    imports = {(library, int(nid, 16)) for library, nids in module_imports.items() for nid in nids}
    providers = {
        (library["library"], int(entry["nid"], 16)): int(entry["target"], 16)
        for library in libraries(vsh, EXPORTS)
        for entry in library["entries"]
        if entry["kind"] == "function"
    }
    entries.update(vsh.u32s(providers[key], 1)[0] for key in imports)
    return image, entries, boot_utility_source(module, base, data, layout)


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


def discover_blocks(image, fixed_ranges, seeds, instruction_limit):
    fixed = {address for start, end in fixed_ranges for address in range(start, end, 4)}
    leaders = set(seeds)
    pending = deque(seeds)
    discovered = {}
    while pending and len(discovered) < instruction_limit:
        address = pending.popleft()
        if address in fixed or address in discovered:
            continue
        if address % 4 or not any(start <= address and address + 4 <= end
                                  for start, end in image.executable_sections):
            continue
        word, = image.u32s(address, 1)
        target, follow, terminal = branch_successors(address, word)
        discovered[address] = terminal
        if follow:
            pending.append(address + 4)
            if terminal:
                leaders.add(address + 4)
        if target is not None:
            leaders.add(target)
            pending.append(target)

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
        image = Image(source, VSH_SHA256)
    constructors = constructor_targets(image)
    # The trace reached these helper entries through a call or an indirect branch.
    startup_entries = {
        0x09A548, 0x09B870, 0x0D3688, 0x2E2A50, 0x304118,
        0x352884, 0x352898, 0x352958,
        0x6021EC, 0x60265C, 0x602684, 0x604AB4, 0x617838,
    }
    # Follow worker startup separately so its graph cannot consume the constructor budget.
    worker_entries = {0x0C51E4, 0x352970, 0x352E2C, 0x42C864, *args.expand}
    if args.boot_utility_elf:
        worker_entries.update((0x3688B4, 0x624740, 0x625C88, 0x625CDC))
    seeds = [*sorted(startup_entries), *constructors[:24]]
    blocks = discover_blocks(image, RANGES, seeds, 14000)
    for start in range(24, len(constructors), 40):
        blocks.extend(discover_blocks(image, (*RANGES, *blocks), constructors[start:start + 40], 8000))
    blocks.extend(discover_blocks(image, (*RANGES, *blocks), sorted(worker_entries), 12000))
    ranges = sorted([*RANGES, *blocks])
    # A discovery budget can leave a block ending mid-function. Continue those
    # real fallthroughs without displacing any code recovered in earlier passes.
    continuations = [
        end for index, (_, end) in enumerate(ranges)
        if (index + 1 == len(ranges) or end != ranges[index + 1][0])
        and branch_successors(end - 4, image.u32s(end - 4, 1)[0])[1]
    ]
    blocks.extend(discover_blocks(image, ranges, continuations, 12000))
    ranges = sorted([*RANGES, *blocks])
    utility_source = "\nconst BootUtilityImage *vsh_aot_boot_utility() { return nullptr; }\n"
    vsh_ranges = ranges
    utility_entries = set()
    if args.boot_utility_elf:
        from lift_prx import Prx
        image, utility_entries, utility_source = prepare_boot_utility(image, args.boot_utility_elf, Prx)
        ranges = sorted([*vsh_ranges, *discover_blocks(image, vsh_ranges, sorted(utility_entries), 15000)])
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
        refs = (lifter.call_targets | lifter.branch_targets | continuations | startup_entries | worker_entries | utility_entries) - emitted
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
    code = lifter.emit_source()
    code = code.replace(
        '#include "ppu_recomp.h"',
        '#include "ppu_recomp.h"\n#include "vsh_aot.h"\n#include "vsh_prx.h"\n'
        'extern "C" [[noreturn]] void vsh_aot_stop(ppu_context*, uint64_t, const char*);',
        1,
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
    code += utility_source
    args.output.mkdir(parents=True, exist_ok=True)
    lifter.write_if_changed(str(args.output / "ppu_recomp.h"), header)
    lifter.write_if_changed(str(args.output / "ppu_recomp.cpp"), code)
    print(f"Read {len(constructors)} constructor descriptors and recovered {len(blocks)} basic blocks.")
    print(f"Lifted {len(emitted)} VSH functions, with {len(missing)} unresolved branch targets tracked.")


if __name__ == "__main__":
    main()
