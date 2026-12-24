/* OpenGL presentation: video.c's other backend (--renderer=opengl; with --renderer=auto, where there is no Vulkan 1.3).
 * An OpenGL 3.3 core context on the SDL window. It draws what the Vulkan presenter draws, with the same shaders
 * (shaders/present, rf, fsr_easu, fsr_rcas: their Vulkan-only lines are under #ifdef VULKAN, and CMake embeds their
 * GLSL; gl_load.c compiles it as GLSL 3.30): the screens, uploaded each frame, are drawn by the layout and the filter
 * into `target`, a window-sized texture, then Samus Returns' compositor quads (single screen) and the layout label. The
 * target is in Vulkan's orientation (row 0 at the top), as are the shaders' gl_FragCoord (FSR) and texture rows, and is
 * copied into the window turned over (OpenGL's row 0 is at the bottom); the settings overlay (Dear ImGui's OpenGL 3
 * backend) is drawn on the window last. FSR needs GLSL 4.00 (textureGather); below, it is sharp bilinear. No HDR.
 * Two more contexts share this one's objects: the PICA renderer's (pica_gl.c), current on the GX worker, and one for
 * its vertex shaders' background compiles. The screens come at the internal resolution from the renderer's scan-out
 * textures when it has them (as video.c's hi_screen), each after its fence; a fence after their use goes back to it. */
#include "gl_load.h"
#include "video_gl.h"
#include <vulkan/vulkan.h>
#include "rf/overlay_host.h"
#ifdef __SWITCH__
#include <EGL/egl.h>
static EGLDisplay egl_display;   /* (the presenter's, for the other contexts: vgl_renderer_bind) */
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TOP_W 400
#define BOT_W 320
#define SCR_H 240

static const char present_vert[] =
#include "present.vert.glsl.inc"
;
static const char present_frag[] =
#include "present.frag.glsl.inc"
;
static const char rf_vert[] =
#include "rf.vert.glsl.inc"
;
static const char rf_frag[] =
#include "rf.frag.glsl.inc"
;
static const char easu_frag[] =
#include "fsr_easu.frag.glsl.inc"
;
static const char rcas_frag[] =
#include "fsr_rcas.frag.glsl.inc"
;

typedef struct { GLuint id; int w, h; } Tex;
typedef struct { float dst[4], src[4]; int mode[4]; float extra[4]; } Push;                  /* present.vert's P */
typedef struct { float dst[4], src[4], style[4]; int flags[4]; float color[4]; } RfPush;   /* rf.vert's P */

static SDL_Window *win;
#define MORE_COMPILES 2
static SDL_GLContext more_ctx[MORE_COMPILES];   /* (the Switch: the saved programs are made on three threads at the start) */
static SDL_GLContext ctx, pica_ctx, compile_ctx;   /* the presenter's (this thread's), the PICA renderer's (the GX worker's), its compiles' */
static int pica_bound, compile_bound, overlay_up;
/* pica_gl.c: its scan-out textures, under its lock */
void pica_gl_scan_lock(int on);
int pica_gl_scanout(uint32_t addr, GLuint *tex, uint32_t *w, uint32_t *h, GLsync *done);
void pica_gl_scan_shown(GLsync shown);
static GLuint vao, ubo, fbo_draw, fbo_read;
static GLuint prog_present, prog_rf, prog_easu, prog_rcas;
static Tex tex_top, tex_bot, tex_toast, target, fsr_tmp[2], hi_scr[2];
static GLint ubo_align = 256; static GLintptr ubo_off;
#define UBO_SIZE (64 * 1024)

/* a texture of w x h RGBA8 (made again when the size changes), linear, clamped */
static int tex_size(Tex *t, int w, int h) {
    if (t->id && t->w == w && t->h == h) return 0;
    if (!t->id) glGenTextures(1, &t->id);
    glBindTexture(GL_TEXTURE_2D, t->id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    t->w = w; t->h = h;
    return 1;
}
static void tex_upload(const Tex *t, const uint8_t *px) {
    glBindTexture(GL_TEXTURE_2D, t->id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4); glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
}
/* The game's atlases (rf_gui_atlas: its sprites and fonts, the compositor's quads with source 3), each uploaded when it is new;
   NULL until there is one */
static Tex hud_atlas[RF_ATLAS_COUNT]; static unsigned hud_atlas_ver[RF_ATLAS_COUNT];
static const Tex *hud_atlas_tex(int a) {
    const uint8_t *px; uint32_t w, h;
    const unsigned ver = rf_gui_atlas(a, &px, &w, &h);
    if (!ver) return NULL;
    if (ver != hud_atlas_ver[a]) { hud_atlas_ver[a] = ver; tex_size(&hud_atlas[a], (int)w, (int)h); tex_upload(&hud_atlas[a], px); }
    return hud_atlas[a].id ? &hud_atlas[a] : NULL;
}

/* draws go into this texture from here (fbo_draw) */
static void draw_into(const Tex *t) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_draw);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->id, 0);
    glViewport(0, 0, t->w, t->h);
}

