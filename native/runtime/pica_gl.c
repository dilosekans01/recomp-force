/* OpenGL PICA200 renderer: pica_vk.c's work on OpenGL 3.3 (with the OpenGL presenter, video_gl.c: --renderer=opengl, or
 * auto where Vulkan has no 1.3 device), for graphics without Vulkan. pica_vk.c's design, in OpenGL's terms:
 *   - Vertex shaders run on the GPU as in pica_vk.c: pica_vsgen.c's translation of the game's program (as GLSL 3.30,
 *     pica_vsgen_glsl) once it has compiled, the interpreter (shaders/pica_vs.vert) until then. The game's vertex bytes
 *     (each loader's range) or the CPU's vec4 attributes are a texture buffer here (storage buffers are OpenGL 4.3), as
 *     is the program. PWR_GL_CPU_VS=1 shades on the CPU (pica_sw.c's worker pool, pica_vk.c's PWR_VK_CPU_VS=1) with
 *     shaders/pica.vert.
 *   - shaders/pica.frag is the Vulkan renderer's, compiled as GLSL 3.30 (its Vulkan-only lines are under #ifdef VULKAN):
 *     specialized for each draw's configuration (pica_vk.c's specialization constants, as GLSL constants) or generic
 *     (SC_ON 0, reading it from the uniforms: PWR_VK_NOSPEC=1 keeps to that one). Programs are compiled and linked on a
 *     thread of their own (programs, below) and kept with their binaries for the next start (pwr_gl_programs.bin).
 *   - Draws run as they come: OpenGL has no render passes, so there is nothing to gain from Vulkan's deferred replay
 *     grouped by target, and uploads simply come before the draws that follow them. A draw's data goes up in one piece
 *     (dbuf); textures, samplers and framebuffers are bound only when they change.
 *   - Render targets are textures at the internal resolution, uploaded from guest memory when its bytes changed (64-bit
 *     hash) or cleared for a MemoryFill over them. Every color target drawn in a command list is read back at its end
 *     (filtered to 1x) into a pixel buffer of its own, without waiting; its bytes reach guest memory when something
 *     reads them (a GX command, a texture over them, the VBlank once its fence has signaled, a save state), as
 *     pica_vk.c's downloads do. Landing one is a fence wait and a buffer map: any thread with a context sharing this
 *     one's can do it (the main thread has the presenter's: the VBlank and save states call from there, with the GX
 *     worker idle).
 *   - The GX copies of render targets run on the GPU (pica_vk.c's): the TextureCopy of a target and the bloom chain's
 *     halvings make textures at the internal resolution that draws sample in place of the copied bytes (aliases), whose
 *     own bytes are read back the same way and land only when something reads them; each DisplayTransfer of a screen
 *     makes a texture the presenter shows (scan-out), the bottom screen's also read back at 1x for Samus Returns'
 *     compositor. PWR_VK_NO_GPUCOPY=1 leaves the aliases out (the CPU copies then).
 *   - Textures are decoded on the CPU (pica_decode_level), cached by address, size, format and levels and checked against
 *     guest memory once per command list; texture packs' replacements are uploaded here, mipmapped by the driver.
 *   - Each command list's GPU time is measured (timer queries) for main.c's 2 s load line, as pica_vk.c's timestamps.
 * Its context shares the presenter's and is current on the GX worker: gsp.c runs every GX command there when presenting
 * with OpenGL (no small commands on the game's threads). The scan-out textures go between the two contexts under
 * scan_lock, each copy and each frame of the presenter's use followed by a fence the other side waits for.
 * Coordinates: OpenGL's window and texture rows run from row 0 as Vulkan's do, so targets, uploads and downloads are laid
 * out as pica_vk.c's; only the facing of triangles reads the other way round (glFrontFace(GL_CW) for Vulkan's
 * counter-clockwise), and the depth range is Vulkan's through glClipControl, else pica.vert's CLIP_Z. */
#ifdef __SWITCH__
#include <stdarg.h>
#include <EGL/egl.h>
#endif
#include "pica_gl.h"
#include "gl_load.h"
#include "rf/rf.h"
#include "runtime.h"
#include <SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define R(i) pica_regs[i]
/* pica_vk.c's counters, which main.c prints every 2 s */
extern unsigned long long g_vk_draws, g_vk_batches, g_vk_uploads, g_vk_tex_uploads, g_vk_passes, g_vk_verts, g_vk_idx, g_vk_gpu_us;
int vgl_renderer_bind(void);   /* video_gl.c: this renderer's context current on the calling thread */
int vgl_compiler_bind(void);   /* video_gl.c: the program compiles' context current on the calling thread */
uint64_t pica_vsgen_key(void);   /* pica_vsgen.c */
int pica_vsgen_glsl(const char *clip_z, const char **text, size_t *len);
const char *pica_vsgen_build(void);
extern unsigned g_vsgen_compiled, g_vsgen_failed;
int rt_replace_file(const char *tmp, const char *dst);

static const char pica_vert[] =
#include "pica.vert.glsl.inc"
;
static const char pica_frag[] =
#include "pica.frag.glsl.inc"
;
static const char pica_vs_vert[] =
#include "pica_vs.vert.glsl.inc"
;

static int state = -1;   /* -1 not started, 0 off, 1 on */
static pthread_t owner;  /* the thread its context is current on (the GX worker) */
static int q_res = 1, q_aniso = 1, cur_scale = 1;
static float max_aniso = 1;
static volatile int reset_pending;   /* a save state was loaded (another thread): done at the next call on the GX worker */
static int gpu_vs;       /* vertex shaders on the GPU */
static int spec_on;      /* specialized fragment shaders */
static int preload_on = 1;   /* pwr_gl_programs.bin read at the start and written (--preload-shaders=off: neither) */
static const char *clip_z;   /* CLIP_Z(z, w)'s body in the vertex shaders: Vulkan's depth range or OpenGL's */
static GLuint vs_cpu_sh, vs_int_sh, fs_gen_sh[2];   /* pica.vert, pica_vs.vert, generic pica.frag (and without its depth write) */
static GLuint prog_cpu[2], prog_interp[2];   /* with pica.vert, with the interpreter: the generic fragment shader */
static GLuint vao, vao_gpu, white, fbo_a, fbo_b, lut_buf, lut_tex, prog_buf, prog_tex, attr_f32_tex, attr_u32_tex;
static uint32_t prog_version = UINT32_MAX, lut_version = UINT32_MAX;
static GLint ubo_align = 256;
static uint32_t batch_no = 1, list_no = 1, use_seq;
static int batch_open;   /* draws made since the last read-backs (pica_gl_flush) */
static int st_valid;     /* the draws' fixed-function state (last, below) is what OpenGL has (cleared when unknown) */
/* program binaries (OpenGL 4.1 or ARB_get_program_binary) */
static void (APIENTRY *get_program_binary)(GLuint, GLsizei, GLsizei *, GLenum *, void *);
static void (APIENTRY *program_binary)(GLuint, GLenum, const void *, GLsizei);
static void (APIENTRY *program_parameteri)(GLuint, GLenum, GLint);

/* PWR_GL_PROF=1: where the GX thread's time goes in this renderer, every 2 s */
static double prof_ms[7]; static unsigned prof_n[7]; static int prof_on = -1;
static const char *const prof_names[7] = { "target uploads", "write-backs", "textures", "uploads", "state+draw", "draws", "flushes" };
static double prof_now(void) { return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency(); }
#define PROF(i, stmt) do { if (prof_on) { double t0_ = prof_now(); stmt; prof_ms[i] += prof_now() - t0_; prof_n[i]++; } else { stmt; } } while (0)
static void prof_report(void) {
    static double last;
    const double now = prof_now();
    if (!last) last = now;
    if (now - last < 2000.0) return;
    char line[512]; int n = snprintf(line, sizeof line, "pica_gl: in %.0f ms:", now - last);
    for (int i = 0; i < 7; i++) n += snprintf(line + n, sizeof line - (size_t)n, " %s %.1f ms (%u)", prof_names[i], prof_ms[i], prof_n[i]);
    fprintf(stderr, "%s\n", line);
    memset(prof_ms, 0, sizeof prof_ms); memset(prof_n, 0, sizeof prof_n); last = now;
}

static atomic_int nlinked;   /* programs made (the stats line's "pipelines") */
int pica_gl_on(void) { return state == 1; }
int pica_gl_programs(void) { return state == 1 ? 4 + atomic_load(&nlinked) : 0; }
int pica_gl_gpu_vs(void) { return state == 1 && gpu_vs; }
void pica_gl_quality(int resolution, int aniso) { q_res = resolution < 1 ? 1 : resolution > 10 ? 10 : resolution; q_aniso = aniso < 1 ? 1 : aniso; }
void pica_gl_preload(int on) { preload_on = on; }

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
/* the processor's CRC instructions, four lanes (a Cortex-A57 did the multiplies below at under 3 bytes a cycle: 7% of a
   Switch's GX thread) */
static uint64_t hash_bytes(const uint8_t *p, uint32_t size) {
    uint32_t h[4] = { 0x9E3779B9u ^ size, 0xC2B2AE3Du, 0x165667B1u, 0x27D4EB2Fu };
    uint32_t i = 0;
    for (; i + 32 <= size; i += 32)
        for (int l = 0; l < 4; l++) { uint64_t v; memcpy(&v, p + i + 8 * l, 8); h[l] = __crc32cd(h[l], v); }
    for (; i < size; i++) h[i & 3] = __crc32cb(h[i & 3], p[i]);
    return ((uint64_t)(h[0] ^ h[2] * 0x9E3779B1u) << 32 | (h[1] ^ h[3] * 0x85EBCA77u)) ^ (uint64_t)size;
}
#else
static uint64_t hash_bytes(const uint8_t *p, uint32_t size) {   /* pica_vk.c hash_bytes */
    uint64_t h[4] = { 0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull };
    uint32_t i = 0;
    for (; i + 32 <= size; i += 32)
        for (int l = 0; l < 4; l++) { uint64_t v; memcpy(&v, p + i + 8 * l, 8); h[l] = (h[l] ^ v) * 0x100000001B3ull; h[l] ^= h[l] >> 29; }
    uint64_t r = h[0] ^ (h[1] * 0x9E3779B97F4A7C15ull) ^ (h[2] * 0xC2B2AE3D27D4EB4Full) ^ (h[3] * 0x165667B19E3779F9ull);
    for (; i < size; i++) r = (r ^ p[i]) * 0x100000001B3ull;
    return r;
}
#endif
static uint64_t hash_mem(uint32_t addr, uint32_t size) { return hash_bytes(g_mem + addr, size); }

/* (#37, as pica_vk.c) A target, texture or copy is hashed again only when a tracked write (runtime.c rt_mem_written: the
   game's data-cache flushes, GX commands, file reads, this file's write-backs) reached one of its pages since its hash:
   before, each was hashed again in every command list that used it (about 15 a frame), 11% of the Switch's GX thread in
   play (2026-12-21). The generation is taken before the bytes are hashed, so a write racing the hash is seen next time;
   every write of guest memory here is noted (rt_mem_written) before the hash that follows it. PWR_GL_HASH_CHECK=1 (a
   test): hashed anyway, and a change the tracking did not see is logged and taken. */
static int gl_hash_check(void) { static int on = -1; if (on < 0) on = getenv("PWR_GL_HASH_CHECK") != NULL; return on; }
static uint64_t hash_at(uint32_t addr, uint32_t size, uint32_t *gen) { *gen = rt_mem_gen(); return hash_mem(addr, size); }
/* the guest bytes still hash to `hash` (*gen: when that was so; it moves on when they still do) */
static int bytes_same(uint32_t addr, uint32_t size, uint64_t hash, uint32_t *gen, const char *what) {
    const uint32_t g = rt_mem_gen();
    if (*gen && !rt_mem_written_since(addr, addr + size, *gen)) {
        if (gl_hash_check() && hash_mem(addr, size) != hash) {
            static int told; if (told++ < 50) fprintf(stderr, "pica_gl: hash check: the %s at %08x (%u bytes) changed without a write the tracking saw\n", what, addr, size);
            return 0;
        }
        *gen = g; return 1;
    }
    if (hash_mem(addr, size) != hash) return 0;
    *gen = g; return 1;
}
static uint64_t mix64(uint64_t h, uint64_t v) { h ^= v; h *= 0x100000001B3ull; h ^= h >> 31; return h; }

/* the CPU's own memory for uploads and downloads, grown as needed */
static void *scratch(size_t n) {
    static void *p; static size_t cap;
    if (n > cap) { free(p); cap = n + (n >> 2); p = malloc(cap); if (!p) cap = 0; }
    return p;
}

/* ---------------- bindings ----------------
   Texture units: 0-2 the draw's textures (with samplers), 3 the LUTs, 4 the vertex shader program, 5 and 6 the
   attributes (as vec4s and as words), 7 uploads. Only changes reach OpenGL. */
static int active_unit = -1; static GLuint unit_tex[3], unit_smp[3], bound_vao, bound_fbo;
static void activate(int u) { if (active_unit != u) { glActiveTexture(GL_TEXTURE0 + (GLenum)u); active_unit = u; } }
static void bind_scratch(GLuint t) { activate(7); glBindTexture(GL_TEXTURE_2D, t); }
static void bind_vao(GLuint v) { if (bound_vao != v) { glBindVertexArray(v); bound_vao = v; } }

/* A draw's data in one streamed buffer (its uniform blocks, attributes or vertices, indices), in its next free part. It
   stays bound to GL_COPY_WRITE_BUFFER, both vertex arrays take their indices (and the CPU-shaded vertices) from it, and
   the attributes' texture buffers are views of it. With OpenGL 4.4 (or ARB_buffer_storage) it is mapped for good and
   written in place, as a ring of DSEG segments: a fence when the draws leave one, waited for before they come back to it
   (a draw's data never spans two). Otherwise each draw's part is mapped without the driver's synchronization (the part
   is new to the GPU), and the storage replaced once full (orphaned: draws still reading the old one keep it). Either
   way the driver neither copies the data nor checks the GPU's use of the buffer per draw. */
#ifdef __SWITCH__
static GLuint dbuf; static GLsizeiptr dsize = 16 << 20, dused; static unsigned dgen;   /* (the Switch: the program's own memory) */
#else
static GLuint dbuf; static GLsizeiptr dsize = 64 << 20, dused; static unsigned dgen;
#endif
static uint8_t *dmap;   /* the mapping for good, or NULL */
#define DSEG 4
static GLsync dseg_fence[DSEG]; static int dseg;
static void dbuf_orphan(void) {
    glBufferData(GL_COPY_WRITE_BUFFER, dsize, NULL, GL_STREAM_DRAW); dused = 0; dgen++;
    activate(5); glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, dbuf);   /* (the views take the new storage) */
    activate(6); glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, dbuf);
}
static GLsizeiptr dbuf_most(void) { return dmap ? dsize / DSEG : dsize; }   /* one draw's data at most */
/* n bytes from dused on (n <= dbuf_most()) */
static void dbuf_room(GLsizeiptr n) {
    if (!dmap) { if (dused + n > dsize) dbuf_orphan(); return; }
    const GLsizeiptr seg = dsize / DSEG;
    if (dused + n <= (GLsizeiptr)(dseg + 1) * seg) return;
    if (dseg_fence[dseg]) glDeleteSync(dseg_fence[dseg]);
    dseg_fence[dseg] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    dseg = (dseg + 1) % DSEG; dused = (GLsizeiptr)dseg * seg; dgen++;
    if (dseg_fence[dseg]) {   /* the draws that read it last time round */
        glClientWaitSync(dseg_fence[dseg], GL_SYNC_FLUSH_COMMANDS_BIT, 5000000000ull);
        glDeleteSync(dseg_fence[dseg]); dseg_fence[dseg] = NULL;
    }
}
static GLintptr align_up(GLintptr v, GLintptr a) { return (v + a - 1) / a * a; }

/* ---------------- textures and framebuffers ---------------- */
static GLuint tex_new(uint32_t w, uint32_t h, int depth, int levels) {
    GLuint t; glGenTextures(1, &t);
    bind_scratch(t);
    for (int l = 0; l < levels; l++) {
        GLsizei lw = (GLsizei)(w >> l ? w >> l : 1), lh = (GLsizei)(h >> l ? h >> l : 1);
        if (depth) glTexImage2D(GL_TEXTURE_2D, l, GL_DEPTH32F_STENCIL8, lw, lh, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, NULL);
        else glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return t;
}

/* framebuffers by (color, depth) texture pair, kept: render targets' pairs, and one color texture each for copies and
   read-backs (attaching textures each time costs a validation) */
typedef struct { GLuint fbo, c, d; uint32_t used; } Fbo;
#define MAX_FBO 96
static Fbo fbos[MAX_FBO]; static uint32_t fbo_clock;
static GLuint fbo_for(GLuint c, GLuint d) {
    Fbo *f = NULL;
    for (int i = 0; i < MAX_FBO; i++) if (fbos[i].fbo && fbos[i].c == c && fbos[i].d == d) { fbos[i].used = ++fbo_clock; return fbos[i].fbo; }
    for (int i = 0; i < MAX_FBO && !f; i++) if (!fbos[i].fbo) f = &fbos[i];
    if (!f) { f = &fbos[0]; for (int i = 1; i < MAX_FBO; i++) if (fbos[i].used < f->used) f = &fbos[i]; }
    if (!f->fbo) glGenFramebuffers(1, &f->fbo);
    f->c = c; f->d = d; f->used = ++fbo_clock;
    glBindFramebuffer(GL_FRAMEBUFFER, f->fbo); bound_fbo = f->fbo;
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, d, 0);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "pica_gl: framebuffer incomplete (%#x)\n", st);
    return f->fbo;
}
static void fbos_forget(GLuint tex) {   /* a texture is going away: the framebuffers holding it too */
    for (int i = 0; i < MAX_FBO; i++)
        if (fbos[i].fbo && (fbos[i].c == tex || fbos[i].d == tex)) {
            if (bound_fbo == fbos[i].fbo) { glBindFramebuffer(GL_FRAMEBUFFER, 0); bound_fbo = 0; }
            glDeleteFramebuffers(1, &fbos[i].fbo); memset(&fbos[i], 0, sizeof fbos[i]);
        }
}
static void tex_delete(GLuint *t) {
    if (!*t) return;
    fbos_forget(*t);
    for (int u = 0; u < 3; u++) if (unit_tex[u] == *t) unit_tex[u] = 0;   /* (OpenGL unbinds it from this context's units) */
    glDeleteTextures(1, t); *t = 0;
}
/* fbo_a (read) and fbo_b (draw) for depth/stencil copies and clears */
static void attach_depth(GLenum target, GLuint fbo, GLuint tex) {
    glBindFramebuffer(target, fbo);
    glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glFramebufferTexture2D(target, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, tex, 0);
    if (target == GL_READ_FRAMEBUFFER) glReadBuffer(GL_NONE); else glDrawBuffer(GL_NONE);
    bound_fbo = (GLuint)-1;
}

/* a draw's fixed-function state, set where it differs from the last draw's (copies and clears change some of it too) */
typedef struct {
    GLuint fbo, prog; GLint vp[4], sc[4];
    uint8_t blend, cmask, dt, dw, ste, cull; GLenum sfac[2], dfac[2], eq[2], dfn, sfn, sop[3]; GLint sref; GLuint scmask, swmask; float bc[4];
} DrawSetup;
static DrawSetup last;
static int scissor_on;
/* copies: no scissor, every color channel written */
static void copy_state(void) {
    if (scissor_on) { glDisable(GL_SCISSOR_TEST); scissor_on = 0; }
    if (!st_valid || last.cmask != 15) { glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); last.cmask = 15; }
}
/* clears and depth copies: every channel, depth and stencil bit written too */
static void clear_state(void) {
    copy_state();
    glDepthMask(GL_TRUE); glStencilMask(0xFF); last.dw = 1; last.swmask = 0xFF;
}
/* a GL function called by its own pointer: under OpenGL's lock where there is one (the Switch) */
#ifndef PICA_GL_HOLD
#ifdef __SWITCH__
#define PICA_GL_HOLD() RF_GL_HOLD()
#else
#define PICA_GL_HOLD() ((void)0)
#endif
#endif
/* PWR_GL_GPU_MAP=1 (a test): what the GPU's time goes to, every 10 s, in ms a game frame. gpu_mark(what): from here on in the
   GPU's work is <what> (a timestamp); both contexts' marks are in one line of GPU commands (nouveau), so sorted by time each
   stretch belongs to the mark before it. "-": nothing (what follows is waiting, or not marked) */
#define GMAP_RING 8192
#define GMAP_MOST (1u << 19)
#ifdef __SWITCH__
#define GPU_NS(t) ((t) * 625 / 384)   /* nouveau hands out the Tegra X1's timestamps as they are: ticks of 614.4 MHz, not ns (libnx's dkTimestampToNs) */
#else
#define GPU_NS(t) (t)
#endif
static int gmap_level(void) { static int l = -1; if (l < 0) { const char *e = getenv("PWR_GL_GPU_MAP"); l = e ? atoi(e) : 0; } return l; }   /* 2: by draw state and copy size */
static const char *gmap_name(const char *fmt, ...) {   /* (kept for good, the same text once) */
    static char *names[512]; static int n; char s[96];
    va_list ap; va_start(ap, fmt); vsnprintf(s, sizeof s, fmt, ap); va_end(ap);
    for (int i = 0; i < n; i++) if (!strcmp(names[i], s)) return names[i];
    return n < 512 && (names[n] = strdup(s)) ? names[n++] : "more";
}
typedef struct { uint64_t t; const char *what; } GMark;
static GMark *gmarks; static unsigned gmarks_n; static pthread_mutex_t gmap_lock = PTHREAD_MUTEX_INITIALIZER;
static int gmark_cmp(const void *a, const void *b) { const uint64_t x = ((const GMark *)a)->t, y = ((const GMark *)b)->t; return x < y ? -1 : x > y; }
static void gmap_report(double secs) {   /* under gmap_lock */
    extern unsigned g_gsp_top_swaps; static unsigned last; const unsigned frames = g_gsp_top_swaps - last ? g_gsp_top_swaps - last : 1; last = g_gsp_top_swaps;
    qsort(gmarks, gmarks_n, sizeof *gmarks, gmark_cmp);
    static struct { const char *what; double ns; unsigned n; } sum[512]; int k = 0;
    for (unsigned i = 0; i + 1 < gmarks_n; i++) {
        int j = 0; while (j < k && strcmp(sum[j].what, gmarks[i].what)) j++;
        if (j == k) { if (k == 512) continue; sum[k].what = gmarks[i].what; sum[k].ns = 0; sum[k++].n = 0; }
        sum[j].ns += (double)GPU_NS(gmarks[i + 1].t - gmarks[i].t); sum[j].n++;
    }
    double all = 0; for (int j = 0; j < k; j++) if (strcmp(sum[j].what, "-")) all += sum[j].ns;
    fprintf(stderr, "gpu map: %.2f ms a frame in all, %.1f s from the first mark to the last\n", all / 1e6 / frames, gmarks_n ? GPU_NS(gmarks[gmarks_n - 1].t - gmarks[0].t) / 1e9 : 0.0);
    char line[6000]; size_t at = 0;
    while (at + 100 < sizeof line) {
        int b = -1; for (int j = 0; j < k; j++) if (sum[j].what && (b < 0 || sum[j].ns > sum[b].ns)) b = j;
        if (b < 0) break;
        at += (size_t)snprintf(line + at, sizeof line - at, "%s%s %.2f (%.1f)", at ? ", " : "", sum[b].what, sum[b].ns / 1e6 / frames, (double)sum[b].n / frames);
        sum[b].what = NULL;
    }
    fprintf(stderr, "gpu map: %u frames in %.1f s, ms a frame (times a frame): %s\n", frames, secs, at ? line : "no marks");
    gmarks_n = 0;
}
void pica_gl_gpu_mark(const char *what) {
    static int on = -1; static void (APIENTRY *counter)(GLuint, GLenum);
    if (!on) return;
    if (on < 0) {
        if (!getenv("PWR_GL_GPU_MAP")) { on = 0; return; }
        counter = (void (APIENTRY *)(GLuint, GLenum))SDL_GL_GetProcAddress("glQueryCounter");
        gmarks = malloc(GMAP_MOST * sizeof *gmarks); on = counter && gmarks; if (!on) return;
    }
    static __thread GLuint *q; static __thread const char **w; static __thread double *when; static __thread unsigned r, n;
    if (!q) { q = calloc(GMAP_RING, sizeof *q); w = calloc(GMAP_RING, sizeof *w); when = calloc(GMAP_RING, sizeof *when); if (!q || !w || !when) return; glGenQueries(GMAP_RING, q); }
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); const double now = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
    if (n - r >= GMAP_RING - 1) return;
    { PICA_GL_HOLD(); counter(q[n % GMAP_RING], 0x8E28 /* GL_TIMESTAMP */); }
    w[n % GMAP_RING] = what; when[n % GMAP_RING] = now; n++;
    if (now - when[r % GMAP_RING] < 0.25) return;
    for (int i = 0; i < 64 && r != n && now - when[r % GMAP_RING] > 0.2; i++) {   /* (long finished) */
        GLint ready = 0; glGetQueryObjectiv(q[r % GMAP_RING], GL_QUERY_RESULT_AVAILABLE, &ready); if (!ready) break;
        GLuint64 t = 0; glGetQueryObjectui64v(q[r % GMAP_RING], GL_QUERY_RESULT, &t);
        pthread_mutex_lock(&gmap_lock); if (gmarks_n < GMAP_MOST) { gmarks[gmarks_n].t = t; gmarks[gmarks_n++].what = w[r % GMAP_RING]; } pthread_mutex_unlock(&gmap_lock);
        r++;
    }
    pthread_mutex_lock(&gmap_lock);
    static double t0;
    if (!t0) t0 = now;
    if (now - t0 >= 10) { gmap_report(now - t0); t0 = now; }
    pthread_mutex_unlock(&gmap_lock);
}
#define GPU_MARK(what) pica_gl_gpu_mark(what)
/* A copy at the same size drawn with a shader, texel for texel: nouveau gives such a blit to the Tegra's 2D engine, which
   takes several times as long as its 3D one (the scaled ones go there). PWR_GL_BLIT=1: glBlitFramebuffer as before. */
static int copy_draw(GLuint src, GLint sx, GLint sy, GLuint dst, GLint dx, GLint dy, GLint w, GLint h) {
#ifdef __SWITCH__
    static GLuint prog, va; static GLint off = -1; static int on = -1;
    if (on < 0) {
        on = 0;
        if (!getenv("PWR_GL_BLIT")) prog = rf_gl_program("copy", NULL,
            "#version 330 core\nvoid main() { vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)) * 4.0 - 1.0; gl_Position = vec4(p, 0.5, 1.0); }\n",
            "#version 330 core\nuniform sampler2D src;\nuniform vec4 off;\nout vec4 o;\nvoid main() { o = texelFetch(src, ivec2(gl_FragCoord.xy + off.xy), 0); }\n");
        if (prog) { glUseProgram(prog); glUniform1i(glGetUniformLocation(prog, "src"), 7); off = glGetUniformLocation(prog, "off"); glGenVertexArrays(1, &va); on = 1; }
        st_valid = 0;
    }
    if (!on || src == dst) return 0;
    const GLuint f = fbo_for(dst, 0); glBindFramebuffer(GL_FRAMEBUFFER, f); bound_fbo = f;
    { const GLfloat o[4] = { (GLfloat)(sx - dx), (GLfloat)(sy - dy), 0, 0 }; glUseProgram(prog); glUniform4fv(off, 1, o); }
    bind_scratch(src); bind_vao(va);
    glViewport(dx, dy, w, h);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_CULL_FACE);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    st_valid = 0;   /* (the next draw sets all of its state) */
    return 1;
#else
    (void)src; (void)sx; (void)sy; (void)dst; (void)dx; (void)dy; (void)w; (void)h; return 0;
#endif
}
static void blit_color(GLuint src, GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLuint dst, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLenum filter) {
    copy_state();
    if (sx1 - sx0 == dx1 - dx0 && sy1 - sy0 == dy1 - dy0 && sx1 > sx0 && sy1 > sy0 && copy_draw(src, sx0, sy0, dst, dx0, dy0, sx1 - sx0, sy1 - sy0)) return;
    const GLuint rf = fbo_for(src, 0), df = fbo_for(dst, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rf); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, df); bound_fbo = (GLuint)-1;
    glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, GL_COLOR_BUFFER_BIT, filter);
}
static void read_from(GLuint tex) { const GLuint f = fbo_for(tex, 0); glBindFramebuffer(GL_READ_FRAMEBUFFER, f); bound_fbo = (GLuint)-1; }
static void clear_color(GLuint tex, const GLfloat c[4]) {
    clear_state();
    const GLuint f = fbo_for(tex, 0); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f); bound_fbo = (GLuint)-1;
    glClearBufferfv(GL_COLOR, 0, c);
}

/* ---------------- render targets ---------------- */
typedef struct { uint32_t addr, w, h; int fmt, depth; GLuint tex, down; uint64_t hash; uint32_t hgen; int fill_lazy; uint32_t fill_value, fill_width, fill_phase; int synced; uint32_t dirty_batch, checked_list, last_batch;
                 int pending_clear; uint8_t clear_px[4], clear_st; int sub, read_back; uint32_t use_seq, draw_seq, sup;   /* draw_seq: its picture's last change; sup: so many of its first bytes written by something newer than its read-back on the way */
                 GLuint pbo, ssbo; uint8_t *ssbo_map; uint32_t ssbo_have; int by_cs; GLsync wb_fence; int wb_pending, owed, by_vblank, unread;   /* by_vblank: read out for the VBlank; unread: so many of those in a row nobody wanted */ } Surf;   /* its read-back at 1x, not yet in guest memory while wb_pending */
/* as pica_vk.c's: clear_px RGBA8 or float depth, clear_st stencil; down: the 1x copy read back when the scale is above 1;
   sub: a depth window into a larger depth target (depth_window); read_back: a depth target the game copies */
#define MAX_SURF 64
static Surf surfs[MAX_SURF]; static int nsurf; static uint32_t surf_seq;
static Surf *cur_c, *cur_d;

