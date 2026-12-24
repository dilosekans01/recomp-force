/* The Switch's side of the program (nx.h). */
#include "nx.h"
#include "android.h"
#include "log.h"
#include <math.h>
#include <switch.h>
#include <EGL/egl.h>
#include <SDL.h>
#include <elf.h>
#include <errno.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdarg.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>
#include <arpa/inet.h>
#include "dlfcn.h"

/* This .nro's image: from its code's first page to the end of the code and data mappings after it (asked of the kernel:
   the linker script's __start__ is an absolute symbol, 0 in a position-independent program) */
static uintptr_t g_image_lo, g_image_hi;
static void image_range(void) {
    if (g_image_lo) return;
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&image_range))) return;
    g_image_lo = (uintptr_t)mi.addr;
    uintptr_t at = (uintptr_t)(mi.addr + mi.size);
    while (R_SUCCEEDED(svcQueryMemory(&mi, &pi, at)) && (mi.type & 0xff) != MemType_Unmapped && mi.size) at = (uintptr_t)(mi.addr + mi.size);
    g_image_hi = at;
}

/* Threads as other systems run them. Horizon gives a core to the highest priority thread ready for it and, among threads
   of the same priority, to each in turn only when the one running waits or yields; only priority 59 is rotated by the
   kernel, every 10 ms. The runtime's threads (the game's ~19, the GX worker, the log's writer, the watchdog) were
   written for systems that share a core among busy threads, so a thread waiting in a loop for another on its core held
   it forever (the main thread and the log's writer on core 0: the log stopped, as if every thread had). So each runs at
   59, the main thread too (rf_nx_start), may run on any of the program's cores, and starts on the next in turn (core 0
   last: the main thread's). The linker sends pthread_create here (--wrap=pthread_create). */
#define NX_THREAD_PRIO 59
#define NX_MIN_STACK (1u << 20)
typedef struct { void *(*fn)(void *); void *arg; s32 prio; s32 core; } NxStart;
static u64 g_core_mask, g_core_granted;
static unsigned g_next_core = 1;
static void core_mask_init(void) {
    if (g_core_mask) return;
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) g_core_mask = mask & 0x7;   /* (core 3: the system's) */
    g_core_granted = mask;
    if (!g_core_mask) g_core_mask = 1;
}
/* ---- the start ---- */

static char g_nro[768];    /* this .nro's path, for the next start */
static char g_root[768];   /* the folder holding it (and user/) */

/* The default folder when the loader names no .nro (an emulator's start) */
#define NX_DEFAULT_ROOT "sdmc:/switch/recomp-force"
#define NX_NRO_NAME "recomp-force.nro"

static int g_nxlink = -1;
static pthread_mutex_t g_net_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_net;   /* the sockets are open */
int rf_nx_network(void) {
    pthread_mutex_lock(&g_net_lock);
    if (!g_net) {
        const Result r = socketInitializeDefault();
        if (R_SUCCEEDED(r)) g_net = 1;
        else fprintf(stderr, "native: the network's sockets could not be opened (0x%x)\n", r);
    }
    const int on = g_net;
    pthread_mutex_unlock(&g_net_lock);
    return on;
}
int rf_nx_broadcast(uint32_t *address) {
    if (R_FAILED(nifmInitialize(NifmServiceType_User))) return 0;
    u32 ip = 0, mask = 0, gateway, dns1, dns2;
    const Result r = nifmGetCurrentIpConfigInfo(&ip, &mask, &gateway, &dns1, &dns2);   /* (network byte order) */
    nifmExit();
    if (R_FAILED(r) || !ip || !mask) return 0;
    *address = ip | ~mask;
    return 1;
}

void rf_nx_start(int *argc, char ***argv) {
    if (__nxlink_host.s_addr && rf_nx_network()) g_nxlink = nxlinkStdio();
    romfsInit();   /* the .nro's own files: sysdata/ (the open-source system archives, sysdata.c) */
    core_mask_init();   /* the main thread as the others (__wrap_pthread_create): priority 59, any core, core 0 first */
    svcSetThreadPriority(CUR_THREAD_HANDLE, NX_THREAD_PRIO);
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 0, (u32)g_core_mask);
    const char *a0 = *argc > 0 && (*argv)[0] ? (*argv)[0] : "";
    if (!strncmp(a0, "sdmc:/", 6) && strlen(a0) < sizeof g_nro) {
        snprintf(g_nro, sizeof g_nro, "%s", a0);
        snprintf(g_root, sizeof g_root, "%s", a0);
        char *slash = strrchr(g_root, '/');
        if (slash && slash > g_root + 5) *slash = 0;
    } else {
        snprintf(g_root, sizeof g_root, "%s", NX_DEFAULT_ROOT);
        snprintf(g_nro, sizeof g_nro, "%s/%s", NX_DEFAULT_ROOT, NX_NRO_NAME);
    }
    mkdir(g_root, 0777);
    if (chdir(g_root)) fprintf(stderr, "native: could not enter %s\n", g_root);
    if (*argc < 1) {   /* a loader that gives not even the program's name (an emulator) */
        static char *only[2]; only[0] = g_nro; only[1] = NULL; *argc = 1; *argv = only;
    }
    /* user/switch-args.txt: a start's arguments, when the loader gave none (an emulator, a test) */
    if (*argc <= 1) {
        FILE *f = fopen("user/switch-args.txt", "r");
        if (f) {
            static char *args[64]; static char lines[64][1024]; int n = 0;
            args[n++] = g_nro;
            while (n < 63 && fgets(lines[n], sizeof lines[n], f)) {
                lines[n][strcspn(lines[n], "\r\n")] = 0;
                if (lines[n][0] && lines[n][0] != '#') { args[n] = lines[n]; n++; }
            }
            fclose(f);
            remove("user/switch-args.txt");
            args[n] = NULL;
            *argc = n; *argv = args;
        }
    }
}

const char *rf_android_root(void) { return g_root[0] ? g_root : NX_DEFAULT_ROOT; }
const char *rf_android_phone_root(void) { return rf_android_root(); }
const char *rf_android_root_missing(void) { return ""; }
int rf_android_sd_root(char *out, size_t n) { (void)out; (void)n; return 0; }
int rf_android_set_root(const char *path) { (void)path; return -1; }
const char *rf_android_module(const char *path) { return path; }

/* OpenGL's lock (switch/include/rf_gl_lock.h) */
static RMutex g_gl_lock;
/* PWR_NX_LOCKS=1 (a test): how long each place holds it, every 10 s in the log (locks: <ms> <times> <longest ms> <where>) */
static int g_lock_prof = -1;
static __thread int g_lock_depth; static __thread uint64_t g_lock_t0; static __thread uintptr_t g_lock_site;
static struct { uintptr_t site; uint64_t ticks, longest; uint32_t n; } g_lock_sites[256]; static uint64_t g_lock_told;
static void lock_note(uintptr_t site, uint64_t dt) {   /* (under the lock) */
    uint32_t h = (uint32_t)(site >> 2) % 256;
    for (int i = 0; i < 256; i++, h = (h + 1) % 256) if (!g_lock_sites[h].site || g_lock_sites[h].site == site) {
        g_lock_sites[h].site = site; g_lock_sites[h].ticks += dt; g_lock_sites[h].n++; if (dt > g_lock_sites[h].longest) g_lock_sites[h].longest = dt; break; }
    const uint64_t now = armGetSystemTick();
    if (!g_lock_told) g_lock_told = now;
    if (armTicksToNs(now - g_lock_told) < 10000000000ull) return;
    g_lock_told = now;
    fprintf(stderr, "locks: ---- the last 10 s\n");
    for (int i = 0; i < 256; i++) if (g_lock_sites[i].site && armTicksToNs(g_lock_sites[i].ticks) >= 20000000ull) {
        char at[96]; rf_nx_where(g_lock_sites[i].site, at, sizeof at);
        fprintf(stderr, "locks: %.1f %u %.2f %s\n", armTicksToNs(g_lock_sites[i].ticks) / 1e6, g_lock_sites[i].n, armTicksToNs(g_lock_sites[i].longest) / 1e6, at);
    }
    memset(g_lock_sites, 0, sizeof g_lock_sites);
}
int rf_gl_lock(void) {
    rmutexLock(&g_gl_lock);
    if (g_lock_prof < 0) g_lock_prof = getenv("PWR_NX_LOCKS") != NULL;
    if (g_lock_prof && !g_lock_depth++) { g_lock_t0 = armGetSystemTick(); g_lock_site = (uintptr_t)__builtin_return_address(0); }
    return 1;
}
int rf_gl_lock_mine(void) { return mutexIsLockedByCurrentThread(&g_gl_lock.lock); }   /* (pica_gl.c: the start's wait for the compiles) */
void rf_gl_unlock(const int *held) {
    (void)held;
    if (g_lock_prof > 0 && !--g_lock_depth) lock_note(g_lock_site, armGetSystemTick() - g_lock_t0);
    rmutexUnlock(&g_gl_lock);
}

/* The wait for the display to give a picture back (in eglSwapBuffers, once the finished one is handed over) goes without
   OpenGL's lock: held, the GX thread's draws stood still for it, 2.8 s of every 10 (2026-12-22). (--wrap) */
/* PWR_GX_TIMELINE=1: each picture handed to the display, when the GPU finished it, the wait for a free one */
void gsp_mark(const char *what);
static struct { NvMultiFence f; u64 t; } g_pic[16]; static unsigned g_pic_w, g_pic_r; static int g_pic_on = -1;
static void pic_thread(void *arg) {
    (void)arg;
    for (;;) {
        while (__atomic_load_n(&g_pic_w, __ATOMIC_ACQUIRE) == g_pic_r) svcSleepThread(300000);
        const unsigned i = g_pic_r % 16; NvMultiFence f = g_pic[i].f; const u64 t = g_pic[i].t;
        nvMultiFenceWait(&f, 200000);
        char s[80]; snprintf(s, sizeof s, "picture %u finished by the GPU %.1f ms after", g_pic_r, armTicksToNs(armGetSystemTick() - t) / 1e6); gsp_mark(s);
        g_pic_r++;
    }
}
Result __real_nwindowQueueBuffer(NWindow *nw, s32 slot, const NvMultiFence *fence);
Result __wrap_nwindowQueueBuffer(NWindow *nw, s32 slot, const NvMultiFence *fence) {
    if (g_pic_on < 0) { static Thread th; g_pic_on = getenv("PWR_GX_TIMELINE") != NULL; if (g_pic_on && R_SUCCEEDED(threadCreate(&th, pic_thread, NULL, NULL, 0x4000, 0x20, 0))) threadStart(&th); }
    if (g_pic_on && fence) {
        g_pic[g_pic_w % 16].f = *fence; g_pic[g_pic_w % 16].t = armGetSystemTick();
        char s[80]; snprintf(s, sizeof s, "picture %u to the display: buffer %d, interval %u", g_pic_w, (int)slot, nw->swap_interval); gsp_mark(s);
        __atomic_add_fetch(&g_pic_w, 1, __ATOMIC_RELEASE);
    }
    return __real_nwindowQueueBuffer(nw, slot, fence);
}
/* PWR_NX_SCREEN=<s>: the console's own picture of its screen that long after the first frame, as user/screen.jpg (tests:
   what the display shows, not what was drawn for it) */
