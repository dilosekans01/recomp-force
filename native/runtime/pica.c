/* PICA200 command-list processor.
 * A list is a sequence of {u32 param, u32 header} pairs. header: bits 0-15 register id, 16-19 byte-enable mask,
 * 20-27 number of extra params that follow, bit 31 = extra params go to consecutive registers (else same register).
 * The list is padded so every command starts 8-byte aligned. Draws are triggered by writes to 0x22E (DrawArrays)
 * and 0x22F (DrawElements). Upload ports and draws are handed to the software pipeline in pica_sw.c. */
#include "pica_int.h"
#include "state.h"
#include "rf/rf.h"
#include <math.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>

#define PICA_REG_COUNT 0x300
uint32_t pica_regs[PICA_REG_COUNT];

#define regs pica_regs
void pica_sw_write(uint32_t id, uint32_t v);
void pica_sw_draw(int indexed);
void pica_sw_imm_flush(void);
void pica_sw_uniforms(const void *words, uint32_t n);
static uint32_t n_lists, n_draws;
static pthread_mutex_t P = PTHREAD_MUTEX_INITIALIZER;

static FILE *dump_f; static long dump_list = -1;
static int jump_req = -1;   /* write_reg: the list jumps to command buffer 0 or 1 (0x23C, 0x23D) */

/* ---- Federation Force's single screen: the menus' pieces drawn on the top screen by the game's own draws ----
   The game draws its two screens one after the other into one color buffer (VRAM 0x18000000): the top screen (both eyes
   with 3D on), each sent out by a DisplayTransfer of 240x400, then the touch screen, sent out by one of 240x320. Its menus
   (Anark) are made of separate draws: each button's frame, a profile's badge, name and percentage, a text run. The
   register writes of the touch screen's lists (from the last top-screen transfer to its own) are kept here, with each
   draw's bounds (shaded on the CPU), texture and blend (RfOverlayDraw). When ff_screen.cpp shows a menu on the top screen
   it picks the pieces it wants and where they go (ff_overlay_layout: the file select's three profile rows over a
   see-through card, as msr2ds draws its menus), and they are drawn again, by the same draws with the game's textures and
   text at the renderer's resolution, into the top screen's color buffer just before its next transfer: each moved by its
   own offset, then placed by the layout's scale and offset (its viewport and scissor), the rest left out. The card is a
   draw of its own (overlay_card). The color buffer stays the top screen's; the PICA state is put back afterwards
   (pica_state_save / pica_state_load), so the game's next lists find it as they left it. One frame late: the touch
   screen is drawn after the top screen. */
typedef struct { uint16_t id; uint8_t mask; uint32_t value; } RecWrite;
static RecWrite *rec_cur, *rec_ready;
static size_t rec_n, rec_cap, rec_ready_n, rec_ready_cap;
static RfOverlayDraw *rec_info, *rec_ready_info;
static int rec_on, rec_replaying, rec_draws, rec_ready_draws, rec_info_cap, rec_ready_info_cap;
int pica_overlay_replaying(void) { return rec_replaying; }   /* pica_sw.c: the menus' pieces and card are placed already */
static uint32_t top_fb[5];   /* the top screen's 0x116, 0x117, 0x11C, 0x11D, 0x11E at its last draw */
/* Federation Force draws both eyes every frame, whatever the 3D slider says (its transfers: the left eye's top screen,
   the right eye's, then the touch screen, the eyes' framebuffers in pairs 0xD2F30 bytes apart; 2026-11-24): half of its
   GPU commands' 11 ms a frame was the right eye, which only stereoscopic 3D shows (video_stereo). From the first
   top-screen transfer of a frame to the next transfer, its draws are left out unless they are the touch screen's (if a
   scene ever draws one eye, the touch screen's draws come there, and stop it). The register writes and the GX commands
   (the bloom's copies, the history it keeps for the touch screen) go on as the game sends them. */
static int skip_right_eye, last_transfer_top, right_eye_transfer;
extern int video_stereo(void);
extern int g_samus_returns;
int pica_right_eye_left_out(void) { return skip_right_eye; }   /* (GX thread) */
unsigned long long g_right_eye_draws_skipped;
static void map_hook(uint32_t fw, uint32_t fh);   /* Federation Force's map (below) */
/* Memory the GPU wrote, which the texture dump leaves out (rf/textures.cpp): render targets drawn into, and what GX copies
   of such memory wrote (DisplayTransfer, TextureCopy: gsp.c). Those are the game's own pictures, new every frame
   (Federation Force's motion blur, scaled down to 32x64 by DisplayTransfers, its radar, portraits and hub views): they
   filled the dump with 1.9 million PNGs (2026-12-11). Only copies of drawn memory count, as a game may copy its own
   textures with the same commands. Each range keeps the time of its last write; memory written more than 10 s ago counts
   no more (reused for textures, they are dumped). */
#define GPU_WROTE_MAX 64
static struct { uint32_t start, end; double at; } gpu_wrote[GPU_WROTE_MAX];
static pthread_mutex_t gpu_wrote_lock = PTHREAD_MUTEX_INITIALIZER;
static double list_time;   /* the running list's start: when its draws wrote */
static double gpu_wrote_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
static void gpu_wrote_at(uint32_t start, uint32_t end, double at) {
    if (end <= start) return;
    pthread_mutex_lock(&gpu_wrote_lock);
    int k = 0;   /* the range with the same start, else the oldest */
    for (int i = 0; i < GPU_WROTE_MAX; i++) {
        if (gpu_wrote[i].start == start && gpu_wrote[i].at > 0.) { k = i; break; }
        if (gpu_wrote[i].at < gpu_wrote[k].at) k = i;
    }
    if (gpu_wrote[k].start == start && gpu_wrote[k].at > 0. && gpu_wrote[k].end > end) end = gpu_wrote[k].end;
    gpu_wrote[k].start = start; gpu_wrote[k].end = end; gpu_wrote[k].at = at;
    pthread_mutex_unlock(&gpu_wrote_lock);
}
void pica_gpu_wrote(uint32_t start, uint32_t end) { gpu_wrote_at(start, end, gpu_wrote_now()); }
int pica_gpu_wrote_recently(uint32_t start, uint32_t end) {
    const double now = gpu_wrote_now();
    int hit = 0;
    pthread_mutex_lock(&gpu_wrote_lock);
    for (int i = 0; i < GPU_WROTE_MAX && !hit; i++)
        hit = gpu_wrote[i].at > 0. && now - gpu_wrote[i].at < 10. && gpu_wrote[i].start < end && start < gpu_wrote[i].end;
    pthread_mutex_unlock(&gpu_wrote_lock);
    return hit;
}
/* PWR_FF_ORDER=<after s>[,<transfers>] (a test): from that run time on, each draw (its target, shader, texture) and each
   screen transfer, for that many transfers (default 9: three frames) */