static const uint8_t mx[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
static inline uint32_t fb_off(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bpp) {
    y = h - 1 - y;
    return (mx[x & 7] + my[y & 7] + (x & ~7u) * 8 + (y & ~7u) * w) * bpp;
}
static uint32_t surf_bpp(const Surf *s) {
    static const uint32_t cb[5] = { 4, 3, 2, 2, 2 }, db[4] = { 2, 3, 3, 4 };
    return s->depth ? db[s->fmt & 3] : cb[s->fmt < 5 ? s->fmt : 0];
}
static uint32_t surf_size(const Surf *s) { return s->w * s->h * surf_bpp(s); }
/* (#37, as pica_vk.c) a MemoryFill over a whole target: its hash is put off until a check finds a tracked write there
   since (fill_lazy), and is then made from the fill's value, phase and width, as the bytes were right after it. Each
   frame's fills of the scene's targets were hashed at once: 5% of the Switch's GX thread in play (2026-12-21). */
static void surf_fill_hash(Surf *s) {
    if (!s->fill_lazy) return;
    s->fill_lazy = 0;
    const uint32_t n = surf_size(s);
    uint8_t *b = malloc(n ? n : 1);
    if (!b) { s->hash = 0; s->hgen = 0; return; }   /* (checked against the bytes: taken as changed) */
    for (uint32_t i = 0; i < n && i < 12; i++) b[i] = (uint8_t)(s->fill_value >> (8 * ((s->fill_phase + i) % s->fill_width)));
    for (uint32_t k = 12; k < n; k *= 2) memcpy(b + k, b, k < n - k ? k : n - k);   /* (12 bytes: a whole number of 2, 3 or 4) */
    s->hash = hash_bytes(b, n);
    free(b);
}
/* bytes_same for a target: [addr, addr + size) is its whole span (a fill's hash made first when it is needed) */
static int surf_same(Surf *t, uint32_t addr, uint32_t size, const char *what) {
    if (t->fill_lazy && (gl_hash_check() || !t->hgen || rt_mem_written_since(addr, addr + size, t->hgen))) surf_fill_hash(t);
    return bytes_same(addr, size, t->hash, &t->hgen, what);
}

static void cs_free(GLuint *buf, uint8_t **map, uint32_t *have) { if (*buf) { glBindBuffer(0x90D2, *buf); glUnmapBuffer(0x90D2); glDeleteBuffers(1, buf); } *buf = 0; *map = NULL; *have = 0; }
static void surf_free(Surf *s) {
    cs_free(&s->ssbo, &s->ssbo_map, &s->ssbo_have);
    tex_delete(&s->tex); tex_delete(&s->down);
    if (s->pbo) glDeleteBuffers(1, &s->pbo);
    if (s->wb_fence) glDeleteSync(s->wb_fence);
    s->pbo = 0; s->wb_fence = NULL; s->wb_pending = 0;
}
/* the texture cache (below) */
typedef struct { uint32_t addr, w, h; int fmt, levels; GLuint tex; uint64_t hash; uint32_t hgen, checked_list;
                 uint64_t rep_key; GLuint rep; int rep_extra, find_pending, glyph_sheet; unsigned glyph_ver, dump_gen; uint32_t bytes, rep_bytes, used_ms; } Tex;   /* rep: a texture pack's */
static Tex *texs; static int ntex, cap_tex;   /* (one with no width: a free place) */
static void wb_complete(Surf *s);
static Surf *surf_get(uint32_t addr, uint32_t w, uint32_t h, int fmt, int depth) {
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt && s->depth == depth && !s->sub) return s;
    }
    Surf *s = NULL;
    if (nsurf < MAX_SURF) s = &surfs[nsurf++];
    else {
        for (int i = 0; i < nsurf; i++) {
            Surf *c = &surfs[i];
            if (c == cur_c || c == cur_d || c->dirty_batch == batch_no) continue;
            if (!s || c->last_batch < s->last_batch) s = c;
        }
        if (!s) return NULL;
        wb_complete(s);
        surf_free(s);
    }
    memset(s, 0, sizeof *s);
    s->addr = addr; s->w = w; s->h = h; s->fmt = fmt; s->depth = depth;
    s->tex = tex_new(w * (uint32_t)cur_scale, h * (uint32_t)cur_scale, depth, 1);
    return s;
}

/* one guest pixel -> RGBA8 (color) or float (depth): pica_vk.c decode_px */
static void decode_px(const Surf *s, const uint8_t *p, uint8_t *o) {
    uint32_t v;
    if (s->depth) {
        float z = s->fmt == 0 ? (float)(p[0] | p[1] << 8) / 65535.f : (float)(p[0] | p[1] << 8 | p[2] << 16) / 16777215.f;
        memcpy(o, &z, 4); return;
    }
    switch (s->fmt) {
    case 0: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;
    case 1: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = 255; break;
    case 2: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 6 & 31) * 255 / 31); o[2] = (uint8_t)((v >> 1 & 31) * 255 / 31); o[3] = (v & 1) ? 255 : 0; break;
    case 3: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 5 & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; break;
    default: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 12) * 17); o[1] = (uint8_t)((v >> 8 & 15) * 17); o[2] = (uint8_t)((v >> 4 & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); break;
    }
}

/* guest bytes -> the target's texture, each guest pixel S x S texels at the internal resolution S. Depth and stencil go
   up together (GL_FLOAT_32_UNSIGNED_INT_24_8_REV: the float, then a word with the stencil in its low byte). */
static void surf_upload_from(Surf *s, uint32_t from);
static void surf_upload(Surf *s) { surf_upload_from(s, 0); }
/* (from: the first of its memory's rows to go up, a whole tile row; color targets: the rows before it come from a copy, alias_under) */
static void surf_upload_from(Surf *s, uint32_t from) {
    /* above 1x the guest's pixels go up at 1x into the target's 1x copy, which the GPU enlarges (pica_vk.c surf_upload_):
       each of them written S x S times by the processor took most of a frame on a Switch. PWR_VK_CPU_UPSCALE=1: as before.
       Depth stays the processor's: few are left (ensure_pass), and Eden ends at Mesa's enlarging of a stencil */
    static int cpu_up = -1; if (cpu_up < 0) cpu_up = getenv("PWR_VK_CPU_UPSCALE") != NULL;
    const int enlarge = cur_scale > 1 && !cpu_up && !s->depth;
    if (enlarge && !s->down) s->down = tex_new(s->w, s->h, 0, 1);
    const uint32_t w = s->w, h = s->h, bpp = surf_bpp(s), S = enlarge ? 1 : (uint32_t)cur_scale, W = w * S, rows = h - from, H = rows * S;
    bind_scratch(enlarge ? s->down : s->tex);
    if (s->depth) {
        uint32_t *d = scratch((size_t)W * H * 8);
        if (!d) return;
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = g_mem + s->addr + fb_off(x, y, w, h, bpp);
            uint32_t z; decode_px(s, p, (uint8_t *)&z);
            const uint32_t st = s->fmt == 3 ? p[3] : 0;
            for (uint32_t j = 0; j < S; j++) for (uint32_t i = 0; i < S; i++) { size_t k = (size_t)(y * S + j) * W + x * S + i; d[2 * k] = z; d[2 * k + 1] = st; }
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)W, (GLsizei)H, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, d);
    } else {
        uint8_t *d = scratch((size_t)W * H * 4);
        if (!d) return;
        for (uint32_t y = 0; y < rows; y++) for (uint32_t x = 0; x < w; x++) {   /* (the picture's row y: the memory's h - 1 - y) */
            uint8_t px[4]; decode_px(s, g_mem + s->addr + fb_off(x, y, w, h, bpp), px);
            for (uint32_t j = 0; j < S; j++) for (uint32_t i = 0; i < S; i++) memcpy(d + ((size_t)(y * S + j) * W + x * S + i) * 4, px, 4);
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)W, (GLsizei)H, GL_RGBA, GL_UNSIGNED_BYTE, d);
    }
    if (enlarge) blit_color(s->down, 0, 0, (GLint)w, (GLint)rows, s->tex, 0, 0, (GLint)w * cur_scale, (GLint)rows * cur_scale, GL_NEAREST);
    s->fill_lazy = 0; s->hash = hash_at(s->addr, surf_size(s), &s->hgen); s->synced = 1; s->draw_seq = ++surf_seq; g_vk_uploads++;
}

/* a color target's pixels at 1x (rows from the bottom, RGBA8) -> the guest's tiled layout at dst (pica_vk.c surf_detile) */
static void detile_color(const Surf *s, const uint8_t *src, uint8_t *dst) {   /* (but for its first s->sup bytes: whole tiles) */
    const uint32_t w = s->w, h = s->h, bpp = surf_bpp(s);
    if (!(w & 7) && !(h & 7) && (s->fmt == 0 || s->fmt == 1)) {   /* the eye and display targets: tiles in memory order */
        static uint8_t ox[64], oy[64];
        if (!oy[63]) for (int i = 0; i < 64; i++) { ox[i] = (uint8_t)((i & 1) | (i >> 1 & 2) | (i >> 2 & 4)); oy[i] = (uint8_t)((i >> 1 & 1) | (i >> 2 & 2) | (i >> 3 & 4)); }
        uint8_t *p = dst;
        for (uint32_t ty = 0; ty < h; ty += 8) for (uint32_t tx = 0; tx < w; tx += 8)
            if ((uint32_t)(p - dst) < s->sup) { p += 64 * bpp; continue; }
            else for (int i = 0; i < 64; i++, p += bpp) {
                const uint8_t *c = src + ((size_t)(h - 1 - (ty + oy[i])) * w + tx + ox[i]) * 4;
                if (bpp == 4) { p[0] = c[3]; p[1] = c[2]; p[2] = c[1]; p[3] = c[0]; }
                else { p[0] = c[2]; p[1] = c[1]; p[2] = c[0]; }
            }
        return;
    }
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        const uint8_t *c = src + ((size_t)y * w + x) * 4;
        uint8_t *p = dst + fb_off(x, y, w, h, bpp);
        if ((uint32_t)(p - dst) < s->sup) continue;
        uint32_t r = c[0], g = c[1], b = c[2], a = c[3], v;
        switch (s->fmt) {
        case 0: p[0] = (uint8_t)a; p[1] = (uint8_t)b; p[2] = (uint8_t)g; p[3] = (uint8_t)r; break;
        case 1: p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; break;
        case 2: v = (r >> 3) << 11 | (g >> 3) << 6 | (b >> 3) << 1 | (a >= 128); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        case 3: v = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        default: v = (r >> 4) << 12 | (g >> 4) << 8 | (b >> 4) << 4 | (a >> 4); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        }
    }
}

/* a color target's read-back, at the end of a command list: filtered to 1x (linear), read into its pixel buffer, a
   fence after it; nothing waits (the caller flushes) */
/* ---- read-backs by a compute shader (OpenGL 4.3) ----
   An RGBA8 target's picture (at 1x) written by the GPU into a buffer mapped for good, already in the 3DS's tiled byte
   order, so landing it is a copy. glReadPixels into a pixel buffer had been read on the CPU by Mesa 20.1's nouveau: it
   waited for the GPU and copied each time (with its own buffers made and freed), a sixth of a Switch's GX thread.
   PWR_GL_READPIXELS=1: glReadPixels as before. */
static void (APIENTRY *cs_dispatch)(GLuint, GLuint, GLuint);
static void (APIENTRY *cs_barrier)(GLbitfield);
static void (APIENTRY *cs_storage)(GLenum, GLsizeiptr, const void *, GLbitfield);
static GLuint cs_prog; static GLint cs_dim = -1; static int cs_on = -1;
static const char cs_src[] =
    "#version 430\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "uniform sampler2D src;\n"
    "uniform vec4 dim;\n"   /* the picture's width and height */
    "layout(std430, binding = 3) writeonly buffer Out { uint px[]; };\n"
    "void main() {\n"
    "    uint w = uint(dim.x), h = uint(dim.y); uvec2 p = gl_GlobalInvocationID.xy;\n"
    "    if (p.x >= w || p.y >= h) return;\n"
    "    uvec4 b = uvec4(round(clamp(texelFetch(src, ivec2(p.x, h - 1u - p.y), 0), 0.0, 1.0) * 255.0));\n"   /* memory row y: picture row h-1-y */
    "    uint x = p.x, y = p.y;\n"
    "    uint m = (x & 1u) | ((y & 1u) << 1) | ((x & 2u) << 1) | ((y & 2u) << 2) | ((x & 4u) << 2) | ((y & 4u) << 3);\n"
    "    px[m + (x & ~7u) * 8u + (y & ~7u) * w] = b.a | (b.b << 8) | (b.g << 16) | (b.r << 24);\n"   /* RGBA8 in memory: A, B, G, R */
    "}\n";
/* the same picture as glReadPixels(GL_RGBA) gives it: rows from texture row 0, bytes R, G, B, A (the bottom screen's
   read-back for the compositor, pica_gl_bottom_pixels) */
static const char cs_lin_src[] =
    "#version 430\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "uniform sampler2D src;\n"
    "uniform vec4 dim;\n"
    "layout(std430, binding = 3) writeonly buffer Out { uint px[]; };\n"
    "void main() {\n"
    "    uint w = uint(dim.x), h = uint(dim.y); uvec2 p = gl_GlobalInvocationID.xy;\n"
    "    if (p.x >= w || p.y >= h) return;\n"
    "    uvec4 b = uvec4(round(clamp(texelFetch(src, ivec2(p), 0), 0.0, 1.0) * 255.0));\n"
    "    px[p.y * w + p.x] = b.r | (b.g << 8) | (b.b << 16) | (b.a << 24);\n"
    "}\n";
static GLuint cs_lin_prog; static GLint cs_lin_dim = -1;
static GLuint cs_program(const char *src, const char *what) {
    const GLuint sh = glCreateShader(0x91B9 /* GL_COMPUTE_SHADER */);
    glShaderSource(sh, 1, &src, NULL); glCompileShader(sh);
    GLint ok = 0; glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[1024] = ""; glGetShaderInfoLog(sh, sizeof log, NULL, log); fprintf(stderr, "pica_gl: %s: %s\n", what, log); glDeleteShader(sh); return 0; }
    GLuint prog = glCreateProgram(); glAttachShader(prog, sh); glLinkProgram(prog); glDeleteShader(sh);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { glDeleteProgram(prog); return 0; }
    return prog;
}
static int cs_ready(void) {
    if (cs_on >= 0) return cs_on;
    cs_on = 0;
    if (getenv("PWR_GL_READPIXELS") || rf_gl_version() < 43 || (rf_gl_version() < 44 && !rf_gl_has("GL_ARB_buffer_storage"))) return 0;
    cs_dispatch = (void (APIENTRY *)(GLuint, GLuint, GLuint))SDL_GL_GetProcAddress("glDispatchCompute");
    cs_barrier = (void (APIENTRY *)(GLbitfield))SDL_GL_GetProcAddress("glMemoryBarrier");
    cs_storage = (void (APIENTRY *)(GLenum, GLsizeiptr, const void *, GLbitfield))SDL_GL_GetProcAddress("glBufferStorage");
    if (!cs_dispatch || !cs_barrier || !cs_storage) return 0;
    const GLuint sh = glCreateShader(0x91B9 /* GL_COMPUTE_SHADER */);
    const char *src = cs_src; glShaderSource(sh, 1, &src, NULL); glCompileShader(sh);
    GLint ok = 0; glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[1024] = ""; glGetShaderInfoLog(sh, sizeof log, NULL, log); fprintf(stderr, "pica_gl: the read-back shader: %s\n", log); glDeleteShader(sh); return 0; }
    cs_prog = glCreateProgram(); glAttachShader(cs_prog, sh); glLinkProgram(cs_prog); glDeleteShader(sh);
    glGetProgramiv(cs_prog, GL_LINK_STATUS, &ok);
    if (!ok) { glDeleteProgram(cs_prog); cs_prog = 0; return 0; }
    glUseProgram(cs_prog); glUniform1i(glGetUniformLocation(cs_prog, "src"), 7); cs_dim = glGetUniformLocation(cs_prog, "dim");
    if ((cs_lin_prog = cs_program(cs_lin_src, "the bottom screen's read-back shader"))) {
        glUseProgram(cs_lin_prog); glUniform1i(glGetUniformLocation(cs_lin_prog, "src"), 7); cs_lin_dim = glGetUniformLocation(cs_lin_prog, "dim");
    }
    st_valid = 0;   /* (the draws' program is set again) */
    fprintf(stderr, "pica_gl: read-backs by a compute shader%s\n", cs_lin_prog ? ", the bottom screen's too" : "");
    return cs_on = 1;
}
/* the buffer (w * h * 4 bytes, mapped for good) a picture is written into; NULL when it cannot be had */
static uint8_t *cs_buffer(GLuint *buf, uint8_t **map, uint32_t *have, uint32_t bytes) {
    if (*buf && *have >= bytes) return *map;
    if (*buf) { glBindBuffer(0x90D2, *buf); glUnmapBuffer(0x90D2); glDeleteBuffers(1, buf); *buf = 0; *map = NULL; *have = 0; }
    const GLbitfield f = 0x0001 /* READ */ | 0x0040 /* PERSISTENT */ | 0x0080 /* COHERENT */;
    glGenBuffers(1, buf); glBindBuffer(0x90D2 /* GL_SHADER_STORAGE_BUFFER */, *buf);
    { PICA_GL_HOLD(); cs_storage(0x90D2, (GLsizeiptr)bytes, NULL, f); }
    *map = glMapBufferRange(0x90D2, 0, (GLsizeiptr)bytes, f);
    if (!*map) { glDeleteBuffers(1, buf); *buf = 0; return NULL; }
    *have = bytes;
    return *map;
}
/* the picture `from` (w x h, 1x) into the buffer, a fence after it; 0 when done. linear: as glReadPixels lays it out
   (cs_lin_src), else in the 3DS's tiled byte order */
static int cs_read_as(GLuint from, uint32_t w, uint32_t h, GLuint *buf, uint8_t **map, uint32_t *have, GLsync *fence, int linear) {
    if (!cs_ready() || (linear && !cs_lin_prog) || (w & 7) || (h & 7) || !cs_buffer(buf, map, have, w * h * 4)) return -1;
    glUseProgram(linear ? cs_lin_prog : cs_prog);
    bind_scratch(from);
    const GLfloat d[4] = { (GLfloat)w, (GLfloat)h, 0, 0 }; glUniform4fv(linear ? cs_lin_dim : cs_dim, 1, d);
    glBindBufferBase(0x90D2, 3, *buf);
    { PICA_GL_HOLD(); cs_dispatch((w + 7) / 8, (h + 7) / 8, 1); cs_barrier(0x00004000 /* GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT */); }
    st_valid = 0;
    if (*fence) glDeleteSync(*fence);
    *fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    return 0;
}
static int cs_read(GLuint from, uint32_t w, uint32_t h, GLuint *buf, uint8_t **map, uint32_t *have, GLsync *fence) {
    return cs_read_as(from, w, h, buf, map, have, fence, 0);
}

/* Read-backs put off (2026-12-20): a target drawn in a command list owes its bytes (wb_pending, owed), and they are read
   out when something wants them (wb_complete, on the GX worker) or once a VBlank (pica_gl_issue_owed: the main thread asks,
   the worker does it when it next waits for work). Each list's end had read out every target it drew: about 18 a frame,
   two in three never landing, a fifth of a Switch's GX thread in glReadPixels alone. PWR_GL_EAGER_WB=1: as before */
static int wb_lazy(void) { static int on = -1; if (on < 0) on = getenv("PWR_GL_EAGER_WB") == NULL; return on; }
static int gl_owner(void) { return state == 1 && pthread_equal(owner, pthread_self()); }
static atomic_int owed_ask;
static void wb_issue(Surf *s) {
    if (s->wb_fence && s->by_vblank) s->unread++;   /* (one read out for the VBlank that nobody wanted) */
    /* one put off keeps what was written over its first bytes since it was drawn: forgotten, the glow's old picture landed
       over the depth buffer's fill, and the scene drew against it (half a second of flicker after a quick load; 2026-12-23) */
    const uint32_t sup = s->owed ? s->sup : 0;
    s->owed = 0; s->by_vblank = 0;
    const uint32_t w = s->w, h = s->h, S = (uint32_t)cur_scale;
    GLuint from = s->tex;
    if (S > 1) {
        if (!s->down) s->down = tex_new(w, h, 0, 1);
        blit_color(s->tex, 0, 0, (GLint)(w * S), (GLint)(h * S), s->down, 0, 0, (GLint)w, (GLint)h, GL_LINEAR);
        from = s->down;
    }
    if (s->fmt == 0 && !cs_read(from, w, h, &s->ssbo, &s->ssbo_map, &s->ssbo_have, &s->wb_fence)) { s->by_cs = 1; s->wb_pending = 1; s->sup = sup; return; }
    s->by_cs = 0;
    read_from(from);
    if (!s->pbo) { glGenBuffers(1, &s->pbo); glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo); glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)w * h * 4, NULL, GL_STREAM_READ); }
    else glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
    glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (s->wb_fence) glDeleteSync(s->wb_fence);   /* an older read-back nobody needed: this one stands for it */
    s->wb_fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    s->wb_pending = 1; s->sup = sup;
}
#ifdef __SWITCH__
/* (EGL's own answer: the GX worker's context is made current without SDL, video_gl.c bind_surfaceless, and SDL said there
   was none: no read-back ever landed on that thread, and a picture the game draws from another came from older bytes.
   Federation Force's glow was its depth buffer, a cyan screen; 2026-12-20) */
static int gl_current(void) { return eglGetCurrentContext() != EGL_NO_CONTEXT; }
#else
static int gl_current(void) { return SDL_GL_GetCurrentContext() != NULL; }
#endif
static void wb_drop(Surf *s) {   /* its read-back is not wanted any more (the guest's bytes are newer) */
    if (s->wb_fence && gl_current()) { glDeleteSync(s->wb_fence); s->wb_fence = NULL; }
    if (s->wb_fence && s->by_vblank) s->unread++;
    s->wb_pending = 0; s->owed = 0; s->by_vblank = 0;
}
/* a read-back -> guest memory, waiting for it if it has not finished: on the GX worker, or the main thread (the
   presenter's context) with the worker idle */
/* PWR_FRAME_LOG: what a frame waits for the GPU for, among its commands */
#define FL_SAY(...) do { extern int gsp_frame_log(void); extern unsigned g_gsp_top_swaps; if (gsp_frame_log()) { fprintf(stderr, "fl: %u ", g_gsp_top_swaps); fprintf(stderr, __VA_ARGS__); } } while (0)
static void wb_complete(Surf *s) {
    if (!s->wb_pending || !gl_current()) return;
    FL_SAY("  WAIT target %08x %ux%u fmt %d%s%s, %u bytes over its start are newer\n", s->addr, s->w, s->h, s->fmt, s->owed ? "" : " (read out before)", gl_owner() ? "" : " (the main thread)", s->sup);
    if (s->owed) { if (!gl_owner()) return; wb_issue(s); }   /* (read out now) */
    s->wb_pending = 0; s->unread = 0; s->by_vblank = 0;
    if (s->wb_fence) { glClientWaitSync(s->wb_fence, GL_SYNC_FLUSH_COMMANDS_BIT, 5000000000ull); glDeleteSync(s->wb_fence); s->wb_fence = NULL; }
    if (s->by_cs) {   /* already in the guest's order: copied, but for the tiles written over since (sup) */
        const uint32_t size = surf_size(s), from = s->sup < size ? s->sup : size;
        memcpy(g_mem + s->addr + from, s->ssbo_map + from, size - from);
        rt_mem_written(s->addr + from, s->addr + size);
        s->fill_lazy = 0; s->hash = hash_at(s->addr, size, &s->hgen); s->synced = s->sup == 0; s->sup = 0;
        return;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
    const uint8_t *src = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)s->w * s->h * 4, GL_MAP_READ_BIT);
    if (src) detile_color(s, src, g_mem + s->addr);
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (src) { rt_mem_written(s->addr, s->addr + surf_size(s)); s->fill_lazy = 0; s->hash = hash_at(s->addr, surf_size(s), &s->hgen); s->synced = s->sup == 0; }   /* (else its picture is not all that is there) */
    s->sup = 0;
}
static int aliases_touch(uint32_t start, uint32_t end);
static void aliases_writeback(uint32_t start, uint32_t end);
/* every read-back over [start, end) into guest memory (the aliases' too, unless for a target: except) */
static void wb_complete_range(uint32_t start, uint32_t end, const Surf *except) {
    FL_SAY("  range %08x-%08x%s\n", start, end, except ? " for a target" : "");
    if (!except && aliases_touch(start, end)) aliases_writeback(start, end);
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->wb_pending && s != except && start < s->addr + surf_size(s) && s->addr + s->sup < end) wb_complete(s);   /* (its first sup bytes are not its any more) */
    }
}
/* gsp.c: a GX command (or the CPU, at the VBlank tick: the main thread) reads or writes these guest bytes */
void pica_gl_sync_range(uint32_t start, uint32_t end) { if (state == 1 && !reset_pending) PROF(1, wb_complete_range(start, end, NULL)); }
void pica_gl_sync_all(void) { pica_gl_sync_range(0, 0xFFFFFFFFu); }
/* the VBlank tick (main thread, the GX worker idle): the read-backs that have finished land; nothing waits; those put off
   are asked for (wb_lazy) */
void pica_gl_sync_ready(void) {
    if (state != 1 || reset_pending || !gl_current()) return;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (!s->wb_pending || !s->wb_fence) continue;
        const GLenum st = glClientWaitSync(s->wb_fence, 0, 0);
        if (st == GL_ALREADY_SIGNALED || st == GL_CONDITION_SATISFIED) PROF(1, wb_complete(s));
    }
}
void pica_gl_alias_discard(uint32_t start, uint32_t end);
static void aliases_stale(uint32_t start, uint32_t end), aliases_cut(uint32_t start, uint32_t end);
/* The glow's chain kept on the GPU as pica_vk.c does (2026-12-20): the scene's copy halved there and laid under the
   targets drawn over it, a small target's tiles copied into the larger one at the same place. Each of these had waited
   for the GPU to finish and for its bytes: eight times a frame in Federation Force's menus. PWR_GL_NO_CHAIN=1: as before */
static int chain_on(void) { static int on = -1; if (on < 0) on = getenv("PWR_GL_NO_CHAIN") == NULL; return on; }
/* a MemoryFill over these bytes: read-backs wholly under it are not needed; the ones partly under it land first */
void pica_gl_discard_range(uint32_t start, uint32_t end) {
    if (state != 1) return;
    pica_gl_alias_discard(start, end);
    if (aliases_touch(start, end)) aliases_cut(start, end);   /* (only partly under it) */
    aliases_stale(start, end);
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i]; const uint32_t size = surf_size(s);
        if (start >= s->addr + size || s->addr >= end) continue;
        const int whole = s->addr >= start && s->addr + size <= end;
        if (s->wb_pending) {
            if (whole) { wb_drop(s); s->sup = 0; }
            else if (chain_on() && !s->depth && end <= s->addr + s->sup) {}   /* (bytes that are not its any more) */
            else if (chain_on() && !s->depth && s->addr + s->sup >= start && !((end - s->addr) % (64 * surf_bpp(s))) && !(s->w & 7) && !(s->h & 7)) {
                /* its first tiles: the rest lands when something wants it, no wait now (Federation Force clears its depth
                   buffer, 240x400, over the glow's last picture, 256x416, right after it was drawn) */
                if (end - s->addr > s->sup) s->sup = end - s->addr;
            } else PROF(1, wb_complete(s));
        }
        if (chain_on() && !s->depth && !whole) s->synced = 0;   /* (the fill's bytes may be what was there before its draws) */
    }
}

/* the target's texture -> guest bytes, waiting for the GPU: filtered to 1x first (nearest), read, tiled as the guest
   stores it (pica_vk.c surf_detile). Depth targets (color ones go through wb_issue). */
static void surf_writeback(Surf *s) {
    const uint32_t w = s->w, h = s->h, bpp = surf_bpp(s), S = (uint32_t)cur_scale;
    GLuint from = s->tex;
    clear_state();
    if (S > 1) {
        if (!s->down) s->down = tex_new(w, h, 1, 1);
        attach_depth(GL_READ_FRAMEBUFFER, fbo_a, s->tex);
        attach_depth(GL_DRAW_FRAMEBUFFER, fbo_b, s->down);
        glBlitFramebuffer(0, 0, (GLint)(w * S), (GLint)(h * S), 0, 0, (GLint)w, (GLint)h, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
        from = s->down;
    }
    attach_depth(GL_READ_FRAMEBUFFER, fbo_a, from);
    uint8_t *dst = g_mem + s->addr;
    uint32_t *src = scratch((size_t)w * h * 8);
    if (!src) return;
    glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, src);
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        size_t k = (size_t)y * w + x;
        float z; memcpy(&z, &src[2 * k], 4);
        z = z < 0 ? 0 : z > 1 ? 1 : z;
        uint8_t *q = dst + fb_off(x, y, w, h, bpp);
        if (s->fmt == 0) { uint32_t v = (uint32_t)(z * 65535.f + .5f); q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); }
        else { uint32_t v = (uint32_t)(z * 16777215.f + .5f); q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); q[2] = (uint8_t)(v >> 16); }
        if (s->fmt == 3) q[3] = (uint8_t)src[2 * k + 1];
    }
    rt_mem_written(s->addr, s->addr + surf_size(s));
    s->fill_lazy = 0; s->hash = hash_at(s->addr, surf_size(s), &s->hgen); s->synced = 1;
}

/* GX MemoryFill over exactly a known target: the target is cleared on the GPU instead of uploaded */
void pica_gl_filled(uint32_t start, uint32_t end, uint32_t value, uint32_t width) {
    if (state != 1) return;
    const uint32_t written = width ? start + (end - start) / width * width : start;   /* (gsp.c memory_fill: whole values) */
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr < start || s->addr + surf_size(s) > end) continue;
        decode_px(s, g_mem + s->addr, s->clear_px);
        s->clear_st = s->depth && s->fmt == 3 ? g_mem[s->addr + 3] : 0;
        s->pending_clear = 1; s->synced = 1;
        if (width >= 2 && width <= 4 && s->addr + surf_size(s) <= written && !gl_hash_check()) {
            s->fill_lazy = 1; s->fill_value = value; s->fill_width = width; s->fill_phase = (s->addr - start) % width; s->hgen = rt_mem_gen();
        } else { s->fill_lazy = 0; s->hash = hash_at(s->addr, surf_size(s), &s->hgen); }
    }
}
static void aliases_covered(uint32_t start, uint32_t end);
/* gsp.c: a copy and the one queued after it write every byte of this range (the scene's 240 columns into a 256-pixel texture,
   then the 16 beside them): what targets still owed there is not needed. Each had waited for the GPU (Federation Force: a
   small one under the copy's last rows and the glow's last picture, every frame) */
void pica_gl_covered(uint32_t start, uint32_t end, int nobody) {   /* nobody: nothing writes it either, nor reads it before it is drawn over: the targets' pictures stay as they are */
    if (state != 1 || !chain_on()) return;
    pica_gl_alias_discard(start, end); aliases_covered(start, end);
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i]; const uint32_t size = surf_size(s);
        if (s->depth || start >= s->addr + size || s->addr >= end) continue;
        if (nobody && s->pending_clear && s->synced && !s->wb_pending) continue;   /* (a fill still to come) */
        if (s->wb_pending) {
            if (s->addr + s->sup >= start && s->addr + size <= end) { wb_drop(s); s->sup = 0; }
            else if (s->addr + s->sup >= start && end > s->addr + s->sup && !((end - s->addr) % (64 * surf_bpp(s))) && !(s->w & 7) && !(s->h & 7)) s->sup = end - s->addr;
        }
        s->synced = 0;   /* (its picture is not what is there) */
        if (nobody && s->addr >= start && s->addr + size <= end) { s->fill_lazy = 0; s->hash = hash_at(s->addr, size, &s->hgen); s->synced = 1; s->pending_clear = 0; }
    }
}
/* gsp.c: a GX operation reads these guest bytes: a depth target there is written back from now on */
void pica_gl_gx_reads(uint32_t start, uint32_t end) {
    if (state != 1) return;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->depth && !s->read_back && start < s->addr + surf_size(s) && s->addr < end) s->read_back = 1;
    }
}

/* guest bytes -> texture when they changed since this target was last seen, or a MemoryFill's clear */
static int alias_under(Surf *t), alias_tiles(Surf *t), surf_absorb(Surf *t);
static void surf_sync(Surf *t) {
    if (t->checked_list == list_no) return;
    t->checked_list = list_no;
    if (alias_under(t) || alias_tiles(t)) return;
    if (chain_on() && !t->depth && aliases_touch(t->addr, t->addr + surf_size(t))) aliases_writeback(t->addr, t->addr + surf_size(t));   /* (a copy that cannot be laid under it) */
    if (!surf_absorb(t)) wb_complete_range(t->addr, t->addr + surf_size(t), t);   /* another target's (the same bytes, another size) on its way */
    if (!t->synced || !surf_same(t, t->addr, surf_size(t), "target")) { if (t->sup) wb_complete(t); wb_drop(t); PROF(0, surf_upload(t)); t->pending_clear = 0; }
    if (t->pending_clear) {
        t->pending_clear = 0; t->draw_seq = ++surf_seq;
        if (t->depth) {
            float z; memcpy(&z, t->clear_px, 4);
            clear_state(); attach_depth(GL_DRAW_FRAMEBUFFER, fbo_b, t->tex);
            glClearBufferfi(GL_DEPTH_STENCIL, 0, z, t->clear_st);
        } else {
            const GLfloat c[4] = { t->clear_px[0] / 255.f, t->clear_px[1] / 255.f, t->clear_px[2] / 255.f, t->clear_px[3] / 255.f };
            clear_color(t->tex, c);
        }
    }
}

