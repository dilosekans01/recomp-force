/* gsp::Gpu: shared memory (interrupt queues, framebuffer info, GX command queues), GX commands, VBlank.
 * Shared memory layout (0x1000 bytes):
 *   +0x000 + 0x40*thread  interrupt queue {u8 first, u8 count, u8 missed, u8 flags, u32 pad[3]?, u8 ids[0x34]} (ids at +0xC)
 *   +0x200 + 0x80*thread  top screen framebuffer info {u8 index, u8 update, u16 pad, FrameBufferInfo[2] (0x1C each)}
 *   +0x240 + 0x80*thread  bottom screen framebuffer info
 *   +0x800 + 0x200*thread GX command queue {u8 index, u8 count, u8 status, u8 stop, u32 pad[7], cmd[15] x 0x20}
 * GX command addresses are process virtual addresses.
 * GX commands run on a GPU worker thread (as the real GPU runs beside the CPU): TriggerCmdReqQueue only wakes it.
 * It takes one command at a time out of a queue under G, executes it without G (a software draw can take a long
 * time and must not stall the host VBlank tick), then raises the completion interrupt. */
#include "pica_int.h"
#include "one_eye.h"
#include "runtime.h"
#include "state.h"
#include "rf/rf.h"
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
int k_current_index(void);
static void gx_wake_up(void);   /* (the worker's, below) */

#define HDR(id, normal, translate) (((uint32_t)(id) << 16) | ((normal) << 6) | (translate))
#define MAX_GSP_THREADS 4

static pthread_mutex_t G = PTHREAD_MUTEX_INITIALIZER;
static KObject *shmem;                       /* the 0x1000-byte block; shmem->addr is where the game mapped it */
static KObject *events[MAX_GSP_THREADS];
static uint32_t event_handles[MAX_GSP_THREADS];   /* the handles they were registered with (the hang report) */
static int nthreads;
static ScreenSource screens[2];
/* mirror of GPU MMIO written through WriteHWRegs (offsets from 0x1EB00000); 0x400400/0x400500 are the LCD blocks */
#define HWREG_SIZE 0x420000u
static uint32_t *hwregs;
static int screen_from_regs;   /* the game drives the LCDs through registers rather than SetBufferSwap */

static uint32_t hw(uint32_t off) { return hwregs && off < HWREG_SIZE ? hwregs[off / 4] : 0; }

/* LCD framebuffer block: +0x68/+0x6C left address A/B (physical), +0x70 format, +0x78 select, +0x90 stride */
static void screen_from_lcd_regs(int scr) {
    uint32_t b = scr ? 0x400500u : 0x400400u;
    uint32_t pa = (hw(b + 0x78) & 1) ? hw(b + 0x6C) : hw(b + 0x68);
    uint32_t va = pa_to_va(pa);
    if (!va) return;
    screens[scr].addr = va; screens[scr].format = hw(b + 0x70) & 7; screens[scr].stride = hw(b + 0x90); screens[scr].valid = 1;
    screens[scr].right = 0;   /* (only before the game's first swap: the boot logo) */
}

unsigned g_gsp_top_swaps;   /* top-screen framebuffer swaps = game frames */
unsigned g_gsp_bottom_swaps;   /* the bottom screen's (video.c: a picture to present) */
/* frame times between top-screen swaps, for main.c's 2 s line (stutter: the longest, how many over 10/20/50 ms) */
double g_frame_max_ms; unsigned g_frame_over[3];
double g_main_iter_max_ms, g_main_part_max[5];   /* main.c: its longest loop pass since the last frame, and of its parts (input, VBlank, cheats, video) (PWR_HITCH) */
/* main.c's long-frame lines (its watchdog thread samples what each thread does while a frame takes long): when the last
   frame ended (CLOCK_MONOTONIC, ms), and each frame over 200 ms, its length and the swap that ended it */
volatile double g_frame_last_ms, g_long_frame_ms;
volatile unsigned g_long_frame_end, g_long_frames;
static void frame_time_note(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; static double last;
    if (last > 0 && now - last > 200) {
        g_long_frame_ms = now - last; g_long_frame_end = g_gsp_top_swaps;
        __atomic_add_fetch(&g_long_frames, 1, __ATOMIC_RELEASE);
    }
    g_frame_last_ms = now;
    /* PWR_HITCH=<ms>: each frame longer than that, with what the GX worker did meanwhile */
    static double hitch = -1; if (hitch < 0) { const char *h = getenv("PWR_HITCH"); hitch = h ? atof(h) : 0; }
    extern unsigned long long g_prof_list_ns, g_prof_fence_ns, g_prof_hash_ns, g_prof_wb_ns, g_prof_flush_ns, g_prof_draw_ns;
    static unsigned long long l0, f0, h0, w0, fl0, d0, y0[5]; static unsigned c0; extern unsigned g_gsp_gx_cmds;
    extern unsigned long long g_prof_wait_why[5];
    if (last > 0) {
        double d = now - last;
        if (d > g_frame_max_ms) g_frame_max_ms = d;
        g_frame_over[0] += d > 10; g_frame_over[1] += d > 20; g_frame_over[2] += d > 50;
        if (hitch > 0 && d > hitch) {
            #define DL(v, o) ((v) >= (o) ? ((v) - (o)) / 1e6 : (v) / 1e6)
            fprintf(stderr, "hitch: at %.0f ms frame %u took %.1f ms: GX lists %.1f (draws %.1f, flush %.1f), GPU waits %.1f, write-backs %.1f, hashing %.1f, "
                    "GX commands %u, main loop longest pass %.1f ms (input %.1f, VBlank %.1f, cheats %.1f, video %.1f); waits by cause: targets %.1f, GX commands %.1f, "
                    "set reuse %.1f + %.1f\n", now, g_gsp_top_swaps, d, DL(g_prof_list_ns, l0), DL(g_prof_draw_ns, d0),
                    DL(g_prof_flush_ns, fl0), DL(g_prof_fence_ns, f0), DL(g_prof_wb_ns, w0), DL(g_prof_hash_ns, h0), g_gsp_gx_cmds - c0, g_main_iter_max_ms,
                    g_main_part_max[0], g_main_part_max[1], g_main_part_max[2], g_main_part_max[3],
                    DL(g_prof_wait_why[0], y0[0]), DL(g_prof_wait_why[1], y0[1]), DL(g_prof_wait_why[2], y0[2]), DL(g_prof_wait_why[4], y0[4]));
            #undef DL
        }
    }
    l0 = g_prof_list_ns; f0 = g_prof_fence_ns; h0 = g_prof_hash_ns; w0 = g_prof_wb_ns; fl0 = g_prof_flush_ns; d0 = g_prof_draw_ns; c0 = g_gsp_gx_cmds;
    memcpy(y0, g_prof_wait_why, sizeof y0);
    g_main_iter_max_ms = 0; memset(g_main_part_max, 0, sizeof g_main_part_max);
    last = now;
}
static uint32_t sh(void) { return shmem ? shmem->addr : 0; }

/* The queue headers in shared memory (byte 0 first index, byte 1 count, byte 2 flag) are updated by the game's threads
   with LDREX/STREX while this runs on other host threads, so every header change here is one compare-and-swap of the
   word: separate byte writes could undo the game's own update in between (a lost GX command left the game waiting
   for a list that never ran, and a frozen screen). */
static uint32_t *hdr(uint32_t q) { return (uint32_t *)(g_mem + q); }

