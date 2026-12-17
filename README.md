# Cafe Godot

Cafe Godot lets you run Godot games on a Wii U with [Aroma](https://aroma.foryour.cafe).
Build your game on a PC, export it as a `.wuhb`, then launch it from the Wii U Menu.
The engine runs directly on the console and uses its GX2 graphics and AX audio.

This branch uses Godot 4.8. The Hello demo and system keyboard have run on a
Wii U. Wii Remote pointing still needs a hardware test. For the older build with
more console testing, use [`wiiu-4.7.2`](https://github.com/Maximized9182/cafe-godot/tree/wiiu-4.7.2).

## What can I run?

Start with a small 2D project. Sprites, text, 2D meshes, parallax, animated textures,
canvas blending, and imported mipmaps work. Both particle node types work with
`ParticleProcessMaterial`. The port runs `GPUParticles2D` on the CPU. MSDF fonts support
outlines.

There's enough 3D support to build a scene out of primitives or meshes you generate in
code. You can use `MultiMeshInstance3D`, basic `StandardMaterial3D` settings such as
textures, transparency and roughness, and ambient light. One directional light can
cast shadows with up to four cascades. Each object can also use its four nearest
omni or spot lights. Procedural, panorama, physical, and custom skies work with
`cafeglsl.rpl`. The engine decompresses S3TC and BPTC textures when it loads them.

Imported meshes such as `.glb`, `.obj`, and `.mesh` currently have byte-order problems.
Skeletons, blend shapes, `Sprite3D`, `Label3D`, custom spatial shaders, omni and spot
shadows, fog, glow, and tone mapping are still missing. Networking, including
`HTTPRequest` and multiplayer, is unavailable on the Wii U.

- **Controllers.** Use the GamePad, a Wii Remote with an optional Nunchuk or Classic
  Controller, or a Pro Controller. GamePad touch and motion sensors work, as do USB
  keyboards and mice. The default `ui_accept` has no joypad binding. Bind **A**
  (joypad button 0) yourself.
  With a sensor bar, point at the TV to control the mouse. The hand tilts with the
  remote, **A** clicks and drags, and **B** right-clicks. Aim away for normal joypad
  buttons. To turn pointing off, set `input_devices/pointing/wii_remote_as_mouse`
  to `false`.
- **Audio.** Ogg Vorbis, MP3, WAV, and interactive music streams work. Enable
  `audio/driver/enable_input` to use the GamePad mic through `AudioStreamMicrophone`.
- **Game code and saves.** The port supports GDScript, Godot Physics in 2D and 3D,
  `RichTextLabel`, and regular expressions. Projects set to Jolt use Godot Physics.
  Saves under `user://` go to `sd:/wiiu/godot/<project user dir>/`.
- **HOME.** You can open the HOME Menu and close the app from there. Some games
  occasionally freeze when you press HOME.

The GamePad mirrors the TV by default. You can give it a separate view through the
[`Cafe` API](#the-cafe-api). Games run at up to 60 FPS.

## Build the Wii U template

On Linux, install Python 3, SCons, Clang, LLVM's linker plugin (`LLVMgold.so`), and
[devkitPro](https://devkitpro.org/wiki/Getting_Started) with devkitPPC, wut and
wut-tools. From the repo root, run:

```bash
export DEVKITPRO=/opt/devkitpro
export DEVKITPPC=$DEVKITPRO/devkitPPC
export PATH=$DEVKITPRO/tools/bin:$DEVKITPPC/bin:$PATH
scons platform=wiiu profile=platform/wiiu/profiles/cafe.py wiiu_lto=full -j8
```

This produces `bin/godot.wiiu.template_debug.ppc32.rpx`. The general 2D/3D profile
uses full link-time optimization to fit within the Wii U build's 32 MiB code limit.
Pass `wiiu_udp_log=no` to disable UDP logging.

### Shaders on the console

Put `cafeglsl.rpl` at `sd:/wiiu/libs/cafeglsl.rpl` for custom canvas shaders and 3D.
Build it with [the RPL build script](platform/wiiu/cafeglsl_rpl/build.sh) using the
[CafeGLSL](https://github.com/Exzap/CafeGLSL) Wii U release that contains
`lib/libcafeglsl.a`.

Canvas shaders support `fragment()`, `vertex()`, uniforms, varyings, `sampler2D`,
and screen reads through `hint_screen_texture` or `BackBufferCopy`. The renderer
ignores `light()`. Shaders that use SDF, global or instance uniforms, uniform
arrays, or vertex texture reads fall back to their blend mode. MSDF text has a
precompiled shader and can render without the RPL.

## Export a game

Use a Godot 4.8 editor and the 4.8.0 Wii U template together. If you're upgrading a 4.7 project, try the new editor on a copy first.

### From the editor

Build the Cafe Godot desktop editor with `scons platform=linuxbsd target=editor`.
Open your project and choose **Project → Export → Add → Wii U**. You can set the menu
name, author, icon, splash screens, and boot sound in the export preset.

The exporter looks for a custom template first, then an installed `wiiu_debug.rpx`,
then the versioned template under `$CAFE_GODOT_HOME`. It looks for `wuhbtool` in
`$CAFE_GODOT_HOME/bin` or on `PATH`. For larger games, enable
`binary_format/pack_on_sd` to keep the pack on the SD card beside the bundle.

### From the command line

1. Copy the RPX to `~/.local/share/cafe-godot/templates/4.8.0/wiiu_template_debug.rpx`
   and install `wuhbtool` at `~/.local/share/cafe-godot/bin/wuhbtool`. Set
   `CAFE_GODOT_HOME` if you keep these somewhere else.
2. Put the matching Godot editor on `PATH` or set `GODOT` to its binary.
3. Export with the script below. Any export preset can supply the game's resources.

```bash
platform/wiiu/tools/cafe-export.sh path/to/project mygame.wuhb --name "My Game"
```

Copy the result to `sd:/wiiu/apps/`, or pass `--upload HOST` to send it over FTP
with the `ftpiiu` plugin. `--pack-on-sd wiiu/apps/mygame` keeps the game's `.pck`
separate from the bundle. You can set artwork with `--icon`, `--tv-image`, and
`--drc-image`. For `--boot-sound FILE`, build the
[patched wuhbtool](platform/wiiu/tools/wuhbtool/build.sh). Run the script with
`--help` for every option.

## The `Cafe` API

Guard calls to `Cafe` if you also run your project in stock Godot.

```gdscript
if Engine.has_singleton("Cafe"):
    var cafe = Engine.get_singleton("Cafe")
    cafe.set_gamepad_viewport($GamePadViewport)
```

Pass a `SubViewport` to show it on the GamePad, or `null` to go back to mirroring.
The GamePad is 854×480. Touch sends screen touch, drag, and left-mouse events in the
viewport's coordinates. The Cafe desktop editor opens a separate GamePad window
where clicks act like touches. You can query it with `get_gamepad_viewport()`,
`get_gamepad_size()`, `is_available()`, and `is_wiiu()`.

For Wii Remotes on this branch, call `set_wii_remote_sideways(device, true)` for a
horizontal grip with the remote's top pointing left. Pass `false` for the default
vertical grip. Use joypad IDs 1–4 and query the setting with
`is_wii_remote_sideways(device)`.


Use `show_keyboard(options)` to open the Wii U system keyboard. It returns `true`
if it opens. The `keyboard_finished(text: String, accepted: bool)` signal carries the
result. `hide_keyboard()` cancels it, and `is_keyboard_visible()` reports whether
it's up. The keyboard follows the last controller used and takes over game input
while open. On desktop, `show_keyboard()` returns `false`.

```gdscript
cafe.show_keyboard({"text": "Player", "hint": "Name", "max_length": 12})
```

You can also configure input type, password mode, layout, language, controller,
and sound. See [the API header](platform/wiiu/api/api.h) for the full option list
and constants.

## Debugging on the Wii U

| GamePad buttons | Opens |
| --- | --- |
| `ZR` + `R` + `←` + `Y` + `B` + `L` | Stats overlay. Tap its arrow for GPU waits, draw calls, textures and memory. Drag it to move it. |
| `ZL` + `L` + `→` + `X` + `Y` + `TV` | Engine log. Scroll with the D-pad, `L`, or `R`. |

For benchmarks, set `rendering/wiiu/stats_log` to `true` to send FPS, timings, draw
calls and vertex counts over UDP every two seconds. Read them with `udplogserver`.
A crash shows the error and a backtrace on both screens. The OS and display server
both report `Cafe OS`.

## Credits

Cafe Godot is an unofficial port of [Godot Engine](https://github.com/godotengine/godot),
© Juan Linietsky, Ariel Manzur and contributors, under the [MIT license](LICENSE.txt).
The port uses [devkitPro](https://devkitpro.org), [wut](https://github.com/devkitPro/wut),
and [Aroma](https://github.com/wiiu-env).
The hand cursor art comes from [drmr's Wii Homebrew Cursors](platform/wiiu/cursors/README.md).