/* A depth buffer inside a larger depth target (pica_vk.c depth_window: the game measures how much of the sun shows with
   an 8x8 depth buffer at the sun's tile of the scene's): the window's tiles are copied from the larger target's texture */
static Surf *depth_window(uint32_t daddr, uint32_t w, uint32_t h, int dfmt) {
    static const uint32_t db[4] = { 2, 3, 3, 4 };
    const uint32_t bpp = db[dfmt & 3], tile = 64 * bpp, size = w * h * bpp;
    if ((w & 7) || (h & 7)) return NULL;
    Surf *P = NULL, *W = NULL;
    for (int pass = 0; pass < 2; pass++) {
        P = NULL;
        for (int i = 0; i < nsurf; i++) {
            Surf *s = &surfs[i];
            if (!s->depth || s->sub || s->fmt != dfmt || (s->w <= w && s->h <= h) || daddr <= s->addr || daddr + size > s->addr + surf_size(s)) continue;
            if ((daddr - s->addr) % tile || (s->w & 7)) continue;
            if (!P || s->use_seq > P->use_seq) P = s;
        }
        if (!P || W) break;
        for (int i = 0; i < nsurf && !W; i++) if (surfs[i].sub && surfs[i].w == w && surfs[i].h == h && surfs[i].fmt == dfmt) W = &surfs[i];
        if (W) break;
        W = surf_get(daddr, w, h, dfmt, 1); if (!W) return NULL;
        W->sub = 1;
    }
    if (!P) return NULL;
    W->addr = daddr; W->checked_list = list_no; W->synced = 1; W->pending_clear = 0; W->hgen = 0; W->fill_lazy = 0;
    surf_sync(P);
    clear_state();
    attach_depth(GL_READ_FRAMEBUFFER, fbo_a, P->tex);
    attach_depth(GL_DRAW_FRAMEBUFFER, fbo_b, W->tex);
    const uint32_t S = (uint32_t)cur_scale, tw = w / 8, ptw = P->w / 8, t0 = (daddr - P->addr) / tile;
    for (uint32_t k = 0; k < h / 8; k++) for (uint32_t j = 0; j < tw;) {   /* tile row k of the window, split where it wraps in P */
        const uint32_t T = t0 + k * tw + j, col = T % ptw, row = T / ptw, run = tw - j < ptw - col ? tw - j : ptw - col;
        const GLint sx = (GLint)(col * 8 * S), sy = (GLint)((P->h - 8 * (row + 1)) * S), dx = (GLint)(j * 8 * S), dy = (GLint)((h - 8 * (k + 1)) * S);
        glBlitFramebuffer(sx, sy, sx + (GLint)(run * 8 * S), sy + (GLint)(8 * S), dx, dy, dx + (GLint)(run * 8 * S), dy + (GLint)(8 * S),
                          GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
        j += run;
    }
    return W;
}

static void aliases_drop(void);
static void scans_drop(void), rtv_drop(void);
/* Federation Force's map (pica.c map_hook): the radar's picture kept as the game shows it on the touch screen, as
   pica_vk_map_keep does; draws sample it through register 0x085 = PICA_MAP_TEX (tex_get) */
static GLuint map_tex; static uint32_t map_w, map_h; static int map_scale, map_valid;
static int gl_here(void);
static void map_drop(void) { tex_delete(&map_tex); map_valid = 0; }
GLuint pica_gl_map_tex(void) { return map_valid ? map_tex : 0; }
int pica_gl_map_valid(void) { return state == 1 && map_valid; }
int pica_gl_map_keep(uint32_t addr, uint32_t w, uint32_t h) {
    if (!gl_here()) return 0;
    Surf *s = NULL;
    for (int i = 0; i < nsurf && !s; i++) if (!surfs[i].depth && !surfs[i].sub && surfs[i].addr == addr && surfs[i].w == w && surfs[i].h == h && surfs[i].fmt == 0) s = &surfs[i];
    if (!s || !s->tex) return 0;
    const uint32_t S = (uint32_t)cur_scale;
    if (!map_tex || map_w != w || map_h != h || map_scale != (int)S) {
        tex_delete(&map_tex); map_valid = 0;
        map_tex = tex_new(w * S, h * S, 0, 1);
        if (!map_tex) return 0;
        map_w = w; map_h = h; map_scale = (int)S;
    }
    blit_color(s->tex, 0, 0, (GLint)(w * S), (GLint)(h * S), map_tex, 0, 0, (GLint)(w * S), (GLint)(h * S), GL_NEAREST);
    map_valid = 1;
    return 1;
}
static void rescale(int to) {   /* the internal resolution changed (between command lists): every target's bytes into guest memory first */
    for (int i = 0; i < nsurf; i++) { wb_complete(&surfs[i]); surf_free(&surfs[i]); }
    nsurf = 0; cur_c = cur_d = NULL;
    aliases_drop(); scans_drop(); map_drop(); rtv_drop();
    cur_scale = to;
    fprintf(stderr, "pica_gl: 3D resolution %dx\n", cur_scale);
}
/* PWR_GL_RES_SWEEP=<seconds>: a test, the 3D resolution alternating between the setting's and 1x every that many seconds, so
   one session's load lines measure both in the same spots (2026-12-21: does the console's GPU time follow the resolution?) */
static double res_clock(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + ts.tv_nsec * 1e-9; }
static int res_wanted(void) {
    static int sweep = -1; static double t0;
    if (sweep < 0) {
        const char *e = getenv("PWR_GL_RES_SWEEP");
        sweep = e && atoi(e) > 0 ? atoi(e) : 0; t0 = res_clock();
        if (sweep) fprintf(stderr, "pica_gl: test: the 3D resolution between the setting's (%dx) and 1x every %d s\n", q_res, sweep);
    }
    if (!sweep || q_res <= 1) return q_res;
    return ((long)((res_clock() - t0) / sweep) & 1) ? 1 : q_res;
}
static void gpu_time_drop(void);
static void bot_reset(void);
static void do_reset(void) {   /* a save state was loaded: every target made again from guest memory */
    bot_reset();
    reset_pending = 0;
    gpu_time_drop();
    for (int i = 0; i < nsurf; i++) surf_free(&surfs[i]);
    nsurf = 0; cur_c = cur_d = NULL; batch_open = 0;
    aliases_drop(); scans_drop(); map_drop(); rtv_drop();
    for (int i = 0; i < ntex; i++) texs[i].checked_list = 0;
    prog_version = UINT32_MAX;
    list_no++;
}
/* a save state was loaded (main thread, the GX worker idle): no read-back may land over its memory; the GX worker drops
   the targets at its next command */
static void aliases_forget(void);
void pica_gl_state_reset(void) {
    if (state != 1) return;
    reset_pending = 1;
    for (int i = 0; i < nsurf; i++) surfs[i].wb_pending = 0;
    aliases_forget();
}

/* ---------------- GPU time ----------------
   Each command list's GPU work (from its first draw, uploads included, to its read-backs) is a timer query; finished
   ones add to g_vk_gpu_us (main.c's 2 s load line: "GPU drawing"), never waited for. */
#define NQUERY 64
static GLuint queries[NQUERY]; static int q_head, q_tail, q_open;   /* in flight: [q_head, q_tail); q_open: one is running */
static void gpu_time_harvest(void) {
    if ((q_tail - q_head + NQUERY) % NQUERY < NQUERY / 2) return;   /* (asking for one the GPU has not finished makes nouveau submit what it holds: 1.5% of a Switch's GX thread, 2026-12-22) */
    while (q_head != q_tail) {
        GLint ready = 0; glGetQueryObjectiv(queries[q_head], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (!ready) break;
        GLuint64 ns = 0; glGetQueryObjectui64v(queries[q_head], GL_QUERY_RESULT, &ns);
        g_vk_gpu_us += (unsigned long long)(GPU_NS(ns) / 1000);
        q_head = (q_head + 1) % NQUERY;
    }
}
static void gpu_time_begin(void) {
    if (q_open || (q_tail + 1) % NQUERY == q_head) return;   /* (all in flight: this list goes unmeasured) */
    glBeginQuery(GL_TIME_ELAPSED, queries[q_tail]); q_open = 1;
}
static void gpu_time_end(void) {
    if (!q_open) return;
    glEndQuery(GL_TIME_ELAPSED); q_open = 0; q_tail = (q_tail + 1) % NQUERY;
    gpu_time_harvest();
}
static void gpu_time_drop(void) { if (q_open) { glEndQuery(GL_TIME_ELAPSED); q_open = 0; } }

/* (color, depth) from the framebuffer registers: the draw's targets, in sync with guest memory; 0 on success */
/* PWR_VK_DEPTH_EAGER=1 (a test): every pass's depth target synced at its start, as before */
static int depth_eager(void) { static int on = -1; if (on < 0) on = getenv("PWR_VK_DEPTH_EAGER") != NULL; return on; }
static int ensure_pass(void) {
    const uint32_t w = R(0x11E) & 0x7ff, h = ((R(0x11E) >> 12) & 0x3ff) + 1;
    const uint32_t caddr = pa_to_va((R(0x11D) & 0x0fffffff) << 3), daddr = pa_to_va((R(0x11C) & 0x0fffffff) << 3);
    int cfmt = (int)((R(0x117) >> 16) & 7); const int dfmt = (int)(R(0x116) & 3);
    if (cfmt > 4) cfmt = 0;
    if (!caddr || !w || !h) return -1;
    if (batch_open && cur_c && cur_c->addr == caddr && cur_c->w == w && cur_c->h == h && cur_c->fmt == cfmt &&
        ((!daddr && !cur_d) || (cur_d && cur_d->addr == daddr && cur_d->fmt == dfmt))) return 0;
    if (!batch_open) {
        const int want = res_wanted();
        if (want != cur_scale) rescale(want);
        gpu_time_begin();
    }
    batch_open = 1;
    cur_c = surf_get(caddr, w, h, cfmt, 0);
    cur_d = !daddr ? NULL : depth_window(daddr, w, h, dfmt);
    if (daddr && !cur_d) cur_d = surf_get(daddr, w, h, dfmt, 1);
    if (!cur_c || (daddr && !cur_d)) { cur_c = cur_d = NULL; return -1; }
    cur_c->last_batch = batch_no; cur_c->use_seq = ++use_seq;
    if (cur_d) { cur_d->last_batch = batch_no; cur_d->use_seq = ++use_seq; }
    GPU_MARK(h == 320 && w == 240 ? "the bottom screen" : w == 240 && h == 400 ? "the scene" : w * h >= 128 * 128 ? "other targets" : "small targets");
    surf_sync(cur_c);
    /* (the depth target at the pass's first draw that tests or writes depth or stencil, pica_gl_draw_, as pica_vk.c: the
       glow's passes leave the depth register on the scene's buffer, where the glow's own picture also lies) */
    if (cur_d && depth_eager()) surf_sync(cur_d);
    g_vk_passes++;
    return 0;
}

/* ---------------- textures ---------------- */
static int tex_lod_extra[3];   /* per unit, for sampler_for: the replacement's extra levels */
static int tex_packed[3];      /* per unit, for sampler_for: a texture pack's replacement is bound (smooth_packs) */
static uint32_t tex_level_size(const Tex *t, int l) { return (t->w >> l) * (t->h >> l) * (uint32_t)pica_tex_bpp[t->fmt] / 8; }

static void tex_upload(Tex *t) {
    uint32_t maddr = t->addr;
    bind_scratch(t->tex);
    for (int l = 0; l < t->levels; l++) {
        const uint32_t lw = t->w >> l, lh = t->h >> l;
        uint32_t *d = scratch((size_t)lw * lh * 4);
        if (!d) return;
        pica_decode_level(maddr, t->fmt, lw, lh, d);   /* texture row j = coordinate t, as pica_vk.c */
        if (l == 0 && t->glyph_sheet) rf_glyph_patch(t->glyph_sheet, (uint8_t *)d, lw, lh);   /* the device's face-button icons */
        glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, (GLsizei)lw, (GLsizei)lh, GL_RGBA, GL_UNSIGNED_BYTE, d);
        maddr += tex_level_size(t, l);
    }
    g_vk_tex_uploads++;
}

/* a texture pack's replacement once its PNG has loaded (rf/textures.cpp): level 0 from it, the levels below by the driver,
   down past the game's own by its scale */
/* BC7 blocks (a pack in one file, bc7_pack.h), its own levels: nothing to unpack, a quarter of the memory. At most
   REP_MS of uploads in one of the game's frames: a door or a match's start brings dozens of textures at once (on the
   Switch 85 ms more in one frame, 2026-12-23), and the game's own show meanwhile. Nothing shown for 50 ms, a load: again */
#define REP_MS 3.0
extern unsigned g_gsp_top_swaps;   /* gsp.c: the game's frames */
static double rep_since, rep_ms; static unsigned rep_swap;
static int bc7_ok;   /* the driver has it (pica_gl_init) */
static double rep_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; }
static int rep_wait(double now) {
    if (g_gsp_top_swaps != rep_swap || now - rep_since > 50) { rep_swap = g_gsp_top_swaps; rep_since = now; rep_ms = 0; }
    return rep_ms >= REP_MS;
}
static uint32_t bc7_size(uint32_t w, uint32_t h) { return ((w + 3) / 4) * ((h + 3) / 4) * 16; }
static GLuint tex_new_bc7(uint32_t w, uint32_t h, int levels, const uint8_t *b) {
    GLuint t; glGenTextures(1, &t);
    bind_scratch(t);
    for (int l = 0; l < levels; l++) {
        const uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
        glCompressedTexImage2D(GL_TEXTURE_2D, l, 0x8E8C /* GL_COMPRESSED_RGBA_BPTC_UNORM */, (GLsizei)lw, (GLsizei)lh, 0, (GLsizei)bc7_size(lw, lh), b);
        b += bc7_size(lw, lh);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return t;
}
static void tex_replace(Tex *t) {
    void *staged = NULL; const uint8_t *px; uint32_t rw, rh;
    const int r = rf_texture_take(t->rep_key, 0, &staged, &px, &rw, &rh);
    if (r < 0) { t->rep_key = 0; return; }
    if (r == 0 || !rw || !rh) return;
    const int bc7 = rf_texture_bc7(t->rep_key);
    const double began = bc7 ? rep_now() : 0;
    if (bc7 && rep_wait(began)) return;
    int extra = 0; while (extra < 6 && (t->w << (extra + 1)) <= rw && (t->h << (extra + 1)) <= rh) extra++;
    int levels = 1; while (levels < t->levels + extra && (rw >> levels) >= 1 && (rh >> levels) >= 1) levels++;
    if (bc7 && !t->glyph_sheet) { if (levels > bc7) levels = bc7; t->rep = tex_new_bc7(rw, rh, levels, px); }
    else {
        t->rep = tex_new(rw, rh, 0, levels);   /* (bound on the upload unit) */
        if (t->glyph_sheet) {   /* the device's face-button icons, at the pack's size */
            uint8_t *c = scratch((size_t)rw * rh * 4);
            if (c) {
                if (bc7) rf_bc7_decode(px, rw, rh, c); else memcpy(c, px, (size_t)rw * rh * 4);
                rf_glyph_patch(t->glyph_sheet, c, rw, rh); px = c;
            } else if (bc7) { tex_delete(&t->rep); t->rep_key = 0; return; }
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)rw, (GLsizei)rh, GL_RGBA, GL_UNSIGNED_BYTE, px);
        if (levels > 1) glGenerateMipmap(GL_TEXTURE_2D);
    }
    rf_texture_done(t->rep_key);
    if (bc7) rep_ms += rep_now() - began;
    t->rep_extra = extra; t->rep_bytes = (bc7 && !t->glyph_sheet ? bc7_size(rw, rh) : rw * rh * 4) / 3 * 4;
    g_vk_tex_uploads++;
}

/* A target sampled as a taller texture at the same place (Federation Force's glow: targets of 32x56 up to 256x416, the
   textures 32x64 up to 256x512): a copy of its picture on the GPU, made again when the target changed (pica_vk.c rt_view),
   in place of its bytes read back, waited for, decoded and uploaded: eight times a frame there. Its rows are the
   texture's lowest in memory; the rest is black. PWR_VK_NO_RT_VIEW=1: the bytes, as before */
#define MAX_RTV 16
static struct { uint32_t addr, w, h; GLuint tex; const Surf *src; uint32_t src_seq, use; } rtv[MAX_RTV]; static uint32_t rtv_use;
static void rtv_drop(void) { for (int i = 0; i < MAX_RTV; i++) { tex_delete(&rtv[i].tex); memset(&rtv[i], 0, sizeof rtv[i]); } }
static GLuint rt_view(const Surf *s, uint32_t addr, uint32_t w, uint32_t h) {   /* (addr: whole tile rows into s, as wide) */
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_RT_VIEW") != NULL;
    if (off || addr < s->addr || (addr - s->addr) % (w * 32) || (addr - s->addr) / (w * 4) >= s->h) return 0;
    const uint32_t S = (uint32_t)cur_scale, o = (addr - s->addr) / (w * 4), rows = s->h - o < h ? s->h - o : h;
    int k = -1, fresh = 0;
    for (int i = 0; i < MAX_RTV && k < 0; i++) if (rtv[i].tex && rtv[i].addr == addr && rtv[i].w == w && rtv[i].h == h) k = i;
    if (k < 0) {
        for (int i = 0; i < MAX_RTV && k < 0; i++) if (!rtv[i].tex) k = i;
        if (k < 0) { k = 0; for (int i = 1; i < MAX_RTV; i++) if (rtv[i].use < rtv[k].use) k = i; tex_delete(&rtv[k].tex); }
        rtv[k].tex = tex_new(w * S, h * S, 0, 1); rtv[k].addr = addr; rtv[k].w = w; rtv[k].h = h; fresh = 1;
    }
    rtv[k].use = ++rtv_use;
    if (!fresh && rtv[k].src == s && rtv[k].src_seq == s->draw_seq) return rtv[k].tex;
    if (fresh || rtv[k].src != s) { const GLfloat zero[4] = { 0, 0, 0, 0 }; clear_color(rtv[k].tex, zero); }
    /* its memory rows o..o+rows-1: the target's picture rows h-o-rows.., the view's h-rows.. */
    blit_color(s->tex, 0, (GLint)((s->h - o - rows) * S), (GLint)(w * S), (GLint)((s->h - o) * S), rtv[k].tex, 0, (GLint)((h - rows) * S), (GLint)(w * S), (GLint)(h * S), GL_NEAREST);
    rtv[k].src = s; rtv[k].src_seq = s->draw_seq;
    return rtv[k].tex;
}

/* pica_vk.c tex_trim: past a limit, the textures not drawn for a while go (a sixth of the computer's memory; what the
   driver takes for them is worked out from their sizes) */
static uint32_t tex_ms;
static int tex_older(const void *a, const void *b) { const uint32_t x = texs[*(const int *)a].used_ms, y = texs[*(const int *)b].used_ms; return x < y ? -1 : x > y; }
static void tex_trim(void) {
    extern int rf_textures_idle_ms(uint64_t held, uint64_t limit); extern unsigned g_tex_held, g_tex_held_mb, g_tex_limit_mb, g_tex_let_go;
    extern double host_ram_gb(void);
    static uint32_t last; static int *old, cap; static uint64_t limit;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    tex_ms = (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
    if (tex_ms - last < 250) return;
    last = tex_ms;
    if (!limit) {
#ifdef __SWITCH__
        double mb = 768;
#else
        double mb = host_ram_gb() * 1024. / 6; if (mb < 640) mb = 640; if (mb > 3072) mb = 3072;
#endif
        const char *e = getenv("PWR_VK_TEX_LIMIT"); if (e && atoi(e) > 0) mb = atoi(e);
        limit = (uint64_t)mb << 20;
    }
    uint64_t held = 0; unsigned count = 0;
    for (int i = 0; i < ntex; i++) if (texs[i].w) { held += (uint64_t)texs[i].bytes + (texs[i].rep ? texs[i].rep_bytes : 0); count++; }
    const uint32_t idle = (uint32_t)rf_textures_idle_ms(held, limit);
    if (idle) {
        if (cap < ntex) { int *p = realloc(old, (size_t)cap_tex * sizeof *p); if (!p) return; old = p; cap = cap_tex; }
        int n = 0;
        for (int i = 0; i < ntex; i++) if (texs[i].w && tex_ms - texs[i].used_ms >= idle) old[n++] = i;
        qsort(old, (size_t)n, sizeof *old, tex_older);
        const uint64_t to = held > limit ? limit - limit / 8 : 256u << 20;
        for (int i = 0; i < n && i < 128 && held > to; i++) {
            Tex *t = &texs[old[i]];
            held -= (uint64_t)t->bytes + (t->rep ? t->rep_bytes : 0); count--; g_tex_let_go++;
            tex_delete(&t->tex); tex_delete(&t->rep);
            memset(t, 0, sizeof *t);
        }
    }
    g_tex_held = count; g_tex_held_mb = (unsigned)(held >> 20); g_tex_limit_mb = (unsigned)(limit >> 20);
}
static GLuint alias_tex(uint32_t addr, uint32_t w, uint32_t h, int fmt, int levels);
/* the texture for a unit's registers; 0 with *flush set when a target drawn in this command list overlaps it without being
   it (its pixels must reach guest memory first: the caller reads back and tries again) */
static GLuint tex_get(int unit, int *flush) {
    tex_lod_extra[unit] = 0; tex_packed[unit] = 0;
    static const int dimr[3] = { 0x082, 0x092, 0x09A }, addrr[3] = { 0x085, 0x095, 0x09D }, fmtr[3] = { 0x08E, 0x096, 0x09E }, lodr[3] = { 0x084, 0x094, 0x09C };
    extern GLuint pica_gl_map_tex(void);
    if ((R(addrr[unit]) & 0x0fffffffu) == PICA_MAP_TEX) { const GLuint m = pica_gl_map_tex(); return m ? m : white; }   /* the map's kept picture */
    const uint32_t dim = R(dimr[unit]), h = dim & 0x7ff, w = (dim >> 16) & 0x7ff, addr = pa_to_va(R(addrr[unit]) << 3);
    const int fmt = (int)(R(fmtr[unit]) & 15);
    if (!w || !h || !addr || fmt > 13) return white;
    int levels = (int)(R(lodr[unit]) >> 16 & 15) + 1;
    while (levels > 1 && ((w >> (levels - 1)) < 8 || (h >> (levels - 1)) < 8)) levels--;   /* 8x8 is the smallest swizzle tile */
    uint32_t size = 0; for (int l = 0; l < levels; l++) size += (w >> l) * (h >> l) * (uint32_t)pica_tex_bpp[fmt] / 8;
    { static int hz = -1; if (hz < 0) hz = getenv("PWR_GX_HAZARD") != NULL; extern void gsp_hazard_note(uint32_t, uint32_t, const char *); if (hz) gsp_hazard_note(addr, size, "a texture"); }
    for (int i = 0; i < nsurf; i++) {   /* render to texture */
        Surf *s = &surfs[i];
        if (s->depth || s->dirty_batch != batch_no || !batch_open || addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt && s != cur_c) return s->tex;   /* the whole target: its texture */
        *flush = 1; return 0;
    }
    if (fmt == 0 && levels == 1) for (int i = 0; i < nsurf; i++) {   /* drawn in an earlier list, its bytes still on their way (nothing wrote there since: those land first) */
        const Surf *s = &surfs[i];
        static int same_only = -1; if (same_only < 0) same_only = getenv("PWR_GL_NO_VIEW_INSIDE") != NULL;
        if (s->depth || !s->wb_pending || s->w != w || s->fmt != 0 || s == cur_c || addr < s->addr || addr >= s->addr + surf_size(s) ||
            (same_only && s->addr != addr) || (s->sup && addr < s->addr + s->sup)) continue;
        int other = 0;   /* (another target's bytes on their way there too: the order decides, in guest memory) */
        for (int j = 0; j < nsurf && !other; j++) other = &surfs[j] != s && surfs[j].wb_pending && surfs[j].addr < addr + size && addr < surfs[j].addr + surf_size(&surfs[j]) &&
                                                          (!chain_on() || (int32_t)(surfs[j].use_seq - s->use_seq) > 0);
        if (other) continue;
        const GLuint v = rt_view(s, addr, w, h); if (v) return v;
    }
    { GLuint a = alias_tex(addr, w, h, fmt, levels); if (a) return a; }   /* a target copied here, at the internal resolution */
    wb_complete_range(addr, addr + size, NULL);   /* a target drawn in an earlier list, or a copy, whose bytes are the texture's */
    Tex *t = NULL;
    for (int i = 0; i < ntex; i++) if (texs[i].addr == addr && texs[i].w == w && texs[i].h == h && texs[i].fmt == fmt && texs[i].levels == levels) { t = &texs[i]; break; }
    int need = 0;
    if (!t) {
        for (int i = 0; i < ntex && !t; i++) if (!texs[i].w) t = &texs[i];   /* (one let go) */
        if (!t) {
            if (ntex == cap_tex) { cap_tex = cap_tex ? cap_tex * 2 : 256; texs = realloc(texs, (size_t)cap_tex * sizeof *texs); }
            t = &texs[ntex++];
        }
        memset(t, 0, sizeof *t);
        t->addr = addr; t->w = w; t->h = h; t->fmt = fmt; t->levels = levels;
        t->tex = tex_new(w, h, 0, levels); t->bytes = w * h * 4 / 3 * (levels > 1 ? 4 : 3);
        t->hash = hash_at(addr, size, &t->hgen); t->checked_list = list_no; need = 1;
    } else if (t->checked_list != list_no) {
        t->checked_list = list_no;
        if (!bytes_same(addr, size, t->hash, &t->hgen, "texture")) { t->hash = hash_at(addr, size, &t->hgen); need = 1; }
    }
    if (!need && t->glyph_sheet && t->glyph_ver != rf_glyph_version()) need = 1;   /* another device's face-button icons */
    if (need) {   /* new bytes: a texture pack may replace them (looked up by their hash, rf/textures.cpp) */
        t->glyph_sheet = rf_glyph_sheet(g_mem + addr, w, h, fmt); t->glyph_ver = rf_glyph_version();
        tex_delete(&t->rep);
        t->rep_extra = 0; t->find_pending = 0;
        t->rep_key = rf_textures_active() ? rf_texture_find(g_mem + addr, w, h, fmt, t->hash, &t->find_pending) : 0;
        tex_upload(t);
    } else if (t->find_pending)   /* a pack worker works out its hash: asked again (the game's texture shows meanwhile) */
        t->rep_key = rf_texture_find(g_mem + addr, w, h, fmt, t->hash, &t->find_pending);
    if (g_rf_dump_gen && (need || t->dump_gen != g_rf_dump_gen)) {   /* "Dump game textures": offered once (rf/textures.cpp) */
        t->dump_gen = g_rf_dump_gen; rf_texture_dump(g_mem + addr, w, h, fmt, t->hash);
    }
    t->used_ms = tex_ms;
    if (t->rep_key && !t->rep) tex_replace(t);
    if (t->rep) { tex_lod_extra[unit] = t->rep_extra; tex_packed[unit] = 1; return t->rep; }
    return t->tex;
}

/* sampler objects by the unit's filtering, wrapping and levels (pica_vk.c sampler_for); the border color is the
   nearest of three, the shader returns the exact one outside [0, 1] */
static GLuint samplers[1 << 16];
static void (APIENTRY *sampler_parameterfv)(GLuint, GLenum, const GLfloat *);
static GLuint sampler_for(int unit) {
    static const int parr[3] = { 0x083, 0x093, 0x09B }, lodr[3] = { 0x084, 0x094, 0x09C };
    const uint32_t par = R(parr[unit]);
    const int ws = (int)((par >> 12) & 3), wt = (int)((par >> 8) & 3), smooth = tex_packed[unit] && rf_smooth_packs(), mip = (int)((par >> 24) & 1);
    const int mag = (int)((par >> 1) & 1) | smooth, min = (int)((par >> 2) & 1) | smooth;   /* #51 (pica_vk.c sampler_for) */
    int maxl = (int)(R(lodr[unit]) >> 16 & 15) + tex_lod_extra[unit]; if (maxl > 15) maxl = 15;
    const uint32_t bcol = R(unit == 0 ? 0x081 : unit == 1 ? 0x091 : 0x099);
    int bord = (bcol >> 24) < 128 ? 0 : ((bcol & 255) + (bcol >> 8 & 255) + (bcol >> 16 & 255)) >= 384 ? 2 : 1;
    if (ws != 1 && wt != 1) bord = 0;
    const int an = (min || mag) && q_aniso > 1 && max_aniso > 1 ? (q_aniso >= 16 ? 4 : q_aniso >= 8 ? 3 : q_aniso >= 4 ? 2 : 1) : 0;
    const int key = ws | wt << 2 | mag << 4 | min << 5 | mip << 6 | maxl << 7 | bord << 11 | an << 13;
    if (!samplers[key]) {
        static const GLenum wrap[4] = { GL_CLAMP_TO_EDGE, GL_CLAMP_TO_BORDER, GL_REPEAT, GL_MIRRORED_REPEAT };
        static const GLfloat border[3][4] = { { 0, 0, 0, 0 }, { 0, 0, 0, 1 }, { 1, 1, 1, 1 } };
        GLuint s; glGenSamplers(1, &s);
        glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, mag ? GL_LINEAR : GL_NEAREST);
        glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, min ? (mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : (mip ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST));
        glSamplerParameteri(s, GL_TEXTURE_WRAP_S, (GLint)wrap[ws]);
        glSamplerParameteri(s, GL_TEXTURE_WRAP_T, (GLint)wrap[wt]);
        glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, (GLfloat)maxl);
        if (sampler_parameterfv) sampler_parameterfv(s, GL_TEXTURE_BORDER_COLOR, border[bord]);
        if (an) glSamplerParameterf(s, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY */, fminf((float)(1 << an), max_aniso));
        samplers[key] = s;
    }
    return samplers[key];
}

/* ---------------- programs ----------------
   A program is a vertex shader (VS_CPU: pica.vert for CPU-shaded vertices; VS_INTERP: the interpreter; VS_GEN + i: the
   translation gens[i]) with pica.frag, specialized for a draw's configuration (pica_vk.c's 38 specialization constants
   from draw_sc, as GLSL constants) or generic (SC_ON 0: its key is nd). The GX thread asks for the programs its draws
   want; they are compiled and linked on a thread of their own, in a context of their own, a fence saying when one can
   be used. Until then a draw takes the same vertex shader with the generic fragment shader if that is ready, else the
   interpreter's or pica.vert's with it (made at the start), as pica_vk.c falls back to its generic pipeline. The
   translations and the programs (with their binaries where the driver gives them: glGetProgramBinary) are kept in
   pwr_gl_programs.bin, read at the next start and made again (from the binaries: no compiling) before they are wanted.
   A full table takes no new entry (a new translation: the interpreter; a new program: the generic one), so the file
   keeps only the CACHE_KEEP most recently used programs, a quarter of the table, and the translations they use; the
   programs not used in a run keep their order from the file and fall off its end in time (#62, as pica_vk.c's
   pwr_shaders.bin: every one was kept, and once the table had been filled each run started full). */
