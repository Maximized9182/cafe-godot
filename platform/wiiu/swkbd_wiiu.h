#pragma once

#include "core/variant/dictionary.h"

#include <padscore/kpad.h>
#include <vpad/input.h>

// The Wii U's system software keyboard (nn::swkbd), used through
// Cafe.show_keyboard() (platform/wiiu/api).
//
// - It is drawn by the library itself, in its own GX2 context state, into an
//   SRGB view of the screens' colour buffers (wiiu_gx2_swkbd_begin): the
//   keyboard's textures and shaders expect an sRGB target, and drawn into the
//   plain UNORM buffer it looks washed out.
// - It reads the GamePad (VPAD) and Wii Remotes / Pro Controllers (KPAD)
//   through the samples JoypadWiiU feeds it, and follows the controller used
//   last (GamePad or one of the four KPAD channels).
// - While it is up the game gets no controller or touch input.
namespace WiiUSwkbd {

// Opens the keyboard; the options are Cafe.show_keyboard()'s. False if it is
// already open or couldn't start.
bool show(const Dictionary &p_options);
// Closes it as if cancelled.
void hide();
// True from show() until the user has finished (it may still be fading out).
bool is_active();
// True while anything of it is on screen, fade-out included.
bool is_visible();

// Controller samples, once per frame (JoypadWiiU).
void feed_vpad(const VPADStatus &p_status);
void feed_kpad(int p_channel, const KPADStatus &p_status);
// The controller just used: 0-3 = KPAD channel (Wii Remote, Pro Controller),
// 4 = the GamePad.
void note_controller(int p_type);

// Once per frame: runs the keyboard, and finishes it when OK or Cancel is
// pressed.
void update();
// Draws it over the screen that is bound (between wiiu_gx2_swkbd_begin and
// wiiu_gx2_swkbd_end). p_screen is a WiiUScreen.
void draw(int p_screen);

} // namespace WiiUSwkbd

// ProcUI release (the HOME menu, closing): the keyboard's resources must go.
extern "C" void wiiu_swkbd_release(void);
