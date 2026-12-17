#include "rasterizer_wiiu.h"
#include "swkbd_wiiu.h"

#include "platform/wiiu/api/api.h"

#include "keyboard_mouse_wiiu.h"

#include "core/io/image.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "scene/resources/texture.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_default.h"

// wiiu_stats.cpp: frame timing marks for the stats overlay.
extern "C" void wiiu_stats_mark(int p_mark);

// ===========================================================================
// RasterizerWiiU
// ===========================================================================

// Geometry of the last blit to the GamePad, for mapping touches back.
static struct {
	bool valid = false;
	Size2 rt_size; // Render-target pixels.
	Rect2 drc_rect; // Where the render target was drawn on the GamePad.
	Rect2 window_rect; // Where Godot thinks it is in the window (BlitToScreen::dst_rect).
} last_drc_blit;

// The same for both screens ([WiiUScreen]), for drawing the mouse cursor.
static struct {
	bool valid = false;
	Size2 rt_size;
	Rect2 screen_rect;
	Rect2 window_rect;
} last_blit[2];

// Window pixel -> render-target pixel -> screen pixel.
static bool window_to_screen(WiiUScreen p_screen, const Vector2 &p_window, Vector2 &r_screen) {
	const auto &b = last_blit[p_screen];
	if (!b.valid || b.rt_size.x <= 0 || b.rt_size.y <= 0) {
		return false;
	}
	Vector2 rt = p_window;
	if (b.window_rect.size.x > 0 && b.window_rect.size.y > 0) {
		rt = (p_window - b.window_rect.position) * b.rt_size / b.window_rect.size;
	}
	r_screen = b.screen_rect.position + rt * b.screen_rect.size / b.rt_size;
	return true;
}

bool rasterizer_wiiu_tv_pointer_to_window(const Vector2 &p_pointer, Vector2 &r_window) {
	// KPAD reports -1..1 with positive X right and positive Y down.
	if (!(Math::abs(p_pointer.x) <= 1.0f && Math::abs(p_pointer.y) <= 1.0f)) {
		return false;
	}
	uint32_t width, height;
	wiiu_gx2_screen_size(WIIU_SCREEN_TV, &width, &height);
	const Vector2 tv = (p_pointer + Vector2(1, 1)) * 0.5f * Vector2(width - 1, height - 1);
	const auto &blit = last_blit[WIIU_SCREEN_TV];
	if (!blit.valid) {
		r_window = tv;
		return true;
	}
	if (!blit.screen_rect.has_point(tv)) {
		return false;
	}
	r_window = blit.window_rect.position +
			(tv - blit.screen_rect.position) * blit.window_rect.size / blit.screen_rect.size;
	return true;
}

// An arrow cursor (white with a black edge) with its tip at p_tip.
static void draw_cursor(const Vector2 &p_tip) {
	const float x = p_tip.x, y = p_tip.y;
	WiiUVertex v[6] = {};
	const float outer[3][2] = { { x - 1.5f, y - 2.5f }, { x - 1.5f, y + 20.0f }, { x + 15.0f, y + 14.5f } };
	const float inner[3][2] = { { x, y }, { x, y + 16.0f }, { x + 11.5f, y + 12.0f } };
	for (int i = 0; i < 3; i++) {
		v[i].x = outer[i][0];
		v[i].y = outer[i][1];
		v[i].a = 1.0f; // Black.
		v[3 + i].x = inner[i][0];
		v[3 + i].y = inner[i][1];
		v[3 + i].r = v[3 + i].g = v[3 + i].b = v[3 + i].a = 1.0f;
	}
	wiiu_gx2_draw(nullptr, WIIU_PRIM_TRIANGLES, nullptr, 0, false, v, 6);
}

extern "C" {
extern const uint8_t wiiu_cursor_generic_point[];
extern const size_t wiiu_cursor_generic_point_size;
extern const uint8_t wiiu_cursor_generic_grab[];
extern const size_t wiiu_cursor_generic_grab_size;
}