#define NSC 38
enum { VS_CPU, VS_INTERP, VS_GEN };
typedef struct { uint64_t key; char *text; GLuint sh, prog; atomic_int state; } Gen;   /* prog: its separable program (sso) */   /* state 0 not compiled yet, 1 compiled (sh), -1 failed */
typedef struct { uint32_t vs; int nd, spec; uint64_t fs; uint32_t sc[NSC]; GLuint prog, vsp, fsp, pipe; GLsync done; atomic_int state;
                 void *bin; GLsizei bin_len; GLenum bin_fmt; atomic_ullong used; } Prog;   /* state 0 queued, 1 made (done: its fence), 2 ready, -1 failed; used: use_clock at its last draw (0: not in this run) */
#define MAX_GEN 16384
#define MAX_PROG 16384
#define CACHE_KEEP 4096
static uint64_t use_clock;   /* (the GX thread's) */
static Gen gens[MAX_GEN]; static atomic_int ngen; static int gen_hash[2 * MAX_GEN];   /* open addressing: index + 1 */
static Prog progs[MAX_PROG]; static atomic_int nprog; static int prog_hash[2 * MAX_PROG];
static int jq[MAX_PROG + 1], jq_head, jq_tail;   /* the compile thread's queue of programs */
static pthread_mutex_t jq_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t jq_cond = PTHREAD_COND_INITIALIZER;
static atomic_int compiler_dead;   /* no context for the compiles: no program is asked for */
static pthread_mutex_t save_lock = PTHREAD_MUTEX_INITIALIZER;   /* the binaries, and writing the file */
static atomic_int cache_dirty;
static char cache_stamp[256];
/* without the driver's binaries and with the vertices shaded on the processor (the Switch), the file only names the draws'
   configurations, which fit any build: kept when the shaders change, or every scene is slow the first time after an update */
static int cache_file_lists_only(void);
static const char *cache_file = "pwr_gl_programs.bin";   /* (pwr_gl_programs_sso.bin with separable programs: sso) */
#define CACHE_MAGIC "MSRGLP01"

/* Separable programs (the Switch with its vertex shaders on the GPU, PWR_GL_GPU_VS=1): each vertex shader (pica.vert, the
   interpreter, each translation) and each fragment shader (the generic two, each specialization) is a program of its own,
   linked once, and a draw binds a program pipeline of the two (made on the GX worker the first time it draws that pair:
   pipelines are a context's own, not shared). Linked in pairs, every new specialization linked the interpreter's vertex
   shader again: 3.5 s each on the console (2026-12-21), which kept the GPU's vertex shaders out of reach there, and with
   them the third of the GX thread's time its vertex shading took. The stages meet by their varyings' locations
   (rf_gl_shader_loc, pica_vsgen_gl_sso). PWR_GL_NO_SSO=1: linked in pairs, as before. */
static int sso;
/* the Switch's vertex shaders on the GPU only for PWR_GL_GPU_VS=1 (separable programs then): in Eden from the same state they
   drew the CPU's picture with the GX thread at 11-12 ms a frame instead of 20-29, but on the console (2026-12-21) the GPU took
   55-210 ms a frame where the CPU path's takes ~17 (the interpreter, and the 26 translations made in 90 s, run that slowly on
   Mesa 20.1's nouveau), 3-10 FPS; once a spot's translations were made it matched the CPU path at best. Eden runs the GPU's
   work on the PC's. */
#ifdef __SWITCH__
static int gl_gpu_wanted(void) { return getenv("PWR_GL_GPU_VS") != NULL; }
#endif
extern int pica_vsgen_gl_sso;
static void (APIENTRY *sso_param)(GLuint, GLenum, GLint), (APIENTRY *sso_gen)(GLsizei, GLuint *), (APIENTRY *sso_stages)(GLuint, GLbitfield, GLuint),
    (APIENTRY *sso_bind)(GLuint), (APIENTRY *sso_uni1i)(GLuint, GLint, GLint), (APIENTRY *sso_validate)(GLuint), (APIENTRY *sso_getiv)(GLuint, GLenum, GLint *),
    (APIENTRY *sso_log)(GLuint, GLsizei, GLsizei *, char *);
static GLuint vs_cpu_sep, vs_int_sep, fs_gen_sep[2];
static GLuint make_pipe(GLuint vsp, GLuint fsp);
/* the shaders' first lines (shaders/pica.*): GLSL 3.30; the fragment shader's specialization constants (all 0: generic) */
static const char *sso_ext(void) { return sso ? "#extension GL_ARB_separate_shader_objects : require\n" : ""; }
static void vs_header(char *h, size_t n) { snprintf(h, n, "#version 330 core\n%s#define UNROLL\n#define CLIP_Z(z, w) %s", sso_ext(), clip_z); }
static void fs_header(char *h, size_t n, int nd, const uint32_t *sc) {
    static const char *const names[NSC] = { "SC_ON", "SC_SRC0", "SC_SRC1", "SC_SRC2", "SC_SRC3", "SC_SRC4", "SC_SRC5",
        "SC_OPS0", "SC_OPS1", "SC_OPS2", "SC_OPS3", "SC_OPS4", "SC_OPS5", "SC_CMB0", "SC_CMB1", "SC_CMB2", "SC_CMB3", "SC_CMB4", "SC_CMB5",
        "SC_SCL0", "SC_SCL1", "SC_SCL2", "SC_SCL3", "SC_SCL4", "SC_SCL5", "SC_BUFCFG", "SC_ALPHA", "SC_TEXEN", "SC_LIGHT", "SC_ZBUF",
        "SC_LC0", "SC_LC1", "SC_LNUM", "SC_LPERM", "SC_LABS", "SC_LIN", "SC_LSCL", "SC_LCFG" };
    /* (DECODED: the packed colors and the tables taken apart here, draw_colors and lut_decode, 2026-12-22: Mesa 20.1 on the
       Switch ran 482 instructions for a pixel of Federation Force's commonest material, 256 now) */
    int k = snprintf(h, n, "#version 330 core\n%s#define UNROLL\n#define DECODED\n%s%sconst uint", sso_ext(), sc ? "#define SPECIALIZED\n" : "", nd ? "#define NO_FRAG_DEPTH\n" : "");
    for (int i = 0; i < NSC && k > 0 && (size_t)k < n; i++) k += snprintf(h + k, n - (size_t)k, "%s %s = 0x%Xu", i ? "," : "", names[i], sc ? sc[i] : 0u);
    if (k > 0 && (size_t)k < n) snprintf(h + k, n - (size_t)k, ";");
}
/* a program's uniform blocks and samplers, on the same binding points and units for every program here */
static void setup_program(GLuint p) {
    GLuint b = glGetUniformBlockIndex(p, "Draw"); if (b != GL_INVALID_INDEX) glUniformBlockBinding(p, b, 0);
    b = glGetUniformBlockIndex(p, "VsDraw"); if (b != GL_INVALID_INDEX) glUniformBlockBinding(p, b, 1);
    glUseProgram(p);
    static const char *const units[7] = { "tex0", "tex1", "tex2", "lut", "prog_buf", "attr_buf", "raw_buf" };
    for (int i = 0; i < 7; i++) { GLint loc = glGetUniformLocation(p, units[i]); if (loc >= 0) glUniform1i(loc, i); }
}
/* whether a combiner stage of this configuration reads the lighting's result (sources 1 and 2, in the operands its function
   uses). The games leave the lighting on for most of what does not: full-screen effects, copies, the interface. The driver
   on the Switch (Mesa 20.1) computed it all the same: 17.6 ms of the GPU a frame at 460 MHz in Samus Returns' play, half of
   it for nothing (2026-12-22, measured on the console). */
static int sc_lit(const uint32_t *sc) {
    static const uint8_t reads[16] = { 1, 3, 3, 3, 7, 3, 3, 3, 7, 7, 1, 1, 1, 1, 1, 1 };   /* comb3's operands, a bit each */
    for (int i = 0; i < 6; i++) {
        const uint32_t src = sc[1 + i], rgb = sc[13 + i] & 15, a = sc[13 + i] >> 16 & 15;
        const uint32_t used = reads[rgb] | (rgb == 7 ? 0u : a == 6 || a == 7 ? 1u : reads[a]) << 4;   /* (function 7 writes the alpha too) */
        for (int k = 0; k < 7; k++) {
            if (!(used >> k & 1)) continue;
            uint32_t s = src >> 4 * k & 15;
            if (!i && s == 15) s = src >> (k < 4 ? 8 : 24) & 15;   /* (the first stage's Previous: its third source) */
            if (s == 1 || s == 2) return 1;
        }
    }
    return 0;
}
static void sc_trim(uint32_t *sc) {
    static int off = -1; if (off < 0) off = getenv("PWR_GL_ALL_LIGHTING") != NULL;   /* (a test: as before) */
    if (sc[0] && sc[28] && !off && !sc_lit(sc)) { sc[28] = 0; memset(&sc[30], 0, 8 * sizeof *sc); }
}
/* The tables of a highlight that is black for every light of the draw (0x140 + 0x10 * light: the first, by table D0; + 1:
   the second, by D1 and the reflection's three) turned off: multiplied by black, they give nothing. 95 of 100 lights in
   Federation Force's missions have a black first highlight (2026-12-22), each pixel up to 8 lights. */
static void sc_black(uint32_t *sc) {
    static int off = -1; if (off < 0) off = getenv("PWR_GL_ALL_LIGHTING") != NULL;
    if (off) return;
    uint32_t c0 = 0, c1 = 0;
    for (uint32_t li = 0; li <= sc[32]; li++) { const uint32_t b = 0x140 + 0x10 * (sc[33] >> 4 * li & 7); c0 |= R(b); c1 |= R(b + 1); }
    uint32_t nib = 0;
    if (!(c0 & 0x0FF3FCFF)) { sc[31] |= 1u << 16; nib |= 0xFu; }
    if (!(c1 & 0x0FF3FCFF)) { sc[31] |= 1u << 17 | 7u << 20; nib |= 0xFFF00F0u; }
    for (int i = 34; i <= 36; i++) sc[i] &= ~nib;
}
/* the configuration pica.frag is specialized for (pica_vk.c draw_pkey's sc) */
static void draw_sc(uint32_t *sc) {
    static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 };
    sc[0] = 1;
    for (int i = 0; i < 6; i++) { sc[1 + i] = R(tb[i]) & 0x0FFF0FFF; sc[7 + i] = R(tb[i] + 1) & 0x777FFF; sc[13 + i] = R(tb[i] + 2) & 0x000F000F; sc[19 + i] = R(tb[i] + 4) & 0x00030003; }
    sc[25] = R(0x0E0) & 0x1FF07; sc[26] = R(0x104) & 0x71; sc[27] = pica_sc_texen();
    sc[28] = (R(0x08F) & 1) && !(R(0x1C6) & 1); sc[29] = R(0x06D) & 1;
    if (sc[28]) pica_sc_light(&sc[30]); else memset(&sc[30], 0, 8 * sizeof *sc);   /* the material's lighting setup (#37) */
    sc_trim(sc);
    if (sc[28]) sc_black(sc);
}
static uint64_t spec_key(const uint32_t *sc, int nd) {
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)nd;
    for (int i = 0; i < NSC; i++) h = mix64(h, sc[i]);
    return h | 1ull << 63;   /* (generic keys are 0 and 1) */
}

/* a translation's index by its key; with text, one is added (on the GX thread) */
static int gen_find(uint64_t key, const char *text, size_t len) {
    uint32_t j = (uint32_t)(key ^ key >> 32) & (2 * MAX_GEN - 1);
    for (; gen_hash[j]; j = (j + 1) & (2 * MAX_GEN - 1)) if (gens[gen_hash[j] - 1].key == key) return gen_hash[j] - 1;
    const int i = atomic_load(&ngen);
    if (!text) return -1;
    if (i >= MAX_GEN) {
        static int told; if (!told) { told = 1; fprintf(stderr, "pica_gl: the translation table is full (%d): new vertex shaders run in the interpreter\n", MAX_GEN); }
        return -1;
    }
    Gen *g = &gens[i];
    if (!(g->text = malloc(len + 1))) return -1;
    memcpy(g->text, text, len); g->text[len] = 0;
    g->key = key; g->sh = 0; atomic_store(&g->state, 0);
    gen_hash[j] = i + 1;
    atomic_store(&ngen, i + 1);
    return i;
}
static atomic_int jobs_queued, jobs_done;   /* (the start waits for the saved programs: pica_gl_init) */
/* The overlay's "PREPARING SHADERS" meter (pica_vk_preload_progress), from the renderer's start until the saved programs are
   made: its own shaders first (SP_INIT units: a compile 2, a link of the generic fragment shader 11, each about a third of a
   second on the Switch), then one unit for each saved program. The Switch showed a black screen for all of it (2026-12-21,
   the user: "it has a blank screen for quite a while before starting ... can you add a meter for that"). */
#define SP_INIT 28
static atomic_int sp_on, sp_done, sp_all, sp_saved;
static double sp_t0;
static void sp_step(int units) { atomic_fetch_add(&sp_done, units); }
int pica_gl_preload_progress(int *done, int *all) {
    if (!atomic_load(&sp_on) || prof_now() - sp_t0 < 500.0) return 0;
    const int saved = atomic_load(&sp_saved), made = atomic_load(&jobs_done);
    *all = atomic_load(&sp_all); *done = atomic_load(&sp_done) + (saved ? (made < saved ? made : saved) : 0);
    if (*done > *all) *done = *all;
    return *all > 0;
}
int pica_gl_preloading(void) { return atomic_load(&sp_on); }
int pica_gl_preload_each_start(void) { return !(get_program_binary && program_binary); }   /* (no binaries: at every start) */
static pthread_mutex_t made_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t made_cond = PTHREAD_COND_INITIALIZER;
void *pica_gl_compiler(void *);
static void compile_queue(int i) {
    static int started;
    atomic_fetch_add(&jobs_queued, 1);
    pthread_mutex_lock(&jq_lock);
    if (!started) { extern void *pica_gl_compiler(void *); pthread_t th; started = 1; if (!pthread_create(&th, NULL, pica_gl_compiler, NULL)) pthread_detach(th); }
    jq[jq_tail] = i; jq_tail = (jq_tail + 1) % (MAX_PROG + 1);
    pthread_cond_signal(&jq_cond); pthread_mutex_unlock(&jq_lock);
}
/* a program's index (vertex shader, fragment key), added and queued when new (GX thread); -1 when the table is full */
static int prog_find(uint32_t vs, uint64_t fs, int nd, const uint32_t *sc, int add) {
    const uint64_t k = mix64(mix64(0x9E3779B97F4A7C15ull, vs), fs);
    uint32_t j = (uint32_t)(k ^ k >> 32) & (2 * MAX_PROG - 1);
    for (; prog_hash[j]; j = (j + 1) & (2 * MAX_PROG - 1)) { const Prog *p = &progs[prog_hash[j] - 1]; if (p->vs == vs && p->fs == fs) return prog_hash[j] - 1; }
    const int i = atomic_load(&nprog);
    if (!add || atomic_load(&compiler_dead)) return -1;
    if (i >= MAX_PROG) {
        static int told; if (!told) { told = 1; fprintf(stderr, "pica_gl: the program table is full (%d): new effects draw with their generic program\n", MAX_PROG); }
        return -1;
    }
    Prog *p = &progs[i];
    p->vs = vs; p->fs = fs; p->nd = nd; p->spec = sc != NULL; if (sc) memcpy(p->sc, sc, sizeof p->sc); else memset(p->sc, 0, sizeof p->sc);
    p->prog = 0; p->done = NULL; p->bin = NULL; p->bin_len = 0; p->bin_fmt = 0; atomic_store(&p->used, 0); atomic_store(&p->state, 0);
    prog_hash[j] = i + 1;
    atomic_store(&nprog, i + 1);
    return i;
}
/* the program for (vertex shader, fragment key) if it can be used now; asked for when new */
static GLuint prog_ready(uint32_t vs, uint64_t fs, int nd, const uint32_t *sc) {
    static uint32_t last_vs = UINT32_MAX; static uint64_t last_fs; static int last_i = -1;   /* consecutive draws mostly share one */
    int i;
    if (last_i >= 0 && last_vs == vs && last_fs == fs) i = last_i;
    else {
        const int n = atomic_load(&nprog);
        i = prog_find(vs, fs, nd, sc, 1);
        if (i < 0) return 0;
        if (i == n) compile_queue(i);   /* new */
        last_vs = vs; last_fs = fs; last_i = i;
    }
    Prog *p = &progs[i];
    atomic_store_explicit(&p->used, ++use_clock, memory_order_relaxed);
    int st = atomic_load(&p->state);
    if (st == 1) {   /* made: usable here once its fence has signaled */
        const GLenum r = glClientWaitSync(p->done, 0, 0);
        if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) return 0;
        glDeleteSync(p->done); p->done = NULL; atomic_store(&p->state, 2); st = 2;
    }
    if (st != 2) return 0;
    if (sso && !p->pipe) p->pipe = make_pipe(p->vsp, p->fsp);   /* (this context's: made at its first draw) */
    return sso ? p->pipe : p->prog;
}
/* the current registers' translation (made when new), -1 when there is none (the interpreter then) */
static int gen_current(void) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_VSGEN") != NULL;
    if (off || atomic_load(&compiler_dead)) return -1;
    const uint64_t key = pica_vsgen_key();
    static uint64_t last_key; static int last = -2;
    if (last != -2 && last_key == key) return last >= 0 && atomic_load(&gens[last].state) >= 0 ? last : -1;
    int i = gen_find(key, NULL, 0);
    if (i < 0) {
        const char *t; size_t n;
        if (pica_vsgen_glsl(clip_z, &t, &n)) { g_vsgen_failed++; i = -1; }
        else {
            static int dump = -1; if (dump < 0) dump = getenv("PWR_GL_DUMPVS") != NULL;   /* each translation to vs_<key>.vert */
            if (dump) { char fn[48]; snprintf(fn, sizeof fn, "vs_%016llx.vert", (unsigned long long)key); FILE *f = fopen(fn, "wb"); if (f) { fwrite(t, 1, n, f); fclose(f); } }
            i = gen_find(key, t, n);
        }
    }
    last_key = key; last = i;
    return i >= 0 && atomic_load(&gens[i].state) >= 0 ? i : -1;
}

/* (last use, index) pairs: the most recently used first, the rest (unused in this run) in the file's order */
static int keep_cmp(const void *a, const void *b) {
    const uint64_t *x = a, *y = b;
    if (x[0] != y[0]) return x[0] > y[0] ? -1 : 1;
    return x[1] < y[1] ? -1 : x[1] > y[1];
}
/* writes pwr_gl_programs.bin: the translations the kept programs use, then those programs (the CACHE_KEEP most recently
   used of those made: their shaders' keys and their binaries) */
static void cache_save(void) {
    if (!preload_on) return;
    pthread_mutex_lock(&save_lock);
    atomic_store(&cache_dirty, 0);
    const int np = atomic_load(&nprog), ng = atomic_load(&ngen);   /* (in this order: every program below np has its translation below ng) */
    uint64_t (*ord)[2] = malloc((size_t)(np ? np : 1) * sizeof *ord); unsigned char *gen_kept = calloc((size_t)(ng ? ng : 1), 1);
    char tmp[64]; snprintf(tmp, sizeof tmp, "%s.tmp", cache_file);
    FILE *f = ord && gen_kept ? fopen(tmp, "wb") : NULL;
    if (!f) { free(ord); free(gen_kept); pthread_mutex_unlock(&save_lock); return; }
    uint32_t nk = 0;   /* (the uses read once, as the GX thread goes on stamping them; those not made yet too: closed while the
                          saved ones were being made, the file had kept only the ones made so far, 2026-12-22) */
    for (int i = 0; i < np; i++) if (atomic_load(&progs[i].state) >= 0) { ord[nk][0] = atomic_load_explicit(&progs[i].used, memory_order_relaxed); ord[nk][1] = (uint64_t)i; nk++; }
    qsort(ord, nk, sizeof *ord, keep_cmp);
    if (nk > CACHE_KEEP) nk = CACHE_KEEP;
    for (uint32_t k = 0; k < nk; k++) { const uint32_t vs = progs[ord[k][1]].vs; if (vs >= VS_GEN && vs - VS_GEN < (uint32_t)ng) gen_kept[vs - VS_GEN] = 1; }
    uint32_t n = 0;
    fwrite(CACHE_MAGIC, 1, 8, f); fwrite(cache_stamp, 1, sizeof cache_stamp, f);
    for (int i = 0; i < ng; i++) n += gen_kept[i] && gens[i].text && atomic_load(&gens[i].state) >= 0;
    fwrite(&n, 4, 1, f);
    for (int i = 0; i < ng; i++) {
        const Gen *g = &gens[i];
        if (!gen_kept[i] || !g->text || atomic_load(&gens[i].state) < 0) continue;
        const uint32_t len = (uint32_t)strlen(g->text);
        fwrite(&g->key, 8, 1, f); fwrite(&len, 4, 1, f); fwrite(g->text, 1, len, f);
    }
    n = nk;
    fwrite(&n, 4, 1, f);
    for (uint32_t k = 0; k < nk; k++) {
        Prog *p = &progs[ord[k][1]];
        const uint32_t kind = p->vs >= VS_GEN ? VS_GEN : p->vs, nd = (uint32_t)p->nd, spec = (uint32_t)p->spec, fmt = (uint32_t)p->bin_fmt, len = p->bin ? (uint32_t)p->bin_len : 0;
        const uint64_t vkey = p->vs >= VS_GEN ? gens[p->vs - VS_GEN].key : 0;
        fwrite(&kind, 4, 1, f); fwrite(&vkey, 8, 1, f); fwrite(&p->fs, 8, 1, f); fwrite(&nd, 4, 1, f); fwrite(&spec, 4, 1, f);
        fwrite(p->sc, 4, NSC, f); fwrite(&fmt, 4, 1, f); fwrite(&len, 4, 1, f); if (len) fwrite(p->bin, 1, len, f);
    }
    const int ok = !ferror(f); fclose(f);
    if (ok) rt_replace_file(tmp, cache_file); else remove(tmp);
    free(ord); free(gen_kept);
    pthread_mutex_unlock(&save_lock);
}
/* at exit (main thread): what the compiles made since the last save */
void pica_gl_saves_wait(void) { if (state == 1 && atomic_load(&cache_dirty)) cache_save(); }
/* at the start (GX thread): the last run's translations and programs, queued to be made again now */
/* how many programs the saved file holds (for the meter, before the renderer's own shaders: cache_load, which needs them, may
   take fewer: those of another build or driver are left out) */
static int cache_count(void) {
    FILE *f = fopen(cache_file, "rb");
    if (!f) return 0;
    char magic[8]; uint32_t n = 0, np = 0; int ok = fread(magic, 1, 8, f) == 8 && !memcmp(magic, CACHE_MAGIC, 8) && !fseek(f, (long)sizeof cache_stamp, SEEK_CUR) &&
                                                fread(&n, 4, 1, f) == 1 && n <= MAX_GEN;
    for (uint32_t i = 0; ok && i < n; i++) { uint64_t key; uint32_t len; ok = fread(&key, 8, 1, f) == 1 && fread(&len, 4, 1, f) == 1 && len <= (1u << 22) && !fseek(f, (long)len, SEEK_CUR); }
    if (ok && fread(&np, 4, 1, f) != 1) np = 0;
    fclose(f);
    return ok && np <= MAX_PROG ? (int)np : 0;
}
static void cache_load(void) {
    FILE *f = fopen(cache_file, "rb");
    if (!f) return;
    char magic[8], stamp[sizeof cache_stamp]; uint32_t n = 0; int ok = 1, nv = 0, np = 0, nb = 0;
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, CACHE_MAGIC, 8) || fread(stamp, 1, sizeof stamp, f) != sizeof stamp ||
        (memcmp(stamp, cache_stamp, sizeof stamp) && !(cache_file_lists_only() && !strstr(stamp, "|sso")))) {
        fprintf(stderr, "pica_gl: %s is from another build or graphics driver: programs are made when needed and saved again\n", cache_file);
        fclose(f); return;
    }
    const double t0 = prof_now();
    if (fread(&n, 4, 1, f) != 1 || n > MAX_GEN) ok = 0;
    for (uint32_t i = 0; ok && i < n; i++) {
        uint64_t key; uint32_t len;
        if (fread(&key, 8, 1, f) != 1 || fread(&len, 4, 1, f) != 1 || len > (1u << 22)) { ok = 0; break; }
        char *t = malloc(len + 1);
        if (!t || fread(t, 1, len, f) != len) { free(t); ok = 0; break; }
        if (gen_find(key, t, len) >= 0) nv++;
        free(t);
    }
    if (ok && (fread(&n, 4, 1, f) != 1 || n > MAX_PROG)) ok = 0;
    for (uint32_t i = 0; ok && i < n; i++) {
        uint32_t kind, nd, spec, fmt, len, sc[NSC]; uint64_t vkey, fs;
        if (fread(&kind, 4, 1, f) != 1 || fread(&vkey, 8, 1, f) != 1 || fread(&fs, 8, 1, f) != 1 || fread(&nd, 4, 1, f) != 1 || fread(&spec, 4, 1, f) != 1 ||
            fread(sc, 4, NSC, f) != NSC || fread(&fmt, 4, 1, f) != 1 || fread(&len, 4, 1, f) != 1 || len > (1u << 26)) { ok = 0; break; }
        void *bin = NULL;
        if (len && (!(bin = malloc(len)) || fread(bin, 1, len, f) != len)) { free(bin); ok = 0; break; }
        uint32_t vs = kind;
        if (kind == VS_GEN) { const int g = gen_find(vkey, NULL, 0); if (g < 0) { free(bin); continue; } vs = VS_GEN + (uint32_t)g; }
        else if (kind != VS_CPU && kind != VS_INTERP) { free(bin); continue; }
        if ((kind == VS_CPU) == (gpu_vs != 0)) { free(bin); continue; }   /* the other mode's: left out (and out of the next save) */
        if (spec) { sc_trim(sc); fs = spec_key(sc, (int)nd & 1); }   /* (lists saved before sc_trim) */
        const int j = prog_find(vs, fs, (int)nd & 1, spec ? sc : NULL, 1);
        if (j < 0 || j != atomic_load(&nprog) - 1) { free(bin); continue; }
        Prog *p = &progs[j];
        p->bin = bin; p->bin_len = (GLsizei)len; p->bin_fmt = (GLenum)fmt;
        compile_queue(j); np++; nb += bin != NULL;
    }
    fclose(f);
    fprintf(stderr, "pica_gl: %s: %d translations, %d programs (%d binaries) queued (%.0f ms)%s\n", cache_file, nv, np, nb, prof_now() - t0, ok ? "" : ", the rest unreadable");
}

static int link_locked(void) { static int on = -1; if (on < 0) on = getenv("PWR_GL_LINK_LOCKED") != NULL; return on; }
/* setup_program for a separable program: its uniforms set without making it current (glProgramUniform1i) */
static void setup_sep(GLuint p) {
    GLuint b = glGetUniformBlockIndex(p, "Draw"); if (b != GL_INVALID_INDEX) glUniformBlockBinding(p, b, 0);
    b = glGetUniformBlockIndex(p, "VsDraw"); if (b != GL_INVALID_INDEX) glUniformBlockBinding(p, b, 1);
    static const char *const units[7] = { "tex0", "tex1", "tex2", "lut", "prog_buf", "attr_buf", "raw_buf" };
    for (int i = 0; i < 7; i++) { GLint loc = glGetUniformLocation(p, units[i]); if (loc >= 0) { PICA_GL_HOLD(); sso_uni1i(p, loc, i); } }
}
/* a separable program of one compiled shader (0 when it fails: the log says why) */
static GLuint sep_link(GLuint sh, const char *what) {
    if (!sh) return 0;
    GLuint p = glCreateProgram();
    { PICA_GL_HOLD(); sso_param(p, 0x8258 /* GL_PROGRAM_SEPARABLE */, GL_TRUE); }
    glAttachShader(p, sh);
#ifdef __SWITCH__
    if (link_locked()) glLinkProgram(p); else (rf_glLinkProgram)(p);   /* (unlocked, as the pairs' links below) */
#else
    glLinkProgram(p);
#endif
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = ""; glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "pica_gl: the separable %s program failed: %s\n", what, log);
        glDeleteProgram(p); return 0;
    }
    setup_sep(p);
    return p;
}
/* a program pipeline of a vertex and a fragment program (GX worker: its context's own); the first few that do not
   validate are logged with the driver's words */
static GLuint make_pipe(GLuint vsp, GLuint fsp) {
    if (!vsp || !fsp) return 0;
    PICA_GL_HOLD();
    GLuint pipe = 0; sso_gen(1, &pipe);
    if (!pipe) return 0;
    sso_stages(pipe, 0x00000001 /* GL_VERTEX_SHADER_BIT */, vsp);
    sso_stages(pipe, 0x00000002 /* GL_FRAGMENT_SHADER_BIT */, fsp);
    static int checked;
    if (checked < 64) {
        checked++; sso_validate(pipe);
        GLint ok = 0; sso_getiv(pipe, 0x8B83 /* GL_VALIDATE_STATUS */, &ok);
        static int told;
        if (!ok && told++ < 6) { char log[512] = ""; if (sso_log) sso_log(pipe, sizeof log, NULL, log); fprintf(stderr, "pica_gl: a program pipeline (vertex %u, fragment %u) does not validate: %s\n", vsp, fsp, log); }
    }
    return pipe;
}
/* the compile thread: makes each queued program, from its binary if it has one (no compiling), else from its shaders
   (compiled once each, kept for the next programs), and saves the cache when idle (at most every 5 s) */
