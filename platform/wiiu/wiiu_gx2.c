// GX2 layer for Cafe Godot: owns the TV and GamePad (DRC) outputs and provides
// the few drawing primitives the 2D renderer (rasterizer_wiiu.cpp) needs:
// textures, render targets, clears, scissor and batched textured triangles.
//
// Modelled on Love Potion's driver/display (MIT, (c) 2018-present Serena S.
// Postelnek & Logan Hickok-Dickson) and wut's WHBGfx. All drawing goes through
// texture.gsh (shaders/README.md): vertices are converted to clip space on the
// CPU, so the shader's Transformation block holds two identity matrices.
//
// Memory: the scan buffers and screen colour buffers live in the MEM1 frame
// heap and are only valid while the app has the foreground. They're allocated
// in the ProcUI "acquire" callback and freed in "release" (HOME menu), so they
// don't leak into the HOME menu's memory. Textures, the float/shadow render
// targets and the vertex arenas live in MEM2 and survive the HOME menu. The
// main RGBA8 render targets and their depth buffers go to MEM1 too when they
// fit (see "Fast memory"), and are cleared when the foreground is lost. OSScreen (the log
// console in wiiu_console.c) also uses the MEM1 frame heap and the display
// controller, so only one of the two may own the display at a time: the
// console stays suspended while GX2 runs and resumes after wiiu_gx2_shutdown
// (e.g. on the crash screen).
//
// Must only be called from the main thread (core 1), which owns GX2.

#include "wiiu_gx2.h"

#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memfrmheap.h>
#include <coreinit/memexpheap.h>
#include <coreinit/memheap.h>
#include <coreinit/time.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/display.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/swap.h>
#include <gx2/texture.h>
#include <gx2/utils.h>
#include <proc_ui/procui.h>
#include <stdlib.h>
#include <string.h>
#include <whb/gfx.h>
#include <whb/log.h>
#include <coreinit/time.h>

// Frame stall counters for the stats overlay: every GX2DrawDone in this file
// goes through timed_draw_done (a full CPU wait for the GPU), and texture
// creates, updates and frees are counted per frame.
static uint32_t stat_dd_count = 0, stat_dd_count_last = 0;
static double stat_dd_ms = 0.0, stat_dd_ms_last = 0.0;
static uint32_t stat_tex_new = 0, stat_tex_new_last = 0;
static uint32_t stat_tex_upd = 0, stat_tex_upd_last = 0;
static uint32_t stat_tex_del = 0, stat_tex_del_last = 0;
static BOOL timed_draw_done(void) {
	const OSTime t0 = OSGetSystemTime();
	const BOOL r = GX2DrawDone();
	stat_dd_ms += (double)OSTicksToMicroseconds(OSGetSystemTime() - t0) / 1000.0;
	stat_dd_count++;
	return r;
}
#define GX2DrawDone timed_draw_done

// GPU timestamps (gx2.rpl exports these; wut has no header for them).
extern void GX2SampleTopGPUCycle(uint64_t *result);
extern void GX2SampleBottomGPUCycle(uint64_t *result);
extern uint64_t GX2GPUTimeToCPUTime(uint64_t time);

// Counters for the stats overlay (wiiu_stats.cpp).
static uint32_t stat_draws, stat_vertices; // This frame so far.
static uint32_t stat_last_draws, stat_last_vertices; // Last finished frame.
static uint32_t stat_textures, stat_render_targets;
static uint64_t stat_texture_bytes, stat_render_target_bytes;
// GPU time per frame: top-of-pipe at frame start, bottom-of-pipe after the
// last draw; read back two frames later (the GPU writes them).
#define GPU_TS_SLOTS 4
static uint64_t *gpu_ts = NULL; // [slot][top, bottom]
static uint32_t gpu_ts_frame = 0;
static float stat_gpu_ms = 0.0f;
static float stat_flip_wait_ms = 0.0f;
// Draws since the last GX2Flush. GX2 keeps commands in its buffer until a
// flush, so without these the GPU only started on a frame at present time and
// CPU + GPU time added up (7.5 + 11.4 ms: every vblank missed, 30 fps).
#define DRAWS_PER_FLUSH 16
static uint32_t draws_since_flush = 0;

#define GX2_FRAME_HEAP_TAG 0x47583242 // "GX2B"

#define TV_WIDTH 1280
#define TV_HEIGHT 720
#define DRC_WIDTH 854
#define DRC_HEIGHT 480

#define SCAN_BUFFER_ALIGNMENT 0x1000

// Two vertex arenas, used on alternate frames: the GPU reads frame N's
// vertices while the CPU fills frame N+1's.
#define ARENA_BYTES (2 * 1024 * 1024)

extern const uint8_t wiiu_shader_texture[];
extern const uint8_t wiiu_shader_msdf[];

// swkbd_wiiu.cpp
void wiiu_swkbd_release(void);

// wiiu_system_font.cpp
bool wiiu_sysfont_init(void);
void wiiu_sysfont_free(void);

// crash_font_data.c
extern const uint8_t wiiu_crash_font[][WIIU_FONT_CELL_W * WIIU_FONT_CELL_H];
extern const uint32_t wiiu_crash_font_first;
extern const uint32_t wiiu_crash_font_count;
#define FONT_COLUMNS 16

typedef struct {
	GX2ColorBuffer color_buffer;
	void *scan_buffer;
	uint32_t scan_buffer_size;
} Screen;

struct WiiUTexture {
	GX2Texture texture;
	uint32_t width;
	uint32_t height;
	bool owns_image;
};

struct WiiURenderTarget {
	GX2ColorBuffer color_buffer;
	WiiUTexture texture; // Shares the colour buffer's image.
	WiiUTexture *back_buffer; // Screen texture copy, made on first use.
	GX2DepthBuffer *depth; // For 3D, made on first use (wiiu_gx2_clear_depth).
	bool fast; // Wants MEM1 (see "Fast memory"); listed in fast_list.
	WiiURenderTarget *fast_next;
};

struct WiiUMesh {
	GX2PrimitiveMode primitive;
	WiiUVertex3D *vertices;
	uint32_t vertex_count;
	void *indices; // NULL: vertices in order.
	uint32_t index_count;
	GX2IndexType index_type;
};

static bool gx2_active = false;
static bool gx2_acquired = false;
static void *gx2_command_buffer = NULL;
static GX2ContextState *gx2_context = NULL;
static Screen gx2_tv;
static Screen gx2_drc;

static bool draw_ready = false;
static WHBGfxShaderGroup draw_shader;
// ---------------------------------------------------------------------------
// Runtime shader programs (CafeGLSL)
// ---------------------------------------------------------------------------

// CafeGLSL is loaded at runtime from cafeglsl.rpl (built from the static
// library as its own module, see platform/wiiu/cafeglsl_rpl): linked into
// the .rpx it pushed .text past 32 MB. The calls go through these pointers.
#include <coreinit/dynload.h>

typedef GX2ShaderMode (*GlslCompilePairFn)(const char *, const char *, int, GX2VertexShader **, GX2PixelShader **,
		char *, int, int);
typedef void (*GlslFreeShadersFn)(GX2VertexShader *, GX2PixelShader *);
typedef void (*GlslVoidFn)(void);
#define GLSL_COMPILE_REGISTER_MODE 1
#define GLSL_MODE_ERROR ((GX2ShaderMode)-1)

static OSDynLoad_Module glsl_module = NULL;
static GlslCompilePairFn glsl_compile_pair = NULL;
static GlslFreeShadersFn glsl_free_shaders = NULL;
static int glsl_load_state = 0; // 0 not tried, 1 loaded, -1 unavailable.

static bool glsl_load(void) {
	if (glsl_load_state != 0) {
		return glsl_load_state > 0;
	}
	glsl_load_state = -1;
	static const char *paths[] = { "cafeglsl", "~/wiiu/libs/cafeglsl.rpl" };
	OSDynLoad_Error err = OS_DYNLOAD_OK;
	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		err = OSDynLoad_Acquire(paths[i], &glsl_module);
		if (err == OS_DYNLOAD_OK) {
			WHBLogPrintf("[glsl] loaded %s", paths[i]);
			break;
		}
	}
	if (err != OS_DYNLOAD_OK) {
		WHBLogPrintf("[glsl] cafeglsl.rpl not found (error %d): canvas shaders are off", (int)err);
		return false;
	}
	GlslVoidFn init = NULL;
	OSDynLoad_FindExport(glsl_module, OS_DYNLOAD_EXPORT_FUNC, "InitGLSLCompiler", (void **)&init);
	OSDynLoad_FindExport(glsl_module, OS_DYNLOAD_EXPORT_FUNC, "CompileShaderPair", (void **)&glsl_compile_pair);
	OSDynLoad_FindExport(glsl_module, OS_DYNLOAD_EXPORT_FUNC, "FreeShaders", (void **)&glsl_free_shaders);
	if (init == NULL || glsl_compile_pair == NULL || glsl_free_shaders == NULL) {
		WHBLogPrint("[glsl] cafeglsl.rpl is missing exports");
		return false;
	}
	init();
	glsl_load_state = 1;
	return true;
}

// A register-mode shader pair as wiiu_gx2_draw binds it (MSDF text, canvas_item
// shaders): the draw texture's sampler and the register offsets of the
// uniforms the draw fills in (-1: the shader doesn't use it).
typedef struct {
	GX2FetchShader *fetch;
	GX2VertexShader *vs;
	GX2PixelShader *ps;
	int32_t texture_location;
	int32_t screen_texture_location; // hint_screen_texture ("color_buffer").
	int32_t time_offset;
	int32_t texture_pixel_size_offset;
	int32_t screen_pixel_size_offset;
	int32_t msdf_params_offset;
	// Vertex shader built-ins (programs with vertex() code).
	int32_t vs_model_offset;
	int32_t vs_time_offset;
	int32_t vs_texture_pixel_size_offset;
	int32_t vs_screen_pixel_size_offset;
} RegPipeline;

static int32_t ps_uniform_offset(const GX2PixelShader *p_ps, const char *p_name) {
	GX2UniformVar *var = p_ps ? GX2GetPixelUniformVar((GX2PixelShader *)p_ps, p_name) : NULL;
	return var ? (int32_t)var->offset : -1;
}

static int32_t vs_uniform_offset(const GX2VertexShader *p_vs, const char *p_name) {
	GX2UniformVar *var = p_vs ? GX2GetVertexUniformVar((GX2VertexShader *)p_vs, p_name) : NULL;
	return var ? (int32_t)var->offset : -1;
}

static int32_t ps_sampler_location(const GX2PixelShader *p_ps, const char *p_name) {
	if (p_ps == NULL) {
		return -1;
	}
	for (uint32_t i = 0; i < p_ps->samplerVarCount; i++) {
		if (strcmp(p_ps->samplerVars[i].name, p_name) == 0) {
			return (int32_t)p_ps->samplerVars[i].location;
		}
	}
	return -1;
}

static void pipeline_init(RegPipeline *r_pipe, GX2FetchShader *p_fetch, GX2VertexShader *p_vs, GX2PixelShader *p_ps,
		const char *p_texture_name) {
	r_pipe->fetch = p_fetch;
	r_pipe->vs = p_vs;
	r_pipe->ps = p_ps;
	r_pipe->texture_location = ps_sampler_location(p_ps, p_texture_name);
	r_pipe->screen_texture_location = ps_sampler_location(p_ps, "color_buffer");
	r_pipe->time_offset = ps_uniform_offset(p_ps, "time");
	r_pipe->texture_pixel_size_offset = ps_uniform_offset(p_ps, "color_texture_pixel_size");
	r_pipe->screen_pixel_size_offset = ps_uniform_offset(p_ps, "screen_pixel_size");
	r_pipe->msdf_params_offset = ps_uniform_offset(p_ps, "params");
	r_pipe->vs_model_offset = vs_uniform_offset(p_vs, "model_matrix");
	r_pipe->vs_time_offset = vs_uniform_offset(p_vs, "time");
	r_pipe->vs_texture_pixel_size_offset = vs_uniform_offset(p_vs, "color_texture_pixel_size");
	r_pipe->vs_screen_pixel_size_offset = vs_uniform_offset(p_vs, "screen_pixel_size");
}

