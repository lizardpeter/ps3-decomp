#!/usr/bin/env python3
"""Lift the next retail 4.93 VSH startup functions to native C++."""
import argparse
from pathlib import Path
import re
import sys

from vsh_audit import Image, VSH_SHA256

RANGES = (
    (0x010390, 0x01050C),  # Startup after libc returns.
    (0x0AE5E8, 0x0AE6BC),  # Shell-local memset.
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
    (0x60BE14, 0x60BF38),  # Register the initial process object.
    (0x60C710, 0x60C78C),  # Finish the first TLS slot and enter libc.
    (0x60CC34, 0x60CD7C),  # Additional libc synchronization objects.
    (0x60D078, 0x60D13C),  # Lightweight mutex initialization.
    (0x60D2A0, 0x60D32C),  # Uncontended lightweight mutex unlock.
    (0x60D7A0, 0x60D828),  # Uncontended lightweight mutex lock.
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


def fingerprint(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str((args.sdk / "tools").resolve()))
    from ppu_lifter import PPULifter, disassemble_bytes

    class CheckedLifter(PPULifter):
        def _translate(self, insn, func):
            code = super()._translate(insn, func)
            if insn.mnemonic == "nop":
                return code
            if not code or code.lstrip().startswith("/*"):
                return f'vsh_aot_stop(ctx, 0x{insn.addr:08x}u, "unsupported instruction");'
            return f"ctx->cia = 0x{insn.addr:08x}u; {code}"

    lifter = CheckedLifter()
    lifter.function_entries = {start for start, _ in RANGES}
    with args.elf.open("rb") as source:
        image = Image(source, VSH_SHA256)
    instructions = [
        instruction
        for start, end in RANGES
        for instruction in disassemble_bytes(image.read(start, end - start), start)
    ]
    by_address = {instruction.addr: instruction for instruction in instructions}

    def lift(start, end):
        function = lifter.lift_function(instructions, start, end)
        if by_address[end - 4].mnemonic in ("b", "blr", "bctr"):
            function.fallthrough_to = 0

    for start, end in RANGES:
        lift(start, end)
    while True:
        emitted = {function.start_addr for function in lifter.functions}
        refs = (lifter.call_targets | lifter.branch_targets) - emitted
        entries = [
            (target, end) for target in sorted(refs)
            for start, end in RANGES if start < target < end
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
        '#include "ppu_recomp.h"\n#include "vsh_aot.h"\n'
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
        f"    guest_match_code(image, 0x{start:08x}u, 0x{end-start:x}u, "
        f"UINT64_C(0x{fingerprint(image.read(start, end-start)):016x}))"
        for start, end in RANGES
    ]
    code += '\nextern "C" bool vsh_aot_verify_image(guest_image* image) {\n    return\n'
    code += " &&\n".join(checks) + ";\n}\n"
    args.output.mkdir(parents=True, exist_ok=True)
    lifter.write_if_changed(str(args.output / "ppu_recomp.h"), header)
    lifter.write_if_changed(str(args.output / "ppu_recomp.cpp"), code)
    print(f"Lifted {len(emitted)} VSH functions, with {len(missing)} unresolved branch targets tracked.")


if __name__ == "__main__":
    main()