void k_ev(int code, uint32_t a, uint32_t b);
static void push_irq_now(int id) {
    k_ev(0x20, (uint32_t)id, 0);
    if (!shmem || !shmem->addr) return;
    for (int t = 0; t < nthreads; t++) {
        uint32_t q = sh() + 0x40u * (uint32_t)t, old = __atomic_load_n(hdr(q), __ATOMIC_SEQ_CST), nw;
        do {
            uint32_t first = old & 0xff, count = (old >> 8) & 0xff;
            if (count >= 0x34) nw = old | 0x10000u;                /* missed */
            else { wr8(q + 0xC + (first + count) % 0x34, (uint32_t)id); nw = (old & ~0xff00u) | (count + 1) << 8; }
        } while (!__atomic_compare_exchange_n(hdr(q), &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        /* signaled even when the queue is full: if the game's handler ever missed a wake-up, the queue fills (VBlanks
           alone do it in under half a second) and without a signal it would never run again */
        if (events[t]) k_signal(events[t]);
    }
}

/* While TriggerCmdReqQueue waits for small command lists to finish (PWR_GX_SYNC_MAX), the interrupts they raise are held back
   and delivered after the call returns, as the game expects (it learns of completion only after the trigger returned). */
static int irq_hold, nheld; static int held[64];
static void push_irq(int id) {
    if (irq_hold) {   /* VBlanks once each: a long hold must not overflow the game's 52-entry queue with them (that dropped the
                         P3D). Completions (PSC0/1, PPF, P3D, DMA) each keep their own entry, as on the 3DS: Federation Force
                         counts them, and two memory fills run in one hold delivered one PSC0, so it waited for the other
                         forever (a stall at boot in about 1 start of 5, 2026-11-23) */
        if (id == GSP_IRQ_VBLANK_TOP || id == GSP_IRQ_VBLANK_BOTTOM)
            for (int i = 0; i < nheld; i++) if (held[i] == id) return;
        {   /* the log: a completion held twice in one hold (once dropped: the case above) */
            static int told;
            for (int i = 0; i < nheld && told < 5; i++) if (held[i] == id) { told++; fprintf(stderr, "gsp: interrupt %d twice in one held batch (both delivered)\n", id); break; }
        }
        if (nheld < 64) held[nheld++] = id;
        return;
    }
    push_irq_now(id);
}

/* Stereoscopic 3D (#17). Samus Returns does it itself: it reads the 3D slider from the shared page every frame (a float
   at +0x80; "3D on" when it is above 0 and the byte at +0x84 is 0: 0x19FFCC, 0x21B630) into its stereo camera
   (0x2172C4), draws both eyes every frame, and gives the top screen a right-eye framebuffer (FrameBufferInfo +8, the
   format's bit 5: the LCD in 3D mode). With the slider at 0 (as before) both eyes are the same picture. The slider is
   up only while the presenter shows both eyes (video_stereo: not with OpenGL), and written every VBlank, so a save
   state made with another value cannot keep it. */
static uint32_t right_eye(uint32_t right, uint32_t format) { return (format & 0x20) ? right : 0; }
static void stereo_slider(void) {
    float depth = 0.f; int swap;
    if (!video_stereo() || !rf_stereo(&depth, &swap)) depth = 0.f;
    uint32_t u; memcpy(&u, &depth, 4);
    wr32(VA_SHARED + 0x80, u);
}

/* framebuffer info for one screen: apply the pending entry if the update flag is set */
/* PWR_GX_HAZARD=1 (a test, slow): does the game write into memory a frame's drawing read, after that drawing was done and
   before its next frame starts? Each range the GX commands read (lists, vertices, indices, textures) is hashed when it is
   read and again when the VBlank takes the frame's picture; every 600 frames, and at each of the first changes, a line.
   =2: again when the game queues its next frame's first command: what it prepares by then may run beside the drawing too.
   =3 (the Switch, where the game is told of its commands ahead): of what the last frame read, what has changed between the
   moment the game was told and the GX thread's read, that is, what was really drawn from memory written too early */
static struct { uint32_t addr, size; uint64_t hash; const char *what; } *hz; static unsigned hz_n; static int hz_on = -1, hz_closed;
#define HZ_MAX 60000
static uint64_t hz_hash(uint32_t a, uint32_t n) { uint64_t h = 0xcbf29ce484222325ull, v; for (; n >= 8; n -= 8, a += 8) { memcpy(&v, g_mem + a, 8); h = (h ^ v) * 0x100000001B3ull; h ^= h >> 31; } for (; n; n--, a++) h = (h ^ g_mem[a]) * 0x100000001B3ull; return h; }
static int hz3 = -1; static pthread_mutex_t hz3_m = PTHREAD_MUTEX_INITIALIZER;
static struct Hz3 { uint32_t addr, size; uint64_t hash; } *hz3_l[2]; static unsigned hz3_n[2], hz3_cur, hz3_frames, hz3_bad_frames, hz3_told, hz3_checked, hz3_took; static int hz3_bad;
static uint32_t hz3_at[2][65536];   /* (a range's place in the list + 1) */
static uint32_t hz3_find(int l, uint32_t a, uint32_t n) { uint32_t s = (a * 2654435761u ^ n * 40503u) >> 16; for (; hz3_at[l][s]; s = (s + 1) & 65535) { const struct Hz3 *h = &hz3_l[l][hz3_at[l][s] - 1]; if (h->addr == a && h->size == n) break; } return s; }
static int hz3_mode(void) { if (hz3 < 0) { const char *e = getenv("PWR_GX_HAZARD"); hz3 = e && atoi(e) == 3 && (hz3_l[0] = malloc(HZ_MAX / 2 * sizeof **hz3_l)) && (hz3_l[1] = malloc(HZ_MAX / 2 * sizeof **hz3_l)); } return hz3; }
static void hz3_frame(void) {   /* a frame's first command, the last one drawn */
    pthread_mutex_lock(&hz3_m);
    hz3_cur ^= 1; hz3_n[hz3_cur] = 0; memset(hz3_at[hz3_cur], 0, sizeof hz3_at[0]);
    hz3_bad_frames += hz3_bad != 0; hz3_bad = 0;
    if (++hz3_frames % 200 == 0) fprintf(stderr, "hazard: %u frames told ahead or not, %u ranges compared (told %u times), %u frames drew from memory written after the game was told\n", hz3_frames, hz3_checked, hz3_took, hz3_bad_frames);
    pthread_mutex_unlock(&hz3_m);
}
static void hz3_tell(void) {   /* the game about to be told: what the last frame read, as it is now */
    pthread_mutex_lock(&hz3_m);
    const int l = hz3_cur ^ 1; for (unsigned i = 0; i < hz3_n[l]; i++) hz3_l[l][i].hash = hz_hash(hz3_l[l][i].addr, hz3_l[l][i].size) | 1;
    hz3_took++;
    pthread_mutex_unlock(&hz3_m);
}
static void hz3_note(uint32_t addr, uint32_t size, const char *what) {   /* the GX thread, about to read it */
    if (!size || (addr >= 0x1F000000u && addr < 0x1F600000u)) return;
    pthread_mutex_lock(&hz3_m);
    const int c = hz3_cur; uint32_t s = hz3_find(c, addr, size);
    if (!hz3_at[c][s] && hz3_n[c] < HZ_MAX / 2) { hz3_l[c][hz3_n[c]].addr = addr; hz3_l[c][hz3_n[c]].size = size; hz3_l[c][hz3_n[c]].hash = 0; hz3_at[c][s] = ++hz3_n[c]; }
    s = hz3_find(c ^ 1, addr, size);
    if (hz3_at[c ^ 1][s]) {
        const uint64_t was = hz3_l[c ^ 1][hz3_at[c ^ 1][s] - 1].hash;
        if (was) { hz3_checked++; if (was != (hz_hash(addr, size) | 1)) { hz3_bad++; if (hz3_told < 80) { hz3_told++; fprintf(stderr, "hazard: frame %u: %s at %08x, %u bytes, drawn after the game wrote it again\n", hz3_frames, what, addr, size); } } }
    }
    pthread_mutex_unlock(&hz3_m);
}
void gsp_hazard_note(uint32_t addr, uint32_t size, const char *what) {
    if (hz3_mode()) { hz3_note(addr, size, what); return; }
    if (hz_on < 0) { const char *e = getenv("PWR_GX_HAZARD"); hz_on = !e ? 0 : atoi(e) > 1 ? 2 : 1; if (hz_on) hz = malloc(HZ_MAX * sizeof *hz); }
    if (hz_on <= 0 || !hz || !size || hz_n >= HZ_MAX) return;
    if (addr >= 0x1F000000u && addr < 0x1F600000u) return;   /* (VRAM: the GX commands themselves write it, in their order) */
    static uint32_t seen[4096][2]; static unsigned seen_frame[4096]; extern unsigned g_gsp_top_swaps;   /* (the same range again in this frame) */
    const uint32_t s = (addr * 2654435761u ^ size * 40503u) >> 20;
    if (seen_frame[s] == g_gsp_top_swaps + 1 && seen[s][0] == addr && seen[s][1] == size) return;
    seen_frame[s] = g_gsp_top_swaps + 1; seen[s][0] = addr; seen[s][1] = size;
    hz[hz_n].addr = addr; hz[hz_n].size = size; hz[hz_n].what = what; hz[hz_n++].hash = hz_hash(addr, size);
}
static void hazard_check(void) {   /* (under G, the worker idle, a new top screen about to be taken) */
    if (hz_on <= 0) return;
    static unsigned frames, told, changed_frames; static unsigned long long ranges, bytes; unsigned changed = 0;
    for (unsigned i = 0; i < hz_n; i++) {
        ranges++; bytes += hz[i].size;
        if (hz_hash(hz[i].addr, hz[i].size) == hz[i].hash) continue;
        changed++;
        if (told < 60) { told++; fprintf(stderr, "hazard: frame %u: %s at %08x, %u bytes, written after its drawing\n", frames, hz[i].what, hz[i].addr, hz[i].size); }
    }
    hz_n = 0; frames++; changed_frames += changed != 0;
    if (frames % 200 == 0) fprintf(stderr, "hazard: %u frames, %llu ranges read (%llu MB), %u frames with a range written after its drawing\n", frames, ranges, bytes >> 20, changed_frames);
}
static int pace_due;   /* (under G) the game's last picture was taken, its next frame not begun (frame_pace) */
static unsigned gx_since_swap;   /* GX commands done since the game's last new top screen was taken (under G) */
static int gx_busy;   /* the worker holds a popped command (under G) */
static void take_fb_info(int screen) {
    for (int t = 0; t < nthreads; t++) {
        uint32_t base = sh() + 0x200u + 0x80u * (uint32_t)t + (screen ? 0x40u : 0u);
        if (!rd8(base + 1)) continue;
        uint32_t idx = rd8(base) & 1, e = base + 4 + 0x1Cu * idx;
        /* FrameBufferInfo: active_fb, left vaddr, right vaddr, stride, format, select, attribute */
        screens[screen].addr = rd32(e + 4); screens[screen].stride = rd32(e + 12);
        screens[screen].right = screen ? 0 : right_eye(rd32(e + 8), rd32(e + 16));
        if (!screen) one_eye_shown(rd32(e + 4), rd32(e + 8));
        screens[screen].format = rd32(e + 16) & 7; screens[screen].valid = 1;
        wr8(base + 1, 0);
        screen_from_regs = 0;   /* per-frame swaps through shared memory take over from the initial LCD registers */
        if (screen == 0) { if (hz_on > 1) hz_closed = 1; else if (!gx_busy) hazard_check(); gx_since_swap = 0; pace_due = 1; g_gsp_top_swaps++; frame_time_note(); } else g_gsp_bottom_swaps++;
    }
}


/* PWR_GX_TIMELINE=1: one line per GX command start/end and per VBlank (pushed or held back), with host time */
static int gxt = -1;
uint64_t k_ticks(void);
static double gxt_now(void) { return k_ticks() / 268111856.0; }   /* same clock as the kernel's PWR_TRACE_SLEEP lines */
#define GXT(...) do { if (gxt < 0) gxt = getenv("PWR_GX_TIMELINE") != NULL; if (gxt) { fprintf(stderr, "gxt: %.4f ", gxt_now()); fprintf(stderr, __VA_ARGS__); } } while (0)

void gsp_mark(const char *what) { GXT("%s\n", what); }   /* (main.c's loop, in the same lines) */
/* PWR_GX_STATS=1: the worker's time per GX command type and the VBlanks held back, printed with the 2 s stats */
static uint64_t gxs_ns[8], gxs_n[8], gxs_held, gxs_late, gxs_vb;
static uint64_t gxc_ns[5], gxc_n[3];
static struct { uint32_t in, out, size; uint64_t n, ns; const char *why; } gxcpu[6];   /* TextureCopy: one word (0), before (1), its bookkeeping (2), the GPU's attempt (3), the CPU's copy (4); n: fills, GPU, CPU */
/* hand-off latencies: TriggerCmdReqQueue -> the worker starts it; the worker's completion interrupt -> the next trigger */
static uint64_t gxl_trig, gxl_end, gxl_ts, gxl_tsn, gxl_et, gxl_etn;
void gsp_stats(void) {
    static int on = -1; if (on < 0) on = getenv("PWR_GX_STATS") != NULL;
    if (!on) return;
    pthread_mutex_lock(&G);
    fprintf(stderr, "gx: vblanks %llu, held %llu (delivered late %llu);", (unsigned long long)gxs_vb, (unsigned long long)gxs_held, (unsigned long long)gxs_late);
    for (int i = 1; i < 6; i++) if (gxs_n[i]) fprintf(stderr, " %02x: %llu x %.2f ms", i, (unsigned long long)gxs_n[i], gxs_ns[i] / 1e6 / gxs_n[i]);
    fprintf(stderr, "; trigger->start %llu x %.3f ms, irq->trigger %llu x %.3f ms\n", (unsigned long long)gxl_tsn, gxl_tsn ? gxl_ts / 1e6 / gxl_tsn : 0.,
            (unsigned long long)gxl_etn, gxl_etn ? gxl_et / 1e6 / gxl_etn : 0.);
    gxl_ts = gxl_tsn = gxl_et = gxl_etn = 0;
    if (gxc_n[0] + gxc_n[1] + gxc_n[2]) {
        fprintf(stderr, "gx: TextureCopy: %llu one word %.1f ms, %llu GPU, %llu CPU; before %.1f, bookkeeping %.1f, GPU attempts %.1f, CPU copies %.1f ms (in 2 s)\n",
                (unsigned long long)gxc_n[0], gxc_ns[0] / 1e6, (unsigned long long)gxc_n[1], (unsigned long long)gxc_n[2], gxc_ns[1] / 1e6, gxc_ns[2] / 1e6, gxc_ns[3] / 1e6, gxc_ns[4] / 1e6);
        memset(gxc_ns, 0, sizeof gxc_ns); memset(gxc_n, 0, sizeof gxc_n);
        for (int k = 0; k < 6 && gxcpu[k].n; k++)
            fprintf(stderr, "gx: TextureCopy on the CPU: %08x -> %08x size %x, %llu x %.2f ms (%s)\n", gxcpu[k].in, gxcpu[k].out, gxcpu[k].size,
                    (unsigned long long)gxcpu[k].n, gxcpu[k].ns / 1e6 / gxcpu[k].n, gxcpu[k].why);
        memset(gxcpu, 0, sizeof gxcpu);
    }
    { extern unsigned long long g_prof_hash_ns, g_prof_wb_ns, g_prof_flush_ns, g_prof_draw_ns, g_prof_list_ns, g_prof_fence_ns, g_prof_tex_ns;
      extern unsigned g_gsp_top_swaps; static unsigned last; double fr = g_gsp_top_swaps - last ? (double)(g_gsp_top_swaps - last) : 1; last = g_gsp_top_swaps;
      extern unsigned long long g_vk_gpu_us; static unsigned long long gpu_last;
      fprintf(stderr, "gx: per frame: lists %.2f ms = draws %.2f (textures %.2f) + flush %.2f + rest; waits for the GPU %.2f, write-backs %.2f (waits included); hashing %.2f; GPU busy %.2f\n",
              g_prof_list_ns / 1e6 / fr, g_prof_draw_ns / 1e6 / fr, g_prof_tex_ns / 1e6 / fr, g_prof_flush_ns / 1e6 / fr, g_prof_fence_ns / 1e6 / fr,
              g_prof_wb_ns / 1e6 / fr, g_prof_hash_ns / 1e6 / fr, (g_vk_gpu_us - gpu_last) / 1e3 / fr);
      gpu_last = g_vk_gpu_us;
      { extern unsigned long long g_prof_wait_why[5];
        fprintf(stderr, "gx: GPU waits per frame: textures/targets %.2f, GX commands %.2f, set reuse %.2f + %.2f ms\n", g_prof_wait_why[0] / 1e6 / fr, g_prof_wait_why[1] / 1e6 / fr,
                g_prof_wait_why[2] / 1e6 / fr, g_prof_wait_why[4] / 1e6 / fr);
        memset(g_prof_wait_why, 0, sizeof g_prof_wait_why); }
      g_prof_hash_ns = g_prof_wb_ns = g_prof_flush_ns = g_prof_draw_ns = g_prof_list_ns = g_prof_fence_ns = g_prof_tex_ns = 0; }
    { extern void k_stats(void); pthread_mutex_unlock(&G); k_stats(); pthread_mutex_lock(&G); }
    memset(gxs_ns, 0, sizeof gxs_ns); memset(gxs_n, 0, sizeof gxs_n); gxs_held = gxs_late = gxs_vb = 0;
    pthread_mutex_unlock(&G);
}
static uint64_t gxs_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

static int vblank_held;   /* a VBlank held back below: delivered once the worker has caught up (under G) */
static void deliver_vblank(void) {   /* under G */
    k_ev(0x21, 0, 0);
    vblank_held = 0;
    stereo_slider();
    { extern void uds_shared_page(void); uds_shared_page(); }   /* (uds.c: a state made without them cannot keep zeros) */
    if (shmem && shmem->addr) { take_fb_info(0); take_fb_info(1); }
    push_irq(GSP_IRQ_VBLANK_TOP); push_irq(GSP_IRQ_VBLANK_BOTTOM);
}

/* The Switch (2026-12-22): the game told that its GX commands are done as soon as it queues them. A 3DS game waits for the
   GPU to finish a frame, then does the last of its own work for the next (3 ms on the console) and hands the picture over;
   the GX thread's 17 ms and those came one after the other. Told at once, it does them while the GX thread draws, and the
   VBlank that starts its next frame still waits until every command is done. What the drawing reads is not written before
   that VBlank (PWR_GX_HAZARD=1 checks it), except by what the game loads: not within half a second of a large file read or
   a loaded state, and a read waits for the drawing under way. PWR_GX_AHEAD=0: told when each is done, as before. */
#define AHEAD_MAX 512
static struct { uint32_t w[8]; uint8_t *snap; int told; } ahead[AHEAD_MAX]; static unsigned ahead_r, ahead_w;
static int ahead_on, ahead_untold;   /* this frame's commands: told at once; a RequestDma among them, told when done, and what follows it */
static uint64_t ahead_not_before; static unsigned ahead_frames[2], ahead_reads; static unsigned long long ahead_read_bytes;
static int gx_queued(void) {   /* under G: the commands waiting for the worker */
    int n = (int)(ahead_w - ahead_r);
    for (int q = 0; shmem && shmem->addr && q < nthreads; q++) n += rd8(sh() + 0x801u + 0x200u * (uint32_t)q);
    return n;
}
/* A frame's last draws under way, only its copies to the screens after them (Federation Force: the HUD's list, 1.7 ms): the
   VBlank held back is given then, not at the end. The game then does what it does between a VBlank and its next frame's first
   command (1 to 1.5 ms on the Switch, the GX thread idle meanwhile) beside those draws, and is held at that command until
   they are done (frame_wait), so nothing of the frame after is written over what they read (PWR_GX_HAZARD=3 checks it). The
   frame's picture is still taken when it is done. PWR_GX_EARLY=0: at the end, as before (2026-12-22) */
static int gx_last_draws, vblank_early;   /* (under G) such draws under way or done; a VBlank given so, the picture not taken yet */
static int last_draws(const uint32_t *w) {   /* w: the command about to run */
    static int on = -1; if (on < 0) { const char *e = getenv("PWR_GX_EARLY"); on = !e || atoi(e); }
    if (!on || !ahead_on || (w[0] & 0xff) != 0x01 || ahead_r == ahead_w || gx_queued() != (int)(ahead_w - ahead_r)) return 0;
    for (unsigned i = ahead_r; i != ahead_w; i++) if ((ahead[i % AHEAD_MAX].w[0] & 0xff) != 0x03) return 0;
    for (int t = 0; shmem && shmem->addr && t < nthreads; t++) if (rd8(sh() + 0x201u + 0x80u * (uint32_t)t)) return 1;   /* (its picture handed over already) */
    return 0;
}
static void vblank_give_early(void) {
    GXT("vblank (early, beside the last draws)\n");
    vblank_held = 0; vblank_early = 1; gxs_late++;
    stereo_slider();
    { extern void uds_shared_page(void); uds_shared_page(); }
    push_irq(GSP_IRQ_VBLANK_TOP); push_irq(GSP_IRQ_VBLANK_BOTTOM);
}
void gsp_ahead_line(void) {
    pthread_mutex_lock(&G);
    fprintf(stderr, "gx: frames told ahead %u, not %u; the game's file reads %u (%llu KB)\n", ahead_frames[1], ahead_frames[0], ahead_reads, ahead_read_bytes >> 10);
    ahead_frames[0] = ahead_frames[1] = ahead_reads = 0; ahead_read_bytes = 0;
    pthread_mutex_unlock(&G);
}
/* main.c, at a tick: the game is in the middle of a frame (GX commands since its last new top screen, none waiting to be shown) */
int gsp_frame_open(void) {
    pthread_mutex_lock(&G);
    const int drawing = gx_busy || gx_queued();
    int open = drawing || gx_since_swap;
    for (int t = 0; open && shmem && shmem->addr && t < nthreads; t++) if (rd8(sh() + 0x201u + 0x80u * (uint32_t)t)) open = ahead_on && drawing;
    if (gx_last_draws && !vblank_early) open = 0;   /* (its VBlank is given beside its last draws) */
    pthread_mutex_unlock(&G);
    return open;
}
void gsp_vblank(void) {
    {   /* PWR_TRACE_WINDOW=<start s>,<length s>: PWR_TRACE output only in that window (counted in 60 Hz VBlanks) */
        extern int g_trace; static long n, a = -2, b;
        if (a == -2) { const char *e = getenv("PWR_TRACE_WINDOW"); a = -1; if (e) { a = (long)(atof(e) * 60); const char *c = strchr(e, ',');
                       b = a + (long)((c ? atof(c + 1) : 1) * 60); } }
        if (a >= 0) { n++; if (n == a) { g_trace = 1; fprintf(stderr, "pwr: trace window opens\n"); } if (n == b) { g_trace = 0; fprintf(stderr, "pwr: trace window closes\n"); } }
    }
    pthread_mutex_lock(&G);
    {   /* The GPU of a 3DS keeps up with the game; the host worker may not, and the game then runs several frames ahead of
           it and reuses vertex/texture memory the worker has not read yet (garbled text and sky, wrong frames). Hold the
           tick back while more than PWR_GX_MAXLAG commands are queued or running (0: never), so the game paces to the GPU. */
        static int maxlag = -1; if (maxlag < 0) { const char *e = getenv("PWR_GX_MAXLAG"); maxlag = e ? atoi(e) : 1; }
        const int lag = gx_busy + gx_queued();
        gxs_vb++;
        if (maxlag > 0 && lag > 0 && ahead_on && gx_last_draws && !vblank_early) { vblank_give_early(); pthread_mutex_unlock(&G); return; }
        if (maxlag > 0 && lag > (ahead_on ? 0 : maxlag)) { GXT("vblank held (lag %d)\n", lag); vblank_held = 1; gxs_held++; pthread_mutex_unlock(&G); return; }
    }
    GXT("vblank\n");
    deliver_vblank();
    {   /* render targets' downloads still on their way land once a frame, while the worker is idle (the game's own code could
           read a target; on a 3DS the GPU has written it long before). PWR_VK_NO_VBLANK_WB=1: not here */
        static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_VBLANK_WB") != NULL;
        if (!off && !gx_busy) pica_vk_sync_ready();   /* never waits for the GPU */
        pica_vk_ask_vblank();   /* (OpenGL: the worker reads out what it put off, at its next wait: busy or not now) */
        if (pica_vk_owed_asked() && !gx_busy) gx_wake_up();
    }
    pthread_mutex_unlock(&G);
}

int gsp_screens(ScreenSource *top, ScreenSource *bottom) {
    pthread_mutex_lock(&G);
    if (screen_from_regs) { screen_from_lcd_regs(0); screen_from_lcd_regs(1); }
    *top = screens[0]; *bottom = screens[1]; pthread_mutex_unlock(&G);
    return top->valid || bottom->valid;
}

/* ---- GX commands ---- */
static const int bpp_of[8] = { 4, 3, 2, 2, 2, 0, 0, 0 };   /* RGBA8, RGB8, RGB565, RGB5A1, RGBA4 */

static void decode_px(const uint8_t *p, int fmt, uint8_t rgba[4]) {
    uint32_t v;
    switch (fmt) {
    case 0: rgba[0] = p[3]; rgba[1] = p[2]; rgba[2] = p[1]; rgba[3] = p[0]; return;
    case 1: rgba[0] = p[2]; rgba[1] = p[1]; rgba[2] = p[0]; rgba[3] = 255; return;
    case 2: v = p[0] | p[1] << 8; rgba[0] = (uint8_t)((v >> 11) * 255 / 31); rgba[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63); rgba[2] = (uint8_t)((v & 31) * 255 / 31); rgba[3] = 255; return;
    case 3: v = p[0] | p[1] << 8; rgba[0] = (uint8_t)((v >> 11) * 255 / 31); rgba[1] = (uint8_t)(((v >> 6) & 31) * 255 / 31); rgba[2] = (uint8_t)(((v >> 1) & 31) * 255 / 31); rgba[3] = (v & 1) ? 255 : 0; return;
    case 4: v = p[0] | p[1] << 8; rgba[0] = (uint8_t)((v >> 12) * 17); rgba[1] = (uint8_t)(((v >> 8) & 15) * 17); rgba[2] = (uint8_t)(((v >> 4) & 15) * 17); rgba[3] = (uint8_t)((v & 15) * 17); return;
    default: memset(rgba, 0, 4);
    }
}
static void encode_px(uint8_t *p, int fmt, const uint8_t c[4]) {
    uint32_t v;
    switch (fmt) {
    case 0: p[0] = c[3]; p[1] = c[2]; p[2] = c[1]; p[3] = c[0]; return;
    case 1: p[0] = c[2]; p[1] = c[1]; p[2] = c[0]; return;
    case 2: v = (uint32_t)(c[0] >> 3) << 11 | (uint32_t)(c[1] >> 2) << 5 | (c[2] >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); return;
    case 3: v = (uint32_t)(c[0] >> 3) << 11 | (uint32_t)(c[1] >> 3) << 6 | (uint32_t)(c[2] >> 3) << 1 | (c[3] >= 128); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); return;
    case 4: v = (uint32_t)(c[0] >> 4) << 12 | (uint32_t)(c[1] >> 4) << 8 | (uint32_t)(c[2] >> 4) << 4 | (c[3] >> 4); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); return;
    }
}

