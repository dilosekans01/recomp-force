// Federation Force: fixes to the game's own behavior, hooked into its code once it is loaded (ff_module_loaded).
// (A hook runs when the dispatcher enters that address: a call the recompiled code makes directly never reaches it.)
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <SDL.h>
#include "rf.h"
#include "cpu.h"
#include "rf/presentation.h"
#include "rf/amiibo.h"
#include "rf/cheats.h"
extern "C" {
#include "kernel.h"
#include "input.h"
int video_pad_sticks(float out[4]);   // video.c
void ff_view_tan(float* across, float* up);   // ff_screen.cpp
}

namespace {

using u32 = std::uint32_t;

bool Heap(u32 a) { return a >= 0x14000000u && a < 0x18000000u && k_region_state(a) != 0; }
bool Mapped(u32 a) { return a >= 0x00100000u && a < 0x18000000u && k_region_state(a) != 0; }   // (the game's code and data too)

// The sound library's "append a wave buffer to a voice" (0x3C4A18: r0 the voice, r1 the buffer; its only caller 0x3B37B8,
// `ldr r0, [r0, #0x68]; b 0x3C4A18`) sets the buffer's link (+0x14) to 0, then walks the voice's list (voice +0x30) to its
// tail and links the buffer there. A buffer appended while it is still in that list is linked to itself, and the next
// append walks that loop forever: the game freezes (k9 spinning at 0x3C4A70: the user's file select after 4 minutes and
// the title on 2026-11-24; 3 of 4 test runs from the quick save on 2026-11-25, where the guard below then cut 20 such
// loops in 45 s, some at the title). Hooks on 0x3B37B8 or 0x3C4A18 never ran (the recompiled code calls them directly),
// and the walk (0x3C4A64..0x3C4A80: `mov r0, r1; ldr r1, [r1, #0x14]; cmp r1, #0; bne`, r4 the voice) never comes back
// to the dispatcher either. The main thread can see it (ff_patches_tick, every tick, which goes on while the
// game is frozen): when the thread running the game's code is in that walk and its voice's list loops (Floyd's), the
// loop is cut where it closes (that buffer's link set to 0). The walk then reads the 0 and ends at that buffer, the
// append links the new buffer after it, and the game goes on after a hitch of a frame or so. Logged (20 at most).
// Why the game appends a buffer still listed (the DSP's emulation, dsp.c, not yet done with it?) is not known yet.
// The same loop also froze the game in the library's other walks of that list (2026-11-25, a test from the quick save:
// k9 at 0x3C4B38 after a minute): "release a voice's buffers" (0x3C4B14) and "is this buffer queued" (0x3C4AB4). Each
// walk below with the register holding its voice; each keeps the voice's lock (voice + 0x70) in another, a check that
// the registers are that walk's. (They are as saved: each walk follows a call, 0x2DF070, that has them written back.)
// The thread staying a second in other code of the library (0x3C4000..0x3C6000) is logged once a place, for the next one.
struct SoundWalk { u32 from, to, fn; int voice, lock; };
constexpr SoundWalk kSoundWalks[] = {
    {0x3C4A64, 0x3C4A80, 0x3C4A18, 4, 6},   // append a buffer: to the list's tail
    {0x3C4AD8, 0x3C4B04, 0x3C4AB4, 6, 5},   // is a buffer in the list
    {0x3C4B38, 0x3C4B48, 0x3C4B14, 4, 5},   // release them all (each marked done)
};
void SoundLoopGuard() {
    const CPU* r = k_running_cpu();
    {   // (a test, PWR_FF_SOUND_DIAG=1: what the running thread holds, each second it is in the walk)
        static int diag = -1; if (diag < 0) diag = std::getenv("PWR_FF_SOUND_DIAG") != nullptr;
        static u32 last;
        if (diag && r && SDL_GetTicks() - last > 1000) {
            last = SDL_GetTicks();
            std::fprintf(stderr, "sound diag: running pc %08x%s r0 %08x r1 %08x r4 %08x r5 %08x r6 %08x", r->r[15], r->thumb ? " Thumb" : "", r->r[0], r->r[1], r->r[4], r->r[5], r->r[6]);
            if (Mapped(r->r[4])) {
                u32 n = rd32(r->r[4] + 0x30);
                std::fprintf(stderr, "; list");
                for (int i = 0; i < 8 && n; i++) { std::fprintf(stderr, " %08x", n); n = Heap(n) ? rd32(n + 0x14) : 0; }
            }
            std::fprintf(stderr, "\n");
        }
    }
    if (!r || r->thumb) return;
    const u32 pc = r->r[15];
    const SoundWalk* walk = nullptr;
    for (const SoundWalk& w : kSoundWalks) if (pc >= w.from && pc <= w.to) walk = &w;
    {   // another place in the sound library the game's code stays at (a second at the same pc): logged once a place
        static u32 at, since, told[16]; static int ntold;
        const u32 now = SDL_GetTicks();
        if (pc != at) { at = pc; since = now; }
        else if (!walk && pc >= 0x3C4000 && pc < 0x3C6000 && now - since > 1000 && ntold < 16 && std::find(told, told + ntold, pc) == told + ntold) {
            told[ntold++] = pc;
            std::fprintf(stderr, "sound: the game's code has stayed at %08x (lr %08x) for a second: r0 %08x r1 %08x r4 %08x r5 %08x r6 %08x\n",
                         pc, r->r[14], r->r[0], r->r[1], r->r[4], r->r[5], r->r[6]);
        }
    }
    if (!walk) return;
    const u32 voice = r->r[walk->voice];
    if (!Mapped(voice) || r->r[walk->lock] != voice + 0x70) return;   // (the voice: in the game's data)
    auto next = [](u32 n) { return Heap(n) ? rd32(n + 0x14) : 0u; };
    const u32 head = rd32(voice + 0x30);
    u32 slow = head, fast = head;
    bool loop = false;
    for (int i = 0; i < 1 << 16 && fast; i++) {
        fast = next(next(fast)); slow = next(slow);
        if (fast && fast == slow) { loop = true; break; }
    }
    if (!loop) return;
    u32 start = head;   // where the loop closes: its first buffer, and the one linking back to it
    while (start != slow) { start = next(start); slow = next(slow); }
    u32 last = start;
    for (int i = 0; i < 1 << 16 && next(last) != start; i++) last = next(last);
    wr32(last + 0x14, 0);
    static unsigned cuts;   // (the first 20 logged, then every 100th with the count)
    if (++cuts <= 20 || cuts % 100 == 0)
        std::fprintf(stderr, "sound: voice %08x: its buffer list looped back to buffer %08x (from %08x) and the game's code was walking it "
                             "forever (0x%x); cut there (%u so far)\n", voice, start, last, walk->fn, cuts);
}

// The file select's cursor (2026-11-24, the user: down past the third profile "should go back to the top row as you page
// through them", not onto Reset Blacklist, which the single screen leaves out). Its navigation (0x53C2C8: r0 the
// screen, r2 the direction: 1 left, 2 right, 3 up, 4 down) keeps the focus at screen +0x30: 0-2 the profiles' rows,
// 3-5 their X (delete) buttons, 6 Reset Blacklist; down from the third row or its X goes to 6, up from the first row
// stays. Before it runs: down from the third row, its X or Reset Blacklist starts from -1 (the game's own +1 lands on
// the first row, with its focus change and sound), up from the first row or its X starts from 6 (which the game's code
// sends to the third row).
// The game reaches it through two thunks (0x53C440: r0 the screen; 0x53C45C, the one its input uses, a virtual call:
// r0 the screen + 0x14), which branch to it directly: the hooks are on those (calls go through the dispatcher there).
constexpr u32 kFileSelectNavigate = 0x53C440, kFileSelectNavigateVirtual = 0x53C45C;
void Navigate(u32 screen, u32 dir) {
    if (!Heap(screen)) return;
    const u32 at = rd32(screen + 0x30);
    if (dir == 4 && (at == 2 || at == 5 || at == 6)) wr32(screen + 0x30, 0xFFFFFFFFu);
    else if (dir == 3 && (at == 0 || at == 3)) wr32(screen + 0x30, 6);
}
void FileSelectNavigateHook(CPU* c) { Navigate(c->r[0], c->r[2]); }
void FileSelectNavigateVirtualHook(CPU* c) { Navigate(c->r[0] - 0x14, c->r[2]); }

// Set Preset's page turn made quick (2026-12-06, the user: "when I'm trying to move between the middle columns it isn't
// smooth like it is between column 1-2 or 3-4. going between 2-3 the controller hesitates"). Its four columns of
// messages are two pages; the cursor crossing between the middle two (its navigation 0x4B6958: the cell, column * 4 +
// row, at screen +0x1630; right from column 2 tail-calls the turn 0x4B6884, left from column 3 turns inline) plays one
// of two states of the screen's movie (screen +0x1624: its movie at +8, the movie's state list at movie + [movie +
// 0x44]: a count at +4, offsets at +0x14; a state's name hash at +0x24, start +0xC, length +0x10, time +0x14, rate
// +0x18: the timeline's step (0x2DCCB4) adds the frame's time times the rate) of 0.2 s, and takes no other move until
// it is over (its update, 0x4B6530: start + length > time). The single screen shows all four columns at once (the page
// itself is never seen: rf/anark_draw.cpp draws the rows as they were at rest), so the two states play 12 times as
// fast: over in a frame, the next press taken as at once as within a page. Hooked on the screen's focus methods (virtual
// calls, through the dispatcher: 0x4B6BC8 r0 the screen, 0x4B6CB8 r0 the screen + 0x14; r2 the direction), which call
// the navigation directly. PWR_FF_PRESET_TURN=1: the game's own speed (A/B).
constexpr u32 kPresetFocus = 0x4B6BC8, kPresetFocusVirtual = 0x4B6CB8;
constexpr u32 kTurnRight = 0x7EE96A5Bu, kTurnLeft = 0x5C857D6Eu;
void PresetTurnRate(u32 screen) {
    static int off = -1; if (off < 0) off = std::getenv("PWR_FF_PRESET_TURN") != nullptr;
    if (off || !Heap(screen)) return;
    const u32 handle = rd32(screen + 0x1624);
    if (!Heap(handle)) return;
    const u32 movie = rd32(handle + 8);
    if (!Heap(movie)) return;
    const u32 states = movie + rd32(movie + 0x44);
    if (!Heap(states)) return;
    const u32 n = rd8(states + 4);
    int set = 0;
    for (u32 i = 0; i < n && i < 16; i++) {
        const u32 st = states + rd32(states + 0x14 + 4 * i);
        if (!Heap(st)) continue;
        const u32 hash = rd32(st + 0x24);
        if (hash != kTurnRight && hash != kTurnLeft) continue;
        constexpr float kRate = 12.f;
        u32 bits; std::memcpy(&bits, &kRate, 4);
        if (rd32(st + 0x18) != bits) { wr32(st + 0x18, bits); set++; }
    }
    if (set) {
        static bool told;
        if (!told) { told = true; std::fprintf(stderr, "menu: Set Preset's page turn 12 times as fast (its two states, screen %08x)\n", screen); }
    }
}
// One press, one column (2026-12-14, Blast Ball's Set Preset: a press right from its second column came out on the fourth;
// the campaign's and the game's own speed the same): as the page turns, the game calls the focus method once with no
// direction (-1), and then takes the direction still held for a new press, some 50 ms after the first. That one is made
// no direction too; held on, the direction repeats after the game's usual time (about 240 ms). r2: 1 left, 2 right.
void PresetFocus(CPU* c, u32 screen) {
    constexpr u32 kNone = 0xFFFFFFFFu, kLeft = 1, kRight = 2, kSamePress = 120;   // (ms)
    static u32 crossed_dir = 0, crossed_at = 0; static bool none = false;
    const u32 dir = c->r[2], now = SDL_GetTicks();
    const bool lately = crossed_dir && now - crossed_at < kSamePress;
    static const bool trace = std::getenv("PWR_FF_PRESET_TRACE") != nullptr;   // (a test: each call)
    if (trace) std::fprintf(stderr, "preset: focus at %u ms, direction %d, cell %d%s\n", now, static_cast<int>(dir), Heap(screen) ? static_cast<int>(rd32(screen + 0x1630)) : -1,
                            none && lately && dir == crossed_dir ? " (the same press: left out)" : "");
    if (dir == kNone) { none = lately; return; }
    if (none && lately && dir == crossed_dir) { c->r[2] = kNone; crossed_dir = 0; none = false; return; }
    none = false; crossed_dir = 0;
    if (Heap(screen) && Heap(screen + 0x1630)) {
        const u32 column = rd32(screen + 0x1630) / 4;
        if ((dir == kRight && column == 1) || (dir == kLeft && column == 2)) { crossed_dir = dir; crossed_at = now; }
    }
    PresetTurnRate(screen);
}
void PresetFocusHook(CPU* c) { PresetFocus(c, c->r[0]); }
void PresetFocusVirtualHook(CPU* c) { PresetFocus(c, c->r[0] - 0x14); }

// The aim (2026-11-24, the user: "Strip out the motion controls ... we will use the right analog stick to aim like we
// have in metroid prime remastered recomp"): the game's own CONFIG B, which it offers when a Circle Pad Pro (the
// runtime's ir.c, always attached) or a New 3DS is there: the right circle pad (the right stick) aims freely, A or ZR
// fires, B or ZL jumps, L locks on; its tutorials say so ("Use ʤ(R) to aim the reticle"). CONFIG A, gyro aim while R
// is held, is never used: the runtime has no gyroscope yet (a later gyro option, a Steam Deck's, would leave this off).
//   the profile    *0x80DE70; its settings at +0x26E8 (filled from the save, 0x1E6544): +0x11 the layout (1 CONFIG B),
//                  +0x13 gyro aim when locked on, +0x14 invert y, +0x18 the aim's sensitivity; its one-time notices at
//                  +0x2C44: [0] and [1] "The aiming system uses triggered motion controls by default--Config A Gyro
//                  Aim" (0x1B061C shows it while 0 and sets it)
//   applied        0x1C1944 copies them into 0x810318: +0 gyro when locked on (CONFIG B only), +1 invert y, +2 the aim
//                  mode (0x59F760 toggles it: 2 gyro, 6 the right stick)
// Each frame (ff_compose): the layout CONFIG B, gyro when locked on off, the notice seen, the applied mode the right
// stick's. (Until 2026-12-13 the inversion was taken for the gyro's byte and cleared each frame: the game's own Invert
// never stayed on. With +1 set the right stick up looks down; with +0 set nothing changes in free aim.) PWR_FF_MOTION=1 leaves the game's own choice (a test).
constexpr u32 kProfile = 0x80DE70, kSettings = 0x26E8, kNotices = 0x2C44, kApplied = 0x810318;
constexpr u32 kModeGyro = 2, kModeStick = 6;
void Aim() {
    static int off = -1; if (off < 0) off = std::getenv("PWR_FF_MOTION") != nullptr;
    if (off) return;
    const u32 p = rd32(kProfile);
    if (Heap(p) && Heap(p + kNotices + 1)) {
        if (rd8(p + kSettings + 0x11) != 1) wr8(p + kSettings + 0x11, 1);
        if (rd8(p + kSettings + 0x13)) wr8(p + kSettings + 0x13, 0);
        if (!rd8(p + kNotices)) wr8(p + kNotices, 1);
        if (!rd8(p + kNotices + 1)) wr8(p + kNotices + 1, 1);
    }
    if (rd8(kApplied + 2) == kModeGyro) {
        wr8(kApplied + 2, kModeStick);
        static bool told;
        if (!told) { told = true; std::fprintf(stderr, "aim: the right stick aims (the game's CONFIG B), not the gyroscope\n"); }
    }
    if (rd8(kApplied)) wr8(kApplied, 0);
}

// The aim's speeds (2026-11-25, the user: the control stick "very finicky ... add sensitivity [settings]"; the Controls
// tab's Aiming). Measured with PWR_TEST_RSWEEP: the game turns the view at a base speed times the stick's tilt (past its
// dead zone, input.c), and past about 78% of tilt ramps, over a third of a second, up to a fast speed (0x324708: +0x138
// the ramp, to 0.5): 90 degrees a second times the tilt, then 240 at once: dead, then slow, then a lurch. The speeds are
// one of five presets (the profile's +0x18 picks a row of 0x7AC3F8: base, fast, base vertical, fast vertical, twice; from
// 50/180/50/100 to 150/330/150/170), which 0x1C1944 copies into four blocks of 8 floats for the game's aims (0x80F158,
// 0x80EFA4, 0x80F060, 0x80F0B4: +0 base, +4 base vertical, +8 fast, +0xC fast vertical, the same again at +0x10). Each
// frame those get the Aiming speeds, the fast ones the same (no lurch: input.c's curve gives fine aim near the middle and
// the full speed at full tilt). What the game wrote last is kept and put back with Original aiming.
constexpr u32 kAimBlocks[] = {0x80F158, 0x80EFA4, 0x80F060, 0x80F0B4};
void AimSpeeds() {
    namespace P = MSR::Presentation;
    // (Sticks as on a 3DS, the default since 2026-11-30: no dead zones of ours, the game's own aiming; input.c)
    const bool as_3ds = P::sticks_as_3ds.load(std::memory_order_relaxed);
    const bool original = as_3ds || P::aim_original.load(std::memory_order_relaxed);
    const float dzl = as_3ds ? 0.f : P::stick_deadzone_left.load(std::memory_order_relaxed), dzr = as_3ds ? 0.f : P::stick_deadzone_right.load(std::memory_order_relaxed);
    const float curve = P::aim_curve.load(std::memory_order_relaxed);
    input_set_sticks(dzl, dzr, curve, original, as_3ds);
    {   // the pad's sticks for the Controls tab's pictures (video.c: read from the pad, the settings having its events)
        float raw[4] = {};
        video_pad_sticks(raw);
        for (int i = 0; i < 4; i++) P::stick_raw[i].store(raw[i], std::memory_order_relaxed);
    }
    const float sx = std::clamp(P::aim_speed_x.load(std::memory_order_relaxed), 10.f, 720.f);
    const float sy = std::clamp(P::aim_speed_y.load(std::memory_order_relaxed), 10.f, 720.f);
    float kx, ky;   // (input.c: the stick brought within the game's working range, its speeds making up for it)
    input_aim_scale(&kx, &ky);
    const float ax = sx * kx, ay = sy * ky;
    const float ours[8] = {ax, ay, ax, ay, ax, ay, ax, ay};
    static float written[4][8], game[4][8];
    static bool wrote[4];
    for (int b = 0; b < 4; b++) {
        if (!Mapped(kAimBlocks[b])) return;
        float cur[8];
        for (u32 i = 0; i < 8; i++) { const u32 w = rd32(kAimBlocks[b] + 4 * i); std::memcpy(&cur[i], &w, 4); }
        if (!wrote[b] || std::memcmp(cur, written[b], sizeof cur) != 0) {   // the game's own (it wrote them since)
            std::memcpy(game[b], cur, sizeof cur);
            if (b == 0 && cur[0] > 0.f) std::fprintf(stderr, "aim: the game's aim speeds: %.0f degrees a second times the tilt (vertical %.0f), fast turn %.0f (%.0f)\n",
                                                     cur[0], cur[1], cur[2], cur[3]);
        }
        const float* want = original ? game[b] : ours;
        for (u32 i = 0; i < 8; i++) if (std::memcmp(&cur[i], &want[i], 4) != 0) { u32 w; std::memcpy(&w, &want[i], 4); wr32(kAimBlocks[b] + 4 * i, w); }
        std::memcpy(written[b], want, sizeof cur);
        wrote[b] = true;
    }
    static float told[7] = {-1.f};
    const float now[7] = {original ? 1.f : 0.f, sx, sy, curve, dzl, dzr, as_3ds ? 1.f : 0.f};
    if (std::memcmp(now, told, sizeof now) != 0) {
        std::memcpy(told, now, sizeof now);
        if (as_3ds) std::fprintf(stderr, "aim: the sticks as on a 3DS with a Circle Pad Pro (as Azahar gives them): no dead zones added, the game's own aiming (its speeds, dead zone and fast turn)\n");
        else if (original) std::fprintf(stderr, "aim: the game's own aiming (its speeds, dead zone and fast turn); dead zones %.0f%% / %.0f%%\n", dzl * 100.f, dzr * 100.f);
        else std::fprintf(stderr, "aim: the right stick turns the view up to %.0f degrees a second (vertically %.0f), curve %.1f; dead zones %.0f%% / %.0f%%\n",
                          sx, sy, curve, dzl * 100.f, dzr * 100.f);
    }
}

// The sticks in the game's text (with the aim above): CONFIG B's prompts name the Circle Pad Pro's pads as "ʤ(R)" or
// "(R)ʤ" (the right one: "Use ʤ(R) to aim the reticle", "(R)ʤ Free Aim") and "ʤ(L)" / "(L)ʤ" (the left: "(L)ʤ Move"),
// ʤ being the Circle Pad's icon. Those become one icon each: א (the C-Stick's, which nothing else uses on an old 3DS)
// for the right stick, ʤ for the left; ff_glyphs.cpp draws them as the sticks (L and R rings). "ʤ(L/R)" (left or right)
// stays. The other languages have their own letters or words for the sides (kSides). In the game's strings in memory (UTF-16, loaded with the language's text): the heap scanned a slice a frame,
// again and again (2 MB a frame: the 64 MB heap every ~half minute), each string shortened in place.
constexpr std::uint16_t kPad = 0x02A4, kCStick = 0x05D0;
constexpr u32 kHeapLo = 0x14000000u, kHeapHi = 0x18000000u;
#ifdef __SWITCH__
constexpr u32 kSlice = 512u << 10;   // (the heap every 2 s: 2 MB a frame, a character at a time, was 20% of a core, 2026-12-22)
#else
constexpr u32 kSlice = 2u << 20;
#endif
u32 scan_at = kHeapLo;
unsigned patched;
// at p: n characters from p+2*skip on moved down to p+2, the rest of the string after them, zeros after its end
void Shorten(u32 p, u32 drop) {
    u32 end = p + 2;
    for (int i = 0; i < 1024 && Heap(end) && rd16(end); i++) end += 2;   // its terminator
    for (u32 a = p + 2; a + 2 * drop <= end; a += 2) wr16(a, rd16(a + 2 * drop));
    for (u32 a = end - 2 * drop + 2; a <= end; a += 2) wr16(a, 0);
}
void Wrap() {   // the whole heap seen: from its start again (and what changed this time, logged)
    static unsigned told;
    if (patched != told) {
        std::fprintf(stderr, "text: %u mentions of the Circle Pad Pro's pads now name the sticks\n", patched - told);
        told = patched;
    }
    scan_at = kHeapLo;
}
// Whole strings said differently (2026-11-24, the briefing of the user's save still said the aim uses motion controls,
// CONFIG A, by default): a string whose first kHead characters have this hash is written over with `text` (never longer
// than it was; {tp:} or {vs:} its first tag). One for each language (the French and Spanish of both regions begin alike).
constexpr u32 kHead = 33;
struct Reword { u32 hash; const char16_t* text; };   // (\u05D0: the right stick's icon, a mouse's with the keyboard)
const Reword kRewords[] = {
    {0x7110A375u, u"{tp:0.03}Aim with \u05D0: Config B{p}{clr:FF9F00}Free Aim{/clr}. You can change the controls{p}in the {clr:FF9F00}Controls{/clr} menu.{/tp}"},
    {0x39139889u, u"{tp:0.03}Visez avec \u05D0 : Config B, {clr:FF9F00}vis\u00E9e{p}libre{/clr}. Vous pouvez changer les commandes{p}dans le menu des {clr:FF9F00}commandes{/clr}.{/tp}"},
    {0x8A880331u, u"{tp:0.03}Gezielt wird mit \u05D0: Schema B{p}{clr:FF9F00}Zielkorrektur{/clr}. Sie k\u00F6nnen die Steuerung{p}im Men\u00FC {clr:FF9F00}Steuerung{/clr} \u00E4ndern.{/tp}"},
    {0x6F7882AFu, u"{tp:0.03}Mira con \u05D0: Config. B{p}{clr:FF9F00}Mira libera{/clr}. Puoi cambiare i comandi{p}dal menu {clr:FF9F00}Comandi{/clr}.{/tp}"},
    {0xED1D57C3u, u"{tp:0.03}Apunta con \u05D0 ({clr:FF9F00}mirilla{/clr}).{p}Puedes cambiar los controles{p}en el men\u00FA de {clr:FF9F00}controles{/clr}.{/tp}"},
    {0x6E961663u, u"{vs:16}{tp:0.07}{rb}照準{/rb}{rt}しょうじゅん{/rt}は\u05D0で{rb}操作{/rb}{rt}そうさ{/rt}する。{p}タイプ Bの{clr:FF9F00}フリーエイム{/clr}だ。{p}"
                  u"{clr:FF9F00}コントロール{/clr}で{rb}設定{/rb}{rt}せってい{/rt}を{rb}変更{/rb}{rt}へんこう{/rt}できる。{/tp}{/vs}"},
};
// How the game's texts say which Circle Pad, after its icon (a space between or not): right and left in each language
struct Side { const char16_t* word; bool right; };
const Side kSides[] = {
    {u"(R)", true}, {u"(L)", false},                          // English, German, Japanese
    {u"(D)", true}, {u"(G)", false}, {u"(S)", false}, {u"(I)", false},   // French, Italian, Spanish: D right, G, S, I left
    {u"dcho.", true}, {u"izdo.", false}, {u"(derecho)", true}, {u"(izquierdo)", false},   // the European Spanish
};
// The game's memory from *at on: *at moved up to its start (kHeapHi: none left); its end returned. To the page: past the
// end of an allocation there is nothing on the Switch, and the check of every 64 KB alone crashed there (2026-12-22).
u32 HeapFrom(u32* at) {
    std::uint32_t base[256], size[256], state[256];
    const int n = k_region_list(base, size, state, 256);
    u32 start = kHeapHi, end;
    for (int i = 0; i < n; i++) if (size[i] && base[i] + size[i] > *at) start = std::min(start, std::max(base[i], *at));
    *at = end = start;
    for (bool more = start < kHeapHi; more;) {   // the allocations that go on where the last one ended
        more = false;
        for (int i = 0; i < n; i++) if (base[i] <= end && base[i] + size[i] > end) { end = base[i] + size[i]; more = true; }
    }
    return std::min(end, kHeapHi);
}
bool RewordAt(u32 a, u32 stop) {
    if (a + 2 * kHead > stop) return false;
    const u32 hash = ff_text_hash(a, kHead);
    for (const Reword& r : kRewords) {
        if (r.hash != hash) continue;
        u32 old = 0;
        while (old < 1024 && Heap(a + 2 * old) && rd16(a + 2 * old)) old++;
        const u32 n = static_cast<u32>(std::char_traits<char16_t>::length(r.text));
        if (n > old) continue;
        for (u32 k = 0; k < n; k++) wr16(a + 2 * k, static_cast<std::uint16_t>(r.text[k]));
        for (u32 k = n; k <= old; k++) wr16(a + 2 * k, 0);
        return true;
    }
    return false;
}
// at a, the Circle Pad's icon: the words after it that say which one (kSides), and it as that stick's icon
bool SideAt(u32 a, u32 stop) {
    const u32 space = a + 4 <= stop && rd16(a + 2) == ' ' ? 1 : 0;
    for (const Side& s : kSides) {
        u32 n = 0;
        for (u32 p = a + 2 + 2 * space; s.word[n] && p + 2 <= stop && rd16(p) == s.word[n]; p += 2) n++;
        if (s.word[n]) continue;
        wr16(a, s.right ? kCStick : kPad);
        Shorten(a, space + n);
        return true;
    }
    return false;
}
void Sticks() {
    const u32 stop = HeapFrom(&scan_at);   // (where the memory given to the game ends: a string may go on past the slice)
    if (scan_at >= kHeapHi) { Wrap(); return; }
    const u32 end = std::min(stop, scan_at + kSlice);
    const auto c = [](u32 a) { return static_cast<std::uint16_t>(rd16(a)); };
    for (u32 a = scan_at; a < end && a + 8 <= stop; a += 2) {
#ifdef __aarch64__
        // (eight characters at a time while none of them starts one of these)
        while (!(a & 15) && a + 16 <= end) {
            const uint16x8_t x = vld1q_u16(reinterpret_cast<const std::uint16_t*>(g_mem + a));
            const uint16x8_t hit = vorrq_u16(vorrq_u16(vceqq_u16(x, vdupq_n_u16(kPad)), vceqq_u16(x, vdupq_n_u16('('))), vceqq_u16(x, vdupq_n_u16('{')));
            if (vmaxvq_u16(hit)) break;
            a += 16;
        }
        if (a >= end || a + 8 > stop) break;
#endif
        if (c(a) == kPad && SideAt(a, stop)) {   // ʤ(R) ʤ(L)
            patched++;
        } else if (c(a) == '(' && (c(a + 2) == 'R' || c(a + 2) == 'L') && c(a + 4) == ')' && c(a + 6) == kPad) {   // (R)ʤ (L)ʤ
            wr16(a, c(a + 2) == 'R' ? kCStick : kPad); Shorten(a, 3); patched++;
        } else if (c(a) == '{' && (c(a + 2) == 't' || c(a + 2) == 'v') && RewordAt(a, stop)) {
            patched++;
        }
    }
    scan_at = end;
    if (scan_at >= kHeapHi) Wrap();
}

// The Cheats page (2026-12-10, the user: "add a cheat that keeps mission time at 0. infinite ammo. infinite health"),
// found on the user's mission save:
// - health: the player's controller (r0 of its update, 0x32802C) + 0x44 is its health (vtable 0x7EA5F8): +0xCC now, +0xD0
//   its most (99); written 50, the HUD showed 50 and half its bar. Kept at its most each update.
// - AUX ammo: the controller + 0x764 (vtable 0x7DCDA8) + 0x94 (vtable 0x7D74F8) holds a map of the kinds carried, a tree
//   (+0x44 its root; a node: +0 left, +4 right, +0xC its kind (a byte), +0x10 how many); 0x564EB4 (r0 that holder, r1 the
//   kind used) takes one off and tells the HUD, which drops a kind at 0 at once (a refill the next frame came too late:
//   the slot was gone). So one is added as it begins and the count put back as it was at the next update (a MOD's chance
//   can spare the shot).
// - the mission's time: a float seconds at +0x24 of the mission's HUD state, added to in its update (0x60C9E0: r0 it, s0
//   the frame's time) and copied there to the whole seconds the pause menu and results read ([0x80F5F8] + 0x34, whose
//   object this one's +8 is). Set to 0 as the update begins.
u32 FindAmmoNode(u32 holder, u32 kind) {   // the map's node for a kind (0: none)
    u32 node = rd32(holder + 0x44);
    for (int i = 0; i < 64 && Heap(node); ++i) {
        const u32 k = rd8(node + 0xC);
        if (k == kind) return node;
        node = rd32(node + (kind < k ? 0 : 4));
    }
    return 0;
}
u32 ammo_node, ammo_count;   // the kind just used and its count before (put back at the next update)
// The Missile Key is carried as AUX ammo (2026-12-13, the user: "im firing the missile key at the door but it's not
// unlocking?"): the cheat gave it back as it left, and the shield door, which opens once it is spent, stayed shut. The only
// such kind: the game's own MODs that can spare a shot leave it out too (0x564EF8).
constexpr u32 kMissileKey = 0x14;
void AmmoSpendHook(CPU* c) {
    static const bool trace = std::getenv("PWR_FF_AMMO_TRACE") != nullptr;   // (a test)
    if (trace) std::fprintf(stderr, "cheats: AUX ammo used: holder %08x (%08x), kind %u, cheat %s\n", c->r[0],
                            Heap(c->r[0]) ? rd32(c->r[0]) : 0u, c->r[1],
                            (MSR::Cheats::enabled.load() & MSR::Cheats::InfiniteMissiles) ? "on" : "off");
    if (!(MSR::Cheats::enabled.load(std::memory_order_relaxed) & MSR::Cheats::InfiniteMissiles)) return;
    const u32 holder = c->r[0];
    if (!Heap(holder) || rd32(holder) != 0x7D74F8u) return;
    u32 kind = c->r[1] & 0xFF;
    if (kind == kMissileKey) return;   // (spent as the game means it: kept, it never opened its door)
    if (kind == 0x11) kind = 0x10;   // (as the game stores them)
    else if (kind == 0xF) kind = 0xE;
    const u32 node = FindAmmoNode(holder, kind);
    if (!node) return;
    const u32 count = rd32(node + 0x10);
    if (count == 0 || count > 99) return;
    ammo_node = node;
    ammo_count = count;
    wr32(node + 0x10, count + 1);
}
constexpr u32 kAmmoSpend = 0x564EB4;   // (kinds 0 and 1 return at once)
u32 test_player_health;   // (PWR_FF_TEST_HEALTH=kill spares it)
void CheatsPlayer(u32 p) {
    const u32 on = MSR::Cheats::enabled.load(std::memory_order_relaxed);
    if (Heap(p) && Heap(rd32(p + 0x44))) test_player_health = rd32(p + 0x44);
    if (ammo_node) {   // (the spend hook's: as it was)
        if (Heap(ammo_node) && rd32(ammo_node + 0x10) > ammo_count) wr32(ammo_node + 0x10, ammo_count);
        ammo_node = 0;
    }
    if (!(on & MSR::Cheats::InfiniteEnergy) || !Heap(p)) return;
    const u32 h = rd32(p + 0x44);
    if (Heap(h) && rd32(h) == 0x7EA5F8u) {
        const u32 most = rd32(h + 0xD0);
        if (most > 0 && most < 100000 && rd32(h + 0xCC) < most) wr32(h + 0xCC, most);
    }
}
void MissionClockHook(CPU* c) {
    if (!(MSR::Cheats::enabled.load(std::memory_order_relaxed) & MSR::Cheats::MissionTime)) return;
    const u32 m = c->r[0];
    if (Heap(m) && rd32(m + 8) == rd32(0x80F5F8)) wr32(m + 0x24, 0);   // (0.0f)
}
constexpr u32 kMissionClock = 0x60C9E0;

// The mouse aims (2026-12-13, the user: "build in mouse aiming. use metroid prime recomp as a guide for how the mouse and
// keyboard should behave"): as PrimeRecomp's, it turns and tilts the view itself, 0.044 degrees a count at sensitivity 1,
// with none of the stick's dead zone, easing or fast turn. The game's own aiming does it, so what limits the stick limits
// the mouse (cutscenes, a shooting stand's range, how far up and down one looks): it is given, as it samples the right
// stick, the tilt that turns the view by what the mouse moved.
//   the sample   0x327BC8 (r5 the player's controller, s18 the frame's time) asks its input object (virtual calls) for
//                the right stick's x (0x30758C, back to 0x327C60) and y (0x307598, back to 0x327C8C), and eases
//                controller +0x8C, +0x90 (the last sample) toward them; the sample before is at +0xAC, +0xB0
//   free aim     0x324708 (states 1, 2, 9...; the same sum in 0x32CC14): turn = x * lerp(block[4], block[6], t), tilt =
//                y |y| * lerp(block[5], block[7], t) degrees a second, times a factor ([[[+0x48] + 0x14] + 0x104] +
//                0xC4), cut to whole 65536ths of a turn each frame; block = 0x80F158, or with +0x1D4 set the slow speeds
//                15 .. 90 and 10 .. 50; t = +0x138 / 0.5, the fast turn's ramp, which the frame's time is added to while
//                x^2 + y^2 > 0.6 and taken from else. Under x^2 + y^2 = 0.005 it does nothing, unless it was turning
//                (+0x13C) and the sample changed by 0.1 or more.
//   locked on    state 3 (+0x81), 0x325248: the stick's place is the reticle's, 0.7 across and 0.4 down of half the view
//                at full tilt around the target (within a circle), which it eases to. So there the mouse moves a point
//                about in that circle, from the middle as a lock begins, and the stick is where that point is: the
//                reticle goes across the scene as far as the same motion turns free aim (the view's field of view,
//                ff_screen.cpp ff_view_tan), at once (its place, +0x498 and +0x49C, set too: the easing, an eighth of the
//                way a frame, is the stick's), but for the moment after a shot that the game holds it (+0x494 over 0).
// What is cut off in a frame (under a 65536th of a turn) is kept for the next.
constexpr u32 kStickX = 0x30758C, kStickY = 0x307598, kStickXBack = 0x327C60, kStickYBack = 0x327C8C;
constexpr u32 kAimBlock = 0x80F158;
constexpr float kReticleX = .7f, kReticleY = 2.f / 3.f;   // (locked on: the reticle's place at full tilt, of half the view)
constexpr float kMouseDegrees = 0.044f;   // (a count, at sensitivity 1: PrimeRecomp's)
float RdF(u32 a) { const u32 b = rd32(a); float v; std::memcpy(&v, &b, 4); return v; }
void WrF(u32 a, float v) { u32 b; std::memcpy(&b, &v, 4); wr32(a, b); }
struct MouseLook { bool on = false, was = false; float x = 0, y = 0, rest_x = 0, rest_y = 0, lock_x = 0, lock_y = 0; } look;
// n whole steps (65536ths of a turn) as the speed that gives them in a frame of dt (half a step more: it is cut)
float StepSpeed(int n, float dt, float factor) { return n ? (static_cast<float>(n) + (n > 0 ? .5f : -.5f)) * 360.f / 65536.f / dt / factor : 0.f; }
void MouseSample(u32 p, float dt) {
    namespace P = MSR::Presentation;
    look.was = look.on;
    look.on = false;
    static const bool trace = std::getenv("PWR_FF_MOUSE_TRACE") != nullptr;   // (a test: asked and done, the sums each second)
    static long long asked[2], done[2]; static int frames, off_frames; static float next_told; static int want[2], tilt_before;
    if (trace) {
        const int tilt = static_cast<std::int16_t>(rd16(p + 0xFA));
        if (look.was) {
            const int got[2] = {-static_cast<std::int16_t>(rd16(p + 0x102)), tilt_before - tilt};
            for (int i = 0; i < 2; i++) { asked[i] += want[i]; done[i] += got[i]; }
            frames++; off_frames += got[0] != want[0] || got[1] != want[1];
        }
        want[0] = want[1] = 0; tilt_before = tilt;
        next_told += dt;
        if (next_told >= 1.f) {
            next_told = 0;
            if (frames) std::fprintf(stderr, "mouse: state %u: %d frames moved, across asked %lld done %lld, up asked %lld done %lld (65536ths of a turn), %d frames off; tilt %d; lock %.2f %.2f reticle %.3f %.3f timer %.3f\n",
                                     rd8(p + 0x81), frames, asked[0], done[0], asked[1], done[1], off_frames, tilt, look.lock_x, look.lock_y, RdF(p + 0x498), RdF(p + 0x49C), RdF(p + 0x494));
            asked[0] = asked[1] = done[0] = done[1] = 0; frames = off_frames = 0;
        }
    }
    if (!(dt > 0.f)) return;   // (a sample that takes no time: the game sets up)
    float dx = 0, dy = 0;
    const bool moved = input_look_take(&dx, &dy) != 0;
    if (P::mouse_invert.load(std::memory_order_relaxed)) dy = -dy;
    const float deg = kMouseDegrees * std::clamp(P::mouse_sens.load(std::memory_order_relaxed), .1f, 10.f);
    const bool inverted = rd8(kApplied + 1) != 0;   // (the game's own vertical inversion, for the stick: undone)
    if (rd8(p + 0x81) == 3) {
        look.rest_x = look.rest_y = 0;
        float pad[4] = {};
        video_pad_sticks(pad);
        if (moved) {
            float tx = 1.f, ty = 1.f;
            ff_view_tan(&tx, &ty);
            const float turn = deg * 3.14159265f / 180.f;
            look.lock_x += dx * turn / (tx * kReticleX); look.lock_y -= dy * turn / (ty * kReticleY);
            const float m = std::hypot(look.lock_x, look.lock_y);
            if (m > 1.f) { look.lock_x /= m; look.lock_y /= m; }
        } else if (std::hypot(pad[2], pad[3]) > .25f) look.lock_x = look.lock_y = 0;   // (the pad's stick: its own place)
        if (look.lock_x == 0.f && look.lock_y == 0.f) return;
        look.on = true;
        look.x = look.lock_x; look.y = inverted ? -look.lock_y : look.lock_y;
        if (!(RdF(p + 0x494) > 0.f)) { WrF(p + 0x498, look.lock_x * kReticleX); WrF(p + 0x49C, look.lock_y * kReticleY); }
        return;
    }
    look.lock_x = look.lock_y = 0;
    if (!moved) return;
    look.rest_x += dx * deg * 65536.f / 360.f; look.rest_y -= dy * deg * 65536.f / 360.f;   // (right, up)
    const int nx = static_cast<int>(look.rest_x), ny = static_cast<int>(look.rest_y);
    look.rest_x -= static_cast<float>(nx); look.rest_y -= static_cast<float>(ny);
    if (!nx && !ny) return;
    float factor = 1.f;
    if (const u32 a = rd32(p + 0x48); Heap(a)) if (const u32 b = rd32(a + 0x14); Heap(b)) if (const u32 c = rd32(b + 0x104); Heap(c)) factor = RdF(c + 0xC4);
    if (!(factor > .01f && factor < 100.f)) factor = 1.f;
    const bool slow = rd8(p + 0x1D4) != 0;
    const float x = StepSpeed(nx, dt, factor) / std::max(slow ? 15.f : RdF(kAimBlock + 0x10), 1.f);
    const float yy = StepSpeed(ny, dt, factor) / std::max(slow ? 10.f : RdF(kAimBlock + 0x14), 1.f);
    look.on = true;
    look.x = x;
    look.y = (yy < 0.f) != inverted ? -std::sqrt(std::fabs(yy)) : std::sqrt(std::fabs(yy));
    WrF(p + 0x138, -dt);          // the ramp: 0 once the frame's time is added, the base speeds alone
    wr8(p + 0x13C, 1);            // turning, and the sample before far from this one: no least tilt
    WrF(p + 0xAC, x + 4.f);
    want[0] = nx; want[1] = ny;
}
// Blast Ball's Mech (2026-12-14, the user said yes to the mouse aiming there too): it aims with its own code.
//   its update   0x530CE4 (a virtual call: r0 the Mech, s0 the frame's time, times +0x50 while the Mech's flag
//                [Mech - (u16 +4)] + 0x84 has 4 set) keeps the sample before (+0x5C.. copied to +0x7C..), then 0x5307C4
//                asks the same input object for the right stick (x back to 0x53081C, y back to 0x530830; r4 the Mech)
//                and keeps it as it is at +0x64, +0x68 (no easing)
//   the turn     0x52E8A0: yaw +0x9C -= x * lerp(block[4], block[6], t), pitch +0x9E -= y |y| * lerp(block[5], block[7],
//                t) (the other way with the game's Invert on), degrees a second, times the frame's time and a factor
//                ([[[+0x30] + 0x14] + 0xC0] + 0x8C), cut to whole 65536ths of a turn; block 0x80EFA4 (160, 100, 360,
//                100 twice), [0..3] and x |x| for the turn too when the New 3DS byte (0x810B48) is 0; t = +0xCC / 0.5
//                (1.4), the frame's time added while x^2 + y^2 > 0.6 (0.98) and taken off else. Under x^2 + y^2 = 0.005
//                (0.01) nothing, unless it was turning (+0xD0) and the sample moved by 0.1 or more (+0x84, +0x88: the
//                sample before). The pitch is kept in its range after.
// So the mouse gives it, as for the campaign's player, the tilt that turns by the whole steps it moved.
constexpr u32 kMechUpdate = 0x530CE4, kMechXBack = 0x53081C, kMechYBack = 0x530830, kMechBlock = 0x80EFA4, kNew3ds = 0x810B48;
struct { u32 mech = 0; float dt = 0; } mech;
void MechUpdateHook(CPU* c) {
    const u32 m = c->r[0];
    if (!Heap(m)) return;
    float dt; std::memcpy(&dt, &c->s[0], 4);
    if (const u32 f = m - rd16(m + 4) + 0x84; Heap(f) && (rd8(f) & 4)) { const float k = RdF(m + 0x50); if (k > 0.f && k < 10.f) dt *= k; }
    mech.mech = m; mech.dt = dt;
}
void MechSample(u32 m, float dt) {
    namespace P = MSR::Presentation;
    look.was = look.on;
    look.on = false;
    static const bool trace = std::getenv("PWR_FF_MOUSE_TRACE") != nullptr;   // (a test: asked and done, the sums each second)
    static long long asked[2], done[2]; static int frames, off_frames; static float next_told; static int want[2], yaw_before, pitch_before;
    if (trace) {
        const int yaw = static_cast<std::int16_t>(rd16(m + 0x9C)), pitch = static_cast<std::int16_t>(rd16(m + 0x9E));
        if (look.was) {
            const int got[2] = {static_cast<std::int16_t>(yaw_before - yaw), static_cast<std::int16_t>(pitch_before - pitch)};
            for (int i = 0; i < 2; i++) { asked[i] += want[i]; done[i] += got[i]; }
            frames++; off_frames += got[0] != want[0] || got[1] != want[1];
        }
        want[0] = want[1] = 0; yaw_before = yaw; pitch_before = pitch;
        next_told += dt;
        if (next_told >= 1.f) {
            next_told = 0;
            if (frames) std::fprintf(stderr, "mouse: Blast Ball's Mech, state %u: %d frames moved, across asked %lld done %lld, up asked %lld done %lld (65536ths of a turn), %d frames off; pitch %d\n",
                                     rd8(m + 0x55), frames, asked[0], done[0], asked[1], done[1], off_frames, pitch);
            asked[0] = asked[1] = done[0] = done[1] = 0; frames = off_frames = 0;
        }
    }
    if (!(dt > 0.f)) return;
    float dx = 0, dy = 0;
    if (!input_look_take(&dx, &dy)) return;
    if (P::mouse_invert.load(std::memory_order_relaxed)) dy = -dy;
    const float deg = kMouseDegrees * std::clamp(P::mouse_sens.load(std::memory_order_relaxed), .1f, 10.f);
    look.rest_x += dx * deg * 65536.f / 360.f; look.rest_y -= dy * deg * 65536.f / 360.f;   // (right, up)
    const int nx = static_cast<int>(look.rest_x), ny = static_cast<int>(look.rest_y);
    look.rest_x -= static_cast<float>(nx); look.rest_y -= static_cast<float>(ny);
    if (!nx && !ny) return;
    float factor = 1.f;
    if (const u32 a = rd32(m + 0x30); Heap(a)) if (const u32 b = rd32(a + 0x14); Heap(b)) if (const u32 d = rd32(b + 0xC0); Heap(d)) factor = RdF(d + 0x8C);
    if (!(factor > .01f && factor < 100.f)) factor = 1.f;
    const bool n3ds = static_cast<std::int8_t>(rd8(kNew3ds)) != 0;
    const bool inverted = rd8(kApplied + 1) != 0;   // (the game's own vertical inversion, for the stick: undone)
    const auto root = [](float v) { return v < 0.f ? -std::sqrt(-v) : std::sqrt(v); };
    const float xx = StepSpeed(nx, dt, factor) / std::max(RdF(kMechBlock + (n3ds ? 0x10 : 0)), 1.f);
    const float yy = StepSpeed(ny, dt, factor) / std::max(RdF(kMechBlock + (n3ds ? 0x14 : 4)), 1.f);
    look.on = true;
    look.x = n3ds ? xx : root(xx);
    look.y = inverted ? -root(yy) : root(yy);
    WrF(m + 0xCC, -dt);          // the ramp: 0 once the frame's time is added, the base speeds alone
    wr8(m + 0xD0, 1);            // turning, and the sample before far from this one: no least tilt
    WrF(m + 0x84, look.x + 4.f);
    want[0] = nx; want[1] = ny;
}
void MechStick(CPU* c, int axis) {
    const u32 m = c->r[4];
    if (!Heap(m)) return;
    if (!axis) MechSample(m, m == mech.mech ? mech.dt : 0.f);
    if (!look.on) return;
    const float v = axis ? look.y : look.x;
    std::memcpy(&c->s[0], &v, 4);
    c->r[15] = c->r[14];   // (the getter is not run)
}
// the getters (x first): what the mouse asks for instead of the stick, with nothing to ease from
void StickHook(CPU* c, int axis) {
    const u32 p = c->r[5];
    if (c->r[14] == (axis ? kMechYBack : kMechXBack)) { MechStick(c, axis); return; }
    {   // PWR_FF_STICK_CALLERS=1 (a test): each other caller of the getters once, with r0 and r5
        static const bool on = std::getenv("PWR_FF_STICK_CALLERS") != nullptr;
        static u32 seen[32]; static int nseen;
        if (on && c->r[14] != kStickXBack && c->r[14] != kStickYBack) {
            bool dup = false; for (int i = 0; i < nseen; i++) dup |= seen[i] == c->r[14];
            if (!dup && nseen < 32) { seen[nseen++] = c->r[14]; std::fprintf(stderr, "stick: %c getter called from %08x (r0 %08x r4 %08x r5 %08x r6 %08x)\n", axis ? 'y' : 'x', c->r[14], c->r[0], c->r[4], c->r[5], c->r[6]); }
        }
    }
    if (c->r[14] != (axis ? kStickYBack : kStickXBack) || !Heap(p)) return;
    if (!axis) { float dt; std::memcpy(&dt, &c->s[18], 4); MouseSample(p, dt); }
    if (!look.on) {
        if (look.was) WrF(p + 0x8C + 4 * static_cast<u32>(axis), 0.f);   // (the mouse stopped: nor does its last tilt fade out)
        return;
    }
    const float v = axis ? look.y : look.x;
    WrF(p + 0x8C + 4 * static_cast<u32>(axis), v);
    std::memcpy(&c->s[0], &v, 4);
    c->r[15] = c->r[14];   // (the getter is not run)
}
void StickXHook(CPU* c) { StickHook(c, 0); }
void StickYHook(CPU* c) { StickHook(c, 1); }

// PWR_FF_AIM_TRACE=1 (a test): the player's controller each second, as its update starts (0x32802C, a virtual call:
// r0 the controller): its state (+0x81: 0x325B38 switches on it), its sticks as last sampled (+0x84 left x, y, +0x8C
// right x, y; 0x327BC8) and the applied aim mode.
constexpr u32 kPlayerUpdate = 0x32802C;
extern "C" void rt_watch_set(uint32_t lo, uint32_t hi);   // interp_full.c (a test)
extern "C" void rt_interp_all_now(void);                    // dispatch.cpp (a test)
void PlayerUpdateHook(CPU* c) {
    CheatsPlayer(c->r[0]);
    static const bool trace = std::getenv("PWR_FF_AIM_TRACE") || std::getenv("PWR_FF_AIM_WATCH") || std::getenv("PWR_FF_AIM_UNLOCK");
    if (!trace) return;
    {   // PWR_FF_AIM_WATCH=1 (a test): once the player is in state 2, who reads its turn command (+0x100..+0x106): the
        // watch on it and all code interpreted from then on (this hook then no longer runs)
        static int on = -1; if (on < 0) on = std::getenv("PWR_FF_AIM_WATCH") != nullptr;
        if (on == 1 && Heap(c->r[0]) && rd8(c->r[0] + 0x81) == 2) {
            on = 2;
            std::fprintf(stderr, "aim: watching player %08x +0x100..+0x106, all code interpreted from now on\n", c->r[0]);
            rt_watch_set(c->r[0] + 0x100, c->r[0] + 0x106);
            rt_interp_all_now();
        }
    }
    {   // PWR_FF_AIM_UNLOCK=1 (a test): the player's turning limit off (+0x4F3: 0x323394 clamps the yaw on a stand)
        static int unlock = -1; if (unlock < 0) unlock = std::getenv("PWR_FF_AIM_UNLOCK") != nullptr;
        if (unlock && Heap(c->r[0]) && rd8(c->r[0] + 0x4f3)) wr8(c->r[0] + 0x4f3, 0);
    }
    static u32 last;
    static int every = -1; if (every < 0) { const char* e = std::getenv("PWR_FF_AIM_TRACE"); every = e && std::atoi(e) > 1 ? std::atoi(e) : 1000; }
    const u32 now = SDL_GetTicks();
    if (now - last < static_cast<u32>(every)) return;   // (PWR_FF_AIM_TRACE=250: every 250 ms)
    last = now;
    const u32 p = c->r[0];
    if (!Heap(p)) return;
    {   // the game's input object (global 0x828FE8: +8, +0xC the right stick after its dead zone and clamp, 0x331C1C) and
        // the Circle Pad Pro's calibrated stick (0x8F6928)
        const u32 g = rd32(0x828FE8);
        const u32 o = Heap(g) ? g : 0x828FE8;
        float r[2]; for (int i = 0; i < 2; i++) { const u32 b = rd32(o + 8 + 4 * static_cast<u32>(i)); std::memcpy(&r[i], &b, 4); }
        std::fprintf(stderr, "aim: input object %08x right %.3f %.3f; CPP stick %d %d; turn +100 %d +102 %d +104 %d +106 %d; pitch +fa %d\n", o, r[0], r[1],
                     static_cast<int>(static_cast<std::int16_t>(rd16(0x8F6928))), static_cast<int>(static_cast<std::int16_t>(rd16(0x8F692A))),
                     static_cast<int>(static_cast<std::int16_t>(rd16(p + 0x100))), static_cast<int>(static_cast<std::int16_t>(rd16(p + 0x102))),
                     static_cast<int>(static_cast<std::int16_t>(rd16(p + 0x104))), static_cast<int>(static_cast<std::int16_t>(rd16(p + 0x106))),
                     static_cast<int>(static_cast<std::int16_t>(rd16(p + 0xfa))));
    }
    float ax[4];
    for (int i = 0; i < 4; i++) { const u32 b = rd32(p + 0x84 + 4 * static_cast<u32>(i)); std::memcpy(&ax[i], &b, 4); }
    const u32 rb = rd32(p + 0x138); float ramp; std::memcpy(&ramp, &rb, 4);
    const u32 ctl = rd32(p + 0x44);
    std::fprintf(stderr, "aim: player %08x state %u, left %.3f %.3f, right %.3f %.3f, mode %u; angles +102 %04x +104 %04x, ramp %.3f, +13c %u, +1d4 %d, +18e %u; "
                 "limit +4f3 %u +4f4 %u center %04x range %04x; control mode %u\n",
                 p, rd8(p + 0x81), ax[0], ax[1], ax[2], ax[3], rd8(kApplied + 2), rd16(p + 0x102), rd16(p + 0x104), ramp, rd8(p + 0x13c),
                 static_cast<int>(static_cast<std::int8_t>(rd8(p + 0x1d4))), rd8(p + 0x18e), rd8(p + 0x4f3), rd8(p + 0x4f4), rd16(p + 0x108),
                 rd16(p + 0x10a), Heap(ctl) ? rd8(ctl + 0xe4) : 255u);
}

}  // namespace