static void screen_thread(void *arg) {
    svcSleepThread((s64)atoi(arg) * 1000000000ll);
    static u8 jpg[0x80000]; u64 n = 0;
    Result r = capsscInitialize();
    if (R_SUCCEEDED(r)) { r = capsscCaptureJpegScreenShot(&n, jpg, sizeof jpg, ViLayerStack_Screenshot, 1000000000ll); capsscExit(); }
    FILE *f = R_SUCCEEDED(r) ? fopen("user/screen.jpg", "wb") : NULL;
    if (f) { fwrite(jpg, 1, (size_t)n, f); fclose(f); }
    fprintf(stderr, "native: the screen's picture: %u bytes, result %#x\n", (unsigned)n, r);
}
/* The picture's size, on the main thread before each frame. SDL's window is 1920x1080 wherever the console is, and its size
   cannot change while it has buffers: in the hand, whose screen is 1280x720, only its lower left 1280x720 is drawn and the
   display told to show that part (OpenGL's rows go up, the window's down). All of it was drawn before, 2.25 times the
   pixels, for the display to shrink (2026-12-22). PWR_NX_HAND_1080=1: as before */
void rf_nx_picture_size(int *w, int *h) {
    static int shot; if (!shot++ && getenv("PWR_NX_SCREEN")) {
        static Thread th; if (R_SUCCEEDED(threadCreate(&th, screen_thread, getenv("PWR_NX_SCREEN"), NULL, 0x8000, 0x3b, 0))) threadStart(&th);
    }
    static int off = -1, was = -1; if (off < 0) off = getenv("PWR_NX_HAND_1080") != NULL;
    const int hand = !off && *w == 1920 && *h == 1080 && appletGetOperationMode() == AppletOperationMode_Handheld;
    if (hand != was) {
        const Result r = hand ? nwindowSetCrop(nwindowGetDefault(), 0, *h - 720, 1280, *h) : nwindowSetCrop(nwindowGetDefault(), 0, 0, 0, 0);
        fprintf(stderr, "video: the picture: %dx%d (%s)%s\n", hand && R_SUCCEEDED(r) ? 1280 : *w, hand && R_SUCCEEDED(r) ? 720 : *h, hand ? "in the hand" : "the whole window", R_FAILED(r) ? ": the display refused another part" : "");
        if (R_FAILED(r)) { off = 1; was = 0; return; }
        was = hand;
    }
    if (hand) { *w = 1280; *h = 720; }
}
Result __real_nwindowDequeueBuffer(NWindow *nw, s32 *slot, NvMultiFence *fence);
Result __wrap_nwindowDequeueBuffer(NWindow *nw, s32 *slot, NvMultiFence *fence) {
    u32 held = mutexIsLockedByCurrentThread(&g_gl_lock.lock) ? g_gl_lock.counter : 0;
    for (u32 i = 0; i < held; i++) rmutexUnlock(&g_gl_lock);
    const u64 t0 = armGetSystemTick();
    const Result r = __real_nwindowDequeueBuffer(nw, slot, fence);
    if (g_pic_on > 0) { char s[80]; snprintf(s, sizeof s, "a free buffer (%d) after %.1f ms", (int)*slot, armTicksToNs(armGetSystemTick() - t0) / 1e6); gsp_mark(s); }
    for (u32 i = 0; i < held; i++) rmutexLock(&g_gl_lock);
    if (g_lock_prof > 0 && held) g_lock_t0 = armGetSystemTick();
    return r;
}

/* the driver hands its commands to the GPU: every vertex they draw is in place first (pica_sw.c aq_shade). (--wrap) */
void pica_shade_drain(void);
Result __real_nvGpuChannelKickoff(NvGpuChannel *c);
Result __wrap_nvGpuChannelKickoff(NvGpuChannel *c) { pica_shade_drain(); return __real_nvGpuChannelKickoff(c); }

/* The display's refreshes (the system's vsync event), for main.c's VBlank ticks: on this program's own 60 Hz clock the ticks
   slid along the refreshes, and at 60 FPS the presenter soon stood waiting for a picture's turn on the screen, the game's
   next VBlank a whole refresh late (2026-12-22). */
static struct { double phase, period, at; } g_vsync; static Mutex g_vsync_lock;
static ViDisplay g_vi_display; static int g_vi_open;   /* the window's display: the system opens it once for a program (--wrap) */
Result __real_viOpenDisplay(const char *name, ViDisplay *display);
Result __wrap_viOpenDisplay(const char *name, ViDisplay *display) {
    const Result r = __real_viOpenDisplay(name, display);
    if (R_SUCCEEDED(r)) { g_vi_display = *display; g_vi_open = 1; }
    return r;
}
static double mono_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec * 1e-9; }
static void vsync_thread(void *arg) {
    (void)arg;
    Event ev; const Result r = g_vi_open ? viGetDisplayVsyncEvent(&g_vi_display, &ev) : 1;
    if (R_FAILED(r)) { fprintf(stderr, "video: the display's refreshes are not told (%x): the VBlank ticks on the program's clock\n", r); return; }
    double t0 = 0, phase = 0, period = 1.0 / 60; int n = 0;
    for (;;) {
        if (R_FAILED(eventWait(&ev, 100000000ull))) { n = 0; continue; }
        const double t = mono_s();
        if (!n || fabs(t - phase - period) > period * 0.3) {   /* the first, or one missed (asleep, the TV plugged in): anew */
            const double k = n ? floor((t - phase) / period + 0.5) : 0;
            if (n && k >= 2 && k <= 4 && fabs(t - phase - k * period) < period * 0.2) { phase += k * period; n += (int)k; continue; }
            n = 1; t0 = phase = t; continue;
        }
        phase += period + (t - phase - period) * 0.1; n++;
        if (g_pic_on > 0) gsp_mark("refresh");
        if (n >= 60) period = (phase - t0) / (n - 1);
        if (n > 100000) { n = 60; t0 = phase - 59 * period; }
        if (n >= 60) { mutexLock(&g_vsync_lock); g_vsync.phase = phase; g_vsync.period = period; g_vsync.at = t; mutexUnlock(&g_vsync_lock); }
    }
}
int rf_nx_vsync(double *period, double *vblank) {
    static Thread th; static int started;
    if (!started) { started = 1; if (R_SUCCEEDED(threadCreate(&th, vsync_thread, NULL, NULL, 0x8000, 0x1C, 2))) threadStart(&th); }
    mutexLock(&g_vsync_lock);
    const int ok = g_vsync.at > 0 && mono_s() - g_vsync.at < 0.2;
    if (ok) { *period = g_vsync.period; *vblank = g_vsync.phase; }
    mutexUnlock(&g_vsync_lock);
    return ok;
}

/* OpenGL contexts that share their textures, buffers, programs and fences. devkitPro's EGL for Mesa 20.1 takes
   eglCreateContext's share_context and then makes every context alone (switch_create_context gives Mesa's state tracker
   no context to share with), so the GX worker's picture did not exist in the presenter's context: a black screen. Mesa's
   own function below it does share: between rf_nx_gl_share(1) and (0), it is given the last context made. */
static uint64_t g_gl_last, g_gl_share;
void rf_nx_gl_share(int on) { g_gl_share = on ? g_gl_last : 0; }
uint64_t __real_st_create_context(uint64_t api, uint64_t pipe, uint64_t visual, uint64_t share, uint64_t options, uint64_t no_error);
uint64_t __wrap_st_create_context(uint64_t api, uint64_t pipe, uint64_t visual, uint64_t share, uint64_t options, uint64_t no_error) {
    return g_gl_last = __real_st_create_context(api, pipe, visual, share ? share : g_gl_share, options, no_error);
}

/* std::filesystem's copies give the copy the first file's permissions; the SD card has none, and the C library's "not
   implemented" made each copy fail (the saves' backups and imports). Nothing to do, then. (--wrap=fchmod, chmod) */
int __wrap_fchmod(int fd, mode_t mode) { (void)fd; (void)mode; return 0; }
int __wrap_chmod(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }

/* rename over a file that is there, as the rest of the program takes it (the game's saves, the settings: written beside
   the old file, then put in its place): Horizon refuses it, and every save after the first failed. The old file is kept
   under another name until the new one is in its place, and put back when that fails. (--wrap=rename: std::filesystem's
   comes here too) */
int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to) {
    if (!__real_rename(from, to)) return 0;
    const int why = errno;
    struct stat a, b; char old[1100];
    if (!strcmp(from, to) || stat(from, &a) || stat(to, &b) || !S_ISREG(a.st_mode) || !S_ISREG(b.st_mode) ||
        snprintf(old, sizeof old, "%s.old~", to) >= (int)sizeof old) { errno = why; return -1; }
    remove(old);
    if (__real_rename(to, old)) { errno = why; return -1; }
    if (__real_rename(from, to)) { const int e = errno; __real_rename(old, to); errno = e; return -1; }
    remove(old);
    return 0;
}

/* The launcher's Play: the game's arguments, kept until the launcher has closed (main.c then runs the game) */
static char **g_play_argv; static int g_play_argc;
void rf_nx_play(int argc, const char *const *argv) {
    char **a = calloc((size_t)argc + 1, sizeof *a);
    if (!a) return;
    for (int i = 0; i < argc; i++) a[i] = strdup(argv[i]);
    g_play_argv = a; g_play_argc = argc;
}
int rf_nx_play_args(int *argc, char ***argv) {
    if (!g_play_argv) return 0;
    *argc = g_play_argc; *argv = g_play_argv; g_play_argv = NULL;
    return 1;
}

