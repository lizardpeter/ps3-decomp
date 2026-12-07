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

1. Install the PUP in RPCS3 and use the resulting `dev_flash/vsh/module/vsh.self`. Extract `lv2_kernel.self` independently from the `CORE_OS_PACKAGE.pkg` in `work/update`. The verified Linux path used [ps3tools](https://github.com/SophieGer/ps3tools/tree/fa0f1f58781f2c832851bfb898179fc49ff043b1) `unpkg` with its external firmware package configuration, then `cosunpkg` on the resulting `content` file.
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

The first native C implementation is in [src/vsh_entry.c](src/vsh_entry.c). It models the initial PPU state and guest memory effects up to the first linked branch. [Firmware findings](docs/4.93-startup.md) records the startup addresses and module dependencies.
