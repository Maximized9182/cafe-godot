#include "swkbd_wiiu.h"

#include "platform/wiiu/api/api.h"
#include "wiiu_gx2.h"

#include "core/object/object.h"
#include "core/string/ustring.h"

#include <coreinit/filesystem.h>
#include <coreinit/memdefaultheap.h>
#include <nn/swkbd.h>
#include <sndcore2/core.h>

#include <string.h>

namespace {

using namespace nn::swkbd;

bool created = false;
RegionType created_region = RegionType::Europe;
void *work_memory = nullptr;
FSClient *fs_client = nullptr;

bool active = false; // Appeared and not yet finished.
bool fading = false; // Finished, and the fade-out is still drawing.

VPADStatus vpad_status = {};
bool vpad_valid = false;
KPADStatus kpad_status[4] = {};
bool kpad_valid[4] = {};
int controller = 4; // The controller used last.

// swkbd keeps the pointers it is given until the form is closed.
Char16String initial_text, hint_text, ok_text;

bool create(RegionType p_region) {
	if (created) {
		if (created_region == p_region) {
			return true;
		}
		wiiu_swkbd_release(); // The region can't change on a live keyboard.
	}
	FSInit();
	fs_client = (FSClient *)MEMAllocFromDefaultHeapEx(sizeof(FSClient), 0x40);
	if (!fs_client) {
		return false;
	}
	FSAddClient(fs_client, FS_ERROR_FLAG_NONE);
	CreateArg arg;
	arg.regionType = p_region;
	arg.fsClient = fs_client;
	work_memory = MEMAllocFromDefaultHeapEx(GetWorkMemorySize(0), 0x40);
	arg.workMemory = work_memory;
	if (!work_memory || !Create(arg)) {
		if (work_memory) {
			MEMFreeToDefaultHeap(work_memory);
			work_memory = nullptr;
		}
		FSDelClient(fs_client, FS_ERROR_FLAG_NONE);
		MEMFreeToDefaultHeap(fs_client);
		fs_client = nullptr;
		return false;
	}
	created = true;
	created_region = p_region;
	return true;
}

void controller_info(ControllerInfo &r_info) {
	static VPADStatus calibrated;
	calibrated = vpad_status;
	// The keyboard wants the touch as GamePad screen coordinates, as it is in
	// the VPADRead sample after calibration.
	VPADGetTPCalibratedPoint(VPAD_CHAN_0, &calibrated.tpNormal, &calibrated.tpNormal);
	r_info.vpad = &calibrated;
	for (int i = 0; i < 4; i++) {
		r_info.kpad[i] = kpad_valid[i] ? &kpad_status[i] : nullptr;
	}
}

ControllerType to_controller_type(int p_type) {
	return p_type >= 0 && p_type <= 3 ? (ControllerType)p_type : ControllerType::DrcGamepad;
}

void finish(bool p_accepted) {
	String text;
	if (p_accepted) {
		const char16_t *str = GetInputFormString();
		if (str) {
			text = String::utf16(str);
		}
	}
	DisappearInputForm();
	active = false;
	fading = true;
	Cafe *cafe = Cafe::get_singleton();
	if (cafe) {
		cafe->emit_signal("keyboard_finished", text, p_accepted);
	}
}

} // namespace