/* The next start: the homebrew loader runs this .nro again once this one has ended, with these arguments (one string,
   each argument in double quotes, as the loader splits them). Without a loader that can (an emulator), the program
   just ends. */
void rf_android_relaunch(int argc, const char *const *argv) {
    static char line[8192];
    size_t at = (size_t)snprintf(line, sizeof line, "\"%s\"", g_nro);
    for (int i = 0; i < argc && at < sizeof line; i++) at += (size_t)snprintf(line + at, sizeof line - at, " \"%s\"", argv[i]);
    SDL_Quit();   /* the window, its EGL display and SDL's threads: the loader runs the next start in this process */
    fflush(NULL);
    if (envHasNextLoad()) {
        const Result r = envSetNextLoad(g_nro, line);
        if (R_FAILED(r)) fprintf(stderr, "native: the next start could not be set (0x%x)\n", r);
    } else {
        fprintf(stderr, "native: this loader cannot start the program again (an emulator?): %s\n", line);
    }
    fflush(NULL);
    rf_nx_clocks_restore();
    exit(0);
}

void rf_android_open_url(const char *url) { fprintf(stderr, "launcher: no browser on the Switch (%s)\n", url); }
int rf_android_http(const char *method, const char *url, const char *headers, const char *body_path, const char *out_path) {
    (void)method; (void)url; (void)headers; (void)body_path; (void)out_path;
    return -1;
}
void rf_android_perf_thread(void) {}
void rf_android_perf_guest(int begin) { (void)begin; }
void rf_android_perf_frame(int which, int64_t target_ns, int64_t work_ns) { (void)which; (void)target_ns; (void)work_ns; }

/* pthread_detach: libnx has none (newlib's then returns ENOSYS, and std::thread::detach throws: the program ended at
   the first detached thread, 3DNewLand's font scan). A detached thread is kept in a list that a thread of its own looks
   at every 250 ms, closing those that have ended (their stack freed), as pthread_join does (libnx's
   __syscall_thread_join: a struct __pthread_t is its Thread and the start routine's result, from __libnx_alloc). */
#define NX_DETACHED_MAX 256
static Thread *g_detached[NX_DETACHED_MAX];
static int g_detached_n;
static Mutex g_detached_lock;
static Thread g_reaper;
extern void __libnx_free(void *p);
static void reaper(void *arg) {
    (void)arg;
    for (;;) {
        svcSleepThread(250000000LL);
        mutexLock(&g_detached_lock);
        for (int i = 0; i < g_detached_n; ) {
            if (R_SUCCEEDED(waitSingleHandle(g_detached[i]->handle, 0))) {   /* (it has ended) */
                threadClose(g_detached[i]);
                __libnx_free(g_detached[i]);
                g_detached[i] = g_detached[--g_detached_n];
            } else i++;
        }
        mutexUnlock(&g_detached_lock);
    }
}
struct __pthread_t;
int __syscall_thread_detach(struct __pthread_t *t) {
    static int started;
    mutexLock(&g_detached_lock);
    if (!started && R_SUCCEEDED(threadCreate(&g_reaper, reaper, NULL, NULL, 0x4000, 0x2C, -2))) started = R_SUCCEEDED(threadStart(&g_reaper));
    const int ok = g_detached_n < NX_DETACHED_MAX;
    if (ok) g_detached[g_detached_n++] = (Thread *)t;   /* (else it stays: its memory not freed) */
    mutexUnlock(&g_detached_lock);
    return 0;
}

/* ---- clocks ---- */
/* The system gives a homebrew program its lowest rates: the processor 1020 MHz, and in the hand the GPU 307 and the memory
   1331. The game needs more:
   - processor: 1785, the rate the system uses itself while games load;
   - docked: the system's own GPU and memory rates (768 and 1600);
   - in the hand on the battery: the GPU at 614 on the newer chip and 460 on the first one, the most sys-clk (the clock tool)
     allows there "to protect the battery from excessive strain"; while charging 768, as it does. The memory at 1600.
   Until 2026-12-22 the GPU ran at 768 on the battery too, and everything was set once: docking, undocking and waking up set
   the system's own rates again, and the game stayed slow. A thread looks every two seconds now. A rate already higher (a
   clock tool's) is left alone. RF_NX_CPU_MHZ, _GPU_MHZ and _MEM_MHZ (env.txt, tests) fix a rate. */

typedef struct { const char *name; PcvModuleId id; PcvModule old_id; const char *env; u32 was, set; int refused; } NxClock;
static NxClock g_clock[3] = {
    { "processor", PcvModuleId_CpuBus, PcvModule_CpuBus, "RF_NX_CPU_MHZ", 0, 0, 0 },
    { "GPU", PcvModuleId_GPU, PcvModule_GPU, "RF_NX_GPU_MHZ", 0, 0, 0 },
    { "memory", PcvModuleId_EMC, PcvModule_EMC, "RF_NX_MEM_MHZ", 0, 0, 0 },
};
static Mutex g_clock_lock;
static int g_clocks_set, g_new_chip, g_have_psm;

static int clock_get(const NxClock *c, u32 *hz) {
    if (hosversionAtLeast(8, 0, 0)) {
        ClkrstSession s;
        if (R_FAILED(clkrstOpenSession(&s, c->id, 3))) return -1;
        const Result r = clkrstGetClockRate(&s, hz);
        clkrstCloseSession(&s);
        return R_SUCCEEDED(r) ? 0 : -1;
    }
    return R_SUCCEEDED(pcvGetClockRate(c->old_id, hz)) ? 0 : -1;
}
static int clock_set(const NxClock *c, u32 hz) {
    if (hosversionAtLeast(8, 0, 0)) {
        ClkrstSession s;
        if (R_FAILED(clkrstOpenSession(&s, c->id, 3))) return -1;
        const Result r = clkrstSetClockRate(&s, hz);
        clkrstCloseSession(&s);
        return R_SUCCEEDED(r) ? 0 : -1;
    }
    return R_SUCCEEDED(pcvSetClockRate(c->old_id, hz)) ? 0 : -1;
}
/* 0: docked, 1: in the hand and charging, 2: in the hand on the battery */
static int power_state(void) {
    if (appletGetOperationMode() == AppletOperationMode_Console) return 0;
    PsmChargerType charger = PsmChargerType_Unconnected;
    return g_have_psm && R_SUCCEEDED(psmGetChargerType(&charger)) && charger != PsmChargerType_Unconnected ? 1 : 2;
}
static u32 clock_wanted(int i, int power) {   /* 0: the system's own */
    const char *e = getenv(g_clock[i].env); const int mhz = e ? atoi(e) : 0;
    if (i == 1) {
        if (mhz > 0) return (u32)((mhz * 10 + 384) / 768) * 76800000u;   /* (the GPU's clock has steps of 76.8 MHz) */
        return power == 0 ? 0 : power == 1 ? 768000000u : g_new_chip ? 614400000u : 460800000u;
    }
    if (mhz > 0) return (u32)mhz * 1000000u;
    return i == 0 ? 1785000000u : power == 0 ? 0 : 1600000000u;
}
/* (with the lock) `first`: at the start, which says every rate */
static void clocks_apply(int first) {
    static int was_power = -1, told;
    static const char *const where[3] = { "docked", "in the hand, charging", "in the hand, on the battery" };
    const int power = power_state();
    char line[256]; int n = 0, changed = 0;
    for (int i = 0; i < 3; i++) {
        NxClock *c = &g_clock[i]; u32 now = 0;
        if (clock_get(c, &now)) continue;
        const u32 want = clock_wanted(i, power), before = now;
        if (want && now != c->set) c->was = now;          /* (the system, or a clock tool, set its own since) */
        if (!want) { c->set = 0; c->was = 0; }
        else if ((now < want || (now == c->set && now != want)) && !c->refused) {
            if (clock_set(c, want)) c->refused = 1;
            clock_get(c, &now);
            c->set = now; changed |= now != before;
        }
        n += snprintf(line + n, sizeof line - (size_t)n, "%s%s %u MHz", n ? ", " : "", c->name, now / 1000000);
        if (now != before || c->refused) n += snprintf(line + n, sizeof line - (size_t)n, " (was %u%s)", before / 1000000, c->refused ? ", not allowed" : "");
    }
    if (n && (first || ((changed || power != was_power) && told++ < 40))) fprintf(stderr, "native: clocks: %s; %s\n", line, where[power]);
    was_power = power;
}
static void *clocks_watch(void *arg) {
    (void)arg;
    for (;;) {
        svcSleepThread(2000000000LL);
        mutexLock(&g_clock_lock);
        const int on = g_clocks_set;
        if (on) clocks_apply(0);
        mutexUnlock(&g_clock_lock);
        if (!on) return NULL;
    }
}

void rf_nx_clocks(void) {
    const int clkrst = hosversionAtLeast(8, 0, 0);
    if (R_FAILED(clkrst ? clkrstInitialize() : pcvInitialize())) {
        fprintf(stderr, "native: the clocks cannot be set here (no %s service)\n", clkrst ? "clkrst" : "pcv");
        return;
    }
    u64 type = 0;
    if (R_SUCCEEDED(splInitialize())) { if (R_FAILED(splGetConfig(SplConfigItem_HardwareType, &type))) type = 0; splExit(); }
    g_new_chip = type >= 2;   /* (0 and 1: the first chip; the Lite, the 2019 model and the OLED one have the newer) */
    g_have_psm = R_SUCCEEDED(psmInitialize());
    fprintf(stderr, "native: hardware type %u: the %s chip\n", (unsigned)type, g_new_chip ? "newer" : "first");
    mutexLock(&g_clock_lock);
    g_clocks_set = 1;
    clocks_apply(1);
    mutexUnlock(&g_clock_lock);
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 10);
    if (!pthread_create(&t, &at, clocks_watch, NULL)) pthread_detach(t);
    pthread_attr_destroy(&at);
}

void rf_nx_clocks_restore(void) {
    /* (ending or crashing: a thread stopped with the lock must not hold this up) */
    int held = 0;
    for (int i = 0; i < 50 && !(held = mutexTryLock(&g_clock_lock)); i++) svcSleepThread(2000000LL);
    if (!g_clocks_set) { if (held) mutexUnlock(&g_clock_lock); return; }
    g_clocks_set = 0;
    for (int i = 0; i < 3; i++) {
        NxClock *c = &g_clock[i]; u32 now = 0;
        if (c->set && c->was && !clock_get(c, &now) && now == c->set) clock_set(c, c->was);
    }
    if (held) mutexUnlock(&g_clock_lock);
}

