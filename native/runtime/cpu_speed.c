/* SteamOS (a Steam Deck): what its Game Mode and its CPU policy cost this game, and the settings that take it back.
 *
 * - Game Mode's shading rate: SteamOS's gamescope session exports RADV_FORCE_VRS_CONFIG_FILE (Steam's "half rate
 *   shading" option, off unless the player turns it on), and with it set the Deck's driver (RADV) caches no pipelines:
 *   every pipeline was compiled again at every start (0.5 to 3 s each on the Deck), the 300 of a session kept 4 of its
 *   8 threads busy for minutes, and the game ran 20 to 30 FPS in its menus (2026-12-15, the user: "the performance on
 *   deck is abysmal"). Checked off-screen: with that variable alone the background pipeline build never finished in
 *   45 s; without it, 30 ms. The variables are cleared before anything loads the driver (launcher and game).
 * - The CPU's speed: under SteamOS's "powersave" governor a busy core runs at about 2.4 GHz, under "performance"
 *   about 3.5 (Twin Snakes' measures, its cpu_speed.cpp, the model of this). The game's GX thread is one core's work,
 *   so it is what limits a Deck. Setting [General] full_cpu_speed (on by default; the Display tab): the governor
 *   "performance" while the game runs, through steamosctl (SteamOS's own tool, no password), and back at exit.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) && !defined(__ANDROID__)
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#define RF_STEAMOS 1
#endif

static int vrs_cleared;   /* (logged once the log runs) */

/* first thing in main: before the launcher or the game makes a Vulkan instance */
void rf_steamos_env(void) {
#ifdef RF_STEAMOS
    if (getenv("RADV_FORCE_VRS_CONFIG_FILE") || getenv("RADV_FORCE_VRS")) {
        unsetenv("RADV_FORCE_VRS_CONFIG_FILE");
        unsetenv("RADV_FORCE_VRS");
        vrs_cleared = 1;
    }
#endif
}

#ifdef RF_STEAMOS
static const char *const kSteamosctl = "/usr/bin/steamosctl";
static char original[32];   /* the governor found at start while ours is set ("": nothing to give back) */

static void read_line(const char *path, char *out, size_t n) {
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
    size_t k = strlen(out);
    while (k && (out[k - 1] == '\n' || out[k - 1] == ' ')) out[--k] = 0;
}
static void governor(char *out, size_t n) { read_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", out, n); }

/* steamosctl set-cpu-scaling-governor <gov> (steamos-manager sets it for every core), without the AppImage's library
   path: the tool's own libraries only */
static int set_governor(const char *gov) {
    char **env = NULL; size_t n = 0;
    for (char **e = environ; *e; e++) n++;
    env = calloc(n + 1, sizeof *env);
    if (!env) return 0;
    size_t k = 0;
    for (char **e = environ; *e; e++)
        if (strncmp(*e, "LD_LIBRARY_PATH=", 16) && strncmp(*e, "LD_PRELOAD=", 11)) env[k++] = *e;
    char *argv[] = { (char *)kSteamosctl, (char *)"set-cpu-scaling-governor", (char *)gov, NULL };
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);   /* (its errors stay on stderr: the log) */
    pid_t pid = 0;
    const int err = posix_spawn(&pid, kSteamosctl, &fa, NULL, argv, env);
    posix_spawn_file_actions_destroy(&fa);
    free(env);
    if (err) { fprintf(stderr, "pc: CPU governor %s: steamosctl did not start (%s)\n", gov, strerror(err)); return 0; }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    char now[32]; governor(now, sizeof now);
    const int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0 && !strcmp(now, gov);
    if (!ok) fprintf(stderr, "pc: CPU governor %s: steamosctl failed (status %d; the governor now %s)\n", gov, st, now);
    return ok;
}
static void restore_at_exit(void) {
    if (!original[0]) return;
    if (set_governor(original)) fprintf(stderr, "pc: CPU governor back to %s\n", original);
    original[0] = 0;
}
#endif

/* 1 on SteamOS (steamosctl and a CPU governor there): the menu shows the setting */
int rf_cpu_speed_available(void) {
#ifdef RF_STEAMOS
    static int have = -1;
    if (have < 0) { char g[32]; governor(g, sizeof g); have = access(kSteamosctl, X_OK) == 0 && g[0]; }
    return have;
#else
    return 0;
#endif
}

/* the setting now (at start, and when the menu changes it) */
void rf_cpu_speed_apply(int on) {
#ifdef RF_STEAMOS
    if (!rf_cpu_speed_available()) return;
    char gov[32]; governor(gov, sizeof gov);
    if (on) {
        if (!strcmp(gov, "performance")) return;
        if (set_governor("performance")) {
            if (!original[0]) { snprintf(original, sizeof original, "%s", gov); atexit(restore_at_exit); }
            fprintf(stderr, "pc: CPU governor %s -> performance while the game runs (setting Full CPU speed)\n", gov);
        }
    } else if (original[0]) {
        if (set_governor(original)) { fprintf(stderr, "pc: CPU governor back to %s (setting Full CPU speed off)\n", original); original[0] = 0; }
    }
#else
    (void)on;
#endif
}

/* the game's start (its log running): what was found, then the setting */
void rf_cpu_speed_init(int on) {
#ifdef RF_STEAMOS
    if (vrs_cleared)
        fprintf(stderr, "pc: Game Mode's shading-rate option (RADV_FORCE_VRS_CONFIG_FILE) cleared for this game: with it the "
                        "driver caches no pipelines, and they were all compiled again at every start\n");
    char gov[32], epp[32], maxk[32];
    governor(gov, sizeof gov);
    read_line("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference", epp, sizeof epp);
    read_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", maxk, sizeof maxk);
    if (gov[0]) fprintf(stderr, "pc: CPU policy: governor %s, energy preference %s, highest clock %d MHz%s\n", gov, epp[0] ? epp : "-",
                        atoi(maxk) / 1000, rf_cpu_speed_available() ? " (SteamOS: setting Full CPU speed)" : "");
    rf_cpu_speed_apply(on);
#else
    (void)on; (void)vrs_cleared;
#endif
}