/* offset of pixel (x, y) inside an 8x8-tiled (Morton) surface of the given width */
static uint32_t morton_offset(uint32_t x, uint32_t y, uint32_t width, uint32_t bpp) {
    static const uint8_t xl[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, yl[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    uint32_t i = xl[x & 7] + yl[y & 7];
    return (i + (x & ~7u) * 8 + (y & ~7u) * width) * bpp;
}

static void memory_fill(uint32_t start, uint32_t value, uint32_t end, uint32_t control) {
    if (!start || end <= start) return;
    int width = (control >> 8) & 3;   /* 0: 16-bit, 1: 24-bit, 2/3: 32-bit */
    if (width != 1) {   /* 64 bytes at a time, then the rest */
        uint8_t pat[64]; const uint32_t unit = width ? 4 : 2, w32 = width ? value : (value & 0xffff) | value << 16;
        for (int i = 0; i < 16; i++) memcpy(pat + 4 * i, &w32, 4);
        uint8_t *p = g_mem + start; uint32_t n = (end - start) / unit * unit;
        for (; n >= 64; n -= 64, p += 64) memcpy(p, pat, 64);
        memcpy(p, pat, n);
    }
    else { for (uint32_t a = start; a + 3 <= end; a += 3) { wr8(a, value); wr8(a + 1, value >> 8); wr8(a + 2, value >> 16); } }
}

static void display_transfer(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = out_dim & 0xffff, oh = out_dim >> 16;
    int ifmt = (flags >> 8) & 7, ofmt = (flags >> 12) & 7, flip = flags & 1, out_tiled = (flags >> 1) & 1, raw = (flags >> 3) & 1;
    int scale = (flags >> 24) & 3, sx = scale ? 2 : 1, sy = scale == 2 ? 2 : 1;
    /* with scaling, the output size register holds the size before it (as Citra reads it): the image written is half as
       wide (and half as high for 2x2). Samus Returns' bloom and light-shaft chains downscale 256x512 -> 32x64 this way;
       taking the register as the real size gave the downscaled textures twice their tile-row stride (vertical bars). */
    ow /= (uint32_t)sx; oh /= (uint32_t)sy;
    /* bit 5: no swizzle conversion, both sides in the input's layout (bit 1 then means both linear, clear both tiled).
       Samus Returns downscales its tiled scene and depth copies tiled to tiled for bloom and depth of field. */
    int same = (flags >> 5) & 1, in_tiled = !out_tiled;
    if (same) out_tiled = in_tiled;
    int ib = bpp_of[ifmt], ob = bpp_of[ofmt];
    if (!ib || !ob || !iw || !ih) { fprintf(stderr, "gsp: DisplayTransfer with unsupported format %d->%d\n", ifmt, ofmt); return; }
    if (raw) { memcpy(g_mem + out, g_mem + in, (size_t)iw * ih * (size_t)ib); return; }
    if (same && in_tiled && scale == 2 && ifmt == 0 && ofmt == 0 && !flip && !(iw & 15) && !(ih & 15) && ow == iw / 2 && oh == ih / 2) {
        /* Samus Returns' bloom and light-shaft chains, every frame: tiled RGBA8 halved in both directions. In the tiled
           (Morton) order the 2x2 input block of an output pixel is 4 pixels in a row; the bytes are averaged as they are
           (truncated, as the generic loop does) */
        for (uint32_t y = 0; y < oh; y++) for (uint32_t x = 0; x < ow; x++) {
            const uint8_t *q = g_mem + in + morton_offset(x * 2, y * 2, iw, 4);
            uint8_t *d = g_mem + out + morton_offset(x, y, ow, 4);
            for (int k = 0; k < 4; k++) d[k] = (uint8_t)(((uint32_t)q[k] + q[4 + k] + q[8 + k] + q[12 + k]) / 4);
        }
        return;
    }
    if (!same && ifmt == 0 && ofmt == 1 && !out_tiled && !flip && !scale && iw == ow && oh <= ih && !(iw & 7) && !(oh & 7)) {
        /* the scan-out copy every frame: tiled RGBA8 -> linear RGB8 (the generic loop below costs ~25 ns per pixel, 10-20% of a
           heavy frame); also the bottom screen's, which takes the first 320 of 400 lines */
        static const uint8_t xl[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, yl[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
        uint32_t o[64]; for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) o[y * 8 + x] = (uint32_t)(xl[x] + yl[y]) * 4;
        for (uint32_t ty = 0; ty < oh / 8; ty++) for (uint32_t tx = 0; tx < iw / 8; tx++) {
            const uint8_t *t = g_mem + in + (ty * 8 * iw + tx * 64) * 4;
            uint8_t *d = g_mem + out + ((ty * 8) * ow + tx * 8) * 3;
            for (int y = 0; y < 8; y++, d += ow * 3) for (int x = 0; x < 8; x++) { const uint8_t *q = t + o[y * 8 + x]; d[x * 3] = q[1]; d[x * 3 + 1] = q[2]; d[x * 3 + 2] = q[3]; }
        }
        return;
    }
    for (uint32_t y = 0; y < oh; y++) for (uint32_t x = 0; x < ow; x++) {
        uint32_t acc[4] = { 0 }, n = 0;
        for (int dy = 0; dy < sy; dy++) for (int dx = 0; dx < sx; dx++) {
            uint32_t ix = x * (uint32_t)sx + (uint32_t)dx, iy = y * (uint32_t)sy + (uint32_t)dy;
            if (ix >= iw || iy >= ih) continue;
            if (flip) iy = ih - 1 - iy;
            uint32_t src = in_tiled ? morton_offset(ix, iy, iw, (uint32_t)ib) : (iy * iw + ix) * (uint32_t)ib;
            uint8_t c[4]; decode_px(g_mem + in + src, ifmt, c);
            for (int k = 0; k < 4; k++) acc[k] += c[k];
            n++;
        }
        if (!n) continue;
        uint8_t c[4]; for (int k = 0; k < 4; k++) c[k] = (uint8_t)(acc[k] / n);
        uint32_t dst = out_tiled ? morton_offset(x, y, ow, (uint32_t)ob) : (y * ow + x) * (uint32_t)ob;
        encode_px(g_mem + out + dst, ofmt, c);
    }
}

static void texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_wg, uint32_t out_wg) {
    uint32_t iw = (in_wg & 0xffff) * 16, ig = (in_wg >> 16) * 16, ow = (out_wg & 0xffff) * 16, og = (out_wg >> 16) * 16;
    if (!iw || !ow) { memcpy(g_mem + out, g_mem + in, size); return; }
    uint32_t done = 0, ip = in, op = out, irem = iw, orem = ow;
    while (done < size) {
        uint32_t n = irem < orem ? irem : orem; if (n > size - done) n = size - done;
        memcpy(g_mem + op, g_mem + ip, n); done += n; ip += n; op += n; irem -= n; orem -= n;
        if (!irem) { ip += ig; irem = iw; }
        if (!orem) { op += og; orem = ow; }
    }
}

/* Command lists are copied when the game queues them. The GPU worker runs a few GX commands behind the game, and the
 * game reuses a list buffer as soon as it has queued the list (the face library builds each Mii mask list at the start
 * of the same buffer): on hardware the GPU has read the list long before. The copy is taken by a hook on the game's GX
 * enqueue, kept for the queue slot the command goes to, and the worker runs the copy of the slot it takes the command
 * from. Samus Returns builds its little framebuffer set-up lists in a scratch buffer the same way, and run late at a higher
 * internal resolution they drew its bottom screen into the wrong target or not at all (a jittery file select): its enqueue
 * (nn::gxlow CmdReqQueueTx::TryEnqueue at 0x1AE170) is hooked through the dispatcher (gsp_hook_enqueue, rt_set_call_hook).
 * By slot, not in order of copying: when the queue is full the enqueue fails and the game calls it again, and a copy per
 * call put the top screen's set-up list in place of the bottom screen's (same scratch address and size) one frame in a few
 * at 60 FPS and most frames at 144 (the file select drawn 80 lines off). The slot is first + count of the queue header
 * when the enqueue starts: taking a command off the queue leaves that sum as it is. PWR_GX_NO_SNAPSHOT=1 runs lists from
 * guest memory instead. */
#define MAX_GSP_QUEUES 4
static struct { uint32_t va, size; uint8_t *data; } snaps[MAX_GSP_QUEUES][15];   /* under G */
static int snap_n;   /* copies held (gsp_hang_report) */
static pthread_cond_t gx_wake, gx_idle; static int gx_pending;   /* the worker's (below) */

void gsp_gx_enqueue_hook(CPU *c);
void gsp_gx_enqueue_hook(CPU *c) {   /* r0 -> pointer to the queue header, r1 = the 0x20-byte command */
    static int off = -1; if (off < 0) off = getenv("PWR_GX_NO_SNAPSHOT") != NULL;
    uint32_t q = rd32(c->r[0]), cmd = c->r[1];
    if (!q) return;
    /* The game never finds the queue full: a full queue fails the enqueue, and Samus Returns has two threads queueing GX
       commands (the main thread and the GSP interrupt thread). While one of them waits to try again, the other one's
       next command goes in first, and a command list ran after the copy that needed it, or not at all (the file select's
       bottom screen 80 lines off or empty; most frames at 144 FPS, where the game runs a frame ahead of the worker and
       keeps the queue near its 15 commands). On a 3DS the GPU empties the queue long before that. So the game waits here
       until the worker has taken a command, as it waits for the GPU anyway (at most ~0.2 s). */
    for (int rounds = 0; rd8(q + 1) >= 15 && rounds < 20; rounds++) {   /* checked again once this thread runs again */
        extern void k_wait_outside_begin(const char *what), k_wait_outside_end(void);
        k_wait_outside_begin("waiting for room in the GX command queue (the GX thread behind)");   /* the game's other threads run meanwhile */
        pthread_mutex_lock(&G);
        for (int tries = 0; rd8(q + 1) >= 15 && tries < 10; tries++) {
            if (!gx_busy) { gx_pending = 1; pthread_cond_signal(&gx_wake); }
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 1000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&gx_idle, &G, &ts);
        }
        pthread_mutex_unlock(&G);
        k_wait_outside_end();
    }
    if (off || rd8(cmd) != 0x01) return;
    uint32_t h = __atomic_load_n(hdr(q), __ATOMIC_SEQ_CST), first = h & 0xff, count = (h >> 8) & 0xff;
    if (count >= 15) return;   /* still full: the enqueue fails and the game calls it again */
    pthread_mutex_lock(&G);
    int t = shmem && shmem->addr && q >= sh() + 0x800u ? (int)((q - sh() - 0x800u) / 0x200u) : -1;
    pthread_mutex_unlock(&G);
    if (t < 0 || t >= MAX_GSP_QUEUES) return;
    uint32_t slot = (first + count) % 15, va = rd32(cmd + 4), size = rd32(cmd + 8);
    uint8_t *d = malloc(size ? size : 1); memcpy(d, g_mem + va, size);
    pthread_mutex_lock(&G);
    if (snaps[t][slot].data) { free(snaps[t][slot].data); snap_n--; }   /* an enqueue that failed, or a command never taken */
    snaps[t][slot].va = va; snaps[t][slot].size = size; snaps[t][slot].data = d; snap_n++;
    pthread_mutex_unlock(&G);
    /* PWR_GX_ENQ_LAG=<n>: hold the game here while more than n commands are queued or running, so it cannot rewrite the vertex
       and texture memory of the lists in flight (Pilotwings' face library builds many small lists back to back); at most
       ~100 ms. Off by default for Samus Returns (-1), whose lists only need the copy. */
    static int enq_lag = -2; if (enq_lag == -2) { const char *e = getenv("PWR_GX_ENQ_LAG"); enq_lag = e ? atoi(e) : -1; }
    /* PWR_GX_ENQ_MAX=<bytes>: only for lists up to that size (default 0x4000; ENQ_LAG default 0, -1 = off) */
    static uint32_t enq_max = 0xfffffffeu; if (enq_max == 0xfffffffeu) { const char *e = getenv("PWR_GX_ENQ_MAX"); enq_max = e ? (uint32_t)strtoul(e, NULL, 0) : 0x4000u; }
    for (int tries = 0; enq_lag >= 0 && size <= enq_max && tries < 400; tries++) {
        pthread_mutex_lock(&G);
        int lag = gx_busy;
        for (int t = 0; shmem && shmem->addr && t < nthreads; t++) lag += rd8(sh() + 0x801u + 0x200u * (uint32_t)t);
        pthread_mutex_unlock(&G);
        if (lag <= enq_lag) break;
        usleep(250);
    }
}

/* Samus Returns (USA): its GX enqueue, recognized by its first instructions (push {r4-r10, lr}; ldr r3, [r0]; cmp r3, #0;
   ...; ldrb r2, [r3, #1]; cmp r2, #15), gets the copy hook; anything else there (another version) is left alone */
void gsp_hook_enqueue(void) {
    static const uint32_t pc = 0x1AE170u;
    if (rd32(pc) != 0xE92D47F0u || rd32(pc + 4) != 0xE5903000u || rd32(pc + 8) != 0xE3530000u ||
        rd32(pc + 0x14) != 0xE5D32001u || rd32(pc + 0x18) != 0xE352000Fu) {
        fprintf(stderr, "gsp: no GX enqueue fast path for this program (it is Samus Returns'): command lists run from guest memory\n");
        return;
    }
    rt_set_call_hook(pc, gsp_gx_enqueue_hook);
}

/* under G: the copy of list (va, size) taken for queue t's slot; NULL if there is none (or it is another list's) */
static uint8_t *take_snapshot(int t, int slot, uint32_t va, uint32_t size) {   /* (NULL: none was made) */
    if (t < 0 || t >= MAX_GSP_QUEUES || slot < 0 || slot >= 15 || !snaps[t][slot].data) return NULL;
    uint8_t *d = snaps[t][slot].data;
    snaps[t][slot].data = NULL; snap_n--;
    if (snaps[t][slot].va != va || snaps[t][slot].size != size) { free(d); return NULL; }
    return d;
}

static pthread_cond_t gx_wake = PTHREAD_COND_INITIALIZER, gx_idle = PTHREAD_COND_INITIALIZER;
static void gx_wake_up(void) { pthread_cond_signal(&gx_wake); }   /* (under G) */
static uint64_t spin_until, spin_ns = 300000;   /* the worker's look-again window after a command (PWR_GX_SPIN_US, 0 = off) */
static int gx_pending;
static pthread_t gx_thread;

/* under G: copy the oldest command of any thread's queue into w and remove it (its queue and slot in qs[2]); 0 when all
   queues are empty */
static int pop_queue(uint32_t w[8], int qs[2]) {
    if (!shmem || !shmem->addr) return 0;
    for (int t = 0; t < nthreads; t++) {
        uint32_t q = sh() + 0x800u + 0x200u * (uint32_t)t, old = __atomic_load_n(hdr(q), __ATOMIC_SEQ_CST), nw;
        do {   /* the game appends while we pop: one compare-and-swap of the header (see push_irq_now) */
            uint32_t first = old & 0xff, count = (old >> 8) & 0xff;
            if (!count) break;
            uint32_t c = q + 0x20u + 0x20u * (first % 15);
            for (int k = 0; k < 8; k++) w[k] = rd32(c + 4u * (uint32_t)k);
            qs[0] = t; qs[1] = (int)(first % 15);
            nw = (old & 0xffff0000u) | (count - 1) << 8 | (first + 1) % 15;
        } while (!__atomic_compare_exchange_n(hdr(q), &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        if ((old >> 8) & 0xff) return 1;
    }
    return 0;
}

/* the next command: the ones taken over (ahead_take) came first. Its snapshot, and whether the game was told */
static uint8_t *popped_snap; static int popped_told;
static int pop_gx(uint32_t w[8], int qs[2]) {
    popped_snap = NULL; popped_told = 0;
    if (ahead_r == ahead_w) return pop_queue(w, qs);
    memcpy(w, ahead[ahead_r % AHEAD_MAX].w, 32); popped_snap = ahead[ahead_r % AHEAD_MAX].snap; popped_told = ahead[ahead_r % AHEAD_MAX].told;
    ahead_r++; qs[0] = qs[1] = -1;
    if (ahead_r == ahead_w) ahead_untold = 0;
    return 1;
}
#ifdef __SWITCH__
/* under G, TriggerCmdReqQueue: the queued commands taken over, the game told of each. 1: all of them */
static int ahead_take(void) {
    static int want = -1; if (want < 0) { const char *e = getenv("PWR_GX_AHEAD"); want = (!e || atoi(e)) && (getenv("PWR_GX_HAZARD") == NULL || hz3_mode()) && video_gl(); }
    if (!want) return 0;
    if (!gx_since_swap && !gx_busy && ahead_r == ahead_w) {   /* a frame's first */
        ahead_on = gxs_now() >= ahead_not_before; ahead_frames[ahead_on]++;
        if (hz3 > 0) hz3_frame();
    }
    if (!ahead_on) return 0;
    if (hz3 > 0) hz3_tell();
    uint32_t w[8]; int qs[2];
    while (ahead_w - ahead_r < AHEAD_MAX && pop_queue(w, qs)) {
        const uint32_t op = w[0] & 0xff; const unsigned i = ahead_w % AHEAD_MAX;
        memcpy(ahead[i].w, w, 32); ahead[i].snap = op == 0x01 ? take_snapshot(qs[0], qs[1], w[1], w[2]) : NULL;
        if (op == 0x00 || op > 0x05) ahead_untold = 1;
        ahead[i].told = !ahead_untold;
        ahead_w++;
        if (ahead_untold) continue;
        if (op == 0x01) push_irq(GSP_IRQ_P3D);
        else if (op == 0x02) { if (w[1]) push_irq(GSP_IRQ_PSC0); if (w[4]) push_irq(GSP_IRQ_PSC1); }
        else if (op == 0x03 || op == 0x04) push_irq(GSP_IRQ_PPF);
    }
    return ahead_w - ahead_r < AHEAD_MAX;
}
/* Federation Force runs its next frame without waiting for a VBlank when it is late (its limiter goes by the time, and the
   VBlank it then waits for has mostly come during the frame): told of its commands ahead, it had the next frame drawn before
   the last one's picture was taken, and every second one was never seen (2026-12-22: 12 FPS shown, 25 drawn). So here, at a
   new frame's first command, it waits until the last one is drawn; its picture is taken then, and the VBlank held back
   meanwhile given, for the frame after to be prepared while this one is drawn. */
static int frame_hold;   /* (under G) the game waits here */
static int top_pending(void) {   /* a finished frame's picture handed over and not taken yet */
    for (int t = 0; shmem && shmem->addr && t < nthreads; t++) if (rd8(sh() + 0x201u + 0x80u * (uint32_t)t)) return 1;
    return 0;
}
static void frame_take(void) { if (vblank_held) { deliver_vblank(); gxs_late++; } else { take_fb_info(0); take_fb_info(1); } }
static void frame_wait(void) {   /* under G, let go meanwhile */
    if (!(ahead_on || hz_on > 0) || !top_pending()) return;
    frame_hold++;
    pthread_mutex_unlock(&G);
    k_wait_outside_begin("waiting for its last frame's drawing");
    pthread_mutex_lock(&G);
    for (int tries = 0; tries < 100 && top_pending(); tries++) {   /* at most ~0.5 s */
        if (!gx_busy && ahead_r == ahead_w) { frame_take(); break; }
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 5000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&gx_idle, &G, &ts);
    }
    frame_hold--;
    pthread_mutex_unlock(&G);
    k_wait_outside_end();
    pthread_mutex_lock(&G);
}
/* A frame's first command comes a frame's time after the last one's at the earliest. The game waits for a VBlank between two,
   but one that takes nearly its whole time has had its VBlank meanwhile, and only its own limit (14.7 ms) was left: once
   Federation Force's menus took 14 ms, it made 67 frames a second for a display that shows 60 (2026-12-22). One up to half a
   frame late is made up for by the next. PWR_FRAME_PACE=0: not held */
static void frame_pace(void) {   /* under G, let go meanwhile */
    static int on = -1; if (on < 0) { const char *e = getenv("PWR_FRAME_PACE"); on = !e || atoi(e); }
    if (!on || !ahead_on || !pace_due) return;   /* (the worker may have the frame's first command already: the rest waits) */
    pace_due = 0;
    extern int main_frame_rate(void); extern int rf_nx_vsync(double *period, double *vblank);
    static double next; double period = 1.0 / 60, vblank;
    if (!rf_nx_vsync(&period, &vblank) || period < 1.0 / 70 || period > 1.0 / 50) period = 1.0 / 60;
    if (main_frame_rate() < 60) period *= 2;
    double now = gxs_now() * 1e-9;
    if (next > now + 0.0001 && next <= now + period) {
        GXT("pace: held %.1f ms\n", (next - now) * 1e3);
        const uint64_t ns = (uint64_t)((next - now) * 1e9);
        pthread_mutex_unlock(&G);
        k_wait_outside_begin("a frame's time since its last frame");
        const struct timespec nap = { 0, (long)ns }; nanosleep(&nap, NULL);
        k_wait_outside_end();
        pthread_mutex_lock(&G);
        now = gxs_now() * 1e-9;
    }
    next = (now - next > period / 2 || next > now + period ? now : next) + period;
}
/* fs.c, before a read into the game's memory (without the kernel's lock) */
void gsp_game_reads(uint32_t size) {
    pthread_mutex_lock(&G);
    static uint64_t from; static unsigned long long sum; const uint64_t now = gxs_now();
    ahead_reads++; ahead_read_bytes += size;
    if (now - from > 500000000ull) { from = now; sum = 0; }
    sum += size;
    if (sum >= 256u << 10) ahead_not_before = now + 500000000ull;   /* (a load, not the music's next piece) */
    for (int tries = 0; ahead_on && size >= 4096 && (gx_busy || ahead_r != ahead_w) && tries < 60; tries++) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 1000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&gx_idle, &G, &ts);
    }
    pthread_mutex_unlock(&G);
}
#endif

