# Cafe Godot

A Wii U port of [Godot Engine](https://godotengine.org) 4.8.0, for consoles running
[Aroma](https://aroma.foryour.cafe). It adds a `wiiu` platform (`platform/wiiu/`) that builds
Godot's export templates as a Wii U executable (`.rpx`). Games made in the regular Godot editor
are packed into a `.wuhb` with the template and run on the console.

It is not an emulator or a reimplementation: it's Godot itself, compiled for the Wii U's
PowerPC CPU, with new backends for the display, GPU (GX2), input, audio (AX), file system and
the HOME menu.

> **Experimental 4.8 upgrade.** Console testing of this version is pending.
> The previous 4.7.2 build ran several full 2D games, including a [Friday Night Funkin'
> engine](https://github.com/cherrythecool/funkin_godot), [this DELTARUNE fangame](https://gamejolt.com/games/no_cats/1113174) and an [Undertale RPG engine made by me](https://github.com/Maximized9182/LVENGINE). Expect rough edges.

## What works

- **2D rendering on GX2**: sprites, text (TTF fonts), nine-patches, polygons, 2D meshes and
  multimeshes, `CPUParticles2D` and `GPUParticles2D` (drawn through an internal
  `CPUParticles2D`, so only `ParticleProcessMaterial` particles), `Parallax2D`, animated textures, and the canvas blend modes
  (mix, add, subtract, multiply, premultiplied alpha), and mipmaps for textures imported with
  them (the `*_WITH_MIPMAPS` filters). The same image goes to the TV and the GamePad.
- **MSDF fonts** (`FontFile.multichannel_signed_distance_field`), with outlines.
- **3D, early**: `MeshInstance3D` with primitive meshes (box, sphere, plane, cylinder...) and
  meshes made at run time (`SurfaceTool`, `ArrayMesh` from arrays), 3D `MultiMeshInstance3D`,
  depth, and `StandardMaterial3D` basics: albedo colour and texture, UV1 scale/offset, vertex
  colour, unshaded, alpha transparency (sorted), alpha scissor, cull and depth modes, and
  roughness/metallic/specular. Lighting: the environment's ambient light, one
  `DirectionalLight3D` with shadows (up to 4 cascades) and the four nearest `OmniLight3D`s or
  `SpotLight3D`s per object, with GGX specular. Procedural, panorama and physical skies (and
  custom sky shaders) draw behind the scene. Needs `cafeglsl.rpl` (see "Canvas shaders").
  VRAM-compressed (S3TC/BPTC)
  textures, which Godot imports 3D textures as, are decompressed when they load.
- **Input**: Wii U GamePad (buttons, sticks, touchscreen, motion sensors), Wii Remote (with
  Nunchuk or Classic Controller) and Pro Controller, as Godot joypads. Button 0 is A, as on an
  Xbox pad. USB keyboards and mice work too. Point a Wii Remote at the TV with a sensor bar
  to move the mouse. A clicks or drags and B right-clicks while that remote controls the
  pointer. Aim away from the screen for normal joypad buttons. The hand rotates with the remote
  and appears on the TV
  and on the GamePad when it mirrors the TV. Set `input_devices/pointing/wii_remote_as_mouse` to `false`
  to use the remote as a joypad only.
- **Microphone**: the GamePad's, through `AudioStreamMicrophone` (enable
  `audio/driver/enable_input`).
- **Audio** through AX, with Ogg Vorbis, MP3 and WAV.
- **GDScript**, 2D and 3D physics (Godot Physics; projects set to Jolt use it too), `RichTextLabel`, RegEx, interactive music
  (`AudioStreamSynchronized` and friends).
- **Saves**: `user://` is `sd:/wiiu/godot/<project user dir>/`.
- **HOME menu**, closing from HOME and `Close/Restart Game` plugin.
- **Crash screen** with the error and a backtrace on both screens.

## What doesn't (yet)

- **3D, the rest**: imported models (`.glb`, `.obj`, `.mesh`: their vertex data is read
  with the wrong byte order), shadows from omni and spot lights, fog, glow and tone mapping, custom `spatial` shaders (drawn as plain materials),
  skeletons and blend shapes, `Sprite3D` and `Label3D`.
- **Shaders, partly**: see "Canvas shaders" below. Shaders with SDF, global/instance uniforms,
  uniform arrays or textures read in `vertex()` draw without the shader (blend mode only).
- Networking (`HTTPRequest`, multiplayer), the editor itself.
- Known issue: rarely, pressing HOME freezes the console in some games. Still being
  investigated.

## Canvas shaders

`canvas_item` shaders work: Godot's shader compiler turns them into GLSL, and
[CafeGLSL](https://github.com/Exzap/CafeGLSL) compiles that for GX2 on the console when the
shader loads (a few ms each). `fragment()` and `vertex()`, uniforms, `set_shader_parameter`,
`sampler2D` parameters, varyings, the screen texture (`hint_screen_texture`, and `BackBufferCopy`
nodes), `TIME`, `TEXTURE`, `UV`, `COLOR`, `SCREEN_UV` and friends are supported. `light()` is
ignored.

This needs `cafeglsl.rpl` on the SD card at `sd:/wiiu/libs/cafeglsl.rpl`. Build it with
`platform/wiiu/cafeglsl_rpl/build.sh` from CafeGLSL's Wii U release (the folder with
`lib/libcafeglsl.a`). Without it, shaders draw as before and MSDF text uses a precompiled shader.

## Building the export template

Requirements, on Linux:

- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with `wut` and `wut-tools`
  (`wuhbtool`), at `/opt/devkitpro` or `$DEVKITPRO`.
- `clang`: the platform is compiled with Clang, which provides the thread-local storage wut
  lacks. Linking still uses devkitPPC's GCC, `wut.specs`, newlib and libstdc++.
- Python 3 and SCons.

```bash
export DEVKITPRO=/opt/devkitpro
export DEVKITPPC=$DEVKITPRO/devkitPPC
export PATH=$DEVKITPRO/tools/bin:$DEVKITPPC/bin:$PATH
scons platform=wiiu profile=platform/wiiu/profiles/cafe.py wiiu_lto=full -j8
```

This produces `bin/godot.wiiu.template_debug.ppc32.rpx`. `profiles/cafe.py` is the general 2D/3D
profile. Pass `wiiu_udp_log=no` to stop sending engine
output over the network (it goes to `udplogserver` on your PC by default).

`wiiu_lto=full` (link-time optimization) is needed for the cafe profile: the program's code
must stay under 32 MB (the build stops past that), and the profile only fits with LTO.
It needs LLVM's linker plugin (`LLVMgold.so`, part of the `llvm` package on most
distributions). `wiiu_lto=thin` is faster to link but saves less.

## Exporting a game

Use a copy of your project when testing the 4.8 editor. Re-export its pack with 4.8
and use the matching 4.8.0 template. The 4.7.2 template can stay in its own directory.

`platform/wiiu/tools/cafe-export.sh` exports a project and packs it into a `.wuhb` with an icon
and a name on the Wii U Menu:

1. Put the template at `~/.local/share/cafe-godot/templates/4.8.0/wiiu_template_debug.rpx` and
   `wuhbtool` at `~/.local/share/cafe-godot/bin/wuhbtool`, or set `CAFE_GODOT_HOME`.
2. Run it with a Godot 4.8 editor on your `PATH`, or set `GODOT`:

```bash
platform/wiiu/tools/cafe-export.sh path/to/project mygame.wuhb --name "My Game" --upload 192.168.1.x
```

- `--upload HOST` copies the result to `sd:/wiiu/apps/` over FTP (the `ftpiiu` plugin).
- `--pack-on-sd wiiu/apps/mygame` keeps the game's `.pck` outside the bundle, as a file on the
  SD card. This is recommended for large games.
- `--icon`, `--tv-image` and `--drc-image` set the menu icon and splash screens.
- `--boot-sound FILE` plays a sound when the app starts from the Wii U Menu (any audio file;
  splash screens are made from the game's boot splash if you don't give any). It needs the
  patched `wuhbtool` from `platform/wiiu/tools/wuhbtool/build.sh`.
- `--help` lists everything.

Any export preset works. It only decides which resources go into the pack; the template does
the rest.

### From the editor

The desktop editor fork (`scons platform=linuxbsd target=editor`, installed as `godot-cafe`)
opens normal Godot projects and adds a **Wii U** export platform: Project > Export > Add > Wii U
packs the project, the template and `wuhbtool` straight into a `.wuhb`, with the pack embedded
(or `binary_format/pack_on_sd` to keep it on the SD card). It has options for the name, author,
icon, splashes and boot sound. It finds the template as a custom template option, an installed
export template `wiiu_debug.rpx`, or `$CAFE_GODOT_HOME/templates/<version>/wiiu_template_debug.rpx`
(`wuhbtool` is looked up in `$CAFE_GODOT_HOME/bin` or `PATH`).

## The `Cafe` API

The engine registers a `Cafe` singleton (use `Engine.has_singleton("Cafe")` to keep a game
running on regular Godot):

```gdscript
if Engine.has_singleton("Cafe"):
    Engine.get_singleton("Cafe").set_gamepad_viewport($GamePadViewport)
```

- `set_gamepad_viewport(SubViewport)` shows that viewport on the GamePad instead of mirroring
  the TV (`null` mirrors again). GamePad touches go to it as `InputEventScreenTouch`,
  `InputEventScreenDrag` and left-mouse events, in the viewport's pixels.
- `get_gamepad_viewport()`, `get_gamepad_size()` (854x480), `is_available()`, `is_wiiu()`.
- `set_wii_remote_sideways(device, sideways)` changes the D-pad mapping of a Wii Remote
  (Godot joypad ID 1–4). Pass `true` for the horizontal grip with the remote's top pointing
  left, or `false` for the default vertical grip. `is_wii_remote_sideways(device)` returns
  the current setting. GamePad, Classic Controller and Pro Controller mappings stay the same.
- `show_keyboard(options := {})` opens the system software keyboard (`nn::swkbd`) and returns
  `true` if it opened; `hide_keyboard()` cancels it, `is_keyboard_visible()` tells if it is up.
  The result arrives in the `keyboard_finished(text: String, accepted: bool)` signal. The keyboard
  follows the controller used last (GamePad or Wii Remote/Pro Controller) and the game gets no
  input while it is open. On desktop `show_keyboard` returns `false`.
  Options (all optional): `text`, `hint`, `max_length`, `ok_text`, `keyboard_type`
  (`KEYBOARD_FULL`, `KEYBOARD_NUMPAD`, `KEYBOARD_ASCII`, `KEYBOARD_NNID`), `input_type`
  (`INPUT_FORM_SQUARES`, `INPUT_FORM_DEFAULT`), `password_mode` (`PASSWORD_CLEAR`, `PASSWORD_HIDE`,
  `PASSWORD_FADE`), `allow_new_line`, `word_suggestions`, `copy_paste_buttons`, `highlight_text`,
  `numpad_left`, `numpad_right`, `sound`, `language` (`LANGUAGE_*`), `region` (`REGION_*`),
  `layout`, `controller` (0-3 Wii Remote/Pro Controller channel, 4 GamePad; default: last used).

In the Cafe Godot editor (and any desktop build with a display) the GamePad is a second window,
"Cafe GamePad", where clicks act as touches.

Godot 4.8's default `ui_accept` has no joypad event, so bind joypad buttons yourself (the Wii U
A button is joypad button 0).