struct WiiUProgram {
	GX2VertexShader *vs;
	GX2PixelShader *ps;
	GX2FetchShader fetch;
	uint8_t *fetch_program;
	RegPipeline pipe;
};

bool wiiu_gx2_glsl_available(void) {
	return glsl_load();
}

void wiiu_gx2_program_free(WiiUProgram *p_program) {
	if (p_program == NULL) {
		return;
	}
	if (glsl_free_shaders) {
		if (gx2_acquired) {
			GX2DrawDone(); // The GPU may still run it from the last frame.
		}
		glsl_free_shaders(p_program->vs, p_program->ps);
	}
	if (p_program->fetch_program) {
		MEMFreeToDefaultHeap(p_program->fetch_program);
	}
	free(p_program);
}

// A vertex input of a program's fetch shader: where it is in the vertex.
typedef struct {
	const char *name;
	uint32_t offset;
	GX2AttribFormat format;
	uint32_t mask;
} ProgramAttrib;

#define SEL_XYZ1 GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_1)
#define SEL_XY01 GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_0, GX2_SQ_SEL_1)
#define SEL_XYZW GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_W)

// WiiUVertex (canvas).
static const ProgramAttrib layout_2d[] = {
	{ "VertexPosition", 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32, SEL_XYZ1 },
	{ "VertexTexCoord", 12, GX2_ATTRIB_FORMAT_FLOAT_32_32, SEL_XY01 },
	{ "VertexColor", 20, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32, SEL_XYZW },
};
// WiiUVertex3D (meshes).
static const ProgramAttrib layout_3d[] = {
	{ "VertexPosition", 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32, SEL_XYZ1 },
	{ "VertexNormal", 12, GX2_ATTRIB_FORMAT_FLOAT_32_32_32, GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_0) },
	{ "VertexTexCoord", 24, GX2_ATTRIB_FORMAT_FLOAT_32_32, SEL_XY01 },
	{ "VertexColor", 32, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32, SEL_XYZW },
};

static WiiUProgram *program_compile(const char *p_vs, const char *p_ps, const ProgramAttrib *p_layout,
		uint32_t p_layout_count, char *r_log, int p_log_size);

WiiUProgram *wiiu_gx2_program_compile(const char *p_vs, const char *p_ps, char *r_log, int p_log_size) {
	return program_compile(p_vs, p_ps, layout_2d, sizeof(layout_2d) / sizeof(layout_2d[0]), r_log, p_log_size);
}

WiiUProgram *wiiu_gx2_program_compile_3d(const char *p_vs, const char *p_ps, char *r_log, int p_log_size) {
	return program_compile(p_vs, p_ps, layout_3d, sizeof(layout_3d) / sizeof(layout_3d[0]), r_log, p_log_size);
}

static WiiUProgram *program_compile(const char *p_vs, const char *p_ps, const ProgramAttrib *p_layout,
		uint32_t p_layout_count, char *r_log, int p_log_size) {
	if (r_log && p_log_size > 0) {
		r_log[0] = '\0';
	}
	if (!glsl_load()) {
		return NULL;
	}
	WiiUProgram *p = (WiiUProgram *)calloc(1, sizeof(WiiUProgram));
	if (p == NULL) {
		return NULL;
	}
	const GX2ShaderMode mode = glsl_compile_pair(p_vs, p_ps, GLSL_COMPILE_REGISTER_MODE, &p->vs, &p->ps, r_log,
			p_log_size, 0);
	if (mode == GLSL_MODE_ERROR || p->vs == NULL || p->ps == NULL) {
		glsl_free_shaders(p->vs, p->ps);
		free(p);
		return NULL;
	}
	// The GPU fetches the programs from memory: out of the CPU cache.
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, p->vs->program, p->vs->size);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, p->ps->program, p->ps->size);

	// Fetch shader: our vertex layout (WiiUVertex or WiiUVertex3D) for the
	// inputs the shader has.
	const ProgramAttrib *layout = p_layout;
	GX2AttribStream attribs[4];
	uint32_t count = 0;
	for (uint32_t i = 0; i < p_layout_count && i < 4; i++) {
		for (uint32_t v = 0; v < p->vs->attribVarCount; v++) {
			if (strcmp(p->vs->attribVars[v].name, layout[i].name) == 0) {
				GX2AttribStream *a = &attribs[count++];
				memset(a, 0, sizeof(*a));
				a->location = p->vs->attribVars[v].location;
				a->buffer = 0;
				a->offset = layout[i].offset;
				a->format = layout[i].format;
				a->type = GX2_ATTRIB_INDEX_PER_VERTEX;
				a->aluDivisor = 0;
				a->mask = layout[i].mask;
				a->endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
				break;
			}
		}
	}
	const uint32_t size = GX2CalcFetchShaderSizeEx(count, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
	p->fetch_program = (uint8_t *)MEMAllocFromDefaultHeapEx(size, GX2_SHADER_PROGRAM_ALIGNMENT);
	if (p->fetch_program == NULL) {
		wiiu_gx2_program_free(p);
		return NULL;
	}
	GX2InitFetchShaderEx(&p->fetch, p->fetch_program, count, attribs, GX2_FETCH_SHADER_TESSELLATION_NONE,
			GX2_TESSELLATION_MODE_DISCRETE);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, p->fetch_program, size);
	pipeline_init(&p->pipe, &p->fetch, p->vs, p->ps, "color_texture");
	return p;
}

int32_t wiiu_gx2_program_uniform_offset(const WiiUProgram *p_program, const char *p_name) {
	return p_program ? ps_uniform_offset(p_program->ps, p_name) : -1;
}

int32_t wiiu_gx2_program_sampler_location(const WiiUProgram *p_program, const char *p_name) {
	return p_program ? ps_sampler_location(p_program->ps, p_name) : -1;
}

int32_t wiiu_gx2_program_vertex_uniform_offset(const WiiUProgram *p_program, const char *p_name) {
	return p_program ? vs_uniform_offset(p_program->vs, p_name) : -1;
}

uint32_t wiiu_gx2_program_vertex_sampler_count(const WiiUProgram *p_program) {
	return (p_program && p_program->vs) ? p_program->vs->samplerVarCount : 0;
}

// MSDF text (shaders/msdf_fsh.glsl, precompiled to msdf.gsh in register mode).
static WHBGfxShaderGroup msdf_shader;
static RegPipeline msdf_pipe;
static bool msdf_loaded = false;
static uint32_t draw_uniform_location = 0;
static uint32_t draw_sampler_location = 0;
static uint32_t *draw_uniforms = NULL; // 32 words, byte-swapped
static GX2Sampler draw_samplers[4][2]; // [filter (WIIU_FILTER_*)][repeat]
static WiiUTexture *draw_white = NULL;
static WiiUTexture *draw_black = NULL;
static WiiUTexture *draw_transparent = NULL;

static WiiUTexture *draw_font = NULL; // FONT_COLUMNS glyphs per row
static WiiUTexture *saved_frame[2] = { NULL, NULL }; // [WiiUScreen]

static uint8_t *arena[2] = { NULL, NULL };
static uint32_t arena_index = 0;
static uint32_t arena_used = 0;

// The bound target.
static GX2ColorBuffer *target_cb = NULL;
static WiiURenderTarget *target_rt = NULL;
static uint32_t target_width = 0;
static uint32_t target_height = 0;
static int32_t scissor_x = 0, scissor_y = 0, scissor_w = 0, scissor_h = 0;

// ---------------------------------------------------------------------------
// Fast memory
// ---------------------------------------------------------------------------
// Colour and depth buffers that are drawn into a lot (the main viewport's
// render target, the depth buffer of 3D scenes) go to MEM1, the console's
// eDRAM, as long as it has room: in MEM2 (DDR3) a full-screen blended layer
// only reached ~0.8 Gpx/s because of the read-modify-write traffic. MEM1 is a
// frame heap that goes back to the system with the foreground, so what is
// left of it after the screens becomes one expanding heap (fast_heap) that
// goes with it: on release the render targets in it lose their image (and
// depth buffer) and get new ones when the foreground comes back (contents are
// not kept).

#define FAST_MIN_BYTES (256 * 1024)
#define FAST_RESERVE (2 * 1024 * 1024) // Left to others (the software keyboard, ...).

static MEMHeapHandle fast_heap = NULL;
static uintptr_t fast_base = 0;
static uintptr_t fast_size = 0;
static WiiURenderTarget *fast_list = NULL;

static void init_texture_view(WiiUTexture *t, const GX2Surface *surface);

static bool in_fast(const void *p_ptr) {
	return fast_size != 0 && (uintptr_t)p_ptr >= fast_base && (uintptr_t)p_ptr < fast_base + fast_size;
}

// MEM1 if it has room, else NULL.
static void *fast_alloc(uint32_t p_size, uint32_t p_align) {
	if (fast_heap == NULL || p_size < FAST_MIN_BYTES) {
		return NULL;
	}
	return MEMAllocFromExpHeapEx(fast_heap, p_size, (int32_t)p_align);
}

static void fast_free(void *p_ptr) {
	if (p_ptr == NULL) {
		return;
	}
	if (in_fast(p_ptr)) {
		if (fast_heap) {
			MEMFreeToExpHeap(fast_heap, p_ptr);
		}
	} else {
		MEMFreeToDefaultHeap(p_ptr);
	}
}

// Gives a render target its colour image: MEM1 if it wants and fits, else MEM2.
static void render_target_attach_image(WiiURenderTarget *p_rt) {
	GX2Surface *surface = &p_rt->color_buffer.surface;
	void *image = p_rt->fast ? fast_alloc(surface->imageSize, surface->alignment) : NULL;
	const bool in_mem1 = image != NULL;
	if (image == NULL) {
		image = MEMAllocFromDefaultHeapEx(surface->imageSize, surface->alignment);
	}
	surface->image = image;
	if (image == NULL) {
		return;
	}
	if (p_rt->fast) {
		WHBLogPrintf("[gx2] render target %ux%u in %s", (unsigned)surface->width, (unsigned)surface->height,
				in_mem1 ? "MEM1" : "MEM2");
	}
	// Start as transparent black: a viewport that has not rendered yet
	// (UPDATE_WHEN_VISIBLE) would otherwise show whatever the memory held.
	memset(image, 0, surface->imageSize);
	DCFlushRange(image, surface->imageSize);
	// Only the GPU writes it: no dirty CPU cache lines on top (see texture_create).
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU, image, surface->imageSize);
	GX2InitColorBufferRegs(&p_rt->color_buffer);
	init_texture_view(&p_rt->texture, surface);
	p_rt->texture.owns_image = false;
}

