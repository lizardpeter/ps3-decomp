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
    parser.add_argument("--prx-elf", type=Path, action="append", default=[],
                        help="include an additional verified retail 4.93 PRX module")
    parser.add_argument("--output", type=Path, default=ROOT / "work" / "vsh-aot")
    parser.add_argument("--zig", help="path to Zig for native or cross builds")
    parser.add_argument("--target", choices=("x86_64-windows-gnu",), help="cross target for Zig")
    parser.add_argument("--opt", default="O2", choices=("O0", "O1", "O2"),
                        help="optimization level for lifted PPU code")
    parser.add_argument("--cpu", choices=("x86-64-v2", "x86-64-v3", "x86-64-v4"),
                        help="minimum CPU for the renderer and host code; v3 (AVX2) is much faster than the default")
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
        *(argument for path in args.prx_elf for argument in ("--prx-elf", str(path))),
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
    cxx_common = [
        *cxx, *target, *([] if windows else ["-pthread"]),
        "-std=gnu++20", "-DPPU_NO_INLINE_LOADS", "-DPPU_NO_INLINE_STORES",
        "-I", str(ROOT / "src"), "-I", str(output), "-I", str(sdk / "runtime" / "ppu"),
    ]
    from concurrent.futures import ThreadPoolExecutor
    shards_dir = output / "shards"
    shard_objdir = objdir / "shards"
    shard_objdir.mkdir(exist_ok=True)
    base_hdr = output / "ppu_recomp_base.h"
    full_hdr = output / "ppu_recomp.h"
    base_mtime = base_hdr.stat().st_mtime
    full_mtime = full_hdr.stat().st_mtime
    shard_names = [line.strip() for line in (shards_dir / "manifest.txt").read_text().splitlines() if line.strip()]
    shard_objs = []
    compile_jobs = []
    for name in shard_names:
        src = shards_dir / name
        obj = shard_objdir / (Path(name).stem + ".o")
        shard_objs.append(str(obj))
        hdr_mtime = full_mtime if name == "shard_table.cpp" else base_mtime
        if (not obj.exists()
                or obj.stat().st_mtime < src.stat().st_mtime
                or obj.stat().st_mtime < hdr_mtime):
            compile_jobs.append((src, obj))

    if compile_jobs:
        print(f"Compiling {len(compile_jobs)}/{len(shard_names)} lifted shards...")
        def compile_one(job):
            src, obj = job
            subprocess.run([*cxx_common, f"-{args.opt}", "-Wno-parentheses-equality",
                            "-c", str(src), "-o", str(obj)], check=True)
        with ThreadPoolExecutor(max_workers=os.cpu_count() or 2) as pool:
            list(pool.map(compile_one, compile_jobs))

    prx_src = output / "prx_images.cpp"
    prx_obj = objdir / "prx_images.o"
    if not prx_obj.exists() or prx_obj.stat().st_mtime < prx_src.stat().st_mtime:
        subprocess.run([*cxx_common, "-O0", "-c", str(prx_src), "-o", str(prx_obj)], check=True)

    sdl_flags = []
    if not windows and not args.target:
        probe = subprocess.run(["pkg-config", "--cflags", "--libs", "sdl2"],
                               capture_output=True, text=True)
        if probe.returncode == 0 and probe.stdout.strip():
            sdl_flags = ["-DPS3_VSH_SDL2", *probe.stdout.split()]

    cpu = []
    if args.cpu:
        cpu = ["-mcpu=" + args.cpu.replace("-", "_")] if args.zig else ["-march=" + args.cpu]

    executable = output / ("ps3-vsh-boot.exe" if windows else "ps3-vsh-boot")
    subprocess.run([
        *cxx_common, "-O3", *cpu, "-Wno-psabi",
        *(str(ROOT / "src" / f"{name}.cpp") for name in (
            "vsh_aot", "vsh_prx", "vsh_fs", "vsh_av", "vsh_rsx", "rsx_shader", "rsx_texture", "vsh_display", "spu_core", "vsh_spu")),
        *shard_objs, str(prx_obj), *objects,
        *sdl_flags,
        "-o", str(executable),
    ], check=True)
    print(executable)


if __name__ == "__main__":
    main()
