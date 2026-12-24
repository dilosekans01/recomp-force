/* The Switch's side of the program (nx.c): recomp-force.nro, started from Atmosphere's homebrew menu. The launcher and
 * the game run one after the other in the same program (rf_nx_play: the Switch starts no second one); the end of either
 * goes back to the HOME menu. The user folder is beside the .nro
 * (sdmc:/switch/recomp-force/user), where a PC copies the game file and the native code (Build for Android: the same
 * AArch64 code, loaded by nx.c's own loader). The Switch also gives the functions of android.h that make sense there
 * (rf_android_root, rf_android_module, rf_android_relaunch, rf_android_open_url, rf_android_http, the performance
 * hints); the rest are left out of its build (RF_HANDHELD sites that are __ANDROID__ only). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The start: the folder of the .nro made the current one (the paths are user/..., as in a PC's folder), the log's
   console over the network when nxlink started it (a developer's start: its stdout and stderr go back to the PC), and
   the start's arguments, from user/switch-args.txt when the homebrew loader gave none and that file is there (a test:
   one argument a line, as the launcher's Play would give them; the file is removed once read). */
void rf_nx_start(int *argc, char ***argv);
void rf_nx_test_watch(void);   /* a test sent by the PC that hangs is ended (PWR_EXIT_AT) */
/* The launcher's Play: the game's arguments (the program's name first), copied; main.c takes them once the launcher has
   closed (1; 0 when there was no Play) and runs the game with them */
void rf_nx_play(int argc, const char *const *argv);
int rf_nx_play_args(int *argc, char ***argv);
/* OpenGL contexts made while this is on share their objects with the one made before it (video_gl.c) */
void rf_nx_gl_share(int on);
/* The game's start: the processor at its fastest official clock (1785 MHz, the boost the Switch's own games load
   with), the GPU at the docked clock while docked; what was set is logged. rf_nx_clocks_restore puts the system's
   back (the game's end). */
void rf_nx_clocks(void);
void rf_nx_clocks_restore(void);
/* The 3DS's 4 GiB address space: reserved, with nothing behind it (Horizon commits no memory on first touch, and the
   homebrew menu started from the album has ~400 MB in all). rf_nx_guest_commit puts memory behind the parts the game
   is given (kernel.c k_add_region: its code, heap, linear heap and stack; rt_mem_commit), and rf_nx_guest_memory those
   it always has: VRAM, DSP RAM, the kernel's pages, the shared memory blocks'
   place above the stack. An address outside them is a crash, its address in the log. NULL when it cannot be done. */
uint8_t *rf_nx_guest_memory(size_t *size);
int rf_nx_guest_commit(uint32_t addr, size_t len);   /* 0 done (or there already), -1 no memory */
size_t rf_nx_fread(void *dst, size_t n, FILE *f);        /* fread and fwrite for places that may be the 3DS's memory: */
size_t rf_nx_fwrite(const void *src, size_t n, FILE *f); /* never handed to the system itself (nx.c) */
void rf_nx_cores_start(void);   /* PWR_NX_CORES, PWR_NX_CORE3 (nx.c) */
int rf_nx_guest_present(uint32_t addr);               /* 1 when memory is behind that address (reading it is safe) */
/* The game's end: the clocks put back and the whole program ended at once, its threads with it (back to the HOME
   menu). Does not return. */
void rf_nx_game_end(void);
/* The program started again by rf_nx_game_end, as the game's Restart and Open the launcher ask (`arg`: --direct,
   --launcher). The system starts the running application again: a HOME menu forwarder is this game; started from
   Sphaira or the homebrew menu, that comes back instead, and the next start takes the argument. */
void rf_nx_again(const char *arg);
/* 1 when the minus button is held as the program starts: the launcher in place of Skip the launcher */
int rf_nx_minus_held(void);
/* A [memory] line in the log: the heap (all of it, what malloc took from it and what it holds now), at `when` */
void rf_nx_memory_line(const char *when);
/* The memory this program may use and what it uses now, in bytes */
void rf_nx_memory(uint64_t *total, uint64_t *used);
/* The network (uds.c's local play): its sockets opened on first use, 1 when they are there. rf_nx_broadcast: the local
   network's broadcast address (network byte order), 1 when the Switch is connected to one */
int rf_nx_network(void);
int rf_nx_broadcast(uint32_t *address);
/* This thread's processor time in nanoseconds (svcGetInfo's thread ticks), 0 when unknown */
uint64_t rf_nx_thread_cpu_ns(void);
/* PWR_NX_SAMPLE=gx|main|game: where that thread's time goes (nx.c), called by each of them */
void rf_nx_sample_me(const char *name);
/* The crash report (the log's last lines: the exception, where, the calls), set up at the start */
void rf_nx_crash_report(void);
/* The system for the log's first lines: "Horizon <firmware>, Atmosphere <version>, <model>" */
void rf_nx_system_text(char *out, size_t n);
/* stderr and stdout into the log's writer thread (log.c): the Switch has no pipes. Writes go into a buffer that
   rf_nx_log_read takes them from (blocking; 0 once rf_nx_log_close was called and all is read). rf_nx_log_direct
   sends them straight to `fd` instead (the crash report's end, the program's). */
void rf_nx_log_capture(int stdout_too);
size_t rf_nx_log_read(char *buf, size_t n);
void rf_nx_log_direct(int fd);
/* Where an address is, for the crash report: "recomp-force.nro+0x1234" or "librf_aot.so+0x5678"; 0 when in neither */
int rf_nx_where(uintptr_t addr, char *out, size_t n);
/* The console's own font (its menus' one, a TrueType file in shared memory, there while the program runs); NULL without */
const void *rf_nx_font(size_t *size);
/* timegm (the C library has none) */
#include <time.h>
time_t rf_nx_timegm(struct tm *tm);

#ifdef __cplusplus
}
#endif