// After the screens' memory is allocated (foreground acquired).
static void fast_heap_create(MEMHeapHandle p_frm_heap) {
	fast_heap = NULL;
	fast_base = 0;
	fast_size = 0;
	const uint32_t available = MEMGetAllocatableSizeForFrmHeapEx(p_frm_heap, 0x40);
	if (available <= FAST_RESERVE + FAST_MIN_BYTES) {
		return;
	}
	const uint32_t size = (available - FAST_RESERVE) & ~0x3Fu;
	void *base = MEMAllocFromFrmHeapEx(p_frm_heap, size, 0x40);
	if (base == NULL) {
		return;
	}
	fast_heap = MEMCreateExpHeapEx(base, size, 0);
	if (fast_heap == NULL) {
		return;
	}
	fast_base = (uintptr_t)base;
	fast_size = size;
	WHBLogPrintf("[gx2] fast memory: %u KB of MEM1", (unsigned)(size / 1024));
	// Render targets made before the foreground was lost.
	for (WiiURenderTarget *rt = fast_list; rt; rt = rt->fast_next) {
		if (rt->color_buffer.surface.image == NULL) {
			render_target_attach_image(rt);
		}
	}
}

// Before the MEM1 frame heap goes back to the system.
static void fast_heap_release(void) {
	for (WiiURenderTarget *rt = fast_list; rt; rt = rt->fast_next) {
		if (in_fast(rt->color_buffer.surface.image)) {
			rt->color_buffer.surface.image = NULL;
			rt->texture.texture.surface.image = NULL;
		}
		if (rt->depth && in_fast(rt->depth->surface.image)) {
			stat_render_target_bytes -= rt->depth->surface.imageSize;
			free(rt->depth); // Made again on the next wiiu_gx2_clear_depth.
			rt->depth = NULL;
		}
	}
	fast_heap = NULL;
	fast_base = 0;
	fast_size = 0;
}

// ---------------------------------------------------------------------------
// Screens and ProcUI
// ---------------------------------------------------------------------------

static void init_color_buffer_format(GX2ColorBuffer *cb, uint32_t width, uint32_t height, GX2SurfaceUse use,
		GX2SurfaceFormat format, GX2TileMode tile_mode) {
	memset(cb, 0, sizeof(*cb));
	cb->surface.use = use;
	cb->surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
	cb->surface.width = width;
	cb->surface.height = height;
	cb->surface.depth = 1;
	cb->surface.mipLevels = 1;
	cb->surface.format = format;
	cb->surface.aa = GX2_AA_MODE1X;
	cb->surface.tileMode = tile_mode;
	cb->viewNumSlices = 1;
	GX2CalcSurfaceSizeAndAlignment(&cb->surface);
	GX2InitColorBufferRegs(cb);
}

static void init_color_buffer(GX2ColorBuffer *cb, uint32_t width, uint32_t height, GX2SurfaceUse use) {
	init_color_buffer_format(cb, width, height, use, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, GX2_TILE_MODE_DEFAULT);
}

static bool alloc_screen_memory(MEMHeapHandle heap, Screen *s, bool tv) {
	s->scan_buffer = MEMAllocFromFrmHeapEx(heap, s->scan_buffer_size, SCAN_BUFFER_ALIGNMENT);
	s->color_buffer.surface.image =
			MEMAllocFromFrmHeapEx(heap, s->color_buffer.surface.imageSize, s->color_buffer.surface.alignment);
	if (s->scan_buffer == NULL || s->color_buffer.surface.image == NULL) {
		return false;
	}
	// The display reads the scan buffer directly: flush it out of the CPU cache.
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU, s->scan_buffer, s->scan_buffer_size);
	// The colour buffer is GPU-only too: no dirty CPU lines left on top.
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU, s->color_buffer.surface.image, s->color_buffer.surface.imageSize);
	if (tv) {
		GX2SetTVBuffer(s->scan_buffer, s->scan_buffer_size, GX2_TV_RENDER_MODE_WIDE_720P,
				GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, GX2_BUFFERING_MODE_DOUBLE);
		GX2SetTVScale(TV_WIDTH, TV_HEIGHT);
	} else {
		GX2SetDRCBuffer(s->scan_buffer, s->scan_buffer_size, GX2_DRC_RENDER_MODE_SINGLE,
				GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, GX2_BUFFERING_MODE_DOUBLE);
		GX2SetDRCScale(DRC_WIDTH, DRC_HEIGHT);
	}
	return true;
}

static uint32_t gx2_proc_acquired(void *context) {
	(void)context;
	if (!gx2_active) {
		return 0;
	}
	MEMHeapHandle heap = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM1);
	MEMRecordStateForFrmHeap(heap, GX2_FRAME_HEAP_TAG);
	if (!alloc_screen_memory(heap, &gx2_tv, true) || !alloc_screen_memory(heap, &gx2_drc, false)) {
		WHBLogPrint("[gx2] out of MEM1 for the scan/colour buffers");
		MEMFreeByStateToFrmHeap(heap, GX2_FRAME_HEAP_TAG);
		return 0;
	}
	fast_heap_create(heap);
	gx2_acquired = true;
	return 0;
}

static uint32_t gx2_proc_released(void *context) {
	(void)context;
	if (!gx2_acquired) {
		return 0;
	}
	// Let the GPU finish with the buffers before they go back to the system.
	// GX2DrawDone gives up (FALSE) after the GPU timeout: then the GPU hung.
	if (!GX2DrawDone()) {
		WHBLogPrint("[gx2] GPU timed out while releasing the foreground (GPU hung)");
	}
	// The software keyboard's resources go back too (it is made again on demand).
	wiiu_swkbd_release();
	// With one frame in flight a swap can still be queued: let it flip before
	// the scan buffers go back to the system (at most ~3 frames).
	for (int i = 0; i < 6; i++) {
		uint32_t swap_count = 0, flip_count = 0;
		OSTime last_flip = 0, last_vsync = 0;
		GX2GetSwapStatus(&swap_count, &flip_count, &last_flip, &last_vsync);
		if (flip_count >= swap_count) {
			break;
		}
		GX2WaitForFlip();
	}
	gx2_acquired = false;
	if (target_cb == &gx2_tv.color_buffer || target_cb == &gx2_drc.color_buffer) {
		target_cb = NULL;
	}
	fast_heap_release();
	MEMFreeByStateToFrmHeap(MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM1), GX2_FRAME_HEAP_TAG);
	// As SDL2's Wii U backend does after freeing its buffers ("necessary to
	// avoid a black frame on leaving foreground").
	GX2SetTVEnable(TRUE);
	GX2SetDRCEnable(TRUE);
	return 0;
}

bool wiiu_gx2_is_active(void) {
	return gx2_active;
}

bool wiiu_gx2_can_draw(void) {
	return gx2_active && gx2_acquired && draw_ready;
}

void wiiu_gx2_screen_size(WiiUScreen p_screen, uint32_t *r_width, uint32_t *r_height) {
	*r_width = p_screen == WIIU_SCREEN_TV ? TV_WIDTH : DRC_WIDTH;
	*r_height = p_screen == WIIU_SCREEN_TV ? TV_HEIGHT : DRC_HEIGHT;
}

// ---------------------------------------------------------------------------
// Textures and render targets
// ---------------------------------------------------------------------------

static void init_texture_view(WiiUTexture *t, const GX2Surface *surface) {
	memset(&t->texture, 0, sizeof(t->texture));
	t->texture.surface = *surface;
	t->texture.viewNumMips = surface->mipLevels ? surface->mipLevels : 1;
	t->texture.viewNumSlices = 1;
	t->texture.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
	GX2InitTextureRegs(&t->texture);
	t->width = surface->width;
	t->height = surface->height;
}

static void apply_target(void);

#define WIIU_MAX_MIPS 14

static uint32_t level_dim(uint32_t p_size, uint32_t p_level) {
	const uint32_t d = p_size >> p_level;
	return d ? d : 1;
}

// Fills a tiled texture from RGBA levels: for each mip level the CPU writes a
// linear staging surface of that level's size and the GPU converts it into
// the level with GX2CopySurface. Needs the foreground (GPU commands); waits
// for the copies so the staging memory can go. p_levels NULL: all zero.
static bool upload_tiled(WiiUTexture *p_texture, const uint8_t *const *p_levels, uint32_t p_count) {
	if (!wiiu_gx2_can_draw()) {
		return false;
	}
	GX2Surface *dst = &p_texture->texture.surface;
	uint32_t count = p_levels ? p_count : dst->mipLevels;
	if (count > dst->mipLevels) {
		count = dst->mipLevels;
	}
	if (count == 0) {
		count = 1;
	}
	void *staging_images[WIIU_MAX_MIPS] = { NULL };
	bool ok = true;
	// No stale GPU lines over the destination.
	GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE | GX2_INVALIDATE_MODE_COLOR_BUFFER, dst->image, dst->imageSize);
	if (dst->mipmaps != NULL && dst->mipmapSize) {
		GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE | GX2_INVALIDATE_MODE_COLOR_BUFFER, dst->mipmaps, dst->mipmapSize);
	}
	for (uint32_t l = 0; l < count; l++) {
		GX2Surface staging;
		memset(&staging, 0, sizeof(staging));
		staging.width = level_dim(dst->width, l);
		staging.height = level_dim(dst->height, l);
		staging.depth = 1;
		staging.mipLevels = 1;
		staging.format = dst->format;
		staging.aa = GX2_AA_MODE1X;
		staging.use = GX2_SURFACE_USE_TEXTURE;
		staging.dim = GX2_SURFACE_DIM_TEXTURE_2D;
		staging.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
		GX2CalcSurfaceSizeAndAlignment(&staging);
		staging.image = MEMAllocFromDefaultHeapEx(staging.imageSize, staging.alignment);
		if (staging.image == NULL) {
			ok = false;
			break;
		}
		staging_images[l] = staging.image;
		uint8_t *image = (uint8_t *)staging.image;
		const uint8_t *src = p_levels ? p_levels[l] : NULL;
		const uint32_t row = staging.width * 4;
		if (src == NULL) {
			memset(image, 0, staging.imageSize);
		} else {
			for (uint32_t y = 0; y < staging.height; y++) {
				memcpy(image + y * staging.pitch * 4, src + y * row, row);
			}
		}
		// Out of the CPU cache, and drop GPU texture cache lines of an earlier
		// buffer at the same address.
		GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, staging.image, staging.imageSize);
		GX2CopySurface(&staging, 0, 0, dst, l, 0);
	}
	GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE, dst->image, dst->imageSize);
	if (dst->mipmaps != NULL && dst->mipmapSize) {
		GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE, dst->mipmaps, dst->mipmapSize);
	}
	// GX2CopySurface changes GPU state: put ours back (target, viewport, scissor).
	GX2SetContextState(gx2_context);
	if (target_cb != NULL) {
		apply_target();
	}
	GX2DrawDone();
	for (uint32_t l = 0; l < WIIU_MAX_MIPS; l++) {
		if (staging_images[l] != NULL) {
			MEMFreeToDefaultHeap(staging_images[l]);
		}
	}
	return ok;
}