static WiiUTexture *load_cursor_texture(const uint8_t *p_png, size_t p_size) {
	Vector<uint8_t> bytes;
	bytes.resize(p_size);
	memcpy(bytes.ptrw(), p_png, p_size);
	Ref<Image> image;
	image.instantiate();
	if (image->load_png_from_buffer(bytes) != OK) {
		return nullptr;
	}
	image->convert(Image::FORMAT_RGBA8);
	const Vector<uint8_t> rgba = image->get_data();
	return wiiu_gx2_texture_create(image->get_width(), image->get_height(), rgba.ptr());
}

void RasterizerWiiU::_draw_remote_cursor(const Vector2 &p_tip, const Vector2 &p_axis, WiiUScreen p_screen, bool p_pressed) {
	if (!remote_cursor_loaded) {
		remote_cursor_loaded = true;
		remote_cursor_point = load_cursor_texture(wiiu_cursor_generic_point, wiiu_cursor_generic_point_size);
		remote_cursor_grab = load_cursor_texture(wiiu_cursor_generic_grab, wiiu_cursor_generic_grab_size);
	}
	WiiUTexture *image = p_pressed && remote_cursor_grab ? remote_cursor_grab : remote_cursor_point;
	if (!image) {
		draw_cursor(p_tip);
		return;
	}

	// drmr's 96x96 Wii Homebrew Cursors have their click hotspot at (48, 48).
	const float half_size = p_screen == WIIU_SCREEN_TV ? 48.0f : 32.0f;
	// Rotate the quad around the click hotspot. Screen Y increases downward.
	const Vector2 right = p_axis * half_size;
	const Vector2 down = Vector2(-p_axis.y, p_axis.x) * half_size;
	const Vector2 tl = p_tip - right - down;
	const Vector2 tr = p_tip + right - down;
	const Vector2 br = p_tip + right + down;
	const Vector2 bl = p_tip - right + down;
	const WiiUVertex vertices[] = {
		{ tl.x, tl.y, 0, 0, 0, 1, 1, 1, 1 },
		{ tr.x, tr.y, 0, 1, 0, 1, 1, 1, 1 },
		{ br.x, br.y, 0, 1, 1, 1, 1, 1, 1 },
		{ tl.x, tl.y, 0, 0, 0, 1, 1, 1, 1 },
		{ br.x, br.y, 0, 1, 1, 1, 1, 1, 1 },
		{ bl.x, bl.y, 0, 0, 1, 1, 1, 1, 1 },
	};
	wiiu_gx2_draw(nullptr, WIIU_PRIM_TRIANGLES, image, WIIU_FILTER_LINEAR, false, vertices, 6);
}

// Geometry of the last GamePad viewport (Cafe) shown on the GamePad.
static struct {
	bool valid = false;
	Size2 rt_size;
	Rect2 drc_rect;
} last_gp_blit;

bool rasterizer_wiiu_drc_to_gamepad_viewport(const Vector2 &p_drc, Vector2 &r_pos) {
	if (!last_gp_blit.valid || !last_gp_blit.drc_rect.has_point(p_drc)) {
		return false;
	}
	r_pos = (p_drc - last_gp_blit.drc_rect.position) * last_gp_blit.rt_size / last_gp_blit.drc_rect.size;
	return true;
}

bool rasterizer_wiiu_drc_to_window(const Vector2 &p_drc, Vector2 &r_window) {
	if (!last_drc_blit.valid || last_drc_blit.drc_rect.size.x <= 0 || last_drc_blit.drc_rect.size.y <= 0) {
		// No blit yet: scale the GamePad screen to the 1280x720 window.
		r_window = p_drc * (1280.0f / 854.0f);
		return true;
	}
	const Rect2 &drc = last_drc_blit.drc_rect;
	if (!drc.has_point(p_drc)) {
		return false;
	}
	// GamePad pixel -> render-target pixel -> window pixel.
	const Vector2 rt = (p_drc - drc.position) * last_drc_blit.rt_size / drc.size;
	const Rect2 &win = last_drc_blit.window_rect;
	if (win.size.x > 0 && win.size.y > 0) {
		r_window = win.position + rt * win.size / last_drc_blit.rt_size;
	} else {
		r_window = rt;
	}
	return true;
}

