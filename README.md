# PS3 decomp

This project statically recompiles and runs Sony's retail PlayStation 3 4.93 VSH shell (`vsh.self` + up to 94 `.sprx` modules) natively on x64 (Linux and Windows targets), booting all the way into an interactive PlayStation 3 XMB dashboard.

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

The host maps the original PRX modules, links their imports (preserving unresolved weak imports), executes their start and stop routines, draws with Vulkan (or in software), and boots all the way into the live **PlayStation 3 4.93 XMB dashboard** (with all 10 `explore_category_*` modules, vertical/horizontal navigation, and submenu entry). The `--dev-flash`, `--dev-flash2`, `--dev-flash3`, `--dev-hdd0`, `--dev-usb0` (`/dev_usb000`, writable), and `--dev-bdvd` (`/dev_bdvd`, read-only) directories back guest filesystem operations (`/dev_flash` is read-only).

The complete XMB needs every module pinned in `tools/vsh_lift.py`, each converted to ELF and passed with its own `--prx-elf`. Lifting all 266 takes about 20 minutes and 6 GB of memory. Compiling the result takes one to three hours the first time, and later builds compile only what changed. Pass `--cpu x86-64-v3` when the machine that will run the build has AVX2: the software renderer and the SPUs are much faster with it.

### Translated PPU code

The lifter works on basic blocks. `tools/ppu_join.py` joins them back into functions: the blocks between two addresses that are called, or that appear as a word in some image and may be a pointer, become one C++ function in which branches are gotos and jump tables are switches. All guest memory lies in one 4 GB range of host addresses (`src/guest_image.c`), so translated code reads and writes it with one host instruction (`src/guest_access.h`). The host then finds the accesses that a PS3 would refuse, and `src/guest_fault.h` turns them into a message that names the guest address and the nearest function. The same handler tells the renderer whether guest memory changed: `guest_watch` write-protects the pages of a texture or a render target, and the first write to them renews its number. Host code that lets the kernel write to guest memory (`fread`, `getrandom`) has to go through a buffer of its own, because the kernel reports an error for a protected page instead of a fault. An address that is jumped to without being a known entry stops with "unlifted indirect branch target"; add it to `refs_from_host` in `tools/vsh_lift.py`.

### Display output and first boot

The host emulates the PS3 AV manager with an HDMI monitor attached, 1080p by default. VSH reads the monitor's modes and picks its own resolution, so what it outputs depends on the display settings in the guest's `xRegistry.sys`. A new guest flash starts on AV Multi at 480p. Boot once so VSH creates the file, then select HDMI and choose the resolution from the monitor:

```sh
python tools/xregistry.py work/flash2/etc/xRegistry.sys --hdmi auto
```

A new guest flash then shows Sony's Initial Setup at 1920x1080, followed by the health warning and the XMB. The network test in Initial Setup sees only the emulated network (see [PlayStation Network](#playstation-network)); Circle skips it. `PS3_VSH_DISPLAY=1080p|1080i|720p|480p` changes the best mode the monitor reports.

`tools/xregistry.py FILE` lists every setting, and `--set KEY=VALUE` changes an integer. It maintains the checksums that VSH verifies.

### SPUs

SPU threads run Sony's own SPU programs: the SPURS kernel, the wave, the boot animation, JPEG decoding, and UI surfaces. `tools/spu_lift.py` translates those programs to C++ when the host is built, and `src/vsh_spu.cpp` provides DMA, atomics, events, and the LV2 thread group calls. Each SPU thread has its own host thread. PPU code runs under one execution lock, and SPU conditional stores take the same lock.

A translated program is one function with a block per branch target. SPU programs load over each other at run time, so `src/spu_core.cpp` compares local store with the translated code before it enters a program, and looks again when a DMA transfer overwrites running code. Code without a translation goes to an interpreter that shares its instruction definitions (`src/spu_ops.h`), so both compute the same results. Nothing in the XMB screens tested so far needs it. The lifter covers the SPU programs in `vsh.elf`, `sys_audio`, `libsre`, `raf`, `libac3dec`, `libjpgdec` and `libpngdec`, and the wave's own in `lines.qrc` and `earth.qrc`. It reads the last two from `work/dev_flash/dev_flash`; pass `--dev-flash` to `tools/build_vsh.py` if they are elsewhere. Without them the wave is interpreted, at less than half the frame rate.

### Sound