/* one GX command, without G (the caller set gx_busy): the worker's, or the game thread's own (gx_inline) */
unsigned g_gsp_gx_cmds;
/* PWR_FRAME_LOG=<seconds after the first command>[,<frames>] (a test): every GX command and draw of those frames, a line each ("fl:") */
int gsp_frame_log(void) {
    static int from = -2, many = 1; static unsigned first; static time_t t0;
    if (from == -2) { const char *e = getenv("PWR_FRAME_LOG"); from = e ? atoi(e) : -1; const char *c = e ? strchr(e, ',') : NULL; if (c) many = atoi(c + 1); }
    if (from < 0) return 0;
    if (!t0) t0 = time(NULL);
    if (!first && time(NULL) - t0 >= from) first = g_gsp_top_swaps + 1;
    return first && g_gsp_top_swaps - first < (unsigned)many;
}
/* a TextureCopy whose gaps the next command queued fills (ow bytes written, og left, each time): the bytes the two cover */
static uint32_t copy_pair(const uint32_t *w, uint32_t ow, uint32_t og) {
    uint32_t n[8] = { 0 };
    if (!ow || !og || w[3] % ow) return 0;
    pthread_mutex_lock(&G);
    if (ahead_r != ahead_w) memcpy(n, ahead[ahead_r % AHEAD_MAX].w, 32);
    pthread_mutex_unlock(&G);
    const uint32_t rows = w[3] / ow, all = rows * (ow + og);
    if ((n[0] & 0xff) != 0x04 || n[2] != w[2] + ow || (n[5] & 0xffff) * 16 != og || (n[5] >> 16) * 16 != ow || n[3] != rows * og) return 0;
    const uint32_t iw = (n[4] & 0xffff) * 16, ig = (n[4] >> 16) * 16, span = iw ? n[3] + n[3] / iw * ig : n[3];
    return n[1] < w[2] + all && w[2] < n[1] + span ? 0 : all;   /* (not when it reads there) */
}
/* a TextureCopy without gaps to just past where it read, and the ones queued after it each a piece further down: a picture
   moved up in memory, its last piece first. The pieces, this one too, and where the lowest reads (pica_gl.c pica_gl_shift) */