static void next_test(void);
/* PWR_EXIT_AT in a test sent by the PC: one that hangs ends too, 25 s after its time */
static void *test_watch(void *arg) {
    svcSleepThread((s64)((atof(arg) + 25) * 1e9));
    fprintf(stderr, "native: PWR_EXIT_AT: still here 25 s later: a hang; ending\n");
    log_crash_sync();
    rf_nx_clocks_restore();
    next_test();
    svcExitProcess();
    return NULL;
}
void rf_nx_test_watch(void) {
    pthread_t t; char *at = getenv("PWR_EXIT_AT");
    if (at && __nxlink_host.s_addr && !pthread_create(&t, NULL, test_watch, at)) pthread_detach(t);
}

void rf_nx_game_end(void) {
    fflush(NULL);
    rf_nx_clocks_restore();
    next_test();
    svcExitProcess();
}

const void *rf_nx_font(size_t *size) {
    static PlFontData font; static int state;   /* (pl stays open: closing it takes the font's memory away) */
    if (!state) state = R_SUCCEEDED(plInitialize(PlServiceType_User)) && R_SUCCEEDED(plGetSharedFontByType(&font, PlSharedFontType_Standard)) && font.size ? 1 : -1;
    if (size) *size = state > 0 ? font.size : 0;
    return state > 0 ? font.address : NULL;
}

static int g_again;
void rf_nx_again(const char *arg) {
    FILE *f = fopen("user/switch-args.txt", "w");   /* (read and removed by rf_nx_start) */
    if (f) { fprintf(f, "%s\n", arg); fclose(f); }
    g_again = 1;
}
int rf_nx_minus_held(void) {
    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    for (int i = 0; i < 10; i++) {   /* (the first reading can come some ms after the system was asked) */
        padUpdate(&pad);
        if (padGetButtons(&pad) & HidNpadButton_Minus) return 1;
        svcSleepThread(10000000ll);
    }
    return 0;
}
static void next_test(void) {
    /* A test sent by the PC (nxlink): the program that took it is started again (Sphaira, from its own icon), for the next
       one. The threads still running rule out going back to the homebrew loader. */
    if ((g_again || __nxlink_host.s_addr) && appletGetAppletType() == AppletType_Application && R_SUCCEEDED(appletLockExit())) {
        const Result rc = appletRequestLaunchApplication(0, NULL);   /* (0: this application) */
        appletUnlockExit();
        if (R_SUCCEEDED(rc)) svcSleepThread(5000000000ll);   /* (the system ends this program) */
    }
}

/* ---- memory ---- */

#define GUEST_CHUNK 0x10000u   /* committed in 64 KiB pieces, a run of them a mapping */
static uint8_t *g_guest;
static uint8_t g_committed[(1u << 16) / 8];   /* a bit per 64 KiB of the 4 GiB */
static pthread_mutex_t g_commit_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_committed_bytes;

static int chunk_on(uint32_t c) { return g_committed[c >> 3] >> (c & 7) & 1; }
int rf_nx_guest_present(uint32_t addr) { return chunk_on(addr / GUEST_CHUNK); }
static Handle own_process(void) { Handle p = envGetOwnProcessHandle(); return p == INVALID_HANDLE ? CUR_PROCESS_HANDLE : p; }

/* Memory from the heap that can be mapped as a program's own: whole pages with nothing else holding them. What the
   graphics driver freed may still be marked as the GPU's for a while (svcMapProcessCodeMemory then refuses it, 0xd401):
   such a block is passed over for another, and given back once one is found.
   From 2 MiB on it lies as far past a 2 MiB boundary as `to`, where it will be mapped: the system maps memory in 2 MiB
   pages where the two agree, in 4 KiB ones elsewhere. The game's code is 103 MiB, some 7,800 functions a frame all over it,
   and its memory 512 MiB: far more 4 KiB pages than the processor remembers the places of (2026-12-22).
   PWR_NX_SMALL_PAGES=1: anywhere, as before. raw: what to free */
#define BIG_PAGE 0x200000u
static int big_pages(void) { static int on = -1; if (on < 0) on = getenv("PWR_NX_SMALL_PAGES") == NULL; return on; }
static void *plain_heap(size_t bytes, uint64_t to, void **raw) {
    void *passed[64]; int n = 0; void *p = NULL;
    const size_t off = bytes >= BIG_PAGE && big_pages() ? (size_t)(to & (BIG_PAGE - 1)) : 0, align = bytes >= BIG_PAGE && big_pages() ? BIG_PAGE : 0x1000;
    while (n < (int)(sizeof passed / sizeof *passed)) {
        if (!(p = aligned_alloc(align, bytes + off))) break;
        int plain = 1;
        for (u64 at = (u64)(uintptr_t)p + off, end = at + bytes; at < end && plain; ) {
            MemoryInfo mi = { 0 }; u32 page;
            if (R_FAILED(svcQueryMemory(&mi, &page, at)) || !mi.size) break;
            if (mi.attr || mi.perm != Perm_Rw || mi.device_refcount || mi.ipc_refcount) plain = 0;
            at = mi.addr + mi.size;
        }
        if (plain) break;
        passed[n++] = p; p = NULL;
    }
    if (n) fprintf(stderr, "native: %d block%s of %zu KiB still the graphics driver's passed over%s\n", n, n == 1 ? "" : "s", bytes >> 10, p ? "" : ": none left");
    while (n) free(passed[--n]);
    *raw = p;
    return p ? (uint8_t *)p + off : NULL;
}

int rf_nx_guest_commit(uint32_t addr, size_t len) {
    if (!g_guest || !len) return 0;
    const uint64_t end = (uint64_t)addr + len > (1ull << 32) ? (1ull << 32) : (uint64_t)addr + len;
    const uint32_t first = addr / GUEST_CHUNK, last = (uint32_t)((end - 1) / GUEST_CHUNK);
    int r = 0;
    pthread_mutex_lock(&g_commit_lock);
    for (uint32_t c = first; c <= last; ) {
        if (chunk_on(c)) { c++; continue; }
        uint32_t n = 1;
        while (c + n <= last && !chunk_on(c + n)) n++;
        const size_t bytes = (size_t)n * GUEST_CHUNK;
        void *raw, *src = plain_heap(bytes, (u64)(uintptr_t)(g_guest + (uint64_t)c * GUEST_CHUNK), &raw);
        Result res = src ? 0 : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        if (src) {
            memset(src, 0, bytes);
            res = svcMapProcessCodeMemory(own_process(), (u64)(uintptr_t)(g_guest + (uint64_t)c * GUEST_CHUNK), (u64)(uintptr_t)src, bytes);
            if (R_SUCCEEDED(res))
                res = svcSetProcessMemoryPermission(own_process(), (u64)(uintptr_t)(g_guest + (uint64_t)c * GUEST_CHUNK), bytes, Perm_Rw);
            else free(raw);
        }
        if (R_FAILED(res)) {
            u64 total, used; rf_nx_memory(&total, &used);
            fprintf(stderr, "native: the 3DS's memory at %08x (%u KiB) could not be had (0x%x); %llu of this program's %llu MiB in use\n",
                    c * GUEST_CHUNK, (unsigned)(bytes >> 10), res, (unsigned long long)(used >> 20), (unsigned long long)(total >> 20));
            r = -1;
            break;
        }
        for (uint32_t k = 0; k < n; k++) g_committed[(c + k) >> 3] |= (uint8_t)(1u << ((c + k) & 7));
        g_committed_bytes += bytes;
        if (bytes >= (1u << 20)) fprintf(stderr, "native: the 3DS's memory at %08x: %u MiB (%llu MiB in all)\n", c * GUEST_CHUNK,
                                         (unsigned)(bytes >> 20), (unsigned long long)(g_committed_bytes >> 20));
        c += n;
    }
    pthread_mutex_unlock(&g_commit_lock);
    return r;
}

/* Files read into the 3DS's memory, and written from it. The system takes the pages of a buffer it is given away from the
   program until the call is over (attribute IpcLocked, no permissions): another thread reading there meanwhile was a crash
   (the cheats' search over the heap while the game loaded a package, 2026-12-22). So the system gets a buffer of ours. */
static pthread_mutex_t g_file_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_file_buf[256 * 1024] __attribute__((aligned(0x1000)));
static int in_guest(const void *p) { const uint8_t *b = p; return g_guest && b >= g_guest && (uint64_t)(b - g_guest) < (1ull << 32); }
size_t rf_nx_fread(void *dst, size_t n, FILE *f) {
    if (!in_guest(dst)) return fread(dst, 1, n, f);
    size_t done = 0;
    pthread_mutex_lock(&g_file_lock);
    while (done < n) {
        const size_t want = n - done < sizeof g_file_buf ? n - done : sizeof g_file_buf, got = fread(g_file_buf, 1, want, f);
        memcpy((uint8_t *)dst + done, g_file_buf, got);
        done += got;
        if (got < want) break;
    }
    pthread_mutex_unlock(&g_file_lock);
    return done;
}
size_t rf_nx_fwrite(const void *src, size_t n, FILE *f) {
    if (!in_guest(src)) return fwrite(src, 1, n, f);
    size_t done = 0;
    pthread_mutex_lock(&g_file_lock);
    while (done < n) {
        const size_t want = n - done < sizeof g_file_buf ? n - done : sizeof g_file_buf;
        memcpy(g_file_buf, (const uint8_t *)src + done, want);
        const size_t put = fwrite(g_file_buf, 1, want, f);
        done += put;
        if (put < want) break;
    }
    pthread_mutex_unlock(&g_file_lock);
    return done;
}