// Each tick of the main loop (main.c, 2026-12-02): the sound loop's guard, not with the presented frames as before. Two
// test runs that day froze for good in it at the file select and the briefing (k9 at 0x3C4A70): the picture had stopped
// being presented then (2040 frames shown, then none), so the guard never ran.
extern "C" int ff_mouse_aim_on(void) { return MSR::Presentation::mouse_aim.load(std::memory_order_relaxed) ? 1 : 0; }   // video.c
extern "C" int g_samus_returns;   // main.c
extern "C" void ff_patches_tick(void) { if (!g_samus_returns) SoundLoopGuard(); }
extern "C" void ff_patches_frame(void) {
    // Not before the game's memory exists: the launcher draws its frames through the same presenter (ff_compose), and
    // Sticks reading the game's controller settings at 0x80DE70 crashed it on a Steam Deck the moment its controller
    // was found (2026-12-15; g_mem is made only when Play starts the game, main.c)
    if (!g_mem) return;
    {   // PWR_WATCH_AT=<s>:<hex lo>-<hex hi> (a test, after a state load): from that run time, who reads or writes those
        // bytes, with all the game's code interpreted from then on (slow)
        static int state = -1; static double at; static u32 lo, hi;
        if (state < 0) {
            state = 0;
            if (const char* e = std::getenv("PWR_WATCH_AT")) {
                char* x; at = std::strtod(e, &x);
                if (*x == ':') { lo = static_cast<u32>(std::strtoul(x + 1, &x, 16)); hi = *x == '-' ? static_cast<u32>(std::strtoul(x + 1, nullptr, 16)) : lo + 4; state = 1; }
            }
        }
        if (state == 1 && SDL_GetTicks() / 1000.0 >= at) {
            state = 2;
            std::fprintf(stderr, "watch: %08x..%08x from now on, all code interpreted\n", lo, hi);
            rt_watch_set(lo, hi);
            rt_interp_all_now();
        }
    }
    {   // PWR_POKE=<s>:<hex addr>=<hex word>[,<hex addr>=<hex word>...] (a test): those words written once, at that run time
        static int state = -1; static double at; static const char* list;
        if (state < 0) { list = std::getenv("PWR_POKE"); state = 0; if (list) { char* x; at = std::strtod(list, &x); if (*x == ':') { list = x + 1; state = 1; } } }
        if (state == 1 && SDL_GetTicks() / 1000.0 >= at) {
            state = 2;
            for (const char* p = list; *p;) {
                char* x; const u32 a = static_cast<u32>(std::strtoul(p, &x, 16));
                if (*x != '=') break;
                const u32 v = static_cast<u32>(std::strtoul(x + 1, &x, 16));
                if (Heap(a) || (a >= 0x800000u && a < 0x900000u)) { wr32(a, v); std::fprintf(stderr, "poke: %08x = %08x\n", a, v); }
                p = *x == ',' ? x + 1 : x;
            }
        }
    }
    {   // PWR_FF_TEST_HEALTH=1 (a test, 2026-12-11: to reach a mission's end screens from a state): every health (vtable
        // 0x7EA5F8) kept at its most, the allies', the enemies' too; =kill: every one but the player's set to 0 instead.
        // The heap searched for them every 2 s.
        static int on = -1; static double next; static std::vector<u32> found;
        if (on < 0) { const char* e = std::getenv("PWR_FF_TEST_HEALTH"); on = !e ? 0 : std::strcmp(e, "kill") ? 1 : 2; }
        if (on && SDL_GetTicks() / 1000.0 >= next) {
            next = SDL_GetTicks() / 1000.0 + 2.0;
            found.clear();
            for (u32 a = kHeapLo; a < kHeapHi; a += 4) {
                if ((a & 0xFFF) == 0 && !Heap(a)) { a += 0xFFC; continue; }
                if (rd32(a) == 0x7EA5F8u) found.push_back(a);
            }
            std::fprintf(stderr, "test: %zu healths kept at their most\n", found.size());
        }
        for (const u32 h : found) {
            if (!Heap(h) || rd32(h) != 0x7EA5F8u) continue;
            const u32 most = rd32(h + 0xD0);
            if (on == 2) { if (h != test_player_health && rd32(h + 0xCC) > 0 && most < 100000) wr32(h + 0xCC, 0); continue; }
            if (most > 0 && most < 100000 && rd32(h + 0xCC) < most) wr32(h + 0xCC, most);
        }
    }
    Aim();
    AimSpeeds();
    static int off = -1; if (off < 0) off = std::getenv("PWR_FF_MOTION") != nullptr;
    if (!off) Sticks();
}