static int order_left = -2;
static int order_on(void) {
    static double at, t0;
    if (order_left == -2) { const char *e = getenv("PWR_FF_ORDER"); order_left = -1;
        if (e) { at = atof(e); const char *c = strchr(e, ','); order_left = c ? atoi(c + 1) : 9; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); t0 = ts.tv_sec + ts.tv_nsec * 1e-9; } }
    if (order_left <= 0) return 0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9 - t0 >= at;
}
static void rec_push(uint32_t id, uint32_t value, uint32_t mask) {
    if (rec_n == rec_cap) {
        size_t cap = rec_cap ? rec_cap * 2 : 16384;
        if (cap > (1u << 22)) { rec_on = 0; return; }   /* far more than a menu draws: not a touch screen frame */
        RecWrite *p = realloc(rec_cur, cap * sizeof *p); if (!p) { rec_on = 0; return; }
        rec_cur = p; rec_cap = cap;
    }
    rec_cur[rec_n++] = (RecWrite){ (uint16_t)id, (uint8_t)mask, value };
}
extern int pica_force_cpu_shade, pica_last_box_ok;   /* pica_sw.c */
extern float pica_last_box[4];
/* a kept draw (after pica_sw_draw shaded it on the CPU): what ff_screen.cpp chooses by */
static void rec_draw_info(void) {
    if (rec_draws == rec_info_cap) {
        int cap = rec_info_cap ? rec_info_cap * 2 : 512;
        RfOverlayDraw *p = realloc(rec_info, (size_t)cap * sizeof *p); if (!p) { rec_on = 0; return; }
        rec_info = p; rec_info_cap = cap;
    }
    RfOverlayDraw *d = &rec_info[rec_draws++];
    memcpy(d->box, pica_last_box, sizeof d->box); d->ok = pica_last_box_ok;
    d->tex = pa_to_va((regs[0x085] & 0x0fffffffu) << 3); d->dim = regs[0x082]; d->fmt = regs[0x08E] & 15; d->texon = regs[0x080];
    d->n = regs[0x228]; d->blend = regs[0x101]; d->konst = regs[0x0C3]; d->entry = regs[0x2BA] & 0xffff;
    d->cbuf = pa_to_va((regs[0x11D] & 0x0fffffffu) << 3); d->cdims = regs[0x11E];
    d->fb[0] = regs[0x116]; d->fb[1] = regs[0x117]; d->fb[2] = regs[0x11C]; d->fb[3] = regs[0x11D]; d->fb[4] = regs[0x11E];
    for (int r = 0; r < 3; r++) { const V4 v = pica_vs_cf[8 + r]; d->model[4 * r] = v.x; d->model[4 * r + 1] = v.y; d->model[4 * r + 2] = v.z; d->model[4 * r + 3] = v.w; }
    {   /* PWR_FF_TOUCH_REGS=<s> (a test): from that run time on, two frames of the touch screen's draws with their scissor,
           stencil, color mask, alpha test and blending (how the game cuts a piece to a part of the screen) */
        static double at = -2., t0; static int frames;
        if (at == -2.) { const char *e = getenv("PWR_FF_TOUCH_REGS"); at = e ? atof(e) : -1.; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); t0 = ts.tv_sec + ts.tv_nsec * 1e-9; }
        if (at >= 0. && frames < 2) {
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            if (ts.tv_sec + ts.tv_nsec * 1e-9 - t0 >= at) {
                if (rec_draws == 1) fprintf(stderr, "touchregs: a frame\n");
                fprintf(stderr, "touchregs: %3d box %6.1f %6.1f %6.1f %6.1f tex %08x scissor %x %08x %08x stencil %08x %08x mask %08x atest %08x blend %08x %08x fb %08x"
                        " unit0 %08x border %08x wrap %08x tev0 %08x %08x %08x %08x %08x tev1 %08x %08x %08x %08x %08x buf %08x\n",
                        rec_draws - 1, d->box[0], d->box[1], d->box[2], d->box[3], d->tex, regs[0x065], regs[0x066], regs[0x067], regs[0x105], regs[0x106],
                        regs[0x107], regs[0x104], regs[0x100], regs[0x101], regs[0x116],
                        regs[0x080], regs[0x081], regs[0x083], regs[0x0C0], regs[0x0C1], regs[0x0C2], regs[0x0C3], regs[0x0C4],
                        regs[0x0C8], regs[0x0C9], regs[0x0CA], regs[0x0CB], regs[0x0CC], regs[0x0FD]);
                if (rec_draws == 1 && ++frames > 2) at = -1.;
            }
        }
    }
}

/* PWR_PICA_REGLOG=<hex reg>[,<hex reg>...]: log every write to those registers with the list number */
static long reglog[8]; static int reglog_n = -1;   /* -1: not looked yet */
extern uint32_t pica_imm_n;   /* pica_sw.c: immediate-mode vertices waiting for their draw */
#define RARE(x) __builtin_expect(!!(x), 0)
static __attribute__((noinline)) void write_reg_tests(uint32_t id, uint32_t value, uint32_t mask) {
    if (reglog_n < 0) { const char *e = getenv("PWR_PICA_REGLOG"); reglog_n = 0; while (e && *e && reglog_n < 8) { char *x; reglog[reglog_n++] = strtol(e, &x, 16); e = *x ? x + 1 : x; } }
    if (dump_f) fprintf(dump_f, "%03x %08x %x\n", id, value, mask);
    for (int i = 0; i < reglog_n; i++)
        if (reglog[i] == (long)id) fprintf(stderr, "pica: list %u reg %03x = %08x mask %x (fb %08x)\n", n_lists, id, value, mask, regs[0x11D]);
}
static __attribute__((noinline)) void write_reg_proctex(uint32_t id, uint32_t value) {
    static int seen; if (!seen) { seen = 1; fprintf(stderr, "pica: first procedural texture register write %03x = %08x, list %u\n", id, value, n_lists); }
}
static const uint32_t byte_mask[16] = {   /* a header's byte enables as bits */
    0x00000000, 0x000000ff, 0x0000ff00, 0x0000ffff, 0x00ff0000, 0x00ff00ff, 0x00ffff00, 0x00ffffff,
    0xff000000, 0xff0000ff, 0xff00ff00, 0xff00ffff, 0xffff0000, 0xffff00ff, 0xffffff00, 0xffffffff };