uint8_t *rf_nx_guest_memory(size_t *size) {
    *size = (size_t)1 << 32;
    virtmemLock();
    uint8_t *base = virtmemFindCodeMemory(*size + BIG_PAGE, 0x10000);
    if (base) base = (uint8_t *)(((uintptr_t)base + BIG_PAGE - 1) & ~(uintptr_t)(BIG_PAGE - 1));   /* (plain_heap) */
    VirtmemReservation *rv = base ? virtmemAddReservation(base, *size) : NULL;
    virtmemUnlock();
    if (!rv) { fprintf(stderr, "native: no address space for the 3DS's 4 GiB\n"); return NULL; }
    g_guest = base;
    fprintf(stderr, "native: the 3DS's 4 GiB at %p\n", (void *)base);
    /* what the game always has (kernel.h's map; the page at 0,
       which a shared memory block not yet placed copies from: kernel.c MapMemoryBlock) */
    static const struct { uint32_t at, size; } fixed[] = {
        { 0x00000000u, 0x00010000u },   /* (the first 64 KiB) */
        { 0x10000000u, 0x00400000u },   /* the shared memory blocks above the stack */
        { 0x1F000000u, 0x00600000u },   /* VRAM */
        { 0x1FF00000u, 0x00100000u },   /* DSP RAM, the kernel's configuration and shared pages, the threads' storage */
    };
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++)
        if (rf_nx_guest_commit(fixed[i].at, fixed[i].size)) return NULL;
    /* With a game's whole memory (R held over a game: ~3.2 GB) all of the 3DS's first 512 MiB, as on a PC: a game reads
       places it was never given now and then (3DNewLand's does as its opening begins), zeros on a PC and a crash here. Started
       from the album there is no room for it. */
    u64 total, used; rf_nx_memory(&total, &used);
    if (total >= (2048ull << 20)) {
        if (rf_nx_guest_commit(0, 0x20000000u)) return NULL;
    } else fprintf(stderr, "native: started from the album (%llu MiB for this program): too little memory for the game; hold R while starting a game instead\n",
                   (unsigned long long)(total >> 20));
    return base;
}

extern char *fake_heap_start, *fake_heap_end;   /* (libnx's heap, from its start: newlib's sbrk takes from it) */
void rf_nx_memory_line(const char *when) {
    const struct mallinfo m = mallinfo();
    u64 total, used; rf_nx_memory(&total, &used);
    fprintf(stderr, "[memory] %s: heap %u MiB, %u MiB of it taken by malloc (%u MiB in use, %u MiB free there), %u MiB never touched; "
            "the program %llu of %llu MiB\n", when, (unsigned)((size_t)(fake_heap_end - fake_heap_start) >> 20), (unsigned)(m.arena >> 20),
            (unsigned)(m.uordblks >> 20), (unsigned)(m.fordblks >> 20), (unsigned)(((size_t)(fake_heap_end - fake_heap_start) - m.arena) >> 20),
            (unsigned long long)(used >> 20), (unsigned long long)(total >> 20));
}

void rf_nx_memory(uint64_t *total, uint64_t *used) {
    u64 t = 0, u = 0;
    svcGetInfo(&t, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&u, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    *total = t; *used = u;
}

/* a thread's processor time; on 12.0.3 the old number for it (InfoType_ThreadTickCountDeprecated) is refused */
static Result thread_ticks(Handle h, u64 *ticks) {
    static int which = -1;
    if (which >= 0) return svcGetInfo(ticks, which ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated, h, (u64)-1);
    for (int w = 1; w >= 0; w--) { const Result r = svcGetInfo(ticks, w ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated, h, (u64)-1); if (R_SUCCEEDED(r)) { which = w; return r; } }
    return svcGetInfo(ticks, InfoType_ThreadTickCount, h, (u64)-1);
}
uint64_t rf_nx_thread_cpu_ns(void) {
    u64 ticks = 0;
    return R_SUCCEEDED(thread_ticks(CUR_THREAD_HANDLE, &ticks)) ? armTicksToNs(ticks) : 0;
}

/* PWR_NX_CORES=1 (a test): how busy each core was, every 10 s (cores: every program's threads together), read by a thread that
   goes to each core in turn (the system tells a core's idle time only there). PWR_NX_CORE3=1: the program's threads may run
   on the fourth core too, when the system gives it (it runs the system's own programs, which go first at 59). */
/* and each thread's share (of one core), by the name it was given or its function */
static struct { Handle h; uintptr_t fn; const char *name; u64 last; } g_threads[96];
static __thread int g_thread_slot = -1;
static void thread_note(uintptr_t fn) {
    for (int i = 0; i < 96; i++) { uintptr_t none = 0; if (__atomic_compare_exchange_n(&g_threads[i].fn, &none, fn, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        g_threads[i].last = 0; g_threads[i].name = NULL; __atomic_store_n(&g_threads[i].h, threadGetSelf()->handle, __ATOMIC_RELEASE); g_thread_slot = i; return; } }
}
static void thread_gone(void) { if (g_thread_slot >= 0) { g_threads[g_thread_slot].h = 0; __atomic_store_n(&g_threads[g_thread_slot].fn, 0, __ATOMIC_RELEASE); } }
static void threads_line(double secs) {
    char line[900]; size_t at = 0; double sum = 0;
    for (int i = 0; i < 96; i++) {
        const Handle h = __atomic_load_n(&g_threads[i].h, __ATOMIC_ACQUIRE); u64 t = 0;
        if (!h) continue;
        const Result rc = thread_ticks(h, &t);
        if (R_FAILED(rc)) { static int told; if (told++ < 3) fprintf(stderr, "threads: the system does not tell a thread's time (%x, HOS %08x)\n", rc, hosversionGet()); continue; }
        const double pct = g_threads[i].last && t >= g_threads[i].last && secs > 0 ? 100.0 * (double)armTicksToNs(t - g_threads[i].last) / 1e9 / secs : 0;
        g_threads[i].last = t; sum += pct;
        if (pct < 0.3 || at + 90 > sizeof line) continue;
        char where[80] = ""; if (!g_threads[i].name) rf_nx_where(g_threads[i].fn, where, sizeof where);
        at += (size_t)snprintf(line + at, sizeof line - at, ", %s %.1f%%", g_threads[i].name ? g_threads[i].name : where, pct);
    }
    if (at) fprintf(stderr, "threads: %.0f%% of a core together%s\n", sum, line);
}
static void cores_thread(void *arg) {
    (void)arg;
    u64 idle0[4] = { 0 }, t0[4] = { 0 };
    for (;;) {
        char line[160]; size_t at = 0; int first = 0;
        for (s32 c = 0; c < 4; c++) {
            u64 idle = 0;
            if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, c, 1u << c)) || R_FAILED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE, (u64)c))) {
                at += (size_t)snprintf(line + at, sizeof line - at, ", core %d not given", (int)c); continue; }
            const u64 now = armGetSystemTick();
            if (!t0[c]) first = 1;
            else at += (size_t)snprintf(line + at, sizeof line - at, ", core %d %.0f%%", (int)c, 100.0 - 100.0 * (double)(idle - idle0[c]) / (double)(now - t0[c]));
            idle0[c] = idle; t0[c] = now;
        }
        if (first) fprintf(stderr, "cores: given: mask %llx, used: mask %llx\n", (unsigned long long)g_core_granted, (unsigned long long)g_core_mask);
        else fprintf(stderr, "cores: busy in the last 10 s%s\n", line);
        { u32 c = 0, g = 0, m = 0; clock_get(&g_clock[0], &c); clock_get(&g_clock[1], &g); clock_get(&g_clock[2], &m);
          fprintf(stderr, "cores: the clocks now: processor %u, GPU %u, memory %u MHz\n", c / 1000000, g / 1000000, m / 1000000); }
        { static u64 was; const u64 now = armGetSystemTick(); { extern void gsp_ahead_line(void); gsp_ahead_line(); } threads_line(was ? (double)armTicksToNs(now - was) / 1e9 : 0); was = now; }
        svcSleepThread(10000000000ll);
    }
}
void rf_nx_cores_start(void) {   /* (once user/env.txt is read) */
    static Thread th;
    if (getenv("PWR_NX_CORE3") && (g_core_granted & 8)) { g_core_mask |= 8; svcSetThreadCoreMask(CUR_THREAD_HANDLE, 0, (u32)g_core_mask); }
    if (getenv("PWR_NX_CORES") && R_SUCCEEDED(threadCreate(&th, cores_thread, NULL, NULL, 0x4000, 0x20, 1))) threadStart(&th);
}

static void *nx_thread_main(void *p) {
    NxStart s = *(NxStart *)p;
    free(p);
    if (s.prio >= 0) svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)s.prio);
    if (g_core_mask) svcSetThreadCoreMask(CUR_THREAD_HANDLE, s.core, (u32)g_core_mask);
    thread_note((uintptr_t)s.fn);
    void *const r = s.fn(s.arg);
    thread_gone();
    { extern void nx_malloc_thread_end(void); nx_malloc_thread_end(); }
    return r;
}
int __real_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg) {
    core_mask_init();
    NxStart *s = malloc(sizeof *s);
    if (!s) return ENOMEM;
    s->fn = fn; s->arg = arg; s->prio = NX_THREAD_PRIO; s->core = -1;
    /* at least 1 MiB of stack (libnx's default is far smaller than the 8 MiB the runtime's threads have on Linux: a
       thread ran off its stack in malloc as 3DNewLand's title showed) */
    pthread_attr_t own;
    size_t stack = 0;
    if (a) { own = *a; pthread_attr_getstacksize(&own, &stack); }
    else pthread_attr_init(&own);
    if (stack < NX_MIN_STACK) pthread_attr_setstacksize(&own, NX_MIN_STACK);
    a = &own;
    if (g_core_mask) {   /* the next core of the mask, in turn */
        unsigned c = __atomic_fetch_add(&g_next_core, 1, __ATOMIC_RELAXED);
        for (int tries = 0; tries < 4; tries++, c++) if (g_core_mask & (1u << (c % 4))) { s->core = (s32)(c % 4); break; }
    }
    const int r = __real_pthread_create(t, a, nx_thread_main, s);
    if (r) free(s);
    return r;
}

/* ---- the log's pipe ---- */

#define LOG_RING (1u << 20)
static char *g_ring;
static size_t g_ring_r, g_ring_w;   /* read and write counts (positions mod LOG_RING) */
static pthread_mutex_t g_ring_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ring_cond = PTHREAD_COND_INITIALIZER;
static volatile int g_direct_fd = -1;
static const devoptab_t *g_prev_err, *g_prev_out;   /* nxlink's sockets, when it started us */