static atomic_int compiler_stop, compiler_busy;   /* (busy: programs being made) */
void pica_gl_compiler_stop(void) {   /* the program ends: no shader is being made while the contexts go */
    atomic_store(&compiler_stop, 1);
    for (int i = 0; i < 400 && atomic_load(&compiler_busy) > 0; i++) { struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL); }
}
/* a shader several threads may want at once: 1 when this one is to make it (then shader_made), 0 when it is there */
static int shader_claim(atomic_int *st) {
    pthread_mutex_lock(&made_lock);
    while (atomic_load(st) == 2) pthread_cond_wait(&made_cond, &made_lock);
    const int mine = atomic_load(st) == 0;
    if (mine) atomic_store(st, 2);
    pthread_mutex_unlock(&made_lock);
    return mine;
}
static void shader_made(atomic_int *st, int ok) {
    pthread_mutex_lock(&made_lock); atomic_store(st, ok ? 1 : -1); pthread_cond_broadcast(&made_cond); pthread_mutex_unlock(&made_lock);
}
static struct FsMade { uint64_t key; GLuint sh; atomic_int st; } fsc[4096]; static int nfsc;   /* fragment shaders by key (made_lock) */
static struct FsMade *fs_place(uint64_t key) {
    pthread_mutex_lock(&made_lock);
    int k = 0; while (k < nfsc && fsc[k].key != key) k++;
    if (k == nfsc && nfsc < (int)(sizeof fsc / sizeof *fsc)) { fsc[k].key = key; fsc[k].sh = 0; atomic_store(&fsc[k].st, 0); nfsc++; }
    pthread_mutex_unlock(&made_lock);
    return k < (int)(sizeof fsc / sizeof *fsc) ? &fsc[k] : NULL;
}
void *pica_gl_compiler(void *arg) {   /* arg: 0, or a helper's number at the start (the Switch: three make the saved programs) */
    const int helper = (int)(intptr_t)arg;
#ifdef __SWITCH__
    if (helper) { extern int vgl_compiler_bind_more(int i); if (vgl_compiler_bind_more(helper - 1)) return NULL; }
    else
#endif
    if (vgl_compiler_bind()) {
        fprintf(stderr, "pica_gl: no context for the program compiles: the generic programs stay\n");
        atomic_store(&compiler_dead, 1); return NULL;
    }
    k_background_thread();   /* draws use the generic programs until theirs are ready */
#ifdef __SWITCH__
    { extern void rf_nx_sample_me(const char *name); rf_nx_sample_me(helper == 1 ? "compile1" : helper ? "compile2" : "compile0"); }
#endif
    static int trace = -1; if (trace < 0) trace = getenv("PWR_VSGEN_TRACE") != NULL;
    const int binaries = get_program_binary && program_binary && program_parameteri;
    double last_save = prof_now();
    for (int first = 1;; first = 0) {
        if (!first) atomic_fetch_sub(&compiler_busy, 1);
        pthread_mutex_lock(&jq_lock);
        while (jq_head == jq_tail || atomic_load(&compiler_stop)) {
            if (atomic_load(&compiler_stop) || helper) { pthread_mutex_unlock(&jq_lock); return NULL; }   /* (its context stays: the driver's are not taken down while others draw) */
            if (atomic_load(&cache_dirty) && prof_now() - last_save >= 5000.0) {   /* idle: the cache saved */
                pthread_mutex_unlock(&jq_lock); cache_save(); last_save = prof_now(); pthread_mutex_lock(&jq_lock); continue;
            }
            if (atomic_load(&cache_dirty)) {   /* wait out the 5 s, or a new job */
                struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1;
                pthread_cond_timedwait(&jq_cond, &jq_lock, &ts);
            } else pthread_cond_wait(&jq_cond, &jq_lock);
        }
        const int i = jq[jq_head]; jq_head = (jq_head + 1) % (MAX_PROG + 1);
        atomic_fetch_add(&compiler_busy, 1);
        pthread_mutex_unlock(&jq_lock);
        Prog *p = &progs[i];
        const double t0 = prof_now();
        GLuint prog = 0; int from_bin = 0, made = 0;
        if (sso) {   /* the pair's two programs, each made once (a translation's with its first pair, a specialization's too) */
            GLuint vsp = p->vs == VS_CPU ? vs_cpu_sep : p->vs == VS_INTERP ? vs_int_sep : 0;
            if (p->vs >= VS_GEN) {
                Gen *g = &gens[p->vs - VS_GEN];
                if (shader_claim(&g->state)) {
                    g->sh = rf_gl_shader("translated", GL_VERTEX_SHADER, NULL, g->text);
                    g->prog = sep_link(g->sh, "translated vertex");
                    if (g->sh) { glDeleteShader(g->sh); g->sh = 0; }
                    if (!g->prog && getenv("PWR_GL_DEBUG")) fprintf(stderr, "%s\n", g->text);
                    if (g->prog) g_vsgen_compiled++; else g_vsgen_failed++;
                    shader_made(&g->state, g->prog != 0);
                }
                vsp = g->prog;
            }
            GLuint fsp = !p->spec ? fs_gen_sep[p->nd] : 0;
            if (p->spec) {
                struct FsMade *m = fs_place(p->fs);
                if (m && !shader_claim(&m->st)) fsp = m->sh;
                else {
                    char header[2048]; fs_header(header, sizeof header, p->nd, p->sc);
                    const GLuint sh = rf_gl_shader_loc("pica (specialized)", GL_FRAGMENT_SHADER, header, pica_frag);
                    fsp = sep_link(sh, "specialized fragment");
                    if (sh) glDeleteShader(sh);
                    if (m) { m->sh = fsp; shader_made(&m->st, fsp != 0); }
                }
            }
            if (vsp && fsp) { p->vsp = vsp; p->fsp = fsp; made = 1; }
        }
        if (!sso && p->bin && program_binary) {
            prog = glCreateProgram();
            program_binary(prog, p->bin_fmt, p->bin, p->bin_len);
            GLint ok = 0; glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            if (ok) from_bin = 1; else { glDeleteProgram(prog); prog = 0; }   /* (another driver's: made from its shaders) */
        }
        if (!sso && !prog) {
            GLuint vs = p->vs == VS_CPU ? vs_cpu_sh : p->vs == VS_INTERP ? vs_int_sh : 0;
            if (p->vs >= VS_GEN) {   /* a translation: compiled with its first program */
                Gen *g = &gens[p->vs - VS_GEN];
                if (shader_claim(&g->state)) {
                    g->sh = rf_gl_shader("translated", GL_VERTEX_SHADER, NULL, g->text);
                    if (!g->sh && getenv("PWR_GL_DEBUG")) fprintf(stderr, "%s\n", g->text);
                    if (g->sh) g_vsgen_compiled++; else g_vsgen_failed++;
                    shader_made(&g->state, g->sh != 0);
                }
                vs = g->sh;
            }
            GLuint fs = !p->spec ? fs_gen_sh[p->nd] : 0;
            if (p->spec) {
                struct FsMade *m = fs_place(p->fs);
                if (m && !shader_claim(&m->st)) fs = m->sh;
                else {
                    char header[2048]; fs_header(header, sizeof header, p->nd, p->sc);
                    fs = rf_gl_shader("pica (specialized)", GL_FRAGMENT_SHADER, header, pica_frag);
                    if (m) { m->sh = fs; shader_made(&m->st, fs != 0); }
                }
            }
            if (vs && fs) {
                prog = glCreateProgram();
                glAttachShader(prog, vs); glAttachShader(prog, fs);
                if (binaries) program_parameteri(prog, 0x8257 /* GL_PROGRAM_BINARY_RETRIEVABLE_HINT */, GL_TRUE);
#ifdef __SWITCH__
                /* the link without OpenGL's lock (rf_gl_lock.h): its work is Mesa's linker and nouveau's code generator,
                   no state of the driver's the other contexts use (the code goes to the GPU at the program's first draw, on
                   the GX worker, locked). Held, each new program stopped every draw ~0.28 s: the frame drops when a shot
                   first hit an enemy or a block (2026-12-21). PWR_GL_LINK_LOCKED=1: held, as before. */
                if (link_locked()) glLinkProgram(prog); else (rf_glLinkProgram)(prog);
#else
                glLinkProgram(prog);
#endif
                GLint ok = 0; glGetProgramiv(prog, GL_LINK_STATUS, &ok);
                if (!ok) {
                    char log[1024] = ""; glGetProgramInfoLog(prog, sizeof log, NULL, log);
                    fprintf(stderr, "pica_gl: program (vertex %u, fragment %016llx) failed: %s\n", p->vs, (unsigned long long)p->fs, log);
                    glDeleteProgram(prog); prog = 0;
                } else if (binaries) {   /* kept for the next start */
                    GLint len = 0; glGetProgramiv(prog, 0x8741 /* GL_PROGRAM_BINARY_LENGTH */, &len);
                    void *bin = len > 0 ? malloc((size_t)len) : NULL; GLenum fmt = 0; GLsizei got = 0;
                    if (bin) get_program_binary(prog, len, &got, &fmt, bin);
                    pthread_mutex_lock(&save_lock);
                    free(p->bin); p->bin = got > 0 ? bin : NULL; p->bin_len = got; p->bin_fmt = fmt;
                    pthread_mutex_unlock(&save_lock);
                    if (got <= 0) free(bin);
                }
            }
        }
        if (sso ? made : prog != 0) {
            if (!sso) { setup_program(prog); p->prog = prog; }
            p->done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0); glFlush();
            atomic_fetch_add(&nlinked, 1);
            if (!from_bin) atomic_store(&cache_dirty, 1);
            atomic_store(&p->state, 1);
        } else atomic_store(&p->state, -1);
        atomic_fetch_add(&jobs_done, 1);
        if (trace) fprintf(stderr, "pica_gl: program %d (vertex %u, %s fragment) %s in %.1f ms\n", i, p->vs, p->spec ? "specialized" : "generic",
                           !prog ? "failed" : from_bin ? "loaded" : "made", prof_now() - t0);
    }
    return NULL;
}

/* ---------------- start ---------------- */
static void APIENTRY gl_debug(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message, const void *user) {
    (void)source; (void)id; (void)length; (void)user;
    if (severity != 0x826B /* notification */) fprintf(stderr, "pica_gl: OpenGL says (type %#x): %s\n", type, message);
}

/* The depth a fragment gets from clip-space z = clip_z (GLSL text), w = 1: gl_FragCoord.z, read back from a float target;
   -1 when the test cannot run. pica.frag takes gl_FragCoord.z for the depth (its fog's and its depth write): with
   glClipControl's Vulkan range it must be z/w itself. Intel's HD 4600 (OpenGL 4.3, driver 20.19.15.5171, #57) lists
   ARB_clip_control, and its 3D had fog thickest nearest: every model yellow in the opening, the far background as it
   should be. That is what a driver that keeps OpenGL's range would show: the depth (z/w + 1) / 2, too deep by
   (1 - z/w) / 2, which only the nearest show much. */
static float clip_depth_probe(const char *clip_z) {
    char vs[256];
    snprintf(vs, sizeof vs, "#version 330 core\nvoid main() { vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)) * 4.0 - 1.0;"
             " gl_Position = vec4(p, %s, 1.0); }\n", clip_z);
    static const char fs[] = "#version 330 core\nout vec4 o;\nvoid main() { o = vec4(gl_FragCoord.z); }\n";
    GLuint prog = rf_gl_program("depth test", NULL, vs, fs);
    if (!prog) return -1;
    GLint vp[4]; glGetIntegerv(GL_VIEWPORT, vp);
    GLuint tex = 0, fbo = 0, va = 0; float z = -1;
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 4, 4, 0, GL_RED, GL_FLOAT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        glGenVertexArrays(1, &va); glBindVertexArray(va);   /* (no attributes: the core profile still wants one bound) */
        glViewport(0, 0, 4, 4);
        glUseProgram(prog); glDrawArrays(GL_TRIANGLES, 0, 3);   /* one triangle over the whole target */
        glReadPixels(1, 1, 1, 1, GL_RED, GL_FLOAT, &z);
        glUseProgram(0); glBindVertexArray(0); glDeleteVertexArrays(1, &va);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0); glDeleteFramebuffers(1, &fbo);
    glBindTexture(GL_TEXTURE_2D, 0); glDeleteTextures(1, &tex);
    glDeleteProgram(prog); glViewport(vp[0], vp[1], vp[2], vp[3]);
    if (glGetError() != GL_NO_ERROR) z = -1;
    return z;
}

int pica_gl_init(void) {
    if (state >= 0) return state == 1 ? 0 : -1;
    state = 0;
    if (vgl_renderer_bind()) { fprintf(stderr, "pica_gl: no context for the renderer\n"); return -1; }
    owner = pthread_self();
    if (preload_on && !getenv("PWR_NO_PRELOAD")) {   /* the meter's whole: the saved programs counted (cache_load takes them later) */
        sp_t0 = prof_now(); atomic_store(&sp_done, 0); atomic_store(&sp_all, SP_INIT + cache_count()); atomic_store(&sp_on, 1);
    }
    prof_on = getenv("PWR_GL_PROF") != NULL;
    if (getenv("PWR_GL_DEBUG")) {
        typedef void (APIENTRY *Callback)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar *, const void *);
        void (APIENTRY *set)(Callback, const void *) = (void (APIENTRY *)(Callback, const void *))SDL_GL_GetProcAddress("glDebugMessageCallback");
        if (set) { glEnable(0x92E0); glEnable(0x8242); set(gl_debug, NULL); }
    }
    /* Vulkan's depth range where the driver has glClipControl (4.5, or ARB_clip_control): z/w is the depth as it is */
    void (APIENTRY *clip_control)(GLenum, GLenum) = NULL;
    if (rf_gl_version() >= 45 || rf_gl_has("GL_ARB_clip_control"))
        clip_control = (void (APIENTRY *)(GLenum, GLenum))SDL_GL_GetProcAddress("glClipControl");
    if (clip_control) clip_control(0x8CA1 /* GL_LOWER_LEFT */, 0x935F /* GL_ZERO_TO_ONE */);
    if (clip_control) {   /* ...if the depth follows it (clip_depth_probe); PWR_GL_CLIP_CONTROL=0 or 1: without it, or with it untested */
        const char *force = getenv("PWR_GL_CLIP_CONTROL");
        const float z = force ? -1 : clip_depth_probe("0.25");
        if (force ? !atoi(force) : z >= 0 && fabsf(z - 0.25f) > 0.01f) {
            clip_control(0x8CA1 /* GL_LOWER_LEFT */, 0x935E /* GL_NEGATIVE_ONE_TO_ONE */);
            clip_control = NULL;
            const float z2 = force ? -1 : clip_depth_probe("-0.5");   /* OpenGL's range: clip z -0.5 is depth 0.25 */
            if (!force) fprintf(stderr, "pica_gl: glClipControl: a test point's depth was %.3f, not 0.250: OpenGL's depth range instead (%.3f)\n", z, z2);
        } else if (z < 0 && !force) fprintf(stderr, "pica_gl: glClipControl: its depth could not be tested\n");
    }
    bc7_ok = (rf_gl_version() >= 42 || rf_gl_has("GL_ARB_texture_compression_bptc") || rf_gl_has("GL_EXT_texture_compression_bptc")) && !getenv("PWR_NO_BC7");
    if (bc7_ok) rf_textures_accept_bc7();
    if (rf_gl_version() >= 46 || rf_gl_has("GL_EXT_texture_filter_anisotropic") || rf_gl_has("GL_ARB_texture_filter_anisotropic")) {
        GLint most = 1; glGetIntegerv(0x84FF /* GL_MAX_TEXTURE_MAX_ANISOTROPY */, &most); max_aniso = most > 1 ? (float)most : 1;
    }
    sampler_parameterfv = (void (APIENTRY *)(GLuint, GLenum, const GLfloat *))SDL_GL_GetProcAddress("glSamplerParameterfv");
    if (rf_gl_version() >= 41 || rf_gl_has("GL_ARB_get_program_binary")) {
        GLint formats = 0; glGetIntegerv(0x87FE /* GL_NUM_PROGRAM_BINARY_FORMATS */, &formats);
        if (formats > 0) {
            get_program_binary = (void (APIENTRY *)(GLuint, GLsizei, GLsizei *, GLenum *, void *))SDL_GL_GetProcAddress("glGetProgramBinary");
            program_binary = (void (APIENTRY *)(GLuint, GLenum, const void *, GLsizei))SDL_GL_GetProcAddress("glProgramBinary");
            program_parameteri = (void (APIENTRY *)(GLuint, GLenum, GLint))SDL_GL_GetProcAddress("glProgramParameteri");
        }
    }
    clip_z = clip_control ? "(z)" : "(2.0 * (z) - (w))";
    spec_on = getenv("PWR_VK_NOSPEC") == NULL;
#ifdef __SWITCH__
    if (gl_gpu_wanted() && !getenv("PWR_GL_NO_SSO") && (rf_gl_version() >= 41 || rf_gl_has("GL_ARB_separate_shader_objects"))) {
        sso_param = (void (APIENTRY *)(GLuint, GLenum, GLint))SDL_GL_GetProcAddress("glProgramParameteri");
        sso_gen = (void (APIENTRY *)(GLsizei, GLuint *))SDL_GL_GetProcAddress("glGenProgramPipelines");
        sso_stages = (void (APIENTRY *)(GLuint, GLbitfield, GLuint))SDL_GL_GetProcAddress("glUseProgramStages");
        sso_bind = (void (APIENTRY *)(GLuint))SDL_GL_GetProcAddress("glBindProgramPipeline");
        sso_uni1i = (void (APIENTRY *)(GLuint, GLint, GLint))SDL_GL_GetProcAddress("glProgramUniform1i");
        sso_validate = (void (APIENTRY *)(GLuint))SDL_GL_GetProcAddress("glValidateProgramPipeline");
        sso_getiv = (void (APIENTRY *)(GLuint, GLenum, GLint *))SDL_GL_GetProcAddress("glGetProgramPipelineiv");
        sso_log = (void (APIENTRY *)(GLuint, GLsizei, GLsizei *, char *))SDL_GL_GetProcAddress("glGetProgramPipelineInfoLog");
        sso = sso_param && sso_gen && sso_stages && sso_bind && sso_uni1i && sso_validate && sso_getiv;
        if (sso) { pica_vsgen_gl_sso = 1; cache_file = "pwr_gl_programs_sso.bin"; }
        fprintf(stderr, "pica_gl: the vertex shaders on the GPU, %s\n", sso ? "each stage a program of its own (program pipelines)" : "linked in pairs (no separable programs here)");
    }
#endif
    {   /* the shaders every program shares (kept for the compile thread's), and the programs with the generic fragment shader */
        char header[2048];
        for (int nd = 0; nd < 2; nd++) {
            fs_header(header, sizeof header, nd, NULL);
            if (!(fs_gen_sh[nd] = (sso ? rf_gl_shader_loc : rf_gl_shader)(nd ? "pica (no depth write)" : "pica", GL_FRAGMENT_SHADER, header, pica_frag))) { atomic_store(&sp_on, 0); return -1; }
            sp_step(2);
        }
        vs_header(header, sizeof header);
        vs_cpu_sh = (sso ? rf_gl_shader_loc : rf_gl_shader)("pica", GL_VERTEX_SHADER, header, pica_vert);
        sp_step(2);
#ifdef __SWITCH__
        /* (the interpreter only with the vertex shaders on the GPU: linked in pairs with the generic fragment shader it held
           the start 3.5 s each on the console, 2026-12-21) */
        vs_int_sh = gl_gpu_wanted() ? (sso ? rf_gl_shader_loc : rf_gl_shader)("pica_vs", GL_VERTEX_SHADER, header, pica_vs_vert) : 0;
#else
        vs_int_sh = rf_gl_shader("pica_vs", GL_VERTEX_SHADER, header, pica_vs_vert);
#endif
        if (!vs_cpu_sh) return -1;
        if (sso) {   /* each shader a program, the generic pairs as pipelines (prog_cpu, prog_interp) */
            vs_cpu_sep = sep_link(vs_cpu_sh, "pica.vert"); vs_int_sep = sep_link(vs_int_sh, "interpreter");
            for (int nd = 0; nd < 2; nd++) {
                fs_gen_sep[nd] = sep_link(fs_gen_sh[nd], "generic fragment");
                sp_step(11);
                prog_cpu[nd] = make_pipe(vs_cpu_sep, fs_gen_sep[nd]);
                prog_interp[nd] = make_pipe(vs_int_sep, fs_gen_sep[nd]);
            }
            if (!prog_cpu[0] || !prog_cpu[1] || !prog_interp[0] || !prog_interp[1]) {   /* (the driver would not: in pairs, as before) */
                fprintf(stderr, "pica_gl: separable programs could not be made: linked in pairs instead\n");
                sso = 0; pica_vsgen_gl_sso = 0; cache_file = "pwr_gl_programs.bin";
                prog_cpu[0] = prog_cpu[1] = prog_interp[0] = prog_interp[1] = 0;
            }
        }
        for (int nd = 0; nd < 2 && !sso; nd++) {
            if (!(prog_cpu[nd] = rf_gl_link("pica", vs_cpu_sh, fs_gen_sh[nd]))) { atomic_store(&sp_on, 0); return -1; }
            sp_step(11);
            setup_program(prog_cpu[nd]);
            if (vs_int_sh && (prog_interp[nd] = rf_gl_link("pica_vs", vs_int_sh, fs_gen_sh[nd]))) setup_program(prog_interp[nd]);
        }
#ifdef __SWITCH__
        /* the vertex shaders on the GPU (gl_gpu_wanted): from 2026-12-19 on the CPU, as in Eden they drew torn shapes and
           compiling one held the game for seconds then; with separable programs Eden draws the CPU's picture */
        gpu_vs = prog_interp[0] && prog_interp[1] && gl_gpu_wanted();
#else
        gpu_vs = prog_interp[0] && prog_interp[1] && !getenv("PWR_GL_CPU_VS");
#endif
    }
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align); if (ubo_align < 16) ubo_align = 16;
    {   /* the draws' buffer: within the driver's texel count for its R32UI view */
        GLint most = 0; glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &most);
        if (most > 0 && (GLint64)most * 4 < (GLint64)dsize) dsize = (GLsizeiptr)most * 4 & ~(GLsizeiptr)255;
    }
    glGenBuffers(1, &dbuf); glBindBuffer(GL_COPY_WRITE_BUFFER, dbuf);
    {   /* mapped for good where the driver can (OpenGL 4.4, ARB_buffer_storage) */
        void (APIENTRY *buffer_storage)(GLenum, GLsizeiptr, const void *, GLbitfield) = NULL;
        if ((rf_gl_version() >= 44 || rf_gl_has("GL_ARB_buffer_storage")) && !getenv("PWR_GL_NO_PERSISTENT"))
            buffer_storage = (void (APIENTRY *)(GLenum, GLsizeiptr, const void *, GLbitfield))SDL_GL_GetProcAddress("glBufferStorage");
        const GLbitfield flags = 0x0002 /* GL_MAP_WRITE_BIT */ | 0x0040 /* GL_MAP_PERSISTENT_BIT */ | 0x0080 /* GL_MAP_COHERENT_BIT */;
        if (buffer_storage) {
            buffer_storage(GL_COPY_WRITE_BUFFER, dsize, NULL, flags);
            if (!glGetError()) dmap = glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, dsize, flags);
            if (!dmap) {   /* (the storage is immutable: a new buffer for the other way) */
                glDeleteBuffers(1, &dbuf); glGenBuffers(1, &dbuf); glBindBuffer(GL_COPY_WRITE_BUFFER, dbuf);
            }
        }
        if (!dmap) glBufferData(GL_COPY_WRITE_BUFFER, dsize, NULL, GL_STREAM_DRAW);
    }
    /* the CPU-shaded vertex (pica_int.h Vtx), as pica_vk.c's pipeline reads it; both vertex arrays' indices from dbuf */
    glGenVertexArrays(1, &vao); bind_vao(vao);
    glBindBuffer(GL_ARRAY_BUFFER, dbuf); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, dbuf);
    static const struct { GLint n; size_t off; } va[6] = { { 4, offsetof(Vtx, pos) }, { 4, offsetof(Vtx, col) }, { 4, offsetof(Vtx, uv) },
                                                          { 3, offsetof(Vtx, uv[2]) }, { 4, offsetof(Vtx, quat) }, { 3, offsetof(Vtx, view) } };
    for (GLuint i = 0; i < 6; i++) { glEnableVertexAttribArray(i); glVertexAttribPointer(i, va[i].n, GL_FLOAT, GL_FALSE, sizeof(Vtx), (const void *)va[i].off); }
    glGenVertexArrays(1, &vao_gpu); bind_vao(vao_gpu); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, dbuf);   /* no attributes */
    /* the lighting and fog LUTs on unit 3 (pica.frag's lut); the vertex shader program (pica_vs_prog: 4096 words, then
       128 swizzles) on unit 4; the attributes as vec4s (the interpreter) on unit 5 and as words (the translations' raw
       bytes) on unit 6: texture buffers */
    glGenBuffers(1, &lut_buf); glBindBuffer(GL_TEXTURE_BUFFER, lut_buf); glBufferData(GL_TEXTURE_BUFFER, 25 * 256 * 8, NULL, GL_DYNAMIC_DRAW);
    glGenTextures(1, &lut_tex); activate(3); glBindTexture(GL_TEXTURE_BUFFER, lut_tex); glTexBuffer(GL_TEXTURE_BUFFER, 0x8230 /* GL_RG32F */, lut_buf);
    glGenBuffers(1, &prog_buf); glBindBuffer(GL_TEXTURE_BUFFER, prog_buf); glBufferData(GL_TEXTURE_BUFFER, sizeof pica_vs_prog, NULL, GL_DYNAMIC_DRAW);
    glGenTextures(1, &prog_tex); activate(4); glBindTexture(GL_TEXTURE_BUFFER, prog_tex); glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, prog_buf);
    glGenTextures(1, &attr_f32_tex); activate(5); glBindTexture(GL_TEXTURE_BUFFER, attr_f32_tex); glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, dbuf);
    glGenTextures(1, &attr_u32_tex); activate(6); glBindTexture(GL_TEXTURE_BUFFER, attr_u32_tex); glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, dbuf);
    {   /* a white texel for units that are off */
        static const uint8_t px[4] = { 255, 255, 255, 255 };
        white = tex_new(1, 1, 0, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
    glGenFramebuffers(1, &fbo_a); glGenFramebuffers(1, &fbo_b);
    glGenQueries(NQUERY, queries);
    glFrontFace(GL_CW);   /* Vulkan's counter-clockwise, as its sign convention for the area reads row-down coordinates */
    GLenum e = glGetError();
    if (e) { fprintf(stderr, "pica_gl: OpenGL error %#x starting\n", e); return -1; }
    glFinish();   /* (the shaders above are the compile thread's too) */
    {   /* what the program cache must match: the generators and shaders, the driver */
        uint64_t h = 0xcbf29ce484222325ull;
        const char *srcs[3] = { pica_vert, pica_frag, pica_vs_vert };
        for (int s = 0; s < 3; s++) for (const char *c = srcs[s]; *c; c++) h = mix64(h, (uint8_t)*c);
        memset(cache_stamp, 0, sizeof cache_stamp);
        snprintf(cache_stamp, sizeof cache_stamp, "%s|%016llx|%s|%s|%s|%s%s", pica_vsgen_build(), (unsigned long long)h, clip_z,
                 (const char *)glGetString(GL_VENDOR), (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION), sso ? "|sso" : "");
    }
    state = 1;
#ifdef __SWITCH__
    { extern void rf_nx_memory_line(const char *when); rf_nx_memory_line("the 3D renderer made"); }
#endif
    fprintf(stderr, "pica_gl: hardware renderer on (OpenGL %d.%d, %s depth range, vertex shaders on the %s, %s fragment shaders, program binaries %s, draw data %s)\n",
            rf_gl_version() / 10, rf_gl_version() % 10, clip_control ? "Vulkan's" : "OpenGL's", gpu_vs ? "GPU" : "CPU",
            spec_on ? "specialized" : "generic", get_program_binary && program_binary && program_parameteri ? "kept" : "unavailable",
            dmap ? "mapped for good" : "mapped per draw");
    if (preload_on && !getenv("PWR_NO_PRELOAD")) cache_load();
    atomic_store(&sp_done, SP_INIT); atomic_store(&sp_saved, atomic_load(&jobs_queued)); atomic_store(&sp_all, SP_INIT + atomic_load(&sp_saved));
#ifdef __SWITCH__
    {   /* the saved programs made before the game's first draw: each link holds OpenGL's lock (~0.28 s on the console), and
           made while the title ran they kept it at 3 FPS for 12 s (2026-12-21). PWR_GL_NO_PRELOAD_WAIT=1: as before. */
        const int want = atomic_load(&jobs_queued);
        extern int rf_gl_lock_mine(void);   /* (never with the lock held here: the compile thread could not take it) */
        if (want && !getenv("PWR_GL_NO_PRELOAD_WAIT") && !rf_gl_lock_mine()) {   /* (the meter shows meanwhile: pica_gl_preload_progress) */
            const double t0 = prof_now();
            /* three threads for them, one a core: the game waits (one alone: a third of a second each, 47 s for Federation
               Force's 118; 2026-12-22). PWR_GL_COMPILES=n */
            const char *nc = getenv("PWR_GL_COMPILES"); const int more = nc ? atoi(nc) - 1 : 2;
            for (int i = 1; i <= more; i++) { pthread_t th; if (!pthread_create(&th, NULL, pica_gl_compiler, (void *)(intptr_t)i)) pthread_detach(th); }
            while (atomic_load(&jobs_done) < want && !atomic_load(&compiler_dead) && prof_now() - t0 < 120000.0) {
                const struct timespec ts = { 0, 10000000 }; nanosleep(&ts, NULL);
            }
            fprintf(stderr, "pica_gl: %d of the %d saved programs made before the first draw (%.1f s)\n", atomic_load(&jobs_done), want, (prof_now() - t0) / 1000.0);
        }
    }
#endif
    atomic_store(&sp_on, 0);
    return 0;
}

/* this thread has the context (the GX worker); a save state loaded meanwhile is taken in */
static int gl_here(void) {
    if (state != 1 || !pthread_equal(owner, pthread_self())) {
        static int told; if (state == 1 && !told) { told = 1; fprintf(stderr, "pica_gl: called off the GX worker (ignored)\n"); }
        return 0;
    }
    if (reset_pending) do_reset();
    return 1;
}

/* ---------------- read-backs at the end of a command list ---------------- */
static void pica_gl_flush_(void);
void pica_gl_flush(void) {
    PROF(6, pica_gl_flush_());
    if (prof_on) prof_report();
}
static void pica_gl_flush_(void) {
#ifdef __SWITCH__
    { extern void pica_shade_drain(void); pica_shade_drain(); }   /* (read-backs write the game's memory) */
#endif
    if (!gl_here() || !batch_open) return;
    int issued = 0;
    GPU_MARK("read-backs at a list's end");
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->dirty_batch != batch_no) continue;
        if (!s->depth && wb_lazy()) { if (s->wb_fence) { glDeleteSync(s->wb_fence); s->wb_fence = NULL; } s->wb_pending = 1; s->owed = 1; s->sup = 0; }
        else if (!s->depth) { wb_issue(s); issued = 1; }
        else if (s->read_back && !s->sub) surf_writeback(s);
    }
    gpu_time_end();
    GPU_MARK("-");
    if (issued) glFlush();   /* (another context may wait for these fences) */
    batch_no++; list_no++; batch_open = 0; cur_c = cur_d = NULL;
    tex_trim();
    g_vk_batches++;
}

/* ---------------- render targets copied into textures, on the GPU (pica_vk.c's aliases) ----------------
   Samus Returns renders its scene into a 240x400 target and TextureCopies it into a 256x512 texture its final composite
   samples, and halves that into the bloom and light-shaft chains with DisplayTransfers. These copies are made here
   between textures at the internal resolution (rows as pica_vk.c lays them out), and tex_get gives such a texture in
   place of the copied bytes while guest memory there is unchanged. gsp.c skips its CPU copy (1); the copy's bytes are
   read back at 1x without waiting and land when something reads them (alias_writeback: the part the copy wrote). */
typedef struct { uint32_t addr, w, h, fmt, span, checked_list, cw, ch, vw, sup, till; uint64_t hash; uint32_t hgen, seq; int valid, deferred, owed; GLuint tex, down, pbo, ssbo; uint8_t *ssbo_map; uint32_t ssbo_have; int by_cs; GLsync fence; } Alias;   /* seq: when it was made (surf_seq); vw: the columns its picture holds (cw, and the strip a fill added) */
/* deferred: its guest bytes not written (only the texture has the copy); cw x ch: the part written; sup: so many of its first
   bytes are newer in memory (whole tiles; as a target's); till: from there on they are too (0: none at its end) */
