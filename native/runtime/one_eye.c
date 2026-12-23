/* One eye drawn instead of two (2026-12-22). Samus Returns draws its top screen for both eyes every frame, 3D slider at 0 or
   not: every draw into the left eye's target and again into the right's, its glow, full-screen effects and scan-out copy
   too. Without stereoscopic 3D both pictures are the same and nobody sees the right one, yet it was half of a Switch's GPU
   time and most of half of its GX thread's.

   The right eye cannot just be left out: the eyes feed each other's effects (the left's glow pass reads the copy of the
   right's picture, and the other way round). But as both pictures are the same at every step, whatever the game reads from
   the right eye's target can come from the left's.

   Nothing is known here of the game's addresses. The eyes' targets are the sources of the copies to the left and right
   framebuffers the game shows. Each draw into them is summed up in a number (its vertices, matrices and state); a frame in
   which both eyes had the same numbers in the same order is an even one. After EVEN of them in a row the right eye's draws
   are left out, and compared with the left's all the same: at the first that is not the same, both eyes are drawn again
   from the next frame on.

   All of it on the GX worker, but one_eye_shown. PWR_BOTH_EYES=1: off. PWR_EYE_CHECK=1 (a test): everything of a draw is
   compared, nothing left out, a line for each frame that was not even. */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu.h"
#include "one_eye.h"

#define EVEN 4        /* even frames in a row before the right eye is left out */
#define MOST 2048     /* draws of an eye in a frame; more: both are drawn */

static _Atomic uint32_t shown[2][4];   /* the framebuffers shown lately: the left eye's, the right's */
void one_eye_shown(uint32_t left, uint32_t right) {
    if (!left || !right || left == right) return;
    const uint32_t a[2] = { left, right };
    for (int e = 0; e < 2; e++) {
        static unsigned at[2]; int known = 0;
        for (int i = 0; i < 4; i++) if (atomic_load_explicit(&shown[!e][i], memory_order_relaxed) == a[e]) atomic_store_explicit(&shown[!e][i], 0, memory_order_relaxed);   /* (the other eye's before: a new scene lays its framebuffers out anew) */
        for (int i = 0; i < 4; i++) known |= atomic_load_explicit(&shown[e][i], memory_order_relaxed) == a[e];
        if (!known) atomic_store_explicit(&shown[e][at[e]++ % 4], a[e], memory_order_relaxed);
    }
}
static int shows(int e, uint32_t out) { for (int i = 0; i < 4; i++) if (out && atomic_load_explicit(&shown[e][i], memory_order_relaxed) == out) return 1; return 0; }

static uint32_t eye[2], eye_size;       /* the targets: left, right; their bytes */
uint64_t one_eye_part[4]; static uint64_t part[2][MOST][3];
static uint64_t sig[2][MOST]; static unsigned n[2]; static int left_shown;   /* the left eye's picture is copied to the screen */
static int even, skipping, broken;
static unsigned long long left_out, frames_one, frames_both, frames_odd;

static int used(void) {   /* here at all: on the Switch (PWR_BOTH_EYES=1: not), elsewhere with PWR_ONE_EYE=1; or the test */
    static int on = -1;
    if (on < 0) {
#ifdef __SWITCH__
        on = getenv("PWR_BOTH_EYES") == NULL;
#else
        on = getenv("PWR_ONE_EYE") != NULL;
#endif
        on |= one_eye_check();
    }
    return on;
}
static int wanted(void) { return used() && !video_stereo(); }
int one_eye_check(void) { static int on = -1; if (on < 0) on = getenv("PWR_EYE_CHECK") != NULL; return on; }
void one_eye_reset(void) { eye[0] = eye[1] = 0; n[0] = n[1] = 0; left_shown = 0; even = skipping = broken = 0; }