static ssize_t ring_write(struct _reent *r, void *fd, const char *ptr, size_t len) {
    (void)r; (void)fd;
    if (g_prev_err && g_prev_err->write_r) g_prev_err->write_r(r, fd, ptr, len);   /* the developer's console too */
    const int direct = g_direct_fd;
    if (direct >= 0) { size_t left = len; while (left) { const ssize_t w = write(direct, ptr + (len - left), left); if (w <= 0) break; left -= (size_t)w; } return (ssize_t)len; }
    pthread_mutex_lock(&g_ring_lock);
    for (size_t done = 0; done < len;) {
        size_t room = LOG_RING - (g_ring_w - g_ring_r);
        if (!room) {   /* the writer is behind: wait for it a little, else drop the rest */
            struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 100 * 1000000; if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            if (pthread_cond_timedwait(&g_ring_cond, &g_ring_lock, &until) && LOG_RING == g_ring_w - g_ring_r) break;
            continue;
        }
        size_t n = len - done; if (n > room) n = room;
        const size_t at = g_ring_w % LOG_RING; if (n > LOG_RING - at) n = LOG_RING - at;
        memcpy(g_ring + at, ptr + done, n);
        g_ring_w += n; done += n;
        pthread_cond_broadcast(&g_ring_cond);
    }
    pthread_mutex_unlock(&g_ring_lock);
    return (ssize_t)len;
}

static devoptab_t g_ring_dev = { .name = "log", .write_r = ring_write };

void rf_nx_log_capture(int stdout_too) {
    if (!g_ring) g_ring = malloc(LOG_RING);
    if (!g_ring) return;
    g_prev_err = g_nxlink >= 0 ? devoptab_list[STD_ERR] : NULL;
    g_prev_out = devoptab_list[STD_OUT];
    devoptab_list[STD_ERR] = &g_ring_dev;
    if (stdout_too) devoptab_list[STD_OUT] = &g_ring_dev;
}

size_t rf_nx_log_read(char *buf, size_t n) {
    pthread_mutex_lock(&g_ring_lock);
    while (g_ring_w == g_ring_r) pthread_cond_wait(&g_ring_cond, &g_ring_lock);
    size_t have = g_ring_w - g_ring_r; if (have > n) have = n;
    const size_t at = g_ring_r % LOG_RING; if (have > LOG_RING - at) have = LOG_RING - at;
    memcpy(buf, g_ring + at, have);
    g_ring_r += have;
    pthread_cond_broadcast(&g_ring_cond);
    pthread_mutex_unlock(&g_ring_lock);
    return have;
}

void rf_nx_log_direct(int fd) { g_direct_fd = fd; }

/* ---- the native code's loader (dlfcn.h) ---- */

typedef struct NxLib {
    uint8_t *base;          /* where it runs */
    void *source;           /* the heap memory mapped there */
    size_t size;
    const Elf64_Sym *syms; size_t nsyms;
    const char *strs;
    char name[256];
} NxLib;

static NxLib *g_libs[4];
static char g_dlerror[512];
#define NX_GL_HANDLE ((void *)(uintptr_t)0x6C)
#define NX_EGL_HANDLE ((void *)(uintptr_t)0x6E)

static void dl_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(g_dlerror, sizeof g_dlerror, fmt, ap);
    va_end(ap);
}

static long g_stack_guard = 0x5e3a1d2c7b9f4e60L;
static void nx_cxa_finalize(void *d) { (void)d; }
static void nx_stack_chk_fail(void) { fprintf(stderr, "native: the native code's stack was overrun\n"); abort(); }
extern int __cxa_atexit(void (*fn)(void *), void *arg, void *dso);
/* What the native code may call (build_module.py's ANDROID_LIBC) */
static void *import(const char *name) {
    static const struct { const char *name; void *fn; } table[] = {
        {"memcpy", (void *)memcpy}, {"memmove", (void *)memmove}, {"memset", (void *)memset}, {"memcmp", (void *)memcmp},
        {"strlen", (void *)strlen}, {"strncmp", (void *)strncmp}, {"strcmp", (void *)strcmp}, {"malloc", (void *)malloc},
        {"calloc", (void *)calloc}, {"realloc", (void *)realloc}, {"free", (void *)free}, {"abort", (void *)abort},
        {"__cxa_atexit", (void *)__cxa_atexit}, {"__cxa_finalize", (void *)nx_cxa_finalize},
        {"__stack_chk_fail", (void *)nx_stack_chk_fail}, {"__stack_chk_guard", (void *)&g_stack_guard},
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) if (!strcmp(table[i].name, name)) return table[i].fn;
    return NULL;
}

static int is_gl_name(const char *path) {
    const char *base = strrchr(path, '/'); base = base ? base + 1 : path;
    return !strncmp(base, "libGL.", 6) || !strncmp(base, "libGL-", 6) || !strncmp(base, "libOpenGL", 9) || !strncmp(base, "libGLES", 7);
}

static NxLib *load_elf(const char *path) {
    /* its headers, then each segment read straight into place (the whole file is never held as well: the homebrew
       menu started from the album has ~245 MiB) */
    FILE *f = fopen(path, "rb");
    if (!f) { dl_fail("%s: %s", path, strerror(errno)); return NULL; }
    fseek(f, 0, SEEK_END); const long flen = ftell(f); fseek(f, 0, SEEK_SET);
    Elf64_Ehdr ehdr; static Elf64_Phdr phdr[32];
    if (flen < (long)sizeof ehdr || fread(&ehdr, sizeof ehdr, 1, f) != 1) { fclose(f); dl_fail("%s: could not be read", path); return NULL; }
    const Elf64_Ehdr *eh = &ehdr;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_machine != EM_AARCH64 ||
        eh->e_type != ET_DYN || eh->e_phnum > 32 || eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > (uint64_t)flen ||
        fseek(f, (long)eh->e_phoff, SEEK_SET) || fread(phdr, sizeof(Elf64_Phdr), eh->e_phnum, f) != eh->e_phnum) {
        fclose(f); dl_fail("%s: not an AArch64 shared library", path); return NULL;
    }
    const Elf64_Phdr *ph = phdr;
    uint64_t span = 0; const Elf64_Phdr *dyn = NULL;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr + ph[i].p_memsz > span) span = ph[i].p_vaddr + ph[i].p_memsz;
        if (ph[i].p_type == PT_DYNAMIC) dyn = &ph[i];
    }
    span = (span + 0xfff) & ~0xfffull;
    void *raw = NULL;
    uint8_t *src = span ? plain_heap(span, 0, &raw) : NULL;
    if (!src || !dyn) { fclose(f); free(raw); dl_fail("%s: no room (%llu MiB) or no dynamic section", path, (unsigned long long)(span >> 20)); return NULL; }
    memset(src, 0, span);
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && ph[i].p_filesz) {
            if (ph[i].p_offset + ph[i].p_filesz > (uint64_t)flen || fseek(f, (long)ph[i].p_offset, SEEK_SET) ||
                fread(src + ph[i].p_vaddr, 1, ph[i].p_filesz, f) != ph[i].p_filesz) { fclose(f); free(raw); dl_fail("%s: cut short", path); return NULL; }
        }
    fclose(f);

    /* where it will run: free code space of its size */
    virtmemLock();
    uint8_t *base = virtmemFindCodeMemory(span + BIG_PAGE, 0x1000);
    if (base && big_pages()) base = (uint8_t *)(((uintptr_t)base + BIG_PAGE - 1) & ~(uintptr_t)(BIG_PAGE - 1));   /* (as src lies: plain_heap) */
    VirtmemReservation *rv = base ? virtmemAddReservation(base, span) : NULL;
    virtmemUnlock();
    if (!rv) { free(raw); dl_fail("%s: no address space for %llu MiB of code", path, (unsigned long long)(span >> 20)); return NULL; }

    /* the dynamic section: its relocations and symbols, relocated for `base` while still in `src` */
    const Elf64_Rela *rela = NULL, *jmprel = NULL; size_t relasz = 0, jmpsz = 0;
    const Elf64_Sym *syms = NULL; const char *strs = NULL; const uint32_t *hash = NULL, *gnu_hash = NULL;
    for (const Elf64_Dyn *d = (const Elf64_Dyn *)(src + dyn->p_vaddr); d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_RELA: rela = (const Elf64_Rela *)(src + d->d_un.d_ptr); break;
        case DT_RELASZ: relasz = d->d_un.d_val; break;
        case DT_JMPREL: jmprel = (const Elf64_Rela *)(src + d->d_un.d_ptr); break;
        case DT_PLTRELSZ: jmpsz = d->d_un.d_val; break;
        case DT_SYMTAB: syms = (const Elf64_Sym *)(src + d->d_un.d_ptr); break;
        case DT_STRTAB: strs = (const char *)(src + d->d_un.d_ptr); break;
        case DT_HASH: hash = (const uint32_t *)(src + d->d_un.d_ptr); break;
        case DT_GNU_HASH: gnu_hash = (const uint32_t *)(src + d->d_un.d_ptr); break;
        default: break;
        }
    }
    size_t nsyms = hash ? hash[1] : 0;
    if (!nsyms && gnu_hash) {   /* the highest symbol a bucket or chain names, + 1 */
        const uint32_t nbuckets = gnu_hash[0], symoffset = gnu_hash[1], bloom = gnu_hash[2];
        const uint32_t *buckets = gnu_hash + 4 + bloom * 2, *chain = buckets + nbuckets;
        uint32_t last = 0;
        for (uint32_t b = 0; b < nbuckets; b++) if (buckets[b] > last) last = buckets[b];
        if (last >= symoffset) { while (!(chain[last - symoffset] & 1)) last++; nsyms = last + 1; }
        else nsyms = symoffset;
    }
    for (int pass = 0; pass < 2; pass++) {
        const Elf64_Rela *r = pass ? jmprel : rela; const size_t n = (pass ? jmpsz : relasz) / sizeof(Elf64_Rela);
        for (size_t i = 0; r && i < n; i++) {
            uint64_t *at = (uint64_t *)(src + r[i].r_offset);
            const uint32_t type = ELF64_R_TYPE(r[i].r_info), si = ELF64_R_SYM(r[i].r_info);
            if (type == R_AARCH64_RELATIVE) { *at = (uint64_t)(uintptr_t)base + (uint64_t)r[i].r_addend; continue; }
            if (type != R_AARCH64_ABS64 && type != R_AARCH64_GLOB_DAT && type != R_AARCH64_JUMP_SLOT) {
                free(raw); dl_fail("%s: relocation type %u is not handled", path, type); return NULL;
            }
            uint64_t value = 0;
            if (syms && si) {
                const Elf64_Sym *s = &syms[si];
                if (s->st_shndx != SHN_UNDEF) value = (uint64_t)(uintptr_t)base + s->st_value;
                else {
                    void *fn = import(strs + s->st_name);
                    if (!fn && ELF64_ST_BIND(s->st_info) != STB_WEAK) { free(raw); dl_fail("%s: needs %s", path, strs + s->st_name); return NULL; }
                    value = (uint64_t)(uintptr_t)fn;
                }
            }
            *at = value + (type == R_AARCH64_JUMP_SLOT ? 0 : (uint64_t)r[i].r_addend);
        }
    }
    armDCacheFlush(src, span);

    Handle proc = envGetOwnProcessHandle();
    if (proc == INVALID_HANDLE) proc = CUR_PROCESS_HANDLE;
    Result res = svcMapProcessCodeMemory(proc, (u64)(uintptr_t)base, (u64)(uintptr_t)src, span);
    if (R_FAILED(res)) { free(raw); dl_fail("%s: the code could not be mapped (0x%x)", path, res); return NULL; }
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        const uint64_t lo = ph[i].p_vaddr & ~0xfffull, hi = (ph[i].p_vaddr + ph[i].p_memsz + 0xfff) & ~0xfffull;
        const u32 perm = (ph[i].p_flags & PF_X) ? Perm_Rx : (ph[i].p_flags & PF_W) ? Perm_Rw : Perm_R;
        res = svcSetProcessMemoryPermission(proc, (u64)(uintptr_t)base + lo, hi - lo, perm);
        if (R_FAILED(res)) { dl_fail("%s: its segment at 0x%llx could not be made %s (0x%x)", path, (unsigned long long)lo,
                                     perm == Perm_Rx ? "executable" : perm == Perm_Rw ? "writable" : "read-only", res); return NULL; }
        if (perm == Perm_Rx) armICacheInvalidate(base + lo, hi - lo);
    }
    NxLib *lib = calloc(1, sizeof *lib);
    lib->base = base; lib->source = src; lib->size = span;
    lib->syms = (const Elf64_Sym *)(syms ? (const uint8_t *)syms - src + base : NULL); lib->nsyms = nsyms;
    lib->strs = strs ? (const char *)((const uint8_t *)strs - src + base) : NULL;
    const char *slash = strrchr(path, '/');
    snprintf(lib->name, sizeof lib->name, "%s", slash ? slash + 1 : path);
    PhysicalMemoryInfo pm = { 0 }; const Result pr = svcQueryPhysicalAddress(&pm, (u64)(uintptr_t)base);
    char place[80] = ""; if (R_SUCCEEDED(pr)) snprintf(place, sizeof place, ", %s 2 MiB pages", ((pm.physical_address + ((u64)(uintptr_t)base - pm.virtual_address)) ^ (u64)(uintptr_t)base) & (BIG_PAGE - 1) ? "not in" : "fit for");
    fprintf(stderr, "native: %s loaded at %p (%llu MiB%s)\n", lib->name, (void *)base, (unsigned long long)(span >> 20), place);
    return lib;
}