/* a draw (0x22E, 0x22F): out of line, so the writes around it save no registers for it */
static __attribute__((noinline)) void write_reg_draw(uint32_t id) {
    {   /* first real use of fog / gas / stencil (none seen in the title, menus, trial flight or the first mission): say where */
        static int seen[3]; int fm = regs[0x0E0] & 7, k = fm == 5 ? 0 : fm == 7 ? 1 : (regs[0x105] & 1) && (regs[0x116] & 3) == 3 ? 2 : -1;
        if (k >= 0 && !seen[k]) { seen[k] = 1; static const char *nm[3] = { "fog", "gas (not implemented)", "stencil" };
            fprintf(stderr, "pica: first draw with %s, list %u, color buffer %08x, 0x0E0=%08x 0x105=%08x 0x106=%08x\n", nm[k], n_lists, regs[0x11D] << 3, regs[0x0E0], regs[0x105], regs[0x106]); }
        static int seen_pt;   /* texture unit 3 = procedural texture (not implemented; the game never looks up its uniforms) */
        if ((regs[0x080] & 0x400) && !seen_pt) { seen_pt = 1;
            fprintf(stderr, "pica: first draw with a procedural texture (not implemented), list %u, color buffer %08x, 0x080=%08x 0x0A8=%08x\n", n_lists, regs[0x11D] << 3, regs[0x080], regs[0x0A8]); }
    }
    /* renderer checks without a scene that uses these: PWR_TEST_FOG=1 forces fog on 3D draws (red, full at the far plane), PWR_TEST_STENCIL=1
       lets only the first fragment drawn at each pixel through (stencil == 0, increment on pass) on D24S8 targets */
    static int tfog = -1, tst; if (tfog < 0) { tfog = getenv("PWR_TEST_FOG") != NULL; tst = getenv("PWR_TEST_STENCIL") != NULL;
        /* z-buffer depth sits at 0.99+ for most of a scene: no fog up to entry 127, which ramps to full fog over depth 0.992-1 */
        if (tfog) for (int i = 0; i < 128; i++) { extern uint32_t fog_lut[128]; fog_lut[i] = 2047u << 13 | (i == 127 ? (uint32_t)-2047 & 0x1fff : 0); } }
    uint32_t s0e0 = regs[0x0E0], s0e1 = regs[0x0E1], s105 = regs[0x105], s106 = regs[0x106];
    if (tfog && (regs[0x107] & 1)) { regs[0x0E0] = (regs[0x0E0] & ~7u) | 5; regs[0x0E1] = 0x0000ff; }   /* depth-tested (3D) draws only */
    if (tst) { regs[0x105] = 1 | 2 << 4 | 0xffu << 8 | 0u << 16 | 0xffu << 24; regs[0x106] = 3u << 8; }
    if (!rec_replaying && ((regs[0x11E] >> 12) & 0x3ff) + 1 == 400 && (regs[0x11E] & 0x7ff) == 240) {   /* the top screen's buffers */
        top_fb[0] = regs[0x116]; top_fb[1] = regs[0x117]; top_fb[2] = regs[0x11C]; top_fb[3] = regs[0x11D]; top_fb[4] = regs[0x11E];
    }
    int keep_info = rec_on && !rec_replaying;
    const uint32_t fh = ((regs[0x11E] >> 12) & 0x3ff) + 1, fw = regs[0x11E] & 0x7ff;
    if (keep_info && fw == 240 && fh == 400) {
        /* a draw into the top screen before the touch screen's: the game did not draw the touch screen after the last
           top-screen frame (the title redraws it only now and then). Not a touch screen frame: the last one stays. */
        rec_on = 0; rec_n = 0; rec_draws = 0; keep_info = 0;
    }
    const int touch_target = fw == 240 && fh == 320;   /* (else another target of the touch screen's frame: not drawn again) */
    if (order_on())
        fprintf(stderr, "order: draw into %08x %ux%u shader %03x tex %08x %ux%u vp %.0fx%.0f depth %u (map %.4f %.4f, func %x) n %u scissor %x %08x %08x vpofs %08x%s%s\n", pa_to_va((regs[0x11D] & 0x0fffffffu) << 3), fw, fh,
                regs[0x2BA] & 0xffff, (regs[0x080] & 1) ? pa_to_va((regs[0x085] & 0x0fffffffu) << 3) : 0, (regs[0x082] >> 16) & 0x7ff, regs[0x082] & 0x7ff,
                2 * f24(regs[0x041]), 2 * f24(regs[0x043]), regs[0x107] & 1, f24(regs[0x04D]), f24(regs[0x04E]), (regs[0x107] >> 4) & 7, regs[0x228], regs[0x065] & 3, regs[0x066], regs[0x067], regs[0x068],
                skip_right_eye && !rec_replaying && !touch_target ? " (right eye: left out)" : "", rec_replaying ? " (replay)" : "");        if (skip_right_eye && !rec_replaying) {
        if (touch_target) skip_right_eye = 0;
        else {
            if (!g_right_eye_draws_skipped++)
                fprintf(stderr, "pica: the right eye's draws are left out (the game draws both eyes every frame; no stereoscopic 3D shown)\n");
            goto drawn;
        }
    }
    {   /* PWR_SKIP_SHADER=<hex> (a test): that program's draws into the top screen left out */
        static int sk = -2; if (sk == -2) { const char *e = getenv("PWR_SKIP_SHADER"); sk = e ? (int)strtoul(e, NULL, 16) : -1; }
        if (sk >= 0 && (int)(regs[0x2BA] & 0xffff) == sk && fw == 240 && fh == 400) goto drawn;
        /* PWR_SKIP_SUBVP=1 (a test): the top screen's depth-tested draws into part of it (a smaller viewport) left out */
        static int sv = -1; if (sv < 0) sv = getenv("PWR_SKIP_SUBVP") != NULL;
        if (sv && fw == 240 && fh == 400 && (regs[0x107] & 1) && (f24(regs[0x041]) != 120.f || f24(regs[0x043]) != 200.f)) goto drawn;
    }
    if (!g_samus_returns && !rec_replaying) map_hook(fw, fh);   /* (the map: its picture kept, or drawn before this draw) */
    {   /* its color buffer: written by the GPU (the texture dump leaves it out); once per target and list */
        static uint32_t last_cb, last_end; static double last_at;
        const uint32_t cb = pa_to_va((regs[0x11D] & 0x0fffffffu) << 3), cf = (regs[0x117] >> 16) & 7;
        const uint32_t end = cb + fw * fh * (cf == 0 ? 4u : cf == 1 ? 3u : 2u);
        if (cb != last_cb || end != last_end || list_time != last_at) { gpu_wrote_at(cb, end, list_time); last_cb = cb; last_end = end; last_at = list_time; }
    }
    pica_force_cpu_shade = keep_info && touch_target;
    {   /* PWR_FF_DEPTH_LOG (a test): those programs' draws shaded on the CPU, for their depth (pica_sw.c) */
        static int on = -1; if (on < 0) on = getenv("PWR_FF_DEPTH_LOG") != NULL;
        if (on && (regs[0x107] & 1) && fw == 240 && fh == 400) pica_force_cpu_shade = 1;
    }
    n_draws++; pica_sw_draw(id == 0x22F);
    pica_force_cpu_shade = 0;
    if (keep_info) { if (!touch_target) pica_last_box_ok = -1; rec_draw_info(); }
drawn:;
    if (tfog || tst) { regs[0x0E0] = s0e0; regs[0x0E1] = s0e1; regs[0x105] = s105; regs[0x106] = s106; }
}
/* Thousands of these run a frame, so what is seldom on costs one look */
static void write_reg(uint32_t id, uint32_t value, uint32_t mask) {
    if (RARE(dump_f || reglog_n)) write_reg_tests(id, value, mask);
    /* the touch screen's writes (jumps between command buffers are followed by pica_run_buf, so their targets' writes come
       in order; the jump registers themselves are left out) */
    if (rec_on && !rec_replaying && (id < 0x238 || id > 0x23D)) rec_push(id, value, mask);
    if (id >= PICA_REG_COUNT) return;
    if (RARE(id - 0x0A8u < 0x10 && value)) write_reg_proctex(id, value);   /* procedural texture registers: say so the first time */
    /* immediate-mode vertices are drawn with the state they were sent under */
    if (RARE(pica_imm_n) && (id < 0x232 || id > 0x235)) pica_sw_imm_flush();
    const uint32_t m = byte_mask[mask & 15];
    regs[id] = (regs[id] & ~m) | (value & m);
    if (id >= 0x232 || (id >= 0x1C5 && id <= 0x1CF) || id == 0x0E6 || (id >= 0x0E8 && id <= 0x0EF)) pica_sw_write(id, regs[id]);
    if (id == 0x22E || id == 0x22F) { if (value & 1) write_reg_draw(id); return; }
    if (id == 0x23C || id == 0x23D) jump_req = (int)(id - 0x23C);   /* a jump to command buffer 0 or 1 (pica_run_buf) */
}

/* buf holds the list's bytes: guest memory, or the copy gsp.c took when the game queued the list */
void pica_run_buf(const uint8_t *buf, uint32_t va, uint32_t size) {
    #define LW(a) ({ uint32_t w_; memcpy(&w_, buf + ((a) - va), 4); w_; })
    pthread_mutex_lock(&P);
    n_lists++;
    list_time = gpu_wrote_now();
    { static int ll = -1; if (ll < 0) ll = getenv("PWR_PICA_LISTLOG") != NULL;   /* PWR_PICA_LISTLOG=1: address/size of every list */
      if (ll) fprintf(stderr, "pica: run list %u va %08x size %x\n", n_lists, va, size); }
    if (dump_list < 0) { const char *e = getenv("PWR_PICA_DUMP"); dump_list = e ? atol(e) : 0; }   /* dump list #N's writes */
    if (dump_list > 0 && (long)n_lists == dump_list) dump_f = fopen("pica_dump.txt", "w");
    {   /* PWR_PICA_DUMP_AT=<seconds>: dump the first list after that much run time */
        static double at = -1, t0; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); double now = ts.tv_sec + ts.tv_nsec * 1e-9;
        if (at < 0) { const char *e = getenv("PWR_PICA_DUMP_AT"); at = e ? atof(e) : 0; t0 = now; }
        if (at > 0 && now - t0 >= at) { at = 0; dump_f = fopen("pica_dump.txt", "w"); fprintf(stderr, "pica: dumping list %u\n", n_lists); }
    }
    {   /* PWR_PICA_DUMP_FB=<lo va>-<hi va>: dump every list that sets a color buffer in that range (at most 16) */
        static long lo = -2, hi; static int nd;
        if (lo == -2) { const char *e = getenv("PWR_PICA_DUMP_FB"); lo = -1; if (e) { lo = strtol(e, NULL, 16); const char *d = strchr(e, '-'); hi = d ? strtol(d + 1, NULL, 16) : lo + 1; } }
        for (uint32_t q = va; lo >= 0 && !dump_f && nd < 16 && q + 8 <= va + size; ) {
            uint32_t h = LW(q + 4), x = (h >> 20) & 0xff, cs = h >> 31, id = h & 0xffff;
            for (uint32_t i = 0; i <= x; i++) {
                uint32_t r = cs ? id + i : id, v = i ? LW(q + 4 + 4 * i) : LW(q);
                long cb = r == 0x11D ? (long)pa_to_va((v & 0x0fffffff) << 3) : -1;
                if (cb >= lo && cb < hi) { char fn[64]; snprintf(fn, sizeof fn, "pica_dump_fb_%u.txt", n_lists); dump_f = fopen(fn, "w"); nd++;
                    fprintf(dump_f, "# at start: 2ba %08x 11e %08x 11d %08x 1c5..: lists before %u\n", regs[0x2BA], regs[0x11E], regs[0x11D], n_lists);
                    fprintf(stderr, "pica: dumping list %u (color buffer %08lx)\n", n_lists, (unsigned long)cb); break; }
            }
            q += 8 + 4 * x + ((x & 1) ? 4 : 0);
        }
    }
    uint32_t p = va, end = va + size, jumps = 0;
    jump_req = -1;
    while (p + 8 <= end) {
        uint32_t param = LW(p), hdr = LW(p + 4);
        uint32_t id = hdr & 0xffff, mask = (hdr >> 16) & 15, extra = (hdr >> 20) & 0xff, consec = hdr >> 31;
        if (extra && !consec && id - 0x2C1u < 8 && mask == 15 && !dump_f && !reglog_n && !pica_imm_n) {
            /* a run of float uniform words to one port: what write_reg does with each, without asking again every time */
            const uint8_t *more = buf + (p + 8 - va);
            if (rec_on && !rec_replaying) { rec_push(id, param, mask); for (uint32_t i = 0; i < extra && rec_on; i++) rec_push(id, LW(p + 8 + 4 * i), mask); }   /* (write_reg) */
            pica_sw_uniforms(&param, 1); pica_sw_uniforms(more, extra);
            memcpy(&regs[id], more + 4 * (extra - 1), 4);
            p += 8 + 4 * extra + (extra & 1 ? 4 : 0);
            continue;
        }
        write_reg(id, param, mask);
        p += 8;
        for (uint32_t i = 0; i < extra && jump_req < 0; i++, p += 4) write_reg(consec ? id + 1 + i : id, LW(p), mask);
        if (extra & 1) p += 4;   /* keep 8-byte alignment */
        if (jump_req >= 0) {   /* the list goes on in command buffer 0 or 1 (its address and size in 8-byte units: 0x23A/0x23B,
                                  0x238/0x239); the rest of this one is left, as on the PICA. Read from guest memory as it is now. */
            const int b = jump_req; jump_req = -1;
            const uint32_t to = pa_to_va((regs[0x23A + b] & 0x1fffffffu) << 3), n = (regs[0x238 + b] & 0x1fffffu) << 3;
            if (!to || !n || ++jumps > 4096) {
                static int told; if (told++ < 5) fprintf(stderr, "pica: list %u: a jump to %08x (%u bytes) not taken\n", n_lists, to, n);
                break;
            }
            buf = g_mem + to; va = to; p = to; end = to + n;
        }
    }
    pica_sw_imm_flush();
    if (pica_vk_enabled()) pica_vk_flush();
    if (dump_f) { fclose(dump_f); dump_f = NULL; }
    pthread_mutex_unlock(&P);
    #undef LW
}