static int copy_run(const uint32_t *w, uint32_t *lo) {
    if (!w[3] || w[2] != w[1] + w[3] || w[4] >> 16 || w[5] >> 16) return 0;
    int n = 1; uint32_t at = w[1];
    pthread_mutex_lock(&G);
    for (unsigned i = ahead_r; i != ahead_w; i++, n++) {
        const uint32_t *x = ahead[i % AHEAD_MAX].w;
        if ((x[0] & 0xff) != 0x04 || x[1] != at - w[3] || x[2] != at || x[3] != w[3] || x[4] >> 16 || x[5] >> 16) break;
        at = x[1];
    }
    pthread_mutex_unlock(&G);
    *lo = at;
    return n;
}
/* Federation Force's right eye, whose draws are left out (pica.c): nor are the copies of its picture, which has nothing in
   it, made: the glow's steps down from it and the copy to its framebuffer, which nobody sees (2 ms of a frame of a
   Switch's GX thread, 2026-12-22). What reads those steps' memory then finds the left eye's, the same picture. A copy
   of anything else goes on (the left eye's last step kept for its next frame comes in between).
   The Switch's; elsewhere PWR_RIGHT_COPIES=0. PWR_RIGHT_COPIES=1: made, as before */
int pica_right_eye_left_out(void);
static int right_copy_out(const uint32_t *w) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("PWR_RIGHT_COPIES");
#ifdef __SWITCH__
        on = !e || !atoi(e);
#else
        on = e && !atoi(e);