/* the next draw's uniform block: a slice of the frame's buffer (orphaned when it fills, and at each frame) */
static void push(const void *data, GLsizeiptr size) {
    if (ubo_off + size > UBO_SIZE) { glBufferData(GL_UNIFORM_BUFFER, UBO_SIZE, NULL, GL_STREAM_DRAW); ubo_off = 0; }
    glBufferSubData(GL_UNIFORM_BUFFER, ubo_off, size, data);
    glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, ubo_off, size);
    ubo_off += (size + ubo_align - 1) / ubo_align * ubo_align;
}

/* a texture into a rectangle of the current target (W x H), as video.c's gpu_quad_view (rot 1: a framebuffer-oriented image;
   grade: the player's colors, extra = brightness, contrast, saturation) */
static void quad_rot(GLuint prog, const Tex *t, VidRect r, float W, float H, int mode, int alpha, const float extra[4], int rot, int grade) {
    if (!r.on || r.w < 1 || r.h < 1 || !prog || !t->id) return;
    Push p = { { r.x / W * 2 - 1, r.y / H * 2 - 1, (r.x + r.w) / W * 2 - 1, (r.y + r.h) / H * 2 - 1 },
               { (float)t->w, (float)t->h, (rot ? r.h : r.w) / (float)t->w, (rot ? r.w : r.h) / (float)t->h }, { mode, alpha, rot, grade }, { 0, 0, 0, 0 } };
    if (extra) memcpy(p.extra, extra, sizeof p.extra);
    glUseProgram(prog);
    glBindTexture(GL_TEXTURE_2D, t->id);
    push(&p, sizeof p);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static void quad(GLuint prog, const Tex *t, VidRect r, float W, float H, int mode, int alpha, const float extra[4]) {
    quad_rot(prog, t, r, W, H, mode, alpha, extra, 0, 0);
}
/* a screen at the internal resolution: the renderer's scan-out texture for the framebuffer at addr (stored as the
   framebuffer is: 240 lines of the screen's width), turned upright into hi_scr[i] (video.c hi_screen). Under the scan-out
   lock. */
static const Tex *hi_screen(int i, uint32_t addr, int screen_w) {
    GLuint t; uint32_t lw, lh; GLsync done;
    if (!addr || !pica_gl_scanout(addr, &t, &lw, &lh, &done) || lw * (uint32_t)screen_w != lh * SCR_H) return NULL;
    if (done) glWaitSync(done, 0, GL_TIMEOUT_IGNORED);   /* the renderer's copy into it first */
    tex_size(&hi_scr[i], (int)lh, (int)lw);
    draw_into(&hi_scr[i]);
    const Tex src = { t, (int)lw, (int)lh };
    /* FXAA (#51) and the player's colors (#25) here, at the internal resolution, before any upscaling (video.c hi_screen) */
    float g[4]; const int grade = rf_grade(g);
    quad_rot(prog_present, &src, (VidRect){ 0, 0, (float)lh, (float)lw, 1 }, (float)lh, (float)lw, rf_fxaa() ? 4 : 0, 0, grade ? g : NULL, 1, grade);
    return &hi_scr[i];
}
/* The Switch: the picture drawn right into the window, and a screen from the renderer's copy as it lies, turned by the draw
   itself. The in-between picture, its copy into the window (upside down, by the 2D engine: 1.1 to 1.3 ms) and the turned
   copies took 2.2 ms of the GPU's 17 for every picture at the battery's clock (2026-12-22). Not with FXAA (made at the
   renderer's resolution) nor FSR (its passes go by the target's rows). PWR_GL_DIRECT=0: as elsewhere */
#ifdef __SWITCH__
static void (APIENTRY *clip_from)(GLenum, GLenum); static GLuint smp_linear; static int direct_state = -1;   /* (each window's anew: vgl_shutdown) */
static int direct_on(const VglFrame *f) {
    int on = direct_state;
    if (on < 0) {
        const char *e = getenv("PWR_GL_DIRECT");
        on = !e || atoi(e);
        if (on && !(clip_from = (void (APIENTRY *)(GLenum, GLenum))SDL_GL_GetProcAddress("glClipControl"))) on = 0;
        if (on) {
            glGenSamplers(1, &smp_linear);
            glSamplerParameteri(smp_linear, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glSamplerParameteri(smp_linear, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glSamplerParameteri(smp_linear, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glSamplerParameteri(smp_linear, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        direct_state = on;
    }
    return on && f->filter != 3 && !getenv("PWR_GL_SHOT_TARGET");
}
/* the renderer's copy of a screen, as it lies (hi_screen without the turn); 0 when there is none. Under the scan-out lock */
static int raw_screen(uint32_t addr, int screen_w, Tex *t) {
    GLuint id; uint32_t lw, lh; GLsync done;
    if (!addr || !pica_gl_scanout(addr, &id, &lw, &lh, &done) || lw * (uint32_t)screen_w != lh * SCR_H) return 0;
    if (done) glWaitSync(done, 0, GL_TIMEOUT_IGNORED);
    t->id = id; t->w = (int)lw; t->h = (int)lh;
    return 1;
}
#endif
/* Samus Returns' compositor: one quad of rf_compose's list, sampling the bottom screen (video.c rf_quad) */
static void rf_quad(const RfQuad *q, const Tex *bottom, float W, float H) {
    if (q->dst[2] <= 0 || q->dst[3] <= 0) return;
    RfPush p = { { q->dst[0] / W * 2 - 1, q->dst[1] / H * 2 - 1, (q->dst[0] + q->dst[2]) / W * 2 - 1, (q->dst[1] + q->dst[3]) / H * 2 - 1 },
                  { q->src[0], q->src[1], q->src[2], q->src[3] }, { q->style[0], q->style[1], q->style[2], q->style[3] },
                  { q->feather, q->circle, q->turn, 0 }, { q->color[0], q->color[1], q->color[2], q->color[3] } };
    glBindTexture(GL_TEXTURE_2D, bottom->id);
    push(&p, sizeof p);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* FSR: EASU upscale of a screen into fsr_tmp[i] at the output size (integer rectangle), before the target's pass */
static void fsr_upscale(int i, const Tex *src, VidRect *r) {
    if (!r->on) return;
    r->x = floorf(r->x + 0.5f); r->y = floorf(r->y + 0.5f); r->w = floorf(r->w + 0.5f); r->h = floorf(r->h + 0.5f);
    if (r->w < 1 || r->h < 1) { r->on = 0; return; }
    tex_size(&fsr_tmp[i], (int)r->w, (int)r->h);
    draw_into(&fsr_tmp[i]);
    float ex[4] = { r->w, r->h, 0, 0 };
    quad(prog_easu, src, (VidRect){ 0, 0, r->w, r->h, 1 }, r->w, r->h, 0, 0, ex);
}

/* Samus Returns: copies of the bottom screen for the compositor's quads that show it as it was (video.c bottom_copy) */
typedef struct { Tex tex; int ok; } BottomCopy;
static void bottom_copy(BottomCopy *c, const Tex *sb, int x0) {   /* columns x0 on, every row */
    if (tex_size(&c->tex, sb->w, sb->h)) c->ok = 0;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_read);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sb->id, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_draw);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->tex.id, 0);
    glBlitFramebuffer(x0, 0, sb->w, sb->h, x0, 0, sb->w, sb->h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    c->ok = 1;
}
static const Tex *bottom_kept(const BottomCopy *c, const Tex *sb) { return c->ok && c->tex.w == sb->w && c->tex.h == sb->h ? &c->tex : sb; }
/* R held (missiles): the HUD's beam slots as they were before (video.c beam_slots) */
static BottomCopy beam_copy;
static const Tex *beam_slots(const Tex *sb) {
    if (rf_beams_held()) return bottom_kept(&beam_copy, sb);
    bottom_copy(&beam_copy, sb, sb->w * 250 / BOT_W);
    return sb;
}
/* The menus' panel: the bottom screen as it last read as a menu (video.c menu_panel) */
static BottomCopy menu_copy;
static const Tex *menu_panel(const Tex *sb) {
    if (!rf_menu_live()) return bottom_kept(&menu_copy, sb);
    bottom_copy(&menu_copy, sb, 0);
    return sb;
}

static void APIENTRY gl_debug(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message, const void *user) {
    (void)source; (void)id; (void)length; (void)user;
    if (severity != 0x826B /* GL_DEBUG_SEVERITY_NOTIFICATION */) fprintf(stderr, "video: OpenGL says (type %#x): %s\n", type, message);
}

static GLuint program(const char *name, const char *header, const char *vs, const char *fs) {
    GLuint p = rf_gl_program(name, header, vs, fs);
    if (!p) return 0;
    GLuint block = glGetUniformBlockIndex(p, "P");
    if (block != GL_INVALID_INDEX) glUniformBlockBinding(p, block, 0);
    glUseProgram(p);
    GLint loc = glGetUniformLocation(p, "tex"); if (loc >= 0) glUniform1i(loc, 0);
    return p;
}

int vgl_init(SDL_Window *window, char *err, size_t err_size) {
    win = window;
#ifdef __SWITCH__
    RF_GL_HOLD();
#endif
    /* the newest core profile the driver has (some give exactly the version asked for: FSR needs 4.0), down to 3.3 */
    static const int versions[][2] = { { 4, 6 }, { 4, 5 }, { 4, 3 }, { 4, 2 }, { 4, 1 }, { 4, 0 }, { 3, 3 } };
    for (size_t i = 0; i < sizeof versions / sizeof *versions && !ctx; i++) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, versions[i][0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, versions[i][1]);
        ctx = SDL_GL_CreateContext(win);
    }
    if (!ctx) { snprintf(err, err_size, "OpenGL 3.3: %s", SDL_GetError()); return -1; }
#ifdef __SWITCH__
    { extern void rf_nx_memory_line(const char *when); rf_nx_memory_line("the window and the first OpenGL context"); }
#endif
#ifdef __SWITCH__
    { extern void rf_nx_gl_share(int on); rf_nx_gl_share(1); }   /* (its EGL takes no share context: nx.c) */
#endif
    /* the PICA renderer's context (pica_gl.c), sharing this one's textures and buffers: current on the GX worker */
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    pica_ctx = SDL_GL_CreateContext(win);
    if (!pica_ctx) fprintf(stderr, "video: no second OpenGL context for the 3D (%s): it is drawn on the CPU\n", SDL_GetError());
#ifdef __SWITCH__
    { extern void rf_nx_memory_line(const char *when); rf_nx_memory_line("the second OpenGL context"); }
#endif
    compile_ctx = pica_ctx ? SDL_GL_CreateContext(win) : NULL;   /* its vertex shaders' compiles, on a thread of their own */
#ifdef __SWITCH__
    for (int i = 0; i < MORE_COMPILES; i++) more_ctx[i] = compile_ctx ? SDL_GL_CreateContext(win) : NULL;
#endif
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    SDL_GL_MakeCurrent(win, ctx);
#ifdef __SWITCH__
    { extern void rf_nx_gl_share(int on); rf_nx_gl_share(0); }
    egl_display = eglGetCurrentDisplay();
#endif
    const char *missing = NULL;
    if (!rf_gl_load(&missing)) { snprintf(err, err_size, "OpenGL lacks %s", missing); return -1; }
#ifdef __SWITCH__
    { extern void rf_nx_memory_line(const char *when); rf_nx_memory_line("OpenGL's contexts made"); }
#endif
    fprintf(stderr, "video: OpenGL %s (%s, %s), GLSL %s\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER),
            (const char *)glGetString(GL_VENDOR), (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
#ifdef __SWITCH__
    if (pica_ctx) {   /* the contexts share their objects, or the game's picture would never be seen */
        GLuint t = 0; GLboolean (APIENTRY *is_texture)(GLuint) = (GLboolean (APIENTRY *)(GLuint))SDL_GL_GetProcAddress("glIsTexture");
        glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); glBindTexture(GL_TEXTURE_2D, 0); glFlush();
        eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, (EGLContext)pica_ctx);
        const int shared = is_texture && is_texture(t);
        SDL_GL_MakeCurrent(win, NULL); SDL_GL_MakeCurrent(win, ctx);
        glDeleteTextures(1, &t);
        fprintf(stderr, "video: OpenGL's contexts %s\n", shared ? "share their objects" : "do not share their objects: the 3D is drawn on the CPU");
        if (!shared) { SDL_GL_DeleteContext(pica_ctx); if (compile_ctx) SDL_GL_DeleteContext(compile_ctx); pica_ctx = compile_ctx = NULL; SDL_GL_MakeCurrent(win, ctx); }
    }
#endif
    if (rf_gl_version() < 33) { snprintf(err, err_size, "OpenGL %d.%d (3.3 is needed)", rf_gl_version() / 10, rf_gl_version() % 10); return -1; }
    if (getenv("PWR_GL_DEBUG")) {   /* the driver's errors and warnings in the log (a debug context: video.c) */
        typedef void (APIENTRY *Callback)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar *, const void *);
        void (APIENTRY *set)(Callback, const void *) = (void (APIENTRY *)(Callback, const void *))SDL_GL_GetProcAddress("glDebugMessageCallback");
        if (set) { glEnable(0x92E0 /* GL_DEBUG_OUTPUT */); glEnable(0x8242 /* GL_DEBUG_OUTPUT_SYNCHRONOUS */); set(gl_debug, NULL); }
    }
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);   /* the quads have no vertex attributes: gl_VertexID */
    glGenFramebuffers(1, &fbo_draw); glGenFramebuffers(1, &fbo_read);
    glGenBuffers(1, &ubo); glBindBuffer(GL_UNIFORM_BUFFER, ubo); glBufferData(GL_UNIFORM_BUFFER, UBO_SIZE, NULL, GL_STREAM_DRAW);
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align); if (ubo_align < 16) ubo_align = 16;
    const char *h330 = "#version 330 core";
    prog_present = program("present", h330, present_vert, present_frag);
    prog_rf = program("rf", h330, rf_vert, rf_frag);
    if (!prog_present || !prog_rf) { snprintf(err, err_size, "OpenGL shaders failed (see the log)"); return -1; }
    if (rf_gl_version() >= 40) {   /* FSR: textureGather, bitfieldExtract (4.00); packHalf2x16 (4.20) only in its unused half paths */
        const char *h400 = rf_gl_version() >= 42 || rf_gl_has("GL_ARB_shading_language_packing")
            ? "#version 400 core\n#extension GL_ARB_shading_language_packing : enable"
            : "#version 400 core\n#define packHalf2x16(v) 0u\n#define unpackHalf2x16(v) vec2(0.0)";
        prog_easu = program("fsr_easu", h400, present_vert, easu_frag);
        prog_rcas = program("fsr_rcas", h400, present_vert, rcas_frag);
    }
    if (!prog_easu || !prog_rcas) fprintf(stderr, "video: no FSR on this OpenGL: sharp bilinear instead\n");
    tex_size(&tex_top, TOP_W, SCR_H); tex_size(&tex_bot, BOT_W, SCR_H);
    GLenum e = glGetError();
    if (e) { snprintf(err, err_size, "OpenGL error %#x setting up", e); return -1; }
    rf_overlay_gl_init(); overlay_up = 1;
#ifdef __SWITCH__
    { extern void rf_nx_memory_line(const char *when); rf_nx_memory_line("OpenGL's presenter made"); }
#endif
    return 0;
}

#ifdef __SWITCH__
/* EGL lets a window's surface be current in one context at a time, and the presenter's holds it: the renderer's and the
   compiles' contexts are current without a surface (EGL_KHR_surfaceless_context, which Mesa has; they draw only into
   their own framebuffers). SDL 2's EGL contexts are EGLContexts. */
static int bind_surfaceless(SDL_GLContext c) {
    if (!c || !egl_display) return -1;
    RF_GL_HOLD();
    if (!eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, (EGLContext)c)) {
        fprintf(stderr, "video: an OpenGL context without a surface could not be made current (EGL error %#x)\n", eglGetError());
        return -1;
    }
    return 0;
}
int vgl_renderer_bind(void) { if (bind_surfaceless(pica_ctx)) return -1; pica_bound = 1; return 0; }
int vgl_compiler_bind(void) { if (bind_surfaceless(compile_ctx)) return -1; compile_bound = 1; return 0; }
int vgl_compiler_bind_more(int i) { return i < 0 || i >= MORE_COMPILES || !more_ctx[i] ? -1 : bind_surfaceless(more_ctx[i]); }
#else
/* pica_gl.c, on the GX worker: the renderer's context current there. 0 ok. */
int vgl_renderer_bind(void) { if (!pica_ctx || SDL_GL_MakeCurrent(win, pica_ctx)) return -1; pica_bound = 1; return 0; }
/* pica_gl.c's compile thread: the compiles' context current there. 0 ok. */
int vgl_compiler_bind(void) { if (!compile_ctx || SDL_GL_MakeCurrent(win, compile_ctx)) return -1; compile_bound = 1; return 0; }
#endif