namespace WiiUSwkbd {

bool show(const Dictionary &p_options) {
	if (active || fading) {
		return false;
	}
	// Options (all optional), see Cafe.show_keyboard() in api.h.
	const String text = p_options.get("text", "");
	const String hint = p_options.get("hint", "");
	const int max_length = p_options.get("max_length", -1);
	const int keyboard_type = p_options.get("keyboard_type", 0);
	const int input_type = p_options.get("input_type", 1);
	const int password_mode = p_options.get("password_mode", 0);
	const bool allow_new_line = p_options.get("allow_new_line", false);
	const bool suggestions = p_options.get("word_suggestions", true);
	const bool copy_paste = p_options.get("copy_paste_buttons", false);
	const bool highlight = p_options.get("highlight_text", false);
	const bool sound = p_options.get("sound", true);
	const String ok = p_options.get("ok_text", "");
	const String left = p_options.get("numpad_left", "");
	const String right = p_options.get("numpad_right", "");
	const int language = p_options.get("language", (int)LanguageType::English);
	const int region = p_options.get("region", (int)RegionType::Europe);
	const int layout = p_options.get("layout", (int)KeyboardLayout::LanguageDefault);
	const int forced_controller = p_options.get("controller", -1);

	if (!create((RegionType)CLAMP(region, 0, 5))) {
		return false;
	}
	MuteAllSound(!(sound && AXIsInit()));

	initial_text = text.utf16();
	hint_text = hint.utf16();
	ok_text = ok.utf16();

	AppearArg arg;
	ConfigArg &config = arg.keyboardArg.configArg;
	config.languageType = (LanguageType)CLAMP(language, 0, 11);
	config.keyboardMode = (KeyboardMode)CLAMP(keyboard_type, 0, 3);
	config.keyboardLayout = (KeyboardLayout)CLAMP(layout, 0, 19);
	const int use = forced_controller >= 0 ? forced_controller : controller;
	config.controllerType = to_controller_type(use);
	config.drawSysWiiPointer = use <= 3;
	config.showWordSuggestions = suggestions;
	config.disableNewLine = !allow_new_line;
	if (!ok.is_empty()) {
		config.okString = ok_text.get_data();
	}
	if (!left.is_empty()) {
		config.numpadCharLeft = (char16_t)left[0];
	}
	if (!right.is_empty()) {
		config.numpadCharRight = (char16_t)right[0];
	}
	InputFormArg &form = arg.inputFormArg;
	form.type = input_type == 0 ? InputFormType::InputForm0 : InputFormType::Default;
	form.initialText = initial_text.length() > 0 ? initial_text.get_data() : nullptr;
	form.hintText = hint_text.length() > 0 ? hint_text.get_data() : nullptr;
	form.maxTextLength = max_length > 0 ? max_length : -1;
	form.passwordMode = (PasswordMode)CLAMP(password_mode, 0, 2);
	form.drawInput0Cursor = true;
	form.higlightInitialText = highlight;
	form.showCopyPasteButtons = copy_paste;

	if (!AppearInputForm(arg)) {
		return false;
	}
	active = true;
	return true;
}

void hide() {
	if (active) {
		finish(false);
	}
}

bool is_active() {
	return active;
}

bool is_visible() {
	return active || fading;
}

void feed_vpad(const VPADStatus &p_status) {
	if (active || fading) {
		vpad_status = p_status;
		vpad_valid = true;
	}
}

void feed_kpad(int p_channel, const KPADStatus &p_status) {
	if ((active || fading) && p_channel >= 0 && p_channel < 4) {
		kpad_status[p_channel] = p_status;
		kpad_valid[p_channel] = true;
	}
}

void note_controller(int p_type) {
	if (p_type == controller) {
		return;
	}
	controller = p_type;
	if (active) {
		SetControllerRemo(to_controller_type(p_type));
	}
}

void update() {
	if (!active && !fading) {
		return;
	}
	ControllerInfo info;
	controller_info(info);
	Calc(info);
	if (IsNeedCalcSubThreadFont()) {
		CalcSubThreadFont();
	}
	if (IsNeedCalcSubThreadPredict()) {
		CalcSubThreadPredict();
	}
	if (active) {
		if (IsDecideOkButton(nullptr)) {
			finish(true);
		} else if (IsDecideCancelButton(nullptr)) {
			finish(false);
		}
	} else if (GetStateInputForm() == State::Hidden && GetStateKeyboard() == State::Hidden) {
		fading = false;
		vpad_valid = false;
		memset(kpad_valid, 0, sizeof(kpad_valid));
	}
}

void draw(int p_screen) {
	if (!created || !(active || fading)) {
		return;
	}
	if (p_screen == WIIU_SCREEN_TV) {
		DrawTV();
	} else {
		DrawDRC();
	}
}

} // namespace WiiUSwkbd

extern "C" void wiiu_swkbd_release(void) {
	if (!created) {
		return;
	}
	if (active) {
		// Cancelled by the system.
		active = false;
		Cafe *cafe = Cafe::get_singleton();
		if (cafe) {
			cafe->emit_signal("keyboard_finished", String(), false);
		}
	}
	fading = false;
	Destroy();
	created = false;
	if (work_memory) {
		MEMFreeToDefaultHeap(work_memory);
		work_memory = nullptr;
	}
	if (fs_client) {
		FSDelClient(fs_client, FS_ERROR_FLAG_NONE);
		MEMFreeToDefaultHeap(fs_client);
		fs_client = nullptr;
	}
}
