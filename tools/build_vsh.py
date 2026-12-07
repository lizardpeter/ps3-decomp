#!/usr/bin/env python3
"""Build the ahead-of-time VSH startup host from a verified firmware ELF."""
import argparse
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--boot-utility-elf", type=Path, help="include the verified libfs_utility2 module")
    parser.add_argument("--output", type=Path, default=ROOT / "work" / "vsh-aot")
    parser.add_argument("--zig", help="path to Zig for native or cross builds")
    parser.add_argument("--target", choices=("x86_64-windows-gnu",), help="cross target for Zig")
    parser.add_argument("--expand", action="append", default=[], help="additional guest entry to lift")
    args = parser.parse_args()
    if args.target and not args.zig:
        parser.error("--target requires --zig")
    if os.name == "nt" and not args.zig:
        parser.error("use --zig on Windows")

    sdk = args.sdk.resolve()
    output = args.output.resolve()
    subprocess.run([
        sys.executable, str(ROOT / "tools" / "vsh_lift.py"), str(args.elf),
        "--sdk", str(sdk), "--output", str(output),
        *(["--boot-utility-elf", str(args.boot_utility_elf)] if args.boot_utility_elf else []),
        *(argument for address in args.expand for argument in ("--expand", address)),
    ], check=True)

    cc = [args.zig, "cc"] if args.zig else [os.environ.get("CC", "cc")]
    cxx = [args.zig, "c++"] if args.zig else [os.environ.get("CXX", "c++")]
    target = ["-target", args.target] if args.target else []
    objdir = output / "obj"
    objdir.mkdir(exist_ok=True)
    objects = []
    for name in ("guest_image", "lv2_boot", "vsh_entry", "vsh_boot"):
        source = ROOT / "src" / f"{name}.c"
        obj = objdir / f"{name}.o"
        subprocess.run([
            *cc, *target, "-std=c11", "-O2", "-DPS3_VSH_AOT", "-c", str(source),
            "-o", str(obj),
        ], check=True)
        objects.append(str(obj))

    windows = os.name == "nt" or args.target == "x86_64-windows-gnu"
    executable = output / ("ps3-vsh-boot.exe" if windows else "ps3-vsh-boot")
    subprocess.run([
        *cxx, *target, *([] if windows else ["-pthread"]),
        "-std=gnu++20", "-O2", "-DPPU_NO_INLINE_LOADS", "-DPPU_NO_INLINE_STORES",
        "-I", str(ROOT / "src"), "-I", str(output), "-I", str(sdk / "runtime" / "ppu"),
        str(ROOT / "src" / "vsh_aot.cpp"), str(ROOT / "src" / "vsh_prx.cpp"),
        str(ROOT / "src" / "vsh_fs.cpp"),
        str(output / "ppu_recomp.cpp"), *objects,
        "-o", str(executable),
    ], check=True)
    print(executable)


if __name__ == "__main__":
    main()