// Linear textures (p_tiled false) are a plain row copy, also without the
// foreground, and have no mipmaps; tiled ones sample much faster but need the
// GPU to upload.
static WiiUTexture *texture_create(uint32_t p_width, uint32_t p_height, const uint8_t *const *p_levels, uint32_t p_count, bool p_tiled) {
	WiiUTexture *t = (WiiUTexture *)calloc(1, sizeof(WiiUTexture));
	if (t == NULL) {
		return NULL;
	}
	uint32_t mips = p_tiled ? p_count : 1;
	if (mips < 1) {
		mips = 1;
	}
	if (mips > WIIU_MAX_MIPS) {
		mips = WIIU_MAX_MIPS;
	}
	GX2Surface surface;
	memset(&surface, 0, sizeof(surface));
	surface.width = p_width;
	surface.height = p_height;
	surface.depth = 1;
	surface.mipLevels = mips;
	surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
	surface.aa = GX2_AA_MODE1X;
	surface.use = GX2_SURFACE_USE_TEXTURE;
	surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
	surface.tileMode = p_tiled ? GX2_TILE_MODE_DEFAULT : GX2_TILE_MODE_LINEAR_ALIGNED;
	GX2CalcSurfaceSizeAndAlignment(&surface);
	surface.image = MEMAllocFromDefaultHeapEx(surface.imageSize, surface.alignment);
	if (surface.image == NULL) {
		WHBLogPrintf("[gx2] out of memory for a %ux%u texture", (unsigned)p_width, (unsigned)p_height);
		free(t);
		return NULL;
	}
	surface.mipmaps = NULL;
	if (mips > 1 && surface.mipmapSize) {
		surface.mipmaps = MEMAllocFromDefaultHeapEx(surface.mipmapSize, surface.alignment);
		if (surface.mipmaps == NULL) {
			// Out of memory for the smaller levels: keep level 0 only.
			surface.mipLevels = 1;
			GX2CalcSurfaceSizeAndAlignment(&surface);
		}
	}
	// Memory only the GPU writes (tiled: GX2CopySurface) must not keep dirty
	// CPU cache lines from its previous owner: written back later, they land
	// on top of the texture (random garbage in sprites, 2026-11-13).
	if (p_tiled) {
		GX2Invalidate(GX2_INVALIDATE_MODE_CPU, surface.image, surface.imageSize);
		if (surface.mipmaps != NULL) {
			GX2Invalidate(GX2_INVALIDATE_MODE_CPU, surface.mipmaps, surface.mipmapSize);
		}
	}
	init_texture_view(t, &surface);
	t->owns_image = true;
	stat_textures++;
	stat_tex_new++;
	stat_texture_bytes += surface.imageSize + (surface.mipmaps != NULL ? surface.mipmapSize : 0);
	wiiu_gx2_texture_update_levels(t, p_levels, p_count);
	return t;
}

WiiUTexture *wiiu_gx2_texture_create(uint32_t p_width, uint32_t p_height, const uint8_t *p_rgba) {
	const uint8_t *levels[1] = { p_rgba };
	return texture_create(p_width, p_height, p_rgba ? levels : NULL, 1, false);
}

WiiUTexture *wiiu_gx2_texture_create_tiled(uint32_t p_width, uint32_t p_height, const uint8_t *p_rgba) {
	const uint8_t *levels[1] = { p_rgba };
	return wiiu_gx2_texture_create_tiled_levels(p_width, p_height, p_rgba ? levels : NULL, 1);
}

WiiUTexture *wiiu_gx2_texture_create_tiled_levels(uint32_t p_width, uint32_t p_height, const uint8_t *const *p_levels, uint32_t p_count) {
	// Tiling needs the GPU; in the background (HOME menu) fall back to linear.
	return texture_create(p_width, p_height, p_levels, p_count, wiiu_gx2_can_draw());
}

uint32_t wiiu_gx2_texture_levels(const WiiUTexture *p_texture) {
	return p_texture ? p_texture->texture.surface.mipLevels : 0;
}

void wiiu_gx2_texture_update(WiiUTexture *p_texture, const uint8_t *p_rgba) {
	const uint8_t *levels[1] = { p_rgba };
	wiiu_gx2_texture_update_levels(p_texture, p_rgba ? levels : NULL, 1);
}

void wiiu_gx2_texture_update_levels(WiiUTexture *p_texture, const uint8_t *const *p_levels, uint32_t p_count) {
	stat_tex_upd++;
	if (p_texture == NULL || !p_texture->owns_image) {
		return;
	}
	GX2Surface *s = &p_texture->texture.surface;
	if (s->tileMode != GX2_TILE_MODE_LINEAR_ALIGNED) {
		if (!upload_tiled(p_texture, p_levels, p_count)) {
			WHBLogPrintf("[gx2] couldn't update a %ux%u tiled texture (background or out of memory)",
					(unsigned)p_texture->width, (unsigned)p_texture->height);
		}
		return;
	}
	// Linear: level 0 only.
	uint8_t *image = (uint8_t *)s->image;
	const uint8_t *src = p_levels ? p_levels[0] : NULL;
	const uint32_t row = p_texture->width * 4;
	if (src == NULL) {
		memset(image, 0, s->imageSize);
	} else {
		for (uint32_t y = 0; y < p_texture->height; y++) {
			memcpy(image + y * s->pitch * 4, src + y * row, row);
		}
	}
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_TEXTURE, s->image, s->imageSize);
}

void wiiu_gx2_texture_free(WiiUTexture *p_texture) {
	if (p_texture == NULL) {
		return;
	}
	// The GPU may still read it from the last frame. Only while in the
	// foreground: after ProcUI releases it (HOME, or exit, where Godot frees
	// its resources afterwards) GX2 calls fault, and the release callback has
	// already waited for the GPU.
	if (gx2_acquired) {
		GX2DrawDone();
	}
	if (p_texture->owns_image) {
		GX2Surface *s = &p_texture->texture.surface;
		stat_textures--;
		stat_tex_del++;
		stat_texture_bytes -= s->imageSize + (s->mipmaps != NULL ? s->mipmapSize : 0);
		MEMFreeToDefaultHeap(s->image);
		if (s->mipmaps != NULL) {
			MEMFreeToDefaultHeap(s->mipmaps);
		}
	}
	free(p_texture);
}

WiiUTexture *wiiu_gx2_white_texture(void) {
	return draw_white;
}

WiiUTexture *wiiu_gx2_black_texture(void) {
	return draw_black ? draw_black : draw_white;
}

WiiUTexture *wiiu_gx2_transparent_texture(void) {
	return draw_transparent ? draw_transparent : draw_white;
}

static WiiURenderTarget *render_target_create(uint32_t p_width, uint32_t p_height, GX2SurfaceFormat p_format,
		GX2TileMode p_tile_mode, bool p_fast) {
	WiiURenderTarget *rt = (WiiURenderTarget *)calloc(1, sizeof(WiiURenderTarget));
	if (rt == NULL) {
		return NULL;
	}
	init_color_buffer_format(&rt->color_buffer, p_width, p_height,
			(GX2SurfaceUse)(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER), p_format, p_tile_mode);
	rt->fast = p_fast;
	render_target_attach_image(rt);
	if (rt->color_buffer.surface.image == NULL) {
		WHBLogPrintf("[gx2] out of memory for a %ux%u render target", (unsigned)p_width, (unsigned)p_height);
		free(rt);
		return NULL;
	}
	if (p_fast) {
		rt->fast_next = fast_list;
		fast_list = rt;
	}
	stat_render_targets++;
	stat_render_target_bytes += rt->color_buffer.surface.imageSize;
	return rt;
}

WiiURenderTarget *wiiu_gx2_render_target_create(uint32_t p_width, uint32_t p_height) {
	return render_target_create(p_width, p_height, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, GX2_TILE_MODE_DEFAULT, true);
}

WiiURenderTarget *wiiu_gx2_render_target_create_float(uint32_t p_width, uint32_t p_height) {
	// Test: linear (not tiled) memory, in case drawing and sampling a big
	// tiled target disagree on the layout (the shadow map's bands repeat about
	// every 8 texels).
	WiiURenderTarget *rt = render_target_create(p_width, p_height, GX2_SURFACE_FORMAT_FLOAT_R32, GX2_TILE_MODE_LINEAR_ALIGNED, false);
	if (rt) {
		const GX2Surface *s = &rt->color_buffer.surface;
		WHBLogPrintf("[gx2] float target %ux%u: tile mode %u, pitch %u, swizzle %08x, align %u, size %u; texture tile mode %u",
				(unsigned)s->width, (unsigned)s->height, (unsigned)s->tileMode, (unsigned)s->pitch, (unsigned)s->swizzle,
				(unsigned)s->alignment, (unsigned)s->imageSize, (unsigned)rt->texture.texture.surface.tileMode);
	}
	return rt;
}

// Debug: reads a FLOAT_R32 target back (linear memory only) and logs how many
// different depths it holds (a full-precision map has thousands).
void wiiu_gx2_debug_float_stats(WiiURenderTarget *p_rt) {
	if (p_rt == NULL || p_rt->color_buffer.surface.tileMode != GX2_TILE_MODE_LINEAR_ALIGNED) {
		return;
	}
	GX2DrawDone();
	const GX2Surface *s = &p_rt->color_buffer.surface;
	GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, s->image, s->imageSize);
	GX2DrawDone();
	DCInvalidateRange(s->image, s->imageSize);
	const float *img = (const float *)s->image;
	enum { SLOTS = 8192 };
	static uint32_t slots[SLOTS];
	static float vals[SLOTS];
	memset(slots, 0, sizeof(slots));
	uint32_t distinct = 0, stored = 0;
	const uint32_t one = 0x3f800000u;
	float lo = 2.0f, hi = -1.0f;
	for (uint32_t y = 0; y < s->height; y++) {
		for (uint32_t x = 0; x < s->width; x++) {
			const float f = img[y * s->pitch + x];
			uint32_t bits;
			memcpy(&bits, &f, 4);
			if (bits == one) {
				continue;
			}
			stored++;
			if (f < lo) {
				lo = f;
			}
			if (f > hi) {
				hi = f;
			}
			uint32_t h = (bits * 2654435761u) % SLOTS;
			uint32_t probes = 0;
			while (slots[h] != 0 && slots[h] != bits && probes < SLOTS) {
				h = (h + 1) % SLOTS;
				probes++;
			}
			if (slots[h] == 0 && distinct < SLOTS - 1) {
				slots[h] = bits;
				distinct++;
			}
		}
	}
	uint32_t n = 0;
	for (uint32_t i = 0; i < SLOTS; i++) {
		if (slots[i] != 0) {
			memcpy(&vals[n++], &slots[i], 4);
		}
	}
	for (uint32_t i = 1; i < n; i++) {
		const float v = vals[i];
		uint32_t j = i;
		while (j > 0 && vals[j - 1] > v) {
			vals[j] = vals[j - 1];
			j--;
		}
		vals[j] = v;
	}
	float gap = 1.0f;
	for (uint32_t i = 1; i < n; i++) {
		if (vals[i] - vals[i - 1] < gap) {
			gap = vals[i] - vals[i - 1];
		}
	}
	WHBLogPrintf("[gx2] float target: %u texels stored, %u distinct depths (cap %u), range %.6f..%.6f, smallest gap %.9f, first %.6f %.6f %.6f %.6f",
			(unsigned)stored, (unsigned)distinct, (unsigned)SLOTS, lo, hi, gap, n > 0 ? vals[0] : 0.0f, n > 1 ? vals[1] : 0.0f,
			n > 2 ? vals[2] : 0.0f, n > 3 ? vals[3] : 0.0f);
}

void wiiu_gx2_render_target_free(WiiURenderTarget *p_rt) {
	if (p_rt == NULL) {
		return;
	}
	// See wiiu_gx2_texture_free.
	if (gx2_acquired) {
		GX2DrawDone();
	}
	if (target_rt == p_rt) {
		target_rt = NULL;
		target_cb = NULL;
	}
	if (p_rt->fast) {
		for (WiiURenderTarget **link = &fast_list; *link; link = &(*link)->fast_next) {
			if (*link == p_rt) {
				*link = p_rt->fast_next;
				break;
			}
		}
	}
	stat_render_targets--;
	stat_render_target_bytes -= p_rt->color_buffer.surface.imageSize;
	fast_free(p_rt->color_buffer.surface.image);
	if (p_rt->back_buffer) {
		stat_render_target_bytes -= p_rt->back_buffer->texture.surface.imageSize;
		MEMFreeToDefaultHeap(p_rt->back_buffer->texture.surface.image);
		free(p_rt->back_buffer);
	}
	if (p_rt->depth) {
		stat_render_target_bytes -= p_rt->depth->surface.imageSize;
		fast_free(p_rt->depth->surface.image);
		free(p_rt->depth);
	}
	free(p_rt);
}