void vgl_swap_interval(int interval) {
#ifdef __SWITCH__
    RF_GL_HOLD();
#endif
    if (ctx && SDL_GL_SetSwapInterval(interval) && interval) fprintf(stderr, "video: OpenGL swap interval %d: %s\n", interval, SDL_GetError());
}

void pica_gl_gpu_mark(const char *what);   /* pica_gl.c: PWR_GL_GPU_MAP */
/* On the Switch the picture's calls under OpenGL's lock in stretches, not one by one: at each the lock went over to the GX
   thread and back, each waking the other, 3.5% of that thread (2026-12-22). (After pica_gl.c's scan-out lock, never before.) */
#ifdef __SWITCH__
#define GL_STRETCH(name) const int name = rf_gl_lock()
#define GL_STRETCH_END(name) rf_gl_unlock(&name)
#else
#define GL_STRETCH(name) ((void)0)
#define GL_STRETCH_END(name) ((void)0)
#endif
/* PWR_GL_SHOT_MENU=1 (tests on a PC): the menu and counters drawn into a texture PWR_GL_SHOT reads, over the game's picture
   (a window nobody sees reads back black) */
static GLuint shot_menu_fb(int w, int h, GLuint picture) {
    static int on = -1; static GLuint fb, tex, from; static int tw, th;
    if (on < 0) on = getenv("PWR_GL_SHOT_MENU") != NULL;
    if (!on) return 0;
    if (!fb) { glGenFramebuffers(1, &fb); glGenFramebuffers(1, &from); glGenTextures(1, &tex); }
    if (tw != w || th != h) {
        glBindTexture(GL_TEXTURE_2D, tex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); tw = w; th = h;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fb); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    if (picture) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, from); glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, picture, 0);
        glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fb); glViewport(0, 0, w, h);
    return fb;
}
void vgl_frame(const VglFrame *f) {
    const float W = (float)f->w, H = (float)f->h;
    if (f->w < 1 || f->h < 1) return;
    GL_STRETCH(start);
    glBindVertexArray(vao);
    glBindBuffer(GL_UNIFORM_BUFFER, ubo);
    glBufferData(GL_UNIFORM_BUFFER, UBO_SIZE, NULL, GL_STREAM_DRAW); ubo_off = 0;   /* last frame's slices stay its own */
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (f->toast) { tex_size(&tex_toast, f->toast_w, f->toast_h); tex_upload(&tex_toast, f->toast); }
    const Tex *st = &tex_top, *sb = &tex_bot;
    glDisable(GL_BLEND);
    pica_gl_gpu_mark("presenter: screens turned");
    int drawn = 0;   /* (Switch) the screens are in the window already */
#ifdef __SWITCH__
    const int direct = direct_on(f), quads = f->mf && f->mf->count;
#else
    const int direct = 0;
#endif
    GL_STRETCH_END(start);
#ifdef __SWITCH__
    if (direct && !quads && !rf_fxaa() && f->filter != 4) {
        Tex rt0 = { 0 }, rb0 = { 0 };
        pica_gl_scan_lock(1);
        GL_STRETCH(both);
        if (raw_screen(f->scan_top, TOP_W, &rt0) && (!f->rb.on || raw_screen(f->scan_bottom, BOT_W, &rb0))) {
            const int m = f->filter == 0 ? 0 : f->filter == 2 ? 2 : 1;
            float g[4]; const int grade = rf_grade(g);
            pica_gl_gpu_mark("presenter: picture");
            glBindFramebuffer(GL_FRAMEBUFFER, 0); glViewport(0, 0, f->w, f->h);
            clip_from(0x8CA2 /* GL_UPPER_LEFT */, 0x935E /* GL_NEGATIVE_ONE_TO_ONE */);
            glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
            glBindSampler(0, smp_linear);
            quad_rot(prog_present, &rt0, f->rt, W, H, m, 0, grade ? g : NULL, 1, grade);
            quad_rot(prog_present, &rb0, f->rb, W, H, m, 0, grade ? g : NULL, 1, grade);
            glBindSampler(0, 0);
            pica_gl_scan_shown(glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)); glFlush();
            drawn = 1;
        }
        GL_STRETCH_END(both);
        pica_gl_scan_lock(0);
    }