VSH mixes its own sound: `sys_audio` runs a mixer on the SPUs and puts blocks of 128 frames into a ring that the RSX plays. `src/vsh_audio.cpp` takes that ring's place (LV2 650 to 659), with the format that VSH sets through the AV manager. The host's sound device sets the pace, so the two clocks never drift apart. Each block waits until VSH's sound threads are done with the one before, because on a PS3 they always finish in time. Only as much is queued as the device needs for its next period, plus a cushion that grows after a dropout and shrinks again. The guest's 48 kHz samples reach a 48 kHz device unchanged, and others through a 32-tap filter.

`src/audio_output.cpp` plays through WASAPI on Windows. It is event-driven, uses the shortest period that the driver offers in shared mode, and follows the default device. `PS3_VSH_AUDIO=exclusive` takes the device for itself, which has the shortest delay but silences other programs. Elsewhere it plays through SDL. Runs without a window are silent unless `PS3_VSH_AUDIO=shared` is set, and `PS3_VSH_AUDIO=off` turns sound off.

PPU threads share one execution lock, and `src/execution_lock.h` hands it to a more urgent thread at the next call, as LV2 would preempt. Ordinary threads (priority 1000 and up) take turns of 1 ms, in place of the PPU's two hardware threads. `tools/vsh_lift.py` finds the loops that wait for another thread, such as spinlocks, and lets the others run there. That keeps the sound going while the main thread builds a frame. The RSX thread draws without the lock.

### Graphics

`src/vsh_rsx.cpp` reads the RSX command stream into a register file. Two renderers draw from it:

- **Vulkan** (`src/rsx_vulkan.cpp`) is the default. It needs a Vulkan 1.3 driver and loads it at run time. `src/rsx_spirv.cpp` translates VSH's own vertex and fragment programs to SPIR-V. VSH patches constants into its shader code, so those become uniforms, and each program is translated once. Render targets stay in GPU images. They are copied back to guest memory when a 2D copy, a vertex fetch, or an incompatible texture needs them: VSH reads small results back this way each frame, and the wave depends on one. Those 2D copies finish in the background, at the latest before the RSX releases a label or flips. Code that reads a render target directly with the CPU would see old data.
- **Software** (in `src/vsh_rsx.cpp`) is the reference, and takes over when Vulkan is not available. `PS3_VSH_RENDERER=software` selects it.

`tools/build_vsh.py` includes Vulkan when it finds the headers: on Linux from `libvulkan-dev`, elsewhere from the Vulkan SDK (`VULKAN_SDK`) or `--vulkan-headers DIR`. For a window on Windows, pass `--sdl2 DIR` with the `x86_64-w64-mingw32` folder of SDL's mingw development package. Send the log to a file when you run it (`> log.txt`), because a console window slows it down.

To compare the renderers, record a frame with `PS3_VSH_RSX_CAPTURE=<N>` (this writes `work/capture-<N>.rsxcap`) and play it back:

```sh
work/rsx-replay --compare work/capture-300.rsxcap        # the whole frame
work/rsx-replay --compare-draws work/capture-300.rsxcap  # each draw by itself
```

On the captured XMB screens, the frames differ by at most 6 of 255 steps, with 0.003% of channels more than 2 steps apart. Captures hold firmware data, so keep them in `work/`.

### PlayStation Network

VSH's own network code runs: DHCP, DNS, STUN, HTTPS, the ticket login and XMPP. It talks to a service of this project on the same machine, in `services/psn`, and **nothing is ever sent to Sony**. `src/vsh_net.cpp` is the whole network that the guest can see: a router, a name server that knows only the PlayStation domains, and the service. Any other name does not exist, and any other address cannot be reached.

Make an account once, while VSH is not running, and then keep the service running next to VSH:

```sh
python3 -m pip install -r requirements.txt
python3 services/psn/accounts.py add YourOnlineID --registry work/flash2/etc/xRegistry.sys
python3 services/psn/server.py
```

`accounts.py` writes the account into the console user's settings, and VSH signs in by itself. The password is random and is worth nothing anywhere else. A second account (without `--registry`) can be a friend.

What works: signing in, the profile and avatar, friends with their presence, friend requests, messages, the block list, trophies, What's New, and the Internet Connection Test. The service also answers what Account Management asks for avatars, the online name, languages, the comment, the message settings, the notification preferences and the state of the system activation; creating an account, the sign-in ID, the password, the name and the address only show a QR code in this system software. Put your own entries in `work/psn/news.json`: `[{"name": "Title", "text": "Description"}]`. Online play is not there yet.