#define MAX_ALIAS 8
static Alias aliases[MAX_ALIAS]; static unsigned alias_seq;
static int gpucopy_off(void) { static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_GPUCOPY") != NULL; return off; }
static uint32_t alias_end(const Alias *a) { return a->addr + (a->till ? a->till : a->span); }   /* to where its bytes are owed */
static void alias_free(Alias *a) {
    cs_free(&a->ssbo, &a->ssbo_map, &a->ssbo_have);
    tex_delete(&a->tex); tex_delete(&a->down);
    if (a->pbo) glDeleteBuffers(1, &a->pbo);
    if (a->fence) glDeleteSync(a->fence);
    memset(a, 0, sizeof *a);
}
static void alias_read(Alias *a);
static Alias *alias_owing(void) { for (int i = 0; i < MAX_ALIAS; i++) if (aliases[i].deferred && aliases[i].owed) return &aliases[i]; return NULL; }
/* any read-back put off (a save state waits for the worker to read them out: pica_gl_issue_owed) */
int pica_gl_owed(void) {
    if (state != 1) return 0;
    for (int i = 0; i < nsurf; i++) if (surfs[i].owed) return 1;
    return alias_owing() != NULL;   /* (all of them, for a save state: pica_gl_issue_owed) */
}
static int owed_all;   /* (a save state: every one) */
void pica_gl_ask_owed(void) { owed_all = 1; atomic_store(&owed_ask, 1); }
int pica_gl_owed_asked(void) { return state == 1 && atomic_load(&owed_ask); }
void pica_gl_ask_vblank(void) { if (state == 1) atomic_store(&owed_ask, 1); }
/* the GX worker, about to wait for work: when asked, every read-back put off read out (they land at the next VBlank) */
void pica_gl_issue_owed(void) {
    if (!atomic_load(&owed_ask) || !gl_owner() || reset_pending || batch_open) return;
    atomic_store(&owed_ask, 0);
    int n = 0;
    GPU_MARK("read-backs at a VBlank");
    /* (not a target whose last two such read-outs nobody wanted: the top screen, read out for its scan-out copy, the
       glow's: its bytes come when something wants them; Federation Force had read out four every VBlank for nothing) */
    const int all = owed_all; owed_all = 0;
    for (int i = 0; i < nsurf; i++) if (surfs[i].owed && (all || surfs[i].unread < 2)) { wb_issue(&surfs[i]); surfs[i].by_vblank = 1; n++; }
    for (Alias *a; all && (a = alias_owing()); n++) alias_read(a);   /* (the copies: when wanted, or for a save state) */
    GPU_MARK("-");
    if (n) glFlush();
}
static void aliases_drop(void) { for (int i = 0; i < MAX_ALIAS; i++) alias_free(&aliases[i]); }
static void aliases_forget(void) { for (int i = 0; i < MAX_ALIAS; i++) aliases[i].deferred = 0; }
/* a new copy's hash of the guest bytes it stands for: the slot's own, when it was for the same span and nothing tracked
   wrote there since (the copies are made again each frame at the same places: 4% of the GX thread, hashed each time) */
static int vram_span(uint32_t addr, uint32_t span);
static void alias_unhashed(Alias *a);
static void alias_rehash(Alias *a, uint32_t old_addr, uint32_t old_span) {
    if (vram_span(a->addr, a->span)) { alias_unhashed(a); return; }
    const uint32_t g = rt_mem_gen();
    if (a->hgen && old_addr == a->addr && old_span == a->span && !gl_hash_check() && !rt_mem_written_since(a->addr, a->addr + a->span, a->hgen)) { a->hgen = g; return; }
    a->hash = hash_at(a->addr, a->span, &a->hgen);
}
/* In VRAM nothing writes but the GX commands, all of them tracked: a copy there needs no hash, only that nothing was written
   since (3% of the GX thread went into hashing them, each frame; hash 0: there is none). Whole pages: the tracking's unit */
static int vram_span(uint32_t addr, uint32_t span) { return !((addr | span) & 0xfff) && addr >= 0x1F000000u && addr + span <= 0x1F600000u && !gl_hash_check(); }
static void alias_unhashed(Alias *a) { a->hash = 0; a->hgen = rt_mem_gen(); }
static int alias_current(Alias *a) {   /* its guest bytes are unchanged (checked once per command list) */
    if (a->checked_list != list_no && !a->hash && a->hgen) {
        a->checked_list = list_no;
        const uint32_t g = rt_mem_gen();
        if (rt_mem_written_since(a->addr, a->addr + a->span, a->hgen)) { a->valid = 0; return 0; }
        a->hgen = g; return 1;
    }
    if (a->checked_list != list_no) { a->checked_list = list_no; if (!bytes_same(a->addr, a->span, a->hash, &a->hgen, "copy")) { a->valid = 0; return 0; } }
    return 1;
}
/* the copy just made into a: its read-back at 1x, a fence after it (the caller flushes) */
static void alias_read(Alias *a);
static void alias_issue(Alias *a) {
    if (wb_lazy()) { if (a->fence) { glDeleteSync(a->fence); a->fence = NULL; } a->deferred = 1; a->owed = 1; a->sup = a->till = 0; return; }   /* (wb_lazy) */
    a->sup = a->till = 0;
    alias_read(a);
}
static void alias_read(Alias *a) {
    a->owed = 0;
    const uint32_t S = (uint32_t)cur_scale;
    GLuint from = a->tex;
    if (S > 1) {
        if (!a->down) a->down = tex_new(a->w, a->h, 0, 1);
        blit_color(a->tex, 0, 0, (GLint)(a->w * S), (GLint)(a->h * S), a->down, 0, 0, (GLint)a->w, (GLint)a->h, GL_LINEAR);
        from = a->down;
    }
    if (a->fmt == 0 && !(a->cw & 7) && !(a->ch & 7) && !cs_read(from, a->w, a->h, &a->ssbo, &a->ssbo_map, &a->ssbo_have, &a->fence)) { a->by_cs = 1; a->deferred = 1; return; }
    a->by_cs = 0;
    read_from(from);
    if (!a->pbo) glGenBuffers(1, &a->pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, a->pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)a->w * a->h * 4, NULL, GL_STREAM_READ);
    glReadPixels(0, 0, (GLsizei)a->w, (GLsizei)a->h, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (a->fence) glDeleteSync(a->fence);
    a->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    a->deferred = 1;
}
/* an alias's read-back -> its guest bytes (the texture's tiled RGBA8, the part the copy wrote), pica_vk.c's
   alias_writeback: on the GX worker, or the main thread with the worker idle */
static void alias_writeback(Alias *a) {
    if (!a->deferred || !gl_current()) return;
    FL_SAY("  WAIT copy %08x %ux%u (%ux%u of it)%s\n", a->addr, a->w, a->h, a->cw, a->ch, a->owed ? "" : " (read out before)");
    if (a->owed) { if (!gl_owner()) return; alias_read(a); }
    a->deferred = 0;
    if (a->fence) { glClientWaitSync(a->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 5000000000ull); glDeleteSync(a->fence); a->fence = NULL; }
    if (a->by_cs) {   /* the tiles the copy wrote: its first ch rows, cw columns (whole tiles) */
        const uint32_t row = a->w * 32, run = (a->cw / 8) * 256;
        for (uint32_t r = 0; r < a->ch / 8; r++) {
            const uint32_t from = r * row > a->sup ? r * row : a->sup, owed = alias_end(a) - a->addr, to = r * row + run < owed ? r * row + run : owed;
            if (from < to) memcpy(g_mem + a->addr + from, a->ssbo_map + from, to - from);
        }
        a->sup = a->till = 0;
        rt_mem_written(a->addr, a->addr + a->span);
        a->hash = hash_at(a->addr, a->span, &a->hgen); a->checked_list = list_no;
        return;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, a->pbo);
    const uint8_t *src = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)a->w * a->h * 4, GL_MAP_READ_BIT);
    if (src) {   /* texture row j = memory row H - 1 - j; the copy wrote memory rows 0..ch-1, columns 0..cw-1 */
        static const uint8_t mx2[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my2[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
        uint8_t *base = g_mem + a->addr;
        for (uint32_t r2 = 0; r2 < a->ch; r2++) {
            const uint8_t *row = src + (size_t)(a->h - 1 - r2) * a->w * 4;
            for (uint32_t x = 0; x < a->cw; x++) {
                uint8_t *q = base + (mx2[x & 7] + my2[r2 & 7] + (x & ~7u) * 8 + (r2 & ~7u) * a->w) * 4;
                const uint8_t *c = row + (size_t)x * 4;
                if ((uint32_t)(q - base) < a->sup || a->addr + (uint32_t)(q - base) >= alias_end(a)) continue;
                q[0] = c[3]; q[1] = c[2]; q[2] = c[1]; q[3] = c[0];   /* RGBA8 in memory: A, B, G, R */
            }
        }
    }
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (src) rt_mem_written(a->addr, a->addr + a->span);
    a->sup = a->till = 0;
    a->hash = hash_at(a->addr, a->span, &a->hgen); a->checked_list = list_no;
}
static int aliases_touch(uint32_t start, uint32_t end) {
    for (int i = 0; i < MAX_ALIAS; i++) { const Alias *a = &aliases[i]; if (a->deferred && start < alias_end(a) && a->addr + a->sup < end) return 1; }
    return 0;
}
static void aliases_writeback(uint32_t start, uint32_t end) {
    for (int i = 0; i < MAX_ALIAS; i++) { Alias *a = &aliases[i]; if (a->deferred && start < alias_end(a) && a->addr + a->sup < end) alias_writeback(a); }
}
/* bytes over part of the copies not landed: over their first tiles, the rest lands when something wants it (Federation
   Force's bottom screen is cleared over the scene's copy, then its next frame over the rest); else they land first */
static void aliases_cut(uint32_t start, uint32_t end) {
    for (int i = 0; i < MAX_ALIAS; i++) {
        Alias *a = &aliases[i];
        if (!a->deferred || start >= alias_end(a) || a->addr + a->sup >= end) continue;
        if (chain_on() && a->fmt == 0 && start <= a->addr + a->sup && !((end - a->addr) % 256)) { a->sup = end - a->addr; if (end >= alias_end(a)) a->deferred = 0; }
        else if (chain_on() && a->fmt == 0 && end >= alias_end(a) && !((start - a->addr) % 256)) a->till = start - a->addr;   /* (over its last ones) */
        else alias_writeback(a);
    }
}
static void aliases_covered(uint32_t start, uint32_t end) {   /* (pica_gl_covered: the first bytes of some) */
    for (int i = 0; i < MAX_ALIAS; i++) {
        Alias *a = &aliases[i];
        if (a->deferred && a->fmt == 0 && start <= a->addr + a->sup && end > a->addr + a->sup && end < alias_end(a) && !((end - a->addr) % 256)) a->sup = end - a->addr;
    }
}
/* the bytes of its range the copy wrote: all of it, or its first rows (a halving into a buffer rounded up to 16 rows; the
   game makes these twice a frame, an eye each, and the second replaces the first) */
static uint32_t alias_written(const Alias *a) { return chain_on() && a->cw == a->w && !(a->ch & 7) ? a->w * a->ch * 4 : a->span; }
/* gsp.c: a GX operation overwrites these bytes: copies wholly inside need never land */
void pica_gl_alias_discard(uint32_t start, uint32_t end) {
    if (state != 1) return;
    for (int i = 0; i < MAX_ALIAS; i++) { Alias *a = &aliases[i]; if (a->deferred && a->addr + a->sup >= start && (a->addr + alias_written(a) <= end || alias_end(a) <= end)) a->deferred = 0; }
}
static Alias *alias_for(uint32_t out, const Alias *keep) {   /* the alias to make at out: its own, a free one, the oldest */
    Alias *a = NULL;
    for (int i = 0; i < MAX_ALIAS && !a; i++) if (aliases[i].tex && aliases[i].addr == out && &aliases[i] != keep) a = &aliases[i];
    for (int i = 0; i < MAX_ALIAS && !a; i++) if (!aliases[i].tex) a = &aliases[i];
    for (int k = 0; k < MAX_ALIAS && !a; k++) { Alias *c = &aliases[alias_seq++ % MAX_ALIAS]; if (c != keep) a = c; }
    if (a && a->deferred && a->addr != out) alias_writeback(a);   /* another address's bytes, not landed yet */
    return a;
}
static void aliases_overwritten(uint32_t start, uint32_t end, const Alias *keep) {
    for (int i = 0; i < MAX_ALIAS; i++) if (&aliases[i] != keep && aliases[i].valid && aliases[i].addr < end && start < aliases[i].addr + aliases[i].span) aliases[i].valid = 0;
}
static GLuint alias_tex(uint32_t addr, uint32_t w, uint32_t h, int fmt, int levels) {
    if (levels != 1) return 0;
    for (int i = 0; i < MAX_ALIAS; i++) {
        Alias *a = &aliases[i];
        if (!a->valid || a->addr != addr || a->w != w || a->h != h || (int)a->fmt != fmt) continue;
        return alias_current(a) ? a->tex : 0;
    }
    return 0;
}

/* gsp.c's TextureCopy of a render target's whole tile rows (pica_vk_texture_copy's conditions); 1 when done here */
int pica_gl_texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    if (!gl_here() || gpucopy_off()) return 0;
    aliases_overwritten(out, out + size, NULL);
    Surf *s = NULL;
    for (int i = 0; i < nsurf; i++) if (!surfs[i].depth && !surfs[i].sub && surfs[i].addr == in && surfs[i].synced && surf_size(&surfs[i]) == size) { s = &surfs[i]; break; }
    static int no_cc = -1; if (no_cc < 0) no_cc = getenv("PWR_GL_NO_COPY_COPY") != NULL;
    if (!s && chain_on() && !no_cc && in_line == out_line) {   /* a whole copy copied (Federation Force keeps its glow's last step for the next frame) */
        Alias *c = NULL;
        for (int i = 0; i < MAX_ALIAS && !c; i++) if (aliases[i].valid && aliases[i].addr == in && aliases[i].span == size && aliases[i].tex) c = &aliases[i];
        if (!c || !alias_current(c) || (out < in + size && in < out + size)) return 0;
        for (int i = 0; i < nsurf; i++) if (surfs[i].wb_pending && surfs[i].addr < out + size && out < surfs[i].addr + surf_size(&surfs[i])) return 0;   /* (bytes on their way there: the CPU's way) */
        if (batch_open) pica_gl_flush();
        Alias *a = alias_for(out, c);
        if (!a) return 0;
        const uint32_t oa = a->addr, os = a->span;
        const uint32_t S = (uint32_t)cur_scale;
        if (!a->tex || a->w != c->w || a->h != c->h) { tex_delete(&a->tex); tex_delete(&a->down); a->tex = tex_new(c->w * S, c->h * S, 0, 1); }
        blit_color(c->tex, 0, 0, (GLint)(c->w * S), (GLint)(c->h * S), a->tex, 0, 0, (GLint)(c->w * S), (GLint)(c->h * S), GL_NEAREST);
        a->addr = out; a->w = c->w; a->h = c->h; a->fmt = c->fmt; a->span = c->span; a->valid = 1; a->cw = c->cw; a->ch = c->ch; a->vw = c->vw; a->seq = ++surf_seq;
        alias_issue(a);
        alias_rehash(a, oa, os); a->checked_list = list_no;
        return 1;
    }
    if (!s) return 0;
    const uint32_t bpp = surf_bpp(s), iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16, ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16;
    if (iw != s->w * 8 * bpp || ig || ow != iw || (iw + og) % (8 * bpp)) return 0;
    const uint32_t W = (iw + og) / (8 * bpp), S = (uint32_t)cur_scale, span = (s->h / 8) * (iw + og);
    uint32_t H = 8; while (H < s->h) H <<= 1;   /* the texture's shape: its width from the stride, a power-of-two height */
    if (batch_open) pica_gl_flush();
    const Alias *past = NULL;   /* (a copy at this place that still owes bytes past this one: alias_under takes them from its picture) */
    for (int i = 0; i < MAX_ALIAS && !past; i++) { const Alias *c = &aliases[i]; if (c->deferred && c->addr == out && c->sup >= span && c->sup < alias_end(c) - c->addr) past = c; }
    Alias *a = alias_for(out, past);
    const uint32_t oa = a->addr, os = a->span;
    if (!a->tex || a->w != W || a->h != H) {
        tex_delete(&a->tex); tex_delete(&a->down);
        a->tex = tex_new(W * S, H * S, 0, 1);
        const GLfloat zero[4] = { 0, 0, 0, 0 }; clear_color(a->tex, zero);
    }
    GPU_MARK(gmap_level() > 1 ? gmap_name("copy %ux%u into %ux%u", s->w * S, s->h * S, W * S, H * S) : "scene copies");
    const GLint y = (GLint)((H - s->h) * S);
    blit_color(s->tex, 0, 0, (GLint)(s->w * S), (GLint)(s->h * S), a->tex, 0, y, (GLint)(s->w * S), y + (GLint)(s->h * S), GL_NEAREST);
    a->addr = out; a->w = W; a->h = H; a->fmt = (uint32_t)s->fmt; a->span = span; a->valid = 1; a->cw = a->vw = s->w; a->ch = s->h; a->seq = ++surf_seq;
    alias_issue(a);
    GPU_MARK("-");
    glFlush();
    alias_rehash(a, oa, os); a->checked_list = list_no;   /* the bytes there now, which the copy's stand for */
    return 1;
}

/* gsp.c's run of TextureCopies that moves [lo, hi) up by `by` bytes, last piece first (Federation Force's Blast Ball: the
   glow's last picture, 256x416, by seven tile rows and one tile, to lie where the scene's 240x400 do; eight copies). Each
   went over bytes on their way from the GPU, so the first waited until it had drawn all there was, 7 ms (2026-12-22). Here
   the texture that comes out, as wide as the target at lo, is put together tile by tile from the targets whose bytes lie
   there, before and after the move; its own bytes are made when wanted, as a copy's. 1 when done.
   PWR_GL_NO_SHIFT=1: left to the CPU; PWR_GL_SHIFT_CHECK=1 (a test): its bytes against the CPU's */
int pica_gl_shift(uint32_t lo, uint32_t hi, uint32_t by) {
    static int on = -1, check; if (on < 0) { on = getenv("PWR_GL_NO_SHIFT") == NULL; check = getenv("PWR_GL_SHIFT_CHECK") != NULL; }
    if (!on || !gl_here() || gpucopy_off() || !chain_on() || !by || by % 256 || hi <= lo || (hi - lo) % 256) return 0;
    if (batch_open) pica_gl_flush();
    const Surf *t = NULL;
    for (int i = 0; i < nsurf; i++) { const Surf *s = &surfs[i]; if (!s->depth && !s->sub && s->fmt == 0 && s->addr == lo && s->wb_pending && !s->sup && (!t || (int32_t)(s->draw_seq - t->draw_seq) > 0)) t = s; }
    if (!t || (t->w & 7)) return 0;
    const uint32_t W = t->w, tw = W / 8, to = hi + by - lo; uint32_t H = 8; while (W * H * 4 < to) H <<= 1;
    const uint32_t span = W * H * 4;
    if (H > 1024 || aliases_touch(lo, lo + span)) return 0;
    Surf *o[8]; int n = 0;   /* whose bytes lie there */
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->depth || !s->wb_pending || s->addr + s->sup >= lo + span || lo >= s->addr + surf_size(s)) continue;
        if (n == 8 || s->sub || s->fmt != 0 || (s->w & 7) || (s->h & 7) || s->addr < lo || (s->addr - lo) % 256 || s->sup % 256) return 0;
        o[n++] = s;
    }
    struct { Surf *s; uint32_t sc, sr, dc, dr, w, h; } r[48]; int nr = 0;   /* rectangles of tiles, source and target */
    for (uint32_t k = 0; k < span / 256;) {
        const uint32_t at = k * 256, moved = at >= by && at < to, from = lo + at - (moved ? by : 0), dc = k % tw, dr = k / tw;
        Surf *s = NULL;
        for (int i = 0; i < n; i++) if (from >= o[i]->addr + o[i]->sup && from < o[i]->addr + surf_size(o[i])) { if (s) return 0; s = o[i]; }
        if (!s) return 0;
        const uint32_t sk = (from - s->addr) / 256, stw = s->w / 8, sc = sk % stw, sr = sk / stw;
        uint32_t w = tw - dc < stw - sc ? tw - dc : stw - sc;
        const uint32_t kind = ((at < by ? by : at < to ? to : span) - at) / 256; if (w > kind) w = kind;   /* (to where the moved ones begin or end) */
        for (int i = 0; i < n; i++) if (o[i] != s && o[i]->addr + o[i]->sup > from && (o[i]->addr + o[i]->sup - from) / 256 < w) w = (o[i]->addr + o[i]->sup - from) / 256;
        int m = 0; while (m < nr && !(r[m].s == s && r[m].sc == sc && r[m].dc == dc && r[m].w == w && r[m].sr + r[m].h == sr && r[m].dr + r[m].h == dr)) m++;
        if (m < nr) r[m].h++;
        else { if (nr == 48) return 0; r[nr].s = s; r[nr].sc = sc; r[nr].sr = sr; r[nr].dc = dc; r[nr].dr = dr; r[nr].w = w; r[nr].h = 1; nr++; }
        k += w;
    }
    aliases_overwritten(lo, lo + span, NULL);
    Alias *a = alias_for(lo, NULL);
    if (!a) return 0;
    const uint32_t oa = a->addr, os = a->span, S = (uint32_t)cur_scale;
    if (!a->tex || a->w != W || a->h != H) { tex_delete(&a->tex); tex_delete(&a->down); a->tex = tex_new(W * S, H * S, 0, 1); }
    GPU_MARK("a picture moved in memory");
    for (int m = 0; m < nr; m++) {
        const GLint sx = (GLint)(r[m].sc * 8 * S), sy = (GLint)((r[m].s->h - 8 * (r[m].sr + r[m].h)) * S), dx = (GLint)(r[m].dc * 8 * S), dy = (GLint)((H - 8 * (r[m].dr + r[m].h)) * S);
        const GLint pw = (GLint)(r[m].w * 8 * S), ph = (GLint)(r[m].h * 8 * S);
        blit_color(r[m].s->tex, sx, sy, sx + pw, sy + ph, a->tex, dx, dy, dx + pw, dy + ph, GL_NEAREST);
    }
    a->addr = lo; a->w = W; a->h = H; a->fmt = 0; a->span = span; a->valid = 1; a->cw = a->vw = W; a->ch = H; a->seq = ++surf_seq;
    alias_issue(a);
    GPU_MARK("-");
    uint8_t *mine = NULL;
    if (check && (mine = malloc(span))) {   /* its bytes, then the CPU's way to the same */
        static unsigned done, bad;
        if (a->owed) alias_read(a);
        if (a->by_cs) {
            glClientWaitSync(a->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 5000000000ull);
            memcpy(mine, a->ssbo_map, span);
            a->deferred = 0;
            for (int i = 0; i < n; i++) wb_complete(o[i]);
            memmove(g_mem + lo + by, g_mem + lo, hi - lo);
            rt_mem_written(lo, lo + span);
            uint32_t differ = 0, first = 0; for (uint32_t i = 0; i < span; i++) if (mine[i] != g_mem[lo + i]) { if (!differ) first = i; differ++; }
            done++; bad += differ != 0;
            if (differ ? bad <= 20 : done % 50 == 1) fprintf(stderr, "pica_gl: %u pictures moved (%d pieces), %u not as the CPU's: this one %u of %u bytes, the first at %x (%02x, %02x)\n", done, nr, bad, differ, span, first, mine[first], g_mem[lo + first]);
        }
        free(mine);
    }
    glFlush();
    alias_rehash(a, oa, os); a->checked_list = list_no;
    for (int i = 0; i < nsurf; i++) {   /* the targets' bytes there are no longer theirs */
        Surf *s = &surfs[i]; const uint32_t e = s->addr + surf_size(s);
        if (s->depth || s->addr >= lo + span || lo >= e) continue;
        if (s->wb_pending) { if (e <= lo + span) { wb_drop(s); s->sup = 0; } else if (lo + span - s->addr > s->sup) s->sup = lo + span - s->addr; }
        s->synced = 0;
    }
    return 1;
}

/* the outputs of scaled DisplayTransfers (bloom_scale), noted by both paths (pica_vk.c's bloom_out_note) */
#define BLOOM_OUTS 16
static uint32_t bloom_out[BLOOM_OUTS]; static int nbloom_out, bloom_next;
static void bloom_out_note(uint32_t out, uint32_t flags) {
    if (!((flags >> 24) & 3)) return;
    for (int k = 0; k < nbloom_out; k++) if (bloom_out[k] == out) return;
    bloom_out[bloom_next] = out; bloom_next = (bloom_next + 1) % BLOOM_OUTS;
    if (nbloom_out < BLOOM_OUTS) nbloom_out++;
}

/* gsp.c's DisplayTransfer halving such a copy, tiled RGBA8 to tiled RGBA8 (pica_vk_transfer_gpu's conditions): a linear
   blit between the aliases; 1 when done here. The source as wide, at least as tall (Federation Force reads 256x400 of the
   scene's 256x512 copy, then 128x208 and 64x112: its buffers' heights rounded up to 16); what is made as tall as the
   game's buffer there, the rows past the halving's clear */
int pica_gl_transfer_gpu(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    if (!gl_here() || gpucopy_off()) return 0;
    const uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = (out_dim & 0xffff) / 2, oh = (out_dim >> 16) / 2;
    if (((flags >> 24) & 3) != 2 || !((flags >> 5) & 1) || ((flags >> 1) & 1) || (flags & 1) || ((flags >> 8) & 7) || ((flags >> 12) & 7) || ow * 2 != iw || oh * 2 != ih) return 0;
    Alias *src = NULL;
    for (int i = 0; i < MAX_ALIAS; i++) {
        Alias *c = &aliases[i];
        if (c->valid && c->addr == in && c->w == iw && (c->h == ih || (chain_on() && c->h >= ih)) && c->fmt == 0 && (!src || c->h == ih)) src = c;
    }
    if (!src || !alias_current(src)) return 0;
    if (batch_open) pica_gl_flush();
    const uint32_t OH = chain_on() ? (oh + 15u) & ~15u : oh, span = ow * OH * 4;
    if (src->addr < out + span && out < src->addr + src->span) return 0;   /* (over its own source: the CPU's way) */
    if (chain_on()) pica_gl_discard_range(out, out + ow * oh * 4);   /* what was on its way there */
    aliases_overwritten(out, out + span, src);
    Alias *a = alias_for(out, src);
    if (!a) return 0;
    const uint32_t oa = a->addr, os = a->span;
    const uint32_t S = (uint32_t)cur_scale;
    if (!a->tex || a->w != ow || a->h != OH) { tex_delete(&a->tex); tex_delete(&a->down); a->tex = tex_new(ow * S, OH * S, 0, 1); }
    if (OH != oh) { const GLfloat zero[4] = { 0, 0, 0, 0 }; clear_color(a->tex, zero); }
    GPU_MARK("halvings");
    /* memory rows 0..ih-1 of the source: its picture's last ih; into memory rows 0..oh-1: the last oh of this one */
    blit_color(src->tex, 0, (GLint)((src->h - ih) * S), (GLint)(iw * S), (GLint)(src->h * S), a->tex, 0, (GLint)((OH - oh) * S), (GLint)(ow * S), (GLint)(OH * S), GL_LINEAR);
    a->addr = out; a->w = ow; a->h = OH; a->fmt = 0; a->span = span; a->valid = 1; a->cw = a->vw = ow; a->ch = oh; a->seq = ++surf_seq;
    alias_issue(a);
    GPU_MARK("-");
    glFlush();
    alias_rehash(a, oa, os); a->checked_list = list_no;
    bloom_out_note(out, flags);
    return 1;
}

/* a fill or a copy wrote there: the copies lying there are no longer what those bytes are, even if the bytes look the same
   (a copy not landed left the last fill's there) */
static void aliases_stale(uint32_t start, uint32_t end) { if (chain_on()) aliases_overwritten(start, end, NULL); }

/* gsp.c's TextureCopy of one word into a strip of such a copy (Federation Force: the 16 columns beside the scene's 240 in
   its 256-wide texture), pica_vk.c texcopy_fill_alias: the strip cleared in the copy's picture, its bytes written */
int pica_gl_texture_copy_fill(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    if (!chain_on() || !gl_here() || gpucopy_off()) return 0;
    if (batch_open) pica_gl_flush();
    const uint32_t ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16, iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16;
    if (!ow || !size || size % ow || (size & 3)) { FL_SAY("  strip left to the CPU (%d)\n", 1); return 0; }
    const uint32_t chunks = size / ow, last = out + (chunks - 1) * (ow + og) + ow;
    Alias *a = NULL;
    for (int i = 0; i < MAX_ALIAS && !a; i++) { Alias *c = &aliases[i]; if (c->valid && c->fmt == 0 && c->tex && out >= c->addr && last <= c->addr + c->span) a = c; }
    if (!a) { FL_SAY("  strip left to the CPU (%d)\n", 2); return 0; }
    const uint32_t row = a->w * 32, off = out - a->addr;   /* row: one tile row (8 pixel rows) of RGBA8 */
    if (ow + og != row || off % 256 || ow % 256 || (off % row) + ow > row) { FL_SAY("  strip left to the CPU (%d)\n", 3); return 0; }
    const uint32_t x0 = (off % row) / 256 * 8, wpx = ow / 256 * 8, r0 = off / row * 8, rows = chunks * 8;
    if (r0 + rows > a->h) { FL_SAY("  strip left to the CPU (%d)\n", 4); return 0; }
    /* the source's bytes must be what is there: no copy over them, every target there cleared by a fill since its draws, or
       written over since (one of the menus', left from before a match, had every strip in it copied by the CPU: 10 ms of
       waits a frame, 2026-12-22) */
    const uint32_t ispan = iw ? size + (size / iw) * ig : size;
    for (int i = 0; i < MAX_ALIAS; i++) if (aliases[i].valid && in < aliases[i].addr + aliases[i].span && aliases[i].addr < in + ispan) { FL_SAY("  strip left to the CPU (%d)\n", 5); return 0; }
    for (int i = 0; i < nsurf; i++) {
        const Surf *t = &surfs[i]; const uint32_t te = t->addr + surf_size(t);
        if (in < te && t->addr < in + ispan && (t->wb_pending || (!t->pending_clear && t->synced))) { FL_SAY("  strip left to the CPU (6): target %08x %ux%u\n", t->addr, t->w, t->h); return 0; }
        if (t->wb_pending && out < te && t->addr + t->sup < last) { FL_SAY("  strip left to the CPU (%d)\n", 7); return 0; }   /* (a target's bytes on their way to the strip) */
    }
    for (int i = 0; i < MAX_ALIAS; i++) if (&aliases[i] != a && aliases[i].deferred && aliases[i].addr + aliases[i].sup < last && out < alias_end(&aliases[i])) { FL_SAY("  strip left to the CPU (%d)\n", 8); return 0; }
    uint32_t v; memcpy(&v, g_mem + in, 4);   /* one word throughout (the source's gaps skipped) */
    for (uint32_t done = 0, p = in; done < size;) {
        const uint32_t run = iw && iw < size - done ? iw : size - done;
        for (uint32_t i = 0; i < run; i += 4) { uint32_t x; memcpy(&x, g_mem + p + i, 4); if (x != v) { FL_SAY("  strip left to the CPU (%d)\n", 9); return 0; } }
        done += run; p += run + (iw ? ig : 0);
    }
    if (!alias_current(a)) { FL_SAY("  strip left to the CPU (%d)\n", 10); return 0; }
    for (uint32_t k = 0; k < chunks; k++) { uint8_t *d = g_mem + out + k * (ow + og); for (uint32_t i = 0; i < ow; i += 4) memcpy(d + i, &v, 4); }
    rt_mem_written(out, last);
    const uint8_t *b = (const uint8_t *)&v;   /* RGBA8 in memory: A, B, G, R */
    const GLfloat c[4] = { b[3] / 255.f, b[2] / 255.f, b[1] / 255.f, b[0] / 255.f };
    const GLint S = cur_scale;
    copy_state();
    const GLuint f = fbo_for(a->tex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f); bound_fbo = (GLuint)-1;
    glEnable(GL_SCISSOR_TEST);   /* memory rows r0..r0+rows-1: the picture's h-r0-rows..h-r0-1 */
    glScissor((GLint)x0 * S, (GLint)(a->h - r0 - rows) * S, (GLint)wpx * S, (GLint)rows * S);
    glClearBufferfv(GL_COLOR, 0, c);
    glDisable(GL_SCISSOR_TEST); st_valid = 0;
    if (x0 == a->vw && r0 == 0 && rows >= a->ch) a->vw = x0 + wpx;
    if (vram_span(a->addr, a->span)) alias_unhashed(a); else a->hash = hash_at(a->addr, a->span, &a->hgen);
    a->checked_list = list_no;
    return 1;
}