#endif
    if (!drawn) {   /* the screens at the internal resolution where the renderer made them; its next copies wait for this frame's use */
        pica_gl_scan_lock(1);
        GL_STRETCH(turn);
        const Tex *ht = hi_screen(0, f->scan_top, TOP_W), *hb = hi_screen(1, f->scan_bottom, BOT_W);
        GL_STRETCH_END(turn);
        /* the decoded screens only where there is no such copy: uploading both for every picture held OpenGL's lock 4% of the
           time on a Switch, the GX thread waiting for it (2026-12-22) */
        if (!ht) { if (f->decode_top) f->decode_top(); tex_upload(&tex_top, f->top); }
        if (!hb) tex_upload(&tex_bot, f->bottom);
        if (ht || hb) { pica_gl_scan_shown(glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)); glFlush(); }
        pica_gl_scan_lock(0);
        if (ht) st = ht;
        if (hb) sb = hb;
    }
    const Tex *sbeams = f->mf && f->mf->count ? beam_slots(sb) : sb;   /* R held: the beam slots before it */
    const Tex *smenu = f->mf && f->mf->count ? menu_panel(sb) : sb;    /* the menu as last seen */
    const Tex *satlas[RF_ATLAS_COUNT];   /* the game's atlases (its sprites and fonts) */
    for (int a = 0; a < RF_ATLAS_COUNT; a++) satlas[a] = f->mf && f->mf->count ? hud_atlas_tex(a) : NULL;
    VidRect rt = f->rt, rb = f->rb;
    /* the screens' passes: alpha comes from the source (the screens write 1), color blends by it, as video.c's pipelines */
    GL_STRETCH(picture);
    glDisable(GL_BLEND);
    if (!drawn) {
    const int fsr = f->filter == 3 && prog_easu && prog_rcas;
    if (fsr) { fsr_upscale(0, st, &rt); fsr_upscale(1, sb, &rb); }
    pica_gl_gpu_mark("presenter: picture");
#ifdef __SWITCH__
    if (direct) { glBindFramebuffer(GL_FRAMEBUFFER, 0); glViewport(0, 0, f->w, f->h); clip_from(0x8CA2 /* GL_UPPER_LEFT */, 0x935E /* GL_NEGATIVE_ONE_TO_ONE */); }
    else
#endif
    { tex_size(&target, f->w, f->h); draw_into(&target); }
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND); glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    if (fsr) {
        float et[4] = { f->sharpness, 0, rt.x, rt.y }, eb[4] = { f->sharpness, 0, rb.x, rb.y };
        quad(prog_rcas, &fsr_tmp[0], rt, W, H, 0, 0, et);
        quad(prog_rcas, &fsr_tmp[1], rb, W, H, 0, 0, eb);
    } else {
        const int m = f->filter == 0 ? 0 : f->filter == 2 || f->filter == 3 ? 2 : f->filter == 4 ? 4 : 1;
        /* a screen decoded on the CPU (no internal-resolution copy: hi_screen) gets FXAA and the colors here */
        float g[4]; const int grade = rf_grade(g), fx = rf_fxaa();
        quad_rot(prog_present, st, rt, W, H, st == &tex_top && fx ? 4 : m, 0, g, 0, grade && st == &tex_top);
        quad_rot(prog_present, sb, rb, W, H, sb == &tex_bot && fx ? 4 : m, 0, g, 0, grade && sb == &tex_bot);
    }
    }
    glEnable(GL_BLEND); glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    if (f->mf && f->mf->count) {
        pica_gl_gpu_mark("presenter: HUD");
        glUseProgram(prog_rf);
        for (int i = 0; i < f->mf->count; i++) {
            const int source = f->mf->quads[i].source;
            const int a = f->mf->quads[i].atlas;
            const Tex *atlas = source == 3 && a >= 0 && a < RF_ATLAS_COUNT ? satlas[a] : NULL;
            if (source == 3 && !atlas) continue;
            rf_quad(&f->mf->quads[i], source == 1 ? sbeams : source == 2 ? smenu : source == 3 ? atlas : sb, W, H);
        }
    }
    if (f->toast_show && tex_toast.id)   /* the layout label, top center (pixel for pixel) */
        quad(prog_present, &tex_toast, (VidRect){ floorf((W - (float)tex_toast.w) / 2), 12, (float)tex_toast.w, (float)tex_toast.h, 1 }, W, H, 0, 1, NULL);
    pica_gl_gpu_mark("presenter: into the window");
    /* into the window, turned over; then the settings, the FPS counter and the hints, on the window */
    glDisable(GL_BLEND);