The service also answers PlayStation Store with a catalogue of its own, in which nothing can be bought. The first question writes `work/psn/store.json` with invented samples: categories with a name, a text and items, and each item has a name, a text, a maker and a release date. The PS3's own store screens show it: the front page, categories, product pages and an empty cart work in the XMB.

Text chat rooms (`services/psn/chat.py`: Friends > Start New Chat) are served as VSH's code asks for them: making, finding, joining and leaving a room, its members and messages, and putting somebody out. In the XMB, making a room, inviting a friend and sending messages work. Joining another console's room has only been tested with the simulated consoles in `tests/psn_test.py`. Invitations travel as ordinary messages. The service signs its first answer with a key from your own `work/vsh.elf`; without that file there are no rooms.

The service keeps each account's trophies, and Sync with Server exchanges them with the console. The titles' names and pictures are in the games' own trophy files, which the service does not have, so a title that was never played on this console cannot be shown.

The service makes its own certificates. VSH pins its root certificates, so the host puts the service's root in place of one of them, in memory only: its file, its digest and its name (`VshFs::trust_service`). Without `work/psn/ca.pem`, nothing is changed.

- `PS3_VSH_PSN=ADDRESS[:OFFSET]` — where the service is. The default is `127.0.0.1:20000`: port 443 is 20443 on the host.
- `PS3_VSH_PSN_CA=<FILE>` — its root certificate. The default is `work/psn/ca.pem`.
- `PS3_VSH_NET_LOG=1` — log names, connections and packets. `server.py --trace` logs what each request holds.

`python3 tests/psn_test.py` tests the service with consoles of its own.

### Known limits

Voice and video chat and the Internet Browser have not been tried yet. The browser needs the larger web engine (`silk_base`, `silk_webkit`, `silk_wk`), which is not translated, and neither are the plugins that only games use. The log names such a module with `[PRX]`. VSH restarts the console when it cannot load a module that it needs, so choosing Internet Browser restarts the XMB. The video editor starts, and then wants a package from Sony's server that is not part of the firmware. Speed on a real GPU has not been measured yet. Without drawing, the XMB runs at 40 to 55 frames per second on two slow cores, with sound. With a CPU Vulkan driver in place of the GPU, the same machine reaches about 5 frames per second at 1080p.

Closing the window counts as turning the console off. If the program is killed instead, VSH reports an improper shutdown at the next start and offers to restart. Restarting shuts VSH down, then starts the program again with the same command line.

### Interactive live window (SDL2) & runtime flags

If `libsdl2-dev` is installed (`pkg-config sdl2`), `tools/build_vsh.py` automatically compiles with `-DPS3_VSH_SDL2` and links SDL2. Run with `--window` (or `PS3_VSH_WINDOW=1`) to open a live interactive XMB window with keyboard and USB/Bluetooth DualShock 3/4/5 gamepad support:

```sh
./work/vsh-aot/ps3-vsh-boot work/vsh.elf --window --fps 144 --no-vsync \
  --dev-flash work/dev_flash/dev_flash --dev-flash2 work/flash2 \
  --dev-flash3 work/flash3 --dev-hdd0 work/hdd0
```

CLI display & performance flags (`--help` lists all options):
- `--window` — open the interactive SDL2 window (HiDPI-aware).
- `--size <WxH|1080p|1440p|4k|ultrawide>` — set initial PC window size (e.g. `2560x1440`, `3840x2160`, `3440x1440`).
- `--fullscreen` — start in native borderless fullscreen.
- `--aspect <fit|fill|stretch>` — aspect scaling mode for ultrawide / 16:10 / 4:3 displays.
- `--fps <Hz|auto|uncapped>` (alias `--refresh`) — set target FPS / refresh rate (e.g. `60`, `120`, `144`, `240`, `30`, `auto`, or `uncapped`).
- `--vsync` / `--no-vsync` — enable or disable VSync (Vulkan + SDL).
- `--display <1080p|1080i|720p|480p>`, `--renderer <vulkan|software>`, `--show-fps`, `--single-ppu`.
- `--internet` / `--no-internet` (`PS3_VSH_INTERNET=1` or `[network] internet = true` in `ps3-vsh.ini`) — enable direct host DNS + TCP/UDP internet access for the XMB Internet Browser (`webbrowser_plugin` / `webrender_plugin` / `silk_*` PRXs). PlayStation domains still route to the local `services/psn` service.
- `--config <FILE>`, `--save-config`, `--no-config` — load/save persistent settings in `ps3-vsh.ini` (auto-loaded from the current directory if present; once `vsh` and mounts are saved, you can launch with `./work/vsh-aot/ps3-vsh-boot` and zero arguments).

