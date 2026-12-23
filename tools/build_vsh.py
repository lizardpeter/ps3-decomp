#!/usr/bin/env python3
"""Build the ahead-of-time VSH startup host from a verified firmware ELF."""
import argparse
import os
from pathlib import Path
import shutil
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
    parser.add_argument("--sdl2", type=Path, metavar="DIR",
                        help="SDL2 for the window, as unpacked from SDL2-devel-VERSION-mingw (the x86_64-w64-mingw32 folder)")
    parser.add_argument("--vulkan-headers", type=Path, metavar="DIR",
                        help="folder that holds vulkan/vulkan_core.h, such as the include folder of the Vulkan SDK")
    parser.add_argument("--dev-flash", type=Path, metavar="DIR", default=ROOT / "work" / "dev_flash" / "dev_flash",
                        help="unpacked dev_flash folder, for the SPU programs that are stored with the wave's graphics")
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
    if args.zig:
        # Zig checks for undefined behavior in unoptimized files, and an optimized link lacks the runtime for it.
        target.append("-fno-sanitize=undefined")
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
    if args.sdl2:
        sdl = args.sdl2.resolve()
        sdl_flags = ["-DPS3_VSH_SDL2", "-I", str(sdl / "include" / "SDL2"), str(sdl / "lib" / "libSDL2.dll.a")]
        if windows:
            shutil.copy(sdl / "bin" / "SDL2.dll", output)
    elif not windows and not args.target:
        probe = subprocess.run(["pkg-config", "--cflags", "--libs", "sdl2"],
                               capture_output=True, text=True)
        if probe.returncode == 0 and probe.stdout.strip():
            sdl_flags = ["-DPS3_VSH_SDL2", *probe.stdout.split()]

    # The renderer loads the Vulkan driver by itself, so only the headers are needed.
    vulkan_flags = []
    headers = args.vulkan_headers
    if not headers and os.environ.get("VULKAN_SDK"):
        headers = Path(os.environ["VULKAN_SDK"]) / ("Include" if os.name == "nt" else "include")
    if headers:
        if not (headers / "vulkan" / "vulkan_core.h").exists():
            parser.error(f"no vulkan/vulkan_core.h in {headers}")
        vulkan_flags = ["-DPS3_VSH_VULKAN", "-I", str(headers.resolve())]
    elif not windows and Path("/usr/include/vulkan/vulkan_core.h").exists():
        vulkan_flags = ["-DPS3_VSH_VULKAN"]
    if not vulkan_flags:
        print("No Vulkan headers found: this build draws on the CPU only. See --vulkan-headers.")

    cpu = []
    if args.cpu:
        cpu = ["-mcpu=" + args.cpu.replace("-", "_")] if args.zig else ["-march=" + args.cpu]

    # SPU programs. Any that are missing here run in the interpreter.
    qgl = args.dev_flash / "vsh" / "resource" / "qgl"
    resources = [path for path in (qgl / "lines.qrc", qgl / "earth.qrc") if path.exists()]
    if not resources:
        print(f"No {qgl / 'lines.qrc'}: the wave's SPU programs will be interpreted, which is slow. See --dev-flash.")
    spu_dir = output / "spu"
    subprocess.run([sys.executable, str(ROOT / "tools" / "spu_lift.py"), "--output", str(spu_dir),
                    *map(str, (args.elf, *args.prx_elf, *resources))], check=True)
    spu_objdir = objdir / ("spu-" + (args.cpu or "x86-64"))
    spu_objdir.mkdir(exist_ok=True)
    headers_time = max((ROOT / "src" / name).stat().st_mtime for name in ("spu_core.h", "spu_native.h", "spu_ops.h"))
    spu_objs, spu_jobs = [], []
    for src in sorted(spu_dir.glob("spu_*.cpp")):
        obj = spu_objdir / (src.stem + ".o")
        spu_objs.append(str(obj))
        if not obj.exists() or obj.stat().st_mtime < max(src.stat().st_mtime, headers_time):
            spu_jobs.append((src, obj))
    if spu_jobs:
        print(f"Compiling {len(spu_jobs)}/{len(spu_objs)} SPU programs...")

        def compile_spu(job):
            subprocess.run([*cxx_common, "-O2", *cpu, "-Wno-psabi", "-frounding-math", "-ffp-contract=off",
                            "-c", str(job[0]), "-o", str(job[1])], check=True)
        with ThreadPoolExecutor(max_workers=os.cpu_count() or 2) as pool:
            list(pool.map(compile_spu, spu_jobs))

    executable = output / ("ps3-vsh-boot.exe" if windows else "ps3-vsh-boot")
    subprocess.run([
        *cxx_common, "-O3", *cpu, "-Wno-psabi",
        *(str(ROOT / "src" / f"{name}.cpp") for name in (
            "vsh_aot", "vsh_prx", "vsh_fs", "vsh_pfd", "vsh_av", "vsh_audio", "vsh_net", "audio_output", "vsh_spu", "vsh_rsx", "vsh_display", "spu_core",
            "rsx_state", "rsx_capture", "rsx_shader", "rsx_texture", "rsx_spirv", "rsx_vulkan")),
        *shard_objs, *spu_objs, str(prx_obj), *objects,
        *sdl_flags, *vulkan_flags, *(["-lole32", "-lws2_32"] if windows else ["-ldl"]),
        "-o", str(executable),
    ], check=True)
    print(executable)


if __name__ == "__main__":
    main()