WiiUTexture *wiiu_gx2_render_target_copy_back_buffer(WiiURenderTarget *p_rt) {
	if (p_rt == NULL || !wiiu_gx2_can_draw()) {
		return NULL;
	}
	GX2Surface *src = &p_rt->color_buffer.surface;
	if (p_rt->back_buffer == NULL) {
		WiiUTexture *t = (WiiUTexture *)calloc(1, sizeof(WiiUTexture));
		if (t == NULL) {
			return NULL;
		}
		GX2Surface surface = *src;
		surface.image = MEMAllocFromDefaultHeapEx(surface.imageSize, surface.alignment);
		if (surface.image == NULL) {
			WHBLogPrintf("[gx2] out of memory for a %ux%u back buffer", (unsigned)surface.width, (unsigned)surface.height);
			free(t);
			return NULL;
		}
		// Only the GPU writes it: no dirty CPU cache lines on top (see texture_create).
		GX2Invalidate(GX2_INVALIDATE_MODE_CPU, surface.image, surface.imageSize);
		init_texture_view(t, &surface);
		t->owns_image = false; // Freed with the render target.
		p_rt->back_buffer = t;
		stat_render_target_bytes += surface.imageSize;
	}
	GX2Surface *dst = &p_rt->back_buffer->texture.surface;
	// The draws so far are in the colour-buffer cache: out to memory first.
	GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), src->image, src->imageSize);
	GX2CopySurface(src, 0, 0, dst, 0, 0);
	GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), dst->image, dst->imageSize);
	// GX2CopySurface changes GPU state: put ours back (target, viewport, scissor).
	GX2SetContextState(gx2_context);
	if (target_cb != NULL) {
		apply_target();
	}
	return p_rt->back_buffer;
}

WiiUTexture *wiiu_gx2_render_target_texture(WiiURenderTarget *p_rt) {
	return p_rt ? &p_rt->texture : NULL;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static bool draw_init(void) {
	if (!WHBGfxLoadGFDShaderGroup(&draw_shader, 0, wiiu_shader_texture)) {
		WHBLogPrint("[gx2] couldn't load texture.gsh");
		return false;
	}
	WHBGfxInitShaderAttribute(&draw_shader, "VertexPosition", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32);
	WHBGfxInitShaderAttribute(&draw_shader, "VertexTexCoord", 0, 12, GX2_ATTRIB_FORMAT_FLOAT_32_32);
	WHBGfxInitShaderAttribute(&draw_shader, "VertexColor", 0, 20, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
	WHBGfxInitFetchShader(&draw_shader);

	GX2UniformBlock *block = GX2GetVertexUniformBlock(draw_shader.vertexShader, "Transformation");
	if (block == NULL) {
		WHBLogPrint("[gx2] texture.gsh has no Transformation block");
		return false;
	}
	draw_uniform_location = block->offset;
	for (uint32_t i = 0; i < draw_shader.pixelShader->samplerVarCount; i++) {
		if (strcmp(draw_shader.pixelShader->samplerVars[i].name, "texture0") == 0) {
			draw_sampler_location = draw_shader.pixelShader->samplerVars[i].location;
		}
	}

	// MSDF text shader (optional: without it MSDF fonts draw as plain textures).
	if (WHBGfxLoadGFDShaderGroup(&msdf_shader, 0, wiiu_shader_msdf)) {
		WHBGfxInitShaderAttribute(&msdf_shader, "VertexPosition", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32);
		WHBGfxInitShaderAttribute(&msdf_shader, "VertexTexCoord", 0, 12, GX2_ATTRIB_FORMAT_FLOAT_32_32);
		WHBGfxInitShaderAttribute(&msdf_shader, "VertexColor", 0, 20, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
		WHBGfxInitFetchShader(&msdf_shader);
		pipeline_init(&msdf_pipe, &msdf_shader.fetchShader, msdf_shader.vertexShader, msdf_shader.pixelShader,
				"texture0");
		if (msdf_pipe.msdf_params_offset >= 0) {
			msdf_loaded = true;
		} else {
			WHBLogPrint("[gx2] msdf.gsh has no params uniform; MSDF text draws unfiltered");
			WHBGfxFreeShaderGroup(&msdf_shader);
		}
	} else {
		WHBLogPrint("[gx2] couldn't load msdf.gsh; MSDF text draws unfiltered");
	}

	// Two identity matrices (vertices arrive in clip space). GX2 reads uniform
	// blocks little-endian, so every 32-bit word is byte-swapped.
	draw_uniforms = (uint32_t *)MEMAllocFromDefaultHeapEx(GX2_UNIFORM_BLOCK_ALIGNMENT, GX2_UNIFORM_BLOCK_ALIGNMENT);
	for (int m = 0; m < 2; m++) {
		for (int i = 0; i < 16; i++) {
			float v = (i % 5 == 0) ? 1.0f : 0.0f;
			uint32_t bits;
			memcpy(&bits, &v, 4);
			draw_uniforms[m * 16 + i] = __builtin_bswap32(bits);
		}
	}
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK, draw_uniforms, GX2_UNIFORM_BLOCK_ALIGNMENT);

	for (int filter = 0; filter < 4; filter++) {
		for (int repeat = 0; repeat < 2; repeat++) {
			GX2Sampler *sampler = &draw_samplers[filter][repeat];
			GX2InitSampler(sampler, repeat ? GX2_TEX_CLAMP_MODE_WRAP : GX2_TEX_CLAMP_MODE_CLAMP,
					(filter & WIIU_FILTER_LINEAR) ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT);
			// Mipmaps only when asked for (Godot's *_WITH_MIPMAPS filters),
			// blended between levels like Godot's GLES3 renderer.
			GX2InitSamplerZMFilter(sampler, GX2_TEX_Z_FILTER_MODE_POINT,
					(filter & WIIU_FILTER_MIPMAPS) ? GX2_TEX_MIP_FILTER_MODE_LINEAR : GX2_TEX_MIP_FILTER_MODE_NONE);
			GX2InitSamplerLOD(sampler, 0.0f, (filter & WIIU_FILTER_MIPMAPS) ? 14.0f : 0.0f, 0.0f);
		}
	}

	for (int i = 0; i < 2; i++) {
		arena[i] = (uint8_t *)MEMAllocFromDefaultHeapEx(ARENA_BYTES, GX2_VERTEX_BUFFER_ALIGNMENT);
		if (arena[i] == NULL) {
			WHBLogPrint("[gx2] out of memory for the vertex arenas");
			return false;
		}
	}

	static const uint8_t white[4] = { 255, 255, 255, 255 };
	draw_white = wiiu_gx2_texture_create(1, 1, white);
	static const uint8_t black[4] = { 0, 0, 0, 255 };
	draw_black = wiiu_gx2_texture_create(1, 1, black);
	static const uint8_t transparent[4] = { 0, 0, 0, 0 };
	draw_transparent = wiiu_gx2_texture_create(1, 1, transparent);

	// The bitmap font as a white RGBA atlas with the glyph coverage in alpha.
	const uint32_t rows = (wiiu_crash_font_count + FONT_COLUMNS - 1) / FONT_COLUMNS;
	const uint32_t aw = FONT_COLUMNS * WIIU_FONT_CELL_W;
	const uint32_t ah = rows * WIIU_FONT_CELL_H;
	uint8_t *atlas = (uint8_t *)calloc(aw * ah, 4);
	if (atlas != NULL) {
		for (uint32_t g = 0; g < wiiu_crash_font_count; g++) {
			const uint32_t gx = (g % FONT_COLUMNS) * WIIU_FONT_CELL_W;
			const uint32_t gy = (g / FONT_COLUMNS) * WIIU_FONT_CELL_H;
			for (uint32_t y = 0; y < WIIU_FONT_CELL_H; y++) {
				for (uint32_t x = 0; x < WIIU_FONT_CELL_W; x++) {
					uint8_t *px = atlas + ((gy + y) * aw + gx + x) * 4;
					px[0] = px[1] = px[2] = 255;
					px[3] = wiiu_crash_font[g][y * WIIU_FONT_CELL_W + x];
				}
			}
		}
		draw_font = wiiu_gx2_texture_create(aw, ah, atlas);
		free(atlas);
	}
	draw_ready = draw_white != NULL && draw_font != NULL;
	if (draw_ready) {
		// CafeStd for the crash overlay, baked now so a crash doesn't need FreeType.
		wiiu_sysfont_init();
	}
	return draw_ready;
}

static void draw_free(void) {
	wiiu_sysfont_free();
	for (int i = 0; i < 2; i++) {
		if (saved_frame[i]) {
			wiiu_gx2_texture_free(saved_frame[i]);
			saved_frame[i] = NULL;
		}
	}
	if (draw_font) {
		wiiu_gx2_texture_free(draw_font);
		draw_font = NULL;
	}
	if (draw_white) {
		wiiu_gx2_texture_free(draw_white);
		draw_white = NULL;
	}
	if (draw_black) {
		wiiu_gx2_texture_free(draw_black);
		draw_black = NULL;
	}
	if (draw_transparent) {
		wiiu_gx2_texture_free(draw_transparent);
		draw_transparent = NULL;
	}
	for (int i = 0; i < 2; i++) {
		if (arena[i]) {
			MEMFreeToDefaultHeap(arena[i]);
			arena[i] = NULL;
		}
	}
	if (draw_uniforms) {
		MEMFreeToDefaultHeap(draw_uniforms);
		draw_uniforms = NULL;
	}
	if (draw_ready) {
		WHBGfxFreeShaderGroup(&draw_shader);
		if (msdf_loaded) {
			WHBGfxFreeShaderGroup(&msdf_shader);
			msdf_loaded = false;
		}
	}
	draw_ready = false;
}

// Colour writes go through the colour-buffer cache; flush them before a
// render target is sampled as a texture.
static void finish_target(void) {
	if (target_rt != NULL) {
		GX2Surface *s = &target_rt->color_buffer.surface;
		GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), s->image, s->imageSize);
	}
}

static void apply_target(void) {
	GX2SetContextState(gx2_context);
	GX2SetColorBuffer(target_cb, GX2_RENDER_TARGET_0);
	// GX2SetContextState above restores the saved state, so the depth buffer
	// is bound again every time (3D draws need it; 2D draws turn depth off).
	if (target_rt != NULL && target_rt->depth != NULL) {
		GX2SetDepthBuffer(target_rt->depth);
	}
	GX2SetViewport(0.0f, 0.0f, (float)target_width, (float)target_height, 0.0f, 1.0f);
	GX2SetScissor((uint32_t)scissor_x, (uint32_t)scissor_y, (uint32_t)scissor_w, (uint32_t)scissor_h);
}

static void bind(GX2ColorBuffer *cb, WiiURenderTarget *rt) {
	if (cb == target_cb) {
		return;
	}
	finish_target();
	target_cb = cb;
	target_rt = rt;
	target_width = cb->surface.width;
	target_height = cb->surface.height;
	scissor_x = scissor_y = 0;
	scissor_w = (int32_t)target_width;
	scissor_h = (int32_t)target_height;
	apply_target();
}

void wiiu_gx2_bind_render_target(WiiURenderTarget *p_rt) {
	if (p_rt != NULL && wiiu_gx2_can_draw()) {
		bind(&p_rt->color_buffer, p_rt);
	}
}