Live window hotkeys (no restart needed):
- **`F2`**: Cycle refresh/FPS target (`Auto` → `60 Hz` → `120 Hz` → `144 Hz` → `240 Hz` → `Uncapped` → `30 Hz`)
- **`F3`**: Toggle VSync on/off live (recreates Vulkan swapchain or SDL renderer)
- **`F4`**: Toggle live FPS/Hz/VSync/Aspect readout in the window title bar
- **`F5`**: Cycle aspect scaling mode (`Fit 16:9` → `Fill` → `Stretch`)
- **`F6`**: Save current display settings (size, fullscreen, aspect, FPS/Hz, VSync) and mounts to `ps3-vsh.ini`
- **`F11`**: Toggle borderless fullscreen

Default keyboard bindings in `PS3_VSH_WINDOW=1` / `--window` mode:
- **Arrow keys / WASD**: D-pad
- **Enter / Z / Space**: Cross (`✕`)
- **Escape / X / Backspace**: Circle (`○`)
- **T / I**: Triangle (`△`)
- **Q / J**: Square (`□`)
- **P**: Start, **Tab**: Select, **Home / F1**: PS Button

Useful headless / debugging environment variables:
- `PS3_VSH_RENDERER=software` — draw on the CPU instead of with Vulkan.
- `PS3_VSH_REFRESH=<Hz|auto|uncapped>` — set display/vblank refresh pacing (`auto` matches the host monitor when a window is open or 59.94 Hz headless; e.g. `120`, `144`, `240`, `30`, or `uncapped`/`0` for unlocked FPS).
- `PS3_VSH_VSYNC=0` — disable vsync in both Vulkan (`IMMEDIATE`/`MAILBOX`) and SDL software present.
- `PS3_VSH_PARALLEL_PPU=0` — disable multi-core parallel PPU execution (enabled by default) and serialize PPU threads under the single execution lock.
- `PS3_VSH_FPS=1` — log the frame rate, the queued sound and the dropouts every two seconds. `[USE]` lines show the processor use of the busiest threads.
- `PS3_VSH_AUDIO=shared|exclusive|off` — see [Sound](#sound). `PS3_VSH_AUDIO_CAPTURE=<FILE>` records what VSH plays to a WAV file.
- `PS3_VSH_LOG=all` — log every system call. Normally only the first 200 of each kind are.
- `PS3_VSH_FAST_RENDER=1` — with `PS3_VSH_DUMP_FROM_FRAME`, draws nothing before that frame.
- `PS3_VSH_EXIT_AFTER_FRAME=<N>` — exit cleanly after `<N>` RSX flips.
- `PS3_VSH_DUMP_FRAMES=<N,N,...>` — dump these frames. With `PS3_VSH_FAST_RENDER=1`, only they are drawn.
- `PS3_VSH_DUMP_FROM_FRAME=<N>` — dump PPM screenshots (`work/rsx_frame_<N>.ppm`) starting at frame `<N>` (every 10 frames).
- `PS3_VSH_INPUT="160:up,180:cross"` — scripted DualShock 3 button presses at specific frame numbers.
- `PS3_VSH_RSX_TRACE=<N>` — describe every draw of frame `<N>`.
- `PS3_VSH_RSX_CAPTURE=<N>` — record frame `<N>` for `tests/rsx_replay.cpp`.
- `PS3_VSH_VULKAN_VALIDATE=1` — run with the Vulkan validation layer. `PS3_VSH_VULKAN_TRACE=1` logs copies back to guest memory, and `PS3_VSH_SPIRV_DUMP=<DIR>` keeps the translated shaders.
- `PS3_VSH_SPU_TRACE=1` — log SPU thread exits and interrupt mailbox calls.
- `PS3_VSH_SPU_CHECK=1` — report SPU code that has no translation. `PS3_VSH_SPU_INTERPRET=1` interprets all of it.

`tests/rsx_test.cpp` checks the renderers on hand-assembled programs, and with `--vulkan` runs every shader instruction with random operands on both. `tests/execution_lock_test.cpp` checks that PPU threads never end up waiting for each other. `tests/spu_test.cpp` checks the SPUs, including atomics between two threads. `tests/spu_native_test.cpp` runs the translated SPU programs from random states and compares registers, memory and channel operations with the interpreter. `tests/pfd_test.cpp` checks the protected file databases that trophies are kept in. `tests/audio_test.cpp` plays a tone through the audio ring and checks what a sound device gets, at several rates. The first comment of each has the build command.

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