RasterizerWiiU::RasterizerWiiU() {
	// Swap the dummy pieces that need to be real. Deleting the old ones first
	// lets the new ones register as their singletons.
	memdelete(canvas);
	canvas = memnew(RasterizerCanvasWiiU);
	memdelete(texture_storage);
	texture_storage = memnew(TextureStorageWiiU);
	memdelete(utilities);
	utilities = memnew(UtilitiesWiiU);
	memdelete(mesh_storage);
	mesh_storage = memnew(MeshStorageWiiU);
	memdelete(material_storage);
	material_storage = memnew(MaterialStorageWiiU);
	memdelete(light_storage);
	light_storage = memnew(LightStorageWiiU);
	memdelete(scene);
	scene = memnew(RasterizerSceneWiiU);
}

RasterizerWiiU::~RasterizerWiiU() {
	wiiu_gx2_texture_free(remote_cursor_point);
	wiiu_gx2_texture_free(remote_cursor_grab);
}

void RasterizerWiiU::begin_frame(double p_frame_step) {
	RasterizerDummy::begin_frame(p_frame_step);
	wiiu_stats_mark(1); // Rendering starts.
	wiiu_gx2_frame_begin();
	blitted = false;
}

// Fits the render targets onto one screen: the largest whole-number scale
// that fits (crisp pixels, nearest filtering), or a smooth downscale if the
// target is bigger than the screen. Ignores Godot's window rect on purpose,
// so the TV and the GamePad each get their own fit.
void RasterizerWiiU::_blit_to_screen(WiiUScreen p_screen, const RenderingServerTypes::BlitToScreen *p_render_targets, int p_amount) {
	TextureStorageWiiU *ts = TextureStorageWiiU::get_wiiu_singleton();
	RasterizerCanvasWiiU *cv = static_cast<RasterizerCanvasWiiU *>(canvas);
	uint32_t sw, sh;
	wiiu_gx2_screen_size(p_screen, &sw, &sh);
	wiiu_gx2_bind_screen(p_screen);
	wiiu_gx2_clear(0, 0, 0, 1);
	if (p_screen == WIIU_SCREEN_DRC) {
		// A game that set a GamePad viewport (Cafe) gets it here instead
		// of the mirrored main window.
		Cafe *cd = Cafe::get_singleton();
		last_gp_blit.valid = false;
		if (cd && cd->get_gamepad_viewport()) {
			const TextureStorageWiiU::Resolved res = ts->resolve(cd->get_gamepad_texture());
			if (res.texture != nullptr && res.size.x > 0 && res.size.y > 0) {
				const float rw = res.size.x, rh = res.size.y;
				float scale = MIN((float)sw / rw, (float)sh / rh);
				bool linear = true;
				if (scale >= 1.0f) {
					scale = Math::floor(scale);
					linear = false;
				}
				const Size2 size(Math::round(rw * scale), Math::round(rh * scale));
				const Point2 pos(Math::floor(((float)sw - size.x) * 0.5f), Math::floor(((float)sh - size.y) * 0.5f));
				cv->draw_texture_rect(res.texture, Rect2(pos, size), Rect2(0, 0, 1, 1), linear);
				last_gp_blit.valid = true;
				last_gp_blit.rt_size = Size2(rw, rh);
				last_gp_blit.drc_rect = Rect2(pos, size);
				last_drc_blit.valid = false;
				return;
			}
		}
	}
	for (int i = 0; i < p_amount; i++) {
		TextureStorageWiiU::RenderTarget *rt = ts->get_render_target(p_render_targets[i].render_target);
		if (rt == nullptr || rt->gpu == nullptr) {
			continue;
		}
		const float rw = (float)rt->size.x;
		const float rh = (float)rt->size.y;
		float scale = MIN((float)sw / rw, (float)sh / rh);
		bool linear = true;
		if (scale >= 1.0f) {
			scale = Math::floor(scale);
			linear = false;
		}
		const Size2 size(Math::round(rw * scale), Math::round(rh * scale));
		const Point2 pos(Math::floor(((float)sw - size.x) * 0.5f), Math::floor(((float)sh - size.y) * 0.5f));
		cv->draw_texture_rect(wiiu_gx2_render_target_texture(rt->gpu), Rect2(pos, size), p_render_targets[i].src_rect, linear);
		if (i == 0) {
			last_blit[p_screen].valid = true;
			last_blit[p_screen].rt_size = Size2(rw, rh);
			last_blit[p_screen].screen_rect = Rect2(pos, size);
			last_blit[p_screen].window_rect = Rect2(p_render_targets[i].dst_rect);
		}
		if (p_screen == WIIU_SCREEN_DRC && i == 0) {
			last_drc_blit.valid = true;
			last_drc_blit.rt_size = Size2(rw, rh);
			last_drc_blit.drc_rect = Rect2(pos, size);
			last_drc_blit.window_rect = Rect2(p_render_targets[i].dst_rect);
		}
	}
}