void pica_run(uint32_t va, uint32_t size) { pica_run_buf(g_mem + va, va, size); }

/* float -> float24 (1.7.16, as f24 reads it) */
static uint32_t to_f24(float f) {
    uint32_t b; memcpy(&b, &f, 4);
    uint32_t sign = b >> 31, e = (b >> 23) & 0xff, m = (b >> 7) & 0xffff;
    if (e == 0 || (int)e - 64 <= 0) return sign << 23;
    if ((int)e - 64 >= 0x7f) return sign << 23 | 0x7fu << 16;
    return sign << 23 | (e - 64) << 16 | m;
}

/* the touch screen's viewport and scissor registers placed in the top screen: moved by (dx, dy) of its pixels, scaled by
   sx across the screen's height (x in the color buffer, 240) and sy along its width (y, 400), offset by (x0, y0) */
static uint32_t overlay_reg(uint32_t id, uint32_t v, float dx, float dy, const RfOverlayPlace *pl) {
    switch (id) {
    case 0x041: return to_f24(f24(v) * pl->sx);
    case 0x043: return to_f24(f24(v) * pl->sy);
    case 0x068: case 0x066: case 0x067: {
        int x = (int)(v & 0x3ff), y = (int)(v >> 16 & 0x3ff);
        if (id == 0x068) { if (x & 0x200) x -= 0x400; if (y & 0x200) y -= 0x400; }
        x = (int)lroundf(pl->x0 + ((float)x + dx) * pl->sx); y = (int)lroundf(pl->y0 + ((float)y + dy) * pl->sy);
        if (id != 0x068) { if (x < 0) x = 0; if (y < 0) y = 0; if (x > 0x3ff) x = 0x3ff; if (y > 0x3ff) y = 0x3ff; }
        return (v & ~0x03ff03ffu) | ((uint32_t)y & 0x3ff) << 16 | ((uint32_t)x & 0x3ff);
    }
    default: return v;
    }
}

int ff_overlay_recording(void);   /* rf/ff_screen.cpp: 1 while the single screen may want the touch screen's draws */

/* four f24 components in the attribute port's three words (as pica_sw.c's unpack_f24x4 reads them) */
static void put_f24x4(float x, float y, float z, float w) {
    const uint32_t X = to_f24(x), Y = to_f24(y), Z = to_f24(z), W = to_f24(w);
    write_reg(0x233, W << 8 | Z >> 16, 0xf);
    write_reg(0x234, (Z & 0xffff) << 16 | Y >> 8, 0xf);
    write_reg(0x235, (Y & 0xff) << 24 | X, 0xf);
}
/* The card behind the menu's pieces: a rectangle of one color, blended over the top screen. A draw of its own: a shader
   of two moves at the end of the program memory (position and color straight through), immediate-mode vertices, the
   primary color through the combiner, alpha blending, no textures, depth or culling. Rectangle in the top screen's
   color buffer (x0, y0, x1, y1). */
static void overlay_card_vp(const float r[4], const float c[4], float vw, float vh);
static void overlay_card(const float r[4], const float c[4]) { overlay_card_vp(r, c, 120.f, 200.f); }
/* the same in a target of another size: its viewport's half-width and half-height (vw, vh), r in its pixels */
static void overlay_card_vp(const float r[4], const float c[4], float vw, float vh) {
    if (!(c[3] > 0.f) || r[2] <= r[0] || r[3] <= r[1] || !(vw > 0.f) || !(vh > 0.f)) return;
    static const uint32_t prog[3] = { 0x4C00007Fu,    /* mov o0, v0  (swizzle 127) */
                                      0x4C20107Fu,    /* mov o1, v1 */
                                      0x88000000u };  /* end */
    write_reg(0x2CB, 4090, 0xf); for (int i = 0; i < 3; i++) write_reg(0x2CC, prog[i], 0xf);
    write_reg(0x2D5, 127, 0xf); write_reg(0x2D6, 0x0006C36Fu, 0xf);   /* xyzw, sources as they are */
    write_reg(0x2BA, 0x7FFF0000u | 4090, 0xf);
    write_reg(0x2B9, 0xA0000001u, 0xf); write_reg(0x2BB, 0x76543210u, 0xf); write_reg(0x2BC, 0xFEDCBA98u, 0xf);
    write_reg(0x242, 1, 0xf); write_reg(0x201, 0xFFu, 0xf); write_reg(0x202, 0x10000000u, 0xf);
    write_reg(0x04F, 2, 0xf); write_reg(0x050, 0x03020100u, 0xf); write_reg(0x051, 0x0B0A0908u, 0xf);
    for (uint32_t i = 0x052; i <= 0x056; i++) write_reg(i, 0x1F1F1F1Fu, 0xf);
    write_reg(0x2BD, 3, 0xf); write_reg(0x229, 0, 0xf);
    write_reg(0x041, to_f24(vw), 0xf); write_reg(0x043, to_f24(vh), 0xf); write_reg(0x068, 0, 0xf); write_reg(0x065, 0, 0xf);
    write_reg(0x04D, to_f24(-1.f), 0xf); write_reg(0x04E, 0, 0xf);
    write_reg(0x040, 0, 0xf); write_reg(0x080, 0, 0xf); write_reg(0x08F, 0, 0xf); write_reg(0x0E0, 0, 0xf);
    static const uint16_t tev[6] = { 0xC0, 0xC8, 0xD0, 0xD8, 0xF0, 0xF8 };
    for (int t = 0; t < 6; t++) {   /* stage 0: the primary color; the others pass it on */
        write_reg(tev[t], t ? 0x000F000Fu : 0, 0xf); write_reg(tev[t] + 1, 0, 0xf); write_reg(tev[t] + 2, 0, 0xf);
        write_reg(tev[t] + 3, 0, 0xf); write_reg(tev[t] + 4, 0, 0xf);
    }
    write_reg(0x100, 0x00E40100u, 0xf); write_reg(0x101, 0x01760000u, 0xf);   /* src alpha, 1 - src alpha */
    write_reg(0x104, 0, 0xf); write_reg(0x105, 0, 0xf); write_reg(0x107, 0x00000700u, 0xf);
    write_reg(0x25E, regs[0x25E] & ~0x300u, 0xf);   /* a triangle list */
    const float x0 = r[0] / vw - 1.f, y0 = r[1] / vh - 1.f, x1 = r[2] / vw - 1.f, y1 = r[3] / vh - 1.f;
    const float vx[6] = { x0, x1, x1, x0, x1, x0 }, vy[6] = { y0, y0, y1, y0, y1, y1 };
    write_reg(0x232, 0xF, 0xf);
    for (int i = 0; i < 6; i++) { put_f24x4(vx[i], vy[i], 0.f, 1.f); put_f24x4(c[0], c[1], c[2], c[3]); }
    write_reg(0x245, 1, 0xf);   /* back to configuration: the vertices are drawn */
    write_reg(0x245, 0, 0xf);
}

/* Option B (2026-11-24): the touch screen's menus drawn by the port from the game's state (rf/anark_draw.cpp builds the
   quads: its images and the glyphs of its texts, with the game's textures). A shader of three moves at the end of the
   program memory (position, color and texture coordinates straight through), immediate-mode vertices, stage 0 of the
   combiner the menus' own (texture 0 times the primary color; an A4 texture's color taken as white), the game's
   blending (alpha, or additive), no depth or culling. Batched while the texture and blending stay the same. */
/* the quads' shader and settings (overlay_quads) */
/* (a fourth attribute, 2026-12-10: the second texture coordinates, of a mask's picture on texture unit 1: the top screen's
   boxes drawn again with their masks, as the game draws them, the commander's portrait cut to its frame) */