The frame rate is capped at 60 (`application/run/max_fps` above 60 counts as 60).

## On the console

| Combo (on the GamePad) | What it does |
|---|---|
| `ZR` + `R` + `←` + `Y` + `B` + `L` | Stats overlay: a compact table at the top left with fps, frame times, CPU and GPU load. Tap the arrow at its top right on the GamePad for the details (memory, draw calls, textures, GPU waits). Drag it to any corner. |
| `ZL` + `L` + `→` + `X` + `Y` + `TV` | Log overlay: engine output on screen. D-pad, `L` and `R` scroll it. |

Set `rendering/wiiu/stats_log` to `true` in the project settings to also print a stats line (fps, frame, game, render and GPU ms, draws, vertices) to the UDP log every 2 seconds.

The OS name and display server are both reported as `"Cafe OS"` (`OS.get_name()`).

## Credits and license

Cafe Godot is based on [Godot Engine](https://github.com/godotengine/godot), © Juan Linietsky,
Ariel Manzur and the Godot Engine contributors, and is released under the same
[MIT license](LICENSE.txt). Godot's original readme is at
[godotengine/godot](https://github.com/godotengine/godot/blob/master/README.md).

Built with [devkitPro](https://devkitpro.org), [wut](https://github.com/devkitPro/wut) and the
[Aroma](https://github.com/wiiu-env) homebrew environment. This is an unofficial project, not
affiliated with the Godot Foundation or Nintendo.