#endif
    }
    static struct { uint32_t from, to; } r[8]; static int n; static uint32_t scene;
    const uint32_t cmd = w[0] & 0xff;
    if (!on || (cmd != 0x03 && cmd != 0x04)) return 0;
    const int whole = cmd == 0x03 && w[3] == (400u << 16 | 240u);
    if (!pica_right_eye_left_out()) { if (whole) scene = w[1]; n = 0; return 0; }   /* (the left eye's to its framebuffer: from where) */
    if (whole && w[1] == scene) { void pica_overlay_transfer(uint32_t in, uint32_t in_dim); pica_overlay_transfer(w[1], w[3]); n = 0; return 1; }   /* (the frame's order goes on) */
    int out = scene && w[1] >= scene && w[1] < scene + 240u * 400u * 4u;
    for (int i = 0; i < n && !out; i++) out = (w[1] >= r[i].from && w[1] < r[i].to) || (cmd == 0x04 && w[2] >= r[i].from && w[2] < r[i].to);   /* (or into one: the columns beside it) */
    if (!out) return 0;
    uint32_t to;
    if (cmd == 0x03) to = w[2] + (w[4] & 0xffff) * (w[4] >> 16) * 4;
    else { const uint32_t ow = (w[5] & 0xffff) * 16, og = (w[5] >> 16) * 16; to = w[2] + (ow ? (w[3] + ow - 1) / ow * (ow + og) : w[3]); }
    if (cmd == 0x04 && !n) pica_vk_covered(w[2], to, 1);   /* (what the scene's copy, with the columns beside it, would have been written over: nothing needs it) */
    if (n < 8) { r[n].from = w[2]; r[n].to = to; n++; }
    return 1;
}
static void gx_exec(const uint32_t *w, uint8_t *snap, int irqs[2]) {
    g_gsp_gx_cmds++;
    uint32_t wc[8];
    if ((w[0] & 0xff) == 0x03 || (w[0] & 0xff) == 0x04) {   /* a copy: from the left eye's picture where the right's is not drawn (one_eye.c) */
        const int transfer = (w[0] & 0xff) == 0x03; int nothing;
        const uint32_t from = one_eye_source(w[1], w[2], transfer ? w[3] & 0xffff : 0, transfer ? w[3] >> 16 : 0, &nothing);
        if (nothing) { irqs[0] = GSP_IRQ_PPF; irqs[1] = -1; return; }
        if (from != w[1]) { memcpy(wc, w, sizeof wc); wc[1] = from; w = wc; }
    }
    if (right_copy_out(w)) { if (gsp_frame_log()) fprintf(stderr, "fl: %u gx%02x %08x %08x left out (the right eye's)\n", g_gsp_top_swaps, w[0] & 0xff, w[1], w[2]); irqs[0] = GSP_IRQ_PPF; irqs[1] = -1; return; }
    if (gsp_frame_log()) fprintf(stderr, "fl: %u gx%02x %08x %08x %08x %08x %08x %08x %08x\n", g_gsp_top_swaps, w[0] & 0xff, w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    GXT("start %02x %08x %x\n", w[0] & 0xff, w[1], w[2]);
    k_ev(0x10, w[0] & 0xff, w[2]);
    int irq = -1, irq2 = -1;
    switch (w[0] & 0xff) {
    case 0x00: pica_vk_sync_range(w[1], w[1] + w[3]); pica_vk_sync_range(w[2], w[2] + w[3]); memcpy(g_mem + w[2], g_mem + w[1], w[3]); rt_mem_written(w[2], w[2] + w[3]); pica_vk_scanout_invalidate(w[2], w[2] + w[3]); irq = GSP_IRQ_DMA; break;   /* RequestDma */
    case 0x01: {                                                                                  /* ProcessCommandList */
        static int ll = -1; if (ll < 0) ll = getenv("PWR_PICA_LISTLOG") != NULL;
        uint64_t h0 = 0, h1 = 0;   /* PWR_PICA_LISTLOG: did the game write into the list while it ran? */
        for (uint32_t i = 0; ll && i + 4 <= w[2]; i += 4) h0 = h0 * 1000003u + rd32(w[1] + i);
        k_ev(0x12, w[1], w[2] | (snap ? 0x80000000u : 0));
        { void pica_run_buf_timed(const uint8_t *buf, uint32_t va, uint32_t size); pica_run_buf_timed(snap ? snap : g_mem + w[1], w[1], w[2]); }
        if (!snap || !hz3_mode()) gsp_hazard_note(w[1], w[2], "a command list");   /* (its copy: drawn from that) */
        irq = GSP_IRQ_P3D;
        for (uint32_t i = 0; ll && i + 4 <= w[2]; i += 4) h1 = h1 * 1000003u + rd32(w[1] + i);
        if (ll) { uint32_t d = 0; for (int t = 0; t < nthreads; t++) d += rd8(sh() + 0x801u + 0x200u * (uint32_t)t);
                  fprintf(stderr, "gsp: ran list va %08x size %x%s, %u commands still queued%s\n", w[1], w[2], snap ? " (copy)" : "", d, h0 != h1 ? ", guest copy changed while running" : ""); }
        { static int once; if (ll && !once) { once = 1; fprintf(stderr, "gsp: shared memory at %08x, %d queues\n", sh(), nthreads); } }
        free(snap);
        break;
    }
    case 0x02:                                                                                    /* MemoryFill */
        if (w[1]) pica_vk_discard_range(w[1], w[3]);   /* render targets' bytes on their way there: overwritten anyway */
        if (w[4]) pica_vk_discard_range(w[4], w[6]);
        memory_fill(w[1], w[2], w[3], w[7] & 0xffff); memory_fill(w[4], w[5], w[6], w[7] >> 16);
        if (w[1]) rt_mem_written(w[1], w[3]);   /* (before pica_vk_filled notes the targets' new bytes) */
        if (w[4]) rt_mem_written(w[4], w[6]);
        static const uint8_t bytes[4] = { 2, 3, 4, 4 };   /* (a fill's value: 16, 24 or 32 bits) */
        if (w[1]) { pica_vk_filled(w[1], w[3], w[2], bytes[(w[7] >> 8) & 3]); pica_vk_scanout_invalidate(w[1], w[3]); }
        if (w[4]) { pica_vk_filled(w[4], w[6], w[5], bytes[(w[7] >> 24) & 3]); pica_vk_scanout_invalidate(w[4], w[6]); }
        if (w[1]) irq = GSP_IRQ_PSC0;
        if (w[4]) irq2 = GSP_IRQ_PSC1;
        break;
    case 0x03: {
        uint32_t in_end = w[1] + (w[3] & 0xffff) * (w[3] >> 16) * 4, out_end = w[2] + (w[4] & 0xffff) * (w[4] >> 16) * 4;
        { void pica_overlay_transfer(uint32_t in, uint32_t in_dim); pica_overlay_transfer(w[1], w[3]); }   /* pica.c: a menu on the top screen */
        pica_vk_gx_reads(w[1], in_end);
        {   /* a copy of drawn memory: what it writes is the GPU's too (pica.c: the texture dump leaves it out) */
            const uint32_t fi = (w[5] >> 8) & 7, fo = (w[5] >> 12) & 7;
            const uint32_t ib = fi == 0 ? 4u : fi == 1 ? 3u : 2u, ob = fo == 0 ? 4u : fo == 1 ? 3u : 2u;
            if (pica_gpu_wrote_recently(w[1], w[1] + (w[3] & 0xffff) * (w[3] >> 16) * ib))
                pica_gpu_wrote(w[2], w[2] + (w[4] & 0xffff) * (w[4] >> 16) * ob);
        }
        if (pica_vk_transfer_gpu(w[1], w[2], w[3], w[4], w[5])) { irq = GSP_IRQ_PPF; break; }   /* the bloom chain, on the GPU */
        /* the scan-out copy at the internal resolution, from the target's image: then the guest bytes are not needed (video.c
           shows that image), and the GPU need not have finished the target */
        int gpu_scan = pica_vk_display_transfer(w[1], w[2], w[3], w[4], w[5]);
        /* (the bottom screen's pixels for Samus Returns' compositor are read back from its scan-out copy: video.c) */
        if (!gpu_scan) {
            if (gsp_frame_log()) fprintf(stderr, "fl: %u   transfer by the CPU\n", g_gsp_top_swaps);
            pica_vk_sync_range(w[1], in_end); pica_vk_sync_range(w[2], out_end);
            display_transfer(w[1], w[2], w[3], w[4], w[5]);
            rt_mem_written(w[2], out_end);
        }
        irq = GSP_IRQ_PPF;
        break;
    }
    case 0x04:
        {   /* the pieces of a picture moved in memory: all done at the first */
            static int left; static uint32_t next, lo;
            if (left > 0 && w[1] == next) { left--; next -= w[3]; }
            else { left = copy_run(w, &lo); left = left > 1 && pica_vk_shift(lo, w[1] + w[3], w[3]) ? left - 1 : -1; next = w[1] - w[3]; }
            if (left >= 0) {
                pica_vk_scanout_invalidate(w[2], w[2] + w[3]);
                if (pica_gpu_wrote_recently(w[1], w[1] + w[3])) pica_gpu_wrote(w[2], w[2] + w[3]);
                irq = GSP_IRQ_PPF; break;
            }
            left = 0;
        }
        if (getenv("PWR_GX_COPYLOG")) {   /* each distinct TextureCopy once: addresses, size, line width/gap, flags */
            static uint32_t seen[32][2]; static int ns; int known = 0;
            for (int i = 0; i < ns; i++) known |= seen[i][0] == w[1] && seen[i][1] == w[2];
            if (!known && ns < 32) { seen[ns][0] = w[1]; seen[ns][1] = w[2]; ns++;
                fprintf(stderr, "gx: TextureCopy %08x -> %08x size %x in %08x out %08x flags %08x\n", w[1], w[2], w[3], w[4], w[5], w[6]); }
        }
        {   /* a whole 240x400 RGBA8 target copied: the top screen's picture (pica_sw.c pica_top_ui_scale) */
            extern uint32_t g_gx_screen_copy; extern unsigned g_gx_screen_copies;   /* (pica.c: the map waits for it) */
            if (w[3] == 240u * 400u * 4u) { g_gx_screen_copy = w[2]; g_gx_screen_copies++; }
        }
        uint64_t tc0 = gxs_now();   /* (PWR_GX_STATS: where a TextureCopy's time goes) */
        if (pica_vk_texture_copy_fill(w[1], w[2], w[3], w[4], w[5])) {   /* one word into a GPU-only copy: done there (pica_vk.c) */
            pica_vk_scanout_invalidate(w[2], w[2] + w[3]);
            gxc_ns[0] += gxs_now() - tc0; gxc_n[0]++;
            irq = GSP_IRQ_PPF; break;
        }
        uint64_t tc1 = gxs_now(); gxc_ns[1] += tc1 - tc0;
        {   /* the bytes written, gaps included: GPU-only textures wholly there need no bytes any more (this copy replaces
               them); anything else on its way there lands first (below) unless the GPU does the copy (pica_vk.c
               copy_overtakes: those downloads keep the bytes it writes when they land; 2026-12-15) */
            uint32_t ow = (w[5] & 0xffff) * 16, og = (w[5] >> 16) * 16, ospan = ow ? w[3] + (w[3] / ow + 1) * og : w[3];
            pica_vk_alias_discard(w[2], w[2] + ospan);
            const uint32_t exact = ow ? w[3] + (w[3] - 1) / ow * og : w[3], pair = w[3] ? copy_pair(w, ow, og) : 0;   /* (to its last byte) */
            if (pair) pica_vk_covered(w[2], w[2] + pair, 0);
            if (!pica_vk_copy_overtakes()) pica_vk_sync_range(w[2], w[2] + exact);
            /* a copy of drawn memory: what it writes is the GPU's too (pica.c: the texture dump leaves it out) */
            uint32_t iw = (w[4] & 0xffff) * 16, ig = (w[4] >> 16) * 16, ispan = iw ? w[3] + (w[3] / iw + 1) * ig : w[3];
            if (pica_gpu_wrote_recently(w[1], w[1] + ispan)) pica_gpu_wrote(w[2], w[2] + ospan);
        }
        pica_vk_gx_reads(w[1], w[1] + w[3]); pica_vk_scanout_invalidate(w[2], w[2] + w[3]);
        uint64_t tc2 = gxs_now(); gxc_ns[2] += tc2 - tc1;
        /* a render target's whole tile rows: the copy at the internal resolution stands for it (its guest bytes are made
           when needed); otherwise the CPU copies the guest bytes */
        int tc_gpu = pica_vk_texture_copy(w[1], w[2], w[3], w[4], w[5]);
        uint64_t tc3 = gxs_now(); gxc_ns[3] += tc3 - tc2; gxc_n[1] += tc_gpu != 0;
        if (!tc_gpu) {
            uint32_t iw = (w[4] & 0xffff) * 16, ig = (w[4] >> 16) * 16, ispan = iw ? w[3] + (w[3] / iw + 1) * ig : w[3];
            uint32_t ow = (w[5] & 0xffff) * 16, og = (w[5] >> 16) * 16, ospan = ow ? w[3] + (w[3] / ow + 1) * og : w[3];
            if (pica_vk_copy_overtakes()) pica_vk_sync_range(w[2], w[2] + ospan);
            pica_vk_sync_range(w[1], w[1] + ispan);
            texture_copy(w[1], w[2], w[3], w[4], w[5]);
            rt_mem_written(w[2], w[2] + ospan);
            const uint64_t tcd = gxs_now() - tc3; gxc_ns[4] += tcd; gxc_n[2]++;
            {   /* PWR_GX_STATS: the CPU's copies by addresses, with why the GPU's way was not taken (printed with the 2 s stats) */
                extern const char *tt_why;
                int k = 0; while (k < 6 && gxcpu[k].n && (gxcpu[k].in != w[1] || gxcpu[k].out != w[2] || gxcpu[k].size != w[3])) k++;
                if (k < 6) { gxcpu[k].in = w[1]; gxcpu[k].out = w[2]; gxcpu[k].size = w[3]; gxcpu[k].n++; gxcpu[k].ns += tcd; gxcpu[k].why = tt_why && *tt_why ? tt_why : "not a copy the GPU's ways take"; }
            }
        }
        irq = GSP_IRQ_PPF; break;
    case 0x05:                                                                                    /* FlushCacheRegions */
        for (int i = 1; i < 7; i += 2) if (w[i] && w[i + 1]) rt_mem_written(w[i], w[i] + w[i + 1]);   /* the game's writes there reach the GPU */
        break;
    default: fprintf(stderr, "gsp: unknown GX command %02x\n", w[0] & 0xff);
    }
    {   /* PWR_GXDUMP=<game frame>: VRAM after every GX command of that frame, to gxdump_<n>_<command>.bin (6 MiB each) */
        static int dump_frame = -2; if (dump_frame == -2) dump_frame = getenv("PWR_GXDUMP") ? atoi(getenv("PWR_GXDUMP")) : -1;
        if (dump_frame >= 0 && (int)g_gsp_top_swaps == dump_frame) {
            static int seq; char fn[64]; snprintf(fn, sizeof fn, "gxdump_%03d_%02x.bin", seq++, w[0] & 0xff);
            FILE *f = fopen(fn, "wb"); if (f) { fwrite(g_mem + 0x1F000000, 1, 0x600000, f); fclose(f); }
            fprintf(stderr, "gxdump: %s %02x %08x %08x %08x %08x\n", fn, w[0] & 0xff, w[1], w[2], w[3], w[4]);
        }
    }
    k_trace("gsp: GX %02x %08x %08x %08x %08x", w[0] & 0xff, w[1], w[2], w[3], w[4]);
    { static int gt = -1; if (gt < 0) gt = getenv("PWR_GX_TRACE") != NULL;
      if (gt && (w[0] & 0xff) != 1) fprintf(stderr, "gx: %02x %08x %08x %08x %08x %08x %08x %08x\n", w[0] & 0xff, w[1], w[2], w[3], w[4], w[5], w[6], w[7]); }
    GXT("end %02x\n", w[0] & 0xff);
    k_ev(0x11, w[0] & 0xff, 0);
    irqs[0] = irq; irqs[1] = irq2;
}

/* under G, after a command: its time, its interrupts (held back while TriggerCmdReqQueue waits), a VBlank held back */
unsigned long long g_gx_busy_ns;   /* every GX command's time, on the worker or run inline (main.c's 2 s load line) */
static void gx_done(const uint32_t *w, uint64_t t0, const int irqs[2]) {
    gx_since_swap++;
    { unsigned c = w[0] & 7; const uint64_t d = gxs_now() - t0; gxs_ns[c] += d; gxs_n[c]++; g_gx_busy_ns += d; }
    if (irqs[0] >= 0) push_irq(irqs[0]);
    if (irqs[1] >= 0) push_irq(irqs[1]);
    /* a VBlank held back while the worker lagged arrives as soon as it has caught up, not a whole tick later: above
       60 FPS a tick is under 7 ms, and the game's few commands per frame often span one */
#ifdef __SWITCH__
    if (frame_hold && ahead_r == ahead_w && top_pending()) { frame_take(); vblank_early = 0; pthread_cond_broadcast(&gx_idle); }   /* (before the next frame's commands: frame_wait) */
    if (!gx_queued()) { gx_last_draws = 0; if (vblank_early) { vblank_early = 0; take_fb_info(0); take_fb_info(1); } }   /* (the picture of a frame whose VBlank came early) */
#endif
    if (vblank_held) {
        const int lag = gx_queued();
        if (lag <= (ahead_on ? 0 : 1)) { GXT("vblank (held, delivered)\n"); deliver_vblank(); gxs_late++; }
    }
}

static int gx_started;   /* (under G) */
/* the program ends: the GX worker stops after the command it runs, before the graphics contexts go (it drew on without them,
   and the Switch showed its error screen: a data abort inside Mesa, 2026-12-22) */
static atomic_int gx_stop, gx_stopped;
void gsp_gx_stop(void) {
    pthread_mutex_lock(&G); const int runs = gx_started; pthread_mutex_unlock(&G);
    if (!runs) return;
    atomic_store(&gx_stop, 1);
    pthread_mutex_lock(&G); pthread_cond_broadcast(&gx_wake); pthread_mutex_unlock(&G);
    for (int i = 0; i < 300 && !atomic_load(&gx_stopped); i++) { struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL); }
    if (!atomic_load(&gx_stopped)) fprintf(stderr, "gsp: the GX worker did not stop in 1.5 s\n");
}
static void *gx_worker(void *arg) {
#ifdef __SWITCH__
    { extern void rf_nx_sample_me(const char *name); rf_nx_sample_me("gx"); }
#endif
    (void)arg;
    k_game_thread();
    { const char *e = getenv("PWR_GX_SPIN_US"); if (e) spin_ns = (uint64_t)atoi(e) * 1000u; }
    pthread_mutex_lock(&G);
    for (;;) {
        uint32_t w[8]; int qs[2];
        for (;;) {   /* gx_busy: TriggerCmdReqQueue runs commands itself (gx_inline) */
            gx_pending = 0;
            if (atomic_load(&gx_stop)) { pthread_mutex_unlock(&G); atomic_store(&gx_stopped, 1); for (;;) { struct timespec ts = { 1, 0 }; nanosleep(&ts, NULL); } }
            if (!gx_busy && pop_gx(w, qs)) break;
            /* the game queues its next command within ~0.1 ms of the last one's interrupt, and a thread woken from a wait can take
               0.15-0.35 ms to run when the PC is lightly loaded (60 FPS): look again for a while before sleeping */
            if (spin_until) {
                uint64_t n = gxs_now();
                if (n < spin_until) { pthread_mutex_unlock(&G); sched_yield(); pthread_mutex_lock(&G); continue; }
                spin_until = 0;
            }
            if (pica_vk_owed_asked()) {   /* (OpenGL's read-backs put off, which the VBlank asked for: without G, then look again) */
                pthread_mutex_unlock(&G); pica_vk_issue_owed(); pthread_mutex_lock(&G);
                continue;
            }
            pthread_cond_wait(&gx_wake, &G);
        }
        gx_busy = 1;
        uint64_t gxs_t0 = gxs_now();
        if (gxl_trig) { gxl_ts += gxs_t0 - gxl_trig; gxl_tsn++; gxl_trig = 0; }
        uint8_t *snap = popped_snap ? popped_snap : (w[0] & 0xff) == 0x01 ? take_snapshot(qs[0], qs[1], w[1], w[2]) : NULL;
        const int told = popped_told;
        if (last_draws(w)) { gx_last_draws = 1; if (vblank_held) vblank_give_early(); }
        pthread_mutex_unlock(&G);
        stage_set(STAGE_GX, (w[0] & 0xff) == 0x01 ? "running a PICA command list" : "running a GX command (copy, fill, transfer)");
        int irqs[2]; gx_exec(w, snap, irqs);
        if (told) irqs[0] = irqs[1] = -1;
        stage_set(STAGE_GX, NULL);
        pthread_mutex_lock(&G);
        gx_busy = 0; pthread_cond_broadcast(&gx_idle);
        gx_done(w, gxs_t0, irqs);
        gxl_end = gxs_now();
        spin_until = k_power_saving() ? 0 : gxl_end + spin_ns;   /* power-saving waits: straight to sleep (kernel.c) */
    }
    return NULL;
}