static void overlay_quads_setup(void) {
    static const uint32_t prog[5] = { 0x4C00007Fu,    /* mov o0, v0 */
                                      0x4C20107Fu,    /* mov o1, v1 */
                                      0x4C40207Fu,    /* mov o2, v2 */
                                      0x4C60307Fu,    /* mov o3, v3 */
                                      0x88000000u };  /* end */
    write_reg(0x2CB, 4088, 0xf); for (int i = 0; i < 5; i++) write_reg(0x2CC, prog[i], 0xf);
    write_reg(0x2D5, 127, 0xf); write_reg(0x2D6, 0x0006C36Fu, 0xf);
    write_reg(0x2BA, 0x7FFF0000u | 4088, 0xf);
    write_reg(0x2B9, 0xA0000003u, 0xf); write_reg(0x2BB, 0x76543210u, 0xf); write_reg(0x2BC, 0xFEDCBA98u, 0xf);
    write_reg(0x242, 3, 0xf); write_reg(0x201, 0xFFFFu, 0xf); write_reg(0x202, 0x30000000u, 0xf);
    write_reg(0x04F, 4, 0xf); write_reg(0x050, 0x03020100u, 0xf); write_reg(0x051, 0x0B0A0908u, 0xf); write_reg(0x052, 0x1F1F0D0Cu, 0xf);
    write_reg(0x053, 0x1F1F0F0Eu, 0xf);
    for (uint32_t i = 0x054; i <= 0x056; i++) write_reg(i, 0x1F1F1F1Fu, 0xf);
    write_reg(0x2BD, 0xF, 0xf); write_reg(0x229, 0, 0xf);
    write_reg(0x093, 0x00000006u, 0xf); write_reg(0x094, 0, 0xf);   /* (unit 1: a mask's picture, linear, clamped) */
    write_reg(0x041, to_f24(120.f), 0xf); write_reg(0x043, to_f24(200.f), 0xf); write_reg(0x068, 0, 0xf); write_reg(0x065, 0, 0xf);
    write_reg(0x04D, to_f24(-1.f), 0xf); write_reg(0x04E, 0, 0xf);
    write_reg(0x040, 0, 0xf); write_reg(0x08F, 0, 0xf); write_reg(0x0E0, 0, 0xf);
    static const uint16_t tev[6] = { 0xC0, 0xC8, 0xD0, 0xD8, 0xF0, 0xF8 };
    for (int t = 1; t < 6; t++) {   /* stages 1-5 pass stage 0 on */
        write_reg(tev[t], 0x000F000Fu, 0xf); write_reg(tev[t] + 1, 0, 0xf); write_reg(tev[t] + 2, 0, 0xf);
        write_reg(tev[t] + 3, 0, 0xf); write_reg(tev[t] + 4, 0, 0xf);
    }
    write_reg(0x0C0, 0x0E030E03u, 0xf); write_reg(0x0C2, 0x00010001u, 0xf); write_reg(0x0C3, 0, 0xf); write_reg(0x0C4, 0, 0xf);
    write_reg(0x081, 0, 0xf); write_reg(0x083, 0x00000006u, 0xf); write_reg(0x084, 0, 0xf);
    write_reg(0x100, 0x00E40100u, 0xf);
    write_reg(0x104, 0, 0xf); write_reg(0x105, 0, 0xf); write_reg(0x107, 0x00000700u, 0xf);
    write_reg(0x25E, regs[0x25E] & ~0x300u, 0xf);   /* a triangle list */
}
/* the kept quads of one pass (the menu, or the dialog over it), placed by (sx, sy, x0, y0) */
int ff_anark_mask_quad(int masked, RfAnarkQuad *out);   /* rf/anark_draw.cpp: a mask's own picture */
static void overlay_quads_pass(const RfAnarkQuad *q, int n, const RfOverlayMove *mv, float sx, float sy, float x0, float y0, int dialog) {
    uint32_t cur_tex = ~0u, cur_dim = ~0u, cur_fmt = ~0u; int cur_add = -1, cur_afc = -1, cur_mask = -1, open = 0;
    for (int i = 0; i < n; i++) {
        if (!mv[i].keep || (mv[i].top ? 2 : mv[i].dialog ? 1 : 0) != dialog) continue;   /* (the pass: 0 the menu, 1 a dialog, 2 the top screen's boxes) */
        const RfAnarkQuad *a = &q[i];
        /* the top screen's boxes: a piece under a mask drawn with the mask's picture's alpha (unit 1), as the game does;
           the mask quad's own corners give its texture coordinates (from its corner 0, along its corners 3 and 1) */
        RfAnarkQuad mq; int mask = 0; float m_det = 0.f;
        if (dialog == 2 && a->masked && ff_anark_mask_quad(a->masked, &mq)) {
            m_det = (mq.bx[3] - mq.bx[0]) * (mq.by[1] - mq.by[0]) - (mq.bx[1] - mq.bx[0]) * (mq.by[3] - mq.by[0]);
            mask = fabsf(m_det) > 1e-6f ? a->masked : 0;
        }
        /* its corners (x, y, u, v), in order around it; cropped: only its part inside the crop rectangle, the quad cut by
           each of the rectangle's sides in turn (a slanted piece's too: 2026-12-09, the loadout's scroll bar), up to 8 */
        float P[8][4]; int np = 4;
        for (int c = 0; c < 4; c++) { P[c][0] = a->bx[c]; P[c][1] = a->by[c]; P[c][2] = a->u[c]; P[c][3] = a->v[c]; }
        if (mv[i].cropped) {
            for (int side = 0; side < 4 && np > 0; side++) {
                const int ax = side & 1;   /* 0: x (bx), 1: y (by) */
                const float lim = mv[i].crop[side < 2 ? ax : 2 + ax], sgn = side < 2 ? 1.f : -1.f;   /* inside: sgn (p - lim) >= 0 */
                float O[8][4]; int no = 0;
                for (int c = 0; c < np; c++) {
                    const float *p0 = P[c], *p1 = P[(c + 1) % np];
                    const float d0 = sgn * (p0[ax] - lim), d1 = sgn * (p1[ax] - lim);
                    if (d0 >= 0.f && no < 8) memcpy(O[no++], p0, sizeof O[0]);
                    if ((d0 >= 0.f) != (d1 >= 0.f) && no < 8) {
                        const float t = d0 / (d0 - d1);
                        for (int k = 0; k < 4; k++) O[no][k] = p0[k] + (p1[k] - p0[k]) * t;
                        no++;
                    }
                }
                memcpy(P, O, sizeof O); np = no;
            }
            if (np < 3) continue;
        }
        const uint32_t tex = mv[i].kept ? PICA_MAP_TEX : a->tex;   /* (the map: its picture kept on the GPU) */
        if (tex != cur_tex || a->dim != cur_dim || a->fmt != cur_fmt || a->additive != cur_add || mv[i].alpha_from_color != cur_afc || mask != cur_mask) {
            if (open) { write_reg(0x245, 1, 0xf); write_reg(0x245, 0, 0xf); open = 0; }
            write_reg(0x080, mask ? 0x00010003u : 0x00010001u, 0xf);   /* unit 0 on (its cache cleared); unit 1 the mask's */
            if (mask) {   /* stage 1: the alpha times the mask's (unit 1) */
                write_reg(0x092, mq.dim, 0xf); write_reg(0x095, mq.tex, 0xf); write_reg(0x096, mq.fmt, 0xf);
                write_reg(0x0C8, 0x004F000Fu, 0xf); write_reg(0x0CA, 0x00010000u, 0xf);
            } else if (cur_mask > 0) {
                write_reg(0x0C8, 0x000F000Fu, 0xf); write_reg(0x0CA, 0, 0xf);
            }
            cur_mask = mask;
            write_reg(0x082, a->dim, 0xf); write_reg(0x085, tex, 0xf); write_reg(0x08E, a->fmt, 0xf);
            write_reg(0x0C1, a->fmt == 0xB ? 1u : 0u, 0xf);   /* A4: its color (0) as 1 - color */
            write_reg(0x101, a->additive ? 0x10160000u : 0x01760000u, 0xf);
            if (mv[i].alpha_from_color) {   /* the last stage: alpha = red + blue (a picture drawn on black: its black drops out) */
                write_reg(0x0F8, 0x00FF000Fu, 0xf); write_reg(0x0F9, 0x00062000u, 0xf); write_reg(0x0FA, 0x00020000u, 0xf);
            } else {
                write_reg(0x0F8, 0x000F000Fu, 0xf); write_reg(0x0F9, 0, 0xf); write_reg(0x0FA, 0, 0xf);
            }
            cur_tex = tex; cur_dim = a->dim; cur_fmt = a->fmt; cur_add = a->additive; cur_afc = mv[i].alpha_from_color;
        }
        if (!open) { write_reg(0x232, 0xF, 0xf); open = 1; }
        for (int f = 1; f + 1 < np; f++)   /* (a fan: 0 1 2, 0 2 3, ...) */
            for (int v = 0; v < 3; v++) {
                const float *p = P[v == 0 ? 0 : v == 1 ? f : f + 1];
                float bx = p[0], by = p[1];
                if (mv[i].grow > 0.f) { bx = mv[i].grow_x + (bx - mv[i].grow_x) * mv[i].grow; by = mv[i].grow_y + (by - mv[i].grow_y) * mv[i].grow; }   /* (larger) */
                if (mv[i].stretch > 0.f) by = mv[i].stretch_c + (by - mv[i].stretch_c) * mv[i].stretch;   /* (widened across) */
                const float tx = (float)x0 + (bx + mv[i].dx) * sx, ty = (float)y0 + (by + mv[i].dy) * sy;
                put_f24x4(tx / 120.f - 1.f, ty / 200.f - 1.f, 0.f, 1.f);
                put_f24x4(a->rgba[0], a->rgba[1], a->rgba[2], mv[i].alpha > 0.f ? mv[i].alpha : a->rgba[3]);
                put_f24x4(p[2], p[3], 0.f, 1.f);
                if (mask) {   /* (where it lies in the mask's quad: s along its corners 0 to 3, t along 0 to 1) */
                    const float ex = p[0] - mq.bx[0], ey = p[1] - mq.by[0];
                    const float ms = (ex * (mq.by[1] - mq.by[0]) - ey * (mq.bx[1] - mq.bx[0])) / m_det;
                    const float mt = (ey * (mq.bx[3] - mq.bx[0]) - ex * (mq.by[3] - mq.by[0])) / m_det;
                    put_f24x4(mq.u[0] + ms * (mq.u[3] - mq.u[0]) + mt * (mq.u[1] - mq.u[0]),
                              mq.v[0] + ms * (mq.v[3] - mq.v[0]) + mt * (mq.v[1] - mq.v[0]), 0.f, 1.f);
                } else put_f24x4(0.f, 0.f, 0.f, 1.f);
            }
    }
    if (open) { write_reg(0x245, 1, 0xf); write_reg(0x245, 0, 0xf); }
    if (cur_mask > 0) { write_reg(0x080, 0x00010001u, 0xf); write_reg(0x0C8, 0x000F000Fu, 0xf); write_reg(0x0CA, 0, 0xf); }
}
/* the menu's quads with a shadow (RfOverlayMove.shadow): first in black, at their opacity times it, alpha blended */
static void overlay_shadows(const RfAnarkQuad *q, int n, const RfOverlayMove *mv, const RfOverlayPlace *pl) {
    static RfAnarkQuad *sq; static RfOverlayMove *sm; static int cap;
    int m = 0;
    for (int i = 0; i < n; i++) m += mv[i].keep && mv[i].shadow > 0.f && !mv[i].dialog && !mv[i].top;
    if (!m) return;
    if (m > cap) {
        RfAnarkQuad *a = realloc(sq, (size_t)m * sizeof *a); if (!a) return; sq = a;
        RfOverlayMove *b = realloc(sm, (size_t)m * sizeof *b); if (!b) return; sm = b;
        cap = m;
    }
    int j = 0;
    for (int i = 0; i < n; i++) {
        if (!(mv[i].keep && mv[i].shadow > 0.f && !mv[i].dialog && !mv[i].top)) continue;
        sq[j] = q[i]; sq[j].rgba[0] = sq[j].rgba[1] = sq[j].rgba[2] = 0.f;
        sq[j].rgba[3] = fminf(1.f, q[i].rgba[3] * mv[i].shadow); sq[j].additive = 0;
        sm[j] = mv[i]; j++;
    }
    /* (2026-12-04, darker: the opacity times 4 in the combiner's first stage, so a tile's mostly clear picture darkens its
       whole shape, and twice) */
    write_reg(0x0C4, 0x00020000u, 0xf);
    for (int pass = 0; pass < 2; pass++) overlay_quads_pass(sq, j, sm, pl->sx, pl->sy, pl->x0, pl->y0, 0);
    write_reg(0x0C4, 0, 0xf);
}
static void overlay_quads(const RfAnarkQuad *q, int n, const RfOverlayMove *mv, const RfOverlayPlace *pl) {
    SBuf saved = { 0 };
    pica_state_save(&saved);
    rec_replaying = 1;
    static const uint16_t fbr[5] = { 0x116, 0x117, 0x11C, 0x11D, 0x11E };
    for (int i = 0; i < 5; i++) if (regs[fbr[i]] != top_fb[i]) write_reg(fbr[i], top_fb[i], 0xf);
    for (int c = 0; c < pl->cards && c < RF_OVERLAY_CARDS; c++) overlay_card(pl->card[c], pl->card_own[c] ? pl->card_rgba_of[c] : pl->card_rgba);
    overlay_quads_setup();
    if (pl->clip) {   /* (the menu cut to a rectangle: the scissor, inside) */
        write_reg(0x065, 3, 0xf);
        write_reg(0x066, (uint32_t)(pl->clip_rect[0] & 0x3ff) | (uint32_t)(pl->clip_rect[1] & 0x3ff) << 16, 0xf);
        write_reg(0x067, (uint32_t)(pl->clip_rect[2] & 0x3ff) | (uint32_t)(pl->clip_rect[3] & 0x3ff) << 16, 0xf);
    }
    overlay_shadows(q, n, mv, pl);
    overlay_quads_pass(q, n, mv, pl->sx, pl->sy, pl->x0, pl->y0, 0);
    if (pl->clip) write_reg(0x065, 0, 0xf);
    if (pl->top) {   /* the top screen's own text boxes over the menu: a wash (a message's), their cards, then them */
        static const float all[4] = { 0.f, 0.f, 240.f, 400.f };
        overlay_card(all, pl->tdim_rgba);
        for (int c = 0; c < pl->tcards && c < 4; c++) overlay_card(pl->tcard[c], pl->tcard_rgba);
        overlay_quads_setup();
        overlay_quads_pass(q, n, mv, pl->tsx, pl->tsy, pl->tx0, pl->ty0, 2);
    }
    if (pl->dialog) {   /* a dialog: the whole screen washed darker, its card, then it */
        static const float all[4] = { 0.f, 0.f, 240.f, 400.f };
        overlay_card(all, pl->dim_rgba);
        overlay_card(pl->dcard, pl->dcard_rgba);
        overlay_quads_setup();
        overlay_quads_pass(q, n, mv, pl->dsx, pl->dsy, pl->dx0, pl->dy0, 1);
    }
    pica_sw_imm_flush();
    rec_replaying = 0;
    SRd r = { saved.p, saved.n, 0, 0 };
    pica_state_load(&r);
    free(saved.p);
}
int ff_anark_wanted(void);   /* rf/ff_screen.cpp: a menu goes on the top screen this frame (the port draws it) */
static int targets_drawn;   /* this frame's off-screen pictures (the radar) were drawn into their targets */
int pica_overlay_targets_drawn(void) { return targets_drawn; }