void wiiu_gx2_bind_screen(WiiUScreen p_screen) {
	if (wiiu_gx2_can_draw()) {
		bind(p_screen == WIIU_SCREEN_TV ? &gx2_tv.color_buffer : &gx2_drc.color_buffer, NULL);
	}
}

// The system software keyboard (swkbd_wiiu.cpp) draws in a context state of its
// own, into an sRGB view of the screen's colour buffer: the same memory as the
// UNORM buffer, which the keyboard's shaders and textures need to be seen
// the way the system draws them (in a plain UNORM target they come out
// washed out). Between begin and end, nothing else may draw.
static GX2ContextState *swkbd_context = NULL;
static GX2ColorBuffer swkbd_view;

bool wiiu_gx2_swkbd_begin(WiiUScreen p_screen) {
	if (!wiiu_gx2_can_draw()) {
		return false;
	}
	if (swkbd_context == NULL) {
		swkbd_context = (GX2ContextState *)MEMAllocFromDefaultHeapEx(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT);
		if (swkbd_context == NULL) {
			return false;
		}
		GX2SetupContextStateEx(swkbd_context, TRUE);
	}
	finish_target();
	swkbd_view = (p_screen == WIIU_SCREEN_TV ? gx2_tv : gx2_drc).color_buffer;
	swkbd_view.surface.format = GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8;
	GX2InitColorBufferRegs(&swkbd_view);
	GX2SetContextState(swkbd_context);
	GX2SetColorBuffer(&swkbd_view, GX2_RENDER_TARGET_0);
	GX2SetViewport(0.0f, 0.0f, (float)swkbd_view.surface.width, (float)swkbd_view.surface.height, 0.0f, 1.0f);
	GX2SetScissor(0, 0, swkbd_view.surface.width, swkbd_view.surface.height);
	GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
	return true;
}

void wiiu_gx2_swkbd_end(void) {
	GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
			swkbd_view.surface.image, swkbd_view.surface.imageSize);
	// Back to our own state: the screen that was bound, with its viewport and scissor.
	if (target_cb != NULL) {
		apply_target();
	} else {
		GX2SetContextState(gx2_context);
	}
}

void wiiu_gx2_clear(float p_r, float p_g, float p_b, float p_a) {
	if (target_cb == NULL || !wiiu_gx2_can_draw()) {
		return;
	}
	GX2ClearColor(target_cb, p_r, p_g, p_b, p_a);
	// GX2ClearColor changes GPU state; restore ours.
	apply_target();
}

void wiiu_gx2_set_scissor(int32_t p_x, int32_t p_y, int32_t p_width, int32_t p_height) {
	if (target_cb == NULL) {
		return;
	}
	// Clamp to the target: GX2 rejects scissors outside it.
	int32_t x0 = p_x < 0 ? 0 : p_x;
	int32_t y0 = p_y < 0 ? 0 : p_y;
	int32_t x1 = p_x + p_width;
	int32_t y1 = p_y + p_height;
	if (x1 > (int32_t)target_width) {
		x1 = (int32_t)target_width;
	}
	if (y1 > (int32_t)target_height) {
		y1 = (int32_t)target_height;
	}
	if (x1 < x0) {
		x1 = x0;
	}
	if (y1 < y0) {
		y1 = y0;
	}
	scissor_x = x0;
	scissor_y = y0;
	scissor_w = x1 - x0;
	scissor_h = y1 - y0;
	GX2SetScissor((uint32_t)scissor_x, (uint32_t)scissor_y, (uint32_t)scissor_w, (uint32_t)scissor_h);
}

// Puts v[0..3] at register word p_offset (skipped if the shader doesn't have
// the uniform), growing the used range.
static void put_reg(uint32_t *r_regs, uint32_t p_max_words, uint32_t *r_words, int32_t p_offset, const float p_v[4]) {
	if (p_offset < 0 || (uint32_t)p_offset + 4 > p_max_words) {
		return;
	}
	while (*r_words < (uint32_t)p_offset + 4) {
		r_regs[(*r_words)++] = 0;
	}
	memcpy(&r_regs[p_offset], p_v, 4 * sizeof(float));
}

// Colour writes and blending for a draw.
static void set_blend(WiiUBlend p_blend) {
	GX2SetColorControl(GX2_LOGIC_OP_COPY, p_blend == WIIU_BLEND_DISABLED ? 0x00 : 0xFF, FALSE, TRUE);
	// The blend factors Godot's GLES3 renderer uses for each canvas blend mode
	// (straight alpha; colour first, then alpha).
	switch (p_blend) {
		case WIIU_BLEND_ADD:
			GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_ONE,
					GX2_BLEND_COMBINE_MODE_ADD, TRUE, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_ONE,
					GX2_BLEND_COMBINE_MODE_ADD);
			break;
		case WIIU_BLEND_SUB: // dst - src * alpha.
			GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_ONE,
					GX2_BLEND_COMBINE_MODE_REV_SUB, TRUE, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_ONE,
					GX2_BLEND_COMBINE_MODE_REV_SUB);
			break;
		case WIIU_BLEND_MUL:
			GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_DST_COLOR, GX2_BLEND_MODE_ZERO,
					GX2_BLEND_COMBINE_MODE_ADD, TRUE, GX2_BLEND_MODE_DST_ALPHA, GX2_BLEND_MODE_ZERO,
					GX2_BLEND_COMBINE_MODE_ADD);
			break;
		case WIIU_BLEND_PREMUL_ALPHA:
			GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_INV_SRC_ALPHA,
					GX2_BLEND_COMBINE_MODE_ADD, TRUE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_INV_SRC_ALPHA,
					GX2_BLEND_COMBINE_MODE_ADD);
			break;
		default: // Mix (and disabled, where the mask above turns blending off).
			GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA,
					GX2_BLEND_COMBINE_MODE_ADD, TRUE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_INV_SRC_ALPHA,
					GX2_BLEND_COMBINE_MODE_ADD);
			break;
	}
}

void wiiu_gx2_draw(const WiiUDrawState *p_state, WiiUPrimitive p_primitive, WiiUTexture *p_texture, int p_filter,
		bool p_repeat, const WiiUVertex *p_vertices, uint32_t p_count) {
	static const WiiUDrawState default_state = WIIU_DRAW_STATE_DEFAULT;
	const WiiUDrawState *st = p_state ? p_state : &default_state;
	if (p_count == 0 || target_cb == NULL || !wiiu_gx2_can_draw() || scissor_w == 0 || scissor_h == 0) {
		return;
	}
	const uint32_t bytes = p_count * (uint32_t)sizeof(WiiUVertex);
	if (bytes > ARENA_BYTES) {
		WHBLogPrintf("[gx2] draw of %u vertices is too big for the arena", (unsigned)p_count);
		return;
	}
	if (arena_used + bytes > ARENA_BYTES) {
		// Out of room this frame: wait for the GPU, then reuse the arena.
		GX2DrawDone();
		arena_used = 0;
	}
	WiiUVertex *out = (WiiUVertex *)(arena[arena_index] + arena_used);
	const bool local_vertices = st->program != NULL && st->local_vertices;
	if (local_vertices) {
		// The program's vertex shader transforms them (model_matrix).
		memcpy(out, p_vertices, bytes);
	} else {
		// Render-target pixels (origin top-left) to clip space (+Y up).
		const float sx = 2.0f / (float)target_width;
		const float sy = 2.0f / (float)target_height;
		for (uint32_t i = 0; i < p_count; i++) {
			out[i] = p_vertices[i];
			out[i].x = p_vertices[i].x * sx - 1.0f;
			out[i].y = 1.0f - p_vertices[i].y * sy;
			out[i].z = 0.0f;
		}
	}
	GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER), out, bytes);
	arena_used += (bytes + GX2_VERTEX_BUFFER_ALIGNMENT - 1) & ~(uint32_t)(GX2_VERTEX_BUFFER_ALIGNMENT - 1);

	WiiUTexture *texture = p_texture ? p_texture : draw_white;
	const GX2Sampler *sampler = &draw_samplers[p_filter & 3][p_repeat ? 1 : 0];
	const RegPipeline *pipe = NULL;
	if (st->program != NULL) {
		pipe = &st->program->pipe;
	} else if (msdf_loaded && st->msdf_px_range > 0.0f && p_texture != NULL) {
		pipe = &msdf_pipe;
	}
	if (pipe != NULL) {
		// Register mode: the uniforms go into the command buffer itself (a
		// uniform block in memory read as zeros on the console).
		GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_REGISTER);
		GX2SetFetchShader(pipe->fetch);
		GX2SetVertexShader(pipe->vs);
		GX2SetPixelShader(pipe->ps);
		static uint32_t regs[256 * 4];
		const uint32_t max_words = (uint32_t)(sizeof(regs) / sizeof(regs[0]));
		uint32_t words = 0;
		if (st->program != NULL && st->regs != NULL) {
			words = st->reg_words < max_words ? st->reg_words : max_words;
			memcpy(regs, st->regs, words * 4);
		}
		const float time[4] = { st->time, 0.0f, 0.0f, 0.0f };
		const float tps[4] = { 1.0f / (float)(texture->width ? texture->width : 1),
			1.0f / (float)(texture->height ? texture->height : 1), 0.0f, 0.0f };
		const float sps[4] = { 1.0f / (float)target_width, 1.0f / (float)target_height, 0.0f, 0.0f };
		const float msdf[4] = { st->msdf_px_range, st->msdf_outline, st->msdf_px_size, 0.0f };
		put_reg(regs, max_words, &words, pipe->time_offset, time);
		put_reg(regs, max_words, &words, pipe->texture_pixel_size_offset, tps);
		put_reg(regs, max_words, &words, pipe->screen_pixel_size_offset, sps);
		if (pipe == &msdf_pipe) {
			put_reg(regs, max_words, &words, pipe->msdf_params_offset, msdf);
		}
		words = (words + 3) & ~3u;
		if (words > 0) {
			GX2SetPixelUniformReg(0, words, (const void *)regs);
		}
		if (st->program != NULL) {
			// Vertex stage: the material's vertex registers, the model matrix
			// (local to render-target pixels, as a mat4) and the built-ins.
			static uint32_t vs_regs[256 * 4];
			uint32_t vs_words = 0;
			if (st->vs_regs != NULL) {
				vs_words = st->vs_reg_words < max_words ? st->vs_reg_words : max_words;
				memcpy(vs_regs, st->vs_regs, vs_words * 4);
			}
			const float *m = st->model;
			const float model_cols[4][4] = {
				{ m[0], m[1], 0.0f, 0.0f },
				{ m[2], m[3], 0.0f, 0.0f },
				{ 0.0f, 0.0f, 1.0f, 0.0f },
				{ m[4], m[5], 0.0f, 1.0f },
			};
			if (pipe->vs_model_offset >= 0) {
				for (int c = 0; c < 4; c++) {
					put_reg(vs_regs, max_words, &vs_words, pipe->vs_model_offset + 4 * c, model_cols[c]);
				}
			}
			put_reg(vs_regs, max_words, &vs_words, pipe->vs_time_offset, time);
			put_reg(vs_regs, max_words, &vs_words, pipe->vs_texture_pixel_size_offset, tps);
			put_reg(vs_regs, max_words, &vs_words, pipe->vs_screen_pixel_size_offset, sps);
			vs_words = (vs_words + 3) & ~3u;
			if (vs_words > 0) {
				GX2SetVertexUniformReg(0, vs_words, (const void *)vs_regs);
			}
		}
		GX2SetAttribBuffer(0, bytes, (uint32_t)sizeof(WiiUVertex), out);
		if (pipe->texture_location >= 0) {
			GX2SetPixelTexture(&texture->texture, (uint32_t)pipe->texture_location);
			GX2SetPixelSampler(sampler, (uint32_t)pipe->texture_location);
		}
		if (pipe->screen_texture_location >= 0) {
			WiiUTexture *screen = st->screen_texture ? st->screen_texture : draw_black;
			GX2SetPixelTexture(&screen->texture, (uint32_t)pipe->screen_texture_location);
			GX2SetPixelSampler(&draw_samplers[WIIU_FILTER_LINEAR][0], (uint32_t)pipe->screen_texture_location);
		}
		for (uint32_t i = 0; st->program != NULL && i < st->texture_count; i++) {
			const WiiUProgramTexture *t = &st->textures[i];
			if (t->location < 0) {
				continue;
			}
			WiiUTexture *tex = t->texture ? t->texture : draw_white;
			GX2SetPixelTexture(&tex->texture, (uint32_t)t->location);
			GX2SetPixelSampler(&draw_samplers[t->filter & 3][t->repeat ? 1 : 0], (uint32_t)t->location);
		}
	} else {
		GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
		GX2SetFetchShader(&draw_shader.fetchShader);
		GX2SetVertexShader(draw_shader.vertexShader);
		GX2SetPixelShader(draw_shader.pixelShader);
		GX2SetVertexUniformBlock(draw_uniform_location, 32 * 4, draw_uniforms);
		GX2SetAttribBuffer(0, bytes, (uint32_t)sizeof(WiiUVertex), out);
		GX2SetPixelTexture(&texture->texture, draw_sampler_location);
		GX2SetPixelSampler(sampler, draw_sampler_location);
	}
	const WiiUBlend draw_blend = st->blend;
	GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
	GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
	set_blend(draw_blend);
	GX2DrawEx(p_primitive == WIIU_PRIM_LINES ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES,
			p_count, 0, 1);
	stat_draws++;
	stat_vertices += p_count;
	if (++draws_since_flush >= DRAWS_PER_FLUSH) {
		draws_since_flush = 0;
		GX2Flush(); // Let the GPU start while the CPU builds the rest.
	}
}