void RasterizerWiiU::blit_render_targets_to_screen(int p_screen, const RenderingServerTypes::BlitToScreen *p_render_targets, int p_amount) {
	if (!wiiu_gx2_can_draw()) {
		return;
	}
	_blit_to_screen(WIIU_SCREEN_TV, p_render_targets, p_amount);
	_blit_to_screen(WIIU_SCREEN_DRC, p_render_targets, p_amount);
	blitted = true;
}

// crash_log.c: the log overlay toggled by ZL+L+RIGHT+X+Y+TV.
extern "C" bool wiiu_log_overlay_visible(void);
extern "C" void wiiu_draw_log_gx2(WiiUScreen p_screen, float p_r, float p_g, float p_b, float p_a, const char *p_footer);
// wiiu_stats.cpp: the stats overlay toggled by ZR+R+LEFT+Y+B+L.
extern "C" void wiiu_stats_frame(void);
extern "C" bool wiiu_stats_visible(void);
extern "C" void wiiu_stats_draw(WiiUScreen p_screen);

void RasterizerWiiU::end_frame(bool p_present) {
	if (!wiiu_gx2_can_draw()) {
		return;
	}
	wiiu_stats_mark(2); // Rendering done, presenting next.
	Vector2 cursor;
	const KeyboardMouseWiiU *kbm = KeyboardMouseWiiU::get_singleton();
	if (blitted && kbm && kbm->get_cursor(cursor)) {
		for (int s = 0; s < 2; s++) {
			const WiiUScreen screen = s == 0 ? WIIU_SCREEN_TV : WIIU_SCREEN_DRC;
			Vector2 at;
			if (screen == WIIU_SCREEN_DRC && last_gp_blit.valid) {
				continue;
			}
			if (window_to_screen(screen, cursor, at)) {
				wiiu_gx2_bind_screen(screen);
				if (kbm->cursor_is_remote()) {
					_draw_remote_cursor(at, kbm->get_remote_cursor_axis(), screen,
							kbm->get_mouse_buttons().has_flag(MouseButtonMask::LEFT));
				} else {
					draw_cursor(at);
				}
			}
		}
	}
	wiiu_stats_frame();
	if (wiiu_stats_visible() && blitted) {
		for (int s = 0; s < 2; s++) {
			const WiiUScreen screen = s == 0 ? WIIU_SCREEN_TV : WIIU_SCREEN_DRC;
			wiiu_gx2_bind_screen(screen);
			wiiu_stats_draw(screen);
		}
	}
	if (wiiu_log_overlay_visible()) {
		for (int s = 0; s < 2; s++) {
			const WiiUScreen screen = s == 0 ? WIIU_SCREEN_TV : WIIU_SCREEN_DRC;
			wiiu_gx2_bind_screen(screen);
			wiiu_draw_log_gx2(screen, 0, 0, 0, 0.8f, "Press B to close the log. Up/Down/L/R scroll.");
		}
	}
	if (!blitted) {
		// Nothing was attached to the screen this frame: show black, not garbage.
		wiiu_gx2_bind_screen(WIIU_SCREEN_TV);
		wiiu_gx2_clear(0, 0, 0, 1);
		wiiu_gx2_bind_screen(WIIU_SCREEN_DRC);
		wiiu_gx2_clear(0, 0, 0, 1);
	}
	// The system keyboard goes over everything.
	if (WiiUSwkbd::is_visible()) {
		for (int s = 0; s < 2; s++) {
			const WiiUScreen screen = s == 0 ? WIIU_SCREEN_TV : WIIU_SCREEN_DRC;
			if (wiiu_gx2_swkbd_begin(screen)) {
				WiiUSwkbd::draw(screen);
				wiiu_gx2_swkbd_end();
			}
		}
	}
	if (p_present) {
		wiiu_gx2_frame_present();
	}
}