/* A target about to be drawn over such a copy of the same width at its place (the glow adds each step to the halved
   picture there): the copy's picture laid under it at the internal resolution, only the rows past it from memory
   (pica_vk.c alias_overlay). The target's own bytes then stand for the copy's, which need never land. 1 when done */
static int alias_under(Surf *t) {
    if (!chain_on() || t->depth || t->sub || t->fmt != 0 || (t->w & 7) || (t->h & 7)) return 0;
    const uint32_t end = t->addr + surf_size(t);
    Alias *a = NULL;
    for (int i = 0; i < MAX_ALIAS && !a; i++) { Alias *c = &aliases[i]; if (c->valid && c->deferred && c->addr == t->addr && c->w == t->w && c->fmt == 0) a = c; }
    if (!a || a->vw != a->w || (a->ch & 7) || a->addr + a->span > end || !alias_current(a)) return 0;
    if ((int32_t)(t->draw_seq - a->seq) > 0) return 0;   /* (drawn since) */
    const uint32_t S = (uint32_t)cur_scale, rows = a->ch < t->h ? a->ch : t->h;
    Alias *b = NULL;   /* an older copy here, owing just the rows past this one (pica_gl_shift) */
    for (int i = 0; i < MAX_ALIAS; i++) {
        Alias *c = &aliases[i];
        if (c == a || !c->deferred || c->addr >= end || t->addr >= alias_end(c)) continue;
        if (b || c->addr != t->addr || c->w != t->w || c->fmt != 0 || c->vw != c->w || c->sup < a->w * a->ch * 4 || c->sup > a->w * rows * 4 || alias_end(c) < end || (int32_t)(a->seq - c->seq) <= 0) return 0;
        b = c;
    }
    for (int i = 0; i < nsurf; i++) { const Surf *s = &surfs[i]; if (s != t && s->wb_pending && s->addr < end && t->addr < s->addr + surf_size(s) && (int32_t)(s->draw_seq - a->seq) > 0) return 0; }
    wb_complete_range(t->addr, end, t);        /* other targets' bytes there, older than the copy, */
    static int tail_lands = -1; if (tail_lands < 0) tail_lands = getenv("PWR_GL_TAIL_LANDS") != NULL;
    /* its own rows past the copy: its picture holds them when its bytes are on their way (but for the first ones a fill
       or the halving wrote, which the copy covers), or when memory is unchanged since it was drawn */
    const int own = !tail_lands && ((t->wb_pending && t->sup <= a->w * a->ch * 4) || (!t->wb_pending && t->synced && (surf_fill_hash(t), hash_mem(t->addr, end - t->addr) == t->hash)));
    if (t->wb_pending) { if (t->sup && !own) wb_complete(t); else wb_drop(t); }
    if (b && rows < t->h && !own) blit_color(b->tex, 0, (GLint)((b->h - t->h) * S), (GLint)(t->w * S), (GLint)((b->h - rows) * S), t->tex, 0, 0, (GLint)(t->w * S), (GLint)((t->h - rows) * S), GL_NEAREST);
    else if (rows < t->h && !own) surf_upload_from(t, rows);
    if (b) { if (alias_end(b) <= end) b->deferred = 0; else b->sup = end - b->addr; }   /* (this target's to land) */
    blit_color(a->tex, 0, (GLint)((a->h - rows) * S), (GLint)(t->w * S), (GLint)(a->h * S), t->tex, 0, (GLint)((t->h - rows) * S), (GLint)(t->w * S), (GLint)(t->h * S), GL_NEAREST);
    a->deferred = 0; a->valid = 0;
    t->fill_lazy = 0; t->hash = hash_at(t->addr, surf_size(t), &t->hgen); t->synced = 1; t->pending_clear = 0; t->draw_seq = ++surf_seq;
    t->dirty_batch = batch_no;   /* (its bytes must land: the copy's have not) */
    return 1;
}

/* A small target drawn over part of a copy not landed: the tiles there copied from the copy's picture into its own, the copy
   still on its way (it lands first, if at all: wb_complete_range). Federation Force draws one over the scene copy's last
   rows, and the whole copy had landed for it, waited for, every frame. 1 when done */
static int alias_tiles(Surf *t) {
    if (!chain_on() || t->depth || t->sub || t->fmt != 0 || (t->w & 7) || (t->h & 7)) return 0;
    const uint32_t ta = t->addr, te = ta + surf_size(t), S = (uint32_t)cur_scale, tw = t->w / 8;
    Alias *a = NULL;
    for (int i = 0; i < MAX_ALIAS; i++) { Alias *c = &aliases[i]; if (c->deferred && ta < alias_end(c) && c->addr + c->sup < te) { if (a) return 0; a = c; } }
    if (!a || !a->valid || a->till || a->fmt != 0 || a->sup || a->vw != a->w || (a->ch & 7) || ta < a->addr || te > a->addr + a->w * a->ch * 4 || (ta - a->addr) % 256 || !alias_current(a)) return 0;
    if ((int32_t)(t->draw_seq - a->seq) > 0) return 0;   /* (drawn since) */
    for (int i = 0; i < nsurf; i++) { const Surf *s = &surfs[i]; if (s != t && s->wb_pending && s->addr + s->sup < te && ta < s->addr + surf_size(s) && (int32_t)(s->draw_seq - a->seq) > 0) return 0; }
    const uint32_t atw = a->w / 8, t0 = (ta - a->addr) / 256;
    for (uint32_t r = 0; r < t->h / 8; r++) for (uint32_t j = 0; j < tw;) {
        uint32_t T = t0 + r * tw + j, col = T % atw, row = T / atw, run = tw - j < atw - col ? tw - j : atw - col;
        const GLint sx = (GLint)(col * 8 * S), sy = (GLint)((a->h - 8 * (row + 1)) * S), dx = (GLint)(j * 8 * S), dy = (GLint)((t->h - 8 * (r + 1)) * S);
        blit_color(a->tex, sx, sy, sx + (GLint)(run * 8 * S), sy + (GLint)(8 * S), t->tex, dx, dy, dx + (GLint)(run * 8 * S), dy + (GLint)(8 * S), GL_NEAREST);
        j += run;
    }
    wb_drop(t); t->sup = 0;
    t->fill_lazy = 0; t->hash = hash_at(ta, te - ta, &t->hgen); t->synced = 1; t->pending_clear = 0; t->draw_seq = ++surf_seq;
    t->dirty_batch = batch_no;   /* (its bytes must land) */
    return 1;
}

/* Targets drawn at this one's place since, smaller ones wholly inside it, their bytes still on their way: their tiles
   copied into its picture as they lie in memory (pica_vk.c surf_absorb), nothing landed. 1 when done */
static int surf_absorb(Surf *t) {
    if (!chain_on() || t->depth || t->sub || t->fmt != 0 || (t->w & 7) || (t->h & 7) || !t->synced || t->wb_pending) return 0;
    const uint32_t ta = t->addr, te = ta + surf_size(t), ttw = t->w / 8, S = (uint32_t)cur_scale;
    if (aliases_touch(ta, te)) return 0;
    Surf *o[8]; int n = 0;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s == t || !s->wb_pending || s->addr >= te || ta >= s->addr + surf_size(s)) continue;
        if (s->depth || s->sub || s->fmt != 0 || s->sup || (s->w & 7) || (s->h & 7) || s->addr < ta || s->addr + surf_size(s) > te || (s->addr - ta) % 256 ||
            (!t->pending_clear && (int32_t)(s->draw_seq - t->draw_seq) <= 0) || n == 8) return 0;
        o[n++] = s;
    }
    if (!n || !surf_same(t, ta, te - ta, "target")) return 0;
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && (int32_t)(o[j]->draw_seq - o[j - 1]->draw_seq) < 0; j--) { Surf *x = o[j]; o[j] = o[j - 1]; o[j - 1] = x; }
    if (t->pending_clear) {   /* its fill first */
        const GLfloat c[4] = { t->clear_px[0] / 255.f, t->clear_px[1] / 255.f, t->clear_px[2] / 255.f, t->clear_px[3] / 255.f };
        clear_color(t->tex, c); t->pending_clear = 0;
    }
    for (int k = 0; k < n; k++) {   /* each tile row of o[k], split where it wraps in t */
        Surf *s = o[k]; const uint32_t otw = s->w / 8, t0 = (s->addr - ta) / 256;
        for (uint32_t r = 0; r < s->h / 8; r++) for (uint32_t j = 0; j < otw;) {
            const uint32_t T = t0 + r * otw + j, col = T % ttw, row = T / ttw, run = otw - j < ttw - col ? otw - j : ttw - col;
            const GLint sx = (GLint)(j * 8 * S), sy = (GLint)((s->h - 8 * (r + 1)) * S), dx = (GLint)(col * 8 * S), dy = (GLint)((t->h - 8 * (row + 1)) * S);
            blit_color(s->tex, sx, sy, sx + (GLint)(run * 8 * S), sy + (GLint)(8 * S), t->tex, dx, dy, dx + (GLint)(run * 8 * S), dy + (GLint)(8 * S), GL_NEAREST);
            j += run;
        }
        wb_drop(s);
        s->synced = 0;   /* (its own bytes are not in memory) */
    }
    t->dirty_batch = batch_no; t->draw_seq = ++surf_seq;
    return 1;
}

/* ---------------- scan-out at the internal resolution (pica_vk.c's) ----------------
   Each DisplayTransfer of a display target into an LCD framebuffer copies the target's texture into one kept for that
   framebuffer address, which the presenter shows (video_gl.c hi_screen) as long as nothing else wrote the framebuffer
   since. Between the two contexts: a fence after each copy (the presenter waits for it), and one after the presenter's
   use of them (pica_gl_scan_shown: the next copy waits for it), all under scan_lock. */
#define MAX_SCAN 16   /* (Federation Force's nine: three each for the two eyes and the touch screen; with 8, every third touch
                         screen was read back, waited for and converted on the CPU, 2026-12-22) */
static struct { uint32_t addr, end, w, h, tw, th; int valid; GLuint tex; GLsync done; } scans[MAX_SCAN];
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;
static GLsync scan_shown;
void pica_gl_scan_lock(int on) { if (on) pthread_mutex_lock(&scan_lock); else pthread_mutex_unlock(&scan_lock); }
/* (Samus Returns' leaving out of the touch screen's draws in play: not here, where the touch screen is not a steady HUD) */
static int rf_bottom_steady(void) { return 0; }
#define rf_bottom_same(same) ((void)(same))
/* The bottom screen in play, on the Switch: the HUD, whose map alone is some 16,000 vertices, 45% of all a frame shades
   there (2026-12-22). While rf_bottom_steady says nothing there is about to change, it is drawn again only once 45 ms have
   passed since it last was (every third frame at 60 FPS); in between its draws are left out (pica_sw_draw), and the copy
   made last stands in for the framebuffer the game meant (bot_for: the game's two). PWR_BOTTOM_MS sets the 45, 0: every
   frame. Decided at each of its transfers, for the draws up to the next. */
#ifdef __SWITCH__
static atomic_int bot_left_out; static uint32_t bot_for[2][2], bot_drawn; static double bot_drawn_at;
int pica_gl_bottom_left_out(void) { return atomic_load_explicit(&bot_left_out, memory_order_relaxed); }
static uint32_t bot_stand_in(uint32_t addr) {   /* under scan_lock */
    for (int i = 0; i < 2; i++) if (bot_for[i][0] == addr && addr) return bot_for[i][1];
    return addr;
}
static void bot_shows(uint32_t out, uint32_t with) {   /* under scan_lock */
    const int i = bot_for[0][0] == out ? 0 : bot_for[1][0] == out ? 1 : !bot_for[0][0] ? 0 : !bot_for[1][0] ? 1 : bot_for[0][0] == bot_drawn ? 1 : 0;
    bot_for[i][0] = out; bot_for[i][1] = with;
}
static void bot_next(void) {
    static double every = -1; if (every < 0) { const char *e = getenv("PWR_BOTTOM_MS"); every = (e ? atof(e) : 45) / 1e3; }
    atomic_store_explicit(&bot_left_out, every > 0 && bot_drawn && rf_bottom_steady() && res_clock() - bot_drawn_at < every, memory_order_relaxed);
}
static void bot_forget(void) { atomic_store(&bot_left_out, 0); bot_drawn = 0; memset(bot_for, 0, sizeof bot_for); }
#else
int pica_gl_bottom_left_out(void) { return 0; }
#define bot_stand_in(a) (a)
#define bot_forget() ((void)0)
#endif
static void bot_reset(void) { bot_forget(); }
int pica_gl_scanout(uint32_t addr, GLuint *tex, uint32_t *w, uint32_t *h, GLsync *done) {   /* the presenter, under the lock */
    addr = bot_stand_in(addr);
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && scans[i].addr == addr) { *tex = scans[i].tex; *w = scans[i].tw; *h = scans[i].th; *done = scans[i].done; return 1; }
    return 0;
}
void pica_gl_scan_shown(GLsync shown) {   /* the presenter, under the lock (flushed) */
    if (scan_shown) glDeleteSync(scan_shown);
    scan_shown = shown;
}
void pica_gl_scanout_invalidate(uint32_t start, uint32_t end) {   /* a GX operation wrote guest bytes in [start, end) */
    /* (only this thread, the GX worker, changes them: without the lock when none is touched, which is nearly always; the
       presenter holds it while it copies the bottom screen's pixels, 0.3 ms a frame of waiting on a Switch) */
    int hit = 0;
    for (int i = 0; i < MAX_SCAN; i++) hit |= scans[i].valid && start < scans[i].end && scans[i].addr < end;
    if (!hit) return;
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && start < scans[i].end && scans[i].addr < end) scans[i].valid = 0;
    pthread_mutex_unlock(&scan_lock);
}
/* The bottom screen's pixels for Samus Returns' compositor (video.c classifies them every frame), read back at 1x from its
   scan-out copy without waiting (pica_vk.c's rb_*): the presenter takes the newest finished one (pica_gl_bottom_pixels) */
#define NRB 4
static struct { GLuint pbo; GLsync fence; uint32_t addr; int pending; GLuint ssbo; uint8_t *map; uint32_t have; int by_cs; } rb[NRB];
static int rb_next;
static GLuint rb_tex;
static uint8_t rb_last[2][240 * 320 * 4]; static uint32_t rb_last_addr[2]; static unsigned rb_last_seq[2], rb_seq;
static void rb_harvest(int k, int wait) {   /* under scan_lock: a finished read-back kept by framebuffer address (two) */
    if (!rb[k].pending || !gl_current()) return;
    if (!wait) { const GLenum st = glClientWaitSync(rb[k].fence, 0, 0); if (st != GL_ALREADY_SIGNALED && st != GL_CONDITION_SATISFIED) return; }
    else glClientWaitSync(rb[k].fence, GL_SYNC_FLUSH_COMMANDS_BIT, 5000000000ull);
    glDeleteSync(rb[k].fence); rb[k].fence = NULL; rb[k].pending = 0;
    const int j = rb_last_addr[0] == rb[k].addr ? 0 : rb_last_addr[1] == rb[k].addr ? 1 : rb_last_seq[0] <= rb_last_seq[1] ? 0 : 1;
    if (rb[k].by_cs) {   /* the compute shader's buffer, mapped for good */
        memcpy(rb_last[j], rb[k].map, sizeof rb_last[j]); rb_last_addr[j] = rb[k].addr; rb_last_seq[j] = ++rb_seq;
        return;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, rb[k].pbo);
    const uint8_t *src = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, sizeof rb_last[j], GL_MAP_READ_BIT);
    if (src) { memcpy(rb_last[j], src, sizeof rb_last[j]); rb_last_addr[j] = rb[k].addr; rb_last_seq[j] = ++rb_seq; }
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}
/* video.c (main thread): the bottom screen's pixels as decode_screen makes them from guest memory (320 x 240 RGBA, x
   across, y down), from the newest finished read-back of the framebuffer at addr, else of the other one; 0 when none */
int pica_gl_bottom_pixels(uint32_t addr, uint8_t *out) {
    if (state != 1) return 0;
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < NRB; i++) rb_harvest(i, 0);
    addr = bot_stand_in(addr);
    int k = rb_last_addr[0] == addr && rb_last_seq[0] ? 0 : rb_last_addr[1] == addr && rb_last_seq[1] ? 1 : -1;
    if (k < 0) k = rb_last_seq[0] > rb_last_seq[1] ? 0 : rb_last_seq[1] ? 1 : -1;
    static unsigned out_seq; static uint8_t *out_to;   /* (what out holds: made again only when there is another) */
    const int same = k >= 0 && out_to == out && out_seq == rb_last_seq[k];
    rf_bottom_same(same);
    out_to = k >= 0 ? out : NULL; if (k >= 0) out_seq = rb_last_seq[k];
    if (k >= 0 && !same) {
        const uint8_t *b = rb_last[k];   /* texture row r = memory line 319 - r, column c = pixel c: screen (x, y) = (row 319 - x, column 239 - y) */
        for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x++) {
            const uint8_t *p = b + ((size_t)(319 - x) * 240 + (size_t)(239 - y)) * 4; uint8_t *d = out + ((size_t)y * 320 + (size_t)x) * 4;
            d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
        }
    }
    pthread_mutex_unlock(&scan_lock);
    return k >= 0;
}
static void scans_drop(void) {
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < MAX_SCAN; i++) { tex_delete(&scans[i].tex); if (scans[i].done) glDeleteSync(scans[i].done); memset(&scans[i], 0, sizeof scans[i]); }
    pthread_mutex_unlock(&scan_lock);
}

#ifdef __SWITCH__
/* A frame's top screen is done: this thread goes on once the GPU has drawn the one before it, so no more than a frame waits
   there. Where the GPU is the slower of the two, four had piled up: each picture was finished 64 ms after it was handed to
   the display, whose three buffers were then all taken, and of the 55 frames a second Federation Force's main menu made, 30
   were shown (2026-12-22). PWR_GL_QUEUE_FRAMES: how many (1; 0: as many as go in) */
static void frame_queued(void) {
    static int most = -1; if (most < 0) { const char *e = getenv("PWR_GL_QUEUE_FRAMES"); most = e ? atoi(e) & 3 : 1; }
    static GLsync f[4]; static unsigned n;
    if (!most) return;
    if (f[n & 3]) glDeleteSync(f[n & 3]);
    f[n & 3] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0); glFlush();
    GLsync *old = &f[(n - (unsigned)most) & 3]; n++;
    if (!*old) return;
    glClientWaitSync(*old, 0, 1000000000ull);
    glDeleteSync(*old); *old = NULL;
}
#endif
/* gsp.c's DisplayTransfer: what Samus Returns' features need from it, and the scan-out copy (1: the CPU's is not needed) */
int pica_gl_display_transfer(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    rf_bottom_frame();   /* a frame was finished: the next bottom-screen draw starts one */
    bloom_out_note(out, flags);
    const uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = out_dim & 0xffff, oh = out_dim >> 16;
#ifdef __SWITCH__
    if (ow == 240 && oh == 320 && pica_gl_bottom_left_out()) {   /* its draws were left out */
        pthread_mutex_lock(&scan_lock); bot_shows(out, bot_drawn); pthread_mutex_unlock(&scan_lock);
        bot_next();
        return 1;
    }
#endif
    static const uint32_t obpp[8] = { 4, 3, 2, 2, 2, 4, 4, 4 };
    pica_gl_scanout_invalidate(out, out + ow * oh * obpp[(flags >> 12) & 7]);
    if (!gl_here()) return 0;
    /* tiled RGBA8 -> linear RGB8, no flip or scaling: the whole target or its first oh memory lines (the bottom screen's
       320 of 400), from the target drawn last at that address that holds them */
    /* RGB8, or RGBA8 and RGB565 (Federation Force's bottom screen, RGB565 in a mission: its bytes had been read back, waited
       for, and converted pixel by pixel on the CPU each frame, 2026-12-20; as pica_vk.c, the copy keeps the target's
       colors as they are; PWR_GL_NO_RGBA_SCANOUT=1: the CPU's again) */
    static int no_rgba = -1; if (no_rgba < 0) no_rgba = getenv("PWR_GL_NO_RGBA_SCANOUT") != NULL;
    const uint32_t ofmt = (flags >> 12) & 7;
    if (((flags >> 8) & 7) != 0 || ofmt > 2 || (ofmt != 1 && no_rgba) || (flags & 0x0300000Bu) || iw != ow || !oh || oh > ih) return 0;
    Surf *src = NULL;
    for (int i = 0; i < nsurf; i++) {
        Surf *c = &surfs[i];
        if (c->depth || c->addr != in || c->w != iw || c->fmt != 0 || !c->synced || c->h < oh || c->h > ih) continue;
        if (!src || c->use_seq > src->use_seq) src = c;
    }
    if (!src) {
        for (int i = 0; i < nsurf; i++) if (surfs[i].addr == in && !surfs[i].depth) FL_SAY("  no scan-out from %ux%u fmt %d, synced %d, drawn %u\n", surfs[i].w, surfs[i].h, surfs[i].fmt, surfs[i].synced, surfs[i].draw_seq);
        return 0;
    }
    if (batch_open) pica_gl_flush();
    const uint32_t S = (uint32_t)cur_scale, W = ow * S, H = oh * S;
    pthread_mutex_lock(&scan_lock);
    int k = -1;
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].tex && scans[i].addr == out && scans[i].w == ow && scans[i].h == oh) { k = i; break; }
    for (int i = 0; k < 0 && i < MAX_SCAN; i++) if (!scans[i].tex) k = i;
    if (k < 0) { pthread_mutex_unlock(&scan_lock); FL_SAY("  no scan-out: no place\n"); return 0; }
    if (!scans[k].tex || scans[k].tw != W || scans[k].th != H) {
        tex_delete(&scans[k].tex);
        scans[k].tex = tex_new(W, H, 0, 1);
        scans[k].addr = out; scans[k].w = ow; scans[k].h = oh; scans[k].tw = W; scans[k].th = H;
    }
    scans[k].end = out + ow * oh * obpp[ofmt];   /* (the same place may come in another format) */
    if (scan_shown) { glWaitSync(scan_shown, 0, GL_TIMEOUT_IGNORED); glDeleteSync(scan_shown); scan_shown = NULL; }   /* after the presenter's reads */
    GPU_MARK("scan-out copies");
    const GLint y0 = (GLint)((src->h - oh) * S);   /* memory line y is texture row h - 1 - y: the lines are the last oh rows */
    blit_color(src->tex, 0, y0, (GLint)W, y0 + (GLint)H, scans[k].tex, 0, 0, (GLint)W, (GLint)H, GL_NEAREST);
    if (scans[k].done) glDeleteSync(scans[k].done);
    scans[k].done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    /* the bottom screen: also filtered to 1x and read back (pica_gl_bottom_pixels: video.c's bottom pixels, which
       Federation Force's view composes from, rf_compose). Samus Returns' is the first 320 lines of a 400-line target,
       Federation Force's a target of its own (2026-12-20: that one had not been read back, and its pixels in guest memory,
       which the GPU's copy stands in for, were the last the CPU had made) */
    if (ow == 240 && oh == 320) {
        const int j = rb_next; rb_next = (rb_next + 1) % NRB;
        rb_harvest(j, 1);   /* (its last use: frames ago) */
        if (!rb_tex) rb_tex = tex_new(240, 320, 0, 1);
        blit_color(scans[k].tex, 0, 0, (GLint)W, (GLint)H, rb_tex, 0, 0, 240, 320, GL_LINEAR);
        /* by the compute shader: glReadPixels into a pixel buffer was done on the CPU by Mesa 20.1's nouveau, which waited
           for the GPU to finish the frame (a third of a Switch's GX thread, and the main thread waited on scan_lock
           meanwhile; 2026-12-21, measured on the console) */
        if (!cs_read_as(rb_tex, 240, 320, &rb[j].ssbo, &rb[j].map, &rb[j].have, &rb[j].fence, 1)) rb[j].by_cs = 1;
        else {
            rb[j].by_cs = 0;
            read_from(rb_tex);
            if (!rb[j].pbo) { glGenBuffers(1, &rb[j].pbo); glBindBuffer(GL_PIXEL_PACK_BUFFER, rb[j].pbo); glBufferData(GL_PIXEL_PACK_BUFFER, 240 * 320 * 4, NULL, GL_STREAM_READ); }
            else glBindBuffer(GL_PIXEL_PACK_BUFFER, rb[j].pbo);
            glReadPixels(0, 0, 240, 320, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            rb[j].fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        }
        rb[j].addr = out; rb[j].pending = 1;
    }
    GPU_MARK("-");
    glFlush();   /* (a fence another context waits for must have been flushed) */
    scans[k].valid = 1;
#ifdef __SWITCH__
    if (ow == 240 && oh == 320) { bot_drawn = out; bot_shows(out, out); bot_drawn_at = res_clock(); bot_next(); }
#endif
    pthread_mutex_unlock(&scan_lock);
#ifdef __SWITCH__
    if (ow == 240 && oh == 400) frame_queued();
#endif
    return 1;   /* the presenter shows the copy: gsp.c skips the CPU's */
}

/* the player's Bloom setting: pica_vk.c bloom_scale */
static void bloom_scale(uint8_t *fsu) {
    float k = rf_bloom();
    if (k >= .999f || !nbloom_out) return;
    if (k < 0) k = 0;
    static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 }, addrr[3] = { 0x085, 0x095, 0x09D };
    const uint32_t te = R(0x080);
    for (int u = 0; u < 3; u++) {
        if (!((te >> u) & 1)) continue;
        const uint32_t a = pa_to_va(R(addrr[u]) << 3); int blurred = 0;
        for (int i = 0; i < nbloom_out; i++) blurred |= bloom_out[i] == a;
        if (!blurred) continue;
        for (int st = 0; st < 5; st++) {
            const uint32_t src = R(tb[st]), s0 = src & 15, s1 = src >> 4 & 15, cmb = R(tb[st] + 2) & 15, next = R(tb[st + 1] + 2) & 15;
            if (cmb != 1 || !((s0 == 3u + (uint32_t)u && s1 == 0xe) || (s0 == 0xe && s1 == 3u + (uint32_t)u)) || (next != 2 && next != 8 && next != 9)) continue;
            uint8_t *c = fsu + (size_t)(tb[st] + 3 - 0x040) * 4;
            for (int ch = 0; ch < 3; ch++) c[ch] = (uint8_t)((float)c[ch] * k + .5f);
        }
    }
}

static int cache_file_lists_only(void) { return !(get_program_binary && program_binary) && !gpu_vs; }

/* ---------------- draws ---------------- */
#define UBO_BYTES (173 * 16)      /* pica.frag's Draw: registers 0x040-0x1DF, 8 + 8 + 8 light vectors, misc, the decoded colors */
#define VS_UBO_BYTES (126 * 16)   /* the vertex shaders' VsDraw: c[96], ib, iu, perm, omap[2], fa[12], fdef[12], xf */
/* the lighting tables and the fog's (light_lut, fog_lut) as pica.frag's RG32F texels: an entry's value and its difference to
   the next. Only the tables that changed go to the GPU. */
static float lut_f[25 * 256][2];
static int lut_decode(void) {   /* 1: a light's range among them (draw_colors) */
    static uint32_t had[25][256]; static int first = 1; int range = first;
    for (int t = 0; t < 25; t++) {
        const uint32_t *src = t < 24 ? light_lut[t] : fog_lut; const size_t n = t < 24 ? 256 : 128;
        if (!first && !memcmp(had[t], src, n * 4)) continue;
        memcpy(had[t], src, n * 4); range |= t >= 16 && t < 24;
        float (*f)[2] = &lut_f[t * 256];
        if (t < 24) for (size_t i = 0; i < n; i++) { const uint32_t e = src[i]; const float d = (float)(e >> 12 & 0x7ff) / 2047.f; f[i][0] = (float)(e & 0xfff) / 4095.f; f[i][1] = e >> 23 & 1 ? -d : d; }
        else for (size_t i = 0; i < n; i++) { const uint32_t e = src[i]; int d = (int)(e & 0x1fff); if (d >= 0x1000) d -= 0x2000; f[i][0] = (float)(e >> 13 & 0x7ff) / 2047.f; f[i][1] = (float)d / 2047.f; }
        glBufferSubData(GL_TEXTURE_BUFFER, (GLintptr)t * 256 * 8, (GLsizeiptr)(n * 8), f);
    }
    first = 0;
    return range;
}
/* pica.frag's decoded colors (DECODED), from the draw's registers as they go to it (fsu: bloom_scale's changes too) */
static void draw_colors(uint8_t *fsu) {
    static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 }, bd[3] = { 0x081, 0x091, 0x099 };
    static float by[256]; if (!by[255]) for (int i = 0; i < 256; i++) by[i] = (float)i / 255.f;
    const uint32_t *r = (const uint32_t *)fsu - 0x040; float *o = (float *)(fsu + 129 * 16);
    #define LIGHT(v) do { const uint32_t v_ = (v); o[0] = by[v_ >> 20 & 255]; o[1] = by[v_ >> 10 & 255]; o[2] = by[v_ & 255]; o[3] = 0; o += 4; } while (0)
    #define COLOR(v) do { const uint32_t v_ = (v); o[0] = by[v_ & 255]; o[1] = by[v_ >> 8 & 255]; o[2] = by[v_ >> 16 & 255]; o[3] = by[v_ >> 24]; o += 4; } while (0)
    for (int l = 0; l < 8; l++) for (int k = 0; k < 4; k++) LIGHT(r[0x140 + 0x10 * l + k]);
    LIGHT(r[0x1C0]);
    for (int i = 0; i < 6; i++) COLOR(r[tb[i] + 3]);
    COLOR(r[0x0FD]); COLOR(r[0x0E1]);
    for (int i = 0; i < 3; i++) COLOR(r[bd[i]]);
    /* what the shader leaves out for a light: its table's value past its range and before it, its highlights without a color */
    o = (float *)(fsu + 104 * 16); const float *col = (const float *)(fsu + 129 * 16);
    for (int l = 0; l < 8; l++) {
        const float *q = col + 16 * l, (*t)[2] = &lut_f[(16 + l) * 256];
        o[4 * l + 3] = q[0] != 0 || q[1] != 0 || q[2] != 0; o[32 + 4 * l + 3] = q[4] != 0 || q[5] != 0 || q[6] != 0;
        o[64 + 4 * l + 2] = t[255][0] + t[255][1]; o[64 + 4 * l + 3] = t[0][0];
    }
    #undef LIGHT
    #undef COLOR
}
static const GLenum blend_factor[15] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR,
    GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR,
    GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE };
static const GLenum blend_eq[5] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX };
static const GLenum compare[8] = { GL_NEVER, GL_ALWAYS, GL_EQUAL, GL_NOTEQUAL, GL_LESS, GL_LEQUAL, GL_GREATER, GL_GEQUAL };
static const GLenum stencil_op[8] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
static GLenum bfac(uint32_t f) { return f < 15 ? blend_factor[f] : GL_ONE; }
static GLenum beq(uint32_t e) { return e < 5 ? blend_eq[e] : GL_FUNC_ADD; }