// The amiibo rewards (rf/amiibo.h): the two Paint Jobs screens ask whether a paint job is owned through two small
// reads, 0x1E878C (the campaign's: the byte at obj + 0x0A + id, 0 owned) and 0x1E8798 (Blast Ball's: the word at
// obj + 0x84 + 4 * id, 0 not owned, which also hides it from its list). For a paint job of a figure switched on that
// the save does not own, the read is pointed at one it does own (the campaign's: any id whose byte is 0, Unpainted
// first; Blast Ball's: any whose word is 1, else id -1, which reads 2, what a scan stores), so it reads as owned. Not
// for the save writers' reads (0x1E4F10 and 0x1E50F8: the save keeps what it has), nor for other objects.
constexpr u32 kGame = 0x80DE70, kPaintOwned = 0x1E878C, kBlastBallOwned = 0x1E8798;
constexpr u32 kPaintSaveWriter = 0x1E4F14, kBlastBallSaveWriter = 0x1E50FC;   // (their reads' return addresses)
bool AmiiboPaintJob(int id, bool blast_ball) {
    const unsigned on = MSR::Amiibo::enabled.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < MSR::Amiibo::Figures.size(); i++)
        if (((on >> i) & 1) && (blast_ball ? MSR::Amiibo::Figures[i].blast_ball : MSR::Amiibo::Figures[i].paint_job) == id) return true;
    return false;
}
void AmiiboTold(int id, bool blast_ball) {
    static unsigned long long told[2];
    if (id < 0 || id >= 64 || (told[blast_ball] >> id) & 1) return;
    told[blast_ball] |= 1ull << id;
    std::fprintf(stderr, "amiibo: %s paint job %#x read as owned (an amiibo switched on)\n", blast_ball ? "Blast Ball's" : "the campaign's", id);
}
void PaintOwnedHook(CPU* c) {   // (obj, id): the campaign's
    const u32 game = rd32(kGame);
    if (!game || c->r[0] != game + 0x2F00 || c->r[14] == kPaintSaveWriter) return;
    const int id = static_cast<int8_t>(c->r[1]);
    if (id < 0 || id >= 0x37 || rd8(c->r[0] + 0x0A + static_cast<u32>(id)) == 0 || !AmiiboPaintJob(id, false)) return;
    for (u32 j = 0; j < 0x37; j++)
        if (rd8(c->r[0] + 0x0A + j) == 0) { c->r[1] = j; AmiiboTold(id, false); return; }
}
void BlastBallOwnedHook(CPU* c) {   // (obj, id): Blast Ball's
    const u32 game = rd32(kGame);
    if (!game || c->r[0] != game + 0x3140 || c->r[14] == kBlastBallSaveWriter) return;
    const int id = static_cast<int>(c->r[1]);
    if (id < 0 || id >= 0x34 || rd32(c->r[0] + 0x84 + 4u * static_cast<u32>(id)) != 0 || !AmiiboPaintJob(id, true)) return;
    u32 to = 0xFFFFFFFFu;
    for (u32 j = 0; j < 0x34; j++)
        if (rd32(c->r[0] + 0x84 + 4u * j) == 1) { to = j; break; }
    c->r[1] = to;
    AmiiboTold(id, true);
}