// ---------------------------------------------------------------------------
// 3D: meshes in GPU memory, depth buffers, mesh draws
// ---------------------------------------------------------------------------

WiiUMesh *wiiu_gx2_mesh_create(WiiUPrimitive p_primitive, const WiiUVertex3D *p_vertices, uint32_t p_vertex_count,
		const uint32_t *p_indices, uint32_t p_index_count) {
	if (p_vertices == NULL || p_vertex_count == 0) {
		return NULL;
	}
	WiiUMesh *m = (WiiUMesh *)calloc(1, sizeof(WiiUMesh));
	if (m == NULL) {
		return NULL;
	}
	m->primitive = p_primitive == WIIU_PRIM_LINES ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES;
	const uint32_t vbytes = p_vertex_count * (uint32_t)sizeof(WiiUVertex3D);
	m->vertices = (WiiUVertex3D *)MEMAllocFromDefaultHeapEx(vbytes, GX2_VERTEX_BUFFER_ALIGNMENT);
	if (m->vertices == NULL) {
		free(m);
		return NULL;
	}
	memcpy(m->vertices, p_vertices, vbytes);
	m->vertex_count = p_vertex_count;
	GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER), m->vertices, vbytes);
	if (p_indices != NULL && p_index_count > 0) {
		// 16-bit indices when they fit (big-endian, as the CPU writes them).
		const bool small = p_vertex_count <= 0x10000;
		const uint32_t ibytes = p_index_count * (small ? 2u : 4u);
		m->indices = MEMAllocFromDefaultHeapEx(ibytes, GX2_INDEX_BUFFER_ALIGNMENT);
		if (m->indices == NULL) {
			MEMFreeToDefaultHeap(m->vertices);
			free(m);
			return NULL;
		}
		if (small) {
			uint16_t *out = (uint16_t *)m->indices;
			for (uint32_t i = 0; i < p_index_count; i++) {
				out[i] = (uint16_t)(p_indices[i] < p_vertex_count ? p_indices[i] : 0);
			}
		} else {
			uint32_t *out = (uint32_t *)m->indices;
			for (uint32_t i = 0; i < p_index_count; i++) {
				out[i] = p_indices[i] < p_vertex_count ? p_indices[i] : 0;
			}
		}
		m->index_count = p_index_count;
		m->index_type = small ? GX2_INDEX_TYPE_U16 : GX2_INDEX_TYPE_U32;
		GX2Invalidate(GX2_INVALIDATE_MODE_CPU, m->indices, ibytes);
	}
	stat_texture_bytes += vbytes; // Counted with the textures (GPU memory in MEM2).
	return m;
}

void wiiu_gx2_mesh_free(WiiUMesh *p_mesh) {
	if (p_mesh == NULL) {
		return;
	}
	// The GPU may still draw it from the last frame (see wiiu_gx2_texture_free).
	if (gx2_acquired) {
		GX2DrawDone();
	}
	stat_texture_bytes -= p_mesh->vertex_count * (uint32_t)sizeof(WiiUVertex3D);
	MEMFreeToDefaultHeap(p_mesh->vertices);
	if (p_mesh->indices) {
		MEMFreeToDefaultHeap(p_mesh->indices);
	}
	free(p_mesh);
}

void wiiu_gx2_clear_depth(void) {
	if (target_rt == NULL || !wiiu_gx2_can_draw()) {
		return;
	}
	if (target_rt->depth == NULL) {
		GX2DepthBuffer *db = (GX2DepthBuffer *)calloc(1, sizeof(GX2DepthBuffer));
		if (db == NULL) {
			return;
		}
		db->surface.use = GX2_SURFACE_USE_DEPTH_BUFFER;
		db->surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
		db->surface.width = target_rt->color_buffer.surface.width;
		db->surface.height = target_rt->color_buffer.surface.height;
		db->surface.depth = 1;
		db->surface.mipLevels = 1;
		db->surface.format = GX2_SURFACE_FORMAT_FLOAT_R32;
		db->surface.aa = GX2_AA_MODE1X;
		db->surface.tileMode = GX2_TILE_MODE_DEFAULT;
		db->viewNumSlices = 1;
		db->depthClear = 1.0f;
		GX2CalcSurfaceSizeAndAlignment(&db->surface);
		GX2InitDepthBufferRegs(db);
		db->surface.image = target_rt->fast ? fast_alloc(db->surface.imageSize, db->surface.alignment) : NULL;
		if (db->surface.image == NULL) {
			db->surface.image = MEMAllocFromDefaultHeapEx(db->surface.imageSize, db->surface.alignment);
		}
		if (db->surface.image == NULL) {
			WHBLogPrintf("[gx2] out of memory for a %ux%u depth buffer", (unsigned)db->surface.width,
					(unsigned)db->surface.height);
			free(db);
			return;
		}
		// Only the GPU writes it (see wiiu_gx2_render_target_create).
		GX2Invalidate(GX2_INVALIDATE_MODE_CPU, db->surface.image, db->surface.imageSize);
		target_rt->depth = db;
		WHBLogPrintf("[gx2] depth buffer %ux%u: tile mode %u, pitch %u, swizzle %08x", (unsigned)db->surface.width,
				(unsigned)db->surface.height, (unsigned)db->surface.tileMode, (unsigned)db->surface.pitch,
				(unsigned)db->surface.swizzle);
		stat_render_target_bytes += db->surface.imageSize;
	}
	GX2ClearDepthStencilEx(target_rt->depth, 1.0f, 0, GX2_CLEAR_FLAGS_DEPTH);
	// GX2ClearDepthStencilEx changes GPU state; restore ours (binds the depth buffer).
	apply_target();
}

void wiiu_gx2_draw_mesh(const WiiUMeshDraw *p_draw) {
	const WiiUMesh *m = p_draw->mesh;
	const WiiUProgram *program = p_draw->program;
	if (m == NULL || program == NULL || target_cb == NULL || !wiiu_gx2_can_draw() || scissor_w == 0 || scissor_h == 0) {
		return;
	}
	const bool has_depth = target_rt != NULL && target_rt->depth != NULL;
	GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_REGISTER);
	GX2SetFetchShader(program->pipe.fetch);
	GX2SetVertexShader(program->vs);
	GX2SetPixelShader(program->ps);
	if (p_draw->vs_regs != NULL && p_draw->vs_reg_words > 0) {
		GX2SetVertexUniformReg(0, (p_draw->vs_reg_words + 3) & ~3u, p_draw->vs_regs);
	}
	if (p_draw->ps_regs != NULL && p_draw->ps_reg_words > 0) {
		GX2SetPixelUniformReg(0, (p_draw->ps_reg_words + 3) & ~3u, p_draw->ps_regs);
	}
	for (uint32_t i = 0; i < p_draw->texture_count; i++) {
		const WiiUProgramTexture *t = &p_draw->textures[i];
		if (t->location < 0) {
			continue;
		}
		WiiUTexture *tex = t->texture ? t->texture : draw_white;
		GX2SetPixelTexture(&tex->texture, (uint32_t)t->location);
		GX2SetPixelSampler(&draw_samplers[t->filter & 3][t->repeat ? 1 : 0], (uint32_t)t->location);
	}
	GX2SetAttribBuffer(0, m->vertex_count * (uint32_t)sizeof(WiiUVertex3D), (uint32_t)sizeof(WiiUVertex3D), m->vertices);
	GX2SetDepthOnlyControl(has_depth && p_draw->depth_test ? TRUE : FALSE, has_depth && p_draw->depth_write ? TRUE : FALSE,
			GX2_COMPARE_FUNC_LEQUAL);
	// Clip-space z from -1 to 1 (OpenGL style, Godot's Projection), not 0 to 1.
	GX2SetRasterizerClipControlEx(TRUE, TRUE, FALSE);
	// Godot's front faces are clockwise.
	GX2SetCullOnlyControl(GX2_FRONT_FACE_CW, p_draw->cull == WIIU_CULL_FRONT ? TRUE : FALSE,
			p_draw->cull == WIIU_CULL_BACK ? TRUE : FALSE);
	set_blend(p_draw->blend);
	if (m->indices != NULL) {
		GX2DrawIndexedEx(m->primitive, m->index_count, m->index_type, m->indices, 0, 1);
	} else {
		GX2DrawEx(m->primitive, m->vertex_count, 0, 1);
	}
	stat_draws++;
	stat_vertices += m->indices != NULL ? m->index_count : m->vertex_count;
	if (++draws_since_flush >= DRAWS_PER_FLUSH) {
		draws_since_flush = 0;
		GX2Flush();
	}
}

// ---------------------------------------------------------------------------
// Overlay drawing (crash screen, log)
// ---------------------------------------------------------------------------

static void push_quad(WiiUVertex *v, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
		float r, float g, float b, float a) {
	const float xs[6] = { x0, x1, x1, x0, x1, x0 };
	const float ys[6] = { y0, y0, y1, y0, y1, y1 };
	const float us[6] = { u0, u1, u1, u0, u1, u0 };
	const float vs[6] = { v0, v0, v1, v0, v1, v1 };
	for (int i = 0; i < 6; i++) {
		v[i].x = xs[i];
		v[i].y = ys[i];
		v[i].z = 0.0f;
		v[i].u = us[i];
		v[i].v = vs[i];
		v[i].r = r;
		v[i].g = g;
		v[i].b = b;
		v[i].a = a;
	}
}

void wiiu_gx2_draw_rect(float p_x, float p_y, float p_w, float p_h, float p_r, float p_g, float p_b, float p_a) {
	WiiUVertex v[6];
	push_quad(v, p_x, p_y, p_x + p_w, p_y + p_h, 0, 0, 1, 1, p_r, p_g, p_b, p_a);
	wiiu_gx2_draw(NULL, WIIU_PRIM_TRIANGLES, draw_white, false, false, v, 6);
}

