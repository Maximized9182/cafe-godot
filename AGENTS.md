# Cafe Godot: agent guide

Godot 4.7.2 ported to the Nintendo Wii U (Cafe OS homebrew, run through Aroma). The port lives in
`platform/wiiu/`; everything outside it is stock Godot plus a few small patches. "Cafe Godot" is
the name to use for the port, its repo and user-facing text. `README.md` is the user-facing
overview (what works, building, exporting).

If `AGENTS.local.md` exists next to this file, read it too: it holds the local, uncommitted
notes (project history, dev environment, console access, session logs).

## Build

```bash
export DEVKITPRO=/opt/devkitpro DEVKITPPC=/opt/devkitpro/devkitPPC
export PATH=$DEVKITPRO/tools/bin:$DEVKITPPC/bin:$PATH
scons platform=wiiu profile=platform/wiiu/profiles/cafe.py wiiu_lto=full -j8
```

- Output: `bin/godot.wiiu.template_debug.ppc32.rpx` (the export template). `cafe.py` is the
  general 2D/3D profile; `headless_minimal.py` is the bare one. Link with `wiiu_lto=full` for
  the cafe profile.
- Needs devkitPro (devkitPPC, wut, wut-tools) and `clang`. Clang compiles (emulated TLS, GCC's
  type sizes via `powerpc-unknown-linux-gnu`); `powerpc-eabi-g++` + `wut.specs` links.
- Editor builds are rejected on the `wiiu` platform. The desktop editor fork is a normal
  `scons platform=linuxbsd target=editor debug_symbols=no lto=none`; it includes the "Wii U"
  export platform from `platform/wiiu/export/`.
- Export a game to `.wuhb`: `platform/wiiu/tools/cafe-export.sh` (see README), or Export > Wii U
  in the desktop fork.

## Layout

- `platform/wiiu/`: `detect.py`/`SCsub` (build), `os_wiiu`, `display_server_wiiu`,
  `rasterizer_*_wiiu` + `*_storage_wiiu` (GX2 renderer), `wiiu_gx2.c` (GX2 wrapper),
  `joypad_wiiu`, `keyboard_mouse_wiiu`, `swkbd_wiiu` (system keyboard), `swkbd_wiiu` (system keyboard), `audio_driver_wiiu` (AX), `wiiu_stats` (stats overlay),
  `crash_log.c` (crash screen, ProcUI handling), `shaders/` (CafeGLSL), `export/` (editor
  exporter), `api/` (`Cafe` singleton), `tools/`, `tests/`, `test_project/`.
- Core patches outside the platform folder are kept minimal: `ppc32` re-added in
  `platform_methods.py`, atomics asserts in `core/templates/safe_*.h`, endian-aware byte swapping
  in `core/io/file_access.*`, AnimatedTexture registration, `Image::convert` decompression,
  `GPUParticles2D` twin, max fps cap in `core/config/engine.cpp`. Check `git log` before adding
  more; prefer solving things inside `platform/wiiu/`.

## Rules and pitfalls

- The Espresso CPU is **big-endian PowerPC** with no 64-bit atomics. Binary resource formats
  and anything that reads raw bytes into typed arrays need byte-order care.
- `godot_wiiu.cpp` calls `__init()` first thing in `main`: Clang doesn't emit the hidden
  `__eabi()` call that runs static constructors. Don't remove it.
- **Never call `WHBProcIsRunning()` directly**; use `wiiu_proc_is_running()` (it latches the
  first false). Calling ProcUI after shutdown panics Cafe OS.
- `platform/wiiu/api/api.cpp` is compiled into every platform build: keep it free of GX2 and
  guard Wii U code with `WIIU_ENABLED`.
- GX2: `bind()` in `wiiu_gx2.c` returns early when the colour buffer is unchanged, so state
  such as the scissor persists between canvas draws. Reset state you change.
- Render targets: RGBA8 targets and their depth buffers are placed in MEM1 (the heap left after
  the screens' buffers, "Fast memory" in `wiiu_gx2.c`) when they fit, else MEM2; blended
  overdraw in MEM2 was bandwidth bound. MEM1 goes back to the system with the foreground, so
  those targets lose their contents on HOME (depth buffers are remade). Experimental: only
  lightly tested. The stats overlay's "MEM1 free" is what is left after the fast heap.
- A SubViewport with `UPDATE_WHEN_VISIBLE` only renders if its texture was sampled
  (`TextureStorageWiiU::resolve` sets the used flag).
- The system keyboard (`swkbd_wiiu.cpp`, `Cafe.show_keyboard`) is drawn by `nn::swkbd` in its own
  GX2 context state into an SRGB view of each screen's colour buffer
  (`wiiu_gx2_swkbd_begin/end`); drawn into the UNORM buffer it looks washed out. `JoypadWiiU` is
  the only VPAD/KPAD reader: it feeds the keyboard, tracks the controller used last, and blocks
  game input while the keyboard is up. It must be freed on the ProcUI release
  (`wiiu_swkbd_release`).
- The system keyboard (`swkbd_wiiu.cpp`, `Cafe.show_keyboard`) is drawn by `nn::swkbd` in its own
  GX2 context state into an SRGB view of each screen's colour buffer
  (`wiiu_gx2_swkbd_begin/end`); drawn into the UNORM buffer it looks washed out. `JoypadWiiU` is
  the only VPAD/KPAD reader: it feeds the keyboard, tracks the controller used last, and blocks
  game input while the keyboard is up. It must be freed on the ProcUI release
  (`wiiu_swkbd_release`).
- Godot 4.7's default `ui_accept` has no joypad event. Wii U A maps to joypad button 0.
- Verify fixes on the thing that matters (driver bound, frame on the console), not on a config
  symbol being set.
- Uploading to the console: never replace the `.wuhb`/`.pck` of an app that is running or
  suspended in HOME (a failed transfer over the running bundle can freeze the console on HOME).

## Debugging

- Logs: UDP log (`wiiu_udp_log`, read with `udplogserver`), on-screen log overlay
  (`ZL`+`L`+`→`+`X`+`Y`+`TV` on the GamePad), crash screen with a backtrace on both screens.
- Stats overlay: `ZR`+`R`+`←`+`Y`+`B`+`L`. It shows fps, frame times, CPU/GPU load; the arrow
  expands it (GPU waits, textures per frame, draws, memory).
- `rendering/wiiu/stats_log=true` in the project settings logs a stats line (fps, frame/game/
  render/GPU ms, draws, vertices) over the UDP log every 2 s, without the overlay.
- `rendering/wiiu/stats_log=true` in the project settings logs a stats line (fps, frame/game/
  render/GPU ms, draws, vertices) over the UDP log every 2 s, without the overlay.
- Profile by measuring first (stats overlay, temporary timers over the UDP log) before changing
  rendering code.

## Conventions

- Commit messages: short imperative subject, then why. Don't push unless asked.
- For AI-assisted commits, add a final line like `Co-Authored By: GPT-6.2 Sol`.
  Use the exact model name when reported. If only GPT-6 is reported, keep the
  most recent exact name reported in the session until a new one is reported.
  Keep published commit history intact.
- Keep `README.md` in sync when a feature lands or a limitation goes away.
- Record session findings in `AGENTS.local.md`, not here; keep this file short and stable.