/* ---- Federation Force's map (the HUD's radar) on the top screen, 2026-11-29 ----
   The game draws the radar's picture into a 256 x 256 target (VRAM 0x1F300000: three draws on a cleared target) while it
   draws the touch screen, and shows it there by an Anark quad sampling that target. That memory is the top screen's
   scratch too, so until now the radar's draws were run again into it at the top screen's transfer, a frame after the
   game ran them, reading their vertices and textures again by then (the user's video: the map "blinks in and out of
   existence", once cut along a diagonal), and the map went over all the game had drawn ("it appears over top of the
   message. it should appear behind the message coming to the hud"). Now the renderer keeps a copy of the picture when
   the game's quad samples it (pica_vk_map_keep), and the map is drawn where the game begins the top screen's 2D HUD:
   just before its first Anark draw (shader 0x85, no depth test, the whole screen's viewport) once the post-processing
   has copied the screen (gsp.c: a TextureCopy of the whole 240x400 target; none waited for when the last frame had none),
   over the cockpit and under the HUD's messages, counters and reticle. If that point does not come in a frame, the
   transfer draws it (ff_anark_layout's pass 0). Without a kept picture (the OpenGL renderer) it is drawn as before. */
unsigned g_gx_screen_copies;   /* gsp.c: TextureCopies of a whole 240x400 RGBA8 target */
static uint32_t map_addr;      /* the target whose picture is kept */
static unsigned map_frame, top_frames, copies_at_transfer;   /* the shown top-screen frame it was kept in; those frames */
static int map_pass, map_tried, map_done, copy_last;   /* ff_anark_layout's pass; the HUD's start seen, the map drawn there,
                                                          in this frame; the last frame copied the screen */