/* under G, gx_busy clear: TriggerCmdReqQueue with only small commands queued, which the game waits for (PWR_GX_SYNC_MAX),
   runs them itself, in order, instead of waking the worker and waiting to be woken in turn: most of the game's ~30 GX
   commands a frame are small and run one at a time (each waits for the one before), and with the PC lightly loaded
   (60 FPS) the two wake-ups took 0.15-0.35 ms each, more than the commands. Not with 4 processor threads or fewer: there the commands take
   most of a frame, which the game can use meanwhile (a Cortex-A57 at 1.6 GHz: 3DNewLand 26 -> 30 FPS, A Link Between
   Screens 33 -> 42). PWR_GX_NO_INLINE=1: the worker. */
int k_cpu_threads(void);
static void gx_inline(void) {
    gx_busy = 1;
    uint32_t w[8];
    int qs[2];
    while (pop_gx(w, qs)) {
        uint64_t t0 = gxs_now();
        uint8_t *snap = popped_snap ? popped_snap : (w[0] & 0xff) == 0x01 ? take_snapshot(qs[0], qs[1], w[1], w[2]) : NULL;
        const int told = popped_told;
        pthread_mutex_unlock(&G);
        int irqs[2]; gx_exec(w, snap, irqs);
        if (told) irqs[0] = irqs[1] = -1;
        pthread_mutex_lock(&G);
        gx_done(w, t0, irqs);
    }
    gx_busy = 0; pthread_cond_broadcast(&gx_idle);
    if (gx_pending) pthread_cond_signal(&gx_wake);   /* a command another thread queued meanwhile: the worker's */
    gxl_end = gxs_now();
}