void *dlopen(const char *path, int flags) {
    g_dlerror[0] = 0;
    if (!path) return NX_GL_HANDLE;
    const char *base = strrchr(path, '/'); base = base ? base + 1 : path;
    if (!strncmp(base, "libEGL", 6)) return NX_EGL_HANDLE;
    if (is_gl_name(path)) return NX_GL_HANDLE;
    if (flags & RTLD_NOLOAD) { dl_fail("%s: not loaded", path); return NULL; }
    if (!strncmp(base, "libvulkan", 9) || !strncmp(base, "libGLX", 6)) { dl_fail("%s: not on the Switch", path); return NULL; }
    for (size_t i = 0; i < sizeof g_libs / sizeof g_libs[0]; i++) {
        if (g_libs[i]) continue;
        g_libs[i] = load_elf(path);
        return g_libs[i];
    }
    dl_fail("%s: too many libraries", path);
    return NULL;
}

void *dlsym(void *handle, const char *name) {
    if (handle == NX_GL_HANDLE || handle == NX_EGL_HANDLE) {
        if (!strcmp(name, "eglGetProcAddress")) return (void *)eglGetProcAddress;
        if (!strncmp(name, "glX", 3)) return NULL;
        return (void *)eglGetProcAddress(name);
    }
    const NxLib *lib = handle;
    for (size_t i = 0; lib && lib->syms && i < lib->nsyms; i++) {
        const Elf64_Sym *s = &lib->syms[i];
        if (s->st_shndx != SHN_UNDEF && s->st_name && !strcmp(lib->strs + s->st_name, name)) return lib->base + s->st_value;
    }
    dl_fail("%s: not found", name);
    return NULL;
}

int dlclose(void *handle) { (void)handle; return 0; }   /* the native code stays for the program's life */
char *dlerror(void) { return g_dlerror[0] ? g_dlerror : NULL; }

/* ---- code made at run time (pica_vsjit.h: the game's vertex shaders) ----
   libnx's JIT buffer: under hbloader the process's own handle lets it map the buffer as code and switch it between
   writable and executable (each program is written while nothing runs from it: the GX thread makes them between
   draws, before its helpers start); with the kernel's code memory, written through one mapping and run through another. */
static Jit g_jit; static int g_jit_on; static size_t g_jit_used;
void *rf_nx_jit_put(const void *code, size_t bytes, int reset) {
    if (!g_jit_on) {
        const Result r = getenv("PWR_VS_NO_JIT") ? 1 : jitCreate(&g_jit, 2u << 20);
        g_jit_on = R_SUCCEEDED(r) ? 1 : -1;
        if (g_jit_on > 0) fprintf(stderr, "nx: code made at run time: a %u KB buffer (%s)\n", (unsigned)(g_jit.size >> 10), g_jit.type == JitType_CodeMemory ? "code memory" : "process memory permission");
        else fprintf(stderr, "nx: code made at run time: none to be had (0x%x)\n", (unsigned)r);
    }
    if (g_jit_on < 0) return NULL;
    { extern void pica_shade_drain(void); pica_shade_drain(); }   /* (nothing runs from the buffer while it changes) */
    if (reset) g_jit_used = 0;
    if (!code) return NULL;
    const size_t room = (bytes + 63) & ~(size_t)63;
    if (g_jit_used + room > g_jit.size) return NULL;
    if (R_FAILED(jitTransitionToWritable(&g_jit))) return NULL;
    memcpy((uint8_t *)jitGetRwAddr(&g_jit) + g_jit_used, code, bytes);
    if (R_FAILED(jitTransitionToExecutable(&g_jit))) { g_jit_on = -1; fprintf(stderr, "nx: code made at run time: could not be made executable\n"); return NULL; }
    /* (PWR_VS_JIT_RW=1, a test in Eden: its processor at times found the second mapping empty on a program's first run
       and skipped every instruction, 2026-12-20; the first mapping runs there) */
    static int rw = -1; if (rw < 0) rw = getenv("PWR_VS_JIT_RW") != NULL;
    void *at = (uint8_t *)(rw ? jitGetRwAddr(&g_jit) : jitGetRxAddr(&g_jit)) + g_jit_used;
    g_jit_used += room;
    return at;
}

/* ---- the crash report ---- */

int rf_nx_where(uintptr_t addr, char *out, size_t n) {
    image_range();
    if (addr >= g_image_lo && addr < g_image_hi) { snprintf(out, n, NX_NRO_NAME "+0x%lx", (unsigned long)(addr - g_image_lo)); return 1; }
    for (size_t i = 0; i < sizeof g_libs / sizeof g_libs[0]; i++) {
        const NxLib *l = g_libs[i];
        if (l && addr >= (uintptr_t)l->base && addr < (uintptr_t)l->base + l->size) {
            snprintf(out, n, "%s+0x%lx", l->name, (unsigned long)(addr - (uintptr_t)l->base));
            return 1;
        }
    }
    snprintf(out, n, "0x%lx", (unsigned long)addr);
    return 0;
}

/* ---- where threads' time goes (PWR_NX_SAMPLE=gx|main|game, or several: gx,game,main; a test) ----
   Every millisecond one of the threads asked for is paused by one of a higher priority (in turn, when there are several),
   and where it was is counted (8-byte pieces) with the calls that led there when it waits in a system call (every sample
   with PWR_NX_SAMPLE_CALLS=1); every 10 s each thread's counts go to the log (sample: <count> <where> [< <caller>]...),
   for tools that know the functions' names (aarch64-none-elf-nm; nx-work/sampfn.py). */