#define MAP_OFF 16
static uint32_t off_cb[MAP_OFF], off_w[MAP_OFF], off_h[MAP_OFF]; static int n_off;   /* targets other than the screens drawn
                                                                                     since the last top-screen transfer */
enum { MAP_MAXQ = 4096 };
static RfAnarkQuad *map_q; static RfOverlayMove *map_mv;   /* the touch screen's quads (here and at the transfer) */
static int quads_alloc(void) {
    if (!map_q) { map_q = malloc(MAP_MAXQ * sizeof *map_q); map_mv = malloc(MAP_MAXQ * sizeof *map_mv); }
    return map_q && map_mv;
}
int pica_map_pass(void) { return map_pass; }
int pica_map_done(void) { return map_done; }
static int ammo_done;   /* (the same pass drew the AUX ammo: ff_screen.cpp AmmoSlots) */
int pica_ammo_done(void) { return ammo_done; }
int ff_hud_log_open(void);   /* rf/ff_screen.cpp: the mission's log shows (the game draws no map meanwhile: its last picture stays) */
static int map_usable(void) { return map_addr && (top_frames - map_frame <= 30 || ff_hud_log_open()) && pica_vk_map_valid(); }
int pica_map_kept(uint32_t tex) { return map_usable() && pa_to_va((tex & 0x0fffffffu) << 3) == map_addr; }
/* the map's visible part (2026-12-11, the user: "the map box is too big"): texture coordinates of the kept picture
   (pica_vk.c reads it back now and then); ff_screen.cpp fits the map's backing to it */
int pica_map_box(float uv[4]) { return map_usable() ? pica_vk_map_box(uv) : 0; }
/* a draw of the game's, about to run */
static void map_hook(uint32_t fw, uint32_t fh) {
    if (fw == 240 && fh == 320) {   /* the touch screen: a quad showing a target drawn since the top screen's transfer */
        static int off = -1; if (off < 0) off = getenv("PWR_FF_MAP_REPLAY") != NULL;   /* A/B: its draws run again, as before */
        if (off || !(regs[0x080] & 1)) return;
        const uint32_t tex = pa_to_va((regs[0x085] & 0x0fffffffu) << 3), tw = (regs[0x082] >> 16) & 0x7ff, th = regs[0x082] & 0x7ff;
        if (!tex || (tex == map_addr && map_frame == top_frames)) return;   /* (kept already in this frame) */
        for (int i = 0; i < n_off; i++)
            if (off_cb[i] == tex && off_w[i] == tw && off_h[i] == th) {
                if (ff_hud_up() && pica_vk_map_keep(tex, tw, th)) {
                    if (!map_addr) fprintf(stderr, "screen: the map's picture kept from %08x (%ux%u) as the touch screen shows it\n", tex, tw, th);
                    map_addr = tex; map_frame = top_frames;
                }
                break;
            }
        return;
    }
    if (fw != 240 || fh != 400) {   /* another target: noted */
        const uint32_t cb = pa_to_va((regs[0x11D] & 0x0fffffffu) << 3);
        for (int i = 0; i < n_off; i++) if (off_cb[i] == cb && off_w[i] == fw && off_h[i] == fh) return;
        const int k = n_off < MAP_OFF ? n_off++ : (int)(cb >> 6) % MAP_OFF;
        off_cb[k] = cb; off_w[k] = fw; off_h[k] = fh;
        return;
    }
    /* the top screen: its 2D HUD begins */
    if (map_tried || (regs[0x2BA] & 0xffff) != 0x85 || (regs[0x107] & 1) || f24(regs[0x041]) != 120.f || f24(regs[0x043]) != 200.f) return;
    if (copy_last && g_gx_screen_copies == copies_at_transfer) return;   /* (the post-processing still to come) */
    map_tried = 1;
    extern int ff_bb_match_up(void);   /* (rf/ff_screen.cpp: Blast Ball's match screen as the HUD, no radar: drawn here too) */
    extern int ff_hud_ammo(void), ff_hud_map(void);   /* (the HUD page shows the AUX ammo, the map) */
    if ((!map_usable() && !ff_bb_match_up() && !ff_hud_ammo()) || !ff_hud_up() || !quads_alloc()) return;
    const int nq = ff_anark_touch_quads(map_q, MAP_MAXQ);
    if (nq <= 0) return;
    RfOverlayPlace pl; memset(&pl, 0, sizeof pl); memset(map_mv, 0, (size_t)nq * sizeof *map_mv);
    map_pass = 1;
    const int ok = ff_anark_layout(map_q, nq, map_mv, &pl);
    map_pass = 0;
    if (ok) { overlay_quads(map_q, nq, map_mv, &pl); ammo_done = 1; map_done = map_usable() || ff_bb_match_up() || !ff_hud_map(); }   /* (a map with no picture kept yet: at the transfer) */
}

static RfOverlayMove *rec_moves; static int rec_moves_cap;
static void overlay_replay(const RfOverlayMove *mv, const RfOverlayPlace *pl) {
    SBuf saved = { 0 };
    pica_state_save(&saved);
    rec_replaying = 1;
    /* into the top screen's color buffer (the game's last list may have left another target set) */
    static const uint16_t fbr[5] = { 0x116, 0x117, 0x11C, 0x11D, 0x11E };
    for (int i = 0; i < 5; i++) if (regs[fbr[i]] != top_fb[i]) write_reg(fbr[i], top_fb[i], 0xf);
    for (int c = 0; c < pl->cards && c < RF_OVERLAY_CARDS; c++) overlay_card(pl->card[c], pl->card_own[c] ? pl->card_rgba_of[c] : pl->card_rgba);
    /* An off-screen picture drawn again into its own target (the HUD's radar) is drawn on black (2026-11-24, the user's
       21:9 video: "the minimap has something that keeps popping up over it"): the game clears that target itself, by
       other means than the draws recorded, and the memory is shared with the bloom's copy of the scene, whose bright
       parts showed through the radar (its alpha is its red plus blue). The renderer's copies of it go first. */
    int own = -1;
    for (int d = 0; d < rec_ready_draws; d++) if (mv[d].keep && mv[d].own_target) { own = d; break; }
    if (own >= 0) {
        const uint32_t dims = rec_ready_info[own].fb[4], w = dims & 0x7ff, h = ((dims >> 12) & 0x3ff) + 1;
        pica_vk_alias_invalidate(rec_ready_info[own].cbuf, rec_ready_info[own].cbuf + w * h * 4);
        for (int f = 0; f < 5; f++) if (regs[fbr[f]] != rec_ready_info[own].fb[f]) write_reg(fbr[f], rec_ready_info[own].fb[f], 0xf);
        static const float black[4] = { 0.f, 0.f, 0.f, 1.f };
        const float all[4] = { 0.f, 0.f, (float)w, (float)h };
        overlay_card_vp(all, black, (float)w * .5f, (float)h * .5f);
    }
    {   /* the card's shader and settings undone: the touch screen's lists set only what they change */
        SRd r = { saved.p, saved.n, 0, 0 };
        pica_state_load(&r);
        for (int i = 0; i < 5; i++) if (regs[fbr[i]] != top_fb[i]) write_reg(fbr[i], top_fb[i], 0xf);
    }
    /* the touch screen's viewport and scissor as its lists set them; written, placed, at each draw */
    uint32_t L041 = 0x45e000, L043 = 0x464000, L068 = 0, L066 = regs[0x066], L067 = regs[0x067];   /* 120, 160: 240 x 320 */
    int k = 0;
    for (size_t i = 0; i < rec_ready_n; i++) {
        const RecWrite *w = &rec_ready[i];
        uint32_t id = w->id, m = w->mask;
        if (id >= 0x110 && id <= 0x11F) continue;   /* the top screen's color and depth buffers stay (and no flushes) */
        const uint32_t M = (m & 1 ? 0xffu : 0) | (m & 2 ? 0xff00u : 0) | (m & 4 ? 0xff0000u : 0) | (m & 8 ? 0xff000000u : 0);
        if (id == 0x041) { L041 = (L041 & ~M) | (w->value & M); continue; }
        if (id == 0x043) { L043 = (L043 & ~M) | (w->value & M); continue; }
        if (id == 0x068) { L068 = (L068 & ~M) | (w->value & M); continue; }
        if (id == 0x066) { L066 = (L066 & ~M) | (w->value & M); continue; }
        if (id == 0x067) { L067 = (L067 & ~M) | (w->value & M); continue; }
        if ((id == 0x22E || id == 0x22F) && (w->value & 1)) {
            const int d = k++;
            if (d >= rec_ready_draws || !mv[d].keep) continue;   /* a piece left out */
            if (mv[d].own_target) {   /* into its own target, as the game drew it */
                if (own < 0 && regs[0x11D] != rec_ready_info[d].fb[3]) {   /* the renderer's copies of what was there (the bloom's) go */
                    const uint32_t dims = rec_ready_info[d].fb[4], w = dims & 0x7ff, h = ((dims >> 12) & 0x3ff) + 1;
                    pica_vk_alias_invalidate(rec_ready_info[d].cbuf, rec_ready_info[d].cbuf + w * h * 4);
                }
                for (int f = 0; f < 5; f++) if (regs[fbr[f]] != rec_ready_info[d].fb[f]) write_reg(fbr[f], rec_ready_info[d].fb[f], 0xf);
                write_reg(0x041, L041, 0xf); write_reg(0x043, L043, 0xf); write_reg(0x068, L068, 0xf);
                write_reg(0x066, L066, 0xf); write_reg(0x067, L067, 0xf);
            } else {
                if (rec_ready_info[d].ok < 0) continue;   /* another target's, not wanted there */
                for (int f = 0; f < 5; f++) if (regs[fbr[f]] != top_fb[f]) write_reg(fbr[f], top_fb[f], 0xf);
                write_reg(0x041, overlay_reg(0x041, L041, 0, 0, pl), 0xf);
                write_reg(0x043, overlay_reg(0x043, L043, 0, 0, pl), 0xf);
                write_reg(0x068, overlay_reg(0x068, L068, mv[d].dx, mv[d].dy, pl), 0xf);
                write_reg(0x066, overlay_reg(0x066, L066, mv[d].dx, mv[d].dy, pl), 0xf);
                write_reg(0x067, overlay_reg(0x067, L067, mv[d].dx, mv[d].dy, pl), 0xf);
            }
            if (mv[d].alpha_from_color) {
                /* the last combiner stage (a pass-through in the menus' shader) makes alpha = red + blue of what it passes:
                   the black of an off-screen picture shown on the touch screen's dark HUD (the radar) drops out */
                write_reg(0x0F8, 0x00FF000Fu, 0xf);   /* rgb: previous; alpha: previous, previous */
                write_reg(0x0F9, 0x00062000u, 0xf);   /* alpha operands: its red, its blue */
                write_reg(0x0FA, 0x00020000u, 0xf);   /* rgb replace, alpha add */
                write_reg(0x0FB, 0, 0xf); write_reg(0x0FC, 0, 0xf);
            }
        }
        write_reg(id, w->value, m);
    }
    pica_sw_imm_flush();
    rec_replaying = 0;
    SRd r = { saved.p, saved.n, 0, 0 };
    pica_state_load(&r);
    free(saved.p);
}