#ifdef __SWITCH__
    if (direct) clip_from(0x8CA1 /* GL_LOWER_LEFT */, 0x935E /* GL_NEGATIVE_ONE_TO_ONE */);   /* (drawn there; the overlay goes by OpenGL's own) */
#endif
    if (!direct) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_draw);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, f->w, f->h, 0, f->h, f->w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, f->w, f->h);
    pica_gl_gpu_mark("presenter: overlay");
    GL_STRETCH_END(picture);
    const GLuint test_fb = shot_menu_fb(f->w, f->h, target.id);   /* (0 but in a test) */
    rf_overlay_gl_draw((uint32_t)f->w, (uint32_t)f->h);
    pica_gl_gpu_mark("-");
    {   /* PWR_GL_SHOT=<s>,<s>,...: the window's picture at those seconds from the first frame, as user/gl-shot-<s>.ppm (tests) */
        static const char *at; static int state = -1; static Uint64 t0;
        if (state < 0) { at = getenv("PWR_GL_SHOT"); state = at && *at; t0 = SDL_GetPerformanceCounter(); }
        if (state && at && (double)(SDL_GetPerformanceCounter() - t0) / (double)SDL_GetPerformanceFrequency() >= atof(at)) {
            uint8_t *px = malloc((size_t)f->w * (size_t)f->h * 4);
            char name[64]; snprintf(name, sizeof name, "user/gl-shot-%.*s.ppm", (int)strcspn(at, ","), at);   /* (20,20.01,20.02: frames in a row) */
            if (px) {
                glPixelStorei(GL_PACK_ALIGNMENT, 4); glReadBuffer(test_fb ? GL_COLOR_ATTACHMENT0 : GL_BACK);
                if (!test_fb && target.id && !rf_overlay_launcher_mode() && getenv("PWR_GL_SHOT_TARGET")) {   /* before the menu and counters: a window nobody sees reads back black (tests on a PC) */
                    glBindFramebuffer(GL_FRAMEBUFFER, fbo_read);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.id, 0);
                    glReadBuffer(GL_COLOR_ATTACHMENT0);
                }
                glReadPixels(0, 0, f->w, f->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
                FILE *o = fopen(name, "wb");
                if (o) {
                    fprintf(o, "P6\n%d %d\n255\n", f->w, f->h);
                    for (int y = f->h - 1; y >= 0; y--) {
                        uint8_t *row = px + (size_t)y * (size_t)f->w * 4;
                        for (int x = 0; x < f->w; x++) { row[3 * x] = row[4 * x]; row[3 * x + 1] = row[4 * x + 1]; row[3 * x + 2] = row[4 * x + 2]; }
                        fwrite(row, 3, (size_t)f->w, o);
                    }
                    fclose(o);
                    fprintf(stderr, "video: PWR_GL_SHOT: %s\n", name);
                }
                const Tex *const of[] = { st, sb, &target };
                for (int i = 0; i < 3; i++) if (of[i]->id && of[i]->w * of[i]->h <= f->w * f->h) {   /* what each step holds: its average color */
                    glBindFramebuffer(GL_FRAMEBUFFER, fbo_read);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, of[i]->id, 0);
                    glReadBuffer(GL_COLOR_ATTACHMENT0);
                    glReadPixels(0, 0, of[i]->w, of[i]->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
                    unsigned long long sum[4] = { 0 }; const size_t n = (size_t)of[i]->w * (size_t)of[i]->h;
                    for (size_t k = 0; k < 4 * n; k++) sum[k & 3] += px[k];
                    fprintf(stderr, "video: PWR_GL_SHOT: %s %dx%d average %llu %llu %llu %llu (scan-out %08x, %s)\n", i == 0 ? "the top screen" : i == 1 ? "the touch screen" : "the window's",
                            of[i]->w, of[i]->h, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, i == 1 ? f->scan_bottom : f->scan_top,
                            of[i] == &tex_top || of[i] == &tex_bot ? "from the CPU's copy" : "the renderer's");
                    glBindFramebuffer(GL_FRAMEBUFFER, 0);
                }
                { GLenum e; while ((e = glGetError())) fprintf(stderr, "video: PWR_GL_SHOT: OpenGL error %#x\n", e); }
                free(px);
            }
            at = strchr(at, ','); if (at) at++;
        }
    }
    {
#ifdef __SWITCH__
        RF_GL_HOLD();
#endif
        if (test_fb) glBindFramebuffer(GL_FRAMEBUFFER, 0);
        SDL_GL_SwapWindow(win);
    }
}