void gsp_handle(KThread *t, uint32_t *cmd, KObject *s) {
    (void)t; (void)s;
    uint32_t id = cmd[0] >> 16;
    pthread_mutex_lock(&G);
    switch (id) {
    case 0x01: case 0x02: {   /* WriteHWRegs(offset, size, data) / WriteHWRegsWithMask(offset, size, data, mask) */
        uint32_t off = cmd[1], size = cmd[2], data = cmd[4], mask = id == 2 ? cmd[6] : 0;
        if (!hwregs) hwregs = calloc(HWREG_SIZE / 4, 4);
        for (uint32_t i = 0; i + 4 <= size && off + i < HWREG_SIZE; i += 4) {
            uint32_t v = rd32(data + i), m = mask ? rd32(mask + i) : 0xffffffffu, *r = &hwregs[(off + i) / 4];
            *r = (*r & ~m) | (v & m);
        }
        if ((off >= 0x400400 && off < 0x400600)) screen_from_regs = 1;
        k_trace("gsp: WriteHWRegs%s %06x size=%x first=%08x", id == 2 ? "WithMask" : "", off, size, size >= 4 ? rd32(data) : 0);
        cmd[0] = HDR(id, 1, 0); cmd[1] = RES_OK; break;
    }
    case 0x18: {   /* ImportDisplayCaptureInfo: for each screen its left and right pictures' addresses, format and stride, as the
                      game last gave them. A game saves both screens' pictures with it before it opens a library applet; an
                      answer with nothing but the result had Super Mario 3D Land copy from address 1, all over the 4 GiB:
                      zeros on a PC, a crash on the Switch (3DNewLand's #50) */
        cmd[0] = HDR(0x18, 9, 0); cmd[1] = RES_OK;
        for (int scr = 0; scr < 2; scr++) {
            uint32_t *o = &cmd[2 + 4 * scr];
            o[0] = o[1] = screens[scr].addr; o[2] = screens[scr].format; o[3] = screens[scr].stride;
            if (screens[scr].right) o[1] = screens[scr].right;
            for (int q = 0; shmem && shmem->addr && q < nthreads; q++) {
                const uint32_t b = sh() + 0x200u + 0x80u * (uint32_t)q + (scr ? 0x40u : 0u), e = b + 4 + 0x1Cu * (rd8(b) & 1);
                if (!rd32(e + 4)) continue;
                o[0] = rd32(e + 4); o[1] = rd32(e + 8); o[2] = rd32(e + 16); o[3] = rd32(e + 12); break;
            }
        }
        k_trace("gsp: ImportDisplayCaptureInfo top %08x %08x %x %u, bottom %08x %08x %x %u", cmd[2], cmd[3], cmd[4], cmd[5], cmd[6], cmd[7], cmd[8], cmd[9]);
        break;
    }
    case 0x04: case 0x08: case 0x09: case 0x0B: case 0x10: case 0x16: case 0x17:
    case 0x19: case 0x1A: case 0x1E: case 0x1F:
        /* WriteHWRegs, WriteHWRegsWithMask, ReadHWRegs (zeros), Flush/InvalidateDataCache, SetLcdForceBlack,
           SetAxiConfigQoSMode, AcquireRight, ReleaseRight, ImportDisplayCaptureInfo, Save/RestoreVramSysArea, ... */
        if (id == 0x08) rt_mem_written(cmd[1], cmd[1] + cmd[2]);   /* FlushDataCache: the game's writes there reach the GPU */
        if (id == 0x08) { static int ll = -1; if (ll < 0) ll = getenv("PWR_PICA_LISTLOG") != NULL;
                          if (ll) fprintf(stderr, "gsp: FlushDataCache %08x size %x\n", cmd[1], cmd[2]); }
        if (id == 0x04) {   /* ReadHWRegs(offset, size) -> static buffer */
            uint32_t off = cmd[1], size = cmd[2], buf = cmd[0x41];
            for (uint32_t i = 0; buf && i + 4 <= size; i += 4) wr32(buf + i, hw(off + i));
        }
        cmd[0] = HDR(id, 1, 0); cmd[1] = RES_OK; break;
    case 0x05: { /* SetBufferSwap(screen, FrameBufferInfo) */
        int scr = cmd[1] & 1;
        screens[scr].addr = cmd[3]; screens[scr].stride = cmd[5]; screens[scr].format = cmd[6] & 7; screens[scr].valid = 1;
        screens[scr].right = scr ? 0 : right_eye(cmd[4], cmd[6]);
        if (!scr) one_eye_shown(cmd[3], cmd[4]);
        cmd[0] = HDR(5, 1, 0); cmd[1] = RES_OK; break;
    }
    case 0x0C: /* TriggerCmdReqQueue */
        if (!gx_thread) { gx_started = 1; pthread_create(&gx_thread, NULL, gx_worker, NULL); }
        {   /* PWR_PICA_LISTLOG=1: command lists as they are queued (pica.c logs them as they run) */
            static int ll = -1; if (ll < 0) ll = getenv("PWR_PICA_LISTLOG") != NULL;
            for (int q = 0; ll && shmem && shmem->addr && q < nthreads; q++) {
                uint32_t b = sh() + 0x800u + 0x200u * (uint32_t)q, n = rd8(b + 1);
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t c = b + 0x20u + 0x20u * ((rd8(b) + i) % 15);
                    if ((rd32(c) & 0xff) == 1) fprintf(stderr, "gsp: queued list va %08x size %x (queue %d, slot %u/%u, thread %d)\n",
                                                        rd32(c + 4), rd32(c + 8), q, i, n, k_current_index());
                }
            }
        }
        GXT("trigger by k%d\n", k_current_index());
        { uint64_t n = gxs_now(); if (gxl_end) { gxl_et += n - gxl_end; gxl_etn++; gxl_end = 0; } if (!gx_busy) gxl_trig = n; }
#ifdef __SWITCH__
        frame_wait(); frame_pace();
        if (hz_closed && !gx_busy) { hz_closed = 0; hazard_check(); }
        if (ahead_take()) { gx_pending = 1; pthread_cond_signal(&gx_wake); cmd[0] = HDR(0xC, 1, 0); cmd[1] = RES_OK; break; }
#endif
        {   /* PWR_GX_SYNC_MAX=<bytes>: the 3DS GPU finishes a small command list before the CPU gets far, and the game then reuses
               the vertex and texture memory (the face library builds a Mii face from many tiny lists in one work buffer). Our GPU
               thread runs behind, so wait here until it has finished when every queued list is that small. Big scene lists keep
               overlapping with the game's own work. Completion interrupts are held until this call returns. */
            static uint32_t sync_max = 0xffffffffu; if (sync_max == 0xffffffffu) { const char *e = getenv("PWR_GX_SYNC_MAX"); sync_max = e ? (uint32_t)strtoul(e, NULL, 0) : 0x4000u; }
            uint32_t big = 0, nq = 0;
            for (int q = 0; sync_max && shmem && shmem->addr && q < nthreads; q++) {
                uint32_t b = sh() + 0x800u + 0x200u * (uint32_t)q, n = rd8(b + 1);
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t c = b + 0x20u + 0x20u * ((rd8(b) + i) % 15); nq++;
                    if ((rd32(c) & 0xff) == 1 && rd32(c + 8) > big) big = rd32(c + 8);
                }
            }
            /* (not with OpenGL: its renderer's context is the GX worker's alone, pica_gl.c) */
            static int inl = -1; if (inl < 0) inl = getenv("PWR_GX_NO_INLINE") == NULL && !video_gl() && k_cpu_threads() > 4;
            int here = inl && sync_max && nq && big <= sync_max && !gx_busy;
            if (!here) { gx_pending = 1; pthread_cond_signal(&gx_wake); }
            else gxl_trig = 0;
            if (sync_max && nq && big <= sync_max) {
                irq_hold++;   /* (a count: another thread may come in meanwhile, below) */
                /* The caller waits here, not the game: its other threads run meanwhile, as the 3DS's GPU works beside its
                   processor. Federation Force queues its next GX command from its interrupt thread (priority 26) as each
                   one finishes, 12-15 ms of them a frame; run with the run token held, its sound thread missed the DSP's
                   frames for 20-70 ms at a time and the music dropped out every second (2026-11-23). G is let go before
                   the token is taken back (a thread holding the token may be waiting for G). */
                pthread_mutex_unlock(&G);
                k_wait_outside_begin("running its GPU commands (TriggerCmdReqQueue)");
                pthread_mutex_lock(&G);
                if (here && gx_busy) { here = 0; gx_pending = 1; pthread_cond_signal(&gx_wake); }   /* another thread's run meanwhile */
                if (here) gx_inline();
                for (int tries = 0; !here && tries < 400; tries++) {   /* at most ~2 s */
                    const int lag = (gx_busy || gx_pending) + gx_queued();
                    if (!lag) break;
                    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 5000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                    pthread_cond_timedwait(&gx_idle, &G, &ts);
                }
                if (--irq_hold <= 0) {
                    irq_hold = 0;
                    for (int i = 0; i < nheld; i++) push_irq_now(held[i]);
                    nheld = 0;
                }
                pthread_mutex_unlock(&G);
                k_wait_outside_end();
                pthread_mutex_lock(&G);
            }
        }
        cmd[0] = HDR(0xC, 1, 0); cmd[1] = RES_OK; break;
    case 0x13: { /* RegisterInterruptRelayQueue(flags, event) -> 0x2A07 (first init), thread index, shared memory */
        int first = !shmem;
        if (!shmem) { shmem = k_alloc(KO_SHMEM); shmem->size = 0x1000; }
        int ti = nthreads < MAX_GSP_THREADS ? nthreads++ : MAX_GSP_THREADS - 1;
        events[ti] = k_obj(cmd[3]); event_handles[ti] = cmd[3];
        k_trace("gsp: RegisterInterruptRelayQueue flags=%x event=%x (%s) -> thread %d", cmd[1], cmd[3], events[ti] ? "ok" : "BAD HANDLE", ti);
        cmd[0] = HDR(0x13, 2, 2); cmd[1] = first ? 0x2A07u : RES_OK; cmd[2] = (uint32_t)ti; cmd[3] = 0x04000000; cmd[4] = k_new_handle(shmem);
        shmem->refs++;
        break;
    }
    case 0x14: cmd[0] = HDR(0x14, 1, 0); cmd[1] = RES_OK; break;   /* UnregisterInterruptRelayQueue */
    default:
        fprintf(stderr, "svc: unhandled gsp::Gpu command %08x (replying success)\n", cmd[0]);
        cmd[0] = HDR(id, 1, 0); cmd[1] = RES_OK;
    }
    pthread_mutex_unlock(&G);
}

void gsp_hang_report(void) {
    for (int t = 0; t < nthreads; t++)
        fprintf(stderr, "hang:  gsp thread %d: its event %p registered as handle %x, which is now %p\n", t, (void *)events[t], event_handles[t], (void *)k_obj(event_handles[t]));
    fprintf(stderr, "hang: gsp gx_busy %d gx_pending %d irq_hold %d nheld %d snapshots %d\n", gx_busy, gx_pending, irq_hold, nheld, snap_n);
    for (int t = 0; shmem && shmem->addr && t < nthreads; t++)
        fprintf(stderr, "hang:  gsp thread %d: interrupt queue header %08x, GX queue header %08x, event %s\n", t,
                rd32(sh() + 0x40u * (uint32_t)t), rd32(sh() + 0x800u + 0x200u * (uint32_t)t), events[t] ? (events[t]->signaled ? "signaled" : "clear") : "none");
    extern void dsp_hang_report(void); dsp_hang_report();
}

/* ---- save states (state.h) ---- */
/* the worker idle and nothing queued (the game's threads are frozen: nothing new comes); G stays held until gsp_release,
   also when it returns -1 (timed out) */
int gsp_quiesce(int timeout_ms) {
    pthread_mutex_lock(&G);
    for (int i = 0; i < timeout_ms; i++) {
        const int lag = (gx_busy || gx_pending) + gx_queued();
        if (!lag && !irq_hold && pica_vk_owed()) {   /* the worker reads out what it put off first */
            pica_vk_ask_owed(); pthread_cond_signal(&gx_wake);
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 1000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&gx_idle, &G, &ts);
            continue;
        }
        if (!lag && !irq_hold) { pica_vk_sync_all(); return 0; }   /* render targets' bytes all in guest memory */
        if (!gx_busy && lag) { gx_pending = 1; pthread_cond_signal(&gx_wake); }
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 1000000; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&gx_idle, &G, &ts);
    }
    return -1;   /* G held all the same */
}
void gsp_release(void) { pthread_mutex_unlock(&G); }

void gsp_state_save(SBuf *b) {   /* under G (gsp_quiesce) */
    sb_u32(b, ks_id(shmem)); sb_u32(b, (uint32_t)nthreads);
    for (int i = 0; i < MAX_GSP_THREADS; i++) sb_u32(b, ks_id(events[i]));
    SB(b, screens); sb_u32(b, (uint32_t)screen_from_regs); sb_u32(b, g_gsp_top_swaps); sb_u32(b, (uint32_t)vblank_held);
    uint32_t nz = 0;   /* the GPU registers written through WriteHWRegs: the few that are set */
    for (uint32_t i = 0; hwregs && i < HWREG_SIZE / 4; i++) nz += hwregs[i] != 0;
    sb_u32(b, nz);
    for (uint32_t i = 0; hwregs && i < HWREG_SIZE / 4; i++) if (hwregs[i]) { sb_u32(b, i); sb_u32(b, hwregs[i]); }
}

void gsp_state_load(SRd *r) {    /* under G (gsp_quiesce) */
    shmem = ks_obj(sr_u32(r)); nthreads = (int)sr_u32(r); if (nthreads > MAX_GSP_THREADS) nthreads = MAX_GSP_THREADS;
    for (int i = 0; i < MAX_GSP_THREADS; i++) events[i] = ks_obj(sr_u32(r));
    SR(r, screens); screen_from_regs = (int)sr_u32(r); (void)sr_u32(r); vblank_held = (int)sr_u32(r);   /* the frame count goes on (a host counter) */
    if (!hwregs) hwregs = calloc(HWREG_SIZE / 4, 4);
    memset(hwregs, 0, HWREG_SIZE);
    uint32_t nz = sr_u32(r);
    for (uint32_t k = 0; k < nz && !r->bad; k++) { uint32_t i = sr_u32(r), v = sr_u32(r); if (i < HWREG_SIZE / 4) hwregs[i] = v; }
    for (int t = 0; t < MAX_GSP_QUEUES; t++) for (int s = 0; s < 15; s++) { free(snaps[t][s].data); snaps[t][s].data = NULL; }
    snap_n = 0; irq_hold = 0; nheld = 0; gx_pending = 0; spin_until = 0;
    ahead_on = 0; ahead_not_before = gxs_now() + 1000000000ull;
}