#define SAMPLE_SLOTS 16384
#define SAMPLE_CALLS 9
#define SAMPLE_THREADS 3
typedef struct { uintptr_t at[1 + SAMPLE_CALLS]; uint32_t n; } SampleSlot;
static SampleSlot g_samples[SAMPLE_THREADS][SAMPLE_SLOTS];
static uint64_t g_sample_total[SAMPLE_THREADS];
static Thread *g_sampled[SAMPLE_THREADS]; static char g_sample_name[SAMPLE_THREADS][16]; static int g_nsampled;
static void sample_one(int which) {
    Thread *t = __atomic_load_n(&g_sampled[which], __ATOMIC_ACQUIRE);
    if (!t) return;
    ThreadContext c; memset(&c, 0, sizeof c);
    if (R_FAILED(threadPause(t))) return;
    uintptr_t at[1 + SAMPLE_CALLS] = { 0 };
    const Result r = threadDumpContext(&c, t);
    if (R_SUCCEEDED(r)) {
        at[0] = (uintptr_t)c.pc.x & ~(uintptr_t)7;
        static int all_calls = -1; if (all_calls < 0) all_calls = getenv("PWR_NX_SAMPLE_CALLS") != NULL;   /* (the calls for every sample) */
        if (all_calls || (at[0] >= (uintptr_t)&svcSetHeapSize && at[0] < (uintptr_t)&svcCallSecureMonitor + 64)) {   /* (libnx's system calls lie together) */
            at[1] = (uintptr_t)c.lr;
            uintptr_t fp = (uintptr_t)c.fp; const uintptr_t lo = (uintptr_t)t->stack_mirror, hi = lo + t->stack_sz;
            for (int i = 2; i <= SAMPLE_CALLS && fp >= lo && fp + 16 <= hi && !(fp & 7); i++) { at[i] = ((const uintptr_t *)fp)[1]; const uintptr_t next = ((const uintptr_t *)fp)[0]; if (next <= fp) break; fp = next; }
        }
    }
    threadResume(t);
    if (R_FAILED(r)) return;
    SampleSlot *tab = g_samples[which];
    uint64_t k = 0; for (int i = 0; i <= SAMPLE_CALLS; i++) k = (k ^ at[i]) * 0x9E3779B97F4A7C15ull, k ^= k >> 29;
    uint32_t h = (uint32_t)(k % SAMPLE_SLOTS);
    for (int i = 0; i < 64; i++, h = (h + 1) % SAMPLE_SLOTS) if (!tab[h].n || !memcmp(tab[h].at, at, sizeof at)) { memcpy(tab[h].at, at, sizeof at); tab[h].n++; break; }
    g_sample_total[which]++;
}
static void sampler(void *arg) {
    (void)arg;
    uint64_t told = armGetSystemTick(); int turn = 0;
    for (;;) {
        svcSleepThread(1000000LL);
        const int n = __atomic_load_n(&g_nsampled, __ATOMIC_ACQUIRE);
        if (n <= 0) continue;
        sample_one(turn++ % n);
        if (armTicksToNs(armGetSystemTick() - told) < 10000000000ull) continue;
        told = armGetSystemTick();
        for (int w = 0; w < n; w++) {
            const uint64_t total = g_sample_total[w];
            fprintf(stderr, "sample: ---- %s thread, %llu samples\n", g_sample_name[w], (unsigned long long)total);
            for (int i = 0; i < SAMPLE_SLOTS; i++) if (g_samples[w][i].n && g_samples[w][i].n * 4000ull >= total) {
                char line[600]; size_t at = 0;
                for (int q = 0; q <= SAMPLE_CALLS && g_samples[w][i].at[q]; q++) { char a[96]; rf_nx_where(g_samples[w][i].at[q], a, sizeof a); at += (size_t)snprintf(line + at, sizeof line - at, "%s%s", q ? " < " : "", a); }
                fprintf(stderr, "sample: %u %s\n", g_samples[w][i].n, line);
            }
            memset(g_samples[w], 0, sizeof g_samples[w]); g_sample_total[w] = 0;
        }
    }
}
/* which cores a thread may use, the one it starts on and its priority, by name: PWR_NX_PLACE=<name>:<core mask, hex>:<priority>,...
   (59, every thread's: Horizon shares a core out in turns among those; a lower number goes first and is not shared) */
static const char *const g_place_default = "";
static void place_me(const char *name) {
    const char *p = getenv("PWR_NX_PLACE"); if (!p) p = g_place_default;
    const size_t len = strlen(name);
    while (p && *p) {
        if (!strncmp(p, name, len) && p[len] == ':') {
            char *e; const u32 mask = (u32)strtoul(p + len + 1, &e, 16) & (u32)g_core_mask; const long prio = *e == ':' ? strtol(e + 1, NULL, 10) : 0;
            Result a = 0, b = 0;
            if (mask) a = svcSetThreadCoreMask(CUR_THREAD_HANDLE, __builtin_ctz(mask), mask);
            if (prio) b = svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)prio);
            fprintf(stderr, "threads: %s on cores %x, priority %ld (%x %x)\n", name, mask, prio, a, b);
            return;
        }
        p = strchr(p, ','); if (p) p++;
    }
}
void rf_nx_sample_me(const char *name) {   /* the calling thread, when it is one asked for */
    if (g_thread_slot < 0) thread_note((uintptr_t)&rf_nx_sample_me);
    if (g_thread_slot >= 0) g_threads[g_thread_slot].name = name;
    place_me(name);
    static const char *want; static int looked, started; static Thread th;
    if (!looked) { looked = 1; want = getenv("PWR_NX_SAMPLE"); }
    if (!want) return;
    const size_t len = strlen(name); int asked = 0;
    for (const char *p = want; *p; ) {   /* (a comma list) */
        const char *e = strchr(p, ','); const size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == len && !strncmp(p, name, len)) asked = 1;
        if (!e) break;
        p = e + 1;
    }
    if (!asked) return;
    static Mutex lock; mutexLock(&lock);   /* (the threads start at their own times) */
    const int slot = g_nsampled; int known = 0;
    for (int i = 0; i < slot; i++) if (!strcmp(g_sample_name[i], name)) known = 1;
    if (!known && slot < SAMPLE_THREADS) {
        snprintf(g_sample_name[slot], sizeof g_sample_name[slot], "%s", name);
        __atomic_store_n(&g_sampled[slot], threadGetSelf(), __ATOMIC_RELEASE);
        __atomic_store_n(&g_nsampled, slot + 1, __ATOMIC_RELEASE);
        if (!started) { started = 1; if (R_SUCCEEDED(threadCreate(&th, sampler, NULL, NULL, 0x8000, 0x1C, 2))) threadStart(&th); }
    }
    mutexUnlock(&lock);
}

alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
static volatile int g_crash_on;

void rf_nx_crash_report(void) { g_crash_on = 1; }

void __libnx_exception_handler(ThreadExceptionDump *ctx) {
    static volatile int once;
    if (!g_crash_on || __atomic_exchange_n(&once, 1, __ATOMIC_SEQ_CST)) return;
    const char *what = "an exception";
    switch (ctx->error_desc) {
    case ThreadExceptionDesc_InstructionAbort: what = "an instruction abort (code that is not there)"; break;
    case ThreadExceptionDesc_MisalignedPC: what = "a misaligned program counter"; break;
    case ThreadExceptionDesc_MisalignedSP: what = "a misaligned stack pointer"; break;
    case ThreadExceptionDesc_SError: what = "an SError"; break;
    case ThreadExceptionDesc_BadSVC: what = "a system call it may not make"; break;
    case ThreadExceptionDesc_Trap: what = "a trap (an instruction this processor lacks, or a breakpoint)"; break;
    case ThreadExceptionDesc_Other: what = "a data abort (memory that is not there)"; break;
    default: break;
    }
    char pc[160], lr[160];
    rf_nx_where((uintptr_t)ctx->pc.x, pc, sizeof pc);
    rf_nx_where((uintptr_t)ctx->lr.x, lr, sizeof lr);
    fprintf(stderr, "native: CRASH: %s (0x%x, ESR 0x%x) at %s, address 0x%llx; lr %s, sp 0x%llx\n", what, ctx->error_desc, ctx->esr,
            pc, (unsigned long long)ctx->far.x, lr, (unsigned long long)ctx->sp.x);
    /* what the system says is there, and the 3DS memory's pieces when the address is in it */
    { MemoryInfo mi; u32 pi; const u64 far = ctx->far.x, g = (u64)(uintptr_t)g_guest;
      if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, far)))
          fprintf(stderr, "native:   at that address: %llx + %llx, type %u, attributes %x, permissions %x, ipc %u, device %u\n",
                  (unsigned long long)mi.addr, (unsigned long long)mi.size, mi.type, mi.attr, mi.perm, mi.ipc_refcount, mi.device_refcount);
      if (g && far >= g && far - g < (1ull << 32)) {
          fprintf(stderr, "native:   the 3DS's address %08x (%s)\n", (unsigned)(far - g), rf_nx_guest_present((uint32_t)(far - g)) ? "given" : "never given");
          int told = 0;
          for (u64 at = g; at < g + 0x20000000u && told < 40 && R_SUCCEEDED(svcQueryMemory(&mi, &pi, at)) && mi.size; at = mi.addr + mi.size, told++)
              fprintf(stderr, "native:     %08llx + %llx: type %u, attributes %x, permissions %x, ipc %u, device %u\n", (unsigned long long)(at - g),
                      (unsigned long long)mi.size, mi.type, mi.attr, mi.perm, mi.ipc_refcount, mi.device_refcount);
      } }
    fprintf(stderr, "native:   called from (frame pointers):\n");
    uintptr_t fp = (uintptr_t)ctx->fp.x;
    for (int i = 0; i < 32 && fp && !(fp & 7); i++) {
        MemoryInfo mi; u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, fp)) || !(mi.perm & Perm_R) || fp + 16 > mi.addr + mi.size) break;
        const uintptr_t next = ((const uintptr_t *)fp)[0], ret = ((const uintptr_t *)fp)[1];
        char at[160]; rf_nx_where(ret, at, sizeof at);
        fprintf(stderr, "native:     %s\n", at);
        if (next <= fp) break;
        fp = next;
    }
    fflush(stderr);
    log_crash_sync();
    rf_nx_clocks_restore();
    next_test();
}

/* ---- the system ---- */

void rf_nx_system_text(char *out, size_t n) {
    char fw[64] = "?";
    if (R_SUCCEEDED(setsysInitialize())) {
        SetSysFirmwareVersion v;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&v))) snprintf(fw, sizeof fw, "%s", v.display_version);
        setsysExit();
    }
    char ams[96] = "";
    u64 cfg = 0;
    if (R_SUCCEEDED(splInitialize())) {
        if (R_SUCCEEDED(splGetConfig((SplConfigItem)65000, &cfg)))
            snprintf(ams, sizeof ams, ", Atmosphere %u.%u.%u", (unsigned)((cfg >> 56) & 0xff), (unsigned)((cfg >> 48) & 0xff), (unsigned)((cfg >> 40) & 0xff));
        u64 hw = 0;
        if (R_SUCCEEDED(splGetConfig(SplConfigItem_HardwareType, &hw))) {
            static const char *const names[] = {"Icosa (Switch)", "Copper", "Hoag (Switch Lite)", "Iowa (Switch, 2019)", "Calcio", "Aula (Switch OLED)"};
            const size_t at = strlen(ams);
            snprintf(ams + at, sizeof ams - at, ", %s", hw < sizeof names / sizeof names[0] ? names[hw] : "?");
        }
        splExit();
    }
    image_range();
    snprintf(out, n, "Horizon %s%s; " NX_NRO_NAME " at %p", fw, ams, (void *)g_image_lo);   /* (a crash's addresses, a debugger's) */
}

/* ---- the C library's gaps ---- */

time_t rf_nx_timegm(struct tm *tm) {   /* days from the civil date (Howard Hinnant's), then the seconds */
    long long y = tm->tm_year + 1900LL, m = tm->tm_mon + 1;
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    const long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + tm->tm_mday - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + doe - 719468;
    return (time_t)(days * 86400 + tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec);
}
