# PS3 decomp

This project studies the original PS3 VSH shell and LV2 kernel from Sony's retail 4.93 firmware. The first target is a native Windows x64 host that enters the original shell and eventually renders an interactive XMB frame.

## Firmware input

[4.93 retail firmware pin](firmware/4.93-retail.json) records the official Sony download URL, file size, and SHA-256. The same pin was verified against the attached `PS3UPDAT.PUP`. The firmware is tracked at `firmware/PS3UPDAT.PUP` using Git LFS. Extracted firmware and generated binaries belong in `work/`.

With Git LFS and Python 3.11 or later, pull and verify the pinned firmware.

```sh
git lfs pull --include='firmware/PS3UPDAT.PUP'
mkdir -p work
python tools/pup.py firmware/PS3UPDAT.PUP --extract-update work/update > work/pup-inventory.json
```

## Reproduce the startup analysis

1. Use [ps3tools](https://github.com/SophieGer/ps3tools/tree/fa0f1f58781f2c832851bfb898179fc49ff043b1) `unpkg` with its external firmware package configuration to decode the `dev_flash_*.tar.aa.*` packages in `work/update`. Extract each resulting `content` tar into the same directory and locate `dev_flash/vsh/module/vsh.self`. Decode `CORE_OS_PACKAGE.pkg` separately and run `cosunpkg` on its `content` file to obtain `lv2_kernel.self`.
2. Convert both SELF files to ELF with [ida_console_py_ps3](https://github.com/zecoxao/ida_console_py_ps3/tree/ecd2f5bed174476ac8e3a22b3cadc78e3620dde1) using `python loaders/ps3lib/sce.py INPUT.self OUTPUT.elf`.
3. Run the audit. It checks both ELF hashes before decoding the startup instructions and walking the VSH library tables.

```sh
python -m pip install -r requirements.txt
python tools/vsh_audit.py work/vsh.elf work/lv2_kernel.elf --lift-input work/lift-input > work/vsh-audit.json
```

The optional input window can be lifted with [ps3recomp](https://github.com/sp00nznet/ps3recomp/tree/e85647a33ce5f9391788f0e3f52ab395a7fe6a89).

```sh
python /path/to/ps3recomp/tools/ppu_lifter.py work/lift-input/startup.bin --raw --base 0x10230 --toc 0x6f5558 --functions work/lift-input/ranges.json --single-file --jobs 1 --output work/lift
```

## Build the native VSH continuation

With the verified `vsh.elf`, use the same ps3recomp checkout linked above. The build translates the selected firmware routines to native C++ and links them with the VSH host.

```sh
python tools/build_vsh.py work/vsh.elf --sdk /path/to/ps3recomp
./work/vsh-aot/ps3-vsh-boot work/vsh.elf
```

On Windows, add `--zig zig` to the build command and run `work/vsh-aot/ps3-vsh-boot.exe`. To cross-build a Windows executable, also pass `--target x86_64-windows-gnu`.

The default build completes all 172 original VSH constructors, starts the first eight PPU workers, and reaches the first firmware module load request. To run through the flash utility and audio module startup, convert `dev_flash/sys/internal/libfs_utility2.sprx` to `work/libfs_utility2.elf` and `dev_flash/sys/internal/sys_audio.sprx` to `work/sys_audio.elf` using the same SELF-to-ELF command above and include them in the build.

```sh
python tools/build_vsh.py work/vsh.elf --sdk /path/to/ps3recomp --boot-utility-elf work/libfs_utility2.elf --prx-elf work/sys_audio.elf
./work/vsh-aot/ps3-vsh-boot work/vsh.elf --dev-flash /path/to/dev_flash --dev-flash2 /path/to/guest-flash2 --dev-flash3 /path/to/guest-flash3 --dev-hdd0 /path/to/guest-hdd0
```

The host maps the original PRX modules, links their imports (preserving unresolved weak imports), and executes their start and stop routines. The optional `--dev-flash`, `--dev-flash2`, `--dev-flash3`, and `--dev-hdd0` directories back guest filesystem operations (`/dev_flash` is read-only; empty directories are sufficient for flash2, flash3, and hdd0 at the current checkpoint). The build accepts repeated `--prx-elf PATH`, `--expand 0xADDRESS`, and `--opt {O0,O1,O2}` arguments. Interactive boot still requires SPU handling, the remaining XMB modules, an original XMB RSX frame, and a visible selection change after host input.

## Prepare the original XMB modules

Convert `explore_plugin.sprx`, `xmb_plugin.sprx`, `vshmain_ext.sprx`, and `vshmain_util.sprx` from `dev_flash/vsh/module` to ELF as above. Place them alongside `vsh.elf`.

```sh
python tools/vsh_modules.py work/vsh.elf work --sdk /path/to/ps3recomp --output work/xmb-modules
```

The output contains relocated module images and a JSON manifest of exports, candidate function bindings, and unresolved entries. To include the first VSH boot dependency, convert `dev_flash/sys/internal/libfs_utility2.sprx` to ELF and pass `--boot-utility-elf work/libfs_utility2.elf` to the same command. The four XMB module images are prepared offline. The first boot utility can also be included in the live host using the build command above.

## Run the standalone TLS checkpoint

Once you have the verified `vsh.elf`, build the host and pass it the ELF. On Linux x64 with GCC or Clang:

```sh
cc -std=c11 -O2 src/*.c -o work/ps3-vsh-boot
./work/ps3-vsh-boot work/vsh.elf
```

For Windows x64, build with Zig's C compiler and run the resulting executable:

```powershell
zig cc -target x86_64-windows-gnu -std=c11 -O2 src/guest_image.c src/lv2_boot.c src/vsh_entry.c src/vsh_boot.c -o work/ps3-vsh-boot.exe
.\work\ps3-vsh-boot.exe work/vsh.elf
```

The host maps the original ELF and runs the first reconstructed VSH startup blocks as native C. It initializes the 64 KiB TLS pool, takes a slot for the first PPU thread, copies the firmware TLS template, and stops before the timebase syscall at `0x0060c710`. [Firmware findings](docs/4.93-startup.md) records the addresses and module dependencies.
