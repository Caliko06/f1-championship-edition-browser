// OpenGL 3.3 renderer for the RSX command stream.
//
// Runs on the RSX front-end thread, which owns the GL context. RSX state is kept in a register file
// indexed by method; trigger methods (clear, draw, program/constant uploads, flip) act on it.
// Vertex and fragment programs (RSX microcode in guest memory) are translated to GLSL.
#include <unistd.h>
#include "host.h"
#include "kernel.h"
#include "overlay.h"
#include "practice_ghost.h"
#include "rsx.h"
#include "rsx_common.h"

#include <GLES3/gl3.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5_webgl.h>
#include <malloc.h>
#include <webgl/webgl2.h>
#include "webgl2_dxt.h"
#ifdef F1CE_HOST_GUARD
extern "C" size_t __default_stacksize, __pthread_tsd_size;   // F1CE_HOST_GUARD: watch the globals pthread_create reads
#endif

#include "webgl2_shader.h"

#include <algorithm>
#include <map>
#include <deque>
#include <condition_variable>
#include <thread>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern std::atomic<bool> g_boot_visible;   // hle_frontend.cpp: the page lifted its curtain (prelink_step)
extern const bool g_online_image;   // ONLINE.BIN (generated stub)
extern std::atomic<u64> g_rsx_idle_us;   // hle_gcm.cpp: time the FIFO reader waited for commands (profiling)
bool gfx_skip_program(u64 fh, bool blend);   // hle_gfxopts.cpp: draws left out (motion blur off: its plain copy pass)
namespace host {
bool gl_context_lost();
}
namespace wasm_data {
// The HTTP range reader is omitted when F1CE_BROWSER_DATA is off.
void take_range_perf(uint64_t& count, uint64_t& bytes, double& total_ms, double& max_ms, double& lock_ms)
    __attribute__((weak));
}
namespace rsx {
namespace gl {
void zpass_service();
bool zpass_draw_noop();
namespace {
// ------------------------------------------------------------------ GL loader
struct WebPerf {
    unsigned flips = 0, textures = 0, programs = 0, draws = 0;
    double frame_max_ms = 0;
    u64 texture_us = 0, texture_max_us = 0;
    unsigned up_idx = 0, up_vtx = 0, up_c = 0;   // buffer uploads per second (index lists, vertex data, VP constants)
    u64 up_idx_b = 0, up_vtx_b = 0, up_c_b = 0;  // and their bytes
} g_web_perf;
u32 g_tgt_class = 0;   // kind of the bound target (pipeline warm-up): 0 colour, 1 colour + depth, 2 multisampled colour + depth
#define WEB_UP(kind, bytes) (++g_web_perf.up_##kind, g_web_perf.up_##kind##_b += (u64)(bytes))

bool g_gl_profile = false;
u64 g_fp_hashes_win = 0;
struct TexHashWin { u64 bytes = 0; u32 n = 0, w = 0, h = 0, fmt = 0; };
std::unordered_map<u64, TexHashWin> g_tex_hash_win, g_vtx_hash_win;   // F1CE_PROF only   // F1CE_PROF: fragment program hashes (fpmemo misses) over the report window
struct GlCacheCalls {
    u64 vbo = 0, vao = 0, uniform = 0, texture = 0;
    u64 d_allregion = 0, d_samefirst = 0, d_vao_ok = 0, d_vao_hit = 0;   // premise counters (F1CE_PROF)
} g_gl_cache_calls;

// Measure the calls emitted by the renderer's caches at the worker's WebGL boundary.
EM_JS(void, install_gl_profile, (), {
    const ctx = GLctx;
    const calls = new Map();
    for (let proto = ctx; proto && proto !== Object.prototype; proto = Object.getPrototypeOf(proto)) {
        for (const name of Object.getOwnPropertyNames(proto)) {
            const fn = Object.getOwnPropertyDescriptor(proto, name).value;
            if (name === "constructor" || typeof fn !== "function" || calls.has(name)) continue;
            const stat = { count: 0, ms: 0 };
            calls.set(name, stat);
            ctx[name] = function (...args) {
                stat.count++;
                const start = performance.now();
                const result = Reflect.apply(fn, this, args);
                stat.ms += performance.now() - start;
                return result;
            };
        }
    }
    ctx.fceReportProfile = (frames, wallMs, idleMs, swapMs, draws) => {
        const entries = {};
        let glMs = 0;
        for (const [name, stat] of calls) {
            if (frames && stat.count) {
                // [calls per frame, milliseconds per frame]
                entries[name] = [+(stat.count / frames).toFixed(2), +(stat.ms / frames).toFixed(3)];
                glMs += stat.ms / frames;
            }
            stat.count = 0;
            stat.ms = 0;
        }
        if (!frames) return;
        const outsideMs = wallMs - idleMs - swapMs - glMs;
        return JSON.stringify({ frames, draws, wallMs, idleMs, swapMs, glMs, outsideMs, calls: entries });
    };
});

EM_JS(int, report_gl_profile, (int frames, double wall_ms, double idle_ms, double swap_ms, double draws,
                              char* output, int capacity), {
    const json = GLctx.fceReportProfile(frames, wall_ms, idle_ms, swap_ms, draws);
    if (!json || json.length >= capacity) return 0;
    for (let i = 0; i < json.length; i++) HEAPU8[output + i] = json.charCodeAt(i);
    HEAPU8[output + json.length] = 0;
    return 1;
});

bool load_gl() {
    const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    if (!version || !strstr(version, "WebGL 2")) return false;
    g_gl_profile = getenv("F1CE_PROF") != nullptr;
    if (g_gl_profile) install_gl_profile();
    return true;
}
bool g_s3tc = false;
GLfloat g_max_anisotropy = 0;
GLuint g_vp_constants = 0, g_vp_constants_p = 0, g_vp_constants_full = 0;
bool g_vcd_dirty = true, g_vcp_dirty = true, g_vcd_nonbatch_stale = true, g_vcp_nonbatch_stale = true;
float g_vcp_state[24] = {};   // packed into VC_P[10..15]: scale, offset, surface, alpha, fog, (res_x, res_y, ui, 0)
u32 g_ubo_stride = 256;   // aligned stride >= 256 B (16 draw slots or 16 pass/state slots)
void flush_pass(u32 why = 0);
bool pass_batch_on() {
    static const bool v = !(getenv("F1CE_NO_PASS_BATCH") && atoi(getenv("F1CE_NO_PASS_BATCH")) != 0);
    return v;
}
constexpr GLenum COLOR_SURFACE_FORMAT = GL_RGBA8;
constexpr GLenum ZPASS_QUERY_TARGET = GL_ANY_SAMPLES_PASSED;
constexpr const char* fullscreen_shader_header = webgl2_shader_header;

bool gl_ok = false;

// ------------------------------------------------------------------ surfaces
// Colour surfaces and depth (zeta) buffers are separate objects keyed by their local-memory
// offsets, as on RSX: a depth buffer can later be sampled as a texture (shadow maps).
struct Surface {
    u32 offset = 0, width = 0, height = 0, format = 0;
    GLuint tex = 0, fbo = 0;
    GLuint attached_depth = 0, want_depth = 0;
    u32 ms_depth_offset = 0;
    u64 last_use = 0;
    // the GPU's rendering never reaches guest memory here, so guest memory changing under a local-memory surface
    // means the CPU loaded something else there (an image where a video used to be rendered): sampled fingerprint
    // of the memory when the surface was last rendered, and whether the memory has changed since
    u64 mem_sig = 0, sig_checked = ~0ull;
    u32 sig_bytes = 0;
    bool stale = false;
    float scale_x = 1, scale_y = 1;   // physical size = scaled(width, scale_x), scaled(height, scale_y) (resolution scaling)
    bool local_wb = false;   // local-memory target written back like a main-memory one (F1CE_WB_LOCAL)
    u64 write_seq = 0;       // g_write_seq of the last draw/clear that wrote colour into it
    // antialiased target (surface format bits 12-15): drawn into 4x multisampled renderbuffers (colour + its own
    // depth/stencil), resolved into tex / the zeta texture before they are read
    GLuint ms_fbo = 0, ms_color = 0, ms_depth = 0;
    u32 ms_w = 0, ms_h = 0;
    bool ms_active = false, ms_dirty = false;
    bool color_none = false;   // fbo draws with no colour buffer (glDrawBuffers GL_NONE): see color_writes
    // Uniform colour clear tracking: when true, every pixel of the active colour attachment equals clean_color,
    // so repeated identical colour-only clears (e.g. 3x/frame zero-draw clears splitting the 4x MSAA main pass)
    // can be elided before bind_target().
    bool clean_clear = false, clean_ms = false;
    u32 clean_color = 0;
    u32 main_ea = 0, pitch = 0;   // colour buffer in main memory: written back to guest memory (the CPU reads it)
    bool wb_dirty = false, wb_pending = false;   // drawn since the last readback / readback in flight in wb_pbo
    u32 wb_done = 0;
    GLuint wb_pbo = 0;
    // WebGL: readbacks in flight, oldest first (wb_ring[wb_head]); wb_pending = wb_count != 0. Each slot keeps the
    // destination it was issued for, so a resize or remap never writes a picture to the wrong place.
    struct WbSlot { GLuint pbo = 0; GLsync fence = nullptr; u32 ea = 0, pitch = 0, w = 0, h = 0, bytes = 0; u64 frame = 0; bool b8 = false; };
    static constexpr u32 WB_SLOTS = 3;
    WbSlot wb_ring[WB_SLOTS];
    u32 wb_head = 0, wb_count = 0;
};
constexpr u32 MAIN_SURFACE_KEY = 0x80000000;   // g_surfaces key bit for main-memory colour buffers
struct DepthSurface {
    u32 offset = 0, width = 0, height = 0;
    float scale_x = 1, scale_y = 1;   // (those of the colour targets it is used with)
    GLuint tex = 0;
    u64 write_seq = 0;   // g_write_seq of the last draw/clear that wrote it
};
// draws and clears are numbered; a colour and a depth surface at the same offset are told apart by which one was
// written last (a depth-only pass also creates an unwritten colour surface at its offset)
u64 g_write_seq = 0;
u64 g_square_write_seq = 0;
// sRGB output (SHADER_PACKER 0x1FEC bit 0): colour surfaces are sRGB textures, so with GL_FRAMEBUFFER_SRGB the GPU
// encodes and blends in linear space as the RSX does (encoding in the shader broke additive passes: the menu video
// composites its planes with ONE/ONE blending and came out washed out and magenta). Clears, blits and readbacks
// move raw values: conversion off for them.
void srgb_write([[maybe_unused]] bool on) {
}   // g_write_seq of the last colour write to a square target (cube faces are square)
DepthSurface* g_cur_depth = nullptr;
std::unordered_map<u32, Surface> g_surfaces;      // keyed by local-memory offset of colour buffer A
std::unordered_map<u32, DepthSurface> g_depths;   // keyed by local-memory offset of the zeta buffer
// profiling: microseconds per frame section (reported every 120 frames by flip())

// texture binding state, tracked so draws can skip redundant binds and wrap-mode changes
u32 g_active_unit = 0;
GLuint g_bound_tex[21] = {};
GLuint g_bound_cube[16] = {};
std::unordered_map<GLuint, std::pair<GLsizei, GLsizei>> g_texture_sizes;
struct TexParamSlot {
    u32 addr = 0;
    u64 filter = 0;
    GLint max_level = 0;
    u32 seq = 1;
    bool wrap_set = false, filter_set = false;
};
// keyed by texture name, erased with the texture: a vector indexed by name grew with every GL object ever created
// (emscripten never reuses names, one counter for buffers, VAOs, fences and textures), 32 bytes each, ~3.4 MB a minute
// of racing; its doubling reallocations ended long sessions in OOM (live, 41-60 min in)
std::unordered_map<GLuint, TexParamSlot> g_tex_params;
inline TexParamSlot& tex_param_slot(GLuint t) { return g_tex_params[t]; }
bool g_parallel_compile = false;
GLuint g_cur_vbo = 0, g_cur_ibo = 0, g_cur_vao = 0;
u32 g_tex_evict_epoch = 1;
std::vector<float> g_vtx_scratch;
inline void bind_vao(GLuint v) {
    if (g_cur_vao == v) return;
    glBindVertexArray(v);
    g_cur_vao = v;
    if (g_gl_profile) g_gl_cache_calls.vao++;
}
inline void bind_vbo(GLuint b) {
    if (g_cur_vbo == b) return;
    glBindBuffer(GL_ARRAY_BUFFER, b);
    g_cur_vbo = b;
    if (g_gl_profile) g_gl_cache_calls.vbo++;
}
inline void bind_ibo(GLuint b) {
    if (g_cur_ibo != b) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b); g_cur_ibo = b; }
}
std::unordered_set<GLuint> g_vao_dead_mark;   // (a set: names never repeat, a name-indexed array only grew)
u32 g_vao_dead_count = 0;
std::vector<GLuint> g_dead_ibos_batch;
inline void mark_vao_dead(GLuint b) {
    if (g_vao_dead_mark.insert(b).second) g_vao_dead_count++;
}
inline bool is_vao_dead(GLuint b) {
    return g_vao_dead_mark.count(b) != 0;
}
void idx_free_web(u32 off) {
    if (off != ~0u && off != 0) {
        GLuint b = (GLuint)off;
        if (g_cur_ibo == b) g_cur_ibo = 0;
        mark_vao_dead(b);
        g_dead_ibos_batch.push_back(b);
    }
}
struct WebVaoSlot {
    GLuint vao = 0, ibo = 0;
    u32 active = 0, enabled = 0, stamp = 0;
    GLuint buf[16] = {};
    GLintptr off[16] = {};
};
WebVaoSlot g_web_vaos[8192];   // 4096 sets x 2 ways for static/region VBOs (streamed g_vbo draws stay on g_vao)
u32 g_web_vao_tick = 1;
u32 g_vp_dirty_lo = 468, g_vp_dirty_hi = 0;   // dirty slot range of vp_consts for O(1) UBO upload
void active_unit(u32 u) {
    if (g_active_unit != u) { glActiveTexture(GL_TEXTURE0 + u); g_active_unit = u; }
}
void bind_tex2d(GLuint t) {
    if (g_bound_tex[g_active_unit] == t) return;
    glBindTexture(GL_TEXTURE_2D, t);
    g_bound_tex[g_active_unit] = t;
    if (g_gl_profile) g_gl_cache_calls.texture++;
}
// Keep level-zero dimensions for the WebGL texture dump path.
void define_tex2d(GLint level, GLint format, GLsizei w, GLsizei h, GLenum pixels, GLenum type, const void* data) {
    if (!level) g_texture_sizes.insert_or_assign(g_bound_tex[g_active_unit], std::pair{w, h});
    glTexImage2D(GL_TEXTURE_2D, level, format, w, h, 0, pixels, type, data);
}

void delete_tex(GLuint* t) {
    g_texture_sizes.erase(*t);
    for (GLuint& b : g_bound_tex) if (b == *t) b = 0;
    g_tex_params.erase(*t);
    glDeleteTextures(1, t);
}

std::map<u32, u32> g_frame_targets;   // debug (F1CE_FLIP_LOG): draws + clears per target in the current frame
const char* flip_log_env() { static const char* v = getenv("F1CE_FLIP_LOG"); return v; }

// GL state last set by bind_target / apply_state / draw, so unchanged state costs no driver calls; code that changes
// it directly clears the matching flag
bool g_tgt_valid = false, g_state_valid = false;
GLuint g_cur_prog = 0;

// colour buffers whose offset is currently used at another size (the game renders a 256x128 and a 1280x720 target
// at the same offset every frame): swapped back in instead of reallocated
std::unordered_map<u64, Surface> g_surface_spares;
// bumped when a surface or depth buffer appears, is reallocated or changes between stale and current: the per-unit
// texture memo of draw() is valid only within one epoch (and one frame)
u32 g_surf_epoch = 0;   // bumped when a surface or depth buffer changes

void write_back_pending(Surface* s, bool force = false);
bool resolve_ms(Surface& s);

Surface* get_surface(u32 offset, u32 w, u32 h, u32 fmt) {
    // every draw asks for its target: the last one is kept (map nodes never move and are never erased)
    static Surface* last = nullptr;
    static u32 last_off = ~0u;
    if (last && last_off == offset && last->tex && last->width == w && last->height == h) {
        last->last_use = g_frame;
        return last;
    }
    Surface& s = g_surfaces[offset];
    if (s.tex && (s.width != w || s.height != h)) {
        auto size_key = [&](u32 sw, u32 sh) { return ((u64)offset << 32) | ((u64)sw << 16) | sh; };
        Surface old = s;
        if (old.ms_dirty) resolve_ms(old);
        if (old.main_ea && old.wb_pending) write_back_pending(&old, true);   // (its readbacks must not land in the spare)
        auto it = g_surface_spares.find(size_key(w, h));
        if (it != g_surface_spares.end()) { s = it->second; g_surface_spares.erase(it); } else s = Surface{};
        g_surface_spares[size_key(old.width, old.height)] = old;
        g_surf_epoch++;
    }
    if (!s.tex) {
        flush_pass();
        g_surf_epoch++;
        s.offset = offset; s.width = w; s.height = h; s.format = fmt;
        s.scale_x = (offset & MAIN_SURFACE_KEY) ? 1 : target_scale_x(w, h);
        s.scale_y = (offset & MAIN_SURFACE_KEY) ? 1 : target_scale_y(w, h);
        glGenTextures(1, &s.tex);
        bind_tex2d(s.tex);
        define_tex2d(0, COLOR_SURFACE_FORMAT, scaled(w, s.scale_x), scaled(h, s.scale_y), GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        // sampled raw: the TEXTURE_ADDRESS gamma bits decide the decode (in the shader)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (!s.fbo) glGenFramebuffers(1, &s.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
        g_tgt_valid = false;
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.tex, 0);
        // Clear newly allocated render targets so recycled/resized HDR/exposure buffers never flash uninitialized white.
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        s.clean_clear = true;
        s.clean_ms = false;
        s.clean_color = 0;
        g_state_valid = false;
        LOG_I("rsx: surface %08x %ux%u fmt %x", offset, w, h, fmt);
    }
    s.last_use = g_frame;
    last = &s;
    last_off = offset;
    return &s;
}

std::vector<u32> g_ms_surfaces;   // offsets of surfaces with multisampled storage
// samples of the targets the game renders antialiased (surface format bits 12-15; the RSX uses 4):
// F1CE_MSAA=2/4/8 (roadmap step 3, more samples smooth the edges further)
GLsizei msaa_samples() {
    static const GLsizei v = [] {
        const char* e = getenv("F1CE_MSAA");
        int x = e ? atoi(e) : 4;
        GLint mx = 4;
        glGetIntegerv(0x8D57 /*GL_MAX_SAMPLES*/, &mx);
        return (GLsizei)std::clamp(x == 2 || x == 4 || x == 8 || x == 16 ? x : 4, 1, (int)mx);
    }();
    return v;
}

// F1CE_MSAA=1: antialiasing off (the launcher's "Off"); F1CE_NO_MSAA: the same, debug name
bool msaa_off() {
    static const bool v = (getenv("F1CE_NO_MSAA") && atoi(getenv("F1CE_NO_MSAA")) != 0) || (getenv("F1CE_MSAA") && atoi(getenv("F1CE_MSAA")) == 1);
    return v;
}

GLuint ensure_ms(Surface* s) {
    if (!s->ms_fbo || s->ms_w != s->width || s->ms_h != s->height) {
        flush_pass();
        if (!s->ms_fbo) {
            glGenFramebuffers(1, &s->ms_fbo);
            glGenRenderbuffers(1, &s->ms_color);
            glGenRenderbuffers(1, &s->ms_depth);
            g_ms_surfaces.push_back(s->offset);
            LOG_I("rsx: surface %08x %ux%u is antialiased: %ux multisampled", s->offset, s->width, s->height, msaa_samples());
        }
        glBindRenderbuffer(GL_RENDERBUFFER, s->ms_color);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, msaa_samples(), COLOR_SURFACE_FORMAT, (GLsizei)(scaled(s->width, s->scale_x)), (GLsizei)(scaled(s->height, s->scale_y)));
        glBindRenderbuffer(GL_RENDERBUFFER, s->ms_depth);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, msaa_samples(), GL_DEPTH24_STENCIL8, (GLsizei)(scaled(s->width, s->scale_x)), (GLsizei)(scaled(s->height, s->scale_y)));
        glBindFramebuffer(GL_FRAMEBUFFER, s->ms_fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s->ms_color);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s->ms_depth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) LOG_W("GL: incomplete MSAA FBO %08x", s->offset);
        {   // the sample count the driver actually allocated (it may clamp the request)
            GLint actual_samples = 0;
            glGetIntegerv(0x80A9 /*GL_SAMPLES*/, &actual_samples);
            LOG_W("rsx: surface %08x %ux%u physical %ux%u MSAA GL_SAMPLES=%d (req %d)", s->offset, s->width, s->height,
                  (unsigned)scaled(s->width, s->scale_x), (unsigned)scaled(s->height, s->scale_y), (int)actual_samples, (int)msaa_samples());
        }
        s->ms_w = s->width; s->ms_h = s->height;
        g_tgt_valid = false;
    }
    return s->ms_fbo;
}

// A target never written in colour (the sun shadow maps 03060000 / 03860000: depth with the colour mask at 0) draws
// with no colour buffer: on tiled GPUs (Apple, through ANGLE's Metal backend) its unused colour attachment was loaded
// and stored with every pass. The first colour write (draw or clear) gives it back for good. s->fbo is bound.
void color_writes(Surface* s, bool colour) {
    if (s->ms_active) return;   // ms_fbo is bound, not s->fbo; resolve_ms() calls color_back() on s->fbo
    const bool none = !colour && !s->write_seq;
    if (none == s->color_none) return;
    flush_pass(5);   // (the draws batched so far keep the buffers they were made with)
    const GLenum b = none ? GL_NONE : GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b);
    s->color_none = none;
    static u32 logged = 0;
    if (logged++ < 24) LOG_I("rsx: surface %08x %ux%u colour buffer %s", s->offset, s->width, s->height, none ? "off (depth only)" : "on");
}
// before a blit into s->fbo (bound as the draw framebuffer)
void color_back(Surface& s) {
    if (!s.color_none) return;
    const GLenum b = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b);
    s.color_none = false;
}

u64 g_pr_blits[4] = {};   // F1CE_PASS_REUSE=1: blits by origin (0 resolve_ms, 1 cube, 2 method_2d, 3 present)
// resolves a multisampled surface into its texture (and its zeta texture); true if the framebuffer binding changed
bool resolve_ms(Surface& s) {
    if (!s.ms_fbo || !s.ms_dirty) return false;
    flush_pass(5);
    srgb_write(false);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s.ms_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s.fbo);
    if (s.want_depth != s.attached_depth) {
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, s.want_depth, 0);
        s.attached_depth = s.want_depth;
    }
    color_back(s);
    GLint pw = (GLint)(scaled(s.width, s.scale_x)), ph = (GLint)(scaled(s.height, s.scale_y));
    // Depth only: on ANGLE D3D11 (Windows) a multisampled blit with GL_STENCIL_BUFFER_BIT takes Blit11::resolveStencil +
    // copyDepthStencilImpl, which map the whole depth surface to the CPU twice (two GPU<->CPU syncs per resolve, on every
    // target switch). Without it the resolve stays on the GPU (resolveDepth + copyDepth). F1CE_RESOLVE_STENCIL=1 restores it.
    static const bool stencil = getenv("F1CE_RESOLVE_STENCIL") != nullptr;
    glBlitFramebuffer(0, 0, pw, ph, 0, 0, pw, ph,
                      GL_COLOR_BUFFER_BIT | (s.attached_depth ? GL_DEPTH_BUFFER_BIT | (stencil ? GL_STENCIL_BUFFER_BIT : 0) : 0), GL_NEAREST);
    g_pr_blits[0]++;
    s.ms_dirty = false;
    g_tgt_valid = false;
    return true;
}
// before a surface texture (colour, or a zeta texture attached to an antialiased target) is read
bool resolve_for(GLuint tex) {
    bool changed = false;
    for (u32 off : g_ms_surfaces) {
        auto it = g_surfaces.find(off);
        if (it != g_surfaces.end() && (it->second.tex == tex || it->second.attached_depth == tex || it->second.want_depth == tex))
            changed |= resolve_ms(it->second);
    }
    return changed;
}
bool resolve_all_ms() {
    bool changed = false;
    for (u32 off : g_ms_surfaces) {
        auto it = g_surfaces.find(off);
        if (it != g_surfaces.end()) changed |= resolve_ms(it->second);
    }
    return changed;
}

DepthSurface* get_depth(u32 offset, u32 w, u32 h) {
    static DepthSurface* last = nullptr;   // (as get_surface: the last zeta buffer, a map lookup per draw saved)
    static u32 last_off = ~0u;
    DepthSurface& d = (last && last_off == offset) ? *last : g_depths[offset];
    last = &d;
    last_off = offset;
    if (d.tex && (d.width < w || d.height < h || d.scale_x != target_scale_x(w, h) || d.scale_y != target_scale_y(w, h))) {
        delete_tex(&d.tex);
        d.tex = 0;
    }
    if (!d.tex) {
        g_surf_epoch++;
        d.offset = offset; d.width = w; d.height = h;
        d.scale_x = target_scale_x(w, h); d.scale_y = target_scale_y(w, h);
        glGenTextures(1, &d.tex);
        bind_tex2d(d.tex);
        define_tex2d(0, GL_DEPTH24_STENCIL8, scaled(w, d.scale_x), scaled(h, d.scale_y), GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        LOG_I("rsx: depth surface %08x %ux%u", offset, w, h);
    }
    return &d;
}

void rgba_to_bgra(u32* pixels, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const u32 v = pixels[i];
        pixels[i] = (v & 0xFF00FF00u) | ((v & 0xFFu) << 16) | ((v >> 16) & 0xFFu);
    }
}

bool read_texture_bgra(GLuint texture, GLsizei w, GLsizei h, u32* dst) {
    static GLuint fbo = 0;
    if (!fbo) glGenFramebuffers(1, &fbo);
    GLint previous = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    const bool readable = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (readable) {
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
        rgba_to_bgra(dst, size_t(w) * h);
    }
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, previous);
    return readable;
}

void read_pixels_bgra(GLint x, GLint y, GLsizei w, GLsizei h, u32* dst) {
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    rgba_to_bgra(dst, size_t(w) * h);
}

// debug: writes surface `off` to frame_s<off><tag>_<frame>_WxH.argb (top row first, BGRA bytes)
void dump_surface(u32 off, const char* tag) {
    auto it = g_surfaces.find(off);
    if (it == g_surfaces.end() || !it->second.tex) return;
    Surface& sf = it->second;
    resolve_ms(sf);
    const u32 pw = scaled(sf.width, sf.scale_x), ph = scaled(sf.height, sf.scale_y);   // (physical size)
    std::vector<u32> px((size_t)pw * ph), fl(px.size());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, sf.fbo);
    srgb_write(false);
    read_pixels_bgra(0, 0, pw, ph, px.data());
    for (u32 y = 0; y < ph; y++)
        memcpy(&fl[(size_t)y * pw], &px[(size_t)(ph - 1 - y) * pw], pw * 4);
    char name[96];
    snprintf(name, sizeof(name), "frame_s%08x%s_%05llu_%ux%u.argb", off, tag, (unsigned long long)g_frame, pw, ph);
    if (FILE* f = fopen(name, "wb")) { fwrite(fl.data(), 4, fl.size(), f); fclose(f); }
}

// copies a main-memory colour buffer (A8R8G8B8) back to guest memory, top row first
// px: the read pixels, bottom row first, BGRA; written to ea with the pitch the surface had when they were read
void write_back_pixels(Surface* s, const u32* px, u32 ea, u32 pitch, u32 w, u32 h, bool b8) {
    if (!pitch) pitch = w * 4;
    u64 span = h ? (u64)(h - 1) * pitch + (u64)w * (b8 ? 1u : 4u) : 0;   // b8: one byte (blue) per pixel
    if (span <= 0xFFFFFFFFull && guest_write_ok(ea, (u32)span, "RSX surface writeback")) {
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                u32 v = px[(size_t)(h - 1 - y) * w + x];
                if (b8) st8(ea + y * pitch + x, (u8)v);
                else st32(ea + y * pitch + x * 4, v);
            }
    }
    if (s->local_wb && s->sig_bytes) s->mem_sig = mem_fingerprint(s->main_ea, s->sig_bytes);   // not a CPU write
    if (h == 1 && s->wb_done % 300 == 0) {   // the per-car lighting table (diagnostics), every 300th readback
        std::string t;
        for (u32 x = 0; x < std::min(w, 24u); x++) { char b[12]; snprintf(b, sizeof(b), " %08x", ld32(ea + x * 4)); t += b; }
        LOG_I("rsx: lighting table %08x:%s", ea, t.c_str());
    }
}
// WebGL: main-memory colour buffers are read into a ring of 3 pixel buffers, each fenced. getBufferSubData on a buffer
// whose readPixels the GPU has not finished waits for it (24.4 ms per frame on the lighting tables, 74% of the frame's
// WebGL time on an M5, 2026-12-06); polled here (getSyncParameter, never waits) and copied to guest memory once its
// fence signalled, when Chromium serves it from its shadow copy. Only the newest finished picture is copied: older ones
// would be overwritten. force (the surface is resized away): the newest in flight is copied now, waiting for it.
void write_back_pending(Surface* s, bool force) {
    if (!s->wb_count) return;
    auto slot = [s](u32 n) -> Surface::WbSlot& { return s->wb_ring[(s->wb_head + n) % Surface::WB_SLOTS]; };
    u32 done = 0;
    for (; done < s->wb_count; done++) {   // fences signal in issue order: stop at the first one still running
        GLint st = GL_UNSIGNALED;
        glGetSynciv(slot(done).fence, GL_SYNC_STATUS, 1, nullptr, &st);
        if (st != GL_SIGNALED) break;
    }
    if (force) done = s->wb_count;
    else if (!done && g_frame - slot(0).frame > 30) {   // liveness: a fence the browser never reports (backgrounded tab)
        static bool said = false;
        if (!said) { said = true; LOG_W("rsx: readback fence of %08x unsignalled after 30 frames: read anyway", s->main_ea); }
        done = 1;
    }
    if (!done) return;
    const Surface::WbSlot& sl = slot(done - 1);
    static std::vector<u32> pixels;
    pixels.resize(size_t(sl.w) * sl.h);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, sl.pbo);
    // rsi-allow: GPU-02 (3-slot PBO ring; only reads after GL_SIGNALED fence check above)
    glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)sl.bytes, pixels.data());
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    rgba_to_bgra(pixels.data(), pixels.size());
    write_back_pixels(s, pixels.data(), sl.ea, sl.pitch, sl.w, sl.h, sl.b8);
    for (u32 n = 0; n < done; n++) { glDeleteSync(slot(n).fence); slot(n).fence = nullptr; }
    s->wb_head = (s->wb_head + done) % Surface::WB_SLOTS;
    s->wb_count -= done;
    s->wb_pending = s->wb_count != 0;
    s->wb_done++;
}
u64 g_wb_drained_frame = ~0ull;
void drain_pending_writebacks() {
    if (g_wb_drained_frame == g_frame) return;
    g_wb_drained_frame = g_frame;
    for (auto& [k, sf] : g_surfaces)
        if (sf.main_ea && sf.wb_pending) write_back_pending(&sf);
}
void write_back_start(Surface* s) {
    if (!s->wb_dirty) return;
    flush_pass();
    // 1-row lighting/exposure LUTs (32x1): reading at ~15 Hz (every 4 frames) is visually identical while keeping the
    // 3-slot fenced PBO ring far ahead of GPU completion so getBufferSubData runs on an empty command buffer.
    static const u32 rb_every = [] {
        const char* e = getenv("F1CE_READBACK_EVERY");
        int v = e ? atoi(e) : 4;
        return (u32)(v < 1 ? 1 : v);
    }();
    if (s->height == 1 && rb_every > 1 && s->wb_done > 0 && (g_frame % rb_every) != 0) {
        s->wb_dirty = false;
        return;
    }
    // every sampled frame is read back while a ring slot is free; with all 3 in flight wb_dirty stays set and the next
    // flip tries again (never waits for the GPU)
    if (s->wb_count == Surface::WB_SLOTS) return;
    Surface::WbSlot& sl = s->wb_ring[(s->wb_head + s->wb_count) % Surface::WB_SLOTS];
    const u32 bytes = s->width * s->height * 4;
    if (!sl.pbo) glGenBuffers(1, &sl.pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, sl.pbo);
    if (sl.bytes != bytes) glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)bytes, nullptr, GL_STREAM_READ);   // (the slot's last read is done)
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fbo);
    srgb_write(false);
    glReadPixels(0, 0, s->width, s->height, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    sl.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    sl.ea = s->main_ea; sl.pitch = s->pitch; sl.w = s->width; sl.h = s->height; sl.bytes = bytes;
    sl.frame = g_frame; sl.b8 = (s->format & 0x1F) == 9;
    s->wb_count++;
    s->wb_dirty = false;
    s->wb_pending = true;
}

// binds the current colour surface A (+ zeta buffer) as render target; returns it (or null if unsupported)
Surface* bind_target() {
    drain_pending_writebacks();
    u32 fmt = reg(0x0208);
    u32 w = reg(0x0200) >> 16, h = reg(0x0204) >> 16;
    if (!w || !h) return nullptr;
    // colour buffer in main memory (e.g. small lighting lookup tables that the CPU reads back each frame)
    bool main = reg(0x0194) == CTX_MAIN;
    if (!main && reg(0x0194) != CTX_LOCAL) return nullptr;
    Surface* s = get_surface(main ? (reg(0x0210) | MAIN_SURFACE_KEY) : reg(0x0210), w, h, fmt);
    static const bool flip_log = flip_log_env() != nullptr;
    if (flip_log) g_frame_targets[s->offset]++;   // (a std::map insert per draw otherwise)
    if (!main && (s->stale || s->sig_checked != g_frame)) {   // rendered: the surface is the current content again
        s->sig_bytes = std::max(1u, reg(0x020C) & 0xFFFF) * h;
        s->mem_sig = mem_mark_rendered(location_to_ea(reg(0x0210), false), s->sig_bytes);
        s->sig_checked = g_frame;
        if (s->stale) g_surf_epoch++;
        s->stale = false;
    }
    if (main) {
        if (!s->main_ea) LOG_I("rsx: main-memory render target io %08x %ux%u fmt %x (written back after draws)", reg(0x0210), w, h, fmt);
        s->main_ea = io_offset_to_ea(reg(0x0210));
        s->pitch = reg(0x020C) & 0xFFFF;
    } else {
        // experiment (F1CE_WB_LOCAL): small local-memory colour targets are also written back to guest memory, for
        // code that reads rendered results straight from video memory
        static const bool wb_local = getenv("F1CE_WB_LOCAL") != nullptr;
        if (wb_local && w * h <= 640 * 360) {
            if (!s->main_ea) LOG_I("rsx: local render target %08x %ux%u fmt %x written back", reg(0x0210), w, h, fmt);
            s->main_ea = location_to_ea(reg(0x0210), false);
            s->pitch = reg(0x020C) & 0xFFFF;
            s->local_wb = true;
        }
    }
    static GLuint bound_fbo;
    static bool bound_hud;
    static u32 bound_w, bound_h, bound_sc0, bound_sc1;
    GLuint depth = 0;
    g_cur_depth = nullptr;
    // Depth at the colour target's own address: the game means one of the two. Post passes write colour with the depth
    // test off (no depth needed); the sun shadow maps (03060000 / 03860000, 1024x2048) write depth with the colour mask
    // at 0. Dropping the depth there left the shadow maps empty: asphalt and cars drew fully shadowed (0.5x).
    if (!main && ((fmt >> 5) & 7) && reg(0x0198) == CTX_LOCAL && (reg(0x0214) != reg(0x0210) || reg(0x0324) == 0)) {   // SET_SURFACE_ZETA_OFFSET
        g_cur_depth = get_depth(reg(0x0214), w, h);
        depth = g_cur_depth->tex;
    }
    s->ms_active = !main && ((fmt >> 12) & 0xF) && !msaa_off();
    s->want_depth = depth;
    if (g_cur_depth) s->ms_depth_offset = g_cur_depth->offset;
    // Multisampled targets draw into ms_fbo (which owns ms_depth); defer s->fbo depth attachment to resolve_ms()
    // so switching depth on/off mid-frame does not bind s->fbo + call framebufferTexture2D twice per frame.
    bool fbo_bound_here = false;
    if (!s->ms_active && depth != s->attached_depth) {
        flush_pass();
        glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        g_tgt_valid = false;
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
        s->attached_depth = depth;
        fbo_bound_here = true;
    }
    GLuint fb = s->ms_active ? ensure_ms(s) : s->fbo;
    const bool hud = hud_draw(s->offset, reg(0x0310) & 1, reg(0x0A74) & 1);
    if (g_tgt_valid && bound_fbo == fb && bound_w == w && bound_h == h && bound_sc0 == reg(0x08C0) && bound_sc1 == reg(0x08C4) && bound_hud == hud)
        return s;
    flush_pass((!g_tgt_valid || bound_fbo != fb) ? 0u : ((bound_hud != hud || bound_w != w || bound_h != h) ? 8u : 9u));
    if ((!g_tgt_valid || bound_fbo != fb) && !(fbo_bound_here && fb == s->fbo)) glBindFramebuffer(GL_FRAMEBUFFER, fb);
    float kx = s->scale_x, ky = s->scale_y, ox = 0, oy = 0;
    if (hud) {
        float vw, vh;
        hud_rect(scaled(w, kx), scaled(h, ky), &ox, &oy, &vw, &vh);
        kx = vw / w; ky = vh / h;
    }
    glViewport((GLint)ox, (GLint)oy, (GLsizei)scaled(w, kx), (GLsizei)scaled(h, ky));
    u32 sx = reg(0x08C0) & 0xFFFF, sw = reg(0x08C0) >> 16, sy = reg(0x08C4) & 0xFFFF, sh = reg(0x08C4) >> 16;
    if (sw && sh && (sw < 4096 && sh < 4096)) {
        glEnable(GL_SCISSOR_TEST);
        const GLint x0 = scaled_s(sx, kx), y0 = scaled_s((s32)h - (s32)(sy + sh), ky);
        glScissor(x0 + (GLint)ox, y0 + (GLint)oy, scaled_s(sx + sw, kx) - x0, scaled_s((s32)h - (s32)sy, ky) - y0);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    g_tgt_class = s->ms_active ? 2 : depth ? 1 : 0;
    bound_fbo = fb; bound_w = w; bound_h = h; bound_sc0 = reg(0x08C0); bound_sc1 = reg(0x08C4); bound_hud = hud;
    g_tgt_valid = true;
    return s;
}

// ------------------------------------------------------------------ shaders
GLuint compile(GLenum type, const std::string& src) {
    GLuint sh = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(sh, 1, &p, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        LOG_E("GL shader compile error:\n%s\n--- source ---\n%s", log, src.c_str());
    }
    return sh;
}


struct Program {
    GLuint prog = 0;
    bool uses_vtex = false;   // the vertex program fetches from vertex textures
    u32 c_ver = 0;   // vp_ver when C[] was last uploaded to this program
    u64 fh = 0;      // fragment program hash (fp_<hash>.glsl with F1CE_DUMP_SHADERS)
    u64 vh = 0;      // vertex program hash
    u32 tex_used = 0;   // texture units the fragment program samples
    int seen = 0;    // draw log counter (replaces per-draw unordered_map lookup)
    std::shared_ptr<struct CompileJob> job;   // background link in progress (draws are skipped until done)
    GLint loc_c = -1, loc_fc = -1, loc_scale = -1, loc_offset = -1, loc_surface = -1, loc_alpha = -1, loc_fog = -1;
    GLint loc_tex[16];
    GLint loc_lod_bias = -1;
    float u_lod_bias[16] = {};
    bool linking = false;          // link issued without waiting (KHR_parallel_shader_compile); draws skipped until done
    bool compact_vc = false;       // true when VP uses compact 26-slot VC UBO (binding 0)
    u64 polled_frame = ~0ull;      // frame of the last completion query (one per program per frame)
    double issued_ms = 0;          // when the link was issued (latency log)
    u32 scene = ~0u;               // the last scene it was drawn in (rsx_common.h TagRecord)
    GLint loc_flip = -1, loc_depth = -1, loc_tex_scale = -1, loc_remap = -1, loc_va = -1, loc_res_scale = -1, loc_ui_clamp = -1;
    float u_res[2] = {-1, -1}, u_ui = -1;
    int u_va[16];   // last uploaded u_va (vertex pulling)
    // last uploaded uniform values (uploads are skipped when unchanged); NaN-filled so the first upload happens
    float u_scale[4], u_offset[4], u_surface[4], u_alpha[4], u_fog[4], u_flip[16], u_tex_scale[32], u_depth[16], u_remap[16];
    std::vector<float> u_fc;
    Program() { memset(&u_scale, 0xFF, (char*)(&u_remap + 1) - (char*)&u_scale); memset(u_va, 0xFF, sizeof(u_va)); }
};
// uploads a uniform when its value differs from the program's cached copy
const bool g_no_state_cache = getenv("F1CE_NO_STATE_CACHE") != nullptr;   // debug: send all GL state every draw
template <size_t N> void uniform_cached(GLint loc, float (&cache)[N], const float* v, void (*up)(GLint, GLsizei, const GLfloat*), GLsizei count) {
    if (loc < 0 || (!g_no_state_cache && memcmp(cache, v, sizeof(cache)) == 0)) return;
    memcpy(cache, v, sizeof(cache));
    up(loc, count, v);
    if (g_gl_profile) g_gl_cache_calls.uniform++;
}
std::unordered_map<u64, Program> g_programs;
std::unordered_map<u64, std::pair<GLuint, FPInfo>> g_fp_cache;   // fp hash -> shader (compiled on first link)
struct VPEntry { GLuint sh = 0; std::string glsl; bool compact_vc = false; };
std::unordered_map<u64, VPEntry> g_vp_cache;

u64 g_compile_us = 0, g_compiled = 0, g_cache_hits = 0, g_preload_hits = 0;

u64 g_start_us = 0;   // first flip

// uniform locations and sampler units of a linked program
void setup_program(Program& p) {
    glUseProgram(p.prog);
    g_cur_prog = p.prog;
    GLuint vcd = glGetUniformBlockIndex(p.prog, "VC_D");
    if (vcd != GL_INVALID_INDEX) glUniformBlockBinding(p.prog, vcd, 0);
    GLuint vcp = glGetUniformBlockIndex(p.prog, "VC_P");
    if (vcp != GL_INVALID_INDEX) glUniformBlockBinding(p.prog, vcp, 1);
    GLuint vcf = glGetUniformBlockIndex(p.prog, "VC_FULL");
    if (vcf != GL_INVALID_INDEX) glUniformBlockBinding(p.prog, vcf, 2);
    p.loc_lod_bias = glGetUniformLocation(p.prog, "u_lod_bias[0]");
    if (!g_vc_ubo)
    p.loc_c = glGetUniformLocation(p.prog, "C");
    p.loc_fc = glGetUniformLocation(p.prog, "FC");
    p.loc_scale = glGetUniformLocation(p.prog, "u_vp_scale");
    p.loc_offset = glGetUniformLocation(p.prog, "u_vp_offset");
    p.loc_surface = glGetUniformLocation(p.prog, "u_surface");
    p.loc_alpha = glGetUniformLocation(p.prog, "u_alpha_test");
    if (GLint l = glGetUniformLocation(p.prog, "u_prog_id"); l >= 0) { float id[2] = {(p.prog & 255) / 255.0f, (p.prog >> 8) / 255.0f}; glUniform2fv(l, 1, id); }
    p.loc_fog = glGetUniformLocation(p.prog, "u_fog");
    p.loc_flip = glGetUniformLocation(p.prog, "u_tex_flip");
    p.loc_tex_scale = glGetUniformLocation(p.prog, "u_tex_scale");
    p.loc_depth = glGetUniformLocation(p.prog, "u_tex_depth");
    p.loc_remap = glGetUniformLocation(p.prog, "u_remap");
    if (g_vpull && p.compact_vc) {
        p.loc_va = glGetUniformLocation(p.prog, "u_va[0]");
        GLint l = glGetUniformLocation(p.prog, "u_vertices");
        if (l >= 0) glUniform1i(l, 20);
    }
    p.loc_res_scale = glGetUniformLocation(p.prog, "u_res_scale");
    p.loc_ui_clamp = glGetUniformLocation(p.prog, "u_ui_clamp");
    for (int i = 0; i < 16; i++) {
        char n[8];
        snprintf(n, sizeof(n), "tex%d", i);
        p.loc_tex[i] = glGetUniformLocation(p.prog, n);
        if (p.loc_tex[i] >= 0) glUniform1i(p.loc_tex[i], i);
    }
    for (int i = 0; i < 4; i++) {   // vertex textures on GL units 16..19
        char n[8];
        snprintf(n, sizeof(n), "vtex%d", i);
        GLint l = glGetUniformLocation(p.prog, n);
        if (l >= 0) { glUniform1i(l, 16 + i); p.uses_vtex = true; }
    }
}

u32 g_vp_gen = 1;   // bumped by every write to vp_words: the vertex program hash of the last draw stays valid until then
// a program whose link was issued by get_program: true once the browser finished it (then set up for drawing).
// Critical passes (fullscreen post-process, exposure/luminance, lighting LUTs, UI) link synchronously so they never
// drop a frame and leave blown-out/white buffers on screen.
bool program_linked(Program& p, bool critical = false) {
    static u64 setup_frame = ~0ull;
    static int setups = 0;
    if (setup_frame != g_frame) { setup_frame = g_frame; setups = 0; }
    if (!critical) {
        if (setups >= 16) return false;   // cap non-critical program setups per frame
        if (p.polled_frame == g_frame) return false;
        p.polled_frame = g_frame;
        GLint done = 1;
        if (g_parallel_compile) glGetProgramiv(p.prog, 0x91B1 /*GL_COMPLETION_STATUS_KHR*/, &done);
        if (!done) return false;
    }
    p.linking = false;
    if (!critical) setups++;
    GLint ok = 0;
    const double tq = emscripten_get_now();
    glGetProgramiv(p.prog, GL_LINK_STATUS, &ok);
    static u32 n = 0, n_crit = 0;
    static double wait_ms = 0, crit_ms = 0, crit_max = 0;
    if (critical) { const double w = emscripten_get_now() - tq; n_crit++; crit_ms += w; crit_max = std::max(crit_max, w); }
    wait_ms += emscripten_get_now() - p.issued_ms;
    if (++n % 50 == 0) LOG_W("rsx: %u programs linked in the background, %.0f ms from issue to ready on average; %u linked on the draw (critical), waited %.0f ms (max %.0f)",
                             n, wait_ms / 50, n_crit, crit_ms, crit_max), wait_ms = 0;
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(p.prog, sizeof(log), nullptr, log);
        LOG_E("GL link error: %s", log);
        glDeleteProgram(p.prog);
        p.prog = 0;
        return false;
    }
    setup_program(p);
    return true;
}
// Program prelink (WebGL). A race scene draws ~110 programs it never drew before in its first frames, and the draws of
// a program are skipped (critical passes wait) until ANGLE/Metal has compiled and linked it: 50-150 ms each, queued, so
// the Grid setup scene had a 340 ms first frame and 5 more frames over 50 ms (2026-12-05, the Air). The program
// database (rsx_common.cpp db_record: the microcode of every pair drawn, kept in IndexedDB with the saves; a first visit
// starts from the site's shader_seed.bin, pre_web.js) is replayed from the renderer's start, 4 entries per frame:
// translated, its shaders compiled and kept (g_vp_cache, g_fp_cache: the draw path links them as they are), linked off
// the render thread (KHR_parallel_shader_compile) and deleted once linked, so the browser's program cache holds the
// result. With KHR_parallel_shader_compile a linked program is also set up (setup_program) and kept in g_prelinked,
// and get_program hands it to the first draw that needs it: no second link, no blocking LINK_STATUS on a critical
// draw (105 of 106 grid-entry programs were linked again from scratch, 25-30 critical draws waited 35-807 ms, M5 2026-12-06).
// Earlier measurement to re-check (2026-12-05, contended Air): handing the programs over made the race 26-28 fps instead
// of 30 with 62 ms frames every second and 45 more live textures, the grid's first frames then drawing passes that the
// link wait otherwise skips. F1CE_NO_PRELINK=1: off (the database is still recorded).
//
// Pipeline warm-up (WebGL). ANGLE/Metal builds a GPU pipeline for each program the first time it is drawn with a new
// combination of blend, colour mask, alpha to coverage, depth write, primitive, enabled attributes and target format /
// sample count; with Metal's pipeline cache cold (first visit, new browser, new quality) each costs 20-60 ms on the
// GPU process, and the render thread waits for it in whatever call needs command buffer space (mostly texture
// uploads): 114 new pipelines in the Canada grid's first frame made it 8.8 s, 107 at Melbourne 7.8 s (2026-12-07, M4,
// cold cache: 55% of the GPU process in newRenderPipelineState). The pipelines drawn are recorded in the program
// database (PipeRecord) and drawn once into a 16x16 offscreen target of the same kind and the session's sample count
// once the programs are prelinked, paced by a fence: the grid's first frame then made none (0.29 s / 0.38 s).
std::unordered_set<u64> g_pipes_drawn;   // pipelines drawn or warmed this session
std::vector<ProgEntry> g_prelink_db;   // the database's programs (prelink_start)
std::map<u32, std::vector<u32>> g_scene_entries;   // scene (rsx_common.h TagRecord) -> its programs in g_prelink_db
std::deque<u32> g_prelink_q;   // programs to link, the current scene's first
u32 g_prelink_scene = ~0u;
bool g_prelink_drained = true;
double g_prelink_scene_t0 = 0;
std::unordered_map<u64, std::vector<u32>> g_pipes_of;   // program key -> its pipelines in g_db_pipes, not queued yet
std::deque<u32> g_pipe_q;   // pipelines to warm: those of programs linked and set up
void queue_pipes(u64 key) {
    if (auto it = g_pipes_of.find(key); it != g_pipes_of.end()) {
        for (u32 j : it->second) g_pipe_q.push_back(j);
        g_pipes_of.erase(it);
    }
}
struct PrelinkWait { u64 key, vh, fh; GLuint prog; u32 tex_used; bool compact_vc; };
std::deque<PrelinkWait> g_prelink_wait;   // issued programs not polled done yet, in issue order
std::unordered_map<u64, Program> g_prelinked;   // linked and set up, not drawn yet: moved into g_programs by get_program
u32 g_prelink_issued = 0;
double g_prelink_ms = 0, g_prelink_t0 = 0;

void prelink_start() {
    std::vector<ProgEntry> db = load_program_db();   // (starts the recording too)
    if (getenv("F1CE_NO_PRELINK")) return;
    g_prelink_db = std::move(db);
    // a database without scene records (written before 2026-12-18) links everything with the menus, as it did
    const bool tagged = !g_db_tags.empty();
    size_t untagged = 0;
    for (u32 i = 0; i < g_prelink_db.size(); i++) {
        const u64 key = g_prelink_db[i].r.vh * 31 + g_prelink_db[i].r.fh;
        if (auto t = g_db_tags.find(key); t != g_db_tags.end()) for (u32 tag : t->second) g_scene_entries[tag].push_back(i);
        else if (!tagged) g_scene_entries[0].push_back(i);
        else untagged++;
    }
    // The menus link only what any session needs: their own programs plus those every track draws. A program of some
    // tracks waits for its track's loading. The seed's menus scene held 128 programs, 106 of them track programs (63 of a
    // given track's never drawn that session), while slow integrated GPUs spent 90-140 s at 2-8 fps in the menus
    // linking them one by one. ONLINE.BIN keeps its whole menus scene (its race may tag 0).
    if (tagged && !g_online_image && g_scene_entries.size() > 1) {
        std::vector<u32> tracks_of(g_prelink_db.size(), 0);
        for (auto& [tag, v] : g_scene_entries) if (tag) for (u32 i : v) tracks_of[i]++;
        const u32 n_tracks = (u32)g_scene_entries.size() - (g_scene_entries.count(0) ? 1 : 0);
        std::vector<u32>& menus = g_scene_entries[0];
        const size_t before = menus.size();
        std::vector<u32> keep;
        std::vector<bool> in_menus(g_prelink_db.size(), false);
        for (u32 i : menus) { in_menus[i] = true; if (tracks_of[i] == 0 || tracks_of[i] == n_tracks) keep.push_back(i); }
        for (u32 i = 0; i < g_prelink_db.size(); i++) if (!in_menus[i] && tracks_of[i] == n_tracks) keep.push_back(i);
        menus = std::move(keep);
        LOG_W("rsx: prelink: menus scene %zu -> %zu programs (theirs + those of all %u tracks)", before, menus.size(), n_tracks);
    }
    for (u32 j = 0; j < g_db_pipes.size(); j++) g_pipes_of[g_db_pipes[j].vh * 31 + g_db_pipes[j].fh].push_back(j);
    g_prelink_t0 = emscripten_get_now();
    LOG_W("rsx: prelink: %zu programs of earlier sessions in %zu scenes (%zu in no scene: linked when drawn)", g_prelink_db.size(),
          g_scene_entries.size(), untagged);
}

// once per frame (flip), from the first picture on (the page's curtain lifted): translate and issue links while fewer
// than 4 are in flight (1 without parallel compile, the next one once a fence says the GPU process linked it), poll up
// to 4 issued ones, delete the linked ones. Windows/D3D11 browsers reached the start
// screen at 9-13 s but lifted the curtain 10-80 s later at 0.5-11 fps, the prelink never done by then: hundreds of
// FXC links issued from the first flip queued ahead of the start screen's own programs. macOS/Metal links them in 4.8 s.
GLsync g_prelink_fence = nullptr;
u32 g_frame_scene = 0;   // g_scene_tag at the last flip (the draws of a frame tag their programs with it)   // without parallel compile: the last link issued
void prelink_step() {
    if (!g_boot_visible.load(std::memory_order_acquire)) return;
    const int batch = g_parallel_compile ? 4 : 1;
    if (g_prelink_fence) {
        if (glClientWaitSync(g_prelink_fence, 0, 0) == GL_TIMEOUT_EXPIRED) return;
        glDeleteSync(g_prelink_fence);
        g_prelink_fence = nullptr;
    }
    if (const u32 scene = g_scene_tag.load(std::memory_order_acquire); scene != g_prelink_scene) {
        g_prelink_scene = scene;
        if (auto it = g_scene_entries.find(scene); it != g_scene_entries.end()) {
            for (auto i = it->second.rbegin(); i != it->second.rend(); ++i) g_prelink_q.push_front(*i);
            g_prelink_scene_t0 = emscripten_get_now();
            g_prelink_drained = false;
            LOG_W("rsx: prelink: scene %08x: %zu programs", scene, it->second.size());
        }
    }
    if (!g_prelink_q.empty() && g_prelink_wait.size() < (size_t)batch) {
        const double t0 = emscripten_get_now();
        u32 saved_vp[512 * 4];
        memcpy(saved_vp, vp_words, sizeof(saved_vp));
        while (g_prelink_wait.size() < (size_t)batch && !g_prelink_q.empty()) {
            const ProgEntry& e = g_prelink_db[g_prelink_q.front()];
            g_prelink_q.pop_front();
            const u64 key = e.r.vh * 31 + e.r.fh;
            if (g_programs.count(key) || g_prelinked.count(key)) { queue_pipes(key); continue; }   // drawn already (or linked for another scene)
            auto vit = g_vp_cache.find(e.r.vh);
            if (vit == g_vp_cache.end()) {
                memcpy(&vp_words[e.r.vp_start * 4], e.vp.data(), e.vp.size() * 4);
                g_vp_gen++;
                VPInfo vpi = translate_vp(e.r.vp_start);
                vit = g_vp_cache.emplace(e.r.vh, VPEntry{0, std::move(vpi.glsl), vpi.compact_vc}).first;
            }
            auto fit = g_fp_cache.find(e.r.fh);
            if (fit == g_fp_cache.end()) {
                g_fp_override = e.fp.data(); g_fp_override_ea = e.r.fp_ea; g_fp_override_size = e.r.fp_size;
                g_fp_hash_cur = e.r.fh;
                g_fp_stop_here = false;
                FPInfo info = translate_fp(e.r.fp_ea, e.r.shader_control, e.r.cube_mask);
                g_fp_override = nullptr;
                fit = g_fp_cache.emplace(e.r.fh, std::make_pair(0u, std::move(info))).first;
            }
            auto issue = [](GLenum type, const std::string& src) {
                GLuint sh = glCreateShader(type);
                const char* c = src.c_str();
                glShaderSource(sh, 1, &c, nullptr);
                glCompileShader(sh);
                return sh;
            };
            if (!vit->second.sh) vit->second.sh = issue(GL_VERTEX_SHADER, vit->second.glsl);
            if (!fit->second.first) fit->second.first = issue(GL_FRAGMENT_SHADER, fit->second.second.glsl);
            GLuint prog = glCreateProgram();
            glAttachShader(prog, vit->second.sh);
            glAttachShader(prog, fit->second.first);
            glLinkProgram(prog);
            g_prelink_wait.push_back({key, e.r.vh, e.r.fh, prog, fit->second.second.tex_used, vit->second.compact_vc});
            g_prelink_issued++;
        }
        memcpy(vp_words, saved_vp, sizeof(saved_vp));
        g_vp_gen++;
        if (!g_parallel_compile) g_prelink_fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        g_prelink_ms += emscripten_get_now() - t0;
        if (g_prelink_q.empty()) LOG_W("rsx: prelink: %u links issued in %.0f ms of render thread time", g_prelink_issued, g_prelink_ms);
    }
    for (int polls = 0; polls < batch && !g_prelink_wait.empty(); polls++) {
        GLint done = 1;
        if (g_parallel_compile) glGetProgramiv(g_prelink_wait.front().prog, 0x91B1 /*GL_COMPLETION_STATUS_KHR*/, &done);
        if (!done) break;
        const PrelinkWait w = g_prelink_wait.front();
        g_prelink_wait.pop_front();
        // kept when linked (the query no longer waits: COMPLETION_STATUS said done). Deleted when the link failed (linked
        // again when drawn: the error is logged there), when a draw linked its own meanwhile, or without parallel compile
        // (the status query would wait for the link; the browser's program cache still keeps the result).
        GLint ok = 0;
        if (g_parallel_compile && !g_programs.count(w.key)) glGetProgramiv(w.prog, GL_LINK_STATUS, &ok);
        if (!ok) glDeleteProgram(w.prog);
        else {
            Program& p = g_prelinked[w.key];
            p.prog = w.prog;
            p.vh = w.vh;
            p.fh = w.fh;
            p.tex_used = w.tex_used;
            p.compact_vc = w.compact_vc;
            setup_program(p);
            queue_pipes(w.key);
        }
    }
    if (!g_prelink_drained && g_prelink_wait.empty() && g_prelink_q.empty()) {
        g_prelink_drained = true;
        LOG_W("rsx: prelink: all linked %.0f ms after the start, %zu programs ready (scene %08x in %.0f ms)", emscripten_get_now() - g_prelink_t0,
              g_prelinked.size(), g_prelink_scene, emscripten_get_now() - g_prelink_scene_t0);
    }
}
Program* get_program(std::vector<float>& fp_consts, bool critical = false) {
    u32 vp_start = reg(0x1EA0) & 511;
    static u32 memo_gen = 0, memo_start = 0, vp_len = 0;
    static u64 vh = 0;
    if (memo_gen != g_vp_gen || memo_start != vp_start) {
        vp_len = 0;
        while (vp_start + vp_len < 512 && !(vp_words[(vp_start + vp_len) * 4 + 3] & 1)) vp_len++;
        vp_len++;
        vh = hash_words(&vp_words[vp_start * 4], vp_len * 4);
        memo_gen = g_vp_gen;
        memo_start = vp_start;
    }

    u32 fp_ctl = reg(0x08E4);
    u32 fp_ea = location_to_ea(fp_ctl & ~3u, (fp_ctl & 3) == 2);
    u32 shader_control = reg(0x1D60);
    // units bound to cube maps (format bit 2) are declared samplerCube: a variant of the program per cube mask
    u32 cube_mask = 0;
    for (u32 u = 0; u < 16; u++)
        if ((reg(0x1A0C + u * 0x20) & 0x80000000) && (reg(0x1A04 + u * 0x20) & 4)) cube_mask |= 1u << u;
    static const bool no_cube = getenv("F1CE_NO_CUBE") != nullptr;   // debug
    if (no_cube) cube_mask = 0;

    // Per-frame FP memo: avoids re-scanning/hashing FP bytecode and g_fp_cache/g_vp_cache lookups on every draw
    struct FpMemo { u32 ea = 0, ctl = 0, cmask = 0; u64 frame = ~0ull, fh = 0; const FPInfo* fpi = nullptr; };
    // 1024 slots by a mixed key: the 64-slot table (ea bits only) collided on ~45% of a race's 2,500 draws per frame
    // (F1CE_PROF fp_hashes ~1,100/frame), each a full hash_fp of the bytecode plus a g_fp_cache lookup
    static FpMemo fpmemo[1024];
    const u32 ctl_bits = shader_control & 0x4E;
    FpMemo& fm = fpmemo[mix64((u64)fp_ea ^ ((u64)cube_mask << 32) ^ ((u64)ctl_bits << 48)) & 1023];
    u64 fh;
    const FPInfo* fpi_ptr = nullptr;
    u32 fp_size = 0;
    if (fm.frame == g_frame && fm.ea == fp_ea && fm.ctl == ctl_bits && fm.cmask == cube_mask && fm.fpi) {
        fh = fm.fh;
        fpi_ptr = fm.fpi;
    } else {
        u32 used_tex = 0;
        fh = hash_fp(fp_ea, fp_size, &used_tex) ^ ((u64)ctl_bits << 56);
        g_fp_hashes_win++;
        // Mask cube_mask against units this fragment program actually samples: leftover cube bindings on unused RSX
        // units previously cloned ~20 identical samplerCube vs sampler2D programs and ANGLE Metal pipeline keys.
        const u32 eff_cube = cube_mask & used_tex;
        if (eff_cube) fh ^= (u64)eff_cube * 0x9E3779B97F4A7C15ull;
        auto fit = g_fp_cache.find(fh);
        if (fit == g_fp_cache.end()) {
            static const char* stop_hash = getenv("F1CE_FP_STOP_HASH");
            g_fp_stop_here = !stop_hash || strtoull(stop_hash, nullptr, 16) == fh;
            g_fp_hash_cur = fh;
            FPInfo info = translate_fp(fp_ea, shader_control, eff_cube);
            LOG_I("rsx: FP GLSL body (ctl %x):\n%s", shader_control, info.glsl.substr(info.glsl.find("void main")).c_str());
            if (getenv("F1CE_DUMP_SHADERS")) {   // debug: full translated source per fragment program
                char name[48];
                snprintf(name, sizeof(name), "fp_%016llx.glsl", (unsigned long long)fh);
                if (FILE* f = fopen(name, "w")) { fputs(info.glsl.c_str(), f); fclose(f); }
            }
            fit = g_fp_cache.emplace(fh, std::make_pair(0u, std::move(info))).first;
        }
        fpi_ptr = &fit->second.second;
        fm = {fp_ea, ctl_bits, cube_mask, g_frame, fh, fpi_ptr};
    }
    const FPInfo& fpi = *fpi_ptr;
    if (fp_size == 0) fp_size = fpi.size;
    fp_consts.resize(std::max<size_t>(fpi.const_offsets.size(), 1) * 4);
    if (fpi.const_offsets.empty()) std::fill_n(fp_consts.data(), 4, 0.0f);
    for (size_t i = 0; i < fpi.const_offsets.size(); i++)
        for (int k = 0; k < 4; k++) {
            u32 v = fp_word(fp_ea + fpi.const_offsets[i] + k * 4);
            memcpy(&fp_consts[i * 4 + k], &v, 4);
        }

    u64 key = vh * 31 + fh;
    struct ProgSlot { u64 key = ~0ull; Program* p = nullptr; };
    static ProgSlot pcache[1024];
    ProgSlot& ps = pcache[mix64(key) & 1023];
    if (ps.key == key && ps.p) return ps.p;
    auto pit = g_programs.find(key);
    if (pit != g_programs.end()) { ps = {key, &pit->second}; return &pit->second; }
    if (auto pre = g_prelinked.find(key); pre != g_prelinked.end()) {   // linked and set up by prelink_step: moved, not linked again
        Program& np = g_programs[key] = std::move(pre->second);
        g_prelinked.erase(pre);
        ps = {key, &np};
        return &np;
    }

    auto fit = g_fp_cache.find(fh);
    auto vit = g_vp_cache.find(vh);
    if (vit == g_vp_cache.end()) {
        VPInfo vpi = translate_vp(vp_start);
        LOG_I("rsx: VP GLSL body:\n%s", vpi.glsl.substr(vpi.glsl.find("void main")).c_str());
        for (u32 i = 0; i < vp_len; i++)
            LOG_I("  vp[%u] %08x %08x %08x %08x", vp_start + i, vp_words[(vp_start + i) * 4], vp_words[(vp_start + i) * 4 + 1],
                  vp_words[(vp_start + i) * 4 + 2], vp_words[(vp_start + i) * 4 + 3]);
        if (getenv("F1CE_DUMP_SHADERS")) {   // debug: full translated source + raw words per vertex program
            char name[48];
            snprintf(name, sizeof(name), "vp_%016llx.glsl", (unsigned long long)vh);
            if (FILE* f = fopen(name, "w")) {
                fputs(vpi.glsl.c_str(), f);
                for (u32 i = 0; i < vp_len; i++)
                    fprintf(f, "// vp[%u] %08x %08x %08x %08x\n", vp_start + i, vp_words[(vp_start + i) * 4],
                            vp_words[(vp_start + i) * 4 + 1], vp_words[(vp_start + i) * 4 + 2], vp_words[(vp_start + i) * 4 + 3]);
                fclose(f);
            }
        }
        vit = g_vp_cache.emplace(vh, VPEntry{0, std::move(vpi.glsl), vpi.compact_vc}).first;
    }
    {   // the first new program after 3 s without one: a scene's program burst starts (tools/race_hitch.mjs marks it)
        static double last_new = -1e9;
        const double t = emscripten_get_now();
        if (t - last_new > 3000) LOG_W("rsx: program burst at frame %llu", (unsigned long long)g_frame);
        last_new = t;
    }
    if (!critical) {   // Cap non-critical program link issues per frame; critical post/exposure/UI passes never wait
        static u64 link_frame = ~0ull;
        static int links = 0;
        if (link_frame != g_frame) { link_frame = g_frame; links = 0; }
        if (links >= 24) return nullptr;
        links++;
    }
    db_record(vp_start, vp_len, fp_ea, fp_size, shader_control, cube_mask & fpi.tex_used, vh, fh);
    Program p;
    p.vh = vh;
    p.fh = fh;
    p.tex_used = fpi.tex_used;
    p.compact_vc = vit->second.compact_vc;
    p.prog = glCreateProgram();
    u64 t_link = time_usec();
    GLint ok = 0;
    {   // WebGL: no status query here (each one waits for the browser's compile and link, 20-100 ms per program on
        // ANGLE/Metal, which froze the first race frames); draw() polls COMPLETION_STATUS_KHR and sets it up when linked
        auto issue = [](GLenum type, const std::string& src) {
            GLuint sh = glCreateShader(type);
            const char* c = src.c_str();
            glShaderSource(sh, 1, &c, nullptr);
            glCompileShader(sh);
            return sh;
        };
        if (!vit->second.sh) vit->second.sh = issue(GL_VERTEX_SHADER, vit->second.glsl);
        if (!fit->second.first) fit->second.first = issue(GL_FRAGMENT_SHADER, fit->second.second.glsl);
        glAttachShader(p.prog, vit->second.sh);
        glAttachShader(p.prog, fit->second.first);
        glLinkProgram(p.prog);
        ++g_web_perf.programs;
        p.linking = true;
        p.issued_ms = emscripten_get_now();
        g_compiled++;
        g_compile_us += time_usec() - t_link;
        LOG_I("rsx: new program (vp %u instr @%u, fp %u bytes, %zu consts) vp_%016llx fp_%016llx: linking", vp_len, vp_start,
              fp_size, fpi.const_offsets.size(), (unsigned long long)vh, (unsigned long long)fh);
        return &(g_programs[key] = p);
    }
}

// ------------------------------------------------------------------ textures
// change-detection hash of guest memory: four independent multiply chains (one chain is latency-bound);
// step > 8 samples one 8-byte word per step
// cache entries keep their full identity: keys are hashes, and a static entry is used without re-hashing its data,
// so a colliding key must not hand out another draw's buffer
struct VtxEntry {
    GLuint buf = 0; u64 hash = 0; u32 nverts = 0; u64 last_frame = 0, last_change = 0, checked_frame = ~0ull;
    u64 seen_frame = 0;   // without a buffer yet: frame of the first sighting (data streamed until it comes back)
    u64 dyn_until = 0;    // web pass-batch: stream directly into pass_vbo while actively changing every frame
    u32 id_src = 0, id_fmt = 0, id_min = 0, id_freq = 0;
    u8 changes = 0, stable_hits = 0;
    bool id_mod = false;
};
std::unordered_map<u64, VtxEntry> g_vtx_cache;   // converted vertex attribute buffers (see draw())
// Flat probation table for transient instanced vertex ranges (freq > 1, nverts > 64): keeps 260+/frame shifting
// frustum-culled ranges out of g_vtx_cache until a key survives 8 distinct unchanged frames.
constexpr u32 kVtxProbSlots = 2048;
struct VtxProbation { u64 key = 0, hash = 0; u32 nverts = 0, seen_frame = 0; u8 hits = 0; };
VtxProbation g_vtx_prob[kVtxProbSlots];

GLuint g_attr_buf[16];   // vertex buffer bound to each attribute binding of the VAO
GLintptr g_attr_off[16];   // ... and its offset

// Converted vertex data per buffer region: keyed by the attribute's base address and format, independent of the
// vertex range a draw uses (the game draws changing sub-ranges of static buffers as the camera moves, which made the
// range-keyed cache convert ~400k vertices per frame). The converted range grows to cover the draws; each draw binds
// it at an offset. The content is checked once per frame (every draw for small regions).
// Regions larger than this carry a 256-byte-step sparse sentinel: once static for 120 frames they are checked by the
// sentinel every frame and fully every 16th frame (staggered). It was 16 KB, so the race's ~200 static meshes of
// 2-16 KB (wheels, cockpit, trackside props) were fully hashed every frame: 2.3-2.7 MB of the 7-8 MB vertex data hashed
// per frame at Silverstone (F1CE_PROF vtxhash-why, 2026-12-08).
constexpr u32 kRegionSentinelMin = 2048;
// All slots share unit 20 (guest fragment and vertex textures occupy 0..19). A region can
// appear at several slots. Keep one converted copy for texture growth and lazy VBO fallback.
// Reserve the CPU mirror once to avoid doubling it in the fixed wasm heap. The texture
// grows to at most 64 MiB: 48 MiB cached plus up to 16 MiB valid for a single flush.
struct PullArena {
    static constexpr u32 width = 4096, max_static = 3u << 20, max_stream = 1u << 20;
    GLuint tex = 0, vao = 0, ibo = 0;
    u32 capacity = 0, draws = 0;
    bool requested = false;
    std::vector<float> data, stream;
    std::vector<u32> free_blocks[22];

    void upload(u32 base, u32 count, const float* src) {
        while (count) {
            const u32 x = base % width, w = std::min(width - x, count);
            const u32 h = w == width ? count / width : 1;
            glTexSubImage2D(GL_TEXTURE_2D, 0, x, base / width, w, h, GL_RGBA, GL_FLOAT, src);
            src += w * h * 4;
            base += w * h;
            count -= w * h;
        }
    }

    void init() {
        data.reserve(max_static * 4);
        const u32 prev = g_active_unit;
        active_unit(20);
        glGenTextures(1, &tex);
        glGenVertexArrays(1, &vao);
        bind_tex2d(tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        // Warm-up and fallback draws still need a complete sampler before the first upload.
        capacity = width;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, width, 1, 0, GL_RGBA, GL_FLOAT, nullptr);
        active_unit(prev);
    }

    void write(u32 base, u32 count, const float* src) {
        const u32 prev = g_active_unit;
        active_unit(20);
        if (base + count > capacity) {
            capacity = 1u << ilog2(base + count);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, width, capacity / width, 0, GL_RGBA, GL_FLOAT, nullptr);
            upload(0, data.size() / 4, data.data());
            if (base >= data.size() / 4) upload(base, count, src);
        } else upload(base, count, src);
        active_unit(prev);
    }

    void bind(GLuint index) {
        bind_vao(vao);
        if (ibo != index) {
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, index);
            ibo = index;
        }
        ++draws;
    }
} g_pull;

void pull_bases(Program& p, const GLint* bases) {
    if (p.loc_va < 0 || !memcmp(p.u_va, bases, sizeof(p.u_va))) return;
    glUniform4iv(p.loc_va, 4, bases);
    memcpy(p.u_va, bases, sizeof(p.u_va));
}

struct RegionEntry;
void pull_reclaim_stale(const RegionEntry* keep);

struct RegionEntry {
    GLuint buf = 0;
    u32 base_ea = 0, fmt = 0, first = 0, count = 0;
    u64 hash = 0, sentinel = 0, checked_frame = ~0ull, last_frame = 0, seen_frame = 0;
    u64 last_change = 0;   // frame the content last changed: recently changing small regions are checked every draw
    u64 dyn_until = 0;     // web pass-batch: stream directly into pass_vbo while actively changing every frame
    u8 changes = 0;
    bool grown = false;    // F1CE_PROF: last_change came from a grow, not from a content change
    bool partial = false;  // set if a full check ever differed while sparse sentinel matched
    u32 pull_base = 0, pull_size = 0;
    bool vbo_stale = false;

    void release_pull() const {
        if (pull_size) g_pull.free_blocks[ilog2(pull_size)].push_back(pull_base);
    }
    float* pull_storage() {
        if (count > pull_size) {
            release_pull();
            pull_size = 0;
            if (count > (1u << 21)) return nullptr;  // largest power of two within max_static
            const u32 order = ilog2(count), size = 1u << order;
            auto& free = g_pull.free_blocks[order];
            if (!free.empty()) {
                pull_base = free.back();
                free.pop_back();
            } else {
                pull_base = g_pull.data.size() / 4;
                if (pull_base + size > PullArena::max_static) {
                    pull_reclaim_stale(this);
                    if (!free.empty()) {
                        pull_base = free.back();
                        free.pop_back();
                    } else {
                        return nullptr;
                    }
                } else {
                    g_pull.data.resize((pull_base + size) * 4);
                }
            }
            pull_size = size;
        }
        return g_pull.data.data() + pull_base * 4;
    }
    void ensure_vbo() {
        if (!vbo_stale) return;
        bind_vbo(buf);
        glBufferData(GL_ARRAY_BUFFER, count * 16, g_pull.data.data() + pull_base * 4, GL_DYNAMIC_DRAW);
        vbo_stale = false;
    }
};
std::unordered_map<u64, RegionEntry> g_regions;
void pull_reclaim_stale(const RegionEntry* keep) {
    for (auto& kv : g_regions) {
        RegionEntry& e = kv.second;
        if (&e != keep && e.pull_size && e.last_frame + 120 < g_frame) {
            e.release_pull();
            e.pull_size = 0;
            e.pull_base = 0;
            e.vbo_stale = false;
        }
    }
}

struct TexEntry { GLuint tex = 0; u64 hash = 0; u32 w = 0, h = 0, fmt = 0; u8 levels = 0; GLenum internal_fmt = 0; u64 checked_frame = ~0ull, hashed_frame = 0, last_change = 0; };
std::unordered_map<u64, TexEntry> g_textures;
u32 g_tex_upload_seq = 0;   // bumped on actual texture content re-upload so UnitMemo resets um.stable
// textures no draw has used for 3 minutes (evict_cutoff_frame; see rsx_vk.cpp): every track loaded used to keep its
// textures until exit
void evict_textures() {
    const u64 cutoff = evict_cutoff_frame();
    if (!cutoff) return;
    u32 n = 0;
    for (auto it = g_textures.begin(); it != g_textures.end();) {
        if (it->second.checked_frame < cutoff || it->second.checked_frame == ~0ull) {
            if (it->second.tex) { delete_tex(&it->second.tex); n++; }
            it = g_textures.erase(it);
        } else ++it;
    }
    if (n) {
        g_tex_evict_epoch++;
        LOG_I("rsx: released %u textures unused since frame %llu", n, (unsigned long long)cutoff);
    }
}


// Texture decoding on the GPU (roadmap step 2): the raw level bytes go into a staging buffer texture and a compute
// shader deswizzles and converts them (the formats of the CPU loop below, same results) straight into the texture
// level. The CPU loop read every texel through ld32/ld16 and cost tens of ms for large textures (the crowd's
// 2048x2048 table, video planes every frame): stutter when new textures appeared. F1CE_TEX_CPU=1: the CPU loop.
// On WebGL a clock read crosses into JavaScript, so pay the per-draw cost only for a detailed profile.
FORCE_INLINE u64 draw_prof_usec() {
    static const bool profile = getenv("F1CE_PROF") != nullptr || getenv("F1CE_LOG_CONSOLE") != nullptr;
    if (!profile) return 0;
    return prof_usec();
}

GLuint upload_texture(u32 unit, bool* is_surface, int* depth_func) {
    *is_surface = false;
    *depth_func = 0;
    u32 base = 0x1A00 + unit * 0x20;
    u32 offset = reg(base), format = reg(base + 4);
    u32 rect = reg(base + 0x18);
    u32 w = rect >> 16, h = rect & 0xFFFF;
    u32 pitch = reg(0x1840 + unit * 4) & 0xFFFFF;
    u32 fmt = (format >> 8) & 0xFF;
    bool linear = fmt & 0x20;
    u32 base_fmt = fmt & ~0x60u;
    bool main_mem = (format & 3) == 2;
    if (!w || !h || w > 4096 || h > 4096) return 0;
    // render-to-texture: sample a surface directly when the offset matches one. Compressed formats are never
    // render targets: the game reuses old render-target memory for images loaded from disc (the Quick Race
    // driver portrait sits where the menu video was rendered), so DXT textures always come from memory.
    bool compressed = base_fmt == 0x86 || base_fmt == 0x87 || base_fmt == 0x88;
    if (!main_mem && !compressed) {
        // depth buffer sampled as a texture (shadow map, depth formats 0x90-0x93): compared in the shader
        // with the zfunc of the texture address register (bits 28-31: never, less, equal, lequal,
        // greater, notequal, gequal, always). Checked first: a colour surface may share the offset.
        bool depth_format = base_fmt >= 0x90 && base_fmt <= 0x93;
        auto dit = g_depths.find(offset);
        if (depth_format && dit != g_depths.end() && dit->second.tex) {
            *is_surface = true;
            *depth_func = (int)((reg(base + 8) >> 28) & 7) + 1;
            static const char* zf = getenv("F1CE_ZFUNC");   // debug: override the compare function (1-8)
            if (zf) *depth_func = atoi(zf);
            if (resolve_for(dit->second.tex)) bind_target();
            return dit->second.tex;
        }
        auto it = g_surfaces.find(offset);
        // zeta buffer sampled with a colour format (depth-to-colour copies in post-processing): reinterpret
        // the bits in the shader, unless a newer colour surface lives at the same offset
        if (dit != g_depths.end() && dit->second.tex &&
            (it == g_surfaces.end() || !it->second.tex || dit->second.write_seq > it->second.write_seq)) {
            *is_surface = true;
            *depth_func = 9;
            if (resolve_for(dit->second.tex)) bind_target();
            return dit->second.tex;
        }
        if (it != g_surfaces.end() && it->second.tex) {   // unless the CPU has rewritten its memory since
            Surface& sf = it->second;
            if (sf.sig_checked != g_frame) {
                sf.sig_checked = g_frame;
                if (sf.sig_bytes && (sf.local_wb ? (mem_fingerprint(location_to_ea(offset, false), sf.sig_bytes) != sf.mem_sig)
                                                 : mem_has_cpu_write(location_to_ea(offset, false), sf.sig_bytes))) {
                    sf.stale = true;
                    g_surf_epoch++;
                }
            }
        }
        if (it != g_surfaces.end() && it->second.tex && !it->second.stale) {
            *is_surface = true;
            // the surface is kept as RGBA; a single-channel B8 read returns the blue channel the target stores
            if (base_fmt == 0x81) *depth_func = 12;
            if (resolve_for(it->second.tex)) bind_target();   // antialiased: resolved first
            return it->second.tex;
        }
    }
    u32 ea = location_to_ea(offset, main_mem);
    u32 bpp = 4;
    bool dxt = base_fmt == 0x86 || base_fmt == 0x87 || base_fmt == 0x88;
    switch (base_fmt) {
        case 0x81: bpp = 1; break;
        case 0x82: case 0x83: case 0x84: case 0x8B: case 0x8F: case 0x97: case 0x92: bpp = 2; break;
        default: bpp = 4;
    }
    u32 size = dxt ? ((w + 3) / 4) * ((h + 3) / 4) * (base_fmt == 0x86 ? 8 : 16) : (linear && pitch ? pitch * h : w * h * bpp);
    u64 key = ((u64)ea << 32) ^ ((u64)fmt << 24) ^ ((u64)w << 12) ^ h;
    // DXT blocks have no swizzled layout, so their LN bit says nothing about how the texture is used: Silverstone's
    // 4096x640 DXT5 sky panorama (LN set, static) was fully hashed every frame, 2.5 of the 3.6 MB of texture data
    // hashed per frame (F1CE_PROF texhash). Linear colour textures (the video planes) keep the every-frame full check.
    const bool hash_linear = linear && !dxt;
    // the content is checked at most once per frame (a frame binds the same textures thousands of times)
    // large static swizzled/compressed textures (unchanged for 60 frames: art) are re-checked every 8 frames only,
    // staggered per texture; linear ones are always checked (video planes rewritten by the decoder flickered)
    static const bool tex_noskip = getenv("F1CE_TEX_NOSKIP") != nullptr;   // debug: hash every bind
    if (auto it = g_textures.find(key); !tex_noskip && it != g_textures.end() && it->second.tex) {
        TexEntry& e = it->second;
        if (e.checked_frame == g_frame) return e.tex;
        static const bool tex_nostatic = getenv("F1CE_TEX_NOSTATIC") != nullptr;   // debug
        if (!tex_nostatic && !hash_linear && !main_mem && size > 4096 && g_frame - e.last_change > 60 && g_frame - e.hashed_frame < 15) { e.checked_frame = g_frame; return e.tex; }
    }
    // content hash (sparse for large static art; full for linear or main-memory textures like Bink video planes)
    const bool full_hash = hash_linear || main_mem;
    u32 step = (size > 65536 && !full_hash) ? 64 : 8;
    const u64 hash_start = draw_prof_usec();
    u64 hsh = hash_range(gmem(ea), size, step);
    g_prof.t_texhash += draw_prof_usec() - hash_start;
    g_prof.tex_hashed += size / step * 8;
    if (g_gl_profile) {   // F1CE_PROF: the textures that cost the most hashing in the report window
        auto& th = g_tex_hash_win[key];
        th.bytes += size / step * 8; th.n++; th.w = w; th.h = h; th.fmt = base_fmt | (linear ? 0x100u : 0u) | (main_mem ? 0x200u : 0u);
    }
    TexEntry& te = g_textures[key];
    te.checked_frame = g_frame;
    te.hashed_frame = g_frame;
    if (te.tex && te.hash == hsh) return te.tex;
    if (te.tex) flush_pass(2);
    te.last_change = g_frame;
    g_tex_upload_seq++;
    static const bool log_tex = getenv("F1CE_LOG_TEX") != nullptr;
    if (!te.tex && log_tex) {
        u32 nz = 0;
        for (u32 i = 0; i < std::min<u32>(size, 65536); i += 4) nz += ld32(ea + i) != 0;
        LOG_I("rsx: texture unit %u: ea=%08x fmt=%02x %s %ux%u pitch=%u remap=%08x dim=%u%s levels=%u nonzero_words(first 64K)=%u", unit, ea, fmt,
              linear ? "linear" : "swizzled", w, h, pitch, reg(base + 0x10), (format >> 4) & 0xF, (format & 4) ? " CUBE" : "",
              (format >> 16) & 0xF, nz);
    }
    te.hash = hsh;
    // mip chain: the level count is in bits 16-19 of the format register; levels follow level 0 contiguously
    // (DXT: block rows; swizzled: each level swizzled at its own size). Linear pitched textures keep level 0.
    u32 levels = std::max(1u, (format >> 16) & 0xF);
    if (linear && !dxt) levels = 1;
    // texture resolution option: the GL texture starts at guest level `drop` (tex_levels_dropped)
    const u32 drop = tex_levels_dropped(w, h, levels, fmt, main_mem);
    const u32 lea0 = [&] { u32 a = ea; for (u32 l = 0; l < drop; l++) a += tex_level_bytes(w, h, l, base_fmt, bpp); return a; }();
    const u32 iw = w >> drop, ih = h >> drop;
    levels -= drop;
    u32 max_levels = 1;
    for (u32 m = std::max(iw, ih); m > 1; m >>= 1) max_levels++;
    levels = std::min(levels, max_levels);
    u32 off = 0;
    const u64 tcpu = prof_usec();
    static const bool dump_textures = getenv("F1CE_DUMP_TEX_PROG") || getenv("F1CE_DUMP_TEX_HASH");
    // S3TC requires level-zero dimensions divisible by four. Debug reads need a color-renderable level.
    const bool compressed_upload = g_s3tc && !dump_textures && iw && ih && iw % 4 == 0 && ih % 4 == 0;
    const GLenum want_ifmt = (dxt && compressed_upload)
        ? (base_fmt == 0x86 ? (GLenum)0x83F1 /*DXT1 RGBA*/ : base_fmt == 0x87 ? (GLenum)0x83F2 /*DXT3*/ : (GLenum)0x83F3 /*DXT5*/)
        : (GLenum)GL_RGBA8;
    const bool need_alloc = !te.tex || te.w != iw || te.h != ih || te.levels != (u8)levels || te.internal_fmt != want_ifmt;
    if (need_alloc) {
        if (te.tex) {
            delete_tex(&te.tex);
            te.tex = 0;
            g_tex_evict_epoch++;
        }
        glGenTextures(1, &te.tex);
        bind_tex2d(te.tex);
        glTexStorage2D(GL_TEXTURE_2D, (GLsizei)levels, want_ifmt, (GLsizei)iw, (GLsizei)ih);
        g_texture_sizes.insert_or_assign(te.tex, std::pair{(GLsizei)iw, (GLsizei)ih});
        te.w = iw; te.h = ih; te.levels = (u8)levels; te.internal_fmt = want_ifmt;
    } else {
        bind_tex2d(te.tex);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const bool cpu_decode = !dxt || !compressed_upload;
    u32 uploaded_bytes = 0;
    for (u32 l = 0; l < levels; l++) {
        u32 lw = std::max(1u, iw >> l), lh = std::max(1u, ih >> l);
        u32 lea = lea0 + off;
        if (dxt) {
            GLenum gf = base_fmt == 0x86 ? 0x83F1 /*DXT1 RGBA*/ : base_fmt == 0x87 ? 0x83F2 /*DXT3*/ : 0x83F3 /*DXT5*/;
            u32 lsize = ((lw + 3) / 4) * ((lh + 3) / 4) * (base_fmt == 0x86 ? 8 : 16);
            // DXT blocks are little-endian on RSX as on PC: upload as-is
            if (!compressed_upload) {
                auto rgba = webgl2_decode_dxt(gmem(lea), lw, lh, base_fmt);
                glTexSubImage2D(GL_TEXTURE_2D, (GLint)l, 0, 0, (GLsizei)lw, (GLsizei)lh, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                uploaded_bytes += lw * lh * 4u;
            } else {
                glCompressedTexSubImage2D(GL_TEXTURE_2D, (GLint)l, 0, 0, (GLsizei)lw, (GLsizei)lh, gf, (GLsizei)lsize, gmem(lea));
                uploaded_bytes += lsize;
            }
            off += lsize;
            continue;
        }
        static std::vector<u32> g_tex_decode_rgba;
        g_tex_decode_rgba.resize((size_t)lw * lh);
        auto& rgba = g_tex_decode_rgba;
        const u32 sw = ilog2(lw), sh = ilog2(lh);
        const u32 row_pitch = pitch ? pitch : lw * bpp;
        static u32 kSpread12[4096];
        static const bool kSpreadInit = [] {
            for (u32 i = 0; i < 4096; i++) {
                u32 v = i;
                v = (v | (v << 8)) & 0x00FF00FFu;
                v = (v | (v << 4)) & 0x0F0F0F0Fu;
                v = (v | (v << 2)) & 0x33333333u;
                v = (v | (v << 1)) & 0x55555555u;
                kSpread12[i] = v;
            }
            return true;
        }();
        (void)kSpreadInit;
        static u32 x_swiz[4096];
        const u32 m_bits = std::min(sw, sh), m_mask = (1u << m_bits) - 1u, hi_shift = 2u * m_bits;
        if (!linear) {
            for (u32 x = 0; x < lw; x++)
                x_swiz[x] = (kSpread12[x & m_mask] | ((sw > sh ? (x >> m_bits) : 0u) << hi_shift)) * bpp;
        }
        const u8* const src = gmem(lea);
        static const bool g8b8_swap = getenv("F1CE_G8B8_SWAP") != nullptr;
        auto decode_rows = [&](auto&& decode_px) {
            if (linear) {
                for (u32 y = 0; y < lh; y++) {
                    const u8* row_src = src + (size_t)y * row_pitch;
                    u32* row_dst = rgba.data() + (size_t)y * lw;
                    for (u32 x = 0; x < lw; x++) row_dst[x] = decode_px(row_src + (size_t)x * bpp);
                }
            } else {
                for (u32 y = 0; y < lh; y++) {
                    const u8* y_src = src + (((kSpread12[y & m_mask] << 1) | ((sh > sw ? (y >> m_bits) : 0u) << hi_shift)) * bpp);
                    u32* row_dst = rgba.data() + (size_t)y * lw;
                    for (u32 x = 0; x < lw; x++) row_dst[x] = decode_px(y_src + x_swiz[x]);
                }
            }
        };
        switch (base_fmt) {
            case 0x81:
                decode_rows([](const u8* p) -> u32 { return (u32)p[0] * 0x01010101u; });
                break;
            case 0x8B:
                if (g8b8_swap) decode_rows([](const u8* p) -> u32 { const u32 g = p[1], b = p[0]; return g | (g << 8) | (b << 16) | (b << 24); });
                else decode_rows([](const u8* p) -> u32 { const u32 g = p[0], b = p[1]; return g | (g << 8) | (b << 16) | (b << 24); });
                break;
            case 0x83:
                decode_rows([](const u8* p) -> u32 {
                    const u32 a = (p[0] >> 4) * 17u, r = (p[0] & 15u) * 17u, g = (p[1] >> 4) * 17u, b = (p[1] & 15u) * 17u;
                    return r | (g << 8) | (b << 16) | (a << 24);
                });
                break;
            case 0x82:
                decode_rows([](const u8* p) -> u32 {
                    const u32 v = ((u32)p[0] << 8) | p[1];
                    const u32 a = (v >> 15) ? 255u : 0u, r = ((v >> 10) & 31u) * 255u / 31u, g = ((v >> 5) & 31u) * 255u / 31u, b = (v & 31u) * 255u / 31u;
                    return r | (g << 8) | (b << 16) | (a << 24);
                });
                break;
            case 0x84:
                decode_rows([](const u8* p) -> u32 {
                    const u32 v = ((u32)p[0] << 8) | p[1];
                    const u32 r = ((v >> 11) & 31u) * 255u / 31u, g = ((v >> 5) & 63u) * 255u / 63u, b = (v & 31u) * 255u / 31u;
                    return r | (g << 8) | (b << 16) | 0xFF000000u;
                });
                break;
            case 0x85:
            default:
                decode_rows([](const u8* p) -> u32 { return (u32)p[1] | ((u32)p[2] << 8) | ((u32)p[3] << 16) | ((u32)p[0] << 24); });
                break;
        }
        glTexSubImage2D(GL_TEXTURE_2D, (GLint)l, 0, 0, (GLsizei)lw, (GLsizei)lh, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        uploaded_bytes += lw * lh * 4u;
        off += lw * lh * bpp;
    }
    const u64 texture_us = prof_usec() - tcpu;
    ++g_web_perf.textures;
    g_web_perf.texture_us += texture_us;
    g_web_perf.texture_max_us = std::max(g_web_perf.texture_max_us, texture_us);
    if (cpu_decode) { g_prof.t_texdec += texture_us; g_prof.tex_decoded += size; }
    if (need_alloc) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)levels - 1);
        auto& tps = tex_param_slot(te.tex);
        tps.max_level = (GLint)levels - 1;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        tps.filter_set = false;   // the level count may have changed: re-apply the sampling state at the next bind
        tps.seq++;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }
    static u64 burst_frame = ~0ull;
    static u32 burst_bytes = 0;
    if (burst_frame != g_frame) { burst_frame = g_frame; burst_bytes = 0; }
    burst_bytes += uploaded_bytes;
    if (burst_bytes >= (4u << 20)) {
        glFlush();
        burst_bytes = 0;
    }
    te.fmt = fmt;
    return te.tex;
}

// Cube map of texture unit u (format bit 2). The game renders its environment map each frame into six 256x256
// targets (+X, -X, +Y, -Y, +Z, -Z, one face size apart; double-buffered) and samples them as a cube for the car and
// cockpit reflections: the faces are blitted from the surfaces into a GL cube map when they were redrawn (flipped:
// surfaces are stored bottom-up, cube faces top row first like guest memory). A cube map none of whose faces was ever
// a render target is a texture loaded from disc (the driver garage's reflections) and is uploaded from guest memory.
std::set<u32> g_cube_faces;   // surfaces sampled as cube map faces (written without sRGB encoding)
GLuint cube_texture(u32 u) {
    u32 base = 0x1A00 + u * 0x20;
    u32 offset = reg(base), rect = reg(base + 0x18);
    u32 w = rect >> 16, h = rect & 0xFFFF;
    if (!w || w != h || w > 4096) return 0;
    struct CubeEntry { GLuint tex = 0; u32 w = 0, pw = 0; u64 seq[6] = {}, checked_seq = ~0ull; CubeCheck check; bool rendered = false; };
    static std::unordered_map<u32, CubeEntry> cubes;
    static GLuint blit_fbo = 0;
    CubeEntry& ce = cubes[offset];
    if (!ce.rendered && ce.checked_seq != g_square_write_seq)
        for (u32 f = 0; f < 6; f++) {
            auto it = g_surfaces.find(offset + f * w * w * 4);
            if (it != g_surfaces.end() && it->second.tex && it->second.width == w && it->second.height == w) ce.rendered = true;
        }
    const u32 pw = ce.rendered ? scaled(w, std::max(target_scale_x(w, w), target_scale_y(w, w))) : w;   // faces at the scale of the render targets they come from (square)
    if (!ce.tex || ce.w != w || ce.pw != pw) {
        flush_pass(2);
        active_unit(u);
        if (!ce.tex) glGenTextures(1, &ce.tex);
        glBindTexture(GL_TEXTURE_CUBE_MAP, ce.tex);
        g_bound_cube[u] = ce.tex;
        for (int f = 0; f < 6; f++)
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, (GLsizei)pw, (GLsizei)pw, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        ce.w = w;
        ce.pw = pw;
        std::fill(ce.seq, ce.seq + 6, 0);
        ce.checked_seq = ~0ull;
        ce.check = CubeCheck{};
        LOG_I("rsx: cube map at %08x (%ux%u%s) format=%08x address=%08x remap=%08x filter=%08x control=%08x pitch=%x", offset, w, w, ce.rendered ? "" : ", from memory",
              reg(base + 4), reg(base + 8), reg(base + 0x10), reg(base + 0x14), reg(base + 0xC), reg(0x1840 + u * 4) & 0xFFFFF);
    }
    if (!ce.rendered && ce.check.frame != g_frame) {
        const CubeSource src = cube_source(u);
        if (cube_source_changed(src, ce.check)) {
            flush_pass(2);
            std::vector<u32> rgba((size_t)w * w);
            active_unit(u);
            glBindTexture(GL_TEXTURE_CUBE_MAP, ce.tex);
            g_bound_cube[u] = ce.tex;
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            for (u32 f = 0; f < 6; f++) {
                cube_face_rgba(src, f, rgba.data());
                glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f, 0, 0, 0, (GLsizei)w, (GLsizei)w, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            }
        }
    }
    if (ce.checked_seq == g_square_write_seq) return ce.tex;   // no square target written since the last look
    ce.checked_seq = g_square_write_seq;
    u32 face_bytes = w * w * 4;
    for (u32 f = 0; f < 6; f++) g_cube_faces.insert(offset + f * face_bytes);
    bool blitted = false;
    for (u32 f = 0; f < 6; f++) {
        auto it = g_surfaces.find(offset + f * face_bytes);
        if (it == g_surfaces.end() || !it->second.tex || it->second.width != w || it->second.height != w) continue;
        if (it->second.write_seq == ce.seq[f]) continue;
        if (!blitted) {
            flush_pass(2);
            if (!blit_fbo) glGenFramebuffers(1, &blit_fbo);
            glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, blit_fbo);
            blitted = true;
        }
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, ce.tex, 0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, it->second.fbo);
        srgb_write(false);
        GLint fw = (GLint)(scaled(it->second.width, it->second.scale_x)), fh = (GLint)(scaled(it->second.height, it->second.scale_y));
        glBlitFramebuffer(0, 0, fw, fh, 0, (GLint)pw, (GLint)pw, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        g_pr_blits[1]++;
        ce.seq[f] = it->second.write_seq;
    }
    if (blitted) {   // back to the draw's target, viewport and scissor
        g_tgt_valid = false;
        bind_target();
    }
    return ce.tex;
}

// vertex texture unit u (registers 0x0900 + 0x20 * u): float formats used as data tables by vertex programs
GLuint upload_vertex_texture(u32 u) {
    u32 base = 0x0900 + u * 0x20;
    u32 offset = reg(base), format = reg(base + 4), rect = reg(base + 0x18), pitch = reg(base + 0x10) & 0xFFFFF;
    u32 w = rect >> 16, h = rect & 0xFFFF, fmt = (format >> 8) & 0xFF, base_fmt = fmt & ~0x60u;
    bool linear = fmt & 0x20;
    if (!w || !h || w > 4096 || h > 4096) return 0;
    u32 comps, bytes;   // components per texel, bytes per component
    switch (base_fmt) {
        case 0x9B: comps = 4; bytes = 4; break;   // W32_Z32_Y32_X32_FLOAT
        case 0x9C: comps = 1; bytes = 4; break;   // X32_FLOAT
        case 0x9A: comps = 4; bytes = 2; break;   // W16_Z16_Y16_X16_FLOAT
        case 0x9F: comps = 2; bytes = 2; break;   // Y16_X16_FLOAT
        default: {
            static std::set<u32> warned;
            if (warned.insert(base_fmt).second) LOG_W("rsx: vertex texture format %02x not supported", base_fmt);
            return 0;
        }
    }
    u32 ea = location_to_ea(offset, (format & 3) == 2);
    u32 bpt = comps * bytes, row = linear && pitch ? pitch : w * bpt;
    u64 key = ((u64)ea << 32) ^ ((u64)fmt << 24) ^ ((u64)w << 12) ^ h ^ 0x5A5A000000000000ull;
    if (auto it = g_textures.find(key); it != g_textures.end() && it->second.tex && it->second.checked_frame == g_frame)
        return it->second.tex;
    u64 hsh = 1469598103934665603ull;
    for (u32 i = 0; i + 4 <= row * h; i += 4) { hsh ^= ld32(ea + i); hsh *= 1099511628211ull; }
    TexEntry& te = g_textures[key];
    te.checked_frame = g_frame;
    if (te.tex && te.hash == hsh) return te.tex;
    flush_pass(2);
    if (!te.tex) {
        glGenTextures(1, &te.tex);
        LOG_I("rsx: vertex texture %u: ea=%08x fmt=%02x %ux%u pitch=%u", u, ea, fmt, w, h, pitch);
    }
    te.hash = hsh;
    std::vector<float> data((size_t)w * h * 4, 0.0f);
    u32 lw = ilog2(w), lh = ilog2(h);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            u32 t = linear ? y * row + x * bpt : morton(x, y, lw, lh) * bpt;
            float* o = &data[((size_t)y * w + x) * 4];
            o[3] = 1.0f;
            for (u32 c = 0; c < comps; c++)
                o[c] = bytes == 4 ? ldf32(ea + t + c * 4) : half_to_float(ld16(ea + t + c * 2));
        }
    static int logged = 0;
    if (logged++ < 6)
        for (u32 k = 0; k < 6; k++)
            LOG_I("   vtex data [%u] = %g %g %g %g", k, data[k * 4], data[k * 4 + 1], data[k * 4 + 2], data[k * 4 + 3]);
    bind_tex2d(te.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_FLOAT, data.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    tex_param_slot(te.tex).max_level = 0;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    te.w = w; te.h = h; te.fmt = fmt;
    return te.tex;
}

GLint wrap_mode(u32 v) {
    switch (v) {
        case 1: return GL_REPEAT;
        case 2: return GL_MIRRORED_REPEAT;
        case 3: return GL_CLAMP_TO_EDGE;
        default: return GL_CLAMP_TO_EDGE;
    }
}

// ------------------------------------------------------------------ draws
GLuint g_vao = 0, g_vbo[16], g_ibo = 0;

// index uploads go through GL_COPY_WRITE_BUFFER (allowed for element buffers in WebGL2): binding ELEMENT_ARRAY_BUFFER is
// VAO state, so each upload first had to bind the shared VAO (~1100 extra bindVertexArray per race frame)
GLuint g_cw_buf = 0;
inline void bind_copy_write(GLuint b) {
    if (g_cw_buf != b) { glBindBuffer(GL_COPY_WRITE_BUFFER, b); g_cw_buf = b; }
}
ptrdiff_t idx_stream(const u32* data, u32 n) {
    bind_copy_write(g_ibo);
    glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)n * 4, data, GL_STREAM_DRAW);
    WEB_UP(idx, n * 4);
    return 0;
}

static std::vector<u16> g_idx16_scratch;
inline void pack_idx16(const u32* data, u32 n) {
    g_idx16_scratch.resize(n);
    u16* dst = g_idx16_scratch.data();
    for (u32 k = 0; k < n; k++) dst[k] = data[k] == 0xFFFFFFFFu ? 0xFFFFu : (u16)data[k];
}
ptrdiff_t idx_stream_u16(const u32* data, u32 n) {
    pack_idx16(data, n);
    bind_copy_write(g_ibo);
    glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)n * 2, g_idx16_scratch.data(), GL_STREAM_DRAW);
    WEB_UP(idx, n * 2);
    return 0;
}
bool idx_store_web(const u32* data, u32 n, bool use_u16, u32& off, u32& bytes) {
    GLuint ibo = (off != ~0u && off != 0) ? (GLuint)off : 0;
    if (ibo) flush_pass(4);
    if (!ibo) {   // a new name gets its element-buffer type from a first bind to ELEMENT_ARRAY_BUFFER (in the shared VAO)
        glGenBuffers(1, &ibo);
        bind_vao(g_vao);
        bind_ibo(ibo);
    }
    bind_copy_write(ibo);
    const void* src = data;
    u32 sz = n * 4;
    if (use_u16) { pack_idx16(data, n); src = g_idx16_scratch.data(); sz = n * 2; }
    if (off != ~0u && bytes == sz) glBufferSubData(GL_COPY_WRITE_BUFFER, 0, (GLsizeiptr)sz, src);
    else glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)sz, src, GL_STATIC_DRAW);
    WEB_UP(idx, sz);
    off = (u32)ibo;
    bytes = sz;
    return true;
}

u64 g_draws = 0;

// reads attribute i of vertex v as float4
void fetch_attr(u32 i, u32 v, float* out) {
    u32 fmt = reg(0x1740 + i * 4), off = reg(0x1680 + i * 4);
    u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
    // instancing: frequency (bits 16-31) > 1 fetches element index % freq when the attribute's bit is set in
    // FREQUENCY_DIVIDER_OPERATION (0x1FC0), index / freq otherwise (e.g. crowd billboards: 4 corners per record)
    u32 freq = fmt >> 16;
    if (freq > 1) v = ((reg(0x1FC0) >> i) & 1) ? v % freq : v / freq;
    u32 ea = location_to_ea(off & 0x7FFFFFFF, off >> 31) + v * stride;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for (u32 k = 0; k < size && k < 4; k++) {
        switch (type) {
            case 1: out[k] = (s16)ld16(ea + k * 2) / 32767.0f; break;          // S1 (normalized short)
            case 2: out[k] = ldf32(ea + k * 4); break;                           // F
            case 3: out[k] = half_to_float(ld16(ea + k * 2)); break;             // SF
            case 4: out[k] = ld8(ea + k) / 255.0f; break;                        // UB (normalized)
            case 5: out[k] = (float)(s16)ld16(ea + k * 2); break;                // S32K
            case 7: out[k] = (float)ld8(ea + k); break;                          // UB256
            case 6: {                                                            // CMP 11:11:10
                u32 p = ld32(ea);
                s32 x = (s32)(p << 21) >> 21, y = (s32)(p << 10) >> 21, z = (s32)p >> 22;
                out[0] = x / 1023.0f; out[1] = y / 1023.0f; out[2] = z / 511.0f;
                k = size;
                break;
            }
        }
    }
}

// Converts vertices first .. first+count-1 of attribute i to float4 (same results as fetch_attr, with the register
// decoding hoisted out of the loop and one tight loop per format: the per-vertex calls dominated vertex setup when
// the game streams its geometry into new buffers every frame)
void convert_attr(u32 i, u32 first, u32 count, float* out) {
    static const auto half_lut = [] {
        std::vector<float> lut(65536);
        for (u32 h = 0; h < 65536; ++h) lut[h] = half_to_float((u16)h);
        return lut;
    }();
    static const auto u8_lut = [] {
        std::vector<float> lut(256);
        for (u32 b = 0; b < 256; ++b) lut[b] = b * (1.0f / 255.0f);
        return lut;
    }();
    u32 fmt = reg(0x1740 + i * 4), off = reg(0x1680 + i * 4);
    u32 type = fmt & 0xF, size = std::min((fmt >> 4) & 0xF, 4u), stride = (fmt >> 8) & 0xFF;
    u32 freq = fmt >> 16;
    bool modulo = ((reg(0x1FC0) >> i) & 1) != 0;
    const u8* base = gmem(location_to_ea(off & 0x7FFFFFFF, off >> 31));
    if (freq <= 1) {
        const u8* q = base + (size_t)first * stride;
        float* o = out;
        switch (type) {
            case 2:
                for (u32 n = 0; n < count; n++, q += stride, o += 4) {
                    o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
                    for (u32 k = 0; k < size; k++) { u32 x; memcpy(&x, q + k * 4, 4); x = __builtin_bswap32(x); memcpy(&o[k], &x, 4); }
                }
                return;
            case 3:
                for (u32 n = 0; n < count; n++, q += stride, o += 4) {
                    o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
                    for (u32 k = 0; k < size; k++) { u16 x; memcpy(&x, q + k * 2, 2); o[k] = half_lut[__builtin_bswap16(x)]; }
                }
                return;
            case 1:
                for (u32 n = 0; n < count; n++, q += stride, o += 4) {
                    o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
                    for (u32 k = 0; k < size; k++) { u16 x; memcpy(&x, q + k * 2, 2); o[k] = (s16)__builtin_bswap16(x) * (1.0f / 32767.0f); }
                }
                return;
            case 4:
                for (u32 n = 0; n < count; n++, q += stride, o += 4) {
                    o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
                    for (u32 k = 0; k < size; k++) o[k] = u8_lut[q[k]];
                }
                return;
            case 5:
                for (u32 n = 0; n < count; n++, q += stride, o += 4) {
                    o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
                    for (u32 k = 0; k < size; k++) { u16 x; memcpy(&x, q + k * 2, 2); o[k] = (float)(s16)__builtin_bswap16(x); }
                }
                return;
            case 7:
                for (u32 n = 0; n < count; n++, q += stride, o += 4) {
                    o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
                    for (u32 k = 0; k < size; k++) o[k] = (float)q[k];
                }
                return;
            case 6:
                for (u32 n = 0; n < count; n++, q += stride, o += 4) {
                    o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
                    if (size) {
                        u32 x; memcpy(&x, q, 4); x = __builtin_bswap32(x);
                        s32 a = (s32)(x << 21) >> 21, b = (s32)(x << 10) >> 21, c = (s32)x >> 22;
                        o[0] = a * (1.0f / 1023.0f); o[1] = b * (1.0f / 1023.0f); o[2] = c * (1.0f / 511.0f);
                    }
                }
                return;
            default:
                for (u32 n = 0; n < count; n++, o += 4) { o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f; }
                return;
        }
    }
    for (u32 n = 0; n < count; n++) {
        u32 v = first + n;
        v = modulo ? v % freq : v / freq;
        const u8* q = base + (size_t)v * stride;
        float* o = out + (size_t)n * 4;
        o[0] = o[1] = o[2] = 0.0f;
        o[3] = 1.0f;
        switch (type) {
            case 1: for (u32 k = 0; k < size; k++) { u16 x; memcpy(&x, q + k * 2, 2); o[k] = (s16)__builtin_bswap16(x) * (1.0f / 32767.0f); } break;
            case 2: for (u32 k = 0; k < size; k++) { u32 x; memcpy(&x, q + k * 4, 4); x = __builtin_bswap32(x); memcpy(&o[k], &x, 4); } break;
            case 3: for (u32 k = 0; k < size; k++) { u16 x; memcpy(&x, q + k * 2, 2); o[k] = half_lut[__builtin_bswap16(x)]; } break;
            case 4: for (u32 k = 0; k < size; k++) o[k] = u8_lut[q[k]]; break;
            case 5: for (u32 k = 0; k < size; k++) { u16 x; memcpy(&x, q + k * 2, 2); o[k] = (float)(s16)__builtin_bswap16(x); } break;
            case 7: for (u32 k = 0; k < size; k++) o[k] = (float)q[k]; break;
            case 6: {
                u32 x; memcpy(&x, q, 4); x = __builtin_bswap32(x);
                s32 a = (s32)(x << 21) >> 21, b = (s32)(x << 10) >> 21, c = (s32)x >> 22;
                if (size) { o[0] = a * (1.0f / 1023.0f); o[1] = b * (1.0f / 1023.0f); o[2] = c * (1.0f / 511.0f); }
                break;
            }
        }
    }
}

#include "rsx_draw_shared.inl"

// Direct-mapped pointer caches in front of the two vertex maps, as g_raw_lookup is for g_raw_regions: draw() looks one
// up per attribute (up to 16 per draw, ~44k per frame), and a map lookup is two cache misses (bucket array, then node),
// the largest cost of the CPU attribute path (F1CE_PROF, 2026-12-02). Node pointers stay valid across rehash; eviction
// drops the slot. Small tables: the working set is one mesh's attributes over a few frames.
PtrCache<VtxEntry, 4096> g_vtx_cache_ptr;
PtrCache<RegionEntry, 2048> g_regions_ptr;

// Spread aged vertex-buffer reclamation across frames to avoid a long sweep every 60 flips.
void evict_buffers() {
    static size_t vertices = 0, regions = 0;
    static std::vector<GLuint> dead;
    dead.clear();
    auto collect_vtx = [](u64 key, const VtxEntry& entry) {
        g_vtx_cache_ptr.drop(key);   // the entry is about to be erased: its slot must not hand out a stale node
        if (entry.buf) dead.push_back(entry.buf);
    };
    auto collect_region = [](u64 key, const RegionEntry& entry) {
        g_regions_ptr.drop(key);
        entry.release_pull();
        if (entry.buf) dead.push_back(entry.buf);
    };
    evict_slice(g_vtx_cache, vertices, 60, collect_vtx);
    evict_slice(g_regions, regions, 60, collect_region);
    for (GLuint b : dead) {
        for (GLuint& a : g_attr_buf) if (a == b) a = 0;   // deleting unbinds it from the VAO
        if (g_cur_vbo == b) g_cur_vbo = 0;
        mark_vao_dead(b);
    }
    if (!g_dead_ibos_batch.empty()) {
        dead.insert(dead.end(), g_dead_ibos_batch.begin(), g_dead_ibos_batch.end());
        g_dead_ibos_batch.clear();
    }
    if (g_pull.ibo && is_vao_dead(g_pull.ibo)) g_pull.ibo = 0;
    if (!dead.empty()) glDeleteBuffers((GLsizei)dead.size(), dead.data());
    // OpenGL ES 3.0 / WebGL2 §5.1.3: deleted buffers stay alive in VRAM while referenced by non-bound VAOs.
    // Periodically delete VAOs that pin evicted buffers so ANGLE/Metal reclaims their storage.
    if (g_vao_dead_count >= 512 || (g_vao_dead_count > 0 && (g_frame % 30) == 0)) {
        for (WebVaoSlot& s : g_web_vaos) {
            if (!s.vao) continue;
            bool stale = s.ibo && is_vao_dead(s.ibo);
            for (u32 m = stale ? 0u : s.active; m; ) {
                u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                if (s.buf[i] && is_vao_dead(s.buf[i])) { stale = true; break; }
            }
            if (stale) {
                if (g_cur_vao == s.vao) { glBindVertexArray(g_vao); g_cur_vao = g_vao; }
                glDeleteVertexArrays(1, &s.vao);
                s = WebVaoSlot{};
            }
        }
        g_vao_dead_mark.clear();
        g_vao_dead_count = 0;
    }
}

static int g_a2c = -1;
static bool g_attr_on[16], g_attr_default[16];

void apply_state_vals(const u32 cur[13]) {
    static u32 last[13];
    const bool was_valid = g_state_valid;
    if (was_valid && memcmp(cur, last, 13 * sizeof(u32)) == 0) return;
    u32 prev[13];
    memcpy(prev, last, sizeof(prev));
    memcpy(last, cur, sizeof(last));
    g_state_valid = true;
    // blending
    if (cur[0] & 1) {
        const bool blend_turned_on = !was_valid || !(prev[0] & 1);
        if (blend_turned_on) glEnable(GL_BLEND);
        if (blend_turned_on || cur[1] != prev[1] || cur[2] != prev[2]) {
            u32 sf = cur[1], df = cur[2];
            glBlendFuncSeparate(sf & 0xFFFF, df & 0xFFFF, sf >> 16, df >> 16);
        }
        if (blend_turned_on || cur[3] != prev[3]) {
            u32 eq = cur[3];
            glBlendEquationSeparate(eq & 0xFFFF ? eq & 0xFFFF : GL_FUNC_ADD, eq >> 16 ? eq >> 16 : GL_FUNC_ADD);
        }
        if (blend_turned_on || cur[4] != prev[4]) {
            u32 bc = cur[4];
            glBlendColor(((bc >> 16) & 255) / 255.0f, ((bc >> 8) & 255) / 255.0f, (bc & 255) / 255.0f, (bc >> 24) / 255.0f);
        }
    } else if (!was_valid || (prev[0] & 1)) {
        glDisable(GL_BLEND);
    }
    // depth
    if (cur[5] & 1) {
        const bool depth_turned_on = !was_valid || !(prev[5] & 1);
        if (depth_turned_on) glEnable(GL_DEPTH_TEST);
        if (depth_turned_on || cur[6] != prev[6]) {
            u32 f = cur[6];
            glDepthFunc(f ? f : GL_LESS);
        }
    } else if (!was_valid || (prev[5] & 1)) {
        glDisable(GL_DEPTH_TEST);
    }
    if (!was_valid || ((cur[7] & 1) != (prev[7] & 1)))
        glDepthMask(cur[7] & 1 ? GL_TRUE : GL_FALSE);
    // colour mask: A R G B in bytes 3..0 (non-zero byte = enabled)
    auto cm_pack = [](u32 cm) -> u32 {
        return (((cm >> 16) & 0xFF) ? 1u : 0u) | (((cm >> 8) & 0xFF) ? 2u : 0u) |
               ((cm & 0xFF) ? 4u : 0u) | (((cm >> 24) & 0xFF) ? 8u : 0u);
    };
    const u32 cm_bits = cm_pack(cur[8]);
    if (!was_valid || cm_bits != cm_pack(prev[8]))
        glColorMask(cm_bits & 1 ? GL_TRUE : GL_FALSE, cm_bits & 2 ? GL_TRUE : GL_FALSE,
                    cm_bits & 4 ? GL_TRUE : GL_FALSE, cm_bits & 8 ? GL_TRUE : GL_FALSE);
    // culling: with a top-left window origin the clip->GL mapping flips Y, which reverses the winding;
    // with a bottom-left origin (SHADER_WINDOW bit 12) the two flips cancel out
    if (cur[9] & 1) {
        const bool cull_turned_on = !was_valid || !(prev[9] & 1);
        if (cull_turned_on) glEnable(GL_CULL_FACE);
        static const bool shadow_flip = getenv("F1CE_SHADOW_CULL_FLIP") != nullptr;   // debug: the old experiment
        if (cull_turned_on || memcmp(&cur[10], &prev[10], 3 * sizeof(u32)) != 0 ||
            (shadow_flip && (cur[8] == 0) != (prev[8] == 0))) {
            u32 cf = cur[10];
            if (cull_turned_on || cur[10] != prev[10]) glCullFace(cf ? cf : GL_BACK);
            bool flipped = !((cur[12] >> 12) & 1);
            if (shadow_flip && cur[8] == 0 && cf == GL_FRONT) flipped = !flipped;
            GLenum front = cur[11] == GL_CW ? GL_CW : GL_CCW;
            glFrontFace(flipped ? (front == GL_CW ? GL_CCW : GL_CW) : front);
        }
    } else if (!was_valid || (prev[9] & 1)) {
        glDisable(GL_CULL_FACE);
    }
}
void apply_state() {
    const u32 cur[13] = {reg(0x0310), reg(0x0314), reg(0x0318), reg(0x0320), reg(0x031C), reg(0x0A74), reg(0x0A6C),
                         reg(0x0A70), reg(0x0324), reg(0x183C), reg(0x1830), reg(0x1834), reg(0x1D88) & 0x1000};
    apply_state_vals(cur);
}

// once per frame (flip), after the prelink: 2 pipelines of the database drawn into their kind of 16x16 target, the
// next 2 once the GPU has run those (fence): a cold pipeline costs the GPU process 20-60 ms, and issuing them faster
// than it compiles queued a 12 s backlog that the next upload or present waited for in the menus
void pipe_warm_step() {
    if (g_pipe_q.empty()) return;
    static GLsync fence = nullptr;
    if (fence) {
        GLint st = GL_UNSIGNALED;
        glGetSynciv(fence, GL_SYNC_STATUS, 1, nullptr, &st);
        if (st != GL_SIGNALED) return;
        glDeleteSync(fence);
        fence = nullptr;
    }
    static GLuint fbo[3], vao, vbo;
    static u32 vao_attrs = 0;
    static double ms = 0;
    const double t0 = emscripten_get_now();
    int warmed = 0;
    while (warmed < 2 && !g_pipe_q.empty()) {
        const PipeRecord& r = g_db_pipes[g_pipe_q.front()];
        g_pipe_q.pop_front();
        const u64 key = r.vh * 31 + r.fh;
        Program* p = nullptr;
        if (auto it = g_programs.find(key); it != g_programs.end()) p = &it->second;
        else if (auto pit = g_prelinked.find(key); pit != g_prelinked.end()) p = &pit->second;
        const u32 tgt = (r.flags >> 4) & 3;
        if (!p || !p->prog || p->linking || (tgt == 2 && msaa_off()) || !g_pipes_drawn.insert(hash_words(reinterpret_cast<const u32*>(&r), sizeof(r) / 4)).second) continue;
        if (!vao) {
            glGenBuffers(1, &vbo);
            bind_vbo(vbo);
            const float zero[12] = {};
            glBufferData(GL_ARRAY_BUFFER, sizeof(zero), zero, GL_STATIC_DRAW);
            glGenVertexArrays(1, &vao);
        }
        if (!fbo[tgt]) {
            glGenFramebuffers(1, &fbo[tgt]);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[tgt]);
            if (tgt == 2) {
                GLuint rb[2];
                glGenRenderbuffers(2, rb);
                glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
                glRenderbufferStorageMultisample(GL_RENDERBUFFER, msaa_samples(), COLOR_SURFACE_FORMAT, 16, 16);
                glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
                glRenderbufferStorageMultisample(GL_RENDERBUFFER, msaa_samples(), GL_DEPTH24_STENCIL8, 16, 16);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
            } else {
                GLuint t[2];
                glGenTextures(2, t);
                bind_tex2d(t[0]);
                define_tex2d(0, COLOR_SURFACE_FORMAT, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[0], 0);
                if (tgt == 1) {
                    bind_tex2d(t[1]);
                    define_tex2d(0, GL_DEPTH24_STENCIL8, 16, 16, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, t[1], 0);
                }
                bind_tex2d(0);   // (a sampled attachment is a feedback loop: WebGL drops the draw)
            }
        }
        if (!warmed) {
            glDisable(GL_SCISSOR_TEST);
            glViewport(0, 0, 16, 16);
            glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_vp_constants);
            glBindBufferBase(GL_UNIFORM_BUFFER, 1, g_vp_constants_p);
            bind_vao(vao);
            bind_vbo(vbo);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[tgt]);
        g_tgt_valid = false;
        if (g_cur_prog != p->prog) { glUseProgram(p->prog); g_cur_prog = p->prog; }
        const u32 st[13] = {r.flags & 1, r.sfactor, r.dfactor, r.equation, 0, r.flags >> 2 & 1, r.depth_func, r.flags >> 3 & 1, r.color_mask, 0, 0, 0, 0};
        apply_state_vals(st);
        if ((int)(r.flags >> 1 & 1) != g_a2c) {
            if (r.flags >> 1 & 1) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            else glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            g_a2c = (int)(r.flags >> 1 & 1);
        }
        for (u32 m = (vao_attrs ^ r.attrs) & 0xFFFF; m; m &= m - 1) {
            const u32 i = (u32)__builtin_ctz(m);
            if (r.attrs >> i & 1) {
                glEnableVertexAttribArray(i);
                glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 16, nullptr);
            } else {
                glDisableVertexAttribArray(i);
            }
        }
        vao_attrs = r.attrs & 0xFFFF;
        glDrawArrays(r.flags >> 8 & 0xFFFF, 0, 3);
        if (tgt == 1 && !r.color_mask) {   // depth only: also as drawn into a target without a colour buffer (color_writes)
            const GLenum none = GL_NONE, c0 = GL_COLOR_ATTACHMENT0;
            glDrawBuffers(1, &none);
            glDrawArrays(r.flags >> 8 & 0xFFFF, 0, 3);
            glDrawBuffers(1, &c0);
        }
        warmed++;
    }
    if (warmed) fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    ms += emscripten_get_now() - t0;
    static u32 total = 0, logged_scene = ~0u;
    total += warmed;
    if (warmed && g_pipe_q.empty() && g_prelink_drained && logged_scene != g_prelink_scene && (logged_scene = g_prelink_scene, true))
        LOG_W("rsx: pipeline warm-up: %u pipelines of earlier sessions drawn by %.0f ms after the start (%.0f ms of render thread time)", total, emscripten_get_now() - g_prelink_t0, ms);
}

// Pass-batched staging: coalesces all streamed indices, streamed vertices, and compacted 26-slot VP UBO snapshots
// of a render pass into at most 3 glBufferData(GL_STREAM_DRAW) uploads on cycled pool buffers BEFORE issuing any
// draw of the pass (zero mid-pass glBufferData / glBufferSubData, zero ANGLE-Metal BufferMtl hazards).
struct PassCmd {
    enum Kind : u8 { CMD_DRAW, CMD_ZPASS_OPEN, CMD_ZPASS_CLOSE };
    Kind kind = CMD_DRAW;
    bool a2c = false, idx_u16 = false, idx_is_pass = false, can_vao = false;
    bool pull = false;
    bool pass_vao = false;   // all attributes interleaved (AoS) in the pass VBO from offset 0: g_pass_vaos by (slot, active)
    GLuint query = 0, static_ibo = 0;
    Program* p = nullptr;
    u32 state[13] = {};
    u32 ubo_d_off = 0, ubo_p_off = 0, fc_off = 0, fc_count = 0;
    u32 tex_mask = 0, cube_mask = 0, vtex_mask = 0, tex_u_off = ~0u;
    GLuint tex[20] = {};
    GLenum mode = GL_TRIANGLES;
    u32 idx_count = 0, idx_off = 0;
    u32 active = 0, vtx_is_pass_mask = 0;
    u32 const_attr_mask = 0, const_attr_off = 0;
    GLuint attr_buf[16] = {};
    GLintptr attr_off[16] = {};
};
struct PassBatch {
    static constexpr u32 POOL = 256;
    GLuint ibo_pool[POOL] = {}, vbo_pool[POOL] = {}, ubo_pool[POOL] = {};
    u32 pool_slot = 0;
    u32 last_ubo_d = ~0u, last_ubo_p = ~0u, last_tex_u_off = ~0u, last_fc_off = ~0u, last_fc_count = 0;
    bool flushing = false;
    u32 f_flushes = 0, f_cmds = 0, f_idx_b = 0, f_vtx_b = 0, f_ubo_b = 0;
    u32 f_why[8] = {};
    u32 f_bt_fbo = 0, f_bt_hud = 0, f_bt_sc = 0;
    u32 f_vtx_pass = 0, f_vtx_rnew = 0, f_vtx_rmod = 0, f_vtx_ve = 0;
    u32 f_pipes = 0;   // pipelines first drawn this frame (pipe_warm_step)
    double f_flush_ms = 0, f_prog_ms = 0, f_pres_ms = 0, f_swap_ms = 0, f_evict_ms = 0;
    std::vector<u8> idx;
    std::vector<float> vtx;
    std::vector<u8> ubo;
    std::vector<float> floats;
    std::vector<PassCmd> cmds;
} g_pass;

// VAOs of all-streamed draws. Their vertices sit interleaved in the pass VBO of pool slot `slot` with attribute j of
// the mask at byte j*16 and stride popcount(active)*16, and their indices carry the draw's base vertex, so the layout
// depends only on (slot, active): a VAO is built once per key and consecutive same-mask streamed draws bind nothing.
// Separate from g_web_vaos (static/region buffers) so streamed draws never evict those.
struct PassVaoSlot {
    GLuint vao = 0;
    u32 slot = ~0u, active = 0, enabled = 0, stamp = 0;
};
PassVaoSlot g_pass_vaos[4096];   // 2048 sets x 2 ways
u32 g_pass_vao_tick = 1;

static void bind_pass_vao(u32 slot, u32 active, GLuint vbo, GLuint ibo) {
    const u32 set_base = (u32)((mix64(((u64)slot << 32) ^ (u64)active) & 2047u) << 1);
    auto match = [&](const PassVaoSlot& c) { return c.vao && c.slot == slot && c.active == active; };
    u32 way = match(g_pass_vaos[set_base]) ? 0u : match(g_pass_vaos[set_base + 1]) ? 1u : 2u;
    if (g_gl_profile) { g_gl_cache_calls.d_vao_ok++; g_gl_cache_calls.d_vao_hit += way < 2u; }
    if (way < 2u) {
        PassVaoSlot& s = g_pass_vaos[set_base + way];
        s.stamp = ++g_pass_vao_tick;
        bind_vao(s.vao);
        return;
    }
    const PassVaoSlot& s0 = g_pass_vaos[set_base], &s1 = g_pass_vaos[set_base + 1];
    way = !s0.vao ? 0u : (!s1.vao ? 1u : (s1.stamp < s0.stamp ? 1u : 0u));
    PassVaoSlot& s = g_pass_vaos[set_base + way];
    const u64 tb = draw_prof_usec();
    if (!s.vao) glGenVertexArrays(1, &s.vao);
    bind_vao(s.vao);
    for (u32 m = s.enabled ^ active; m; ) {
        const u32 i = (u32)__builtin_ctz(m); m &= m - 1;
        if (active >> i & 1) glEnableVertexAttribArray(i);
        else glDisableVertexAttribArray(i);
    }
    const GLsizei stride = (GLsizei)__builtin_popcount(active) * 16;
    bind_vbo(vbo);
    u32 j = 0;
    for (u32 m = active; m; ++j) {
        const u32 i = (u32)__builtin_ctz(m); m &= m - 1;
        glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(static_cast<uintptr_t>(j * 16u)));
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    s.slot = slot;
    s.active = s.enabled = active;
    s.stamp = ++g_pass_vao_tick;
    g_prof.binds++;
    g_prof.t_bind += draw_prof_usec() - tb;
}

static void bind_web_vao_or_fallback(u32 active, bool can_vao, const GLuint want_buf[16], const GLintptr want_off[16], GLuint want_ibo) {
    if (can_vao) {
        u64 vk = mix64((u64)active);
        for (u32 m = active; m; ) {
            u32 i = (u32)__builtin_ctz(m); m &= m - 1;
            vk ^= mix64(((u64)want_buf[i] << 32) ^ (u64)want_off[i] ^ ((u64)i << 56));
        }
        const u32 set_base = (u32)((vk & 4095u) << 1);
        auto match_slot = [&](const WebVaoSlot& cand) {
            if (!cand.vao || cand.active != active) return false;
            for (u32 m = active; m; ) {
                u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                if (cand.buf[i] != want_buf[i] || cand.off[i] != want_off[i]) return false;
            }
            return true;
        };
        u32 way = 0;
        bool hit = match_slot(g_web_vaos[set_base]);
        if (!hit && match_slot(g_web_vaos[set_base + 1])) { way = 1; hit = true; }
        if (!hit) {
            const WebVaoSlot& s0 = g_web_vaos[set_base], &s1 = g_web_vaos[set_base + 1];
            way = !s0.vao ? 0 : (!s1.vao ? 1 : (s1.stamp < s0.stamp ? 1 : 0));
        }
        WebVaoSlot& s = g_web_vaos[set_base + way];
        s.stamp = ++g_web_vao_tick;
        const u64 tb = draw_prof_usec();
        if (g_gl_profile) { g_gl_cache_calls.d_vao_ok++; g_gl_cache_calls.d_vao_hit += hit; }
        if (hit) {
            bind_vao(s.vao);
            if (s.ibo != want_ibo) {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, want_ibo);
                s.ibo = want_ibo;
            }
        } else {
            const bool fresh_vao = !s.vao;
            if (fresh_vao) glGenVertexArrays(1, &s.vao);
            bind_vao(s.vao);
            const u32 diff = s.enabled ^ active;
            for (u32 m = diff; m; ) {
                u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                if (active >> i & 1) glEnableVertexAttribArray(i);
                else glDisableVertexAttribArray(i);
            }
            for (u32 m = active; m; ) {
                u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                if (fresh_vao || s.buf[i] != want_buf[i] || s.off[i] != want_off[i]) {
                    bind_vbo(want_buf[i]);
                    glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 16, reinterpret_cast<const void*>(want_off[i]));
                    s.buf[i] = want_buf[i];
                    s.off[i] = want_off[i];
                }
            }
            if (fresh_vao || s.ibo != want_ibo) {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, want_ibo);
                s.ibo = want_ibo;
            }
            s.active = s.enabled = active;
            g_prof.binds++;
        }
        g_prof.t_bind += draw_prof_usec() - tb;
    } else {
        bind_vao(g_vao);
        for (u32 i = 0; i < 16; ++i) {
            const bool want = (active >> i & 1) != 0;
            if (want != g_attr_on[i]) {
                if (want) glEnableVertexAttribArray(i);
                else glDisableVertexAttribArray(i);
                g_attr_on[i] = want;
            }
            if (!want || (want_buf[i] == g_attr_buf[i] && want_off[i] == g_attr_off[i])) continue;
            const u64 tb = draw_prof_usec();
            bind_vbo(want_buf[i]);
            glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 16, reinterpret_cast<const void*>(want_off[i]));
            g_attr_buf[i] = want_buf[i];
            g_attr_off[i] = want_off[i];
            g_prof.t_bind += draw_prof_usec() - tb;
            g_prof.binds++;
        }
        bind_ibo(want_ibo);
    }
}

PipeRecord pipe_record(u64 vh, u64 fh, const u32 st[13], bool a2c, GLenum mode, u32 attrs, u32 tgt) {
    const bool blend = st[0] & 1, depth = st[5] & 1;
    return {PIPE_MAGIC, (u32)blend | (u32)a2c << 1 | (u32)depth << 2 | (st[7] & 1) << 3 | tgt << 4 | (u32)mode << 8,
            blend ? st[1] : 0, blend ? st[2] : 0, blend ? st[3] : 0, st[8], attrs, depth ? st[6] : 0, vh, fh};
}
void note_pipe(const PipeRecord& r) {
    static PipeRecord last{};
    if (memcmp(&r, &last, sizeof(r)) == 0) return;
    last = r;
    if (g_pipes_drawn.insert(hash_words(reinterpret_cast<const u32*>(&r), sizeof(r) / 4)).second) {
        g_pass.f_pipes++;
        db_record_pipe(r);
    }
}

u64 g_flush_why_win[10] = {}, g_flush_cmds_win = 0;
u64 g_rg_win[8] = {};   // F1CE_PROF regions: recenter n/verts, grow n/verts, changed n/verts, streamed n/verts   // F1CE_PROF: pass breaks per reason over the report window
// F1CE_MD_CENSUS=1: how many draws of a pass a multi-draw could issue as one call. A run continues while the program,
// mode, index type, alpha-to-coverage, state and textures stay the same (what one glMultiDrawElements cannot change);
// "vtx" also needs the same vertex bindings, "all" also the same uniform offsets and values (one plain draw).
bool g_md_census = getenv("F1CE_MD_CENSUS") != nullptr;
u64 g_md[11] = {};   // [8..10] vertex breaks: offsets only, other buffers, other layout   // draws, runs fixed, runs +vtx, runs +all, breaks by: program, state, textures, mode/type
static void md_census_step(const PassCmd* a, const PassCmd& b) {
    g_md[0]++;
    if (!a) { g_md[1]++; g_md[2]++; g_md[3]++; return; }
    int why = -1;
    if (a->p != b.p) why = 4;
    else if (a->mode != b.mode || a->idx_u16 != b.idx_u16 || a->a2c != b.a2c || a->idx_is_pass != b.idx_is_pass) why = 7;
    else if (memcmp(a->state, b.state, sizeof(a->state))) why = 5;
    else if (a->tex_mask != b.tex_mask || a->cube_mask != b.cube_mask || a->vtex_mask != b.vtex_mask ||
             memcmp(a->tex, b.tex, sizeof(a->tex))) why = 6;
    if (why >= 0) { g_md[why]++; g_md[1]++; g_md[2]++; g_md[3]++; return; }
    bool vtx = a->pass_vao == b.pass_vao && a->can_vao == b.can_vao && a->active == b.active &&
               a->vtx_is_pass_mask == b.vtx_is_pass_mask && a->const_attr_mask == b.const_attr_mask &&
               a->static_ibo == b.static_ibo;
    for (u32 m = a->active; vtx && m; ) { const u32 i = (u32)__builtin_ctz(m); m &= m - 1; vtx = a->attr_buf[i] == b.attr_buf[i] && a->attr_off[i] == b.attr_off[i]; }
    if (!vtx) {
        g_md[2]++; g_md[3]++;
        // why: same buffers (only offsets move: a base vertex), other buffers, or another layout (mask / VAO kind)
        if (a->active != b.active || a->pass_vao != b.pass_vao || a->can_vao != b.can_vao || a->vtx_is_pass_mask != b.vtx_is_pass_mask ||
            a->const_attr_mask != b.const_attr_mask) g_md[10]++;
        else {
            bool bufs = a->static_ibo == b.static_ibo;
            for (u32 m = a->active; bufs && m; ) { const u32 i = (u32)__builtin_ctz(m); m &= m - 1; bufs = a->attr_buf[i] == b.attr_buf[i]; }
            g_md[bufs ? 8 : 9]++;
        }
        return;
    }
    const float* f = g_pass.floats.data();
    const bool same = a->ubo_d_off == b.ubo_d_off && a->ubo_p_off == b.ubo_p_off && a->fc_count == b.fc_count &&
        (!a->fc_count || a->fc_off == b.fc_off || !memcmp(f + a->fc_off, f + b.fc_off, a->fc_count * 4)) &&
        (a->tex_u_off == b.tex_u_off || (a->tex_u_off != ~0u && b.tex_u_off != ~0u && !memcmp(f + a->tex_u_off, f + b.tex_u_off, 96 * 4))) &&
        (!a->const_attr_mask || !memcmp(f + a->const_attr_off, f + b.const_attr_off, __builtin_popcount(a->const_attr_mask) * 16));
    if (!same) g_md[3]++;
}
// F1CE_PASS_REUSE=1: measure real frame-to-frame PassCmd structural reuse (GPURenderBundle feasibility) and classify
// flushes and glBlitFramebuffer calls by origin (resolve_ms / cube / 2d / present). Zero cost when unset.
bool g_pass_reuse = getenv("F1CE_PASS_REUSE") != nullptr;
struct PassReuseState {
    std::unordered_set<u64> prev_static, cur_static, prev_pt, cur_pt;
    std::vector<u64> prev_seq, cur_seq;
    u64 frames = 0, draws = 0, static_buf = 0, rep_static = 0, rep_pt = 0, rep_seq = 0;
    u64 runs_ge4 = 0, draws_in_runs_ge4 = 0, flushes_fbo = 0, flushes_hud = 0, flushes_sc = 0, flushes_other = 0;
    u32 cur_run = 0;
    void end_run() {
        if (cur_run >= 4) { runs_ge4++; draws_in_runs_ge4 += cur_run; }
        cur_run = 0;
    }
    void step(const PassCmd& c, u32 tgt_class) {
        draws++;
        u64 h = 1469598103934665603ull;
        auto mix = [&](u64 v) { h = mix64(h ^ v); };
        mix(c.p ? c.p->vh : 0); mix(c.p ? c.p->fh : 0);
        for (int i = 0; i < 13; i++) mix(c.state[i]);
        mix(((u64)c.a2c << 32) | ((u64)c.mode << 16) | ((u64)c.idx_u16 << 8) | tgt_class);
        mix(((u64)c.tex_mask << 32) | c.cube_mask);
        for (u32 m = c.tex_mask; m; ) { const u32 u = (u32)__builtin_ctz(m); m &= m - 1; mix(((u64)u << 32) | c.tex[u]); }
        cur_pt.insert(h);
        if (prev_pt.count(h)) rep_pt++;
        const bool is_static = !c.idx_is_pass && !c.pass_vao && c.vtx_is_pass_mask == 0;
        if (is_static) static_buf++;
        mix(((u64)is_static << 60) | ((u64)c.active << 32) | c.idx_count);
        mix(((u64)c.static_ibo << 32) | c.idx_off);
        for (u32 m = c.active; m; ) {
            const u32 i = (u32)__builtin_ctz(m); m &= m - 1;
            mix(((u64)i << 48) ^ ((u64)c.attr_buf[i] << 16) ^ (u64)c.attr_off[i]);
        }
        if (is_static) {
            cur_static.insert(h);
            if (prev_static.count(h)) {
                rep_static++;
                cur_run++;
            } else {
                end_run();
            }
            const size_t pos = cur_seq.size();
            cur_seq.push_back(h);
            if (pos < prev_seq.size() && prev_seq[pos] == h) rep_seq++;
        } else {
            end_run();
            cur_seq.push_back(0);
        }
    }
    void on_flush(u32 why) {
        end_run();
        if (why == 0) flushes_fbo++;
        else if (why == 8) flushes_hud++;
        else if (why == 9) flushes_sc++;
        else flushes_other++;
    }
    void on_frame() {
        end_run();
        frames++;
        prev_static.swap(cur_static); cur_static.clear();
        prev_pt.swap(cur_pt); cur_pt.clear();
        prev_seq.swap(cur_seq); cur_seq.clear();
    }
    void report() {
        if (!frames) return;
        const double f = (double)frames;
        const double d = draws ? (double)draws : 1.0;
        printf("[passreuse] per frame (%.0f frames): draws %.0f | static-buf %.0f (%.1f%%) | repeat-static %.0f (%.1f%%) | runs>=4: %.1f covering %.0f draws (%.1f%%) | exact-seq %.0f (%.1f%%) | repeat-pipe+tex %.0f (%.1f%%) | flushes fbo=%.1f hud=%.1f sc=%.1f other=%.1f | blits resolve=%.1f cube=%.1f 2d=%.1f pres=%.1f\n",
               f, draws / f, static_buf / f, 100.0 * static_buf / d, rep_static / f, 100.0 * rep_static / d,
               runs_ge4 / f, draws_in_runs_ge4 / f, 100.0 * draws_in_runs_ge4 / d, rep_seq / f, 100.0 * rep_seq / d,
               rep_pt / f, 100.0 * rep_pt / d,
               flushes_fbo / f, flushes_hud / f, flushes_sc / f, flushes_other / f,
               g_pr_blits[0] / f, g_pr_blits[1] / f, g_pr_blits[2] / f, g_pr_blits[3] / f);
        frames = draws = static_buf = rep_static = rep_pt = rep_seq = runs_ge4 = draws_in_runs_ge4 = 0;
        flushes_fbo = flushes_hud = flushes_sc = flushes_other = 0;
        memset(g_pr_blits, 0, sizeof(g_pr_blits));
    }
} g_pr;
void flush_pass(u32 why) {
    if (g_pass.cmds.empty() || g_pass.flushing) return;
    if (g_pass_reuse) g_pr.on_flush(why);
    static const bool spike_log = getenv("F1CE_SPIKE_LOG") != nullptr;
    const double t0 = spike_log ? emscripten_get_now() : 0.0;
    g_pass.flushing = true;
    g_pass.f_flushes++;
    g_pass.f_cmds += (u32)g_pass.cmds.size();
    g_pass.f_idx_b += (u32)g_pass.idx.size();
    g_pass.f_vtx_b += (u32)(g_pass.vtx.size() + g_pull.stream.size()) * 4u;
    g_pass.f_ubo_b += (u32)g_pass.ubo.size();
    if (why == 0) g_pass.f_bt_fbo++;
    else if (why == 8) g_pass.f_bt_hud++;
    else if (why == 9) g_pass.f_bt_sc++;
    g_pass.f_why[why < 8u ? why : 0u]++;
    g_flush_why_win[why < 10u ? why : 0u]++;
    g_flush_cmds_win += g_pass.cmds.size();
    const u32 slot = g_pass.pool_slot;
    g_pass.pool_slot = (g_pass.pool_slot + 1u) & (PassBatch::POOL - 1u);
    const GLuint pass_ibo = g_pass.ibo_pool[slot];
    const GLuint pass_vbo = g_pass.vbo_pool[slot];
    const GLuint pass_ubo = g_pass.ubo_pool[slot];
    if (!g_pass.idx.empty()) {
        bind_copy_write(pass_ibo);
        glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)g_pass.idx.size(), g_pass.idx.data(), GL_STREAM_DRAW);
        WEB_UP(idx, g_pass.idx.size());
    }
    const u32 stream_base = g_pull.data.size() / 4;
    if (!g_pull.stream.empty()) {
        g_pull.write(stream_base, g_pull.stream.size() / 4, g_pull.stream.data());
        WEB_UP(vtx, g_pull.stream.size() * 4);
        g_pass.f_vtx_pass++;
    }
    if (!g_pass.vtx.empty()) {
        bind_vbo(pass_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(g_pass.vtx.size() * 4), g_pass.vtx.data(), GL_STREAM_DRAW);
        WEB_UP(vtx, g_pass.vtx.size() * 4);
        g_pass.f_vtx_pass++;
    }
    if (!g_pass.ubo.empty()) {
        glBindBuffer(GL_UNIFORM_BUFFER, pass_ubo);
        glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)g_pass.ubo.size(), g_pass.ubo.data(), GL_STREAM_DRAW);
        WEB_UP(c, g_pass.ubo.size());
    }
    static float cur_const[16][4];
    static bool cur_const_init = false;
    if (!cur_const_init) {
        for (int i = 0; i < 16; i++) { cur_const[i][0] = cur_const[i][1] = cur_const[i][2] = 0.0f; cur_const[i][3] = 1.0f; }
        cur_const_init = true;
    }
    u32 nondef_const = 0;
    u32 cur_ubo_d = ~0u, cur_ubo_p = ~0u, cur_tu_off = ~0u;
    Program* cur_tu_p = nullptr;
    const PassCmd* md_prev = nullptr;
    for (const PassCmd& cmd : g_pass.cmds) {
        if (cmd.kind == PassCmd::CMD_ZPASS_OPEN) { glBeginQuery(ZPASS_QUERY_TARGET, cmd.query); md_prev = nullptr; continue; }
        if (cmd.kind == PassCmd::CMD_ZPASS_CLOSE) { glEndQuery(ZPASS_QUERY_TARGET); md_prev = nullptr; continue; }
        if (g_md_census) { md_census_step(md_prev, cmd); md_prev = &cmd; }
        if (g_pass_reuse) g_pr.step(cmd, g_tgt_class);
        Program* p = cmd.p;
        if (g_cur_prog != p->prog) { glUseProgram(p->prog); g_cur_prog = p->prog; }
        if (cmd.ubo_d_off != cur_ubo_d) {
            glBindBufferRange(GL_UNIFORM_BUFFER, 0, pass_ubo, (GLintptr)cmd.ubo_d_off, 16 * 16);
            cur_ubo_d = cmd.ubo_d_off;
        }
        if (cmd.ubo_p_off != cur_ubo_p) {
            glBindBufferRange(GL_UNIFORM_BUFFER, 1, pass_ubo, (GLintptr)cmd.ubo_p_off, 16 * 16);
            cur_ubo_p = cmd.ubo_p_off;
        }
        if (cmd.fc_count && p->loc_fc >= 0) {
            const float* fc = g_pass.floats.data() + cmd.fc_off;
            if (g_no_state_cache || p->u_fc.size() != cmd.fc_count || memcmp(p->u_fc.data(), fc, cmd.fc_count * 4) != 0) {
                glUniform4fv(p->loc_fc, (GLsizei)(cmd.fc_count / 4), fc);
                p->u_fc.assign(fc, fc + cmd.fc_count);
            }
        }
        apply_state_vals(cmd.state);
        if ((int)cmd.a2c != g_a2c) {
            if (cmd.a2c) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            else glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            g_a2c = (int)cmd.a2c;
        }
        for (u32 m = cmd.tex_mask; m; ) {
            const u32 u = (u32)__builtin_ctz(m); m &= m - 1;
            const GLuint t = cmd.tex[u];
            if (cmd.cube_mask >> u & 1) {
                if (g_bound_cube[u] != t) { active_unit(u); glBindTexture(GL_TEXTURE_CUBE_MAP, t); g_bound_cube[u] = t; }
            } else if (g_bound_tex[u] != t) {
                active_unit(u); bind_tex2d(t);
            }
        }
        if (cmd.tex_u_off != ~0u && !(p == cur_tu_p && cmd.tex_u_off == cur_tu_off)) {
            const float* tu = g_pass.floats.data() + cmd.tex_u_off;
            uniform_cached(p->loc_lod_bias, p->u_lod_bias, tu, glUniform1fv, 16);
            uniform_cached(p->loc_flip, p->u_flip, tu + 16, glUniform1fv, 16);
            uniform_cached(p->loc_tex_scale, p->u_tex_scale, tu + 32, glUniform2fv, 16);
            uniform_cached(p->loc_depth, p->u_depth, tu + 64, glUniform1fv, 16);
            uniform_cached(p->loc_remap, p->u_remap, tu + 80, glUniform1fv, 16);
            cur_tu_p = p;
            cur_tu_off = cmd.tex_u_off;
        }
        if (cmd.vtex_mask) {
            bool touched = false;
            for (u32 m = cmd.vtex_mask; m; ) {
                const u32 u = (u32)__builtin_ctz(m); m &= m - 1;
                const GLuint t = cmd.tex[16 + u];
                if (g_bound_tex[16 + u] != t) {
                    active_unit(16 + u);
                    bind_tex2d(t);
                    touched = true;
                }
            }
            if (touched) active_unit(0);
        }
        if (g_vpull) {
            // Zero selects the normal attribute (disabled arrays supply constant values).
            GLint bases[16] = {};
            if (cmd.pull) for (u32 m = cmd.active; m; m &= m - 1) {
                const u32 i = __builtin_ctz(m);
                bases[i] = 1 + cmd.attr_off[i] / 16 + ((cmd.vtx_is_pass_mask >> i & 1) ? stream_base : 0);
            }
            pull_bases(*p, bases);
        }
        if (cmd.pull) {
            g_pull.bind(cmd.idx_is_pass ? pass_ibo : cmd.static_ibo);
        } else if (cmd.pass_vao) {
            bind_pass_vao(slot, cmd.active, pass_vbo, pass_ibo);
        } else {
            GLuint want_buf[16];
            for (u32 m = cmd.active; m; ) {
                const u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                want_buf[i] = (cmd.vtx_is_pass_mask >> i & 1) ? pass_vbo : cmd.attr_buf[i];
            }
            const GLuint want_ibo = cmd.idx_is_pass ? pass_ibo : cmd.static_ibo;
            bind_web_vao_or_fallback(cmd.active, cmd.can_vao, want_buf, cmd.attr_off, want_ibo);
        }
        if (nondef_const & ~cmd.const_attr_mask & ~cmd.active) {
            for (u32 m = nondef_const & ~cmd.const_attr_mask & ~cmd.active; m; ) {
                const u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                glVertexAttrib4f(i, 0.0f, 0.0f, 0.0f, 1.0f);
                cur_const[i][0] = cur_const[i][1] = cur_const[i][2] = 0.0f; cur_const[i][3] = 1.0f;
                nondef_const &= ~(1u << i);
            }
        }
        if (cmd.const_attr_mask) {
            const float* cv = g_pass.floats.data() + cmd.const_attr_off;
            for (u32 m = cmd.const_attr_mask; m; cv += 4) {
                const u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                if (memcmp(cur_const[i], cv, 16) != 0) {
                    glVertexAttrib4fv(i, cv);
                    memcpy(cur_const[i], cv, 16);
                }
                if (cv[0] != 0.0f || cv[1] != 0.0f || cv[2] != 0.0f || cv[3] != 1.0f) nondef_const |= 1u << i;
                else nondef_const &= ~(1u << i);
            }
        }
        note_pipe(pipe_record(p->vh, p->fh, cmd.state, cmd.a2c, cmd.mode, cmd.active, g_tgt_class));
        ++g_web_perf.draws;
        glDrawElements(cmd.mode, (GLsizei)cmd.idx_count, cmd.idx_u16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT,
                       reinterpret_cast<const void*>(static_cast<uintptr_t>(cmd.idx_is_pass ? cmd.idx_off : 0u)));
    }
    if (nondef_const) {
        for (u32 m = nondef_const; m; ) {
            const u32 i = (u32)__builtin_ctz(m); m &= m - 1;
            glVertexAttrib4f(i, 0.0f, 0.0f, 0.0f, 1.0f);
            cur_const[i][0] = cur_const[i][1] = cur_const[i][2] = 0.0f; cur_const[i][3] = 1.0f;
        }
    }
    g_pass.idx.clear();
    g_pass.vtx.clear();
    g_pull.stream.clear();
    g_pass.ubo.clear();
    g_pass.floats.clear();
    g_pass.cmds.clear();
    g_pass.last_ubo_d = ~0u;
    g_pass.last_ubo_p = ~0u;
    g_pass.last_tex_u_off = ~0u;
    g_pass.last_fc_off = ~0u;
    g_pass.last_fc_count = 0;
    g_pass.flushing = false;
    if (spike_log) g_pass.f_flush_ms += emscripten_get_now() - t0;
}

// Evaluates the 32x1 per-car track lighting LUT pass (prog vh=89a4047e177c3652 / fh=577a52af41813319) directly on CPU.
// The game draws 32 GL_POINTS sampling a static 2048x2048 DXT1 track lightmap in guest memory into a 32x1 main-memory
// render target; doing it via WebGL2 + glGetBufferSubData stalls Chromium's GPU-process IPC 29-60 ms per call even
// after GLsync signals (7.25-8.80 ms/frame average + 74-87 ms worst_p50). Decoding 32 DXT1 bilinear taps on CPU takes
// ~3 us with zero GPU sync and exact 60 Hz lighting.
static inline int wrap_texel(int c, int dim, u32 mode) {
    if (mode == 1) {   // REPEAT
        int r = c % dim;
        return r < 0 ? r + dim : r;
    }
    if (mode == 2) {   // MIRRORED_REPEAT
        int p = dim * 2;
        int r = c % p;
        if (r < 0) r += p;
        return r >= dim ? p - 1 - r : r;
    }
    return c < 0 ? 0 : (c >= dim ? dim - 1 : c);   // CLAMP_TO_EDGE / BORDER
}
static inline void dxt1_texel_rgb(const u8* data, u32 bw, int x, int y, float out[3]) {
    const u8* blk = data + ((size_t)(y >> 2) * bw + (u32)(x >> 2)) * 8;
    const u32 c0 = (u32)blk[0] | ((u32)blk[1] << 8);
    const u32 c1 = (u32)blk[2] | ((u32)blk[3] << 8);
    const u32 codes = (u32)blk[4] | ((u32)blk[5] << 8) | ((u32)blk[6] << 16) | ((u32)blk[7] << 24);
    const u32 idx = (codes >> (2 * (((y & 3) << 2) | (x & 3)))) & 3u;
    auto ch = [](u32 c, int sh, int bits) -> u32 {
        u32 v = (c >> sh) & ((1u << bits) - 1u);
        return (v << (8 - bits)) | (v >> (2 * bits - 8));
    };
    const u32 r0 = ch(c0, 11, 5), g0 = ch(c0, 5, 6), b0 = ch(c0, 0, 5);
    const u32 r1 = ch(c1, 11, 5), g1 = ch(c1, 5, 6), b1 = ch(c1, 0, 5);
    u32 r, g, b;
    if (idx == 0) { r = r0; g = g0; b = b0; }
    else if (idx == 1) { r = r1; g = g1; b = b1; }
    else if (c0 > c1) {
        if (idx == 2) { r = (2 * r0 + r1) / 3; g = (2 * g0 + g1) / 3; b = (2 * b0 + b1) / 3; }
        else { r = (r0 + 2 * r1) / 3; g = (g0 + 2 * g1) / 3; b = (b0 + 2 * b1) / 3; }
    } else {
        if (idx == 2) { r = (r0 + r1) >> 1; g = (g0 + g1) >> 1; b = (b0 + b1) >> 1; }
        else { r = g = b = 0; }
    }
    out[0] = r * (1.0f / 255.0f);
    out[1] = g * (1.0f / 255.0f);
    out[2] = b * (1.0f / 255.0f);
}
static inline float lin_to_srgb_ch(float c) {
    c = c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}
bool try_cpu_lighting_lut(Surface* target, const Program* p, bool indexed) {
    static const bool disabled = getenv("F1CE_NO_CPU_LUT") && atoi(getenv("F1CE_NO_CPU_LUT")) != 0;
    if (disabled || !target->main_ea || target->height != 1 || target->width == 0 || target->width > 64) return false;
    if (p->fh != 0x577a52af41813319ull || p->vh != 0x89a4047e177c3652ull) return false;
    if (g_prim != 1 || (reg(0x0310) & 1) || (reg(0x0A74) & 1) || (reg(0x0304) & 1)) return false;
    if ((target->format & 0x1F) == 9) return false;   // B8 handled by GPU path
    const u32 ctl0 = reg(0x1A0C), fmt_reg = reg(0x1A04), addr = reg(0x1A08), rect = reg(0x1A18);
    if (!(ctl0 & 0x80000000) || (fmt_reg & 4) || (fmt_reg & 0x4000)) return false;
    const u32 base_fmt = ((fmt_reg >> 8) & 0xFF) & ~0x60u;
    if (base_fmt != 0x86) return false;   // DXT1
    if (((addr >> 20) & 0xF) != 0 || ((addr >> 12) & 0xF) == 1 || (reg(0x1A10) & 0xFFFF) != 0xaae4) return false;
    const u32 tw = rect >> 16, th = rect & 0xFFFF;
    if (tw < 4 || th < 4 || tw > 4096 || th > 4096) return false;
    const u32 tex_ea = location_to_ea(reg(0x1A00), (fmt_reg & 3) == 2);
    const u8* tex_data = gmem(tex_ea);
    const u32 bw = (tw + 3) >> 2;
    const u32 wrap_s = addr & 0xFu, wrap_t = (addr >> 8) & 0xFu;
    const bool mag_linear = ((reg(0x1A14) >> 24) & 0xF) != 1;
    const bool encode_srgb = srgb_output();
    const u32 cmask = reg(0x0324);
    const bool wr_r = ((cmask >> 16) & 0xFF) != 0, wr_g = ((cmask >> 8) & 0xFF) != 0;
    const bool wr_b = (cmask & 0xFF) != 0, wr_a = ((cmask >> 24) & 0xFF) != 0;
    const u32 dst_ea = target->main_ea;
    const u32 w = target->width;
    if (!guest_write_ok(dst_ea, w * 4, "RSX CPU lighting LUT")) return false;
    const float vp_sx = regf(0x0A20), vp_ox = regf(0x0A30);
    const float c256x = vp_consts[256 * 4 + 0], c256z = vp_consts[256 * 4 + 2];
    const float c258x = vp_consts[258 * 4 + 0], c258z = vp_consts[258 * 4 + 2];
    const float c259x = vp_consts[259 * 4 + 0], c259z = vp_consts[259 * 4 + 2];
    const float c467x = vp_consts[467 * 4 + 0], c467y = vp_consts[467 * 4 + 1], c467z = vp_consts[467 * 4 + 2];
    auto eval_vert = [&](u32 v) {
        float a0[4], a1[4];
        fetch_attr(0, v, a0);
        fetch_attr(1, v, a1);
        const float ndc_x = a0[0] * c467z - c467y;
        const int px = (int)floorf(ndc_x * vp_sx + vp_ox);
        if (px < 0 || px >= (int)w) return;
        const float u = a1[0] * c256x + a1[1] * c258x + c259x + c467x;
        const float vv = a1[0] * c256z + a1[1] * c258z + c259z + c467x;
        float rgb[3];
        if (mag_linear) {
            const float fx = u * (float)tw - 0.5f, fy = vv * (float)th - 0.5f;
            const int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
            const float tx = fx - (float)x0, ty = fy - (float)y0;
            const int wx0 = wrap_texel(x0, (int)tw, wrap_s), wx1 = wrap_texel(x0 + 1, (int)tw, wrap_s);
            const int wy0 = wrap_texel(y0, (int)th, wrap_t), wy1 = wrap_texel(y0 + 1, (int)th, wrap_t);
            float c00[3], c10[3], c01[3], c11[3];
            dxt1_texel_rgb(tex_data, bw, wx0, wy0, c00);
            dxt1_texel_rgb(tex_data, bw, wx1, wy0, c10);
            dxt1_texel_rgb(tex_data, bw, wx0, wy1, c01);
            dxt1_texel_rgb(tex_data, bw, wx1, wy1, c11);
            for (int k = 0; k < 3; k++) {
                float top = c00[k] + (c10[k] - c00[k]) * tx;
                float bot = c01[k] + (c11[k] - c01[k]) * tx;
                rgb[k] = top + (bot - top) * ty;
            }
        } else {
            const int wx = wrap_texel((int)floorf(u * (float)tw), (int)tw, wrap_s);
            const int wy = wrap_texel((int)floorf(vv * (float)th), (int)th, wrap_t);
            dxt1_texel_rgb(tex_data, bw, wx, wy, rgb);
        }
        if (encode_srgb) for (int k = 0; k < 3; k++) rgb[k] = lin_to_srgb_ch(rgb[k]);
        auto to_u8 = [](float f) -> u32 {
            int iv = (int)(f * 255.0f + 0.5f);
            return (u32)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
        };
        const u32 out_px = (wr_a ? 0xFF000000u : 0u) | (wr_r ? (to_u8(rgb[0]) << 16) : 0u) |
                           (wr_g ? (to_u8(rgb[1]) << 8) : 0u) | (wr_b ? to_u8(rgb[2]) : 0u);
        st32(dst_ea + (u32)px * 4, out_px);
    };
    if (!indexed) {
        for (const auto& r : g_array_ranges)
            for (u32 j = 0; j < r.count; j++) eval_vert(r.first + j);
    } else {
        const u32 ifmt = reg(0x1820);
        const bool u16idx = ((ifmt >> 4) & 0xF) == 1;
        const bool restart = (reg(0x1DAC) & 1) != 0;
        const u32 rv = reg(0x1DB0);
        const u32 iea = location_to_ea(reg(0x181C), (ifmt & 0xF) != 0);
        const u32 isz = u16idx ? 2u : 4u;
        for (const auto& r : g_index_ranges) {
            for (u32 j = 0; j < r.count; j++) {
                const u32 v = u16idx ? (u32)ld16(iea + (r.first + j) * isz) : ld32(iea + (r.first + j) * isz);
                if (restart && v == (u16idx && rv >= 0xFFFF ? 0xFFFFu : rv)) continue;
                eval_vert(v);
            }
        }
    }
    for (u32 n = 0; n < target->wb_count; n++) {
        auto& sl = target->wb_ring[(target->wb_head + n) % Surface::WB_SLOTS];
        if (sl.fence) { glDeleteSync(sl.fence); sl.fence = nullptr; }
    }
    target->wb_head = 0;
    target->wb_count = 0;
    target->wb_pending = false;
    target->wb_dirty = false;
    if (target->wb_done % 300 == 0) {
        std::string t;
        for (u32 x = 0; x < std::min(w, 24u); x++) { char b[12]; snprintf(b, sizeof(b), " %08x", ld32(dst_ea + x * 4)); t += b; }
        LOG_I("rsx: cpu lighting table %08x:%s", dst_ea, t.c_str());
    }
    target->wb_done++;
    g_draws++;
    return true;
}

void draw(bool indexed) {
    if (rsx::g_report_want.load(std::memory_order_relaxed)) zpass_service();   // the game waits for a report
    if (zpass_draw_noop()) return;   // zero color/depth/stencil writes with no active GL occlusion query
    if (reg(0x0194) == CTX_LOCAL && cube_face_skipped(g_cube_faces, reg(0x0210), g_frame)) return;
    u64 t0 = draw_prof_usec();
    if (g_no_state_cache) { g_tgt_valid = g_state_valid = false; g_cur_prog = 0; }
    static std::vector<float> fp_consts;   // Reuse the render thread's scratch storage between draws.
    // Run the CPU 1-row lighting LUT path before bind_target() so it never triggers a zero-draw FBO switch.
    if (reg(0x0194) == CTX_MAIN) {
        const u32 lw = reg(0x0200) >> 16, lh = reg(0x0204) >> 16;
        if (lh == 1 && lw > 0 && lw <= 64) {
            Surface* ls = get_surface(reg(0x0210) | MAIN_SURFACE_KEY, lw, lh, reg(0x0208));
            ls->main_ea = io_offset_to_ea(reg(0x0210));
            ls->pitch = reg(0x020C) & 0xFFFF;
            if (Program* lp = get_program(fp_consts, true); lp && try_cpu_lighting_lut(ls, lp, indexed)) return;
        }
    }
    // Resolve program readiness and hoist MSAA resolves for actually-sampled units BEFORE bind_target() so:
    // (1) draws whose program is still linking never trigger an empty FBO switch, and
    // (2) draws sampling a dirty MSAA surface (e.g. 3050/794/3213) never bind new_target -> resolve_ms -> rebind new_target.
    const u32 dst_ctx = reg(0x0194), dst_off = reg(0x0210);
    const u32 dw = reg(0x0200) >> 16, dh = reg(0x0204) >> 16;
    if (!dw || !dh || (dst_ctx != CTX_LOCAL && dst_ctx != CTX_MAIN)) return;
    const bool dst_main = dst_ctx == CTX_MAIN;
    const bool is_cube_face = !dst_main && dw == dh && (reg(0x0A74) & 1) && (dw == 256 || g_cube_faces.count(dst_off));
    const bool critical_pass = !is_cube_face && (dst_main ||
                                                 (dw <= 320 || dh <= 320) ||
                                                 (!(reg(0x0A74) & 1) &&
                                                  (!(reg(0x0310) & 1) || g_last_frame_draws.load(std::memory_order_relaxed) < 800)));
    static const bool spike_log_p = getenv("F1CE_SPIKE_LOG") != nullptr;
    const double tp0 = spike_log_p ? emscripten_get_now() : 0.0;
    Program* p = get_program(fp_consts, critical_pass);
    if (p && p->scene != g_frame_scene) { p->scene = g_frame_scene; db_record_tag(p->vh, p->fh, g_frame_scene); }   // (prelink by scene)
    const bool ready = p && p->prog && (!p->linking || program_linked(*p, critical_pass));
    if (spike_log_p) g_pass.f_prog_ms += emscripten_get_now() - tp0;
    if (!ready) return;
    if (!g_ms_surfaces.empty() && p->tex_used) {
        for (u32 moff : g_ms_surfaces) {
            auto mit = g_surfaces.find(moff);
            if (mit == g_surfaces.end() || !mit->second.ms_dirty) continue;
            const u32 doff = mit->second.ms_depth_offset;
            for (u32 tm = p->tex_used; tm; ) {
                const u32 u = (u32)__builtin_ctz(tm);
                tm &= tm - 1;
                if (!(reg(0x1A0C + u * 0x20) & 0x80000000) || (reg(0x1A04 + u * 0x20) & 4)) continue;
                const u32 toff = reg(0x1A00 + u * 0x20);
                if (toff == moff || (doff && toff == doff)) {
                    resolve_ms(mit->second);
                    break;
                }
            }
        }
    }
    Surface* target = bind_target();
    if (!target || cube_face_skipped(g_cube_faces, target->offset, g_frame)) return;
    color_writes(target, reg(0x0324) != 0);
    if (target->main_ea && target->height == 1 && try_cpu_lighting_lut(target, p, indexed)) return;
    static const int dump_prog = getenv("F1CE_DUMP_ON_PROG") ? atoi(getenv("F1CE_DUMP_ON_PROG")) : -1;
    static u64 dumped_frame = ~0ull;
    const bool dump_now = (int)p->prog == dump_prog && g_frame % 300 == 0 && dumped_frame != g_frame;
    static const long long trace_frame = getenv("F1CE_TRACE_FRAME") ? atoll(getenv("F1CE_TRACE_FRAME")) : -1;
    const bool batching = pass_batch_on() && g_vc_ubo && p->compact_vc && !dump_now && !trace_on(trace_frame) && !g_no_state_cache;
    PassCmd bcmd;
    if (batching) {
        bcmd.p = p;
    } else {
        flush_pass(7);
        if (g_cur_prog != p->prog) { glUseProgram(p->prog); g_cur_prog = p->prog; }
    }
    {   // debug: F1CE_FC_LOG=<fp offset hex> logs that program's first constants every 30 frames
        static const u32 fc_fp = getenv("F1CE_FC_LOG") ? (u32)strtoul(getenv("F1CE_FC_LOG"), nullptr, 16) : ~0u;
        static u64 last = ~0ull;
        if (reg(0x08E4) == fc_fp && g_frame % 30 == 0 && last != g_frame && fp_consts.size() >= 4) {
            last = g_frame;
            LOG_I("fc log frame %llu: FC0 = %g %g %g %g", (unsigned long long)g_frame, fp_consts[0], fp_consts[1], fp_consts[2], fp_consts[3]);
        }
    }
    u64 t1 = draw_prof_usec();
    g_prof.program += t1 - t0;
    const bool first_of_prog = p->seen == 0;
    if (p->seen < 3) {
        if (p->seen == 0) {
            std::string fc;
            for (size_t i = 0; i < fp_consts.size(); i++) { char b[24]; snprintf(b, sizeof(b), "%s%g", i % 4 ? "," : " | ", fp_consts[i]); fc += b; }
            LOG_I("rsx draw: prog %u fp @%08x hash %016llx consts:%s", p->prog, reg(0x08E4), (unsigned long long)p->fh, fc.c_str());
        }
        LOG_I("rsx draw: prog %u -> surface %08x (%ux%u) blend=%x sf=%08x df=%08x cmask=%08x alpha_test=%x fc0=%g,%g,%g,%g", p->prog,
              target->offset, target->width, target->height, reg(0x0310), reg(0x0314), reg(0x0318), reg(0x0324),
              reg(0x0304), fp_consts.size() > 0 ? fp_consts[0] : 0.f, fp_consts.size() > 1 ? fp_consts[1] : 0.f,
              fp_consts.size() > 2 ? fp_consts[2] : 0.f, fp_consts.size() > 3 ? fp_consts[3] : 0.f);
        p->seen++;
    }
    if (first_of_prog)
        for (u32 u = 0; u < 4; u++)   // vertex texture units (0x0900 + 0x20 * u)
            if (reg(0x090C + u * 0x20) & 0x80000000)
                LOG_I("   vtex %u: offset=%08x format=%08x addr=%08x ctl0=%08x ctl3=%08x filter=%08x rect=%08x", u,
                      reg(0x0900 + u * 0x20), reg(0x0904 + u * 0x20), reg(0x0908 + u * 0x20), reg(0x090C + u * 0x20),
                      reg(0x0910 + u * 0x20), reg(0x0914 + u * 0x20), reg(0x0918 + u * 0x20));
    if (first_of_prog)
        for (size_t i = 0; i + 3 < fp_consts.size(); i += 4)
            LOG_I("   FC[%zu] = %g %g %g %g", i / 4, fp_consts[i], fp_consts[i + 1], fp_consts[i + 2], fp_consts[i + 3]);
    if ((reg(0x08E4) & ~3u) == g_watch_fp) {
        static bool offs_logged = false;
        if (!offs_logged) {
            offs_logged = true;
            for (u32 k = 0; k < 0x600; k += 16)   // raw program words (halfword-swapped as the decoder sees them)
                LOG_I("watch fp: +%03x %08x %08x %08x %08x", k, fp_word(mem::RSX_LOCAL + g_watch_fp + k),
                      fp_word(mem::RSX_LOCAL + g_watch_fp + k + 4), fp_word(mem::RSX_LOCAL + g_watch_fp + k + 8),
                      fp_word(mem::RSX_LOCAL + g_watch_fp + k + 12));
            u32 sz;
            u64 fh = hash_fp(mem::RSX_LOCAL + g_watch_fp, sz) ^ ((u64)(reg(0x1D60) & 0x4E) << 56);
            auto fit = g_fp_cache.find(fh);
            LOG_I("watch fp: program size %x hash %016llx", sz, (unsigned long long)fh);
            if (fit != g_fp_cache.end()) {
                std::string o;
                for (u32 k = 0; k < fit->second.second.const_offsets.size(); k++) { char b[16]; snprintf(b, sizeof(b), " %u:%03x", k, fit->second.second.const_offsets[k]); o += b; }
                LOG_I("watch fp: constant offsets%s", o.c_str());
            }
        }
        static int wl = 0;
        if (wl++ < 40 && fp_consts.size() >= 60)
            LOG_I("watch fp: draw frame %llu FC11=%g,%g,%g FC12=%g,%g,%g FC13=%g FC14=%g,%g,%g", (unsigned long long)g_frame,
                  fp_consts[44], fp_consts[45], fp_consts[46], fp_consts[48], fp_consts[49], fp_consts[50], fp_consts[52],
                  fp_consts[56], fp_consts[57], fp_consts[58]);
    }
    if (batching) {
        // VP UBO and FP constants are committed atomically after all potentially-flushing texture/vertex work.
    } else if (g_vc_ubo) {
        if (p->compact_vc) {
            glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_vp_constants);
            if (g_vcd_dirty || g_vcd_nonbatch_stale) {
                glBufferData(GL_UNIFORM_BUFFER, 16 * 16, vp_consts + 256 * 4, GL_STREAM_DRAW);
                WEB_UP(c, 16 * 16);
                g_vcd_dirty = false;
                g_vcd_nonbatch_stale = false;
            }
        } else {
            glBindBufferBase(GL_UNIFORM_BUFFER, 2, g_vp_constants_full);
            if (g_vp_dirty_lo <= g_vp_dirty_hi) {
                glBufferSubData(GL_UNIFORM_BUFFER, g_vp_dirty_lo * 16, (g_vp_dirty_hi - g_vp_dirty_lo + 1) * 16, vp_consts + g_vp_dirty_lo * 4);
                WEB_UP(c, (g_vp_dirty_hi - g_vp_dirty_lo + 1) * 16);
                g_vp_dirty_lo = 468;
                g_vp_dirty_hi = 0;
            }
        }
    } else
    if (p->loc_c >= 0 && p->c_ver != vp_ver) {
        u32 lo = 468, hi = 0;
        for (u32 k = 0; k < 468; k++)
            if (vp_slot_ver[k] > p->c_ver) { lo = std::min(lo, k); hi = k; }
        if (lo <= hi) { glUniform4fv(p->loc_c + (GLint)lo, (GLsizei)(hi - lo + 1), vp_consts + lo * 4); WEB_UP(c, (hi - lo + 1) * 16); }
        p->c_ver = vp_ver;
    }
    if (!batching)
    if (p->loc_fc >= 0 && (g_no_state_cache || p->u_fc.size() != fp_consts.size() ||
                           memcmp(p->u_fc.data(), fp_consts.data(), fp_consts.size() * 4) != 0)) {
        glUniform4fv(p->loc_fc, (GLsizei)(fp_consts.size() / 4), fp_consts.data());
        p->u_fc = fp_consts;
    }
    const bool encode = srgb_output();
    constexpr bool fb_encode = false;
    // WebGL2 lacks GL_FRAMEBUFFER_SRGB; shader-side sRGB encoding before ONE/ONE additive bloom/glare passes inflates
    // small linear values (0.15 -> 0.42) and clips bright sky/cars to pure white (#ffffff).
    const bool additive_blend = (reg(0x0310) & 1) && ((reg(0x0314) & 0xFFFF) == 1) && ((reg(0x0318) & 0xFFFF) == 1);
    {
        const float scale[4] = {regf(0x0A20), regf(0x0A24), regf(0x0A28), regf(0x0A2C)};
        const float offset[4] = {regf(0x0A30), regf(0x0A34), regf(0x0A38), regf(0x0A3C)};
        const float surface[4] = {(float)target->width, (float)target->height, (reg(0x1D88) >> 12) & 1 ? 1.0f : 0.0f, 0};
        const float alpha[4] = {(reg(0x0304) & 1) ? 1.0f : 0.0f, (float)((s32)reg(0x0308) - 0x200), (reg(0x030C) & 255) / 255.0f,
                                (!fb_encode && encode && !additive_blend) ? 1.0f : 0.0f};
        // FOG_MODE: LINEAR 0x2601, EXP 0x0800, EXP2 0x0801, EXP_ABS 0x0802, EXP2_ABS 0x0803, LINEAR_ABS 0x0804
        u32 fm = reg(0x08CC);
        float mode = fm == 0x0800 ? 1.f : fm == 0x0801 ? 2.f : fm == 0x0802 ? 4.f : fm == 0x0803 ? 5.f : fm == 0x0804 ? 3.f : 0.f;
        const float fog[4] = {mode, regf(0x08D0), regf(0x08D4), 0};
        const float res[2] = {target->scale_x, target->scale_y};
        const float ui = (target->scale_x != 1 || target->scale_y != 1) && !(reg(0x0A74) & 1) ? 1.0f : 0.0f;   // (see sample_unit: no depth test)
        if (g_vc_ubo) {
            float st[24];
            memcpy(st + 0, scale, 16);
            memcpy(st + 4, offset, 16);
            memcpy(st + 8, surface, 16);
            memcpy(st + 12, alpha, 16);
            memcpy(st + 16, fog, 16);
            st[20] = res[0]; st[21] = res[1]; st[22] = ui; st[23] = 0.0f;
            if (memcmp(g_vcp_state, st, sizeof(st)) != 0) {
                memcpy(g_vcp_state, st, sizeof(st));
                g_vcp_dirty = true;
            }
            if (!batching) {
                glBindBufferBase(GL_UNIFORM_BUFFER, 1, g_vp_constants_p);
                if (g_vcp_dirty || g_vcp_nonbatch_stale) {
                    float blk[64];
                    memcpy(blk, vp_consts + 458 * 4, 10 * 16);
                    memcpy(blk + 40, g_vcp_state, sizeof(g_vcp_state));
                    glBufferData(GL_UNIFORM_BUFFER, sizeof(blk), blk, GL_STREAM_DRAW);
                    WEB_UP(c, sizeof(blk));
                    g_vcp_dirty = false;
                    g_vcp_nonbatch_stale = false;
                }
            }
        } else {
            uniform_cached(p->loc_scale, p->u_scale, scale, glUniform4fv, 1);
            uniform_cached(p->loc_offset, p->u_offset, offset, glUniform4fv, 1);
            uniform_cached(p->loc_surface, p->u_surface, surface, glUniform4fv, 1);
            uniform_cached(p->loc_alpha, p->u_alpha, alpha, glUniform4fv, 1);
            uniform_cached(p->loc_fog, p->u_fog, fog, glUniform4fv, 1);
            uniform_cached(p->loc_res_scale, p->u_res, res, glUniform2fv, 1);
            if (p->loc_ui_clamp >= 0 && p->u_ui != ui) { p->u_ui = ui; glUniform1fv(p->loc_ui_clamp, 1, &p->u_ui); }
        }
    }
    u64 ta0 = draw_prof_usec();
    g_prof.t_pre += ta0 - t1;
    if (batching) {
        const u32 cur[13] = {reg(0x0310), reg(0x0314), reg(0x0318), reg(0x0320), reg(0x031C), reg(0x0A74), reg(0x0A6C),
                             reg(0x0A70), reg(0x0324), reg(0x183C), reg(0x1830), reg(0x1834), reg(0x1D88) & 0x1000};
        memcpy(bcmd.state, cur, sizeof(cur));
    } else {
        apply_state();
    }
    g_prof.t_apply += draw_prof_usec() - ta0;

    // textures
    u64 tu0 = draw_prof_usec();   // (the whole unit loop: a clock read per unit cost ~1 ms per frame)
    float flips[16] = {}, depth_funcs[16] = {}, tex_scale[32], remaps[16];
    float lod_bias[16] = {};
    if (p->tex_used) {
    if (p->loc_remap >= 0) std::fill(remaps, remaps + 16, (float)0xaae4);
    if (p->loc_tex_scale >= 0) std::fill(tex_scale, tex_scale + 32, 1.0f);
    for (u32 tmask = p->tex_used; tmask; ) {
        const u32 u = (u32)__builtin_ctz(tmask);
        tmask &= tmask - 1;
        if (!(reg(0x1A0C + u * 0x20) & 0x80000000)) continue;   // texture control0 enable
        // the unit is selected only before GL calls on it (uploads and binds act on the active unit): with the memo
        // below, a unit whose texture is already bound costs no GL call
        static const bool no_cube = getenv("F1CE_NO_CUBE") != nullptr;   // debug: sample cube maps as their +X face
        // TEXTURE_ADDRESS bits 20-23: gamma (sRGB decode per channel R, G, B, A); bits 12-15: unsigned remap
        // (1 = BIASED: x * 2 - 1, the game's normal maps). Without them normal-mapped surfaces were lit with wrong
        // normals (tyres, car body) and colour textures were too bright in the shaders' linear maths.
        u32 conv = 0;
        {
            u32 a = reg(0x1A08 + u * 0x20);
            static const bool no_gamma = getenv("F1CE_NO_TEXGAMMA") != nullptr;   // debug
            static const bool no_bias = getenv("F1CE_NO_TEXBIAS") != nullptr;     // debug
            if (!no_gamma) conv |= (a >> 20) & 0xF;
            if (!no_bias && ((a >> 12) & 0xF) == 1) conv |= 16;
        }
        if ((reg(0x1A04 + u * 0x20) & 4) && !no_cube) {   // cube map: the program declares a samplerCube here
            if (!(p->tex_used >> u & 1)) continue;   // left enabled while the cube's own faces are rendered: see rsx_vk.cpp
            if (!batching) active_unit(u);
            GLuint ct = cube_texture(u);
            if (batching) {
                bcmd.tex_mask |= 1u << u;
                bcmd.cube_mask |= 1u << u;
                bcmd.tex[u] = ct;
            } else if (g_bound_cube[u] != ct) {
                glBindTexture(GL_TEXTURE_CUBE_MAP, ct);
                g_bound_cube[u] = ct;
            }
            remaps[u] = (float)((reg(0x1A10 + u * 0x20) & 0xFFFF) | (conv << 16));
            continue;
        }
        bool from_surface;
        int depth_func;
        // per-unit memo: a frame binds the same textures with the same registers thousands of times, and each
        // lookup went through the surface, depth and texture maps (and the wrap / filter maps below)
        struct UnitMemo { u32 r[7]; u64 frame = ~0ull; u32 epoch = 0, pver = ~0u, tex_epoch = 0; GLuint t = 0; bool surf = false; int dfunc = 0; u8 stable = 0; };
        static UnitMemo memo[16][512];
        static const bool no_memo = getenv("F1CE_TEX_NOMEMO") != nullptr;   // debug
        const u32 ur[7] = {reg(0x1A00 + u * 0x20), reg(0x1A04 + u * 0x20), reg(0x1A08 + u * 0x20), reg(0x1A0C + u * 0x20),
                           reg(0x1A14 + u * 0x20), reg(0x1A18 + u * 0x20), reg(0x1840 + u * 4)};
        UnitMemo& um = memo[u][mix64((u64)ur[0] ^ ((u64)ur[1] << 32)) & 511];
        const u32 ufmt = (ur[1] >> 8) & 0xFF, ubase = ufmt & ~0x60u;
        const bool is_linear = (ufmt & 0x20) != 0 && !(ubase == 0x86 || ubase == 0x87 || ubase == 0x88);   // (DXT: see upload_texture)
        const bool is_main = (ur[1] & 3) == 2;
        const bool static_hit = !is_linear && !is_main && um.stable >= 4 && um.tex_epoch == g_tex_evict_epoch && !um.surf && um.dfunc == 0
                                && ((g_frame + u + (ur[0] >> 8)) & 15) != 0;
        bool memo_hit = !no_memo && (um.frame == g_frame || static_hit) && um.epoch == g_surf_epoch && memcmp(um.r, ur, sizeof(ur)) == 0;
        GLuint t;
        if (memo_hit) g_prof.memo_hits++; else g_prof.memo_miss++;
        if (memo_hit) {
            t = um.t; from_surface = um.surf; depth_func = um.dfunc;
            if (from_surface && resolve_for(t)) bind_target();   // antialiased surfaces: resolved when drawn since
        } else {
            active_unit(u);
            const u32 seq0 = g_tex_upload_seq;
            t = upload_texture(u, &from_surface, &depth_func);
            // not kept when a depth and a colour surface share the offset (the newer one is chosen per draw)
            bool ambiguous = depth_func == 9 || (from_surface && (depth_func == 0 || depth_func == 12) && g_depths.count(ur[0]));
            const bool same_static = !is_linear && !is_main && !ambiguous && !from_surface && depth_func == 0 && g_tex_upload_seq == seq0 && um.t == t && memcmp(um.r, ur, sizeof(ur)) == 0;
            memcpy(um.r, ur, sizeof(ur));
            um.frame = ambiguous ? ~0ull : g_frame;
            um.epoch = g_surf_epoch;
            um.tex_epoch = g_tex_evict_epoch;
            um.stable = same_static ? (u8)std::min<int>(um.stable + 1, 8) : (u8)0;
            um.pver = ~0u;
            um.t = t; um.surf = from_surface; um.dfunc = depth_func;
        }
        flips[u] = from_surface ? 1.0f : 0.0f;
        if (reg(0x1A04 + u * 0x20) & 0x4000) {   // CELL_GCM_TEXTURE_UN: coordinates in texels
            u32 rect = reg(0x1A18 + u * 0x20);
            tex_scale[u * 2] = 1.0f / (float)std::max(1u, rect >> 16);
            tex_scale[u * 2 + 1] = 1.0f / (float)std::max(1u, rect & 0xFFFF);
            static const bool un_flip = getenv("F1CE_UN_FLIP") != nullptr;   // debug experiment
            if (un_flip) flips[u] = 1.0f - flips[u];
        }
        depth_funcs[u] = (float)depth_func;
        static const bool no_pcf = getenv("F1CE_NO_PCF") != nullptr;   // debug
        if (depth_func >= 1 && depth_func <= 8 && !no_pcf && ((reg(0x1A14 + u * 0x20) >> 24) & 0xF) != 1)
            depth_funcs[u] = (float)(depth_func + 16);   // TEXTURE_FILTER mag 2 = linear: percentage-closer filtering
        {   // TEXTURE_CONTROL1 channel remap, for every format (as on the RSX): the uploads store each format in its
            // native A/R/G/B order. It was applied to A8R8G8B8 and B8 only, and the crowd's G8B8 data table (remap
            // 0xaaab: colour = G, alpha = B) then fed the wrong byte to the shader: figures without clothes.
            u32 bf = (reg(0x1A04 + u * 0x20) >> 8) & 0x9F;
            (void)bf;
            // Depth read as colour too: the decode gives the A8R8G8B8 view of D24S8 (A = depth high byte, R = mid,
            // G = low) and the game's 0xaa93 remap moves it to R/G/B, from which the motion-blur pass rebuilds depth;
            // without the remap it used the low bytes and smeared the far scenery as if it were close
            static const bool no_remap = getenv("F1CE_NO_REMAP") != nullptr;   // debug
            if (no_remap) {}
            else if (depth_func == 0 || depth_func == 12 || depth_func == 9)
                remaps[u] = (float)(reg(0x1A10 + u * 0x20) & 0xFFFF);
            if (depth_func == 0 || depth_func == 12) remaps[u] = (float)((u32)remaps[u] | (conv << 16));
            if (depth_func == 0 && !from_surface)
                remaps[u] = (float)((u32)remaps[u] | aniso_remap_bits(reg(0x1A0C + u * 0x20), reg(0x1A14 + u * 0x20)));
        }
        if (first_of_prog)
            LOG_I("   unit %u: offset=%08x fmt=%02x %ux%u %s zfunc=%d addr=%08x ctl0=%08x filter=%08x remap=%08x", u, reg(0x1A00 + u * 0x20),
                  (reg(0x1A04 + u * 0x20) >> 8) & 0xFF, reg(0x1A18 + u * 0x20) >> 16, reg(0x1A18 + u * 0x20) & 0xFFFF,
                  depth_func ? "DEPTH" : from_surface ? "surface" : "memory", depth_func, reg(0x1A08 + u * 0x20),
                  reg(0x1A0C + u * 0x20), reg(0x1A14 + u * 0x20), reg(0x1A10 + u * 0x20));
        // redundant state is skipped: the unit's binding and each texture's wrap modes are remembered
        if (batching) {
            bcmd.tex_mask |= 1u << u;
            bcmd.tex[u] = t;
        } else
        if (g_bound_tex[u] != t) { active_unit(u); bind_tex2d(t); }
        static const bool no_texfilter = getenv("F1CE_NO_TEXFILTER") != nullptr;   // debug
        if (!t) continue;
        static const int tf_mask = getenv("F1CE_TF_MASK") ? atoi(getenv("F1CE_TF_MASK")) : 15;
        if (!from_surface && !no_texfilter && (tf_mask & 1)) {
            const s32 bias = (s32)(reg(0x1A14 + u * 0x20) << 19) >> 19;
            lod_bias[u] = bias / 256.0f;
        }
        {   // debug: F1CE_DUMP_TEX_PROG=<prog> saves the textures of that program's draws in the traced frame;
            // F1CE_DUMP_TEX_HASH=<fp hash>[,<fp hash>...] the same by fragment program hash (GL names change between runs)
            static const int dump_prog = getenv("F1CE_DUMP_TEX_PROG") ? atoi(getenv("F1CE_DUMP_TEX_PROG")) : -1;
            static const std::string dump_hash = getenv("F1CE_DUMP_TEX_HASH") ? getenv("F1CE_DUMP_TEX_HASH") : "";
            static const long long tf = getenv("F1CE_TRACE_FRAME") ? atoll(getenv("F1CE_TRACE_FRAME")) : -1;
            // Format a hash only when a draw is eligible for the texture dump.
            const bool dump = trace_on(tf) && ((int)p->prog == dump_prog || (!dump_hash.empty() && [&] {
                char fh[17];
                snprintf(fh, sizeof(fh), "%016llx", (unsigned long long)p->fh);
                return dump_hash.find(fh) != std::string::npos;
            }()));
            if (dump) {
                active_unit(u);
                GLint tw = 0, th = 0;
                if (auto it = g_texture_sizes.find(t); it != g_texture_sizes.end()) {
                    tw = it->second.first;
                    th = it->second.second;
                }
                if (tw > 0 && th > 0 && tw <= 4096 && th <= 4096) {
                    std::vector<u32> px((size_t)tw * th);
                    if (read_texture_bgra(t, tw, th, px.data()))
                    {
                        char name[96];
                        snprintf(name, sizeof(name), "frame_t%u_%08x_%05llu_%dx%d.argb", u, reg(0x1A00 + u * 0x20),
                                 (unsigned long long)g_frame, tw, th);
                        if (FILE* f = fopen(name, "wb")) { fwrite(px.data(), 4, px.size(), f); fclose(f); }
                    }
                }
            }
        }
        TexParamSlot& tps = tex_param_slot(t);
        if (memo_hit && um.pver == tps.seq) continue;   // sampling state of this texture unchanged
        const u32 addr = reg(0x1A08 + u * 0x20) & 0xF0F;
        // sampling state from TEXTURE_FILTER (bits 0-12 LOD bias, signed 1/256 steps; 16-19 min filter; 24-27 mag
        // filter), CONTROL0 (bits 4-6 max anisotropy, 7-18 max LOD, 19-30 min LOD, 1/256 steps), and bit 0 = texel_coords.
        const u64 fs = ((u64)reg(0x1A14 + u * 0x20) << 32) | (reg(0x1A0C + u * 0x20) & 0x7FFFFFF0) | ((reg(0x1A04 + u * 0x20) >> 14) & 1u);
        const bool need_wrap = !tps.wrap_set || tps.addr != addr;
        const bool need_filter = !no_texfilter && !from_surface && (!tps.filter_set || tps.filter != fs);
        if (need_wrap || need_filter) {
            if (batching && (tps.wrap_set || tps.filter_set)) flush_pass(1);
            active_unit(u);   // only switch unit / touch GL when parameters on texture t actually change
            bind_tex2d(t);
            if (need_wrap) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode(addr & 0xF));
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode((addr >> 8) & 0xF));
                tps.addr = addr;
                tps.wrap_set = true;
            }
            if (need_filter) {
                u32 filt = (u32)(fs >> 32), ctl0 = (u32)fs;
                if (tf_mask & 2) glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_LOD, ((ctl0 >> 19) & 0xFFF) / 256.0f);
                if (tf_mask & 2) glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, ((ctl0 >> 7) & 0xFFF) / 256.0f);
                if ((tf_mask & 4) && g_max_anisotropy >= 1)
                    glTexParameterf(GL_TEXTURE_2D, 0x84FE /*GL_TEXTURE_MAX_ANISOTROPY_EXT*/, std::min(g_max_anisotropy, tex_anisotropy(ctl0, filt)));
                static const GLenum min_modes[8] = {GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST, GL_LINEAR, GL_NEAREST_MIPMAP_NEAREST,
                                                    GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR,
                                                    GL_LINEAR_MIPMAP_LINEAR};
                GLint levels = tps.max_level;
                GLenum minf = min_modes[(filt >> 16) & 7];
                // textures addressed in texels keep linear filtering; mipmapped road/kerb surfaces promote to trilinear with AF
                bool texel_coords = (reg(0x1A04 + u * 0x20) & 0x4000) != 0;
                static const bool texel_nearest = getenv("F1CE_TEXEL_NEAREST") != nullptr;   // debug: keep the game's filter
                if (texel_coords && !texel_nearest) minf = GL_LINEAR, filt = (filt & ~0x0F000000u) | 0x02000000u;
                if (levels == 0) minf = (minf == GL_NEAREST || minf == GL_NEAREST_MIPMAP_NEAREST || minf == GL_NEAREST_MIPMAP_LINEAR) ? GL_NEAREST : GL_LINEAR;
                else if (aniso_forced() && minf == GL_LINEAR_MIPMAP_NEAREST && !texel_coords) minf = GL_LINEAR_MIPMAP_LINEAR;
                if (tf_mask & 8) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)minf);
                if (tf_mask & 8) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, ((filt >> 24) & 0xF) == 1 ? GL_NEAREST : GL_LINEAR);
                tps.filter = fs;
                tps.filter_set = true;
            }
            tps.seq++;
        }
        um.pver = tps.seq;
    }
    if (!batching) {
        uniform_cached(p->loc_lod_bias, p->u_lod_bias, lod_bias, glUniform1fv, 16);
        uniform_cached(p->loc_flip, p->u_flip, flips, glUniform1fv, 16);
        uniform_cached(p->loc_tex_scale, p->u_tex_scale, tex_scale, glUniform2fv, 16);
        uniform_cached(p->loc_depth, p->u_depth, depth_funcs, glUniform1fv, 16);
        uniform_cached(p->loc_remap, p->u_remap, remaps, glUniform1fv, 16);
    }
    }   // if (p->tex_used)
    g_prof.t_upload += draw_prof_usec() - tu0;
    static const bool skip_vtex = getenv("F1CE_SKIP_VTEX") != nullptr;   // debug: drop draws that use vertex textures
    if (skip_vtex && p->uses_vtex) return;
    static const std::string skip_progs = getenv("F1CE_SKIP_PROG") ? "," + std::string(getenv("F1CE_SKIP_PROG")) + "," : "";
    if (!skip_progs.empty() && skip_progs.find("," + std::to_string(p->prog) + ",") != std::string::npos) return;   // debug
    if (p->uses_vtex) {
        for (u32 u = 0; u < 4; u++) {   // vertex textures (TXL in vertex programs) on GL units 16..19
            if (!(reg(0x090C + u * 0x20) & 0x80000000)) continue;
            if (batching) {
                bcmd.vtex_mask |= 1u << u;
                bcmd.tex[16 + u] = upload_vertex_texture(u);
                continue;
            }
            active_unit(16 + u);
            bind_tex2d(upload_vertex_texture(u));
        }
        if (!batching) active_unit(0);
    }

    u64 t2 = draw_prof_usec();
    g_prof.textures += t2 - t1;
    static const GLenum modes[11] = {0, GL_POINTS, GL_LINES, GL_LINE_LOOP, GL_LINE_STRIP, GL_TRIANGLES,
                                     GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN, GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLE_FAN};
    if (g_prim < 1 || g_prim > 10) return;
    GLenum mode = modes[g_prim];
    u64 ti0 = draw_prof_usec();
    DrawGeom geom;
    if (!gather_indices(indexed, geom)) return;
    const u32 min_v = geom.min_v, max_v = geom.max_v, idx_count = geom.idx_count;
    const GLintptr idx_offset = (GLintptr)geom.idx_offset;
    u32 nverts = max_v - min_v + 1;
    g_prof.t_index += draw_prof_usec() - ti0;

    bool used_cached_vao = false;
    bool idx_u16 = geom.u16;
    u32 const_attr_mask = 0;
    float const_attr_vals[16][4];
    u32 input_mask = reg(0x1FF0);
    {
    // Attribute array state of the single VAO. Unchanged attributes cost no GL calls.
    GLuint* attr_buf = g_attr_buf;
    GLuint want_buf[16];
    GLintptr want_off[16];
    u32 deferred_vtx_mask = 0;
    RegionEntry* regions[16] = {};
    u32 pull_mask = 0;
    struct Memo { u64 key, h; };
    Memo memo[16];
    u32 nmemo = 0;
    static const bool vtx_ptrcache = getenv("F1CE_VTX_PTRCACHE") == nullptr || atoi(getenv("F1CE_VTX_PTRCACHE")) != 0;   // =0: direct map lookups
    u32 active = 0;   // attributes fetched by this draw
    u32 reg_attrs = 0, reg_first = ~0u; bool reg_same = true;   // premise counters
    // Pre-scan enabled interleaved attributes (freq <= 1, stride >= 16) from the same vertex struct array so all
    // attributes in a cluster hash the shared [cluster_base + first*stride, count*stride) span once via memo.
    u32 cluster_base[16];
    {
        u32 c_min[16], c_max[16], c_stride[16], c_cnt[16], c_of[16];
        u64 c_end[16];
        u32 nc = 0;
        for (u32 cm = input_mask & 0xFFFFu; cm; ) {
            const u32 i = (u32)__builtin_ctz(cm);
            cm &= cm - 1;
            cluster_base[i] = 0;
            c_of[i] = 16;
            u32 fmt = reg(0x1740 + i * 4);
            u32 size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF, freq = fmt >> 16;
            if (!size) continue;
            u32 off = reg(0x1680 + i * 4);
            u32 ea = location_to_ea(off & 0x7FFFFFFF, off >> 31);
            cluster_base[i] = ea;
            if (freq > 1 || stride < 16) continue;
            u32 type = fmt & 0xF;
            u32 elem = type == 6 ? 4 : std::min(size, 4u) * (type == 2 ? 4 : type == 4 || type == 7 ? 1 : 2);
            if (elem > stride) continue;
            u64 end = (u64)ea + elem;
            u32 g = 0;
            for (; g < nc; g++) {
                if (c_stride[g] != stride) continue;
                u32 nmin = std::min(c_min[g], ea), nmax = std::max(c_max[g], ea);
                u64 nend = std::max(c_end[g], end);
                if (nmax - nmin < stride && nend - (u64)nmin <= (u64)stride) break;
            }
            if (g == nc) {
                c_min[g] = c_max[g] = ea;
                c_end[g] = end;
                c_stride[g] = stride;
                c_cnt[g] = 1;
                nc++;
            } else {
                c_min[g] = std::min(c_min[g], ea);
                c_max[g] = std::max(c_max[g], ea);
                c_end[g] = std::max(c_end[g], end);
                c_cnt[g]++;
            }
            c_of[i] = g;
        }
        if (nc) {
            for (u32 cm = input_mask & 0xFFFFu; cm; ) {
                const u32 i = (u32)__builtin_ctz(cm);
                cm &= cm - 1;
                if (c_of[i] < nc && c_cnt[c_of[i]] >= 2) cluster_base[i] = c_min[c_of[i]];
            }
        }
    }
    for (u32 am = input_mask & 0xFFFFu; am; ) {
        const u32 i = (u32)__builtin_ctz(am);
        am &= am - 1;
        u32 fmt = reg(0x1740 + i * 4);
        u32 size = (fmt >> 4) & 0xF;
        if (!size) continue;
        u32 stride = (fmt >> 8) & 0xFF;
        // Constant vertex attribute (stride == 0): bind via glVertexAttrib4fv with array disabled instead of
        // duplicating nverts * 16 bytes into a VBO (0 bytes uploaded, zero VtxEntry churn, keeps can_vao intact).
        if (batching && !stride) {
            fetch_attr(i, 0, const_attr_vals[i]);
            const_attr_mask |= 1u << i;
            continue;
        }
        // converted vertex data is cached per (source range, format, vertex range); a content hash of the raw
        // bytes detects changes, so static geometry is converted once instead of every draw
        u32 off = reg(0x1680 + i * 4);
        u32 base_ea = location_to_ea(off & 0x7FFFFFFF, off >> 31);
        // raw records referenced by this draw: vertices min_v..max_v, or for instanced attributes (frequency > 1)
        // index / freq (divide) or index % freq (modulo, bit set in 0x1FC0)
        u32 freq = fmt >> 16, rmin = min_v, rmax = max_v;
        bool modulo = ((reg(0x1FC0) >> i) & 1) != 0;
        if (freq > 1) {
            if (modulo) { rmin = 0; rmax = std::min(freq, nverts) - 1; } else { rmin = min_v / freq; rmax = max_v / freq; }
        }
        u32 src = base_ea + (stride ? rmin * stride : 0);
        u32 bytes = stride ? (rmax - rmin + 1) * stride : 16;
        static const bool vtx_nocache = getenv("F1CE_VTX_NOCACHE") != nullptr;   // debug
        const bool dyn_vtx_ring = geom::is_dynamic_ring_ea(base_ea);
        bool cacheable = bytes <= 64u << 20 && !vtx_nocache && !dyn_vtx_ring;
        GLuint buf = g_vbo[i];
        bool fresh = true, same_size = false, streamed = dyn_vtx_ring, ve_existed = false;
        want_off[i] = 0;
        static const bool no_regions = getenv("F1CE_VTX_NOREGION") != nullptr;   // debug: range-keyed cache only
        if (cacheable && stride && freq <= 1 && !no_regions) {
            u64 key = mix64(((u64)base_ea << 32) ^ (fmt & 0xFFFF)) ^ 0x5bd1e995ull;
            RegionEntry& re = vtx_ptrcache ? g_regions_ptr.get(g_regions, key) : g_regions[key];
            if (re.base_ea != base_ea || re.fmt != (fmt & 0xFFFF)) {
                re.release_pull();
                re = RegionEntry{re.buf, base_ea, fmt & 0xFFFF};
            }
            re.last_frame = g_frame;
            auto raw_hash = [&](u32 first, u32 count, u32 step = 8) {
                u32 span_ea = (count >= 2 ? cluster_base[i] : base_ea) + first * stride, span_n = count * stride;
                u64 memo_key = ((u64)span_ea << 32) ^ span_n ^ (1ull << 63) ^ ((u64)step << 54);
                for (u32 m = 0; m < nmemo; m++) if (memo[m].key == memo_key) return memo[m].h;
                u64 th = draw_prof_usec();
                u64 h = hash_range(gmem(span_ea), span_n, step);
                g_prof.t_hash += draw_prof_usec() - th;
                g_prof.hashed += step > 8 ? (span_n / step) * 8 : span_n;
                if (g_gl_profile) { auto& vh = g_vtx_hash_win[((u64)base_ea << 32) | (fmt & 0xFFFF)]; vh.bytes += step > 8 ? (span_n / step) * 8 : span_n; vh.n++; vh.w = span_n; vh.h |= (u32)(re.count * stride <= 16384 && g_frame - re.last_change < 60 ? 1 : 0) | (re.checked_frame == g_frame ? 2 : 0) | (re.partial ? 4 : 0) | (g_frame - re.last_change <= 120 ? 8 : 0) | (re.sentinel == 0 ? 16 : 0) | (step > 8 ? 32 : 0) | (re.grown ? 64 : 0); vh.fmt = 1; }
                if (nmemo < 16) memo[nmemo++] = {memo_key, h};
                return h;
            };
            auto upload = [&](GLuint target, u32 first, u32 count, GLenum usage) {
                u64 tc = draw_prof_usec();
                float* dst = g_vpull && target == re.buf ? re.pull_storage() : nullptr;
                if (dst) {
                    convert_attr(i, first, count, dst);
                    g_pull.write(re.pull_base, count, dst);
                    re.vbo_stale = true;
                } else {
                    g_vtx_scratch.resize((size_t)count * 4);
                    convert_attr(i, first, count, g_vtx_scratch.data());
                    bind_vbo(target);
                    glBufferData(GL_ARRAY_BUFFER, count * 16, g_vtx_scratch.data(), usage);
                    if (target == re.buf) re.vbo_stale = false;
                }
                WEB_UP(vtx, count * 16);
                g_prof.t_conv += draw_prof_usec() - tc;
                g_prof.conv_verts += count;
            };
            bool covers = re.buf && min_v >= re.first && max_v < re.first + re.count;
            if (batching && re.dyn_until >= g_frame) {
                deferred_vtx_mask |= 1u << i;
                buf = g_vbo[i];
                re.last_change = g_frame;
                re.hash = 0;
                re.sentinel = 0;
                g_prof.conv_changed += nverts;
            } else
            if (covers) {
                // Checked at the first draw of every frame (and every draw for small recently-changed regions).
                // Large regions static for >120 frames use a 256-byte sparse sentinel each frame + full check every 16
                // frames (falling back permanently to full hash if a partial rewrite ever slips past the sentinel).
                // Triple-buffered 51 KB menu rings change every 3 frames so g_frame - last_change stays <= 3 (full hash).
                const bool small = re.count * stride <= 16384 && g_frame - re.last_change < 60;
                bool streamed_dyn = false;
                if (small || re.checked_frame != g_frame) {
                    const bool try_sparse = !small && !re.partial && re.count * stride > kRegionSentinelMin && g_frame - re.last_change > 120 && re.sentinel != 0;
                    const bool full_due = !try_sparse || (((g_frame + (re.base_ea >> 8)) & 15) == 0);
                    u64 sent = try_sparse ? raw_hash(re.first, re.count, 256) : 0;
                    if (full_due || sent != re.sentinel) {
                        u64 h = raw_hash(re.first, re.count, 8);
                        if (h != re.hash) {
                            if (try_sparse && sent == re.sentinel) re.partial = true;
                            re.changes = (g_frame - re.last_change <= 8) ? (u8)std::min<int>(re.changes + 1, 255) : (u8)1;
                            re.last_change = g_frame;
                            re.grown = false;
                            if (batching && re.changes >= 2 && nverts <= 16384) {
                                re.dyn_until = g_frame + 120;
                                re.hash = 0;
                                re.sentinel = 0;
                                deferred_vtx_mask |= 1u << i;
                                buf = g_vbo[i];
                                g_prof.conv_changed += nverts;
                                streamed_dyn = true;
                            } else {
                                if (batching) flush_pass(3);
                                g_rg_win[4]++; g_rg_win[5] += re.count;
                                upload(re.buf, re.first, re.count, GL_DYNAMIC_DRAW);
                                g_pass.f_vtx_rmod++;
                                re.hash = h;
                                re.sentinel = (re.count * stride > kRegionSentinelMin) ? raw_hash(re.first, re.count, 256) : 0;
                                g_prof.conv_changed += re.count;
                            }
                        } else if (re.sentinel == 0 && re.count * stride > kRegionSentinelMin) {
                            re.sentinel = raw_hash(re.first, re.count, 256);
                        }
                    }
                    re.checked_frame = g_frame;
                }
                if (!streamed_dyn) {
                    buf = re.buf;
                    want_off[i] = (GLintptr)(min_v - re.first) * 16;
                    reg_attrs |= 1u << i; if (reg_first == ~0u) reg_first = re.first; else reg_same &= reg_first == re.first;
                }
            } else if (!re.buf && re.seen_frame && re.seen_frame != g_frame &&
                       (re.count > 0 && raw_hash(re.first, re.count) == re.hash)) {
                // proven static across two frames: give the region its own cached buffer
                glGenBuffers(1, &re.buf);
                re.first = min_v; re.count = nverts;
                re.hash = raw_hash(re.first, re.count);
                re.sentinel = (re.count * stride > kRegionSentinelMin) ? raw_hash(re.first, re.count, 256) : 0;
                upload(re.buf, re.first, re.count, GL_DYNAMIC_DRAW);
                g_pass.f_vtx_rnew++;
                re.checked_frame = g_frame; re.last_change = g_frame;
                buf = re.buf;
                g_prof.conv_new += nverts;
            } else if (re.buf) {
                // grow to the union when the ranges are close, else re-center on this draw's range
                u32 nf = std::min(re.first, min_v), ne = std::max(re.first + re.count, max_v + 1);
                const bool recenter = ne - nf > 4 * std::max(re.count, nverts) + 4096;
                if (recenter) { nf = min_v; ne = max_v + 1; }
                g_rg_win[recenter ? 0 : 2]++; g_rg_win[recenter ? 1 : 3] += ne - nf;
                re.first = nf; re.count = ne - nf;
                re.hash = raw_hash(re.first, re.count);
                re.sentinel = (re.count * stride > kRegionSentinelMin) ? raw_hash(re.first, re.count, 256) : 0;
                if (batching) flush_pass(3);
                upload(re.buf, re.first, re.count, GL_DYNAMIC_DRAW);
                g_pass.f_vtx_rmod++;
                // a grow re-reads the union but is no content change: stamping last_change here put every grown region
                // (13-17 per frame, mostly LOD ranges of re-created car/track meshes) back on per-draw full hashing for
                // 60 frames and off the sentinel for 120 (2.5-3 MB of the 3.3-3.6 MB of region data hashed per frame)
                re.checked_frame = g_frame; re.grown = true;
                if (recenter) re.last_change = g_frame;
                buf = re.buf;
                want_off[i] = (GLintptr)(min_v - re.first) * 16;
                g_prof.conv_new += re.count;
            } else {
                // first sighting or dynamic ring buffer whose content changed between frames: stream without glGenBuffers
                if (re.seen_frame != g_frame) {
                    if (re.seen_frame != 0) {
                        re.changes = (g_frame - re.seen_frame <= 8) ? (u8)std::min<int>(re.changes + 1, 255) : (u8)1;
                        if (batching && re.changes >= 2 && nverts <= 16384) re.dyn_until = g_frame + 120;
                    }
                    re.first = min_v; re.count = nverts;
                    re.hash = raw_hash(min_v, nverts);
                    re.seen_frame = g_frame;
                }
                g_rg_win[6]++; g_rg_win[7] += nverts;
                if (batching) {
                    deferred_vtx_mask |= 1u << i;
                    buf = g_vbo[i];
                } else {
                    upload(g_vbo[i], min_v, nverts, GL_STREAM_DRAW);
                    buf = g_vbo[i];
                }
                g_prof.conv_new += nverts;
            }
            if (re.pull_size && buf == re.buf) {
                regions[i] = &re;
                pull_mask |= 1u << i;
            }
            fresh = false;
        } else if (cacheable) {
            // Tiny instanced/dynamic quads (<= 64 verts) coalesce straight into pass_vbo; larger static instanced
            // meshes (e.g. grandstand crowd billboards) stay cached in ve.buf (0 bytes/frame once cached).
            if (batching && nverts <= 64) {
                streamed = true;
            } else
            {
            u64 key = mix64(((u64)src << 32) ^ nverts) ^ mix64(((u64)min_v << 32) ^ (fmt & 0xFFFF) ^ ((u64)freq << 16) ^ ((u64)modulo << 31));
            VtxEntry* vep = nullptr;
            if (batching) {
                if (vtx_ptrcache) {
                    vep = g_vtx_cache_ptr.find(g_vtx_cache, key);
                } else {
                    auto it = g_vtx_cache.find(key);
                    if (it != g_vtx_cache.end()) vep = &it->second;
                }
            }
            if (batching && !vep) {
                const u32 span_ea = (freq <= 1 && stride >= 16 && rmax > rmin) ? (cluster_base[i] + rmin * stride) : src;
                const u32 span_n = bytes;
                const u8* p = gmem(span_ea);
                u64 h;
                u64 memo_key = ((u64)span_ea << 32) ^ span_n ^ (8ull << 56);
                const Memo* mit = nullptr;
                for (u32 m = 0; m < nmemo; m++) if (memo[m].key == memo_key) { mit = &memo[m]; break; }
                if (mit) {
                    h = mit->h;
                } else {
                    u64 th = draw_prof_usec();
                    h = hash_range(p, span_n, 8);
                    g_prof.t_hash += draw_prof_usec() - th;
                    if (nmemo < 16) memo[nmemo++] = {memo_key, h};
                    g_prof.hashed += span_n;
                    if (g_gl_profile) { auto& vh = g_vtx_hash_win[((u64)span_ea << 32) | (fmt & 0xFFFF)]; vh.bytes += span_n; vh.n++; vh.w = span_n; vh.fmt = 2; }
                }
                VtxProbation& pr = g_vtx_prob[key & (kVtxProbSlots - 1)];
                if (pr.key == key && pr.nverts == nverts && pr.hash == h) {
                    if (pr.seen_frame != (u32)g_frame) {
                        if (pr.hits < 255) pr.hits++;
                        pr.seen_frame = (u32)g_frame;
                    }
                } else {
                    pr = {key, h, nverts, (u32)g_frame, 0};
                }
                if (pr.hits < 8) {
                    streamed = true;
                    g_prof.conv_new += nverts;
                } else {
                    vep = &(vtx_ptrcache ? g_vtx_cache_ptr.get(g_vtx_cache, key) : g_vtx_cache[key]);
                    vep->stable_hits = pr.hits;
                    vep->seen_frame = g_frame;
                    vep->hash = h;
                    vep->nverts = nverts;
                }
            }
            if (!streamed) {
            VtxEntry& ve = vep ? *vep : (vtx_ptrcache ? g_vtx_cache_ptr.get(g_vtx_cache, key) : g_vtx_cache[key]);
            if (batching && ve.dyn_until >= g_frame && ve.id_src == src && ve.id_fmt == (fmt & 0xFFFF) && ve.id_min == min_v &&
                ve.id_freq == freq && ve.id_mod == modulo) {
                ve.last_frame = g_frame;
                streamed = true;
                g_prof.conv_changed += nverts;
            } else
            {
            if (ve.buf && (ve.id_src != src || ve.id_fmt != (fmt & 0xFFFF) || ve.id_min != min_v || ve.id_freq != freq ||
                           ve.id_mod != modulo)) {   // another draw with a colliding key: convert afresh
                ve.hash = 0;
                ve.nverts = 0;
            }
            ve.id_src = src; ve.id_fmt = fmt & 0xFFFF; ve.id_min = min_v; ve.id_freq = freq; ve.id_mod = modulo;
            // every byte is hashed at the first draw of every frame; small buffers (UI quads from ring buffers) and
            // large ones changed in the last 60 frames at every draw. No check is skipped across frames and none is
            // sampled: as in the region path (be45dd1), a 1-in-16 frames check aliased with the game's 3-buffer vertex
            // ring and drew vertices 150+ frames old, and a sampled hash misses partial rewrites
            static const bool no_static = getenv("F1CE_VTX_NOSTATIC") != nullptr;   // debug
            const bool skip_check = !no_static && bytes > 4096 && ve.buf && ve.nverts == nverts && ve.checked_frame == g_frame &&
                                    g_frame - ve.last_change > 15;
            // interleaved buffers: the attributes of a draw share one struct span, hashed once per draw
            const u32 span_ea = (freq <= 1 && stride >= 16 && rmax > rmin) ? (cluster_base[i] + rmin * stride) : src;
            const u32 span_n = bytes;
            const u8* p = gmem(span_ea);
            u64 h;
            u64 memo_key = ((u64)span_ea << 32) ^ span_n ^ (8ull << 56);
            const Memo* mit = nullptr;
            for (u32 m = 0; m < nmemo; m++) if (memo[m].key == memo_key) { mit = &memo[m]; break; }   // keys are unique per draw: first hit wins
            if (skip_check) {
                h = ve.hash;
            } else if (mit) {
                h = mit->h;
            } else {
                u64 th = draw_prof_usec();
                h = hash_range(p, span_n, 8);
                g_prof.t_hash += draw_prof_usec() - th;
                if (nmemo < 16) memo[nmemo++] = {memo_key, h};   // (a 17th hash in one draw would write past the array)
                g_prof.hashed += span_n;
            }
            // data seen for the first time (most dynamic data lives at a new ring-buffer address every frame, and
            // frustum-culled crowd ranges shift every few frames at 300 km/h) is streamed into pass_vbo; on web it gets
            // its own GL buffer only after surviving 8 distinct frames unchanged (prevents 100-230 glGenBuffers/frame).
            constexpr u8 kMinStableFrames = 8;
            if (!ve.buf) {
                if (ve.seen_frame && ve.seen_frame != g_frame && ve.hash == h && ve.nverts == nverts) {
                    if (ve.stable_hits < 255) ve.stable_hits++;
                    ve.seen_frame = g_frame;
                } else if (ve.seen_frame != g_frame || ve.hash != h || ve.nverts != nverts) {
                    ve.seen_frame = g_frame;
                    ve.stable_hits = 0;
                }
            }
            if (!ve.buf && ve.stable_hits < kMinStableFrames) {
                ve.hash = h; ve.nverts = nverts; ve.last_frame = ve.last_change = g_frame;
                streamed = true;
                g_prof.conv_new += nverts;
            } else {
                ve_existed = ve.buf != 0;
                same_size = ve.buf && ve.nverts == nverts;
                fresh = !same_size || ve.hash != h;
                if (batching && ve_existed && fresh) {
                    ve.changes = (g_frame - ve.last_change <= 8) ? (u8)std::min<int>(ve.changes + 1, 255) : (u8)1;
                    ve.last_change = g_frame;
                    if (ve.changes >= 2) {
                        ve.dyn_until = g_frame + 120;
                        ve.last_frame = g_frame;
                        streamed = true;
                        g_prof.conv_changed += nverts;
                    }
                }
                if (!streamed) {
                    if (!ve.buf) glGenBuffers(1, &ve.buf);
                    buf = ve.buf;
                    if (fresh) { ve.last_change = g_frame; g_prof.conv_changed += nverts; }
                    ve.hash = h;
                    ve.checked_frame = g_frame;
                    ve.nverts = nverts;
                    ve.last_frame = g_frame;
                }
            }
            }
            }
            }
        }
        if (fresh) {
            (cacheable ? g_prof.conv_verts : g_prof.conv_inst) += nverts;
            u64 tc = draw_prof_usec();
            if (batching && (streamed || !cacheable)) {
                deferred_vtx_mask |= 1u << i;
                buf = g_vbo[i];
            } else {
                if (batching && ve_existed) flush_pass(3);
                g_vtx_scratch.resize((size_t)nverts * 4);
                if (stride) convert_attr(i, min_v, nverts, g_vtx_scratch.data());
                else for (u32 v = 0; v < nverts; v++) fetch_attr(i, 0, &g_vtx_scratch[(size_t)v * 4]);
                bind_vbo(buf);
                GLsizeiptr sz = (GLsizeiptr)(g_vtx_scratch.size() * 4);
                static const bool no_subdata = getenv("F1CE_VTX_NOSUBDATA") != nullptr;   // debug
                if (cacheable && !streamed && same_size && !no_subdata) glBufferSubData(GL_ARRAY_BUFFER, 0, sz, g_vtx_scratch.data());
                else glBufferData(GL_ARRAY_BUFFER, sz, g_vtx_scratch.data(), cacheable && !streamed ? GL_STATIC_DRAW : GL_STREAM_DRAW);
                WEB_UP(vtx, sz);
                g_pass.f_vtx_ve++;
            }
            g_prof.t_conv += draw_prof_usec() - tc;
        }
        want_buf[i] = buf;
        active |= 1u << i;
    }
    // All potentially-flushing texture/cached-VBO uploads for this draw are finished; now commit streamed vertex/index/UBO data into g_pass.
    // An indexed draw whose every attribute is streamed goes interleaved (AoS) into the pass VBO, aligned to a whole
    // vertex (base_v) so attribute j sits at byte j*16 of a popcount(active)*16 stride; its indices carry base_v. The
    // layout then depends only on the attribute mask and one g_pass_vaos entry serves every such draw of the pass.
    // Cached non-region buffers (e.g. frequency-divided crowd meshes) keep the VAO path.
    // convert_attr already expands frequency-divided streams to one float4 per vertex.
    bcmd.pull = g_vpull && batching && active && (pull_mask | deferred_vtx_mask) == active &&
                g_pull.stream.size() / 4 + (u64)nverts * __builtin_popcount(deferred_vtx_mask) <= PullArena::max_stream;
    for (u32 m = pull_mask; m; m &= m - 1) {
        const u32 i = __builtin_ctz(m);
        if (bcmd.pull) want_off[i] += regions[i]->pull_base * 16;
        else regions[i]->ensure_vbo();
    }
    const bool pass_aos = !bcmd.pull && batching && active != 0 && deferred_vtx_mask == active && geom.stream != nullptr;
    u32 base_v = 0;
    if (pass_aos) {
        u64 tc = draw_prof_usec();
        const u32 k = (u32)__builtin_popcount(active);
        const size_t stride_f = (size_t)k * 4;
        const size_t voff = (g_pass.vtx.size() + stride_f - 1) / stride_f * stride_f;
        base_v = (u32)(voff / stride_f);
        g_pass.vtx.resize(voff + (size_t)nverts * stride_f);
        u32 j = 0;
        for (u32 dm = active; dm; ++j) {
            const u32 i = (u32)__builtin_ctz(dm);
            dm &= dm - 1;
            const u32 stride = (reg(0x1740 + i * 4) >> 8) & 0xFF;
            float* dst = g_pass.vtx.data() + voff + (size_t)j * 4;
            if (k == 1) {
                if (stride) convert_attr(i, min_v, nverts, dst);
                else for (u32 v = 0; v < nverts; v++) fetch_attr(i, 0, dst + (size_t)v * 4);
            } else {
                g_vtx_scratch.resize((size_t)nverts * 4);
                float* src = g_vtx_scratch.data();
                if (stride) convert_attr(i, min_v, nverts, src);
                else for (u32 v = 0; v < nverts; v++) fetch_attr(i, 0, src + (size_t)v * 4);
                for (u32 v = 0; v < nverts; v++) memcpy(dst + (size_t)v * stride_f, src + (size_t)v * 4, 16);
            }
            want_off[i] = (GLintptr)j * 16;
        }
        bcmd.vtx_is_pass_mask = active;
        bcmd.pass_vao = true;
        g_prof.t_conv += draw_prof_usec() - tc;
    } else if (batching && deferred_vtx_mask) {
        u64 tc = draw_prof_usec();
        for (u32 dm = deferred_vtx_mask; dm; ) {
            const u32 i = (u32)__builtin_ctz(dm);
            dm &= dm - 1;
            const u32 stride = (reg(0x1740 + i * 4) >> 8) & 0xFF;
            auto& stream = bcmd.pull ? g_pull.stream : g_pass.vtx;
            const size_t voff = stream.size();
            stream.resize(voff + (size_t)nverts * 4);
            if (stride) convert_attr(i, min_v, nverts, stream.data() + voff);
            else for (u32 v = 0; v < nverts; v++) fetch_attr(i, 0, stream.data() + voff + (size_t)v * 4);
            want_off[i] = (GLintptr)(voff * 4);
            bcmd.vtx_is_pass_mask |= 1u << i;
        }
        g_prof.t_conv += draw_prof_usec() - tc;
    }
    if (g_gl_profile && active && reg_attrs == active) { g_gl_cache_calls.d_allregion++; g_gl_cache_calls.d_samefirst += reg_same; }
    // A streamed list is uploaded here, once the attributes are placed. When every attribute reads a cached region and
    // all the regions start at the same vertex (2504 of 2583 race draws), its indices are made relative to that start
    // instead of min_v: the attribute offsets become 0, so the sub-draws of a mesh (each its own vertex range) share one
    // VAO instead of re-pointing every attribute (1550-2214 vertexAttribPointer per frame). Indices stay inside the
    // regions (covers: max_v < first + count); the restart marker is kept.
    if (geom.stream) {
        u32 idx_base = min_v;
        if (!bcmd.pull && !pass_aos && active && reg_attrs == active && reg_same && reg_first < min_v) {
            const u32 d = min_v - reg_first;
            idx_base = reg_first;
            for (u32 k = 0; k < idx_count; k++)
                if (geom.stream[k] != 0xFFFFFFFFu) geom.stream[k] += d;
            for (u32 m = active; m; ) {
                u32 i = (u32)__builtin_ctz(m); m &= m - 1;
                want_off[i] = 0;
            }
        }
        const bool use_u16 = (max_v - idx_base + base_v) < 0xFFFFu;
        idx_u16 = use_u16;
        if (batching) {
            const size_t align_off = (g_pass.idx.size() + 3u) & ~size_t(3u);
            const size_t bytes = (size_t)idx_count * (use_u16 ? 2u : 4u);
            g_pass.idx.resize(align_off + bytes);
            if (use_u16) {
                u16* dst = reinterpret_cast<u16*>(g_pass.idx.data() + align_off);
                for (u32 k = 0; k < idx_count; k++) dst[k] = geom.stream[k] == 0xFFFFFFFFu ? 0xFFFFu : (u16)(geom.stream[k] + base_v);
            } else if (base_v) {
                u32* dst = reinterpret_cast<u32*>(g_pass.idx.data() + align_off);
                for (u32 k = 0; k < idx_count; k++) dst[k] = geom.stream[k] == 0xFFFFFFFFu ? 0xFFFFFFFFu : geom.stream[k] + base_v;
            } else {
                memcpy(g_pass.idx.data() + align_off, geom.stream, bytes);
            }
            bcmd.idx_is_pass = true;
            bcmd.idx_off = (u32)align_off;
        } else if (use_u16) {
            idx_stream_u16(geom.stream, idx_count);
        } else {
            idx_stream(geom.stream, idx_count);
        }
    }
    bool can_vao = active != 0;
    if (can_vao) {
        for (u32 m = active; m; ) {
            u32 i = (u32)__builtin_ctz(m); m &= m - 1;
            // Streamed per-draw VBOs change every draw: caching them had 0% hit rate and evicted static VAOs.
            if (want_buf[i] == g_vbo[i]) { can_vao = false; break; }
        }
    }
    if (batching) {
        bcmd.active = active;
        bcmd.can_vao = can_vao;
        bcmd.static_ibo = idx_offset ? (GLuint)idx_offset : 0;
        for (u32 m = active; m; ) {
            u32 i = (u32)__builtin_ctz(m); m &= m - 1;
            bcmd.attr_buf[i] = want_buf[i];
            bcmd.attr_off[i] = want_off[i];
        }
    } else {
        const GLuint ibo = idx_offset ? (GLuint)idx_offset : g_ibo;
        bind_web_vao_or_fallback(active, can_vao, want_buf, want_off, ibo);
        used_cached_vao = true;
    }
    }   // CPU attribute path
    if (first_of_prog) {
        LOG_I("rsx draw diag: prim=%u verts=%u..%u idx=%zu mask=%x vp_scale=%f,%f,%f off=%f,%f,%f surf=%ux%u blend=%x depth=%x cmask=%08x",
              g_prim, min_v, max_v, (size_t)idx_count, input_mask, regf(0x0A20), regf(0x0A24), regf(0x0A28), regf(0x0A30),
              regf(0x0A34), regf(0x0A38), target->width, target->height, reg(0x0310), reg(0x0A74), reg(0x0324));
        for (u32 i = 0; i < 16; i++) {
            u32 fmt = reg(0x1740 + i * 4);
            if (!((fmt >> 4) & 0xF) || !(input_mask & (1u << i))) continue;
            float v0[4], v1[4];
            fetch_attr(i, min_v, v0);
            fetch_attr(i, min_v + 1, v1);
            LOG_I("   attr%u fmt=%08x off=%08x v0=(%g %g %g %g) v1=(%g %g %g %g)", i, fmt, reg(0x1680 + i * 4), v0[0], v0[1],
                  v0[2], v0[3], v1[0], v1[1], v1[2], v1[3]);
        }
        LOG_I("   cull: enable=%x face=%x front=%x  c[467]=%g %g %g %g", reg(0x183C), reg(0x1830), reg(0x1834), vp_consts[467 * 4], vp_consts[467 * 4 + 1], vp_consts[467 * 4 + 2], vp_consts[467 * 4 + 3]);
        LOG_I("   frequency divider operation (1fc0)=%08x", reg(0x1FC0));
        LOG_I("   depth: test=%x func=%x mask=%x  c[466]=%g %g %g %g", reg(0x0A74), reg(0x0A6C), reg(0x0A70), vp_consts[466 * 4],
              vp_consts[466 * 4 + 1], vp_consts[466 * 4 + 2], vp_consts[466 * 4 + 3]);
        for (u32 k = 256; k < 260; k++)
            LOG_I("   c[%u] = %g %g %g %g", k, vp_consts[k * 4], vp_consts[k * 4 + 1], vp_consts[k * 4 + 2], vp_consts[k * 4 + 3]);
        LOG_I("   shader_window(1d88)=%08x clip=%08x %08x", reg(0x1D88), reg(0x0200), reg(0x0204));
    }
    u64 t3 = draw_prof_usec();
    g_prof.vertices += t3 - t2;
    g_prof.draws++;
    g_prof.verts += nverts;
    // debug: F1CE_DUMP_ON_PROG=<prog> dumps unit 0's surface before and the target after that program's first
    // draw of every 300th frame (frame_s<off>_in / _out)
    if (dump_now) {
        dumped_frame = g_frame;
        dump_surface(reg(0x1A00), "_in");
        dump_surface(target->offset, "_pre");
        glBindFramebuffer(GL_FRAMEBUFFER, target->fbo);
    }
    {   // debug: F1CE_SRGB_LOG logs changes of SHADER_PACKER
        static const bool sl = getenv("F1CE_SRGB_LOG") != nullptr;
        static u32 last = ~0u, n = 0;
        if (sl && reg(0x1FEC) != last && n++ < 300)
            LOG_I("srgb: frame %llu 0x1FEC=%x fp=%08x target=%08x", (unsigned long long)g_frame, reg(0x1FEC), reg(0x08E4), target->offset);
        last = reg(0x1FEC);
    }
    // The encode happens in the fragment shader and blending works on the encoded values, as on the RSX (its
    // generation blends in sRGB space). GL_FRAMEBUFFER_SRGB blends in linear space: multiplicative decals such as the
    // rubber marks on the racing line came out much darker. F1CE_SRGB_FB=1 uses the framebuffer path (comparison).
    srgb_write(fb_encode && encode);
    static const bool no_a2c = getenv("F1CE_NO_A2C") && atoi(getenv("F1CE_NO_A2C")) != 0;
    const bool want_a2c = !no_a2c && target->ms_active && (reg(0x1D7C) & 0x11) == 0x11;
    if (!batching && (int)want_a2c != g_a2c) {
        if (want_a2c) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        else glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        g_a2c = (int)want_a2c;
    }
    {   // debug: F1CE_RSX_DRAW_STALL=<frame>:<us per draw>:<frames> slows every draw (a renderer stuck in a long list)
        static const char* ds = getenv("F1CE_RSX_DRAW_STALL");
        static const u64 ds_frame = ds ? strtoull(ds, nullptr, 10) : 0;
        static const u32 ds_us = ds && strchr(ds, ':') ? (u32)atoi(strchr(ds, ':') + 1) : 0;
        static const char* ds3 = ds && strchr(ds, ':') ? strchr(strchr(ds, ':') + 1, ':') : nullptr;
        static const u64 ds_n = ds3 ? strtoull(ds3 + 1, nullptr, 10) : 1;
        if (ds && g_frame >= ds_frame && g_frame < ds_frame + ds_n) sleep_usec(ds_us);
    }
    u64 tdr = draw_prof_usec();
    if (!gfx_skip_program(p->fh, reg(0x0310) & 1)) {
        if (batching) {
            if (g_vcd_dirty || g_pass.last_ubo_d == ~0u) {
                const u32 off = (u32)g_pass.ubo.size();
                g_pass.ubo.resize(off + g_ubo_stride);
                memcpy(g_pass.ubo.data() + off, vp_consts + 256 * 4, 16 * 16);
                g_pass.last_ubo_d = off;
                g_vcd_dirty = false;
                g_vcd_nonbatch_stale = true;
            }
            if (g_vcp_dirty || g_pass.last_ubo_p == ~0u) {
                const u32 off = (u32)g_pass.ubo.size();
                g_pass.ubo.resize(off + g_ubo_stride);
                memcpy(g_pass.ubo.data() + off, vp_consts + 458 * 4, 10 * 16);
                memcpy(g_pass.ubo.data() + off + 10 * 16, g_vcp_state, sizeof(g_vcp_state));
                g_pass.last_ubo_p = off;
                g_vcp_dirty = false;
                g_vcp_nonbatch_stale = true;
            }
            bcmd.ubo_d_off = g_pass.last_ubo_d;
            bcmd.ubo_p_off = g_pass.last_ubo_p;
            if (p->loc_fc >= 0 && !fp_consts.empty()) {
                const u32 n = (u32)fp_consts.size();
                if (g_pass.last_fc_off != ~0u && g_pass.last_fc_count == n &&
                    memcmp(g_pass.floats.data() + g_pass.last_fc_off, fp_consts.data(), (size_t)n * 4) == 0) {
                    bcmd.fc_off = g_pass.last_fc_off;   // unchanged constants: share the previous draw's copy
                } else {
                    bcmd.fc_off = (u32)g_pass.floats.size();
                    g_pass.floats.insert(g_pass.floats.end(), fp_consts.begin(), fp_consts.end());
                    g_pass.last_fc_off = bcmd.fc_off;
                    g_pass.last_fc_count = n;
                }
                bcmd.fc_count = n;
            }
            if (const_attr_mask) {
                bcmd.const_attr_mask = const_attr_mask;
                bcmd.const_attr_off = (u32)g_pass.floats.size();
                for (u32 cm = const_attr_mask; cm; ) {
                    const u32 i = (u32)__builtin_ctz(cm); cm &= cm - 1;
                    g_pass.floats.insert(g_pass.floats.end(), const_attr_vals[i], const_attr_vals[i] + 4);
                }
            }
            if (p->tex_used) {
                bool reuse_tu = false;
                if (g_pass.last_tex_u_off != ~0u && g_pass.last_tex_u_off + 96 <= g_pass.floats.size()) {
                    const float* prev = g_pass.floats.data() + g_pass.last_tex_u_off;
                    reuse_tu = memcmp(prev, lod_bias, 16 * 4) == 0 &&
                               memcmp(prev + 16, flips, 16 * 4) == 0 &&
                               memcmp(prev + 32, tex_scale, 32 * 4) == 0 &&
                               memcmp(prev + 64, depth_funcs, 16 * 4) == 0 &&
                               memcmp(prev + 80, remaps, 16 * 4) == 0;
                }
                if (reuse_tu) {
                    bcmd.tex_u_off = g_pass.last_tex_u_off;
                } else {
                    bcmd.tex_u_off = (u32)g_pass.floats.size();
                    g_pass.floats.resize(bcmd.tex_u_off + 96);
                    float* dst = g_pass.floats.data() + bcmd.tex_u_off;
                    memcpy(dst, lod_bias, 16 * 4);
                    memcpy(dst + 16, flips, 16 * 4);
                    memcpy(dst + 32, tex_scale, 32 * 4);
                    memcpy(dst + 64, depth_funcs, 16 * 4);
                    memcpy(dst + 80, remaps, 16 * 4);
                    g_pass.last_tex_u_off = bcmd.tex_u_off;
                }
            }
            bcmd.a2c = want_a2c;
            bcmd.mode = mode;
            bcmd.idx_count = idx_count;
            bcmd.idx_u16 = idx_u16;
            g_pass.cmds.push_back(bcmd);
            if (g_pass.cmds.size() >= 2048 || g_pass.ubo.size() >= 1048576 ||
                g_pass.idx.size() >= 2097152 || g_pass.vtx.size() >= 4194304) {
                flush_pass(7);
            }
        } else {
            ++g_web_perf.draws;
            if (g_vpull) {
                const GLint zero[16] = {};
                pull_bases(*p, zero);
            }
            if (!used_cached_vao) bind_ibo(idx_offset ? (GLuint)idx_offset : g_ibo);   // (streamed lists are uploaded through COPY_WRITE)
            glDrawElements(mode, (GLsizei)idx_count, idx_u16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, nullptr);
        }
    }
    g_prof.t_draw += draw_prof_usec() - tdr;
    if (target->main_ea) target->wb_dirty = true;
    g_write_seq++;
    if (reg(0x0324)) { target->write_seq = g_write_seq; target->clean_clear = false; }   // colour mask
    if (target->ms_active) target->ms_dirty = true;
    if (reg(0x0324) && target->width == target->height) g_square_write_seq = g_write_seq;
    if (g_cur_depth && (reg(0x0A74) & 1) && (reg(0x0A70) & 1)) g_cur_depth->write_seq = g_write_seq;   // depth test + mask
    g_prof.submit += draw_prof_usec() - t3;
    if (dump_now) { dump_surface(target->offset, "_out"); glBindFramebuffer(GL_FRAMEBUFFER, target->fbo); }
    {   // debug: F1CE_TRACE_FRAME=<n> logs every draw of frame n
        if (trace_on(trace_frame)) {
            std::string tex;
            for (u32 u = 0; u < 16; u++)
                if (reg(0x1A0C + u * 0x20) & 0x80000000) {
                    char b[96];
                    snprintf(b, sizeof(b), " t%u=%08x/%02x/g%x/a%08x/r%04x/f%08x/c%08x", u, reg(0x1A00 + u * 0x20), (reg(0x1A04 + u * 0x20) >> 8) & 0xFF, (reg(0x1A08 + u * 0x20) >> 20) & 0xF,
                             reg(0x1A08 + u * 0x20), reg(0x1A10 + u * 0x20) & 0xFFFF, reg(0x1A14 + u * 0x20), reg(0x1A1C + u * 0x20));
                    tex += b;
                }
            static int ndraw = 0;
            if (ndraw == 0) {   // non-zero registers of the upper method range (state not otherwise logged)
                std::string rs;
                for (u32 r = 0x1D00; r < 0x2000; r += 4)
                    if (reg(r)) { char b[24]; snprintf(b, sizeof(b), " %04x=%08x", r, reg(r)); rs += b; }
                LOG_I("trace regs:%s", rs.c_str());
            }
            static const int fc_prog = getenv("F1CE_TRACE_FC") ? atoi(getenv("F1CE_TRACE_FC")) : -1;   // debug
            static const bool fc_all = fc_prog == 0;   // F1CE_TRACE_FC=0: every draw
            if (fc_all || (int)p->prog == fc_prog) {
                std::string fc;
                for (size_t i = 0; i < fp_consts.size(); i++) { char b[24]; snprintf(b, sizeof(b), "%s%g", i % 4 ? "," : " | ", fp_consts[i]); fc += b; }
                LOG_I("trace fc prog %u:%s", p->prog, fc.c_str());
                for (u32 c = 256; c < 272; c += 4)
                    LOG_I("trace vp c[%u..] = %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", c, vp_consts[c * 4], vp_consts[c * 4 + 1], vp_consts[c * 4 + 2],
                          vp_consts[c * 4 + 3], vp_consts[c * 4 + 4], vp_consts[c * 4 + 5], vp_consts[c * 4 + 6], vp_consts[c * 4 + 7], vp_consts[c * 4 + 8], vp_consts[c * 4 + 9],
                          vp_consts[c * 4 + 10], vp_consts[c * 4 + 11], vp_consts[c * 4 + 12], vp_consts[c * 4 + 13], vp_consts[c * 4 + 14], vp_consts[c * 4 + 15]);
                LOG_I("trace vp c[464..467] = %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", vp_consts[464 * 4], vp_consts[464 * 4 + 1],
                      vp_consts[464 * 4 + 2], vp_consts[464 * 4 + 3], vp_consts[465 * 4], vp_consts[465 * 4 + 1], vp_consts[465 * 4 + 2],
                      vp_consts[465 * 4 + 3], vp_consts[466 * 4], vp_consts[466 * 4 + 1], vp_consts[466 * 4 + 2], vp_consts[466 * 4 + 3],
                      vp_consts[467 * 4], vp_consts[467 * 4 + 1], vp_consts[467 * 4 + 2], vp_consts[467 * 4 + 3]);
            }
            if (idx_count <= 8 && (reg(0x1740) & 0xF) == 2) {   // small draws (fullscreen passes): float positions
                const u32 fmt = reg(0x1740), stride = (fmt >> 8) & 0xFF, off = reg(0x1680);
                const u32 ea = location_to_ea(off & 0x7FFFFFFF, off >> 31) + min_v * stride;
                std::string ps;
                for (u32 k = 0; k < 8; k++) {
                    char b[40];
                    snprintf(b, sizeof(b), " (%g,%g)", ldf32(ea + k * stride), ldf32(ea + k * stride + 4));
                    ps += b;
                }
                LOG_I("trace attr0 positions:%s", ps.c_str());
            }
            for (u32 a = 0; a < 16; a++) {   // raw words of the first vertex of byte attributes (colours)
                u32 fmt = reg(0x1740 + a * 4);
                if ((fmt & 0xF) != 4 || !((fmt >> 4) & 0xF)) continue;
                u32 off = reg(0x1680 + a * 4);
                u32 ea = location_to_ea(off & 0x7FFFFFFF, off >> 31) + min_v * ((fmt >> 8) & 0xFF);
                std::string vs;
                for (u32 k = 0; k < 8; k++) {
                    char b[12];
                    snprintf(b, sizeof(b), " %08x", ld32(ea + k * ((fmt >> 8) & 0xFF)));
                    vs += b;
                }
                LOG_I("trace attr%u fmt=%08x first vertices:%s", a, fmt, vs.c_str());
            }
            LOG_I("trace draw %d: fp=%08x (fp_%016llx) prog %u -> %08x (%ux%u pitch %x) blend=%x sf=%08x df=%08x cmask=%08x depth=%x/%x/%x aa=%x srgb=%x/%d zc=%x clip=%g/%g vpz=%g/%g poff=%x/%08x/%08x stencil=%x/%08x/%08x cull=%x/%x/%x prim=%u n=%zu%s", ndraw, reg(0x08E4), (unsigned long long)p->fh, p->prog,
                  target->offset, target->width, target->height, reg(0x020C) & 0xFFFF, reg(0x0310), reg(0x0314), reg(0x0318), reg(0x0324), reg(0x0A74), reg(0x0A70), reg(0x0A6C), reg(0x1D7C), reg(0x1FEC), (int)encode, reg(0x1D78), regf(0x0394), regf(0x0398), regf(0x0A28), regf(0x0A38), reg(0x0A68), reg(0x0A78), reg(0x0A7C), reg(0x0348), reg(0x0350), reg(0x0364), reg(0x183C), reg(0x1830), reg(0x1834), g_prim,
                  (size_t)idx_count, tex.c_str());
            // also save the target after each draw (frame_s<off>_d<k>); F1CE_TRACE_DUMP=<from>,<to> limits the draws
            static const char* td = getenv("F1CE_TRACE_DUMP");
            static const int td_from = td && strchr(td, ',') ? atoi(td) : 0;
            static const int td_to = td && strchr(td, ',') ? atoi(strchr(td, ',') + 1) : 1 << 30;
            // F1CE_TRACE_DUMP_FP=<fp ctl hex>,... instead dumps the draws of those fragment programs (draw numbers vary)
            static const std::string td_fp = getenv("F1CE_TRACE_DUMP_FP") ? "," + std::string(getenv("F1CE_TRACE_DUMP_FP")) + "," : "";
            char fpk[16];
            snprintf(fpk, sizeof(fpk), ",%08x,", reg(0x08E4));
            if ((td && ndraw >= td_from && ndraw <= td_to) || (!td_fp.empty() && td_fp.find(fpk) != std::string::npos)) {
                char tag[16];
                snprintf(tag, sizeof(tag), "_d%04d", ndraw);
                dump_surface(target->offset, tag);
                glBindFramebuffer(GL_FRAMEBUFFER, target->fbo);
            }
            // F1CE_TRACE_PIXEL=<fx>,<fy>: the mean colour of the 16x16 patch at that point (fractions of the size, from
            // the top left) of the 1280x720 target after each draw into it, to find the draw that changes an area (a
            // single pixel of a textured surface moves with any sampling offset); run with MSAA off
            static const char* tp = getenv("F1CE_TRACE_PIXEL");
            if (tp && strchr(tp, ',') && target->width == 1280 && target->height == 720) {
                const u32 pw = scaled(target->width, target->scale_x), ph = scaled(target->height, target->scale_y);
                const GLint x = std::min((GLint)(atof(tp) * pw), (GLint)pw - 16);
                const GLint y = std::max((GLint)ph - 16 - (GLint)(atof(strchr(tp, ',') + 1) * ph), 0);
                u8 px[16 * 16 * 4] = {};
                glBindFramebuffer(GL_READ_FRAMEBUFFER, target->fbo);
                srgb_write(false);
                glReadPixels(x, y, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, px);
                g_tgt_valid = false;
                u32 sum[4] = {};
                for (u32 i = 0; i < 16 * 16; i++)
                    for (u32 c = 0; c < 4; c++) sum[c] += px[i * 4 + c];
                LOG_I("trace pixel after draw %d: %u %u %u %u", ndraw, sum[0] / 256, sum[1] / 256, sum[2] / 256, sum[3] / 256);
            }
            ndraw++;
        }
    }
    g_draws++;
}

void clear(u32 mask) {
    if (reg(0x0194) == CTX_LOCAL) {
        const u32 off = reg(0x0210);
        if (cube_face_skipped(g_cube_faces, off, g_frame)) return;
        // Skip redundant colour-only clears of a surface already uniformly cleared to the exact same colour
        // (eliminates 3x/frame zero-draw clears of 192x192 targets that split the 1080p 4x MSAA main pass).
        if ((mask & 0xF0) && !(mask & 3)) {
            const u32 cw = reg(0x0200) >> 16, ch = reg(0x0204) >> 16;
            const bool want_ms = ((reg(0x0208) >> 12) & 0xF) && !msaa_off();
            auto it = g_surfaces.find(off);
            if (it != g_surfaces.end()) {
                Surface& cs = it->second;
                if (cs.tex && !cs.main_ea && !cs.stale && cs.width == cw && cs.height == ch &&
                    cs.clean_clear && cs.clean_ms == want_ms && cs.clean_color == reg(0x1D90)) {
                    g_write_seq++;
                    cs.write_seq = g_write_seq;
                    return;
                }
            }
        }
    }
    Surface* s = bind_target();
    if (!s || cube_face_skipped(g_cube_faces, s->offset, g_frame)) return;
    color_writes(s, mask & 0xF0);
    flush_pass(5);
    if (s->ms_active) s->ms_dirty = true;
    static const long long trace_frame = getenv("F1CE_TRACE_FRAME") ? atoll(getenv("F1CE_TRACE_FRAME")) : -1;
    if (trace_on(trace_frame))
        LOG_I("trace clear: %08x (%ux%u pitch %x) mask=%02x color=%08x", s->offset, s->width, s->height, reg(0x020C) & 0xFFFF, mask, reg(0x1D90));
    GLbitfield bits = 0;
    if (mask & 0xF0) {
        u32 c = reg(0x1D90);
        glColorMask((mask >> 4) & 1, (mask >> 5) & 1, (mask >> 6) & 1, (mask >> 7) & 1);
        glClearColor(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, (c >> 24) / 255.0f);
        bits |= GL_COLOR_BUFFER_BIT;
    }
    if (mask & 1) {
        glDepthMask(GL_TRUE);
        u32 z = reg(0x1D8C);
        glClearDepthf((z >> 8) / 16777215.0f);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if (mask & 2) {
        glClearStencil(reg(0x1D8C) & 0xFF);
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    srgb_write(false);
    glClear(bits);
    if (s->main_ea) s->wb_dirty = true;
    if (mask & 0xF0) {
        const u32 sx = reg(0x08C0) & 0xFFFF, sw = reg(0x08C0) >> 16, sy = reg(0x08C4) & 0xFFFF, sh = reg(0x08C4) >> 16;
        const bool full_rect = !(sw && sh && sw < 4096 && sh < 4096) || (sx == 0 && sy == 0 && sw >= s->width && sh >= s->height);
        if ((mask & 0xF0) == 0xF0 && full_rect && !s->main_ea) {
            s->clean_clear = true;
            s->clean_ms = s->ms_active;
            s->clean_color = reg(0x1D90);
        } else if (!s->clean_clear || s->clean_ms != s->ms_active || s->clean_color != reg(0x1D90)) {
            s->clean_clear = false;
        }
    }
    g_write_seq++;
    if (mask & 0xF0) s->write_seq = g_write_seq;
    if ((mask & 0xF0) && s->width == s->height) g_square_write_seq = g_write_seq;
    if ((mask & 3) && g_cur_depth) g_cur_depth->write_seq = g_write_seq;
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    g_state_valid = false;
}

GLuint g_present_tex = 0;
}  // namespace

// ------------------------------------------------------------------ public interface
void init() {
    // GL objects are created lazily on the RSX thread (first method call)
}

// Diagnostic only: wrapping the context changes timing, so count calls separately from FPS.
EM_JS(void, gl_count_install, (), {
    var gl = GLctx, proto = Object.getPrototypeOf(gl), counts = {};
    Object.getOwnPropertyNames(proto).forEach(function(k) {
        var d = Object.getOwnPropertyDescriptor(proto, k);
        if (k === 'constructor' || typeof d.value !== 'function') return;
        gl[k] = function() {
            counts[k] = (counts[k] | 0) + 1;
            return d.value.apply(gl, arguments);
        };
    });
    gl.fceCounts = function(n) {
        var total = 0;
        var rows = Object.keys(counts).sort(function(a,b) { return counts[b] - counts[a]; }).map(function(k) {
            total += counts[k];
            return k + ' ' + Math.round(counts[k] / n);
        });
        console.log('[glcount] per frame ' + n + ' flips total ' + Math.round(total/n) + ' | ' + rows.join(', '));
        counts = {};
    };
});
EM_JS(void, gl_count_report, (int flips), { GLctx.fceCounts(flips); });
bool g_gl_count = false;
// F1CE_PIPEKEY=1: how many distinct render-pipeline keys (program, blend, colour mask, vertex format, target, topology)
// the renderer uses per frame, which component multiplies them, and how many misses an LRU cache of N entries would
// take: Chrome's ANGLE-Metal pays ~20 us per pipeline-cache miss (tools/glbench.mjs: cliff near 100-128 keys).
EM_JS(void, gl_pk_install, (), {
    var g = GLctx; if (!g || g.__pk) return; g.__pk = 1;
    var ids = new Map(), nid = 0;
    function idOf(o) { if (o === null || o === undefined) return 0; var v = ids.get(o); if (v === undefined) { v = ++nid; ids.set(o, v); } return v; }
    var prog = null, blendOn = 0, a2cOn = 0, bf = '1,0,1,0', be = '32774,32774', cm = '1111', vaoCur = null, fbo = null;
    var vaos = new Map(), texCur = {}, rbCur = null, texFmt = new Map(), rbFmt = new Map(), fboInfo = new Map(), actUnit = 33984;
    function cur() { var v = vaos.get(vaoCur); if (!v) { v = { a: {}, e: {} }; vaos.set(vaoCur, v); } return v; }
    function getFbo(f) { var x = fboInfo.get(f); if (!x) { x = { col: 'none', dep: 'none', db: 'c0' }; fboInfo.set(f, x); } return x; }
    function wrap(name, fn) { var o = g[name]; if (!o) return; g[name] = function() { fn.apply(null, arguments); return o.apply(g, arguments); }; }
    wrap('useProgram', function(p) { prog = p; });
    wrap('enable', function(c) { if (c === 3042) blendOn = 1; else if (c === 32926) a2cOn = 1; });
    wrap('disable', function(c) { if (c === 3042) blendOn = 0; else if (c === 32926) a2cOn = 0; });
    wrap('blendFunc', function(s, d) { bf = s + ',' + d + ',' + s + ',' + d; });
    wrap('blendFuncSeparate', function(a, b, c, d) { bf = a + ',' + b + ',' + c + ',' + d; });
    wrap('blendEquation', function(m) { be = m + ',' + m; });
    wrap('blendEquationSeparate', function(a, b) { be = a + ',' + b; });
    wrap('colorMask', function(r, gg, b, a) { cm = (r ? 1 : 0) + "" + (gg ? 1 : 0) + (b ? 1 : 0) + (a ? 1 : 0); });
    wrap('bindVertexArray', function(v) { vaoCur = v; });
    wrap('activeTexture', function(u) { actUnit = u; });
    wrap('bindTexture', function(t, o) { texCur[actUnit + ':' + t] = o; });
    wrap('texImage2D', function(t, lvl, fmt) { var base = (t >= 34069 && t <= 34074) ? 34067 : t; var o = texCur[actUnit + ':' + base]; if (o && lvl === 0) texFmt.set(o, fmt + ':1'); });
    wrap('texStorage2D', function(t, lvls, fmt) { var o = texCur[actUnit + ':' + t]; if (o) texFmt.set(o, fmt + ':1'); });
    wrap('bindRenderbuffer', function(t, o) { rbCur = o; });
    wrap('renderbufferStorage', function(t, fmt) { if (rbCur) rbFmt.set(rbCur, fmt + ':1'); });
    wrap('renderbufferStorageMultisample', function(t, smp, fmt) { if (rbCur) rbFmt.set(rbCur, fmt + ':' + smp); });
    wrap('framebufferTexture2D', function(t, att, tt, tex) { if ((t === 36160 || t === 36009) && fbo) { var x = getFbo(fbo), sig = tex ? (texFmt.get(tex) || 'tex') : 'none'; if (att === 36064) x.col = sig; else if (att === 33306 || att === 36096) x.dep = sig; } });
    wrap('framebufferRenderbuffer', function(t, att, rt, rb) { if ((t === 36160 || t === 36009) && fbo) { var x = getFbo(fbo), sig = rb ? (rbFmt.get(rb) || 'rb') : 'none'; if (att === 36064) x.col = sig; else if (att === 33306 || att === 36096) x.dep = sig; } });
    wrap('drawBuffers', function(bufs) { if (fbo) { var x = getFbo(fbo); x.db = (bufs && bufs.length && bufs[0] === 0) ? 'none' : 'c0'; } });
    var vsig = new Map(), nvap = 0;
    wrap('vertexAttribPointer', function(i, size, type, norm, stride, off) { cur().a[i] = size + ',' + type + ',' + (norm ? 1 : 0) + ',' + stride; nvap++; var sg = 'size' + size + ' type' + type + (norm ? ' norm' : "") + ' stride' + stride + ' off%4=' + (off % 4) + ' off%16=' + (off % 16); vsig.set(sg, (vsig.get(sg) || 0) + 1); });
    wrap('enableVertexAttribArray', function(i) { cur().e[i] = 1; });
    wrap('disableVertexAttribArray', function(i) { delete cur().e[i]; });
    wrap('bindFramebuffer', function(t, f) { if (t === 36160 || t === 36009) fbo = f; });
    var caps = [32, 64, 100, 128, 256, 512], lru = caps.map(function() { return new Map(); });
    // Real ANGLE Metal HashingMRUCache: kMaxPipelines=128, batch-trims kGCLimit=32 oldest entries when full.
    var mtlMru = new Map();
    var fr = null, tot = null, frames = 0;
    function fresh() { return { draws: 0, keys: new Set(), mtlKeys: new Set(), mtlTgts: new Set(), progs: new Set(), vfm: new Set(), vfmNS: new Set(), bm: new Set(), noVS: new Set(), noBM: new Set(), noFbo: new Set(), progBM: new Set(), progVS: new Set(), trans: 0, mtlTrans: 0, last: "", mtlLast: "", mKeys: new Set(), mProgs: new Set(), oProgs: new Set(), mDraws: 0, miss: caps.map(function() { return 0; }), mtlMiss: 0 }; }
    function zero() { return { draws: 0, keys: 0, mtlKeys: 0, mtlTgts: 0, progs: 0, vfm: 0, vfmNS: 0, bm: 0, noVS: 0, noBM: 0, noFbo: 0, progBM: 0, progVS: 0, trans: 0, mtlTrans: 0, mKeys: 0, mProgs: 0, oProgs: 0, mShared: 0, mDraws: 0, miss: caps.map(function() { return 0; }), mtlMiss: 0 }; }
    fr = fresh(); tot = zero();
    function draw(mode) {
        var v = cur(), vs = "", vsn = "";
        for (var i = 0; i < 16; i++) if (v.e[i]) { vs += i + ':' + v.a[i] + ';'; vsn += i + ':' + (v.a[i] || "").split(',').slice(0, 3).join(',') + ';'; }
        var topo = mode >= 4 ? 't' : mode;
        var p = idOf(prog), bm = (blendOn ? bf + '|' + be : 'nb') + '|' + cm, f = idOf(fbo);
        var mt = fbo ? (function(x) { return (x.db === 'none' ? 'none' : x.col) + '|' + x.dep; })(getFbo(fbo)) : 'default';
        var key = p + '|' + bm + '|' + vs + '|' + f + '|' + topo;
        var mtlKey = p + '|' + bm + '|' + a2cOn + '|' + vs + '|' + mt + '|' + topo;
        fr.draws++; fr.keys.add(key); fr.mtlKeys.add(mtlKey); fr.mtlTgts.add(mt); fr.progs.add(p); fr.vfm.add(vs); fr.vfmNS.add(vsn); fr.bm.add(bm);
        fr.noVS.add(p + '|' + bm + '|' + f + '|' + topo); fr.noBM.add(p + '|' + vs + '|' + f + '|' + topo); fr.noFbo.add(p + '|' + bm + '|' + vs + '|' + topo);
        fr.progBM.add(p + '|' + bm); fr.progVS.add(p + '|' + vs);
        if (cm === '0000') { fr.mDraws++; fr.mKeys.add(key); fr.mProgs.add(p); } else fr.oProgs.add(p);
        if (key !== fr.last) { fr.trans++; fr.last = key; }
        if (mtlKey !== fr.mtlLast) { fr.mtlTrans++; fr.mtlLast = mtlKey; }
        for (var c = 0; c < caps.length; c++) {
            var m = lru[c];
            if (m.has(key)) { m.delete(key); m.set(key, 1); } else { fr.miss[c]++; m.set(key, 1); if (m.size > caps[c]) m.delete(m.keys().next().value); }
        }
        if (mtlMru.has(mtlKey)) { mtlMru.delete(mtlKey); mtlMru.set(mtlKey, 1); }
        else {
            fr.mtlMiss++;
            if (mtlMru.size >= 128) { var k = 0; for (var ek of mtlMru.keys()) { mtlMru.delete(ek); if (++k >= 32) break; } }
            mtlMru.set(mtlKey, 1);
        }
    }
    wrap('drawElements', function(mode) { draw(mode); });
    wrap('drawArrays', function(mode) { draw(mode); });
    g.__pkFrame = function() {
        if (fr.draws > 20) {
            frames++; tot.draws += fr.draws; tot.trans += fr.trans; tot.mtlTrans += fr.mtlTrans; tot.mtlMiss += fr.mtlMiss; tot.mDraws += fr.mDraws; tot.mKeys += fr.mKeys.size; tot.mProgs += fr.mProgs.size; tot.oProgs += fr.oProgs.size; fr.mProgs.forEach(function(q) { if (fr.oProgs.has(q)) tot.mShared++; });
            ['keys', 'mtlKeys', 'mtlTgts', 'progs', 'vfm', 'vfmNS', 'bm', 'noVS', 'noBM', 'noFbo', 'progBM', 'progVS'].forEach(function(k) { tot[k] += fr[k].size; });
            for (var c = 0; c < caps.length; c++) tot.miss[c] += fr.miss[c];
        }
        fr = fresh();
    };
    g.__pkReport = function() {
        if (!frames) return; var n = frames, r = function(x) { return Math.round(x / n); };
        var ms = caps.map(function(cp, c) { return cp + ':' + r(tot.miss[c]); }).join(' ');
        console.log('[pipekey] per frame (' + n + ' frames): draws ' + r(tot.draws) + ' distinct keys ' + r(tot.keys) + ' (true Metal ' + r(tot.mtlKeys) + ' across ' + r(tot.mtlTgts) + ' att-sigs, MRU-128/32 misses ' + r(tot.mtlMiss) + ', mtl-trans ' + r(tot.mtlTrans) + ') | progs ' + r(tot.progs) + ' vertex-fmts ' + r(tot.vfm) + ' (no stride ' + r(tot.vfmNS) + ') blend+mask ' + r(tot.bm) + ' | keys without vfmt ' + r(tot.noVS) + ' without blend+mask ' + r(tot.noBM) + ' without target ' + r(tot.noFbo) + ' | prog x blend+mask ' + r(tot.progBM) + ' prog x vfmt ' + r(tot.progVS) + ' | colour-mask-0 draws ' + r(tot.mDraws) + ' keys ' + r(tot.mKeys) + ' programs ' + r(tot.mProgs) + ' (also used with colour: ' + r(tot.mShared) + ') programs with colour ' + r(tot.oProgs) + ' | key transitions ' + r(tot.trans) + ' | LRU misses (cap:misses) ' + ms);
        var top = Array.from(vsig.entries()).sort(function(a, b) { return b[1] - a[1]; }).slice(0, 14).map(function(e) { return e[0] + ' x' + r(e[1]); });
        var mis4 = 0, misS = 0; vsig.forEach(function(c, k) { if (/off%4=[123]/.test(k)) mis4 += c; var m = /stride([0-9]+)/.exec(k); if (m && (m[1] % 4)) misS += c; });
        console.log('[pipekey] vertexAttribPointer per frame ' + r(nvap) + ' (off not %4: ' + r(mis4) + ', stride not %4: ' + r(misS) + ') top signatures: ' + top.join(' | '));
        vsig = new Map(); nvap = 0;
        frames = 0; tot = zero();
    };
});
EM_JS(void, gl_pk_frame, (), { if (GLctx && GLctx.__pkFrame) GLctx.__pkFrame(); });
EM_JS(void, gl_pk_report, (), { if (GLctx && GLctx.__pkReport) GLctx.__pkReport(); });
bool g_pipekey = false;
// F1CE_GLDROP=name,name: turn those WebGL calls into no-ops (void state calls only). Diagnostic: removes a call class to
// measure what it costs the browser's GPU process in the real race (the picture is wrong while it is on).
EM_JS(void, gl_drop_install, (const char* list), {
    var names = UTF8ToString(list).split(','), g = GLctx;
    names.forEach(function(n) { var o = g[n]; if (typeof o === 'function') g[n] = function() {}; });
});
// Direct3D11/SwiftShader renderer check for g_fast_fxc (10x faster FXC compile with 0 Metal cache invalidation).
// Also catches Windows browsers that mask UNMASKED_RENDERER_WEBGL (Brave/Firefox), which otherwise stay ~57 s in the prelink.
EM_JS(int, gl_detect_fast_fxc, (), {
    var g = GLctx; if (!g) return 0;
    var x = g.getExtension('WEBGL_debug_renderer_info');
    var r = String((x ? g.getParameter(x.UNMASKED_RENDERER_WEBGL) : g.getParameter(g.RENDERER)) || "");
    if (/Direct3D11|SwiftShader/i.test(r)) return 1;
    var ua = (typeof navigator !== 'undefined' && navigator.userAgent) ? navigator.userAgent : "";
    return (/Windows/i.test(ua) && !/Metal|OpenGL|Vulkan|llvmpipe/i.test(r)) ? 1 : 0;
});
static void gl_init_once() {
    static bool tried = false;
    if (tried) return;
    tried = true;
    if (!host::gl_begin() || !load_gl()) {
        LOG_W("rsx: OpenGL unavailable, rendering disabled");
        return;
    }
    if (const char* v = getenv("F1CE_GL_COUNT"); v && atoi(v)) {
        gl_count_install();
        g_gl_count = true;
    }
    if (const char* v = getenv("F1CE_PIPEKEY"); v && atoi(v)) { gl_pk_install(); g_pipekey = true; }
    if (const char* d = getenv("F1CE_GLDROP"); d && *d) gl_drop_install(d);
    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    g_cur_vao = g_vao;
    for (GLuint i = 0; i < 16; i++) glVertexAttrib4f(i, 0, 0, 0, 1);
    glGenBuffers(16, g_vbo);
    glGenBuffers(1, &g_ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);   // fixes its WebGL type as an element buffer before COPY_WRITE uploads
    g_cur_ibo = g_ibo;
    const auto context = emscripten_webgl_get_current_context();
    g_s3tc = emscripten_webgl_enable_extension(context, "WEBGL_compressed_texture_s3tc");
    if (emscripten_webgl_enable_extension(context, "EXT_texture_filter_anisotropic"))
        glGetFloatv(0x84FF /*GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT*/, &g_max_anisotropy);
    g_parallel_compile = emscripten_webgl_enable_extension(context, "KHR_parallel_shader_compile");
    LOG_I("rsx: KHR_parallel_shader_compile %s", g_parallel_compile ? "on: programs link in the background" : "missing: links wait");
    if (const char* v = getenv("F1CE_VPULL")) g_pull.requested = atoi(v) != 0;
    if (g_pull.requested && pass_batch_on() && !g_no_state_cache) {
        GLint limit = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
        g_vpull = limit >= (GLint)PullArena::width;
        if (g_vpull) g_pull.init();
    }
    if (const char* v = getenv("F1CE_FAST_FXC")) g_fast_fxc = atoi(v) != 0;
    else g_fast_fxc = gl_detect_fast_fxc() != 0;
    LOG_I("rsx: fast FXC shader dialect %s", g_fast_fxc ? "on (Direct3D11/SwiftShader)" : "off (Metal/GL preserved)");
    prelink_start();
    GLint ubo_align = 256;
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align);
    const u32 align = (u32)std::max<GLint>(ubo_align, 256);
    g_ubo_stride = ((16u * 16u + align - 1u) / align) * align;
    glGenBuffers(1, &g_vp_constants);
    glBindBuffer(GL_UNIFORM_BUFFER, g_vp_constants);
    glBufferData(GL_UNIFORM_BUFFER, 16 * 16, nullptr, GL_STREAM_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_vp_constants);
    glGenBuffers(1, &g_vp_constants_p);
    glBindBuffer(GL_UNIFORM_BUFFER, g_vp_constants_p);
    glBufferData(GL_UNIFORM_BUFFER, 16 * 16, nullptr, GL_STREAM_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 1, g_vp_constants_p);
    glGenBuffers(1, &g_vp_constants_full);
    glBindBuffer(GL_UNIFORM_BUFFER, g_vp_constants_full);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(vp_consts), vp_consts, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, g_vp_constants_full);
    glGenBuffers(PassBatch::POOL, g_pass.ibo_pool);
    glGenBuffers(PassBatch::POOL, g_pass.vbo_pool);
    glGenBuffers(PassBatch::POOL, g_pass.ubo_pool);
    for (u32 k = 0; k < PassBatch::POOL; k++) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_pass.ibo_pool[k]);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
    g_cur_ibo = g_ibo;
    g_pass.idx.reserve(512 * 1024);
    g_pass.vtx.reserve(512 * 1024);
    g_pass.ubo.reserve(128 * 1024);
    g_pass.floats.reserve(16 * 1024);
    g_pass.cmds.reserve(512);
    host::input_clock_reset();
    glGenTextures(1, &g_present_tex);
    gl_ok = true;
    LOG_I("rsx: OpenGL renderer ready (%s)", (const char*)glGetString(GL_RENDERER));
    // OpenGL cannot pick a GPU itself: the launcher sets Windows' graphics preference of f1ce.exe for F1CE_GPU. Its
    // vendor checked against GL_VENDOR, so a log tells when that preference was not followed
    if (const char* want = getenv("F1CE_GPU")) {
        const unsigned vendor = (unsigned)strtoul(want, nullptr, 16);
        const char* name = vendor == 0x10de ? "NVIDIA" : vendor == 0x1002 ? "AMD" : vendor == 0x8086 ? "Intel" : nullptr;
        std::string gl_vendor = (const char*)glGetString(GL_VENDOR);
        if (vendor == 0x1002 && gl_vendor.find("ATI") != std::string::npos) gl_vendor = "AMD";
        if (name && gl_vendor.find(name) == std::string::npos)
            LOG_W("rsx: F1CE_GPU=%s asks for an %s GPU but OpenGL runs on %s (%s); Vulkan can pick any GPU", want, name,
                  (const char*)glGetString(GL_RENDERER), gl_vendor.c_str());
    }
}

// 2D objects as bound by libgcm: subchannel 1 = NV0039 (memory to memory), 3 = NV3062 (2D surface),
// 5 = NV308A (inline image: used to patch fragment-program constants in local memory)
void method_2d(u32 sub, u32 mm, u32 arg) {
    if (method_2d_inline(sub, mm, arg)) return;
    Nv0039 xf;
    if (nv0039_transfer(sub, mm, xf)) {
        auto [src, dst, len, lines, src_main, dst_main] = xf;
        // render target copied: copy the GL surface too (the memory copy above has stale contents)
        auto it = src_main ? g_surfaces.end() : g_surfaces.find(src);
        if (it != g_surfaces.end() && it->second.tex && !dst_main) {
            Surface& s = it->second;
            u32 w = std::min(len / 4, s.width), h = std::min(lines, s.height);
            if (w && h) {
                flush_pass(5);
                resolve_ms(s);
                const GLuint src_fbo = s.fbo;
                const u32 src_fmt = s.format;
                const float src_sx = s.scale_x, src_sy = s.scale_y;
                Surface* d = get_surface(dst, w, h, src_fmt);
                const u32 cw = std::min(w, d->width), ch = std::min(h, d->height);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, src_fbo);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, d->fbo); g_tgt_valid = false;
                color_back(*d);
                glDisable(GL_SCISSOR_TEST);
                srgb_write(false);
                glBlitFramebuffer(0, 0, (GLint)(scaled(cw, src_sx)), (GLint)(scaled(ch, src_sy)), 0, 0, (GLint)(scaled(cw, d->scale_x)), (GLint)(scaled(ch, d->scale_y)),
                                  GL_COLOR_BUFFER_BIT, src_sx == d->scale_x && src_sy == d->scale_y ? GL_NEAREST : GL_LINEAR);
                g_pr_blits[2]++;
                glBindFramebuffer(GL_FRAMEBUFFER, 0); g_tgt_valid = false;
                d->ms_dirty = false;
                d->clean_clear = false;
                d->write_seq = ++g_write_seq;
                if (d->width == d->height) g_square_write_seq = g_write_seq;
                d->last_use = g_frame;
                d->sig_bytes = std::max(1u, cw * 4u) * ch;
                d->mem_sig = mem_mark_rendered(location_to_ea(dst, false), d->sig_bytes);
                d->sig_checked = g_frame;
                if (d->stale) { d->stale = false; g_surf_epoch++; }
            }
        }
    }
}

// Occlusion counting (ZPASS_PIXEL_CNT reports): the game measures how many pixels of light sources pass the depth
// test (glare and flares) between SET_ZPASS_PIXEL_COUNT_ENABLE toggles and reads cumulative counts with GET_REPORT.
// Each enabled span is a GL samples-passed query. Reports are written in order once their last query is done: at each
// flip without waiting, and at once (waiting for it) when the game is about to read one (rsx::g_report_want). Waiting
// at the flip for the whole frame's queries (F1CE_ZPASS_PRECISE=flip, the old way) kept the RSX thread idle until the
// GPU had finished the frame: ~10 ms per race-start frame.
struct ZPassState {
    bool enabled = false;
    GLuint active = 0;                 // query of the span in progress
    std::vector<GLuint> spans;         // finished spans since the last clear, in order
    std::vector<GLuint> free_q;
    struct Pending { u32 ea; std::vector<GLuint> spans; };
    std::deque<Pending> pending;
    u64 issued = 0, written = 0;       // reports so far
    // span lists of cleared counters, recycled once the reports issued before the clear are written
    std::vector<std::pair<u64, std::vector<GLuint>>> retired;
    std::unordered_map<GLuint, u32> value;   // results already read (until the query is recycled)
    std::unordered_map<u32, u32> last_val;   // last resolved report value per ea (for F1CE_ZPASS_EVERY throttled frames)
    u64 span_draws = 0;                      // F1CE_NO_GL_QUERY: g_draws when the span began
} g_zpass;
// F1CE_NO_GL_QUERY=1 (index.html sets it on WebKit): no GL queries at all. WebKit's endQuery can deadlock its worker
// with the garbage collector (endQuery holds a lock, allocates, the collection waits for that lock: the race froze
// ~4 s in, 3/3). Each span then counts as WebGL's GL_ANY_SAMPLES_PASSED would if its draws were visible: 1 if it had
// a draw, else 0 (fake ids below, never real queries). The game's glare/flare then never sees the sun occluded.
bool no_gl_query() { static const bool v = getenv("F1CE_NO_GL_QUERY") && atoi(getenv("F1CE_NO_GL_QUERY")) != 0; return v; }
inline u32 zpass_every() {
    static const u32 v = [] {
        const char* e = getenv("F1CE_ZPASS_EVERY");
        int x = e ? atoi(e) : 4;
        return (u32)(x < 1 ? 1 : x);
    }();
    return v;
}
inline bool zpass_skip_frame() { return zpass_every() > 1 && (g_frame % zpass_every()) != 0; }
constexpr GLuint ZPASS_FAKE_NONE = ~0u, ZPASS_FAKE_DRAWN = ~0u - 1, ZPASS_FAKE_CACHED = ~0u - 2;
bool zpass_draw_noop() {
    if (reg(0x0324) != 0 || (reg(0x0A70) & 1) != 0 || (reg(0x0348) & 1) != 0) return false;
    if (g_zpass.active == ZPASS_FAKE_NONE) { g_draws++; return true; }
    return g_zpass.active == 0 || g_zpass.active == ZPASS_FAKE_CACHED;
}
GLuint zpass_query() {
    if (g_zpass.free_q.empty()) { GLuint q; glGenQueries(1, &q); return q; }
    GLuint q = g_zpass.free_q.back();
    g_zpass.free_q.pop_back();
    return q;
}
void zpass_open_span() {
    if (no_gl_query()) { g_zpass.active = ZPASS_FAKE_NONE; g_zpass.span_draws = g_draws; return; }
    if (zpass_skip_frame()) { g_zpass.active = ZPASS_FAKE_CACHED; return; }
    g_zpass.active = zpass_query();
    if (pass_batch_on() && !g_pass.cmds.empty() && !g_pass.flushing) {
        PassCmd c;
        c.kind = PassCmd::CMD_ZPASS_OPEN;
        c.query = g_zpass.active;
        g_pass.cmds.push_back(c);
        return;
    }
    glBeginQuery(ZPASS_QUERY_TARGET, g_zpass.active);
}
void zpass_close_span() {
    if (!g_zpass.active) return;
    if (g_zpass.active == ZPASS_FAKE_CACHED) {
        g_zpass.spans.push_back(ZPASS_FAKE_CACHED);
        g_zpass.active = 0;
        return;
    }
    if (no_gl_query()) g_zpass.spans.push_back(g_draws != g_zpass.span_draws ? ZPASS_FAKE_DRAWN : ZPASS_FAKE_NONE);
    else {
        if (pass_batch_on() && !g_pass.cmds.empty() && !g_pass.flushing) {
            PassCmd c;
            c.kind = PassCmd::CMD_ZPASS_CLOSE;
            g_pass.cmds.push_back(c);
            g_zpass.spans.push_back(g_zpass.active);
            g_zpass.active = 0;
            return;
        }
        glEndQuery(ZPASS_QUERY_TARGET);
        g_zpass.spans.push_back(g_zpass.active);
    }
    g_zpass.active = 0;
}
void zpass_enable(bool on) {
    if (on == g_zpass.enabled) return;
    g_zpass.enabled = on;
    if (on) zpass_open_span();
    else zpass_close_span();
}
// writes pending reports in order: those whose queries are done, or (block) all of them, or those of frames before
// `want` (blocking on their queries); then recycles the queries no pending report uses any more
void zpass_resolve(bool block, u64 want = 0) {
    if (block || want) flush_pass(6);
    auto value = [&](GLuint q) {
        if (q == ZPASS_FAKE_CACHED) return GLuint(0);
        if (no_gl_query() || q >= ZPASS_FAKE_CACHED) return GLuint(q == ZPASS_FAKE_DRAWN);
        auto it = g_zpass.value.find(q);
        if (it != g_zpass.value.end()) return it->second;
        GLuint v = 0;
        // WebGL may withhold the result until the browser event loop runs. A guest waiting
        // for its report must still make progress even if a span is not ready.
        GLuint available = 0;
        glGetQueryObjectuiv(q, GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) return v;
        glGetQueryObjectuiv(q, GL_QUERY_RESULT, &v);
        return g_zpass.value[q] = v;
    };
    while (!g_zpass.pending.empty()) {
        auto& p = g_zpass.pending.front();
        GLuint last_real = 0;
        for (GLuint q : p.spans) if (q < ZPASS_FAKE_CACHED) last_real = q;
        if (want) {
            if (rsx::g_report_oldest.load(std::memory_order_relaxed) >= want) break;
        } else if (!block && last_real && !no_gl_query()) {   // (the GPU finishes queries in order: the last one says)
            GLuint avail = 0;
            glGetQueryObjectuiv(last_real, GL_QUERY_RESULT_AVAILABLE, &avail);
            if (!avail) break;
        }
        bool any_cached = false;
        for (GLuint q : p.spans) if (q == ZPASS_FAKE_CACHED) { any_cached = true; break; }
        if (!last_real && any_cached && !no_gl_query()) {
            st32(p.ea + 8, g_zpass.last_val[p.ea]);
        } else {
            u64 total = 0;
            for (GLuint q : p.spans) total += value(q);
            const u32 out = zpass_value(p.ea, total);
            g_zpass.last_val[p.ea] = out;
            st32(p.ea + 8, out);
        }
        rsx::report_written();
        g_zpass.written++;
        g_zpass.pending.pop_front();
    }
    auto& r = g_zpass.retired;
    size_t n = 0;
    for (; n < r.size() && r[n].first <= g_zpass.written; n++)
        if (!no_gl_query())
            for (GLuint q : r[n].second) if (q < ZPASS_FAKE_CACHED) { g_zpass.value.erase(q); g_zpass.free_q.push_back(q); }
    r.erase(r.begin(), r.begin() + n);
}
// rsx::zpass_service
void zpass_service() {
    const u64 want = rsx::g_report_want.load(std::memory_order_acquire);
    if (want && rsx::g_report_oldest.load(std::memory_order_relaxed) < want) zpass_resolve(true, want);
}

// Presentation (roadmap step 3) when the image is scaled (F1CE_SCALE) or FXAA is on (F1CE_FXAA=1): a full-window
// pass instead of the blit. Downscaling samples a mip chain of the display buffer trilinearly at the level that
// matches the window (the linear blit skipped pixels from 4K to 1080p: supersampling without its smoothing); FXAA
// smooths the remaining edges on the sampled level. Otherwise the original blit is kept.
bool fxaa_on() { static const bool v = getenv("F1CE_FXAA") && atoi(getenv("F1CE_FXAA")) != 0; return v; }

// the window area the image goes to: the internal image's aspect ratio, centred (black bars), unless F1CE_STRETCH=1
void present_rect(const Surface& s, GLint ww, GLint wh, GLint* x, GLint* y, GLint* w, GLint* h) {
    static const bool stretch = getenv("F1CE_STRETCH") && atoi(getenv("F1CE_STRETCH")) != 0;
    *x = 0; *y = 0; *w = ww; *h = wh;
    if (stretch || !s.width || !s.height) return;
    double a = present_aspect(s.width, s.height);
    if ((double)ww / wh > a) { *w = (GLint)(wh * a + 0.5); *x = (ww - *w) / 2; }
    else { *h = (GLint)(ww / a + 0.5); *y = (wh - *h) / 2; }
}

bool present_pass(Surface& s, GLint ww, GLint wh) {
    static GLuint prog = 0;
    static GLint loc_p = -1, loc_win = -1, loc_gamma = -1;
    static bool failed = false;
    if (failed) return false;
    if (!prog) {
        const std::string vs =
            std::string(fullscreen_shader_header) +
            "void main() { vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
        const std::string fs =
            std::string(fullscreen_shader_header) +
            "uniform sampler2D u_src;\n"
            "uniform vec4 u_p;     // x = mip level, y = FXAA on, zw = 1 / size of that level\n"
            "uniform vec4 u_win;   // xy = origin, zw = size of the image area in the window\n"
            "uniform vec4 u_g;     // x = display gamma\n"
            "#define u_gamma u_g.x\n"
            "out vec4 o;\n"
            ;
        const std::string fs_all = fs + present_glsl();
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs_all);
        prog = glCreateProgram();
        glAttachShader(prog, v);
        glAttachShader(prog, f);
        glLinkProgram(prog);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        glDeleteShader(v);
        glDeleteShader(f);
        if (!ok) { LOG_W("rsx: presentation shader failed: the blit is used"); failed = true; return false; }
        glUseProgram(prog);
        glUniform1i(glGetUniformLocation(prog, "u_src"), 0);
        loc_p = glGetUniformLocation(prog, "u_p");
        loc_win = glGetUniformLocation(prog, "u_win");
        loc_gamma = glGetUniformLocation(prog, "u_g");
        LOG_I("rsx: presentation pass (scale %.2f x %.2f, FXAA %s)", res_scale_x(), res_scale_y(), fxaa_on() ? "on" : "off");
    }
    const u32 pw = scaled(s.width, s.scale_x), ph = scaled(s.height, s.scale_y);
    GLint rx, ry, rw, rh;
    present_rect(s, ww, wh, &rx, &ry, &rw, &rh);
    float level = std::max(0.0f, std::log2(std::min((float)pw / (float)rw, (float)ph / (float)rh)));
    active_unit(0);
    bind_tex2d(s.tex);
    {   // FXAA taps up to 4 px outside the image: clamp so the wrap does not pull the sky onto the bottom (HUD) edge.
        // The cache records the clamp (addr 0x303) and seq moves, so the surface's next use as a game texture with
        // another wrap sets it again, and a frame whose surface is already clamped costs no call.
        TexParamSlot& tps = tex_param_slot(s.tex);
        if (!tps.wrap_set || wrap_mode(tps.addr & 0xF) != GL_CLAMP_TO_EDGE || wrap_mode((tps.addr >> 8) & 0xF) != GL_CLAMP_TO_EDGE) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            tps.addr = 0x303;
            tps.wrap_set = true;
            tps.seq++;
        }
    }
    if (level > 0.0f) {
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    }
    float lw = std::max(1.0f, std::floor(pw / std::exp2(std::floor(level)))), lh = std::max(1.0f, std::floor(ph / std::exp2(std::floor(level))));
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (rw != ww || rh != wh) {
        glViewport(0, 0, ww, wh);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);   // (the bars)
    }
    glViewport(rx, ry, rw, rh);
    srgb_write(false);
    glUseProgram(prog);
    glUniform4f(loc_p, level, fxaa_on() ? 1.0f : 0.0f, 1.0f / lw, 1.0f / lh);
    if (loc_win >= 0) glUniform4f(loc_win, (float)rx, (float)ry, (float)rw, (float)rh);
    if (loc_gamma >= 0) glUniform4f(loc_gamma, gamma(), 0.0f, 0.0f, 0.0f);
    bind_vao(g_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (level > 0.0f) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    // the draws' cached GL state is no longer what is set
    g_tgt_valid = g_state_valid = false;
    g_cur_prog = prog;
    return true;
}

// System dialogs (overlay.h) blended over the presented window, pixel for pixel
void overlay_pass(GLint ww, GLint wh) {
    overlay::Image im;
    if (!overlay::frame((u32)ww, (u32)wh, &im)) return;
    static GLuint prog = 0, tex = 0;
    static GLint loc_h = -1;
    static u64 serial = 0;
    if (!prog) {
        const std::string vs =
            std::string(fullscreen_shader_header) +
            "void main() { vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
        const std::string fs =
            std::string(fullscreen_shader_header) +
            "uniform sampler2D u_tex;\n"
            "uniform vec4 u_h;   // x = image height (its rows run top-down)\n"
            "out vec4 o;\n"
            "void main() { o = texelFetch(u_tex, ivec2(gl_FragCoord.x, u_h.x - gl_FragCoord.y), 0); }\n";
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
        prog = glCreateProgram();
        glAttachShader(prog, v);
        glAttachShader(prog, f);
        glLinkProgram(prog);
        glDeleteShader(v);
        glDeleteShader(f);
        glUseProgram(prog);
        glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
        loc_h = glGetUniformLocation(prog, "u_h");
        glGenTextures(1, &tex);
    }
    active_unit(0);
    bind_tex2d(tex);
    if (im.serial != serial) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)im.w, (GLsizei)im.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, im.px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        serial = im.serial;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    srgb_write(false);
    glViewport(0, 0, ww, wh);
    glUseProgram(prog);
    glUniform4f(loc_h, (float)im.h - 0.5f, 0, 0, 0);
    bind_vao(g_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_BLEND);
    g_tgt_valid = g_state_valid = false;
    g_cur_prog = prog;
}

u64 frame_number() { return g_frame; }
bool report(u32 type, u32 ea) {
    if (type != 1 || !gl_ok) return false;   // CELL_GCM_ZPASS_PIXEL_CNT
    if (g_zpass.enabled) {   // split the running span so the report covers everything drawn so far
        zpass_close_span();
        zpass_open_span();
    }
    g_zpass.pending.push_back({ea, g_zpass.spans});
    g_zpass.issued++;
    rsx::report_issued();
    static const bool zlog = getenv("F1CE_ZPASS_LOG") != nullptr;   // debug: the target each report is issued on
    static u64 last_draws = 0;
    if (zlog && g_frame % 300 == 0)
        LOG_I("zpass report %06x: counting=%d aa=%08x target %08x %ux%u fmt %x zeta %08x, %llu draws since the last report",
              ea & 0xFFFFFF, g_zpass.enabled, reg(0x1D7C), reg(0x0210), reg(0x0200) >> 16, reg(0x0204) >> 16, reg(0x0208), reg(0x0214),
              (unsigned long long)(g_draws - last_draws));
    last_draws = g_draws;
    return true;
}
// TRANSFORM_CONSTANT words: a constant gets a new version only when its value changes, so programs re-upload less
void vp_const_words(const u32* a, u32 n) {
    bool bumped = false;
    for (u32 i = 0; i < n && vp_const_pos < 468 * 4; i++, vp_const_pos++) {
        if (memcmp(&vp_consts[vp_const_pos], &a[i], 4) == 0) continue;
        if (!bumped) { ++vp_ver; bumped = true; }
        const u32 slot = vp_const_pos >> 2;
        vp_slot_ver[slot] = vp_ver;
        if (slot < g_vp_dirty_lo) g_vp_dirty_lo = slot;
        if (slot > g_vp_dirty_hi) g_vp_dirty_hi = slot;
        if (slot >= 256 && slot <= 271) g_vcd_dirty = true;
        else if (slot >= 458 && slot <= 467) g_vcp_dirty = true;
        memcpy(&vp_consts[vp_const_pos], &a[i], 4);
    }
}

// rsx::g_upload_words: as method() for each word of a run on one upload port
void upload_words(u32 m, const u32* a, u32 n, bool non_inc) {
    if (non_inc) R[m >> 2] = a[n - 1];
    else memcpy(&R[m >> 2], a, n * 4);
    if (m < 0x0C00) {
        const u32 k = std::min(n, 512 * 4 - std::min(vp_load_pos, 512u * 4));
        memcpy(&vp_words[vp_load_pos], a, k * 4);
        vp_load_pos += k;
        g_vp_gen++;
        return;
    }
    vp_const_words(a, n);
}
void method(u32 m, u32 arg) {
    m &= 0xFFFC;
    // fast path: most methods only set state (read at draw time); the ones handled below are flagged in a table
    static const auto special = [] {
        std::array<bool, 0x800> t{};
        for (u32 x : {0x1D7Cu, 0x17CCu, 0x17C8u, 0x1E9Cu, 0x1EFCu, 0x1D94u, 0x1808u, 0x1814u, 0x1824u}) t[x >> 2] = true;
        for (u32 x = 0x0B80; x < 0x0C00; x += 4) t[x >> 2] = true;   // TRANSFORM_PROGRAM
        for (u32 x = 0x1F00; x < 0x1F80; x += 4) t[x >> 2] = true;   // TRANSFORM_CONSTANT
        return t;
    }();
    static bool inited = false;
    if (__builtin_expect(inited, 1) && m < 0x2000 && !special[m >> 2]) { R[m >> 2] = arg; return; }
    gl_init_once();
    inited = true;
    // the front end's shortcuts (as rsx_vk.cpp): plain register writes skip this call, vertex program words come in runs.
    // F1CE_TRACE_VPC needs each constant write here.
    if (!g_plain_on) {
        for (u32 i = 0; i < 0x800; i++) g_plain[i] = !special[i];
        if (!getenv("F1CE_TRACE_VPC")) g_upload_words = upload_words;
        g_plain_on = true;
    }
    if (m == 0x1D7C || m == 0x17CC) {   // debug: distinct values (AA control / zpass enable)
        static std::set<u64> seen;
        static std::mutex mu;
        std::lock_guard lk(mu);
        if (seen.size() < 64 && seen.insert(((u64)m << 32) | arg).second) LOG_I("rsx: method %04x = %08x (frame %llu)", m, arg, (unsigned long long)g_frame);
    }
    if (m == 0x1D7C) { R[m >> 2] = arg; return; }   // ANTI_ALIASING_CONTROL (bit 0: multisampling, bit 4: alpha to coverage)
    // NV4097_SET_ZPASS_PIXEL_COUNT_ENABLE: the game turns counting on once (0x42D8xx) and leaves it on. (It used to be
    // taken from bit 0 of 0x1D7C, the multisampling switch, so reports issued while that was off counted nothing.)
    if (m == 0x17CC) { R[m >> 2] = arg; if (gl_ok) zpass_enable(arg & 1); return; }
    if (gl_ok && m == 0x17C8 && arg == 1) {                         // NV4097_CLEAR_REPORT_VALUE (ZPASS_PIXEL_CNT)
        bool on = g_zpass.enabled;
        zpass_enable(false);
        g_zpass.retired.push_back({g_zpass.issued, std::move(g_zpass.spans)});
        g_zpass.spans.clear();
        zpass_enable(on);
        return;
    }
    static const bool sub_stats = getenv("F1CE_SUBCH_STATS") != nullptr;   // debug (a map update + log per method)
    if ((m >> 13) && sub_stats) {   // other subchannels (2D objects): method histogram
        static std::map<u32, u64> hist;
        static u64 total = 0;
        if ((m & 0x1FFF) == 0) LOG_I("rsx: subchannel %u SET_OBJECT %08x", m >> 13, arg);
        hist[m]++;
        if (++total % 2000 == 1) {
            std::string h;
            for (auto& [k, v] : hist) { char b[32]; snprintf(b, sizeof(b), " %u:%04x=%llu", k >> 13, k & 0x1FFF, (unsigned long long)v); h += b; }
            LOG_I("rsx: subchannel methods:%s", h.c_str());
        }
    }
    u32 prev = R[m >> 2];
    R[m >> 2] = arg;
    if (!gl_ok) return;
    if (m >> 13) { method_2d(m >> 13, m & 0x1FFF, arg); return; }
    if (m >= 0x0B80 && m < 0x0C00) {                    // TRANSFORM_PROGRAM[32]
        if (vp_load_pos < 512 * 4) vp_words[vp_load_pos++] = arg;
        g_vp_gen++;
        return;
    }
    if (m >= 0x1F00 && m < 0x1F80) {                    // TRANSFORM_CONSTANT[32]
        {   // debug: F1CE_TRACE_VPC=<slot> logs writes to that vertex constant during the traced frame
            static const int vpc = getenv("F1CE_TRACE_VPC") ? atoi(getenv("F1CE_TRACE_VPC")) : -1;
            static const long long tf = getenv("F1CE_TRACE_FRAME") ? atoll(getenv("F1CE_TRACE_FRAME")) : -1;
            if ((int)(vp_const_pos >> 2) == vpc && (long long)g_frame == tf) {
                float f; memcpy(&f, &arg, 4);
                LOG_I("trace vpc[%d].%c = %g (draws so far %llu)", vpc, "xyzw"[vp_const_pos & 3], f, (unsigned long long)g_draws);
            }
        }
        vp_const_words(&arg, 1);
        return;
    }
    switch (m) {
        case 0x1E9C: vp_load_pos = (arg & 511) * 4; break;       // TRANSFORM_PROGRAM_LOAD
        case 0x1EFC: vp_const_pos = (arg % 468) * 4; break;     // TRANSFORM_CONSTANT_LOAD
        case 0x1D94: clear(arg); break;                          // CLEAR_SURFACE
        case 0x1808:                                             // SET_BEGIN_END
            if (arg) {
                g_prim = arg;
                g_array_ranges.clear();
                g_index_ranges.clear();
            } else {
                if (!g_index_ranges.empty()) draw(true);
                else if (!g_array_ranges.empty()) draw(false);
                g_array_ranges.clear();
                g_index_ranges.clear();
            }
            break;
        case 0x1814: g_array_ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1}); break;   // DRAW_ARRAYS
        case 0x1824: g_index_ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1}); break;   // DRAW_INDEX_ARRAY
        default: (void)prev; break;
    }
}

static void report_web_perf_flip() {
    const double now = emscripten_get_now();
    static const double start = now;
    static double last_flip = now;
    static uint64_t last_second = 0;
    ++g_web_perf.flips;
    const double dt = now - last_flip;
    g_web_perf.frame_max_ms = std::max(g_web_perf.frame_max_ms, dt);
    last_flip = now;
    const u64 idle_now = g_rsx_idle_us.load(std::memory_order_relaxed);
    static u64 prev_idle_us = idle_now;
    const double idle_ms = (idle_now - prev_idle_us) / 1000.0;
    prev_idle_us = idle_now;
    static const bool spike_log = getenv("F1CE_SPIKE_LOG") != nullptr;
    if (spike_log && dt > 23.0 && g_pass.f_cmds > 500) {
        const double cpu_ms = dt - idle_ms - g_pass.f_flush_ms - g_pass.f_prog_ms - g_pass.f_pres_ms - g_pass.f_swap_ms - g_pass.f_evict_ms;
        LOG_W("[spike] f=%llu dt=%.1f idle=%.1f cpu=%.1f flush=%.1f prog=%.1f pres=%.1f swap=%.1f evict=%.1f fl=%u(fbo=%u,hud=%u,sc=%u) idx=%uk vtx=%uk(%u/%u/%u/%u) ubo=%uk pipes=%u",
              (unsigned long long)g_frame, dt, idle_ms, cpu_ms, g_pass.f_flush_ms, g_pass.f_prog_ms, g_pass.f_pres_ms, g_pass.f_swap_ms, g_pass.f_evict_ms,
              g_pass.f_flushes, g_pass.f_bt_fbo, g_pass.f_bt_hud, g_pass.f_bt_sc,
              g_pass.f_idx_b >> 10, g_pass.f_vtx_b >> 10, g_pass.f_vtx_pass, g_pass.f_vtx_rnew, g_pass.f_vtx_rmod, g_pass.f_vtx_ve, g_pass.f_ubo_b >> 10, g_pass.f_pipes);
    }
    g_pass.f_flushes = g_pass.f_cmds = g_pass.f_idx_b = g_pass.f_vtx_b = g_pass.f_ubo_b = 0;
    g_pass.f_bt_fbo = g_pass.f_bt_hud = g_pass.f_bt_sc = g_pass.f_pipes = 0;
    g_pass.f_vtx_pass = g_pass.f_vtx_rnew = g_pass.f_vtx_rmod = g_pass.f_vtx_ve = 0;
    memset(g_pass.f_why, 0, sizeof(g_pass.f_why));
    g_pass.f_flush_ms = g_pass.f_prog_ms = g_pass.f_pres_ms = g_pass.f_swap_ms = g_pass.f_evict_ms = 0;
    if (g_pipekey) gl_pk_frame();
    if (g_pass_reuse) g_pr.on_frame();
    const auto second = static_cast<uint64_t>((now - start) / 1000.0);
    if (second == last_second) return;
    last_second = second;
    if (g_gl_count) gl_count_report(g_web_perf.flips);
    if (g_pipekey) gl_pk_report();
    if (g_pass_reuse) g_pr.report();
    if (g_pull.requested && g_web_perf.flips) {
        printf("[vpull] per frame pulled %.1f declined %.1f, cached %zu texels, capacity %u\n",
               (double)g_pull.draws / g_web_perf.flips, (double)(g_web_perf.draws - g_pull.draws) / g_web_perf.flips,
               g_pull.data.size() / 4, g_pull.capacity);
        g_pull.draws = 0;
    }
    if (g_md_census && g_web_perf.flips) {
        const double f = g_web_perf.flips;
        printf("[md] per frame: draws %.0f, calls if one per run: fixed %.0f, +vtx %.0f, +all %.0f; breaks: program %.0f state %.0f textures %.0f mode %.0f; vertex breaks: offsets %.0f buffers %.0f layout %.0f\n",
               g_md[0] / f, g_md[1] / f, g_md[2] / f, g_md[3] / f, g_md[4] / f, g_md[5] / f, g_md[6] / f, g_md[7] / f, g_md[8] / f, g_md[9] / f, g_md[10] / f);
        memset(g_md, 0, sizeof(g_md));
    }

    uint64_t fetches = 0, bytes = 0;
    double fetch_ms = 0, fetch_max_ms = 0, lock_ms = 0;
    if (wasm_data::take_range_perf)
        wasm_data::take_range_perf(fetches, bytes, fetch_ms, fetch_max_ms, lock_ms);
    const auto texlive = static_cast<size_t>(std::count_if(g_textures.begin(), g_textures.end(),
        [](const auto& entry) { return entry.second.tex != 0; }));
    // host memory map per second: heap in use, host break (address, MB; dlmalloc never trims, so it is the high-water
    // mark of the host heap, which may grow to mem::HOST_END), dlmalloc arena, guest user memory in use (sys_memory_allocate)
    const struct mallinfo mi = mallinfo();
#ifdef F1CE_HOST_GUARD
    {   // diagnostic: the numbers that decide whether the next thread's 4 MB stack can be allocated at all (dlmalloc:
        // arena = break - heap base, fordblks = free bytes) and whether a guest write moved the break somewhere absurd
        // the two libc globals pthread_create sizes a new thread block from: a guest write into the host's static data
        // that lands on them makes the next thread's request absurd, and the allocator answers null (the crash)
        static size_t seen[2] = {0, 0};
        if (seen[0] != __default_stacksize || seen[1] != __pthread_tsd_size) {
            LOG_E("host libc state changed: default stack %zu -> %zu, tsd %zu -> %zu (break %.1f MB)", seen[0],
                  __default_stacksize, seen[1], __pthread_tsd_size, (uintptr_t)sbrk(0) / 1048576.0);
            seen[0] = __default_stacksize;
            seen[1] = __pthread_tsd_size;
        }
        const double brk_mb = (uintptr_t)sbrk(0) / 1048576.0;
        static int was_bad = -1;
        const int bad = brk_mb > (mem::HOST_END >> 20) - 64.0 ? 1 : 0;   // within 64 MB of the end of linear memory
        if (bad != was_bad)
            LOG_W("host heap state: break %.0f MB, arena %.0f MB, in use %.0f MB, free %.1f MB%s", brk_mb,
                  mi.arena / 1048576.0, mi.uordblks / 1048576.0, mi.fordblks / 1048576.0,
                  bad ? " (break near the end of linear memory)" : "");
        was_bad = bad;
    }
#endif
    printf("[perf] g ts=%.0f fl=%u frame=%.3f disc=%llu/%.3f/%.3f lockw=%.3f kb=%.3f "
           "tex=%u/%.3f/%.3f prog=%u draws=%u lost=%d heap=%.3f texlive=%zu up=%u/%llu,%u/%llu,%u/%llu brk=%.1f arena=%.1f guser=%.1f\n",
           emscripten_date_now(), g_web_perf.flips, g_web_perf.frame_max_ms,
           static_cast<unsigned long long>(fetches), fetch_ms, fetch_max_ms, lock_ms, bytes / 1024.0,
           g_web_perf.textures, g_web_perf.texture_us / 1000.0, g_web_perf.texture_max_us / 1000.0,
           g_web_perf.programs, g_web_perf.draws, static_cast<int>(host::gl_context_lost()),
           mi.uordblks / 1048576.0, texlive, g_web_perf.up_idx, (unsigned long long)g_web_perf.up_idx_b >> 10,
           g_web_perf.up_vtx, (unsigned long long)g_web_perf.up_vtx_b >> 10, g_web_perf.up_c, (unsigned long long)g_web_perf.up_c_b >> 10,
           (uintptr_t)sbrk(0) / 1048576.0, mi.arena / 1048576.0, (mem::USER_SIZE - mem::user_available()) / 1048576.0);
    g_web_perf = {};
}

u64 g_3d_frame = 0;   // frame of the first 3D scene (F1CE_QUIT_AFTER_3D runs), for F1CE_DUMP_WINDOW_RANGE=+a:b
void flip(u32 ea, u32 pitch, u32 width, u32 height) {
    note_display(ea - mem::RSX_LOCAL);
    gl_init_once();
    static const bool spike_log_f = getenv("F1CE_SPIKE_LOG") != nullptr;
    if (gl_ok) flush_pass(6);
    const double t_pres0 = spike_log_f ? emscripten_get_now() : 0.0;
    if (gl_ok) resolve_all_ms();
    {   // debug: F1CE_RSX_STALL=<frame>:<ms>[:<count>] stalls the renderer (tests the PPU throttle / FIFO robustness)
        static const char* st = getenv("F1CE_RSX_STALL");
        static const u64 st_frame = st ? strtoull(st, nullptr, 10) : 0;
        static const u32 st_ms = st && strchr(st, ':') ? (u32)atoi(strchr(st, ':') + 1) : 0;
        static const char* st3 = st && strchr(st, ':') ? strchr(strchr(st, ':') + 1, ':') : nullptr;
        static const u64 st_count = st3 ? strtoull(st3 + 1, nullptr, 10) : 1;
        if (st && g_frame >= st_frame && g_frame < st_frame + st_count) sleep_usec(st_ms * 1000ull);
    }
    if (!g_start_us) g_start_us = time_usec();
    {   // debug: F1CE_GL_FINISH=1 waits for the GPU at each flip and logs the average wait (GPU-bound check)
        static const bool fin = getenv("F1CE_GL_FINISH") != nullptr;
        static u64 wait_us = 0, n = 0;
        if (fin) {
            u64 t = time_usec();
            glFinish();
            wait_us += time_usec() - t;
            if (++n % 300 == 0) { LOG_I("perf gpu: glFinish at flip waits %.1f ms per frame", wait_us / 300.0 / 1e3); wait_us = 0; }
        }
    }
    {   // debug: F1CE_FLIP_LOG=<first>,<count> logs the displayed buffer and the targets drawn/cleared per frame
        static const char* fl = flip_log_env();
        static u64 first = fl ? strtoull(fl, nullptr, 10) : 0, count = fl && strchr(fl, ',') ? strtoull(strchr(fl, ',') + 1, nullptr, 10) : 0;
        if (fl && g_frame >= first && g_frame < first + count) {
            std::string d;
            for (auto& [off, n] : g_frame_targets) { char b[32]; snprintf(b, sizeof(b), " %08x:%u", off, n); d += b; }
            LOG_I("flip %llu: show %08x | drawn%s", (unsigned long long)g_frame, ea - mem::RSX_LOCAL, d.c_str());
        }
        g_frame_targets.clear();
    }
    g_frame_scene = g_scene_tag.load(std::memory_order_acquire);
    prelink_step();
    pipe_warm_step();
    g_frame++;
    if (g_frame % 300 == 0) LOG_I("rsx flip: display buffer offset %08x", ea - mem::RSX_LOCAL);
    if (!gl_ok) {
        host::present(ea, pitch, width, height);
        report_web_perf_flip();
        return;
    }
    static u32 g_last_presented_offset = ~0u;
    u32 offset = ea - mem::RSX_LOCAL;
    int ww, wh;
    host::gl_drawable_size(&ww, &wh);
    auto it = g_surfaces.find(offset);
    if (it == g_surfaces.end() || !it->second.tex || it->second.write_seq == 0) {
        if (g_last_presented_offset != ~0u) {
            auto prev = g_surfaces.find(g_last_presented_offset);
            it = (prev != g_surfaces.end() && prev->second.tex && prev->second.write_seq > 0) ? prev : g_surfaces.end();
        } else {
            it = g_surfaces.end();
        }
    } else {
        g_last_presented_offset = offset;
    }
    if (it == g_surfaces.end()) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0); g_tgt_valid = false;
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, ww, wh);
        glClearColor(0, 0, 0, 1);
        srgb_write(false);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    // debug: F1CE_DUMP_SURFACES=off1,off2,... dumps those surfaces every 300 frames (frame_s<off>_<n>_WxH.argb)
    static const char* dump_list = getenv("F1CE_DUMP_SURFACES");
    if (dump_list && g_frame % 300 == 0) {
        std::string l = dump_list;
        size_t pos = 0;
        while (pos < l.size()) {
            size_t e = l.find(',', pos);
            u32 off = (u32)strtoul(l.substr(pos, e == std::string::npos ? std::string::npos : e - pos).c_str(), nullptr, 16);
            dump_surface(off, "");
            if (e == std::string::npos) break;
            pos = e + 1;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0); g_tgt_valid = false;
    }
    bool overlay_drawn = false;   // (before the window dump, so that it shows the dialogs)
    if (it != g_surfaces.end()) {
        Surface& s = it->second;
        srgb_write(false);
        const u32 pw = scaled(s.width, s.scale_x), ph = scaled(s.height, s.scale_y);
        // The SDL canvas may be multisampled. WebGL2 cannot blit into a multisampled destination.
        const bool use_present_pass = true;
        if (!(use_present_pass && present_pass(s, ww, wh))) {
            // the vertex shader already maps RSX top-left window coords to GL (top row = top of image)
            glBindFramebuffer(GL_READ_FRAMEBUFFER, s.fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            GLint rx, ry, rw, rh;
            present_rect(s, ww, wh, &rx, &ry, &rw, &rh);
            if (rw != ww || rh != wh) {   // black bars around the image
                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glClearColor(0, 0, 0, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                g_state_valid = false;
            }
            glBlitFramebuffer(0, 0, (GLint)pw, (GLint)ph, rx, ry, rx + rw, ry + rh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            g_pr_blits[3]++;
        }
        g_tgt_valid = false;
        if (practice_ghost::draw_gl(ww, wh)) {
            g_cur_vao = 0; g_cur_vbo = 0; g_cur_ibo = 0;
            g_cur_prog = 0; g_tgt_valid = g_state_valid = false;
        }
        overlay_pass(ww, wh);
        overlay_drawn = true;
        {   // debug: F1CE_DUMP_WINDOW=<n> saves the window (after presentation) every n-th frame as frame_w_<frame>_WxH.argb
            // (F1CE_DUMP_WINDOW_RANGE=<first>:<last> limits it to those frames; +<first>:<last> counts them from the
            // first 3D scene of a F1CE_QUIT_AFTER_3D run, whose frame number depends on the mode)
            static const int dw = getenv("F1CE_DUMP_WINDOW") ? atoi(getenv("F1CE_DUMP_WINDOW")) : 0;
            static u64 dw_lo = 0, dw_hi = ~0ull;
            static bool dw_rel = false;
            static const bool dw_range = [] {
                if (const char* r = getenv("F1CE_DUMP_WINDOW_RANGE")) {
                    dw_rel = *r == '+';
                    sscanf(r + dw_rel, "%llu:%llu", (unsigned long long*)&dw_lo, (unsigned long long*)&dw_hi);
                }
                return true;
            }();
            (void)dw_range;
            const u64 base = dw_rel ? (g_3d_frame ? g_3d_frame : ~0ull / 2) : 0;
            if (dw > 0 && g_frame % (u64)dw == 0 && g_frame >= base + dw_lo && g_frame <= base + dw_hi) {
                std::vector<u32> px((size_t)ww * wh), fl(px.size());
                glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                read_pixels_bgra(0, 0, ww, wh, px.data());
                for (GLint y = 0; y < wh; y++) memcpy(&fl[(size_t)y * ww], &px[(size_t)(wh - 1 - y) * ww], (size_t)ww * 4);
                char name[96];
                snprintf(name, sizeof(name), "frame_w_%05llu_%dx%d.argb", (unsigned long long)g_frame, (int)ww, (int)wh);
                if (FILE* f = fopen(name, "wb")) { fwrite(fl.data(), 4, fl.size(), f); fclose(f); }
            }
        }
    }
    if (!overlay_drawn) overlay_pass(ww, wh);
    zpass_resolve(rsx::zpass_mode() == rsx::ZpassMode::flip);
    bool wb_bound = false;
    for (auto& [k, sf] : g_surfaces)   // main-memory render targets: drain before swap on native; on web, drain ONLY at start of next frame (empty cmdbuf)
        if (sf.main_ea && sf.wb_dirty) {
            write_back_start(&sf);
            wb_bound = true;
        }
    if (wb_bound) glBindFramebuffer(GL_FRAMEBUFFER, 0);
    g_tgt_valid = false;
    if (spike_log_f) g_pass.f_pres_ms = emscripten_get_now() - t_pres0;
    const double t_sw0 = spike_log_f ? emscripten_get_now() : 0.0;
    u64 ts = time_usec();
    host::gl_swap();
    g_prof.other += time_usec() - ts;
    if (spike_log_f) g_pass.f_swap_ms = emscripten_get_now() - t_sw0;
    report_web_perf_flip();
    {
        static u64 window_start = time_usec(), window_frames = 0;
        static u64 idle_last = g_rsx_idle_us.load(std::memory_order_relaxed);
        if (g_gl_profile && g_frame == 1) {
            report_gl_profile(0, 0, 0, 0, 0, nullptr, 0);
            g_gl_cache_calls = {};
        }
        window_frames++;
        if (time_usec() - window_start >= 5000000) {
            u64 now = time_usec(), wall = now - window_start;
            double nf = (double)window_frames;
            window_frames = 0;
            const u64 idle_cur = g_rsx_idle_us.load(std::memory_order_relaxed);
            u64 idle = idle_cur - idle_last;
            idle_last = idle_cur;
            if (g_gl_profile) {
                char output[8192];
                if (report_gl_profile((int)nf, wall / nf / 1e3, idle / nf / 1e3, g_prof.other / nf / 1e3,
                                      g_prof.draws / nf, output, sizeof(output)))
                    printf("[fce] prof GL %s\n", output);
                printf("[fce] prof cache_gl vbo=%.2f vao=%.2f uniform=%.2f texture=%.2f texture_hash_ms=%.3f allregion=%.1f samefirst=%.1f vao_ok=%.1f vao_hit=%.1f\n",
                       g_gl_cache_calls.vbo / nf, g_gl_cache_calls.vao / nf, g_gl_cache_calls.uniform / nf,
                       g_gl_cache_calls.texture / nf, g_prof.t_texhash / nf / 1e3,
                       g_gl_cache_calls.d_allregion / nf, g_gl_cache_calls.d_samefirst / nf, g_gl_cache_calls.d_vao_ok / nf, g_gl_cache_calls.d_vao_hit / nf);
                g_gl_cache_calls = {};
                printf("[fce] prof flush cmds=%.1f fbo=%.1f texparam=%.1f texup=%.1f vtxregion=%.1f idx=%.1f resolve=%.1f flip=%.1f nobatch=%.1f hud=%.1f scissor=%.1f\n",
                       g_flush_cmds_win / nf, g_flush_why_win[0] / nf, g_flush_why_win[1] / nf, g_flush_why_win[2] / nf, g_flush_why_win[3] / nf,
                       g_flush_why_win[4] / nf, g_flush_why_win[5] / nf, g_flush_why_win[6] / nf, g_flush_why_win[7] / nf, g_flush_why_win[8] / nf,
                       g_flush_why_win[9] / nf);
                memset(g_flush_why_win, 0, sizeof(g_flush_why_win));
                printf("[fce] prof region recenter=%.1f/%.0fv grow=%.1f/%.0fv changed=%.1f/%.0fv streamed=%.1f/%.0fv fp_hashes=%.1f regions=%zu\n",
                       g_rg_win[0] / nf, g_rg_win[1] / nf, g_rg_win[2] / nf, g_rg_win[3] / nf, g_rg_win[4] / nf, g_rg_win[5] / nf,
                       g_rg_win[6] / nf, g_rg_win[7] / nf, g_fp_hashes_win / nf, g_regions.size());
                memset(g_rg_win, 0, sizeof(g_rg_win));
                {
                    std::vector<std::pair<u64, TexHashWin>> v(g_tex_hash_win.begin(), g_tex_hash_win.end());
                    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
                    char line[512]; int o = snprintf(line, sizeof(line), "[fce] prof texhash n=%zu", v.size());
                    for (size_t k = 0; k < v.size() && k < 5 && o < 400; k++)
                        o += snprintf(line + o, sizeof(line) - o, " | ea=%08x %ux%u f=%x %.0fKB/f %.1f/f", (u32)(v[k].first >> 32), v[k].second.w,
                                      v[k].second.h, v[k].second.fmt, v[k].second.bytes / nf / 1024.0, v[k].second.n / nf);
                    printf("%s\n", line);
                    g_tex_hash_win.clear();
                    u64 tot = 0, tot_n = 0, by_kind[3] = {};
                    for (auto& [k, e] : g_vtx_hash_win) { tot += e.bytes; tot_n += e.n; by_kind[e.fmt < 3 ? e.fmt : 0] += e.bytes; }
                    std::vector<std::pair<u64, TexHashWin>> vv(g_vtx_hash_win.begin(), g_vtx_hash_win.end());
                    std::sort(vv.begin(), vv.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
                    o = snprintf(line, sizeof(line), "[fce] prof vtxhash keys=%zu %.0fKB/f %.0f/f region=%.0fKB vtxe=%.0fKB", vv.size(), tot / nf / 1024.0, tot_n / nf, by_kind[1] / nf / 1024.0, by_kind[2] / nf / 1024.0);
                    for (size_t k = 0; k < vv.size() && k < 5 && o < 400; k++)
                        o += snprintf(line + o, sizeof(line) - o, " | %08x k%u sp=%u fl=%u %.0fKB/f %.1f/f", (u32)(vv[k].first >> 32), vv[k].second.fmt, vv[k].second.w,
                                      vv[k].second.h, vv[k].second.bytes / nf / 1024.0, vv[k].second.n / nf);
                    printf("%s\n", line);
                    {   // region hash bytes by why-flags (1 small, 4 partial, 8 changed<=120f, 16 no sentinel, 32 sparse)
                        std::map<u32, u64> byf;
                        for (auto& [k, e] : g_vtx_hash_win) if (e.fmt == 1) byf[e.h & ~2u] += e.bytes;
                        o = snprintf(line, sizeof(line), "[fce] prof vtxhash-why");
                        for (auto& [f, b] : byf) if (o < 480) o += snprintf(line + o, sizeof(line) - o, " f%u=%.0fKB", f, b / nf / 1024.0);
                        printf("%s\n", line);
                    }
                    g_vtx_hash_win.clear();
                }
                g_fp_hashes_win = 0;
                g_flush_cmds_win = 0;
            }
            LOG_I("perf vtx: converted %.0f cached-range verts + %.0f instanced verts per frame, hashed %.1f MB vertex + %.1f MB texture data (new %.0f, changed %.0f), %.0f indices rebuilt (region grow %.0f changed %.0f, old path %.0f) | ms: ring wait %.1f (%.0f segments) index %.1f hash %.1f convert+upload %.1f bind %.1f (%.0f calls) draw call %.1f",
                  g_prof.conv_verts / nf, g_prof.conv_inst / nf, g_prof.hashed / nf / 1e6, g_prof.tex_hashed / nf / 1e6,
                  g_prof.conv_new / nf, g_prof.conv_changed / nf, g_prof.idx_built / nf, g_prof.ir_grow / nf, g_prof.ir_changed / nf, g_prof.idx_old / nf, g_prof.t_ringwait / nf / 1e3, g_prof.ring_segs / nf, g_prof.t_index / nf / 1e3, g_prof.t_hash / nf / 1e3, g_prof.t_conv / nf / 1e3, g_prof.t_bind / nf / 1e3, g_prof.binds / nf, g_prof.t_draw / nf / 1e3);
            LOG_I("perf: %.1f fps | per frame ms: program %.1f textures %.1f (uniforms %.1f state %.1f uploads %.1f) vertices %.1f submit %.1f swap %.1f, fifo idle %.1f | %llu draws %llu verts",
                  nf * 1e6 / wall, g_prof.program / nf / 1e3, g_prof.textures / nf / 1e3, g_prof.t_pre / nf / 1e3, g_prof.t_apply / nf / 1e3, g_prof.t_upload / nf / 1e3, g_prof.vertices / nf / 1e3, g_prof.submit / nf / 1e3,
                  g_prof.other / nf / 1e3, idle / nf / 1e3, (unsigned long long)(g_prof.draws / nf), (unsigned long long)(g_prof.verts / nf));
            if (getenv("F1CE_PROF"))   // the same numbers on the page console (LOG_I does not reach the QA log)
                printf("[fce] prof fps=%.1f program=%.1f textures=%.1f uniforms=%.1f state=%.1f uploads=%.1f vertices=%.1f submit=%.1f swap=%.1f idle=%.1f index=%.1f hash=%.2f convert=%.2f bind=%.1f drawcall=%.1f hashedMB=%.2f convverts=%.0f\n",
                       nf * 1e6 / wall, g_prof.program / nf / 1e3, g_prof.textures / nf / 1e3, g_prof.t_pre / nf / 1e3, g_prof.t_apply / nf / 1e3,
                       g_prof.t_upload / nf / 1e3, g_prof.vertices / nf / 1e3, g_prof.submit / nf / 1e3, g_prof.other / nf / 1e3, idle / nf / 1e3,
                       g_prof.t_index / nf / 1e3, g_prof.t_hash / nf / 1e3, g_prof.t_conv / nf / 1e3, g_prof.t_bind / nf / 1e3, g_prof.t_draw / nf / 1e3,
                       g_prof.hashed / nf / 1e6, (g_prof.conv_verts + g_prof.conv_inst) / nf);
            LOG_I("perf texture units: %.0f memo hits, %.0f misses per frame", g_prof.memo_hits / nf, g_prof.memo_miss / nf);
            if (g_prof.tex_decoded)
                LOG_I("perf textures: %.2f MB decoded per frame, %.2f ms (upload + dispatch)", g_prof.tex_decoded / nf / 1048576.0, g_prof.t_texdec / nf / 1e3);
            g_prof = {};
            window_start = now;
        }
    }
    {   // test aid: F1CE_QUIT_AFTER_3D=<s>: the first frame with >= 800 draws starts a timer; after <s> seconds
        // the displayed frame and the 3D target 0x740000 are saved (frame_s*_quit) and the process exits
        static const double quit_after = getenv("F1CE_QUIT_AFTER_3D") ? atof(getenv("F1CE_QUIT_AFTER_3D")) : -1;
        static u64 last_draws = 0, start_us = 0;
        u64 frame_draws = g_draws - last_draws;
        g_last_frame_draws = frame_draws;
        note_frame_scene(frame_draws);
        last_draws = g_draws;
        if (quit_after >= 0) {
            if (!start_us && frame_draws >= 800) {
                start_us = time_usec();
                g_3d_frame = g_frame;
                LOG_I("rsx: 3D scene detected at frame %llu (%llu draws), %.1f s after the first frame", (unsigned long long)g_frame,
                      (unsigned long long)frame_draws, (time_usec() - g_start_us) / 1e6);
            }
            if (start_us && time_usec() - start_us >= (u64)(quit_after * 1e6)) {
                dump_surface(offset, "_quit");
                dump_surface(0x740000, "_quit");
                // debug: F1CE_SCAN_WORD=<hex>[,<hex>] searches committed guest memory for those words (context printed)
                if (const char* e = getenv("F1CE_SCAN_WORD")) {
                    std::vector<u32> words;
                    for (const char* p = e; *p;) { words.push_back((u32)strtoul(p, nullptr, 16)); while (*p && *p != ',') p++; if (*p) p++; }
                    int hits = 0;
                    // the committed guest ranges (core.cpp mem::init): ELF + main memory, HLE heap, user memory, RSX
                    // local memory, stacks; read through host pointers (the values are big-endian)
                    const u32 ranges[][2] = {{0x10000, 0x12000000}, {mem::MAIN_HEAP, mem::MAIN_HEAP + mem::MAIN_HEAP_SIZE},
                                             {mem::USER_BASE, mem::USER_BASE + mem::USER_SIZE},
                                             {mem::RSX_LOCAL, mem::RSX_LOCAL + mem::RSX_LOCAL_SIZE}};
                    for (auto& r : ranges) {
                        const u32* base = (const u32*)gmem(r[0]);
                        for (u32 i = 0; i < (r[1] - r[0]) / 4 && hits < 200; i++) {
                            u32 v = __builtin_bswap32(base[i]);
                            // F1CE_SCAN_FLOAT=<value>: also floats within 0.1% (plain or halfword-swapped as in FPs)
                            static const float sf = getenv("F1CE_SCAN_FLOAT") ? (float)atof(getenv("F1CE_SCAN_FLOAT")) : 0.0f;
                            if (sf != 0.0f) {
                                for (u32 x : {v, (v << 16) | (v >> 16)}) {
                                    float f; memcpy(&f, &x, 4);
                                    if (std::fabs(f - sf) <= std::fabs(sf) * 0.001f) {
                                        hits++;
                                        u32 q = r[0] + i * 4, c = q & ~15u;
                                        LOG_I("scan float %g at %08x%s: %08x %08x %08x %08x | %08x %08x %08x %08x", f, q, x == v ? "" : " (swapped)",
                                              ld32(c - 16), ld32(c - 12), ld32(c - 8), ld32(c - 4), ld32(c), ld32(c + 4), ld32(c + 8), ld32(c + 12));
                                    }
                                }
                            }
                            for (u32 wv : words)
                                if (v == wv) {
                                    hits++;
                                    u32 q = r[0] + i * 4, c = q & ~15u;
                                    LOG_I("scan %08x at %08x: %08x %08x %08x %08x | %08x %08x %08x %08x", wv, q, ld32(c - 16),
                                          ld32(c - 12), ld32(c - 8), ld32(c - 4), ld32(c), ld32(c + 4), ld32(c + 8), ld32(c + 12));
                                }
                        }
                    }
                    LOG_I("scan done: %d hits", hits);
                }
                LOG_I("rsx: programs: %llu compiled, %llu from the disk cache, %.0f ms total", (unsigned long long)g_compiled,
                      (unsigned long long)g_cache_hits, g_compile_us / 1000.0);
                LOG_I("rsx: F1CE_QUIT_AFTER_3D reached at frame %llu, exiting", (unsigned long long)g_frame);
                process_exit(0);
            }
        }
    }
    if (g_frame % 600 == 1) LOG_I("rsx: programs: %llu compiled, %llu from the disk cache, %.0f ms total", (unsigned long long)g_compiled,
                                  (unsigned long long)g_cache_hits, g_compile_us / 1000.0);
    if (g_frame % 600 == 1) LOG_I("rsx: frame %llu, %llu draws, %zu programs, %zu textures, %zu surfaces, %zu vertex + %zu index buffers",
                                  (unsigned long long)g_frame, (unsigned long long)g_draws, g_programs.size(),
                                  g_textures.size(), g_surfaces.size(), g_vtx_cache.size(), g_idx_cache.size());
    evict_index_caches(60);
    const double t_ev0 = spike_log_f ? emscripten_get_now() : 0.0;
    evict_buffers();
    if (g_frame % 60 == 0) evict_textures();
    if (spike_log_f) g_pass.f_evict_ms = emscripten_get_now() - t_ev0;
}

// "rsx mem:" (with the "mem:" line, on the RSX thread): what the caches hold; texture and surface sizes are estimates
// from their guest sizes (RGBA8, a full mip chain), the driver's own copies are not seen here
std::string mem_report() {
    double tex = 0, surf = 0, depth = 0;
    for (const auto& [k, t] : g_textures) tex += (double)t.w * t.h * 4 * 4 / 3;
    auto surface_bytes = [](const Surface& s) {
        const double px = (double)scaled(s.width, s.scale_x) * scaled(s.height, s.scale_y);
        return s.tex ? px * 4 + (s.ms_color ? (double)s.ms_w * s.ms_h * 8 * msaa_samples() : 0) : 0;
    };
    for (const auto& [k, s] : g_surfaces) surf += surface_bytes(s);
    for (const auto& [k, s] : g_surface_spares) surf += surface_bytes(s);
    for (const auto& [k, d] : g_depths) depth += (double)scaled(d.width, d.scale_x) * scaled(d.height, d.scale_y) * 4;
    char b[320];
    snprintf(b, sizeof(b), "textures %zu (~%.0f MB), surfaces %zu + %zu spare (~%.0f MB), depth %zu (~%.0f MB), programs %zu (vp %zu fp %zu), vertex buffers %zu + regions %zu, ",
             g_textures.size(), tex / 1048576.0, g_surfaces.size(), g_surface_spares.size(), surf / 1048576.0, g_depths.size(),
             depth / 1048576.0, g_programs.size(), g_vp_cache.size(), g_fp_cache.size(), g_vtx_cache.size(), g_regions.size());
    return b + shared_mem_report();
}
}  // namespace gl
}  // namespace rsx