void vgl_shutdown(void) {
    if (!ctx) return;
#ifdef __SWITCH__
    RF_GL_HOLD();
#endif
    if (overlay_up) rf_overlay_shutdown();
    overlay_up = 0;
    if (pica_ctx && !pica_bound) SDL_GL_DeleteContext(pica_ctx);   /* (once bound, it stays: the GX worker may still use it) */
    if (compile_ctx && !compile_bound) SDL_GL_DeleteContext(compile_ctx);
    pica_ctx = compile_ctx = NULL;
    SDL_GL_DeleteContext(ctx); ctx = NULL;
#ifdef __SWITCH__
    /* the launcher's window closed, and the game opens its own in this same program (main.c): nothing of the last
       contexts' is kept */
    direct_state = -1; smp_linear = 0;
    vao = ubo = fbo_draw = fbo_read = prog_present = prog_rf = prog_easu = prog_rcas = 0;
    Tex *const all[] = { &tex_top, &tex_bot, &tex_toast, &target, &fsr_tmp[0], &fsr_tmp[1], &hi_scr[0], &hi_scr[1] };
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) *all[i] = (Tex){ 0 };
    memset(hud_atlas, 0, sizeof hud_atlas); memset(hud_atlas_ver, 0, sizeof hud_atlas_ver);
    ubo_align = 256; ubo_off = 0; pica_bound = compile_bound = 0; egl_display = NULL; win = NULL;
#endif
}
