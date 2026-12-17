#pragma once

#include "core/math/vector2i.h"
#include "core/object/class_db.h"
#include "core/object/object.h"
#include "core/templates/rid.h"
#include "core/variant/dictionary.h"

class Viewport;
class InputEvent;
template <typename T>
class Ref;

// Cafe Godot: the Wii U's two screens, also on the desktop. Games not made for
// it get the main window on the TV, mirrored onto the GamePad. A game that
// asks for it can instead put its own Viewport on the GamePad:
//
//   if Engine.has_singleton("Cafe"):
//       Engine.get_singleton("Cafe").set_gamepad_viewport($GamePadView)
//
// The viewport is a SubViewport, usually 854x480 (the GamePad's size); it is
// shown fitted on the GamePad, and GamePad touches are delivered to it (touch
// and left-mouse events, in the viewport's own pixels) instead of to the
// main window. Passing null goes back to mirroring.
//
// The Wii U's system keyboard is show_keyboard(options): it opens over both
// screens, controlled with the GamePad (buttons or touch) or the Wii Remote /
// Pro Controller used last; the game gets no input meanwhile. When the user
// is done, the keyboard_finished(text, accepted) signal says what was typed
// (accepted is false if cancelled, with an empty text).
//
//   var cafe = Engine.get_singleton("Cafe")
//   cafe.keyboard_finished.connect(func(text, accepted): ...)
//   cafe.show_keyboard({"text": "Player", "hint": "Name", "max_length": 12})
//
// Options (all optional): text (initial text), hint, max_length (default
// unlimited), keyboard_type (KEYBOARD_*: full, numpad, ASCII only, NNID),
// input_type (INPUT_FORM_*), password_mode (PASSWORD_*), allow_new_line
// (default false), word_suggestions (default true), copy_paste_buttons,
// highlight_text (the initial text), ok_text (the OK button's label),
// numpad_left / numpad_right (the extra keys of the numpad, one character),
// language (LANGUAGE_*) and region (REGION_*, the language must fit the
// region: English, French and Spanish need USA or Europe...), layout
// (KEYBOARD_LAYOUT_*, default the language's), sound (default true) and
// controller (0-3 a Wii Remote channel, 4 the GamePad; default the one used
// last). It only exists on a real Wii U: elsewhere show_keyboard returns false.
//
// On the desktop (editor, playtests) the GamePad is a second window
// ("Cafe GamePad") showing the viewport; clicks in it are the touches.
class Cafe : public Object {
	GDCLASS(Cafe, Object);

	static inline Cafe *singleton = nullptr;
	ObjectID gamepad_viewport;
	static constexpr int WII_REMOTE_COUNT = 4;
	bool wii_remote_sideways[WII_REMOTE_COUNT] = {};
#ifndef WIIU_ENABLED
	ObjectID pc_window;
	bool pc_touching = false;
	void _open_pc_window(Viewport *p_viewport);
	void _close_pc_window();
	void _pc_window_input(const Ref<InputEvent> &p_event);
#endif

protected:
	static void _bind_methods();

public:
	enum {
		KEYBOARD_FULL = 0, // Any character.
		KEYBOARD_NUMPAD = 1,
		KEYBOARD_ASCII = 2,
		KEYBOARD_NNID = 3, // Letters, numbers, '_' and '-'.

		INPUT_FORM_SQUARES = 0, // One square per character (up to 40).
		INPUT_FORM_DEFAULT = 1, // The usual text area.

		PASSWORD_CLEAR = 0,
		PASSWORD_HIDE = 1,
		PASSWORD_FADE = 2, // Hides each character after a moment.

		LANGUAGE_JAPANESE = 0,
		LANGUAGE_ENGLISH = 1,
		LANGUAGE_FRENCH = 2,
		LANGUAGE_GERMAN = 3,
		LANGUAGE_ITALIAN = 4,
		LANGUAGE_SPANISH = 5,
		LANGUAGE_SIMPLIFIED_CHINESE = 6,
		LANGUAGE_KOREAN = 7,
		LANGUAGE_DUTCH = 8,
		LANGUAGE_PORTUGUESE = 9,
		LANGUAGE_RUSSIAN = 10,
		LANGUAGE_TRADITIONAL_CHINESE = 11,

		REGION_JAPAN = 0,
		REGION_USA = 1,
		REGION_EUROPE = 2,
		REGION_CHINA = 3,
		REGION_KOREA = 4,
		REGION_TAIWAN = 5,

		KEYBOARD_LAYOUT_DEFAULT = 19,
	};

	static Cafe *get_singleton() { return singleton; }

	// True when a second GamePad screen exists: the Wii U itself, or the
	// desktop's GamePad window. False headless.
	bool is_available() const;
	// True only on a real Wii U.
	bool is_wiiu() const;
	void set_gamepad_viewport(Viewport *p_viewport);
	Viewport *get_gamepad_viewport() const;
	Vector2i get_gamepad_size() const { return Vector2i(854, 480); }
	// The Wii U system keyboard (see above). False if it can't open (already
	// open, or not a Wii U).
	bool show_keyboard(const Dictionary &p_options = Dictionary());
	// Closes it as if cancelled (keyboard_finished is emitted).
	void hide_keyboard();
	bool is_keyboard_visible() const;
	// Godot joypad IDs 1–4. Sideways means the remote's top points left.
	void set_wii_remote_sideways(int p_device, bool p_sideways);
	bool is_wii_remote_sideways(int p_device) const;
	// The render target texture of the GamePad viewport (renderer use).
	RID get_gamepad_texture() const;

	Cafe();
	~Cafe();
};

void register_wiiu_api();
void unregister_wiiu_api();