// PWR_FF_TIME_TRACE=1 (a test): each call of the game's "a text shows this time" (0x333ADC: text, flags, seconds in
// s0), its caller and the seconds, once per caller and second
void TimeTextHook(CPU* c) {
    float v; std::memcpy(&v, &c->s[0], 4);
    static u32 last_lr; static int last_s = -1;
    if (c->r[14] == last_lr && static_cast<int>(v) == last_s) return;
    last_lr = c->r[14]; last_s = static_cast<int>(v);
    std::fprintf(stderr, "timetext: from %08x, %.3f s, text %08x, flags %08x\n", c->r[14], v, c->r[0], c->r[1]);
}
extern "C" void ff_patches_module_loaded(void) {
    if (std::getenv("PWR_FF_TIME_TRACE") && !rt_add_call_hook(0x333ADC, TimeTextHook)) std::fprintf(stderr, "patches: no room for the time trace\n");
    if (!rt_add_call_hook(kPaintOwned, PaintOwnedHook) || !rt_add_call_hook(kBlastBallOwned, BlastBallOwnedHook))
        std::fprintf(stderr, "patches: no room for the amiibo rewards' hooks\n");
    // (the player's update: the cheats; the aim trace's tests too)
    if (!rt_add_call_hook(kStickX, StickXHook) || !rt_add_call_hook(kStickY, StickYHook) || !rt_add_call_hook(kMechUpdate, MechUpdateHook))
        std::fprintf(stderr, "patches: no room for the mouse's aiming\n");
    if (!rt_add_call_hook(kPlayerUpdate, PlayerUpdateHook)) std::fprintf(stderr, "patches: no room for the player's cheats\n");
    if (!rt_add_call_hook(kAmmoSpend, AmmoSpendHook)) std::fprintf(stderr, "patches: no room for the AUX ammo's cheat\n");
    if (!rt_add_call_hook(kMissionClock, MissionClockHook)) std::fprintf(stderr, "patches: no room for the mission clock's cheat\n");
    if (!rt_add_call_hook(kFileSelectNavigate, FileSelectNavigateHook) || !rt_add_call_hook(kFileSelectNavigateVirtual, FileSelectNavigateVirtualHook))
        std::fprintf(stderr, "patches: no room for the file select's hooks\n");
    if (!rt_add_call_hook(kPresetFocus, PresetFocusHook) || !rt_add_call_hook(kPresetFocusVirtual, PresetFocusVirtualHook))
        std::fprintf(stderr, "patches: no room for Set Preset's hooks\n");
}