/* the frame's end: both eyes copied to their framebuffers */
static void frame_done(void) {
    int same = !broken && n[0] == n[1] && n[0] && n[0] <= MOST;
    unsigned first = 0;
    if (same) for (; first < n[0] && sig[0][first] == sig[1][first]; first++) {}
    if (same && first < n[0]) same = 0;
    if (skipping) frames_one++; else frames_both++;
    if (!same) {
        frames_odd++;
        static unsigned told; if (one_eye_check() || told < 20 || frames_odd % 300 == 0) { told++; fprintf(stderr, "eyes: a frame's two were not the same: %u and %u draws, the first different one %u (its %s)%s%s\n", n[0], n[1], first,
            first >= n[0] || first >= MOST ? "-" : part[0][first][0] != part[1][first][0] ? "state" : part[0][first][1] != part[1][first][1] ? "constants" : part[0][first][2] != part[1][first][2] ? "vertices" : "other registers", broken ? " (the right eye's target used as a texture)" : "", skipping ? "; both are drawn again" : ""); }
        even = 0; skipping = 0;
    } else if (++even >= EVEN && !skipping && wanted() && !one_eye_check()) {
        skipping = 1;
        static unsigned told; if (told < 20) { told++; fprintf(stderr, "eyes: %u draws an eye, the same %d frames in a row: the right eye (%08x) left out, the left's picture (%08x) in its place\n", n[0], EVEN, eye[1], eye[0]); }
    }
    if (skipping && !wanted()) skipping = 0;
    n[0] = n[1] = 0; left_shown = 0; broken = 0;
    static unsigned long long last; const unsigned long long all = frames_one + frames_both;
    if (all - last >= 600) { last = all; fprintf(stderr, "eyes: %llu frames with one eye drawn, %llu with both, %llu not even; %llu draws left out\n", frames_one, frames_both, frames_odd, left_out); }
}

int one_eye_of(uint32_t target, uint32_t w, uint32_t h) { return used() && w == 240 && h == 400 && eye[1] && (target == eye[0] || target == eye[1]); }
int one_eye_draw(uint32_t target, uint64_t s) {
    const int e = target == eye[1];
    if (!e && left_shown) return 0;   /* (after its copy to the screen: not of the picture) */
    if (n[e] < MOST) { sig[e][n[e]] = s; memcpy(part[e][n[e]], one_eye_part, sizeof part[0][0]); }
    n[e]++;
    if (!e || !skipping) return 0;
    left_out++;
    return 1;
}
void one_eye_texture(uint32_t addr) {   /* (a draw's texture: the right eye's target itself, not a copy of it) */
    if (eye[1] && addr >= eye[1] && addr < eye[1] + eye_size) broken = 1;
}

uint32_t one_eye_source(uint32_t in, uint32_t out, uint32_t w, uint32_t h, int *nothing) {
    *nothing = 0;
    if (!used()) return in;
    const int e = shows(0, out) ? 0 : shows(1, out) ? 1 : -1;
    if (e >= 0 && w == 240 && h == 400) {
        if (eye[e] != in) { const uint32_t other = eye[!e]; one_eye_reset(); eye[e] = in; if (other != in) eye[!e] = other; eye_size = w * h * 4;
            static unsigned told; if (eye[0] && eye[1] && told < 30) { told++; fprintf(stderr, "eyes: drawn into %08x and %08x\n", eye[0], eye[1]); }
            return in; }
        const int skip = e && skipping;
        /* a frame ends with the right eye's copy, after the left's. One eye's alone (a loading screen): begun anew, or every
           frame from there on would end at the wrong copy */
        if (!e && left_shown) { even = skipping = broken = 0; n[0] = n[1] = 0; }
        else if (!e) left_shown = 1;
        else if (left_shown) frame_done();
        else { even = skipping = broken = 0; n[0] = n[1] = 0; }
        if (skip) { *nothing = 1; return eye[0]; }
        return in;
    }
    if (skipping && in >= eye[1] && in < eye[1] + eye_size) return eye[0] + (in - eye[1]);
    return in;
}