/* gsp.c: a DisplayTransfer from the color buffer at in (in_dim: height << 16 | width), before it runs */
void pica_overlay_transfer(uint32_t in, uint32_t in_dim) {
    const uint32_t w = in_dim & 0xffff, h = in_dim >> 16;
    if (w != 240 || (h != 400 && h != 320)) return;
    pthread_mutex_lock(&P);
    if (order_on()) { fprintf(stderr, "order: transfer %08x 240x%u\n", in, h); order_left--; }
    {   /* the right eye's draws: left out from the frame's first top-screen transfer (the left eye's) to the next transfer */
        static int off = -1; if (off < 0) off = getenv("PWR_BOTH_EYES") != NULL;   /* A/B: draw both */
        const int first_top = h == 400 && !last_transfer_top;
        skip_right_eye = first_top && !g_samus_returns && !video_stereo() && !off;
        last_transfer_top = h == 400;
        right_eye_transfer = h == 400 && !first_top && !video_stereo();   /* (the menus are drawn into the shown eye only) */
    }
    if (h == 400) {   /* the top screen (one eye): the touch screen's last frame's pieces drawn into it, then its next kept */
        const uint32_t cb = pa_to_va((top_fb[3] & 0x0fffffffu) << 3);
        int drawn_b = 0;
        const int want_b = cb == in && !right_eye_transfer && ff_anark_wanted();
        const int kept = map_usable();   /* the map's picture kept on the GPU (map_hook) */
        targets_drawn = 0;
        if (want_b && !kept && rec_ready_n && rec_ready_draws) {   /* the HUD without it: the radar drawn into its own target
                                                                      first (the game's draws of its picture; ff_overlay_layout
                                                                      keeps only those then) */
            if (rec_moves_cap < rec_ready_draws) {
                RfOverlayMove *p = realloc(rec_moves, (size_t)rec_ready_draws * sizeof *p);
                if (p) { rec_moves = p; rec_moves_cap = rec_ready_draws; }
            }
            RfOverlayPlace pl;
            if (rec_moves_cap >= rec_ready_draws) {
                memset(rec_moves, 0, (size_t)rec_ready_draws * sizeof *rec_moves); memset(&pl, 0, sizeof pl);
                if (ff_overlay_layout(rec_ready_info, rec_ready_draws, rec_moves, &pl)) { overlay_replay(rec_moves, &pl); targets_drawn = 1; }
            }
        }
        if (want_b && map_done && ff_map_alone()) drawn_b = 1;   /* the HUD's map alone, under the HUD already */
        else if (want_b && quads_alloc()) {   /* option B: the menu (or the HUD's pieces) from the game's state */
            int nq = ff_anark_touch_quads(map_q, MAP_MAXQ);
            RfOverlayPlace pl; memset(&pl, 0, sizeof pl); memset(map_mv, 0, (size_t)(nq > 0 ? nq : 0) * sizeof *map_mv);
            if (nq > 0 && ff_anark_layout(map_q, nq, map_mv, &pl)) {
                /* the top screen's own text boxes that go over it (ff_anark_top_layout) */
                const int nt = ff_anark_top_quads(map_q + nq, MAP_MAXQ - nq);
                if (nt > 0) {
                    memset(map_mv + nq, 0, (size_t)nt * sizeof *map_mv);
                    if (ff_anark_top_layout(map_q + nq, nt, map_mv + nq, &pl)) nq += nt;
                }
                overlay_quads(map_q, nq, map_mv, &pl);
                if (pica_vk_enabled()) pica_vk_flush();
                drawn_b = 1;
            }
        }
        /* the game's own draws again (option A; under option B only the radar's picture, which a kept one makes needless) */
        if (!drawn_b && !(want_b && kept) && rec_ready_n && rec_ready_draws && cb == in && !right_eye_transfer) {
            if (rec_moves_cap < rec_ready_draws) {
                RfOverlayMove *p = realloc(rec_moves, (size_t)rec_ready_draws * sizeof *p);
                if (p) { rec_moves = p; rec_moves_cap = rec_ready_draws; }
            }
            RfOverlayPlace pl;
            if (rec_moves_cap >= rec_ready_draws) {
                memset(rec_moves, 0, (size_t)rec_ready_draws * sizeof *rec_moves);
                memset(&pl, 0, sizeof pl);
                if (ff_overlay_layout(rec_ready_info, rec_ready_draws, rec_moves, &pl)) {
                    overlay_replay(rec_moves, &pl);
                    if (pica_vk_enabled()) pica_vk_flush();
                }
            }
        }
        /* the next frame: the map not drawn yet; the screen copied in this one or not; other targets noted afresh. The touch
           screen's draws are recorded for menus (option A) and, without a kept picture, for the radar's. */
        map_tried = map_done = ammo_done = 0; n_off = 0;
        copy_last = g_gx_screen_copies != copies_at_transfer; copies_at_transfer = g_gx_screen_copies;
        if (!right_eye_transfer) top_frames++;
        rec_n = 0; rec_draws = 0; rec_on = ff_overlay_recording() && !(kept && ff_hud_up());
    } else if (rec_on) {   /* the touch screen: its writes and pieces are the next replay's */
        RecWrite *t = rec_ready; size_t tc = rec_ready_cap;
        rec_ready = rec_cur; rec_ready_cap = rec_cap; rec_ready_n = rec_n;
        rec_cur = t; rec_cap = tc; rec_n = 0;
        RfOverlayDraw *ti = rec_ready_info; int tic = rec_ready_info_cap;
        rec_ready_info = rec_info; rec_ready_info_cap = rec_info_cap; rec_ready_draws = rec_draws;
        rec_info = ti; rec_info_cap = tic; rec_draws = 0; rec_on = 0;
    }
    pthread_mutex_unlock(&P);
}
void pica_run_buf_timed(const uint8_t *buf, uint32_t va, uint32_t size) {
    extern unsigned long long g_prof_list_ns; extern uint64_t prof_ns(void);
    uint64_t t0 = prof_ns(); pica_run_buf(buf, va, size); g_prof_list_ns += prof_ns() - t0;
}

void pica_stats(uint32_t *lists, uint32_t *draws) { *lists = n_lists; *draws = n_draws; }