void wiiu_gx2_draw_text(float p_x, float p_y, const char *p_text, float p_r, float p_g, float p_b, float p_a) {
	if (draw_font == NULL || p_text == NULL) {
		return;
	}
	WiiUVertex v[6 * 128];
	uint32_t n = 0;
	const float aw = (float)draw_font->width;
	const float ah = (float)draw_font->height;
	float x = p_x;
	for (const char *c = p_text; *c && n + 6 <= 6 * 128; c++, x += WIIU_FONT_CELL_W) {
		uint32_t code = (uint8_t)*c;
		if (code == ' ') {
			continue;
		}
		if (code < wiiu_crash_font_first || code >= wiiu_crash_font_first + wiiu_crash_font_count) {
			code = '?';
		}
		const uint32_t g = code - wiiu_crash_font_first;
		const float gx = (float)((g % FONT_COLUMNS) * WIIU_FONT_CELL_W);
		const float gy = (float)((g / FONT_COLUMNS) * WIIU_FONT_CELL_H);
		push_quad(&v[n], x, p_y, x + WIIU_FONT_CELL_W, p_y + WIIU_FONT_CELL_H,
				gx / aw, gy / ah, (gx + WIIU_FONT_CELL_W) / aw, (gy + WIIU_FONT_CELL_H) / ah,
				p_r, p_g, p_b, p_a);
		n += 6;
	}
	wiiu_gx2_draw(NULL, WIIU_PRIM_TRIANGLES, draw_font, false, false, v, n);
}

bool wiiu_gx2_save_frame(void) {
	if (!wiiu_gx2_can_draw()) {
		return false;
	}
	Screen *screens[2] = { &gx2_tv, &gx2_drc };
	for (int i = 0; i < 2; i++) {
		if (saved_frame[i] == NULL) {
			GX2Surface *src = &screens[i]->color_buffer.surface;
			WiiUTexture *t = (WiiUTexture *)calloc(1, sizeof(WiiUTexture));
			if (t == NULL) {
				return false;
			}
			GX2Surface surface = *src;
			surface.use = GX2_SURFACE_USE_TEXTURE;
			surface.image = NULL;
			GX2CalcSurfaceSizeAndAlignment(&surface);
			surface.image = MEMAllocFromDefaultHeapEx(surface.imageSize, surface.alignment);
			if (surface.image == NULL) {
				free(t);
				return false;
			}
			init_texture_view(t, &surface);
			t->owns_image = true;
			saved_frame[i] = t;
		}
		GX2CopySurface(&screens[i]->color_buffer.surface, 0, 0, &saved_frame[i]->texture.surface, 0, 0);
		GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, saved_frame[i]->texture.surface.image, saved_frame[i]->texture.surface.imageSize);
	}
	// The copies must be done before the screens are drawn over.
	GX2DrawDone();
	return true;
}

void wiiu_gx2_draw_saved_frame(WiiUScreen p_screen) {
	WiiUTexture *t = saved_frame[p_screen == WIIU_SCREEN_TV ? 0 : 1];
	if (t == NULL || target_cb == NULL) {
		return;
	}
	WiiUVertex v[6];
	push_quad(v, 0, 0, (float)target_width, (float)target_height, 0, 0, 1, 1, 1, 1, 1, 1);
	wiiu_gx2_draw(NULL, WIIU_PRIM_TRIANGLES, t, false, false, v, 6);
}

void wiiu_gx2_frame_begin(void) {
	arena_index ^= 1;
	arena_used = 0;
	stat_last_draws = stat_draws;
	stat_last_vertices = stat_vertices;
	stat_dd_count_last = stat_dd_count;
	stat_dd_ms_last = stat_dd_ms;
	stat_tex_new_last = stat_tex_new;
	stat_tex_upd_last = stat_tex_upd;
	stat_tex_del_last = stat_tex_del;
	stat_dd_count = 0;
	stat_dd_ms = 0.0;
	stat_tex_new = stat_tex_upd = stat_tex_del = 0;
	stat_draws = 0;
	stat_vertices = 0;
	if (!wiiu_gx2_can_draw()) {
		return;
	}
	if (gpu_ts == NULL) {
		gpu_ts = (uint64_t *)MEMAllocFromDefaultHeapEx(GPU_TS_SLOTS * 2 * sizeof(uint64_t), 64);
		if (gpu_ts == NULL) {
			return;
		}
		memset(gpu_ts, 0, GPU_TS_SLOTS * 2 * sizeof(uint64_t));
		DCFlushRange(gpu_ts, GPU_TS_SLOTS * 2 * sizeof(uint64_t));
	}
	gpu_ts_frame++;
	// Two frames back: the GPU has finished it by now.
	uint64_t *old = gpu_ts + ((gpu_ts_frame + GPU_TS_SLOTS - 2) % GPU_TS_SLOTS) * 2;
	DCInvalidateRange(old, 2 * sizeof(uint64_t));
	if (old[0] != 0 && old[1] > old[0]) {
		const uint64_t ticks = GX2GPUTimeToCPUTime(old[1]) - GX2GPUTimeToCPUTime(old[0]);
		stat_gpu_ms = (float)((double)ticks * 1000.0 / (double)OSTimerClockSpeed);
	}
	uint64_t *cur = gpu_ts + (gpu_ts_frame % GPU_TS_SLOTS) * 2;
	cur[0] = cur[1] = 0;
	DCFlushRange(cur, 2 * sizeof(uint64_t));
	GX2SampleTopGPUCycle(&cur[0]);
}

void wiiu_gx2_get_stats(WiiUGX2Stats *r_stats) {
	r_stats->draws = stat_last_draws;
	r_stats->vertices = stat_last_vertices;
	r_stats->textures = stat_textures;
	r_stats->texture_bytes = stat_texture_bytes;
	r_stats->render_targets = stat_render_targets;
	r_stats->render_target_bytes = stat_render_target_bytes;
	r_stats->gpu_ms = stat_gpu_ms;
	r_stats->flip_wait_ms = stat_flip_wait_ms;
	r_stats->draw_done_count = stat_dd_count_last;
	r_stats->draw_done_ms = (float)stat_dd_ms_last;
	r_stats->tex_new = stat_tex_new_last;
	r_stats->tex_updates = stat_tex_upd_last;
	r_stats->tex_freed = stat_tex_del_last;
}

void wiiu_gx2_frame_present(void) {
	if (!wiiu_gx2_can_draw()) {
		return;
	}
	finish_target();
	if (gpu_ts != NULL) {
		GX2SampleBottomGPUCycle(&gpu_ts[(gpu_ts_frame % GPU_TS_SLOTS) * 2 + 1]);
	}
	GX2CopyColorBufferToScanBuffer(&gx2_tv.color_buffer, GX2_SCAN_TARGET_TV);
	GX2CopyColorBufferToScanBuffer(&gx2_drc.color_buffer, GX2_SCAN_TARGET_DRC);
	GX2SwapScanBuffers();
	GX2Flush();
	// Re-enable the outputs every frame, as WHBGfx does: enabling them only on
	// the first frame left both screens black, because the system turns them
	// off again while it finishes the launch.
	GX2SetTVEnable(TRUE);
	GX2SetDRCEnable(TRUE);
	// Paces the loop to the display (60 Hz), with one frame in flight: wait
	// only while an earlier swap is still pending, not for this one. Waiting
	// for this frame's own flip made the CPU (game logic) and the GPU take
	// turns, so ~7 ms of CPU + ~11 ms of GPU missed the 16.7 ms frame (FNF ran
	// at ~35 fps with both under budget). The vertex arenas are double
	// buffered for this (arena_index flips each frame).
	const OSTime wait_start = OSGetSystemTime();
	for (;;) {
		uint32_t swap_count = 0, flip_count = 0;
		OSTime last_flip = 0, last_vsync = 0;
		GX2GetSwapStatus(&swap_count, &flip_count, &last_flip, &last_vsync);
		if (swap_count <= flip_count + 1) {
			break;
		}
		GX2WaitForFlip();
	}
	stat_flip_wait_ms = (float)((double)OSTicksToMicroseconds(OSGetSystemTime() - wait_start) / 1000.0);
	// The next frame starts with no target bound.
	target_cb = NULL;
	target_rt = NULL;
}

// ---------------------------------------------------------------------------
// Init / shutdown
// ---------------------------------------------------------------------------

// Call with the log console suspended (it shares MEM1 and the display).
bool wiiu_gx2_init(void) {
	if (gx2_active) {
		return true;
	}
	gx2_command_buffer = MEMAllocFromDefaultHeapEx(GX2_COMMAND_BUFFER_SIZE, GX2_COMMAND_BUFFER_ALIGNMENT);
	gx2_context = (GX2ContextState *)MEMAllocFromDefaultHeapEx(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT);
	if (gx2_command_buffer == NULL || gx2_context == NULL) {
		WHBLogPrint("[gx2] couldn't allocate the command buffer / context state");
		return false;
	}
	uint32_t attributes[] = {
		GX2_INIT_CMD_BUF_BASE, (uint32_t)(uintptr_t)gx2_command_buffer,
		GX2_INIT_CMD_BUF_POOL_SIZE, GX2_COMMAND_BUFFER_SIZE,
		GX2_INIT_END
	};
	GX2Init(attributes);

	init_color_buffer(&gx2_tv.color_buffer, TV_WIDTH, TV_HEIGHT, GX2_SURFACE_USE_TEXTURE_COLOR_BUFFER_TV);
	init_color_buffer(&gx2_drc.color_buffer, DRC_WIDTH, DRC_HEIGHT, GX2_SURFACE_USE_TEXTURE_COLOR_BUFFER_TV);
	uint32_t unused;
	GX2CalcTVSize(GX2_TV_RENDER_MODE_WIDE_720P, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8,
			GX2_BUFFERING_MODE_DOUBLE, &gx2_tv.scan_buffer_size, &unused);
	GX2CalcDRCSize(GX2_DRC_RENDER_MODE_SINGLE, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8,
			GX2_BUFFERING_MODE_DOUBLE, &gx2_drc.scan_buffer_size, &unused);

	GX2SetupContextStateEx(gx2_context, TRUE);
	GX2SetContextState(gx2_context);

	gx2_active = true;
	if (!draw_init()) {
		return false;
	}
	gx2_proc_acquired(NULL);
	ProcUIRegisterCallback(PROCUI_CALLBACK_ACQUIRE, gx2_proc_acquired, NULL, 100);
	ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, gx2_proc_released, NULL, 100);
	// WHBLogPrintf("[gx2] initialised: TV %dx%d, GamePad %dx%d", TV_WIDTH, TV_HEIGHT, DRC_WIDTH, DRC_HEIGHT);
	return gx2_acquired;
}

// Stops GX2 and gives MEM1 and the display back (to the log console).
void wiiu_gx2_shutdown(void) {
	if (!gx2_active) {
		return;
	}
	if (gx2_acquired) {
		GX2SetTVEnable(FALSE);
		GX2SetDRCEnable(FALSE);
		gx2_proc_released(NULL);
	}
	target_cb = NULL;
	target_rt = NULL;
	draw_free();
	GX2Shutdown();
	gx2_active = false;
	if (gx2_context) {
		MEMFreeToDefaultHeap(gx2_context);
		gx2_context = NULL;
	}
	if (swkbd_context) {
		MEMFreeToDefaultHeap(swkbd_context);
		swkbd_context = NULL;
	}
	if (gx2_command_buffer) {
		MEMFreeToDefaultHeap(gx2_command_buffer);
		gx2_command_buffer = NULL;
	}
}