static void apply(const DrawSetup *d) {
    const int all = !st_valid;
    if (all || bound_fbo != d->fbo) { glBindFramebuffer(GL_FRAMEBUFFER, d->fbo); bound_fbo = d->fbo; }
    if (all || last.prog != d->prog) {
        if (sso) { glUseProgram(0); PICA_GL_HOLD(); sso_bind(d->prog); }   /* (glUseProgram 0: a program made current would win over it) */
        else glUseProgram(d->prog);
    }
    if (all || memcmp(last.vp, d->vp, sizeof d->vp)) glViewport(d->vp[0], d->vp[1], d->vp[2], d->vp[3]);
    if (!scissor_on) { glEnable(GL_SCISSOR_TEST); scissor_on = 1; }
    if (all || memcmp(last.sc, d->sc, sizeof d->sc)) glScissor(d->sc[0], d->sc[1], d->sc[2], d->sc[3]);
    if (all || last.blend != d->blend) { if (d->blend) glEnable(GL_BLEND); else glDisable(GL_BLEND); }
    if (all || memcmp(last.sfac, d->sfac, sizeof d->sfac) || memcmp(last.dfac, d->dfac, sizeof d->dfac))
        glBlendFuncSeparate(d->sfac[0], d->dfac[0], d->sfac[1], d->dfac[1]);
    if (all || memcmp(last.eq, d->eq, sizeof d->eq)) glBlendEquationSeparate(d->eq[0], d->eq[1]);
    if (all || memcmp(last.bc, d->bc, sizeof d->bc)) glBlendColor(d->bc[0], d->bc[1], d->bc[2], d->bc[3]);
    if (all || last.cmask != d->cmask) glColorMask(d->cmask & 1, (d->cmask >> 1) & 1, (d->cmask >> 2) & 1, (d->cmask >> 3) & 1);
    if (all || last.dt != d->dt) { if (d->dt) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST); }
    if (all || last.dw != d->dw) glDepthMask(d->dw);
    if (all || last.dfn != d->dfn) glDepthFunc(d->dfn);
    if (all || last.ste != d->ste) { if (d->ste) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST); }
    if (all || last.sfn != d->sfn || last.sref != d->sref || last.scmask != d->scmask) glStencilFunc(d->sfn, d->sref, d->scmask);
    if (all || memcmp(last.sop, d->sop, sizeof d->sop)) glStencilOp(d->sop[0], d->sop[1], d->sop[2]);
    if (all || last.swmask != d->swmask) glStencilMask(d->swmask);
    if (all || last.cull != d->cull) {
        if (!d->cull) glDisable(GL_CULL_FACE);
        else { glEnable(GL_CULL_FACE); glCullFace(d->cull == 1 ? GL_BACK : GL_FRONT); }
    }
    last = *d; st_valid = 1;
}

static void pica_gl_draw_(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                          const uint32_t *slots, uint32_t n, int topo);
void pica_gl_draw(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                  const uint32_t *slots, uint32_t n, int topo) {
    PROF(5, pica_gl_draw_(vcache, vlist_index, vlist_slot, nvlist, slots, n, topo));
}
/* vcache: the CPU-shaded vertices by cache slot, or NULL to shade on the GPU (pica_vk_draw's meaning) */
/* where a draw goes: its scale and move in clip space (worked out before its vertices are shaded when they go straight to
   the GPU's buffer: pica_gl_spot), 0: left out */
static struct { float msx, msy, ucy, udy, udx, uclip, near_k, near_w; int known; } place;
static int draw_place(const Vtx *vcache, const uint32_t *vlist_slot, uint32_t nvlist, uint32_t n) {
    /* Samus Returns' single screen: the title menus' backdrop quads on the bottom screen are left out, and the top screen's
       world draws are squeezed to 16:9 and zoomed in clip space (pica_vk.c, the same) */
    float msx = 1, msy = 1, ucy = 0, udy = 0, udx = 0, uclip = 0;   /* (ucy, udy, uclip: pica_sw.c pica_top_ui_scale's g_ui_*) */
    float near_k = 0, near_w = 0;   /* a further scale for what is nearer than near_w (the vertex shader's xf.z, xf.w) */
    if (rf_single()) {
        const uint32_t fw = R(0x11E) & 0x7ff, fh = ((R(0x11E) >> 12) & 0x3ff) + 1;
        if (fw == 240 && fh == 320) {
            const uint32_t dim = R(0x082);
            const int quad = n == 6 && (R(0x080) & 1) && (dim >> 16 & 0x7ff) == 1024 && (dim & 0x7ff) == 512 && (R(0x08E) & 15) == 7;
            if (rf_skip_bottom_draw(quad)) return 0;
        } else rf_bottom_frame();
        if (f24(R(0x041)) == 120.f && f24(R(0x043)) == 200.f) {   /* the top screen's viewport */
            static float world_px;
            const V4 c3 = pica_vs_cf[3];
            const int camera = c3.x == 0.f && c3.y == 0.f && c3.z == -1.f && c3.w == 0.f, depth = R(0x107) & 1, shadow = (R(0x100) & 3) == 3;
            const float px = -pica_vs_cf[1].x;
            if (depth && !shadow) {
                rf_world_scale(&msx, &msy);
                if (camera) { const float g = rf_fov_gain(px); msx *= g; msy *= g; world_px = px; }
                {   /* Federation Force's arm cannon and the effects at it: as at the game's field of view (rf/ff_screen.cpp) */
                    extern int g_samus_returns; extern float ff_arm_gain(unsigned shader, float *near_w);
                    if (!g_samus_returns) near_k = ff_arm_gain(R(0x2BA) & 0xffff, &near_w);
                }
            } else if (depth && camera && world_px > 0.f && fabsf(px - world_px) < 1e-3f * world_px) {
                msx = msy = rf_fov_gain(px);
            } else if (!depth && vcache && pica_top_ui()) {
                extern float g_ui_cy, g_ui_dy, g_ui_dx, g_ui_clip;
                pica_top_ui_scale(vcache, vlist_slot, nvlist, &msx, &msy);   /* the game's interface (pica_sw.c) */
                ucy = g_ui_cy; udy = g_ui_dy; udx = g_ui_dx; uclip = g_ui_clip;
            }
        }
    }
    place.msx = msx; place.msy = msy; place.ucy = ucy; place.udy = udy; place.udx = udx; place.uclip = uclip; place.near_k = near_k; place.near_w = near_w;
    return 1;
}
/* The next draw's vertices, shaded straight into the GPU's mapped buffer (pica_sw.c, the Switch): room for nv of them, for
   a draw of n indices, and the scale they take; NULL: the draw is left out. as_is: the game's own 16-bit indices, from lo
   on; in_order: 0, 1, 2 ... */
static GLintptr spot_off = -1; static const uint16_t *spot_idx; static uint32_t spot_lo; static int spot_in_order;
static GLsizeiptr draw_worst(size_t verts_and_attrs, size_t nidx) { return (GLsizeiptr)(UBO_BYTES + VS_UBO_BYTES + verts_and_attrs + nidx * 4) + 3 * ubo_align + 256 + (GLsizeiptr)sizeof(Vtx) + 16; }
int pica_gl_mine(void) { return state == 1 && pthread_equal(owner, pthread_self()); }
int pica_gl_spot_fits(uint32_t nv, uint32_t n) { return pica_gl_on() && dmap && draw_worst((size_t)nv * sizeof(Vtx), 3 * (size_t)n) + (GLsizeiptr)sizeof(Vtx) <= dbuf_most(); }
Vtx *pica_gl_spot(uint32_t nv, uint32_t n, const uint16_t *as_is, uint32_t lo, int in_order, float *sx, float *sy) {
    spot_off = -1; place.known = 0;
    if (!gl_here() || !dmap || !draw_place(NULL, NULL, nv, n)) return NULL;
    place.known = 1; *sx = place.msx; *sy = place.msy;
    dbuf_room(draw_worst((size_t)nv * sizeof(Vtx), 3 * (size_t)n) + (GLsizeiptr)sizeof(Vtx));   /* (the rest of the draw's data fits behind them: one segment, one fence) */
    spot_off = align_up(dused, (GLintptr)sizeof(Vtx)); dused = spot_off + (GLintptr)((size_t)nv * sizeof(Vtx));
    spot_idx = as_is; spot_lo = lo; spot_in_order = in_order;
    return (Vtx *)(dmap + spot_off);
}
static void pica_gl_draw_(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                          const uint32_t *slots, uint32_t n, int topo) {
    const int gpu = vcache == NULL;
    if (!gl_here() || (gpu && !gpu_vs)) return;
    if (!place.known && !draw_place(vcache, vlist_slot, nvlist, n)) return;
    place.known = 0;
    const float msx = place.msx, msy = place.msy, ucy = place.ucy, udy = place.udy, udx = place.udx, uclip = place.uclip, near_k = place.near_k, near_w = place.near_w;
    const GLintptr spot = spot_off; spot_off = -1;   /* (>= 0: the vertices are there already) */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (ensure_pass()) return;
        GLuint tex[3]; int flush = 0;
        const uint32_t tex_en = R(0x080);
        for (int u = 0; u < 3 && !flush; u++) PROF(2, tex[u] = (tex_en >> u) & 1 ? tex_get(u, &flush) : white);
        if (flush) {   /* a target drawn in this list overlaps a texture: into guest memory first */
            if (attempt) { fprintf(stderr, "pica_gl: a draw's texture overlaps its own target, dropped\n"); return; }
            pica_gl_flush(); continue;
        }
        /* indices: lists, strips (alternate winding as pica_sw.c) and fans -> a triangle list over the distinct vertices */
        static uint32_t remap[65536], tri_idx[3 * 65536];
        uint32_t nidx = 0;
        const int dense = vcache && pica_slots_dense;   /* the slots are the list's positions (pica_sw_draw) */
        if (dense) nidx = n < 3 ? 0 : topo == 1 || topo == 2 ? 3 * (n - 2) : n / 3 * 3;
        else {
        #define PUT(a, b, c) (tri_idx[nidx++] = (a), tri_idx[nidx++] = (b), tri_idx[nidx++] = (c))
        if (topo == 1) { for (uint32_t i = 2; i < n; i++) { if (i & 1) PUT(i - 1, i - 2, i); else PUT(i - 2, i - 1, i); } }
        else if (topo == 2) { for (uint32_t i = 2; i < n; i++) PUT(0, i - 1, i); }
        else { for (uint32_t i = 0; i + 2 < n; i += 3) PUT(i, i + 1, i + 2); }
        #undef PUT
        }
        if (!nidx) return;
        if (!dense) for (uint32_t i = 0; i < nvlist; i++) remap[vlist_slot[i]] = i;
        /* the program: the vertex shader (the translation once it is ready, else the interpreter; or pica.vert) with the
           fragment shader specialized for this draw, else the generic one */
        const int nd = (R(0x06D) & 1) && (R(0x04D) & 0xffffff) == 0xBF0000 && (R(0x04E) & 0x7fffff) == 0;   /* the usual depth mapping: no gl_FragDepth */
        uint32_t sc[NSC]; uint64_t fspec = 0;
        if (spec_on) { draw_sc(sc); fspec = spec_key(sc, nd); }
        uint32_t vs = VS_CPU;
        if (gpu) { const int gi = gen_current(); vs = gi >= 0 ? VS_GEN + (uint32_t)gi : VS_INTERP; }
        GLuint program = spec_on ? prog_ready(vs, fspec, nd, sc) : 0;
        if (!program && vs >= VS_GEN) program = prog_ready(vs, (uint64_t)nd, nd, NULL);   /* the translation with the generic one */
        if (!program) { vs = gpu ? VS_INTERP : VS_CPU; program = gpu ? prog_interp[nd] : prog_cpu[nd]; }
        const int interp = vs == VS_INTERP;
        /* Attributes for the GPU vertex shaders: the translations read the game's vertex bytes themselves (each loader's used
           range of vertices, copied as it is); the CPU converts them to vec4s for immediate mode, the interpreter, unaligned
           data and sparse index ranges, described to fetch() the same way (f32 x4, stride nattr * 16) */
        static uint8_t vsu[VS_UBO_BYTES];
        struct { uint32_t src, len, roff, used; } ld[12];
        int raw = 0; uint32_t imin = 0, nattr = 0; size_t asize = 0;
        if (gpu) {
            uint32_t *fa = (uint32_t *)(vsu + 101 * 16); float *fdef = (float *)(vsu + 113 * 16);
            nattr = (uint32_t)pica_num_attrs();
            static int noraw = -1; if (noraw < 0) noraw = getenv("PWR_VK_CPU_FETCH") != NULL;
            if (!interp && !noraw) {
                FetchOp op[48]; V4 def[16];
                const int nop = pica_fetch_ops(op, def);
                int ok = nop >= 0 && nattr <= 12;
                uint32_t seen = 0, imax = 0; imin = UINT32_MAX;
                for (uint32_t i = 0; ok && i < nvlist; i++) { if (vlist_index[i] < imin) imin = vlist_index[i]; if (vlist_index[i] > imax) imax = vlist_index[i]; }
                if (ok && nvlist && imax - imin + 1 > 4 * nvlist + 64) ok = 0;   /* sparse: most of the range unused */
                memset(ld, 0, sizeof ld);
                for (int o = 0; ok && o < nop; o++) {
                    const uint32_t sz = op[o].type < 2 ? 1 : op[o].type == 2 ? 2 : 4, al = sz == 4 ? 3 : sz == 2 ? 1 : 0;
                    if ((seen >> op[o].dst & 1) || (op[o].addr & al) || (op[o].stride & al)) { ok = 0; break; }
                    seen |= 1u << op[o].dst;
                    const uint32_t lo = op[o].addr + imin * op[o].stride, hi = op[o].addr + imax * op[o].stride + op[o].n * sz;
                    if (!ld[op[o].loader].used) { ld[op[o].loader].used = 1; ld[op[o].loader].src = lo; ld[op[o].loader].len = hi; }
                    else { if (lo < ld[op[o].loader].src) ld[op[o].loader].src = lo; if (hi > ld[op[o].loader].len) ld[op[o].loader].len = hi; }
                }
                if (ok) {
                    for (int l = 0; l < 12; l++) if (ld[l].used) {
                        ld[l].src &= ~3u; ld[l].len = (ld[l].len - ld[l].src + 3) & ~3u;
                        ld[l].roff = (uint32_t)asize; asize += ld[l].len;
                    }
                    for (uint32_t a = 0; a < 12; a++) { fa[4 * a] = fa[4 * a + 1] = fa[4 * a + 2] = fa[4 * a + 3] = 0; memcpy(fdef + 4 * a, a < nattr ? &def[a] : &(V4){ 0, 0, 0, 1 }, 16); }
                    for (int o = 0; o < nop; o++) {
                        uint32_t *f = fa + 4 * op[o].dst;
                        f[0] = ld[op[o].loader].roff + (op[o].addr + imin * op[o].stride - ld[op[o].loader].src);
                        f[1] = op[o].stride; f[2] = op[o].type | (uint32_t)op[o].n << 4 | 0x100u;
                    }
                    raw = 1;
                }
            }
            if (!raw) {
                for (uint32_t a = 0; a < 12; a++) { fa[4 * a] = a * 16; fa[4 * a + 1] = nattr * 16; fa[4 * a + 2] = 3 | 4 << 4 | 0x100u; fa[4 * a + 3] = 0; memset(fdef + 4 * a, 0, 16); }
                asize = (size_t)nvlist * nattr * 16;
                imin = 0;
            }
            memcpy(vsu, pica_vs_cf, 96 * 16);
            uint32_t *w = (uint32_t *)(vsu + 96 * 16);
            w[0] = R(0x2B0); w[1] = R(0x2BA) & 0xffff; w[2] = R(0x2BD); w[3] = R(0x04F);
            w[4] = R(0x2B1); w[5] = R(0x2B2); w[6] = R(0x2B3); w[7] = R(0x2B4);
            w[8] = R(0x2BB); w[9] = R(0x2BC); w[10] = nattr; w[11] = 0;   /* (w[11]: where the attributes start, below) */
            for (int i = 0; i < 7; i++) w[12 + i] = R(0x050 + i);
            w[19] = 0;
            float *xf = (float *)(vsu + 125 * 16); xf[0] = msx; xf[1] = msy; xf[2] = near_k; xf[3] = near_w;   /* clip-space scale (above) */
            if (prog_version != pica_vs_version) {
                glBindBuffer(GL_TEXTURE_BUFFER, prog_buf); glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof pica_vs_prog, pica_vs_prog);
                prog_version = pica_vs_version;
            }
        }
        /* the fragment shader's uniforms: registers 0x040-0x1DF and the decoded light parameters (pica_vk.c) */
        static uint8_t fsu[UBO_BYTES], last_fsu[UBO_BYTES]; static GLintptr last_fs_off = -1; static unsigned last_fs_gen;
        static uint32_t fs_regs[416]; static int fs_known, fs_new;   /* (all of it comes from the registers, and the player's Bloom) */
        if (lut_version != light_lut_version) {   /* the LUTs changed (shader: lut[6144 + i] is the fog's) */
            glBindBuffer(GL_TEXTURE_BUFFER, lut_buf);
            if (lut_decode()) fs_known = 0;
            lut_version = light_lut_version;
        }
        if (!fs_known || memcmp(fs_regs, &pica_regs[0x040], sizeof fs_regs) || rf_bloom() < .999f) {
        fs_new = fs_known = 1; memcpy(fs_regs, &pica_regs[0x040], sizeof fs_regs);
        memcpy(fsu, &pica_regs[0x040], 104 * 16);
        float *lf = (float *)(fsu + 104 * 16);
        for (int l = 0; l < 8; l++) {
            const int b = 0x140 + 0x10 * l;
            lf[4 * l + 0] = pica_f16(R(b + 4)); lf[4 * l + 1] = pica_f16(R(b + 4) >> 16); lf[4 * l + 2] = pica_f16(R(b + 5)); lf[4 * l + 3] = 0;
            int sx = (int)(R(b + 6) & 0x1fff), sy = (int)((R(b + 6) >> 16) & 0x1fff), sz = (int)(R(b + 7) & 0x1fff);
            if (sx & 0x1000) sx -= 0x2000; if (sy & 0x1000) sy -= 0x2000; if (sz & 0x1000) sz -= 0x2000;
            lf[32 + 4 * l + 0] = (float)sx / 2047.f; lf[32 + 4 * l + 1] = (float)sy / 2047.f; lf[32 + 4 * l + 2] = (float)sz / 2047.f; lf[32 + 4 * l + 3] = 0;
            lf[64 + 4 * l + 0] = pica_f20(R(b + 0xA)); lf[64 + 4 * l + 1] = pica_f20(R(b + 0xB)); lf[64 + 4 * l + 2] = lf[64 + 4 * l + 3] = 0;
        }
        lf[96] = f24(R(0x04D)); lf[97] = f24(R(0x04E)); lf[98] = lf[99] = 0;
        bloom_scale(fsu);
        draw_colors(fsu);
        }
        /* the draw's data in one upload into dbuf, each part where its use wants it aligned: the fragment shader's uniforms
           (the last draw's when they are the same), the vertex shader's, the attributes (or the CPU-shaded vertices, at a
           multiple of their size: drawn with a base vertex), the indices */
        const size_t vbytes = gpu || spot >= 0 ? 0 : (size_t)nvlist * sizeof(Vtx);
        int fs_same = last_fs_off >= 0 && last_fs_gen == dgen && (!fs_new || !memcmp(fsu, last_fsu, sizeof fsu));   /* (fs_new: made again since the last one written) */
        const GLsizeiptr worst = draw_worst(asize + vbytes, nidx);
        if (worst > dbuf_most()) { fprintf(stderr, "pica_gl: a draw's data does not fit, dropped\n"); return; }
        { const unsigned g = dgen; dbuf_room(worst); if (dgen != g) fs_same = 0; }
        GLintptr cur = dused, first = -1, off_fs = last_fs_off, off_vs = 0, off_attr = 0, off_vtx = 0;
        if (!fs_same) { off_fs = align_up(cur, ubo_align); cur = off_fs + UBO_BYTES; first = off_fs; }
        if (gpu) {
            off_vs = align_up(cur, ubo_align); if (first < 0) first = off_vs; cur = off_vs + VS_UBO_BYTES;
            off_attr = align_up(cur, 256); cur = off_attr + (GLintptr)(asize ? asize : 16);
        } else if (spot >= 0) { off_vtx = spot - (GLintptr)(spot_idx ? spot_lo : 0) * (GLintptr)sizeof(Vtx); if (first < 0) first = cur; }   /* (the game's indices count from its first vertex) */
        else { off_vtx = align_up(cur, (GLintptr)sizeof(Vtx)); if (first < 0) first = off_vtx; cur = off_vtx + (GLintptr)vbytes; }
        const GLintptr off_idx = align_up(cur, 4); cur = off_idx + (GLintptr)nidx * (dense ? 2 : 4);
        uint8_t *st = dmap ? dmap + first : scratch((size_t)(cur - first));
        if (!st) return;
        if (!fs_same) { memcpy(st + (off_fs - first), fsu, sizeof fsu); memcpy(last_fsu, fsu, sizeof fsu); last_fs_off = off_fs; last_fs_gen = dgen; fs_new = 0; }
        uint32_t *idx = (uint32_t *)(st + (off_idx - first));
        if (gpu) {
            ((uint32_t *)(vsu + 96 * 16))[11] = (uint32_t)(interp ? off_attr / 16 : off_attr / 4);   /* where this draw's attributes start: vec4s, or words */
            memcpy(st + (off_vs - first), vsu, sizeof vsu);
            uint8_t *ad = st + (off_attr - first);
            if (raw) { for (int l = 0; l < 12; l++) if (ld[l].used) memcpy(ad + ld[l].roff, g_mem + ld[l].src, ld[l].len); }
            else pica_fetch_attrs_n(vlist_index, nvlist, (V4 *)ad);
            if (raw) for (uint32_t i = 0; i < nidx; i++) idx[i] = vlist_index[remap[slots[tri_idx[i]]]] - imin;   /* the vertex's own index */
            else for (uint32_t i = 0; i < nidx; i++) idx[i] = remap[slots[tri_idx[i]]];
        } else {
            /* (only written, in order: st can be the GPU's own mapping, which is slow to read back: scaling the positions there
               took a quarter of this function's time on a Switch, 2026-12-22) */
            Vtx *vd = (Vtx *)(st + (off_vtx - first));
            const int moved = msx != 1 || msy != 1 || udy != 0 || udx != 0;
            if (spot >= 0) ;   /* (shaded in place, or being shaded: pica_sw.c aq_shade) */
            else if (dense && !moved) memcpy(vd, vcache, (size_t)nvlist * sizeof(Vtx));
            else for (uint32_t i = 0; i < nvlist; i++) {
                Vtx v = vcache[dense ? i : vlist_slot[i]];
                if (moved) {   /* (around ucy, then moved by udy and udx: pica_top_ui_scale) */
                    const float w = v.pos.w;
                    v.pos.x = v.pos.x * msx + udx * w; v.pos.y = (v.pos.y - ucy * w) * msy + (ucy + udy) * w;
                }
                vd[i] = v;
            }
            if (dense) {
                uint16_t *o = (uint16_t *)idx;
                #define TRIANGLES(at) \
                    if (topo == 1) for (uint32_t i = 2; i < n; i++, o += 3) { const uint32_t odd = i & 1; o[0] = (uint16_t)at(i - 2 + odd); o[1] = (uint16_t)at(i - 1 - odd); o[2] = (uint16_t)at(i); } \
                    else if (topo == 2) for (uint32_t i = 2; i < n; i++, o += 3) { o[0] = (uint16_t)at(0); o[1] = (uint16_t)at(i - 1); o[2] = (uint16_t)at(i); } \
                    else for (uint32_t i = 0; i < nidx; i++) o[i] = (uint16_t)at(i);
                #define AT_SLOT(k) slots[k]
                #define AT_GAME(k) spot_idx[k]
                #define AT_SELF(k) (k)
                if (spot >= 0 && spot_idx) { if (topo != 1 && topo != 2) memcpy(o, spot_idx, (size_t)nidx * 2); else { TRIANGLES(AT_GAME) } }
                else if (spot >= 0 && spot_in_order) { TRIANGLES(AT_SELF) }
                else { TRIANGLES(AT_SLOT) }
                #undef TRIANGLES
                #undef AT_SLOT
                #undef AT_GAME
                #undef AT_SELF
            } else for (uint32_t i = 0; i < nidx; i++) idx[i] = remap[slots[tri_idx[i]]];
        }
        if (!dmap) PROF(3, {
            void *m = glMapBufferRange(GL_COPY_WRITE_BUFFER, first, cur - first,
                                       0x0002 /* GL_MAP_WRITE_BIT */ | 0x0004 /* GL_MAP_INVALIDATE_RANGE_BIT */ | 0x0020 /* GL_MAP_UNSYNCHRONIZED_BIT */);
            if (m) { memcpy(m, st, (size_t)(cur - first)); glUnmapBuffer(GL_COPY_WRITE_BUFFER); }
            else glBufferSubData(GL_COPY_WRITE_BUFFER, first, cur - first, st);
        });
        dused = cur;
        glBindBufferRange(GL_UNIFORM_BUFFER, 0, dbuf, off_fs, UBO_BYTES);
        if (gpu) glBindBufferRange(GL_UNIFORM_BUFFER, 1, dbuf, off_vs, VS_UBO_BYTES);
        /* fixed-function state (pica_vk.c's pipeline key and dynamic state) */
        const uint32_t om = R(0x107), bl = R(0x101), kc = R(0x103);
        const int depth_on = cur_d && ((R(0x114) & 3) || (R(0x115) & 3)), color_on = (R(0x113) & 15) != 0;
        DrawSetup d; memset(&d, 0, sizeof d);
        d.fbo = fbo_for(cur_c->tex, cur_d ? cur_d->tex : 0); d.prog = program;
        const float vw = f24(R(0x041)), vh = f24(R(0x043)), S = (float)cur_scale;
        int vx = (int)(R(0x068) & 0x3ff), vy = (int)(R(0x068) >> 16 & 0x3ff);
        if (vx & 0x200) vx -= 0x400; if (vy & 0x200) vy -= 0x400;
        d.vp[0] = (GLint)lroundf((float)vx * S); d.vp[1] = (GLint)lroundf((float)vy * S); d.vp[2] = (GLint)lroundf(2 * vw * S); d.vp[3] = (GLint)lroundf(2 * vh * S);
        d.sc[2] = (GLint)(cur_c->w * (uint32_t)cur_scale); d.sc[3] = (GLint)(cur_c->h * (uint32_t)cur_scale);
        if (R(0x065) & 3) {
            int ax = (int)(R(0x066) & 0x3ff), ay = (int)(R(0x066) >> 16 & 0x3ff), bx = (int)(R(0x067) & 0x3ff), by = (int)(R(0x067) >> 16 & 0x3ff);
            if (bx >= (int)cur_c->w) bx = (int)cur_c->w - 1; if (by >= (int)cur_c->h) by = (int)cur_c->h - 1;
            const int K = cur_scale;
            d.sc[0] = ax * K; d.sc[1] = ay * K; d.sc[2] = bx >= ax ? (bx - ax + 1) * K : 0; d.sc[3] = by >= ay ? (by - ay + 1) * K : 0;
        }
        if (uclip > 0.f) {   /* cut where the 3DS screen ends across (pica_top_ui_scale: an interface band across the whole width) */
            const GLint lo = (GLint)lroundf((1.f + udy - uclip) * vh * S + (float)vy * S), hi = (GLint)lroundf((1.f + udy + uclip) * vh * S + (float)vy * S);
            GLint a = d.sc[1], z = d.sc[1] + d.sc[3];
            if (a < lo) a = lo;
            if (z > hi) z = hi;
            d.sc[1] = a; d.sc[3] = z > a ? z - a : 0;
        }
        d.blend = (uint8_t)((R(0x100) >> 8) & 1);
        d.sfac[0] = bfac(bl >> 16 & 15); d.dfac[0] = bfac(bl >> 20 & 15); d.eq[0] = beq(bl & 7);
        d.sfac[1] = bfac(bl >> 24 & 15); d.dfac[1] = bfac(bl >> 28 & 15); d.eq[1] = beq(bl >> 8 & 7);
        {   /* the game leaves blending on with "the new color, nothing of the old": drawn without it, the GPU need not read the target */
            static int always = -1; if (always < 0) always = getenv("PWR_GL_BLEND_ALWAYS") != NULL;
            if (!always && d.blend && (bl >> 16 & 0xffff) == 0x0101 && !(bl & 7) && !(bl >> 8 & 7)) d.blend = 0;
        }
        d.bc[0] = (kc & 255) / 255.f; d.bc[1] = (kc >> 8 & 255) / 255.f; d.bc[2] = (kc >> 16 & 255) / 255.f; d.bc[3] = (kc >> 24) / 255.f;
        d.cmask = (uint8_t)(color_on ? (om >> 8) & 15 : 0);
        /* PICA writes depth with the test off (the game's depth-clearing quads); OpenGL only with it on: ALWAYS then */
        d.dt = (uint8_t)(depth_on && (om & 1)); d.dw = (uint8_t)(depth_on && ((om >> 12) & 1)); d.dfn = compare[om >> 4 & 7];
        if (d.dw && !d.dt) { d.dt = 1; d.dfn = GL_ALWAYS; }
        const uint32_t sf = R(0x105), so = R(0x106);
        d.ste = (uint8_t)(depth_on && (sf & 1) && cur_d->fmt == 3);
        d.sfn = compare[sf >> 4 & 7]; d.sref = (GLint)(sf >> 16 & 255); d.scmask = sf >> 24; d.swmask = (R(0x115) & 3) ? (sf >> 8 & 255) : 0;
        d.sop[0] = stencil_op[so & 7]; d.sop[1] = stencil_op[so >> 4 & 7]; d.sop[2] = stencil_op[so >> 8 & 7];
        const int cm = (int)(R(0x040) & 3);   /* pica_sw.c's cull modes, Vulkan's sense (glFrontFace at the start) */
        d.cull = (uint8_t)(cm == 1 ? 1 : cm == 2 ? 2 : 0);
        if (cur_d && (d.dt || d.dw || d.ste)) surf_sync(cur_d);
        if (gmap_level() > 1) {
            static uint64_t keys[256]; static int nkeys; int k = 0; while (k < nkeys && keys[k] != fspec) k++;
            if (k == nkeys && nkeys < 256) {
                keys[nkeys++] = fspec;
                char w[NSC * 9 + 1]; for (int q = 0; q < NSC; q++) snprintf(w + 9 * q, 10, " %08x", sc[q]);
                fprintf(stderr, "gpu map: fs%d nd %d sc%s\n", k, nd, w);
            }
            GPU_MARK(gmap_name("[%x+%x %dx%d fs%d%s%s%s%s%s]", cur_c->addr >> 12 & 0xfff, cur_d ? cur_d->addr >> 12 & 0xfff : 0, d.sc[2], d.sc[3], k, d.blend ? " blend" : "", d.dt ? " test" : "", d.dw ? " write" : "", nd ? "" : " fragdepth", d.cmask ? "" : " nocolor"));
        }
        PROF(4, apply(&d);
             for (int u = 0; u < 3; u++) {
                 if (unit_tex[u] != tex[u]) { activate(u); glBindTexture(GL_TEXTURE_2D, tex[u]); unit_tex[u] = tex[u]; }
                 const GLuint smp = sampler_for(u);
                 if (unit_smp[u] != smp) { glBindSampler((GLuint)u, smp); unit_smp[u] = smp; }
             }
             if (gpu) { bind_vao(vao_gpu); glDrawElements(GL_TRIANGLES, (GLsizei)nidx, GL_UNSIGNED_INT, (const void *)off_idx); }
             else { bind_vao(vao); glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)nidx, dense ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, (const void *)off_idx, (GLint)(off_vtx / (GLintptr)sizeof(Vtx))); });
        cur_c->draw_seq = ++surf_seq;
        cur_c->dirty_batch = batch_no;   /* (depth targets are not marked, as in pica_vk.c: their write-back stays unused) */
        g_vk_draws++; g_vk_verts += nvlist; g_vk_idx += nidx;
        return;
    }
}
