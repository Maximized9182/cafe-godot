#pragma once

#include "core/input/input.h"

#include <vpad/input.h>

#include <cstdint>

// Controller input for Cafe Godot.
//
// One place reads every controller once per frame (VPAD's `trigger` bits are
// per read call, so a second reader would steal button presses):
// - device 0: the Wii U GamePad (VPAD);
// - devices 1-4: Wii Remotes on KPAD channels 0-3, with or without a
//   Nunchuk, Classic Controller or Wii U Pro Controller (Bloopair-connected
//   third-party pads show up as Pro Controllers).
//
// Buttons map by their printed label: the Wii U "A" button is JoyButton::A,
// "B" is JoyButton::B and so on (the user's choice; note that the bottom face
// button is B on Nintendo pads, unlike Xbox-style JoyButton::A). The GUIDs are
// not in Godot's mapping database, so Input passes the raw JoyButton/JoyAxis
// values through unchanged.
//
// The GamePad's motion sensors go to Godot twice: as joypad motion sensors of
// device 0 (Input.get_joy_accelerometer/gyroscope, after
// set_joy_motion_sensors_enabled), and as the device sensors
// (Input.get_accelerometer/gyroscope/gravity/magnetometer, as on a phone,
// with the GamePad screen as the phone).
class JoypadWiiU {
public:
	static constexpr int KPAD_CHANNELS = 4;
	static constexpr int GAMEPAD_DEVICE = 0;

	JoypadWiiU(Input *p_input);
	~JoypadWiiU();

	// Reads all controllers and sends Godot input events for what changed.
	void process();

	// The GamePad sample of the last process() call (for the log console).
	uint32_t get_gamepad_hold() const { return gamepad_hold; }
	uint32_t get_gamepad_trigger() const { return gamepad_trigger; }

private:
	struct Device {
		bool connected = false;
		int kind = -1; // Controller type; a change reconnects the device.
		uint64_t buttons = 0; // Bitmask of JoyButton values currently down.
		float axes[(int)JoyAxis::SDL_MAX] = {};
		// What the controller does, before blocking (see input_blocked).
		uint64_t raw_buttons = 0;
		float raw_axes[(int)JoyAxis::SDL_MAX] = {};
	};

	Input *input = nullptr;
	Device devices[1 + KPAD_CHANNELS];

	// While the system keyboard is up (and until the buttons used on it are
	// let go), the game gets neither buttons, sticks nor touches. raw_any is
	// whether any controller was being used this frame.
	bool input_blocked = false;
	bool raw_any = false;
	bool raw_touching = false;
	// The controller that did something new (a press, a stick pushed, a
	// touch) is what the keyboard follows.
	void note_controller(int p_device);

	// GamePad touchscreen, sent as touch index 0 (Godot emulates the mouse).
	bool touching = false;
	Vector2 touch_position; // Window coordinates.

	uint32_t gamepad_hold = 0;
	uint32_t gamepad_trigger = 0;

	// Tells Input that the GamePad has motion sensors.
	class GamePadFeatures : public Input::JoypadFeatures {
	public:
		bool motion_enabled = false;
		bool has_joy_motion_sensors() const override { return true; }
		void set_joy_motion_sensors_enabled(bool p_enable) override { motion_enabled = p_enable; }
	};
	GamePadFeatures gamepad_features;
	Vector3 gravity; // Low-passed accelerometer (device sensors' gravity).
	void process_motion(const VPADStatus &p_status);

	void set_connected(int p_device, int p_kind, const String &p_name, const String &p_guid);
	void set_disconnected(int p_device);
	void update_buttons(int p_device, uint64_t p_buttons, uint64_t p_suppress = 0);
	void update_axis(int p_device, JoyAxis p_axis, float p_value);

	void process_gamepad();
	void process_touch(const VPADTouchData &p_touch);
	struct RemotePointer {
		bool valid = false;
		Vector2 position; // Normalized TV coordinates in [-1, 1].
		Vector2 horizon; // Wii Remote roll, with positive Y down.
		uint64_t joy_buttons = 0;
		uint8_t buttons = 0; // A and B, in the same bit order as USB mouse buttons.
		uint8_t previous_buttons = 0;
		uint8_t buttons_until_release = 0;
		bool routed_as_mouse = false;
	};
	RemotePointer remote_pointers[KPAD_CHANNELS];
	int pointer_channel = -1;
	bool pointer_enabled = true;
	void process_kpad(int p_channel);
	void process_kpad_buttons_and_pointer();
};
