// Metroid Prime: Federation Force on one screen. The top screen is the view; what the touch screen shows decides the
// rest, read from its pixels on every presented frame:
//   - the HUD in play (the area map in its middle, drawn in orange): the view fills the window's height at the top
//     screen's 5:3 (never stretched), with the map keyed into the view's bottom-left corner
//   - the title (its touch screen holds the START button alone): the view alone; A or START begins, as on the 3DS
//   - a menu (the cyan outlines of the game's buttons: the file select, the pause menu and its dialogs): drawn on the top
//     screen by the game's own draws (pica.c pica_overlay_transfer: the touch screen's lists run again into the top
//     screen's color buffer, centered at its own shape), where the mouse touches it; the view alone otherwise
//   - nothing to show (cutscenes and briefings: the touch screen's frame alone): the view alone
// The player brings the whole touch screen up in play with T or the pad's right stick click (its icons: the map's
// modes, the objectives, chat). A state counts once it has held for 3 frames and 80 ms, so a screen passing through
// (a fade, a page sliding in) does not flip the layout; the layout eases between states in 0.25 s.
// compositor.cpp's rf_* entry points come here when the game is not Samus Returns (g_samus_returns).
#include "rf.h"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>
#include "cpu.h"
#include "rf/presentation.h"
extern "C" {
#include "gpu.h"
uint32_t pica_texel(uint32_t addr, int fmt, int w, int x, int y);   // pica_sw.c: one texel as RGBA8 (alpha in the top byte)
}

namespace {

namespace P = MSR::Presentation;

enum class Shown { Blank, Hud, Menu, Title };
const char* const kShownName[] = {"nothing (the view alone)", "the HUD (the map over the view)", "a menu (drawn on the top screen)",
                                  "the title's START (the view alone)"};

struct Box {
    float x, y, w, h;
};

Box Lerp(const Box& a, const Box& b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.w + (b.w - a.w) * t, a.h + (b.h - a.h) * t};
}

struct State {
    Shown shown = Shown::Blank;          // the state in effect (the view alone until the touch screen says more)
    Shown candidate = Shown::Blank;      // the one the pixels read now, until it has held
    int candidate_frames = 0;
    double candidate_since = 0.0;
    bool touch = false;                  // the player's toggle: the whole touch screen in play
    float side = 0.f;                    // 0 the view alone, 1 both screens side by side (eased)
    float map = 0.f;                     // the HUD map's opacity (eased)
    double last = -1.0;
    std::vector<RfQuad> quads;
    // the last layout as fractions of the window it was made for (rf_single_layout scales them to its own)
    Box top_f{0, 0, 1, 1}, panel_f{0, 0, 0, 0};
    bool panel_on = false;
} s;

// The touch screen's menus on the top screen (pica.c, on the GX thread): on while a menu shows, in the single layout.
// Only their pieces are drawn there (the 2026-11-24 user: "like msr2ds ... the profile screen should have the 3 profile
// rows ... the box from the lower screen does not appear"), each by the game's own draw of it, without a card behind
// (the user, later that day: "i don't think we need the background"; pica.c's overlay_card stays for a backing if one
// is wanted), as large as fits against the view's right edge, centered up and down: the file select's "Profile Info"
// on the left stays in view (ff_overlay_layout).
// Color buffers: 240 x 400 (the touch screen's 240 x 320), x up from the screen's BOTTOM, y in from its RIGHT edge.
std::atomic<bool> menu_on_top{false};
constexpr float kMenuMargin = 8.f;
// where the touch screen went in the top screen's color buffer, for the mouse (ff_compose): scale across and along it,
// offset; written on the GX thread, read when composing
std::atomic<float> menu_sx{0.f}, menu_sy{0.f}, menu_x0{0.f}, menu_y0{0.f};

// The wider view (2026-11-24, the user: "render the top screen and widescreen and ultrawide screen resolutions"): the
// top screen takes the window's aspect, from the 3DS's 5:3 up to 16:9 with the Widescreen setting and 32:9 with
// Ultrawide (as msr2ds's view does). The game draws it itself: its cameras are set up with their aspect times wide_k
// (PerspectiveHook), so it renders and culls the wider view into the 400 x 240 screen, which the view stretches back.
// Its 2D (no depth test; not its effects drawn in 3D without it, nor the draws sampling its copy of the screen, such as
// the charge shot's lens) is squeezed back by 1 / wide_k in the renderer (pica_sw.c pica_top_ui), at its own shape, and
// so is the menu drawn on the top screen (ff_overlay_place). wide_k only changes the cameras the game sets up after it
// changes (at a scene's start): it follows the window at the title and between scenes.
constexpr float kNative = 400.f / 240.f;
std::atomic<float> wide_k{1.f};
float ViewAspect(float ww, float wh) {
    if (!rf_single() || !P::widescreen.load(std::memory_order_relaxed) || ww <= 0.f || wh <= 0.f) return kNative;
    const float hi = P::ultrawide.load(std::memory_order_relaxed) ? 32.f / 9.f : 16.f / 9.f;
    return std::clamp(ww / wh, kNative, hi);
}
// the aspect the cameras were last set up with (the view shows that, whatever the window does meanwhile)
std::atomic<float> camera_k{1.f};
std::atomic<bool> camera_set{false};   // the game has set up a camera of the top screen's in this session

// The touch screen's pixels (320 x 240 RGBA rows, top-down), every other pixel of its middle: the area map's orange,
// or the cyan outlines of the menus' buttons. Measured 2026-11-23 on the title, the file select, the pause menu, its
// "exit the game?" dialog (cyan 1000-1900 of the middle's pixels), the training's HUD (orange ~3100, cyan 182: the
// icons) and the cutscenes and briefings (0 and 0).
// The title's touch screen is the START button alone (cyan only in rows 70..120: 441 of the samples, none elsewhere),
// the file select's buttons run down the whole screen (28..70: 56-168, 170..212: 107).
Shown Classify(const uint8_t* px) {
    int orange = 0, cyan = 0, cyan_band = 0;
    for (int y = 28; y < 212; y += 2) {
        for (int x = 40; x < 280; x += 2) {
            const uint8_t* p = px + (static_cast<size_t>(y) * 320 + x) * 4;
            const int r = p[0], g = p[1], b = p[2];
            if (r > 180 && g > 60 && g < 170 && b < 80) ++orange;
            else if (b > 170 && g > 150 && r < 140) { ++cyan; if (y >= 70 && y < 120) ++cyan_band; }
        }
    }
    // the area map: ~775 of the samples (a quarter of the pixels) in training, with ~45 cyan (its icons); the file
    // select's profile badges are orange too, and read as a HUD for a few frames as they slide in, among its buttons'
    // cyan (~375)
    if (orange > 300 && cyan * 3 < orange) return Shown::Hud;
    if (cyan_band > 125 && cyan - cyan_band < 20) return Shown::Title;
    if (cyan > 125) return Shown::Menu;
    return Shown::Blank;
}

// The top screen alone at the view's aspect (the 3DS's 400 x 240 times camera_k across), as large as the window allows
Box Full(float ww, float wh) {
    const float vw = 400.f * camera_k.load(std::memory_order_relaxed);
    const float k = std::min(ww / vw, wh / 240.f);
    return {(ww - vw * k) * .5f, (wh - 240.f * k) * .5f, vw * k, 240.f * k};
}

// Both screens side by side (a gap of 8 of the 3DS's pixels), as large as the window allows
void Side(float ww, float wh, Box& top, Box& panel) {
    const float vw = 400.f * camera_k.load(std::memory_order_relaxed), cw = vw + 8.f + 320.f;
    const float k = std::min(ww / cw, wh / 240.f), x0 = (ww - cw * k) * .5f, y0 = (wh - 240.f * k) * .5f;
    top = {x0, y0, vw * k, 240.f * k};
    panel = {x0 + (vw + 8.f) * k, y0, 320.f * k, 240.f * k};
}

// 0x27A240 sets up a camera (this, kind, fov, aspect, near, far...; the four after `this` in r1-r3 and on the stack, as
// floats in core registers): the game's cameras for the top screen take its view's 400 / 240 (0x274F6C works it out
// from the view's size), the touch screen's 320 / 240. The top screen's are widened (their field of view across, the
// height's kept), so the game draws and culls the wider view. Found 2026-11-24 from the camera block at 0x8C6394 (fov,
// aspect, near, far) by a watch on the interpreter.
constexpr uint32_t kSetPerspective = 0x27A240;
void PerspectiveHook(CPU* c) {
    float a;
    std::memcpy(&a, &c->r[3], 4);
    {   // PWR_FF_CAM_TRACE=1 (a test): each camera set up (this, kind, fov, aspect, the caller)
        static const bool trace = std::getenv("PWR_FF_CAM_TRACE") != nullptr;
        if (trace) { float fov; std::memcpy(&fov, &c->r[2], 4); std::fprintf(stderr, "camera: %08x kind %u fov %.4f aspect %.4f lr %08x\n", c->r[0], c->r[1], fov, a, c->r[14]); }
    }
    if (!(std::fabs(a - kNative) < 1e-3f)) return;
    const float k = wide_k.load(std::memory_order_relaxed);
    camera_k.store(k, std::memory_order_relaxed);
    camera_set.store(true, std::memory_order_relaxed);
    static float told = 0.f;
    if (k != told) { told = k; std::fprintf(stderr, "screen: the game's cameras set up for a view of %.3f:1 (the 3DS's 5:3 times %.3f)\n", a * k, k); }
    if (k == 1.f) return;
    a *= k;
    std::memcpy(&c->r[3], &a, 4);
}

// Cameras that keep their width (2026-12-09, the lobby at 21:9: its four pads cut off at the view's bottom, the picture
// the 5:3 one enlarged): an animated camera whose own field of view is not marked as vertical (its node's byte +0xD0 not
// 1) gets one from it each frame, 0x513084..0x513120: 2 atan(tan(fov / 2) * r / aspect), the aspect the camera's (the
// widened one), so a wider view saw no more across and less up and down. At the atan (0x5795D8, called from 0x513114:
// its argument in s0, the camera's aspect still in s18) the aspect is taken as the 3DS's again: the height as on the 3DS,
// the width the view's. PWR_FF_WIDE_FOV=0 (A/B): as the game does it.
constexpr uint32_t kAtan = 0x5795D8, kFovFromWidth = 0x513118;
void FovFromWidthHook(CPU* c) {
    if (c->r[14] != kFovFromWidth) return;
    static const bool off = std::getenv("PWR_FF_WIDE_FOV") && std::getenv("PWR_FF_WIDE_FOV")[0] == '0';
    if (off) return;
    float x, aspect;
    std::memcpy(&x, &c->s[0], 4); std::memcpy(&aspect, &c->s[18], 4);
    if (!(aspect > kNative * 1.001f) || !(aspect < kNative * 4.f)) return;
    x *= aspect / kNative;
    std::memcpy(&c->s[0], &x, 4);
    static bool told; if (!told) { told = true; std::fprintf(stderr, "screen: a camera that keeps its width (the lobby's): its height kept as on the 3DS, the view wider (aspect %.3f)\n", aspect); }
}

// The field of view (2026-12-10, the user: "there needs to be an FOV slider that allows me to zoom out"): in a mission
// the world's camera builds its projection each frame with 0x548788 (r0 the matrix, s0 the field of view up and down in
// radians: play's 1.0472, 60 degrees; s1 the aspect, s2 near (0.95), s3 far (900); called from 0x301B94); the
// cockpit's has its own (near 0.25, far 1.2, called from 0x463FEC: kept, so the cockpit stays as it is), and so do the
// title's (near 0.2, far 15000) and the small pictures drawn first (from 0x282028, 0x28E72C, 0x28E7EC).
// The world's (only the call from 0x301B94, 2026-12-11) gets the Display page's field of view in play and under the pause
// menu: the game's own widened by tan(want / 2) / tan(60 degrees / 2), so another field of view of the game's (a zoom)
// widens by as much. The game culls with that projection too. PWR_FF_FOV_TRACE=1: each kind of projection built (and
// every 2 s).
// The arm cannon is drawn with the world's projection too (its own shader program, 0x0BB, last in the 3D pass, its
// AUX ammo's hologram just before), so it shrank as the view widened; it keeps the game's size (2026-12-11, the user:
// "like the arm canon, the mech cockpit shouldn't change size perspective with the fov slider"): ff_arm_gain gives the
// renderers (pica_vk.c, pica_gl.c) the gain to scale it back by in clip space, and the effects near it (by depth, in
// the vertex shader). Checked at 60/70/100 degrees on the user's M01 state. PWR_FF_ARM_FOV=1: as the world (A/B).
// Blast Ball's Mech builds the world's from 0x3017F8 (2026-12-14, the user: "the hud settings from the main game don't
// seem to carry over to blastball"; its own 51 degrees, 0.8901, near 0.95, far 900): the same, its aspect the view's and
// the Display page's field of view, widened from its own as above.
double NowS();
std::atomic<bool> play_view{false};   // play's view: the HUD in a mission, or a menu brought up from it (the pause menu)
constexpr uint32_t kPerspective = 0x548788, kWorldProjection = 0x301B94, kBlastProjection = 0x3017F8;
std::atomic<float> fov_gain{1.f};   // how much the world's projection was widened by this frame (1: not)
std::atomic<uint32_t> world_matrix{0};   // where the world camera keeps its projection (camera + 0x80)

// Culling with a margin (2026-12-11, the user: "when you turn left and right edges of the screen seem to cull"): the
// game culls each frame with frustum planes built (0x4D63C8, a jump to 0x3DB0E4; r0 the planes, r1 the matrix) from the
// world camera's view times its projection (0x4AC7B0..0x4AC7E4: the projection copied 0x80 before that product), but it
// draws with the camera a step behind: turning, the edge the view turns away from lost the pieces that had just left the
// culling's view (a strip of sky down that edge; at the game's 60 degrees too, wider views show more of it). The product
// handed to the plane builder is widened across and up by kCullMargin (its rows for clip x and y, the matrix stored by
// columns), so the culling looks a little past the view's edges; the drawn picture, aim and lock-on keep the camera's
// own projection. In play only. PWR_FF_CULL_MARGIN=<factor>: another (1: none, A/B).
constexpr uint32_t kCullPlanes = 0x4D63C8;
void CullPlanesHook(CPU* c) {
    if (!play_view.load(std::memory_order_relaxed)) return;
    static const float m = std::getenv("PWR_FF_CULL_MARGIN") ? static_cast<float>(std::atof(std::getenv("PWR_FF_CULL_MARGIN"))) : 1.f;
    if (!(m > 1.f && m < 4.f)) return;
    const uint32_t vp = c->r[1], proj = world_matrix.load(std::memory_order_relaxed);
    if (!proj || vp < 0x80 || std::memcmp(g_mem + vp - 0x80, g_mem + proj, 64) != 0) return;   // (the world camera's)
    float a[16]; std::memcpy(a, g_mem + vp, sizeof a);
    for (int col = 0; col < 4; col++) { a[col * 4 + 0] /= m; a[col * 4 + 1] /= m; }
    std::memcpy(g_mem + vp, a, sizeof a);
    static bool told; if (!told) { told = true; std::fprintf(stderr, "screen: the game culls a little past the view's edges (%.2f times as wide)\n", m); }
}
std::atomic<float> view_tan[2]{0.9623f, 0.5774f};   // the world's projection: the tangent of half its angle across, up (60 degrees, 5:3)
void ViewTan(const CPU* c) {
    float f[2]; std::memcpy(f, &c->s[0], sizeof f);
    const float up = std::tan(f[0] * .5f);
    if (up > .05f && up < 10.f && f[1] > .5f && f[1] < 8.f) { view_tan[0].store(up * f[1], std::memory_order_relaxed); view_tan[1].store(up, std::memory_order_relaxed); }
}
void PerspectiveFovHook(CPU* c) {
    float f[4]; std::memcpy(f, &c->s[0], sizeof f);
    {
        static const bool trace = std::getenv("PWR_FF_FOV_TRACE") != nullptr;
        if (trace) {
            static double last; static uint32_t seen[32]; static int nseen;
            const uint32_t key = c->r[14] ^ (static_cast<uint32_t>(f[2] * 1000.f) << 8);
            bool dup = false; for (int i = 0; i < nseen; i++) dup |= seen[i] == key;
            if (!dup || NowS() - last >= 2.0) {
                if (!dup && nseen < 32) seen[nseen++] = key;
                last = NowS();
                std::fprintf(stderr, "fov: projection %08x: fov %.4f aspect %.4f near %.4f far %.1f, from %08x\n", c->r[0], f[0], f[1], f[2], f[3], c->r[14]);
            }
        }
    }
    if (c->r[14] != kWorldProjection && c->r[14] != kBlastProjection) return;
    world_matrix.store(c->r[0], std::memory_order_relaxed);
    fov_gain.store(1.f, std::memory_order_relaxed);
    // The world's aspect (2026-12-11, the user: "is there a reason ultrawide screen isn't working right now?"): this
    // camera takes it from its view's size each frame (0x28E340: 400 / 240), never from the cameras set up at a scene's
    // start (PerspectiveHook), so a mission's world was the 3DS's 5:3 picture stretched across the wider view (at 21:9,
    // 40% wide; measured against 16:9: the same picture, not more of it). Its aspect is the view's now: the game draws
    // and culls the wider view, at its own shape. PWR_FF_WORLD_ASPECT=0: as the game builds it (A/B).
    {
        static const bool off = std::getenv("PWR_FF_WORLD_ASPECT") && std::getenv("PWR_FF_WORLD_ASPECT")[0] == '0';
        const float k = camera_k.load(std::memory_order_relaxed);
        if (!off && std::fabs(f[1] - kNative) < 1e-3f && k > 1.001f && k < 4.f) {
            f[1] = kNative * k;
            std::memcpy(&c->s[1], &f[1], 4);
            static float told; if (told != k) { told = k; std::fprintf(stderr, "screen: the world drawn for a view of %.3f:1\n", f[1]); }
        }
    }
    struct Told { const CPU* c; ~Told() { ViewTan(c); } } told_view{c};   // (as it is drawn: after what follows)
    if (!play_view.load(std::memory_order_relaxed)) return;
    if (!(f[1] > kNative * .999f && f[1] < kNative * 4.f) || !(f[2] >= .5f) || !(f[3] >= 100.f) || !(f[0] > .05f && f[0] < 2.5f)) return;
    const float want = std::clamp(P::field_of_view.load(std::memory_order_relaxed), 60.f, 120.f);
    if (want <= 60.f) return;
    {   // PWR_FF_FOV_FIELD=1 (a test): the camera's own field of view (+0x3C, degrees) set to the Display page's instead
        static const bool field = std::getenv("PWR_FF_FOV_FIELD") != nullptr;
        if (field) {
            const uint32_t cam = c->r[0] - 0x80;
            std::memcpy(g_mem + cam + 0x3C, &want, 4);
            const float r = want * 3.14159265f / 180.f;
            std::memcpy(&c->s[0], &r, 4);
            fov_gain.store(std::tan(r * .5f) / std::tan(30.f * 3.14159265f / 180.f), std::memory_order_relaxed);
            return;
        }
    }
    const float g = std::tan(want * .5f * 3.14159265f / 180.f) / std::tan(30.f * 3.14159265f / 180.f);
    const float wide = 2.f * std::atan(std::tan(f[0] * .5f) * g);
    if (!(wide > f[0] && wide < 3.f)) return;
    std::memcpy(&c->s[0], &wide, 4);
    fov_gain.store(std::tan(wide * .5f) / std::tan(f[0] * .5f), std::memory_order_relaxed);
}

float Ease(float t) { return t * t * (3.f - 2.f * t); }

}  // namespace
// pica_vk.c / pica_gl.c, each depth-tested draw of the top screen (shader: its program's entry): the scale in clip space
// that draws what of it is near the camera as at the game's field of view (above), 0 for none; *near_w: how near (the
// scale fades out from there to twice as far). The arm cannon (program 0x0BB; 0.27 to 2.2 from the camera) all of it.
// The effects' programs (0x1A1 beams and sparks, 0x0A5 glows, 0x091 and 0x1DC the AUX ammo's hologram over the arm,
// 0x1D2) up to 2.5, gone by 5: a shot leaves from the barrel drawn and still meets its target, the hologram stays on the
// arm, effects farther off stay as they are. The world's own (its rooms, enemies, allies) never. GX thread.
extern "C" float ff_arm_gain(unsigned shader, float* near_w) {
    static const bool off = std::getenv("PWR_FF_ARM_FOV") != nullptr;
    const float g = fov_gain.load(std::memory_order_relaxed);
    if (off || !(g > 1.f)) return 0.f;
    if (shader == 0x0BB) { *near_w = 1e9f; return g; }
    if (shader == 0x1A1 || shader == 0x0A5 || shader == 0x091 || shader == 0x1DC || shader == 0x1D2) { *near_w = 2.5f; return g; }
    return 0.f;
}
namespace {

// The top screen's 2D moved across (NDC, + toward the view's left) and scaled for a menu beside it (ff_anark_layout),
// eased over 0.3 s from where it was: pica_sw.c reads them for each draw (ff_ui_shift, ff_ui_box_scale), the GX thread
// sets them at each screen transfer.
std::atomic<float> shift_from{0.f}, shift_to{0.f}, scale_from{1.f}, scale_to{1.f};
std::atomic<double> place_since{0.0};
double NowS() { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
float PlaceT() {
    const double t = (NowS() - place_since.load(std::memory_order_relaxed)) / 0.3;
    return t >= 1.0 ? 1.f : Ease(static_cast<float>(t));
}
float ShiftNow() { const float a = shift_from.load(std::memory_order_relaxed), b = shift_to.load(std::memory_order_relaxed); return a == b ? b : a + (b - a) * PlaceT(); }
float ScaleNow() { const float a = scale_from.load(std::memory_order_relaxed), b = scale_to.load(std::memory_order_relaxed); return a == b ? b : a + (b - a) * PlaceT(); }
void SetPlace(float shift, float scale) {
    if (shift == shift_to.load(std::memory_order_relaxed) && scale == scale_to.load(std::memory_order_relaxed)) return;
    shift_from.store(ShiftNow(), std::memory_order_relaxed); scale_from.store(ScaleNow(), std::memory_order_relaxed);
    place_since.store(NowS(), std::memory_order_relaxed);
    shift_to.store(shift, std::memory_order_relaxed); scale_to.store(scale, std::memory_order_relaxed);
}
void SetPlaceNow(float shift, float scale) {   // (at once)
    shift_from.store(shift, std::memory_order_relaxed); scale_from.store(scale, std::memory_order_relaxed);
    shift_to.store(shift, std::memory_order_relaxed); scale_to.store(scale, std::memory_order_relaxed);
}
std::atomic<double> deck_until{0.};   // the Training Deck's box is at the view's left (until then: each of its frames adds .1 s)
std::atomic<double> side_until{0.};   // Blast Ball's Choose Side: its picture smaller between the sides (as above)
thread_local bool deck_placed = false;
thread_local double deck_at = 0., deck_held = 0.;   // (its menu's last frame; when its buttons were last seen)
thread_local float deck_look = 0.f;    // (how far its card shows, 0..1)
thread_local bool deck_chosen = false; // (a training or test chosen: its panel closing and the box with it)
thread_local bool side_placed = false; // (Blast Ball's Choose Side or match screen placed this frame: its cards hold its texts)
thread_local double side_last = 0.;    // (its last frame)
thread_local float side_look = 0.f;    // (how far its teams show in the arena, 0..1)
std::atomic<bool> teams_hold{false};   // (L3 or J held: video.c, ff_teams_hold)
std::atomic<double> bb_match_until{0.};   // Blast Ball's match screen laid out as the HUD (AnarkLayout): until then
std::atomic<bool> play_notice{false};     // a notice of the game's over play waits for its button (ff_compose, PlayNotice)
std::atomic<bool> bb_top_score{false};    // Blast Ball's own score on the top screen, in sight (PlayNotice; seen in the last second:
std::atomic<double> bb_top_score_at{0.};  // a frame of its animation without it showed the port's for a frame)
thread_local float deck_card[4];       // (its menu's card beside it, the top screen's color buffer: x0 y0 x1 y1)
std::atomic<float> rise_now{0.f};      // the top screen's 2D moved up with the shift above (NDC, + up): Blast Ball's screen
thread_local bool blast_placed = false, blast_opened = false;
thread_local double blast_last = 0.;   // (its last frame)
thread_local float blast_look = 1.f;   // (how far its row of buttons shows, 0..1)
std::atomic<double> box_until{0.};     // (a box's height is asked for until then: pica_ui_box_tall)
void SetShift(float shift) {
    if (shift == 0.f && (deck_placed || blast_placed)) {   // (their box closed before: nothing to slide)
        deck_placed = blast_placed = false;
        rise_now.store(0.f, std::memory_order_relaxed);
        SetPlaceNow(0.f, 1.f);
        return;
    }
    SetPlace(shift, shift == 0.f ? 1.f : scale_to.load(std::memory_order_relaxed));
}

}  // namespace
float MapScale();                         // the HUD pieces' places (further down)
float AmmoScale();
bool HudPieceRect(int piece, float r[4]);
void PieceSize(int piece, float& across, float& down);   // (a HUD piece's size in the view)
extern std::atomic<float> piece_native[2][4];   // (the life bar's and the score's last frame as the game draws them, further down)
std::atomic<double> piece_at[4];                // (and when)
std::atomic<float> ammo_native[4];              // the AUX ammo strip's last box in the touch screen's units (bx0 by0 bx1 by1)
std::atomic<bool> ammo_seen{false};
constexpr int kHudHidden = 3;             // a HUD piece's place: none (the HUD page's grid: not shown)
void MapArt(float a[4]);                  // the map's visible part in the touch screen's buffer
void MapArtUpdate(const RfAnarkQuad& radar);
extern "C" float pica_ui_box_tall(void);   // pica_sw.c
extern "C" float ff_ui_shift(void) { return ShiftNow(); }
extern "C" int ff_ui_box_watch(void) { return NowS() < box_until.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" float ff_ui_rise(void) { return rise_now.load(std::memory_order_relaxed); }
// pica_sw.c: the Training Deck's box: what share of the 3DS screen's width its pieces are cut to (0: not up). It opens and
// closes as an old television does, widening far past its sides, which would run under the menu beside it. Choose Side's
// picture opens so too (its frame 80% of the screen's width)
extern "C" float ff_ui_box_cut(void) {
    if (!rf_single()) return 0.f;
    const double now = NowS();
    return now < deck_until.load(std::memory_order_relaxed) ? .925f : now < side_until.load(std::memory_order_relaxed) ? .83f : 0.f;
}
extern "C" float ff_ui_box_scale(void) { return ScaleNow(); }

// the touch screen's draws are kept (pica.c, each shaded on the CPU: in play the map's are many) only while it reads as a
// menu or is about to (menu_soon: its last reading, before the state holds)
std::atomic<bool> menu_soon{false};
// (and the HUD read this frame, before the state holds: in a mission, the pause menu closing (2026-12-10, the user's clip
// at 8:30: "a weird effect happens when you unpause"): for the HUD's 0.4 s hold the menu stayed on, the HUD's touch
// pieces drawn as a menu in the view's middle, the radar's picture (its target then holding the screen's copy) among them)
std::atomic<bool> hud_read{false};
// The HUD's three buttons at the touch screen's left (2026-12-10, the user: "L3 pulls up the mission log. R3 switches maps
// from bigger map to little map and vice versa. the game should start with the little map (i.e. the zoomed in map)"):
// the mission's log (bottom), the map near the player (middle), the whole area's map (top); where (touch pixels), which
// is lit (0 1 2, -1 unknown), when last seen; the request of R3 / M (1) or L3 / J (2) for ff_menu_input
static std::atomic<int> hud_tap[3][2];
static std::atomic<int> hud_lit{-1}, hud_last_map{1}, hud_request{0};
static std::atomic<double> hud_seen{0.};
extern "C" void ff_hud_map_toggle(void) { hud_request.store(1, std::memory_order_relaxed); }
// video.c: L3 (unbound) or J down or up (Blast Ball's Choose Side, its arena: the teams while held)
extern "C" void ff_teams_hold(int down) { teams_hold.store(down != 0, std::memory_order_relaxed); }
extern "C" void ff_hud_log_toggle(void) { hud_request.store(2, std::memory_order_relaxed); }
extern "C" int ff_hud_buttons_up(void) { return NowS() - hud_seen.load(std::memory_order_relaxed) < .3 ? 1 : 0; }
std::atomic<bool> hud_on{false};   // the HUD shows in play (its map is drawn on the top screen from its own draws)
std::atomic<bool> hud_touch{false};
std::atomic<bool> title_on{false};    // the title (its START is drawn at the view's bottom)
std::atomic<int> list_rows{0};        // the file select's rows as placed (ff_anark_layout, for ff_panel_touch)
// in a mission: from the HUD on, to the next time the touch screen shows nothing for a second or more (loading, a
// cutscene), the title or a state loaded; a pause menu keeps it (from the HUD through 0.1 s of nothing)
std::atomic<bool> in_mission{false};
// the mission's log shows (its button lit, the buttons seen just now): play still (its texts read as a menu otherwise:
// 2026-12-10, the user: "When you pull up the log with L3 it moves the life bar for some reason? And removes the map")
extern "C" int ff_hud_log_open(void) {
    return in_mission.load(std::memory_order_relaxed) && hud_lit.load(std::memory_order_relaxed) == 0 &&
           NowS() - hud_seen.load(std::memory_order_relaxed) < .5 ? 1 : 0;
}
std::atomic<bool> menu_from_hud{false};   // a menu came straight from play (the pause menu, its Controls and dialogs)
std::atomic<float> list_lo[3], list_hi[3], list_dx[3];   // ...and the player brought its touch screen up (T / right stick): all its pieces
extern "C" int ff_overlay_recording(void) {   // (PWR_FF_REC_ALWAYS=1, a test: in every layout, to see the touch screen meanwhile)
    static int always = -1; if (always < 0) always = std::getenv("PWR_FF_REC_ALWAYS") != nullptr;
    return (rf_single() && (menu_soon.load(std::memory_order_relaxed) || menu_on_top.load(std::memory_order_relaxed) ||
                            hud_on.load(std::memory_order_relaxed))) || always;
}
// the menu's place in the top screen's color buffer: scale across the screen's height (sx) and along its width (sy, the
// view stretches that by camera_k), offset; at its own shape, against the view's right edge
// A piece of a menu: a draw of the menus' shader (0x85) whose bounds are known, not across the screen (the backdrop,
// the scan lines, the frame's sides and vignette are 200-600 pixels: more than 120 x 300), and not one of the box's
// ornaments against the screen's top or bottom edge (the pause menu's bars, tabs and glows start at x 210 or more, or
// end by 31; the file select's footer, "B Back" and "Accept A", ends by 20; its highest piece, "0%", starts at 205).
// The file select (2026-11-24, its draws logged with PWR_FF_OVERLAY_LOG): per row a button frame (58 x 230), its
// selection glow, the name or "New", "0%" and the badge, and an X button with its icon. The pause menu: three button
// frames (64 x 256), their text and the selection's glow.
bool Piece(const RfOverlayDraw& d) {
    if (d.ok != 1 || d.entry != 0x85) return false;
    const float w = d.box[2] - d.box[0], h = d.box[3] - d.box[1];
    return w <= 120.f && h <= 300.f && d.box[0] < 209.f && d.box[2] > 35.f;
}
bool Frame(const RfOverlayDraw& d) {   // a button's frame
    const float w = d.box[2] - d.box[0], h = d.box[3] - d.box[1];
    return Piece(d) && w > 50.f && w < 70.f && h > 200.f && h < 260.f;
}

extern "C" int ff_anark_wanted(void);
extern "C" int ff_overlay_layout(const RfOverlayDraw* d, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    if (hud_on.load(std::memory_order_relaxed) && !menu_on_top.load(std::memory_order_relaxed)) {
        // The HUD's map, from the game's own draws (2026-11-24, the rule: nothing copied from the touch screen). The game
        // renders the radar into a 256 x 256 target (VRAM 0x1F300000, three draws) and shows it on the touch screen as an
        // Anark element (a quad sampling that target). Both are drawn again: the radar into its own target (free by
        // then: the top screen's bloom is done with it), the quad into the top screen's bottom-left corner. Found as the
        // touch-screen draw whose texture is a target drawn earlier in the frame. (Option B with the Vulkan renderer
        // needs neither: the renderer keeps the picture, pica.c map_hook.)
        int map = -1;
        for (int i = 0; i < n && map < 0; i++)
            if (d[i].ok == 1 && (d[i].texon & 1))
                for (int j = 0; j < i; j++) if (d[j].ok < 0 && d[j].cbuf == d[i].tex) { map = i; break; }
        const bool all = hud_touch.load(std::memory_order_relaxed);
        if (ff_anark_wanted()) {   // option B draws the HUD's pieces and the radar's quad: here only its picture, into its target
            int any = 0;
            for (int i = 0; i < n; i++) {
                mv[i].dx = mv[i].dy = 0.f; mv[i].alpha_from_color = 0;
                mv[i].keep = mv[i].own_target = map >= 0 && i < map && d[i].ok < 0 && d[i].cbuf == d[map].tex;
                any |= mv[i].keep;
            }
            return any;
        }
        if (map < 0 && !all) return 0;
        float u[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int i = 0; i < n; i++) {
            mv[i].dx = mv[i].dy = 0.f;
            mv[i].own_target = map >= 0 && i < map && d[i].ok < 0 && d[i].cbuf == d[map].tex;
            mv[i].alpha_from_color = i == map;   // the radar's black drops out (it was drawn on the touch screen's dark HUD)
            // with the touch screen brought up: its pieces too (its icons, the chat button), not the frame's ornaments
            mv[i].keep = i == map || mv[i].own_target || (all && Piece(d[i]));
            if (mv[i].keep && !mv[i].own_target) {
                u[0] = std::min(u[0], d[i].box[0]); u[1] = std::min(u[1], d[i].box[1]);
                u[2] = std::max(u[2], d[i].box[2]); u[3] = std::max(u[3], d[i].box[3]);
            }
        }
        if (all) {   // as the menus: the whole touch screen's place, at its own shape, against the view's right edge
            const float k = camera_k.load(std::memory_order_relaxed), scale = 240.f * .85f / 240.f;
            const float sx = scale, sy = scale / k;
            pl->sx = sx; pl->sy = sy;
            pl->x0 = static_cast<int>(std::lround(120.f - 120.f * sx));
            pl->y0 = static_cast<int>(std::lround(kMenuMargin / k));
            pl->cards = 0; pl->card_rgba[3] = 0.f;
            menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
            menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
            return 1;
        }
        // its visible radar is the touch screen's 52..232 x 28..204 (in the touch screen's color buffer x 36..212, y
        // 88..268): at the view's bottom-left (as ff_anark_layout), 34% of its height, a fortieth of it in
        const float k = camera_k.load(std::memory_order_relaxed);
        const float sx = 240.f * .34f / 176.f, sy = sx / k;
        const float m = 240.f * .025f;
        pl->sx = sx; pl->sy = sy;
        pl->x0 = static_cast<int>(std::lround(m - 36.f * sx));
        pl->y0 = static_cast<int>(std::lround(400.f - m / k - 268.f * sy));
        pl->cards = 0; pl->card_rgba[3] = 0.f;
        return 1;
    }
    if (!menu_on_top.load(std::memory_order_relaxed) || ff_anark_wanted()) return 0;   // (option B draws the menus)
    {   // PWR_FF_OVERLAY_LOG=1: the touch screen's draws of the first frames with a new count (finding the pieces)
        static int on = -1, told = 0, last_n = -1;
        if (on < 0) on = std::getenv("PWR_FF_OVERLAY_LOG") != nullptr;
        if (on && n != last_n && told < 6) {
            last_n = n; told++;
            std::fprintf(stderr, "overlay: %d draws\n", n);
            for (int i = 0; i < n; i++)
                std::fprintf(stderr, "overlay: %3d box %6.1f %6.1f %6.1f %6.1f%s n %3u tex %08x dim %07x fmt %x on %05x blend %08x k0 %08x vs %x t %.1f %.1f %.1f s %.3f %.3f\n", i,
                             d[i].box[0], d[i].box[1], d[i].box[2], d[i].box[3], d[i].ok == 1 ? "" : d[i].ok ? " (other)" : " (none)", d[i].n,
                             d[i].tex, d[i].dim, d[i].fmt, d[i].texon, d[i].blend, d[i].konst, d[i].entry, d[i].model[3], d[i].model[7],
                             d[i].model[11], d[i].model[0], d[i].model[5]);
        }
    }
    // Which element each draw is (option B, anark.cpp): matched to the element of the touch screen's shown movies with
    // the same world translation (and scale) as the draw's model matrix. The file select is the movie holding the
    // "Reset Blacklist" text (its string key: in any language); its buttons are its 0xC7 symbols, each draw belonging
    // to the nearest one above its element. From the file select only its own movie is drawn (not the background's
    // scan lines and panels, the footer, the vignette: other movies), without the button holding "Reset Blacklist" (the
    // 2026-11-24 user: "the blacklist is still there"). The menu is placed by the rows' fixed frame (x 70..231,
    // y 38..300 of the touch screen's color buffer, with the X buttons), not by what is drawn this frame (that moved it
    // as the selection and its glow changed: "acting as if theres not enough room to hold all 3 files").
    static std::vector<RfAnarkNode> nodes(3000);
    const int nn = ff_anark_touch_nodes(nodes.data(), static_cast<int>(nodes.size()));
    constexpr uint32_t kResetBlacklist = 0xEAED4759u;
    auto find_inst = [&](uint32_t inst) -> const RfAnarkNode* {
        for (int j = 0; j < nn; j++) if (nodes[j].inst == inst) return &nodes[j];
        return nullptr;
    };
    auto button_of = [&](const RfAnarkNode* e) -> uint32_t {   // the nearest symbol (0xC7) at or above it
        for (int depth = 0; e && depth < 32; depth++, e = find_inst(e->parent))
            if ((e->flags & 0xff) == 0xC7) return e->inst;
        return 0;
    };
    int list_layer = -1; uint32_t blacklist = 0;
    for (int j = 0; j < nn; j++)
        if ((nodes[j].flags & 0xff) == 0xC4 && nodes[j].key == kResetBlacklist) { list_layer = nodes[j].layer; blacklist = button_of(&nodes[j]); }
    const bool file_select = list_layer >= 0;
    float u[4] = {1e9f, 1e9f, -1e9f, -1e9f};
    int kept = 0, matched = 0;
    for (int i = 0; i < n; i++) {
        bool keep = Piece(d[i]);
        if (file_select && keep) {
            const RfAnarkNode* e = nullptr; float best = 1.5f;
            for (int j = 0; j < nn; j++) {
                const float dd = std::fabs(nodes[j].x - d[i].model[3]) + std::fabs(nodes[j].y - d[i].model[7]) + std::fabs(nodes[j].z - d[i].model[11]);
                if (dd < best) { best = dd; e = &nodes[j]; }
            }
            if (e) matched++;
            keep = e && e->layer == list_layer && (!blacklist || button_of(e) != blacklist);
        }
        mv[i].keep = keep; mv[i].dx = mv[i].dy = 0.f;
        if (!keep) continue;
        kept++;
        u[0] = std::min(u[0], d[i].box[0]); u[1] = std::min(u[1], d[i].box[1]);
        u[2] = std::max(u[2], d[i].box[2]); u[3] = std::max(u[3], d[i].box[3]);
    }
    {   // PWR_FF_OVERLAY_LOG: what the elements gave, once a second
        static int on = -1; static double last; if (on < 0) on = std::getenv("PWR_FF_OVERLAY_LOG") != nullptr;
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); const double t = ts.tv_sec + ts.tv_nsec * 1e-9;
        if (on && t - last > 1.0) { last = t; std::fprintf(stderr, "overlay: %d elements on the touch screen; file select %s (layer %d, blacklist button %08x); %d of %d draws matched, %d kept\n",
                                                        nn, file_select ? "yes" : "no", list_layer, blacklist, matched, n, kept); }
    }
    if (!kept) return 0;
    if (file_select) { u[0] = 70.f; u[1] = 38.f; u[2] = 231.f; u[3] = 300.f; }
    // As large as fits: up to 85% of the view's height, and no wider than the room right of the top screen's own panel
    // (the file select's Profile Info reaches 182 of the 3DS's 400, its 2D kept at its shape in the middle 5:3 of a wider
    // view: in the view's units of the 3DS's pixels, 400 k wide, it ends at 200 (k - 1) + 182). No card behind it.
    const float k = camera_k.load(std::memory_order_relaxed);
    const float tall = u[2] - u[0], wide = u[3] - u[1];
    const float room = 400.f * k - (200.f * (k - 1.f) + 182.f) - 2.f * kMenuMargin;
    const float scale = std::max(.5f, std::min(240.f * .85f / tall, room / wide));
    const float sx = scale, sy = scale / k;
    // the file select's rows: their right edge (their lowest y) kMenuMargin from the view's right edge; other menus in the
    // view's middle (as ff_anark_layout); both with their middle at the screen's middle
    const float x0 = 120.f - (u[0] + u[2]) * .5f * sx;
    const float y0 = file_select ? kMenuMargin / k - u[1] * sy : 200.f - (u[1] + u[3]) * .5f * sy;
    pl->sx = sx; pl->sy = sy; pl->x0 = static_cast<int>(std::lround(x0)); pl->y0 = static_cast<int>(std::lround(y0));
    // A dark backing behind each row (2026-11-24, the user: "put a dark backing behind each row"; the rows' fills are
    // see-through, made for the touch screen's dark box, and washed out over the white mech): behind each button frame
    // (the selected one's glow has the same box: one backing) and each X button (57.6 square), inset 3 pixels so the
    // corners stay inside the game's cut ones; msr2ds's card color at P::menu_backdrop.
    pl->cards = 0;
    for (int i = 0; i < n && file_select; i++) {
        if (!mv[i].keep) continue;
        const float w = d[i].box[2] - d[i].box[0], h = d[i].box[3] - d[i].box[1];
        const bool x_button = w > 50.f && w < 65.f && h > 50.f && h < 65.f;
        if (!Frame(d[i]) && !x_button) continue;
        // the visible frame inside its quad (measured on a capture at 2.37:1): a button frame's art leaves ~27 of the touch
        // screen's pixels transparent on its left (the quad's high y), ~4 on its right, ~6 above and below; an X button's ~7 all round
        const float in[4] = {x_button ? 7.f : 7.5f, x_button ? 7.f : 5.f, x_button ? 7.f : 6.5f, x_button ? 7.f : 28.f};
        const float r[4] = {pl->x0 + (d[i].box[0] + in[0]) * sx, pl->y0 + (d[i].box[1] + in[1]) * sy,
                            pl->x0 + (d[i].box[2] - in[2]) * sx, pl->y0 + (d[i].box[3] - in[3]) * sy};
        bool dup = false;
        for (int c = 0; c < pl->cards; c++) dup |= std::fabs(pl->card[c][0] - r[0]) < 2.f && std::fabs(pl->card[c][1] - r[1]) < 2.f;
        if (dup || pl->cards >= 8) continue;
        std::memcpy(pl->card[pl->cards++], r, sizeof r);
    }
    pl->card_rgba[0] = .01f; pl->card_rgba[1] = .035f; pl->card_rgba[2] = .07f;   // msr2ds's card
    pl->card_rgba[3] = std::clamp(P::menu_backdrop.load(std::memory_order_relaxed), 0.f, 1.f);
    menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
    menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
    return 1;
}
// Option B (2026-11-24, the user: "do option b exactly as you described it"): the menus drawn by the port from the game's
// state (anark_draw.cpp's quads: the elements' images and texts laid out as the game does, with its textures), not from
// its draws of the touch screen. pica.c asks each top-screen frame while a menu is up.
extern "C" int ff_anark_wanted(void) {   // (PWR_FF_DRAW_REPLAY=1, an A/B test: the game's own draws replayed instead)
    static int off = -1; if (off < 0) off = std::getenv("PWR_FF_DRAW_REPLAY") != nullptr;
    return !off && rf_single() && (menu_on_top.load(std::memory_order_relaxed) || hud_on.load(std::memory_order_relaxed) ||
                                   title_on.load(std::memory_order_relaxed));
}
// pica.c's map: the HUD shows (its map drawn by ff_anark_layout), and nothing more of the touch screen with it (no T toggle)
extern "C" int ff_hud_up(void) {
    return ff_anark_wanted() && hud_on.load(std::memory_order_relaxed) && !menu_on_top.load(std::memory_order_relaxed);
}
extern "C" int ff_hud_log_open(void);
extern "C" int ff_map_alone(void) { return ff_hud_up() && !hud_touch.load(std::memory_order_relaxed) && !ff_hud_log_open(); }   // (the log: drawn at the transfer)
// pica_sw.c: the Mech's cockpit left out (the HUD page's Cockpit frame off, 2026-12-10, the user: "an option to remove the
// mech hud"), in play and under the pause menu only (its shaders 0xEF and 0xDF draw the ship's room behind the loadout too)
extern "C" int ff_hide_cockpit(void) {
    if (P::show_cockpit.load(std::memory_order_relaxed)) return 0;
    if (hud_on.load(std::memory_order_relaxed)) return 1;
    return menu_on_top.load(std::memory_order_relaxed) && menu_from_hud.load(std::memory_order_relaxed) &&
           in_mission.load(std::memory_order_relaxed) ? 1 : 0;
}
static int AnarkLayout(const RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl);
static bool ArtBox(const RfAnarkQuad& q, float b[4]);
extern "C" int input_zr_held(void);   // input.c
extern "C" void ff_anark_log_slots(void);   // anark_draw.cpp (PWR_FF_ANARK_SLOTS)
// The mission's debrief (2026-12-03, the user's video: the touch screen's stats drawn over the top screen's dialog box,
// "text upon text upon text"; "place the press y to skip line to the top left of the screen. then for the stats screen
// here, make a new function that says 'Hold R for stats' on the top right hand side of the screen. when the player holds
// down R the stats screen appears with a darker background so you can see it"): a menu holding the stats' labels and a
// skip hint. The hint (its text and its bar, cut to the text's width) at the view's top-left; the port's "Hold [ZR] for
// stats" (anark_draw.cpp: the hint's font and color, its bar) at the top-right; the stats only while ZR is held (RB by
// default, the button the user calls R), in the view's middle over a darker wash. 0: not the debrief.
static int DebriefLayout(const RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    static constexpr uint32_t kStatKeys[] = {0xFE282487u, 0xD4FDFD8Bu, 0x2F740166u, 0x8A264D2Eu, 0xC3FE1BD6u};
    bool stats = false; int hint_layer = -1; uint32_t hint_button = 0;
    for (int i = 0; i < n; i++) {
        if (q[i].kind != 4) continue;
        if (std::find(std::begin(kStatKeys), std::end(kStatKeys), q[i].key) != std::end(kStatKeys)) stats = true;
        if (ff_anark_skip_hint(q[i].key)) { hint_layer = q[i].layer & 31; hint_button = q[i].button; }
    }
    if (!stats || hint_layer < 0) return 0;
    auto grow = [&](int i, float u[4]) {
        for (int k = 0; k < 4; k++) { u[0] = std::min(u[0], q[i].bx[k]); u[1] = std::min(u[1], q[i].by[k]); u[2] = std::max(u[2], q[i].bx[k]); u[3] = std::max(u[3], q[i].by[k]); }
    };
    enum { None, Hint, HintBar, Hold, HoldBar, Content };
    std::vector<int> group(static_cast<std::size_t>(n), None);
    float ht[4] = {1e9f, 1e9f, -1e9f, -1e9f}, hb[4] = {1e9f, 1e9f, -1e9f, -1e9f}, rt[4] = {1e9f, 1e9f, -1e9f, -1e9f}, rb[4] = {1e9f, 1e9f, -1e9f, -1e9f};
    float cu[4] = {1e9f, 1e9f, -1e9f, -1e9f};
    for (int i = 0; i < n; i++) {
        int& g = group[static_cast<std::size_t>(i)];
        if (q[i].key == RF_ANARK_KEY_HOLD_TEXT) { g = Hold; grow(i, rt); }
        else if (q[i].key == RF_ANARK_KEY_HOLD_BAR) { g = HoldBar; grow(i, rb); }
        else if ((q[i].layer & 31) == hint_layer) {
            if (hint_button && q[i].button == hint_button) { g = q[i].kind == 4 ? Hint : HintBar; grow(i, q[i].kind == 4 ? ht : hb); }
        } else {
            float b[4] = {1e9f, 1e9f, -1e9f, -1e9f}; grow(i, b);
            if (b[2] - b[0] >= 230.f && b[3] - b[1] >= 310.f) continue;   // (a backdrop across the screen)
            g = Content; grow(i, cu);
        }
    }
    if (!(ht[2] > ht[0])) return 0;
    const float k = camera_k.load(std::memory_order_relaxed);
    const float s = 1.f, sx = s, sy = s / k, top = 240.f - 6.f, side = kMenuMargin / k, pad = 10.f;
    pl->sx = sx; pl->sy = sy; pl->x0 = 0; pl->y0 = 0; pl->cards = 0; pl->card_rgba[3] = 0.f;
    // the hint at the top-left (the buffer's rows run in from the view's right edge: its left edge at 400)
    const float h_top = std::max(ht[2], hb[2] > hb[0] ? hb[2] : ht[2]);
    const float h_dx = top / sx - h_top, h_dy = (400.f - side) / sy - (ht[3] + pad);
    // "Hold ... for stats" at the top-right
    const bool hold = rt[2] > rt[0];
    const float r_top = std::max(rt[2], rb[2] > rb[0] ? rb[2] : rt[2]);
    const float r_dx = top / sx - r_top, r_dy = side / sy - (rt[1] - pad);
    const bool show = input_zr_held() != 0 && cu[2] > cu[0];
    for (int i = 0; i < n; i++) {
        RfOverlayMove& m = mv[i];
        m = RfOverlayMove{};
        switch (group[static_cast<std::size_t>(i)]) {
        case Hint: m.keep = 1; m.dx = h_dx; m.dy = h_dy; break;
        case HintBar:
            m.keep = 1; m.dx = h_dx; m.dy = h_dy;
            m.cropped = 1; m.crop[0] = hb[0]; m.crop[1] = ht[1] - pad; m.crop[2] = hb[2]; m.crop[3] = ht[3] + pad;
            break;
        case Hold: m.keep = hold; m.dx = r_dx; m.dy = r_dy; break;
        case HoldBar:
            m.keep = hold; m.dx = r_dx; m.dy = r_dy;
            m.cropped = 1; m.crop[0] = rb[0]; m.crop[1] = rt[1] - pad; m.crop[2] = rb[2]; m.crop[3] = rt[3] + pad;
            break;
        case Content: m.keep = show; m.dialog = 1; break;
        default: break;
        }
    }
    pl->dialog = 0;
    if (show) {   // the stats a little under the middle (clear of the hints), as large as fits 78% of the height and 70%
                  // of the width, on a near-black card over a dark wash (measured 2026-12-03: a .8 wash left the debrief
                  // at 54% brightness, the blending's in linear light; .93 leaves about 30%, the card about 5%)
        const float d = std::clamp(std::min(240.f * .78f / (cu[2] - cu[0]), 400.f * k * .7f / (cu[3] - cu[1])), .5f, 2.f);
        pl->dsx = d; pl->dsy = d / k;
        pl->dx0 = static_cast<int>(std::lround(240.f * .46f - (cu[0] + cu[2]) * .5f * d));
        pl->dy0 = static_cast<int>(std::lround(200.f - (cu[1] + cu[3]) * .5f * pl->dsy));
        const float px = 8.f, py = 12.f / k;
        pl->dcard[0] = std::max(0.f, pl->dx0 + cu[0] * d - px); pl->dcard[2] = std::min(240.f, pl->dx0 + cu[2] * d + px);
        pl->dcard[1] = std::max(0.f, pl->dy0 + cu[1] * pl->dsy - py); pl->dcard[3] = std::min(400.f, pl->dy0 + cu[3] * pl->dsy + py);
        pl->dcard_rgba[0] = 0.f; pl->dcard_rgba[1] = .01f; pl->dcard_rgba[2] = .03f; pl->dcard_rgba[3] = .85f;
        pl->dim_rgba[0] = pl->dim_rgba[1] = pl->dim_rgba[2] = 0.f; pl->dim_rgba[3] = .93f;
        pl->dialog = 1;
    }
    list_rows.store(0, std::memory_order_relaxed);
    menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
    menu_x0.store(0.f, std::memory_order_relaxed); menu_y0.store(0.f, std::memory_order_relaxed);
    SetShift(0.f);
    static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: the debrief: its skip hint top-left, \"Hold for stats\" top-right, the stats while ZR is held\n"); }
    return 1;
}
// The top screen's own pictures of its descriptions, and the places of their texts (the buffer's, before the squeeze: x0
// y0 x1 y1), left out while the port draws them elsewhere or not at all (ff_anark_top_layout refreshes them each frame; a
// quarter of a second after the last, all drawn again)
constexpr int kHideTex = 64;   // (the loadout's panels use 24)
static std::atomic<uint32_t> hide_tex[kHideTex];
static std::atomic<int> hide_n{0};
static std::atomic<double> hide_until{0.};
static std::atomic<float> hide_rects[4][4];
static std::atomic<int> hide_nrect{0};
static std::atomic<bool> hide_all{false};   // (under a dialog: all the top screen's 2D)
// (the port's Online on its way to Local Play (GoLocalStep): all the top screen's 2D left out till then, else Local
// Play's description showed for a moment as the game's cursor went over its tile, 2026-12-15)
static std::atomic<double> going_until{0.};
static std::atomic<double> end_results_until{0.}, end_mods_until{0.};   // (a mission's end, further down: EndUpdate)
static std::atomic<int> end_names{0};
static std::atomic<double> panel_until{0.};   // (a framed panel's movie left out, TopLayout: its glow too, which outlasts it)
extern "C" int ff_top_glow_hidden(void) { return NowS() < panel_until.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" int ff_top_hiding(void) {
    const double now = NowS();   // (a mission's end too: its MODs' box moved, the name beside it left out, the band cut)
    if (now < going_until.load(std::memory_order_relaxed)) return 1;
    if (now < end_mods_until.load(std::memory_order_relaxed) || now < end_results_until.load(std::memory_order_relaxed) || end_names.load(std::memory_order_relaxed)) return 1;
    return now <= hide_until.load(std::memory_order_relaxed) &&
           (hide_all.load(std::memory_order_relaxed) || hide_n.load(std::memory_order_relaxed) || hide_nrect.load(std::memory_order_relaxed)) ? 1 : 0;
}
// The mission select's briefing (2026-12-13, the user's clip at 9 s: "the mission description for a moment shows large over
// the screen. fix that. make it immediate for the resizing"): the game fades it in, at its full size from the first frame,
// over .3 s. MissionPanel finds it in the top screen's quads by its dark fill, however faint (it was taken from half its
// opacity on, so the game's own showed until then): its movie is the one holding the players' names or the Hard Mode
// toggle (-1: none), its box P; returns the fill's index, -1 while it is away.
static int MissionPanel(const RfAnarkQuad* q, int n, int home, float P[4]);
static int MissionHome(const RfAnarkQuad* q, int n) {
    for (int i = 0; i < n; i++)
        if (q[i].kind == 4 && (q[i].key == 0x1034B2D7u || q[i].key == 0xF88ECC5Bu || q[i].key == 0x671DFCE5u)) return q[i].layer & 15;
    // (neither: a co-op squad's host chooses with no players' names yet and no Hard Mode toggle; 2026-12-15, the user's
    // clip hosting an online room, the briefing left at the game's size and the missions over its text. Its movie then:
    // the one whose fill, as MissionPanel finds it, holds one of its texts; not a message's, as the Hard Mode notice's box)
    for (int m = 0; m < 16; m++) {
        bool texts = false, message = false;
        for (int i = 0; i < n; i++) if ((q[i].layer & 15) == m) { texts |= q[i].kind == 4; message |= (q[i].layer & RF_ANARK_TOP_MESSAGE) != 0; }
        float P[4];
        if (!texts || message || MissionPanel(q, n, m, P) < 0) continue;
        for (int i = 0; i < n; i++) {
            if ((q[i].layer & 15) != m || q[i].kind != 4) continue;
            const float x = (q[i].bx[0] + q[i].bx[2]) * .5f, y = (q[i].by[0] + q[i].by[2]) * .5f;
            if (x > P[0] && x < P[2] && y > P[1] && y < P[3]) return m;
        }
    }
    return -1;
}
static int MissionPanel(const RfAnarkQuad* q, int n, int home, float P[4]) {
    int at = -1; float best = 0.f;
    for (int i = 0; i < n; i++) {
        const RfAnarkQuad& a = q[i];
        // (dark: in Hard Mode it is tinted a dark red, .29 0 0)
        if ((a.layer & 15) != home || a.kind != 2 || a.additive || std::max({a.rgba[0], a.rgba[1], a.rgba[2]}) > .35f || a.rgba[3] <= 0.f) continue;
        float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], a.bx[c]); b[1] = std::min(b[1], a.by[c]); b[2] = std::max(b[2], a.bx[c]); b[3] = std::max(b[3], a.by[c]); }
        const float area = (b[2] - b[0]) * (b[3] - b[1]);
        if (b[3] - b[1] > 300.f && b[2] - b[0] > 60.f && area > best) { best = area; std::memcpy(P, b, sizeof b); at = i; }
    }
    return at;
}
// While it is away (TopLayout, each frame) its place is the game's to draw in ("Confirm New Mission", the medals), so it is
// looked for again at the next frame's first draw of the interface: what the game draws of it is left out from the frame
// it comes back in, not from the one after.
static std::atomic<bool> ms_look{false};
static void MissionPanelLook() {
    if (!ms_look.exchange(false, std::memory_order_relaxed)) return;
    thread_local std::vector<RfAnarkQuad> q(2048);
    const int n = ff_anark_top_quads(q.data(), static_cast<int>(q.size()));
    float P[4];
    if (n <= 0 || MissionPanel(q.data(), n, MissionHome(q.data(), n), P) < 0) return;
    for (int c = 0; c < 4; c++) hide_rects[0][c].store(P[c], std::memory_order_relaxed);   // (the first is its: TopLayout)
}
extern "C" int ff_top_place_hidden(float bx, float by) {
    MissionPanelLook();
    if (NowS() < going_until.load(std::memory_order_relaxed)) return 1;
    const int nr = hide_nrect.load(std::memory_order_relaxed);
    if (NowS() > hide_until.load(std::memory_order_relaxed)) return 0;
    if (hide_all.load(std::memory_order_relaxed)) return 1;
    if (!nr) return 0;
    const float m = 3.f;
    for (int r = 0; r < nr && r < 4; r++)
        if (bx >= hide_rects[r][0].load(std::memory_order_relaxed) - m && bx <= hide_rects[r][2].load(std::memory_order_relaxed) + m &&
            by >= hide_rects[r][1].load(std::memory_order_relaxed) - m && by <= hide_rects[r][3].load(std::memory_order_relaxed) + m) return 1;
    return 0;
}
extern "C" int ff_top_draw_hidden(uint32_t tex) {
    if (NowS() < going_until.load(std::memory_order_relaxed)) return 1;
    const int n = hide_n.load(std::memory_order_relaxed);
    if (NowS() > hide_until.load(std::memory_order_relaxed)) return 0;
    if (hide_all.load(std::memory_order_relaxed)) return 1;
    if (!n) return 0;
    for (int h = 0; h < n && h < kHideTex; h++) if (hide_tex[h].load(std::memory_order_relaxed) == tex) return 1;
    return 0;
}
// The menu ff_anark_layout placed last (pica.c asks ff_anark_top_layout right after, on the same thread): whether the top
// screen's own text boxes may go over it, and its bounds as placed (the buffer's pixels; backdrops left out); which screen
// of the front end it is, whether a dialog is up, and (Set Preset) its OK's box as placed
enum { kScreenOther, kScreenVoice, kScreenPaint, kScreenMods, kScreenPreset, kScreenMissions, kScreenLobby, kScreenMessages, kScreenLoadout };
// The loadout before a mission (the ammo each Marine takes: three columns of four slots under the Marines' heads, the MOD
// and chat buttons along the bottom, READY at the right): it has no title text, so it is told by its slots' frames,
// pictures 48 x 90 of the touch screen's units, twelve of them (nine at least, in case some are off)
// A message of the lobby's Message Options (F3F9CDxx) or of the loadout's chat (C54748xx): the same screen of the game's
static bool MessageRowKey(uint32_t key) { return (key & 0xFFFFFF00u) == 0xF3F9CD00u || (key & 0xFFFFFF00u) == 0xC5474800u; }
static bool LoadoutShown(const RfAnarkQuad* q, int n) {
    int frames = 0;
    for (int i = 0; i < n; i++) {
        if (q[i].kind != 2 || q[i].additive) continue;
        float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], q[i].bx[c]); b[1] = std::min(b[1], q[i].by[c]); b[2] = std::max(b[2], q[i].bx[c]); b[3] = std::max(b[3], q[i].by[c]); }
        const float h = b[2] - b[0], w = b[3] - b[1];
        if (h >= 44.f && h <= 52.f && w >= 86.f && w <= 94.f) frames++;
    }
    return frames >= 9;
}
// The solo loadout (issue #5): its own layout has fewer slot frames (not LoadoutShown's nine), READY at the bottom and
// a TOOLKIT button; told by their visible texts, so a controller's R can still reach READY
static bool SoloLoadoutShown(const RfAnarkQuad* q, int n) {
    bool ready = false, toolkit = false;
    for (int i = 0; i < n; i++) {
        if (q[i].kind != 4 || q[i].rgba[3] <= .04f) continue;
        ready |= q[i].key == 0xD9EF7F8Bu;
        toolkit |= q[i].key == 0x4D9C69B4u;
    }
    return ready && toolkit;
}
static thread_local int top_screen;
static thread_local bool top_dialog, top_anchor;
// The loadout (ff_anark_layout, for ff_anark_top_layout on the same thread): the panels' scale, where the gear ends at the
// right (in from the view's left, the height's units) and the bottom row's top; for
// the input: until when it is shown, its words as placed (the touch screen's units as placed: x0 y0 x1 y1) and the game's
// buttons they tap (touch pixels, -1 unknown)
static thread_local float loadout_fd = .7f, loadout_gear_right = 0.f, loadout_bottom = 40.f;
static std::atomic<double> loadout_until{0.};
static std::atomic<float> loadout_reg[3][4];   // (0 Messages, 1 MODs, 2 READY)
static std::atomic<int> loadout_tap[3][2];
static std::atomic<float> loadout_shift[3];   // (the grid's columns moved apart: in from the right, the right one first)
// (its slots and drones as placed: placed middle x y, own middle x y, scale x y, half the art's height and width)
constexpr int kLoadoutCells = 20;
static std::atomic<float> loadout_cell[kLoadoutCells][8];
static std::atomic<int> loadout_ncells{0};
static std::atomic<bool> loadout_toolkit{false};   // (the game's toolkit view is up: Y may close it)
static std::atomic<bool> loadout_solo{false};      // (the solo loadout: its whole touch screen, scaled; ff_panel_touch maps the mouse)
static thread_local float anchor_box[4];
// Set Preset's rows as placed, for the mouse (ff_panel_touch): their band up the touch screen and how far across they
// were moved from where the game has them
static std::atomic<bool> preset_on{false};
static std::atomic<float> preset_lo{0.f}, preset_hi{0.f}, preset_dy{0.f};
// Paint Jobs' box as placed (the buffer's pixels: x0 y0 x1 y1), for its Rotate Mech above it (ff_anark_top_layout); and,
// for the input (ff_menu_input), until when the screen counts as shown and its amiibo button's place in touch pixels
static thread_local bool paint_placed;
static thread_local float paint_box[4];
static std::atomic<double> paint_until{0.};
static std::atomic<int> amiibo_rect[4];
// The mission select, between its two layouts (the buffer's units): the title as placed (x0 y0 x1 y1; ff_anark_layout,
// this frame), and from ff_anark_top_layout's last frame the briefing's bottom, the lobby's players' width and height
// at the bottom-left, the planet's name's top and its left end (where the game draws it)
static thread_local float ms_title[4], ms_brief_bottom, ms_lobby_w, ms_lobby_h, ms_planet_top, ms_planet_left;
// (the list widened across, for the mouse: by this around this (the touch screen's buffer y), until then)
static std::atomic<float> ms_stretch{1.f}, ms_stretch_c{0.f};
static std::atomic<double> ms_until{0.};
// The lobby's pieces as moved (ff_anark_layout), for the mouse (ff_panel_touch): each one's box where it is drawn (the
// touch screen's units as placed: x0 y0 x1 y1), the point it was scaled around, by how much, and its move; until then
static std::atomic<float> lobby_reg[8][9];   // (x0 y0 x1 y1, the point and scale, dx dy)
static std::atomic<int> lobby_nreg{0};
static std::atomic<double> lobby_until{0.};
// Blast Ball's screen (ff_anark_layout, for ff_menu_input): its button the cursor is on (0 BLAST BALL, 1 Customize, 2
// Practice; 10..13 on its second menu; -1 not known), until then
static std::atomic<int> blast_at{-1};
static std::atomic<double> blast_until{0.};
static std::atomic<int> camp_at{-1};          // (the campaign's choice of play: 0 Solo Play, 1 Local Play, 2 Online)
static std::atomic<double> online_click{0.};  // (a click on the port's Online, Blast Ball's or the campaign's: when; ff_panel_touch)
// (Blast Ball's menus and the campaign's choice of play hold their state (the cursor, the click regions) until a layout
// without them: the layout runs only as the game gives a new picture of its touch screen, and that came 4 or 6 times a
// second for seconds at a time on the campaign's (2026-12-15, a click on Online found its regions gone after .3 s))
constexpr double kHeld = 1e6;
static std::atomic<bool> held_ran{false};
static std::atomic<double> camp_until{0.};
static thread_local bool top_allowed;
static thread_local float menu_box[4];
// Its pictures as placed (RfOverlayMove's and RfOverlayPlace's parts), for a framed panel's card (TopLayout): what it must
// leave clear, their visible part worked out only there
struct MenuPic { RfAnarkQuad q; float dx, dy, grow, grow_x, grow_y, x0, y0, sx, sy; };
static thread_local std::vector<MenuPic> menu_pics;
static thread_local std::vector<std::array<float, 4>> menu_rects;   // (its texts' glyphs: what a description must leave clear)
// The HUD's three buttons and its log (hud_tap; ff_anark_layout, in a mission, before the rest: the log open, the touch
// screen reads as a menu by its texts): -1 not the HUD's touch screen, 0 the HUD (the rest goes on), 1 its log placed
static int HudButtons(const RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    auto bounds = [&](int i, float b[4]) {
        b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f;
        for (int k = 0; k < 4; k++) { b[0] = std::min(b[0], q[i].bx[k]); b[1] = std::min(b[1], q[i].by[k]); b[2] = std::max(b[2], q[i].bx[k]); b[3] = std::max(b[3], q[i].by[k]); }
    };
    {   // its three buttons (hud_tap): symbols 40 to 70 units each way, their middles in the column at the screen's
            // left (by 255..325), sorted up the screen; lit: one with its additive glow over half
            struct Btn { uint32_t button; float b[4]; bool lit; };
            std::vector<Btn> bs;
            for (int i = 0; i < n; i++) {
                if (!q[i].button) continue;
                float b[4]; bounds(i, b);
                const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                if (cy < 255.f || cy > 325.f || cx < 40.f || cx > 225.f) continue;   // (40: not the bottom-left button's 34)
                Btn* e = nullptr;
                for (Btn& x : bs) if (x.button == q[i].button) { e = &x; break; }
                if (!e) { bs.push_back({q[i].button, {b[0], b[1], b[2], b[3]}, false}); e = &bs.back(); }
                e->b[0] = std::min(e->b[0], b[0]); e->b[1] = std::min(e->b[1], b[1]); e->b[2] = std::max(e->b[2], b[2]); e->b[3] = std::max(e->b[3], b[3]);
                e->lit |= q[i].kind == 2 && q[i].additive && q[i].rgba[3] > .5f;
            }
            bs.erase(std::remove_if(bs.begin(), bs.end(), [](const Btn& x) { const float h = x.b[2] - x.b[0], w = x.b[3] - x.b[1]; return h < 40.f || h > 70.f || w < 40.f || w > 70.f; }), bs.end());
            // (co-op, 2026-12-15, the user: "in the campaign when i hit R3 the map doesn't change. instead it does something
            // crazy with the bottom screen": four, the team's button between the map near the player and the log; that
            // left out, the rest are solo's three, and R3 and L3 tap them as there. With three not found R3 had shown the
            // whole touch screen instead)
            std::sort(bs.begin(), bs.end(), [](const Btn& a, const Btn& b) { return a.b[0] + a.b[2] < b.b[0] + b.b[2]; });
            if (bs.size() == 4) {
                bs.erase(bs.begin() + 1);
                static bool told; if (!told) { told = true; std::fprintf(stderr, "hud: co-op's touch screen: its team button left out, the log and maps as solo's\n"); }
            }
            if (bs.size() == 3) {
                int lit = -1;
                for (int j = 0; j < 3; j++) {
                    hud_tap[j][0].store(std::clamp(static_cast<int>(320.f - (bs[j].b[1] + bs[j].b[3]) * .5f), 1, 318), std::memory_order_relaxed);
                    hud_tap[j][1].store(std::clamp(static_cast<int>(240.f - (bs[j].b[0] + bs[j].b[2]) * .5f), 1, 238), std::memory_order_relaxed);
                    if (bs[j].lit) lit = j;
                }
                hud_lit.store(lit, std::memory_order_relaxed);
                if (lit == 1 || lit == 2) hud_last_map.store(lit, std::memory_order_relaxed);
                hud_seen.store(NowS(), std::memory_order_relaxed);
                // (each mission begins on the map near the player: once, while in it)
                thread_local bool zoomed = false;
                if (!in_mission.load(std::memory_order_relaxed)) zoomed = false;
                else if (!zoomed && lit >= 0) {
                    zoomed = true;
                    if (lit == 2) { hud_request.store(1, std::memory_order_relaxed); std::fprintf(stderr, "hud: the mission begins on the map near the player\n"); }
                }
                static int told = -2;
                if (told != lit) { told = lit; static const char* const nm[4] = {"none", "the log", "the map near the player", "the whole map"}; std::fprintf(stderr, "hud: its touch screen shows %s\n", nm[lit + 1]); }
            }
            if (bs.size() != 3) return -1;
            // the log open (its button lit; 2026-12-10, the user: "It should be a toggle that sits in the center of the screen.
            // You can just keep the dark background behind it. remove that top bar ... and center the bonus objective on the
            // bottom of the log"): its panel (what lies between the buttons' column and the ammo's, by 80..255) of its own
            // movie (not the touch screen's frame, layer 7: its bar across the top), in the view's middle on a dark card,
            // its BONUS OBJECTIVE box (the symbol holding that text, key 7BAFE0F6) centered under the rest, at the
            // transfer. The state keeps the HUD meanwhile (ff_hud_log_open), and the map its place (its last picture: the
            // game draws none while its log shows).
            if (hud_lit.load(std::memory_order_relaxed) == 0) {
                if (pica_map_pass()) return 0;
                uint32_t bonus = 0;
                for (int i = 0; i < n; i++) if (q[i].kind == 4 && q[i].key == 0x7BAFE0F6u && q[i].button) bonus = q[i].button;
                float u[4] = {1e9f, 1e9f, -1e9f, -1e9f}, bb[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                int kept = 0;
                for (int i = 0; i < n; i++) {
                    mv[i] = RfOverlayMove{};
                    float b[4]; bounds(i, b);
                    const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                    if (cy < 80.f || cy > 255.f || cx < 25.f || cx > 232.f || b[3] - b[1] > 260.f) continue;
                    if (q[i].layer & 16) continue;   // (a movie of the other render context: dark boxes the game draws under it, here over it)
                    if ((q[i].layer & 15) == 7) continue;   // (the touch screen's frame: its bar across the top)
                    if (q[i].kind == 2 && (q[i].tex << 3) >= 0x18000000u && (q[i].tex << 3) < 0x18600000u) continue;   // (the map's, given back)
                    mv[i].keep = 1; kept++;
                    float* x = bonus && q[i].button == bonus ? bb : u;
                    x[0] = std::min(x[0], b[0]); x[1] = std::min(x[1], b[1]); x[2] = std::max(x[2], b[2]); x[3] = std::max(x[3], b[3]);
                }
                if (!kept) return 0;
                if (bb[2] > bb[0] && u[3] > u[1]) {   // the bonus box centered across the rest
                    const float dy = ((u[1] + u[3]) - (bb[1] + bb[3])) * .5f;
                    for (int i = 0; i < n; i++) if (mv[i].keep && q[i].button == bonus) mv[i].dy = dy;
                    bb[1] += dy; bb[3] += dy;
                    u[0] = std::min(u[0], bb[0]); u[1] = std::min(u[1], bb[1]); u[2] = std::max(u[2], bb[2]); u[3] = std::max(u[3], bb[3]);
                }
                u[0] = std::max(u[0], 20.f); u[2] = std::min(u[2], 235.f); u[1] = std::max(u[1], 75.f); u[3] = std::min(u[3], 260.f);
                const float k = camera_k.load(std::memory_order_relaxed);
                const float sx = std::min(1.f, 240.f * .7f / (u[2] - u[0])), sy = sx / k, pad = 6.f;
                pl->sx = sx; pl->sy = sy;
                pl->x0 = static_cast<int>(std::lround(120.f - (u[0] + u[2]) * .5f * sx));
                pl->y0 = static_cast<int>(std::lround(200.f - (u[1] + u[3]) * .5f * sy));
                pl->clip = 1;
                pl->clip_rect[0] = std::max(0, static_cast<int>(pl->x0 + u[0] * sx - pad)); pl->clip_rect[2] = std::min(239, static_cast<int>(pl->x0 + u[2] * sx + pad));
                pl->clip_rect[1] = std::max(0, static_cast<int>(pl->y0 + u[1] * sy - pad / k)); pl->clip_rect[3] = std::min(399, static_cast<int>(pl->y0 + u[3] * sy + pad / k));
                pl->cards = 1;
                pl->card[0][0] = static_cast<float>(pl->clip_rect[0]); pl->card[0][1] = static_cast<float>(pl->clip_rect[1]);
                pl->card[0][2] = static_cast<float>(pl->clip_rect[2] + 1); pl->card[0][3] = static_cast<float>(pl->clip_rect[3] + 1);
                pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .01f; pl->card_rgba[2] = .03f; pl->card_rgba[3] = .85f;
                static bool told; if (!told) { told = true; std::fprintf(stderr, "hud: the mission's log in the view's middle (L3 / J)\n"); }
                return 1;
            }
            return 0;
        }
    return -1;
}
// A mission's end (2026-12-12, the user's clip and marked screenshot metroid5.png). Its results: the top screen as the
// game draws it, nothing of the touch screen's rows (anark_draw.cpp ff_anark_touch_state: not a menu), its MISSION COMPLETE
// band cut to the box ("it should remain in the box"). Its MODs ("it should display the top screen mods on the left
// followed by mods won and mods status. Have them appear filling the space in the window. Remove the Username from the
// top screen entirely"): the game's own box (at its screen's right) moved to the view's left, from its opening to its
// closing (ff_ui_shift, ff_ui_box_scale); the touch screen's two panels, without its frame and the name over them, right
// of it; the name and points beside the box left out (ff_top_piece_hidden).
static std::mutex end_lock;
static RfTopPiece end_name[RF_END_NAME_PIECES];   // (end_lock; end_names of them)
extern "C" int ff_end_results(void) { return rf_single() && NowS() < end_results_until.load(std::memory_order_relaxed) ? 1 : 0; }
// (told by its texture, size and place: what the game draws this frame and what its state held at the last presented one
// differ by the panel's slide, up to some 20 units across)
extern "C" int ff_top_piece_hidden(uint32_t tex, float x0, float y0, float x1, float y1) {
    if (!rf_single()) return 0;
    // (the box smaller and moved: what the game keeps off its screen, the results' row of the player 5 to 48 units under
    // it, would show under the box)
    if (NowS() < end_mods_until.load(std::memory_order_relaxed)) {
        const float cx = (x0 + x1) * .5f, cy = (y0 + y1) * .5f;
        if (cx < 0.f || cx > 244.f || cy < 0.f || cy > 400.f) return 1;
    }
    if (!end_names.load(std::memory_order_relaxed)) return 0;
    std::lock_guard<std::mutex> hold(end_lock);
    const int n = end_names.load(std::memory_order_relaxed);
    for (int i = 0; i < n; i++) {
        const RfTopPiece& p = end_name[i];
        if (p.text) {   // (the name is in the system's font, "{sys}", not the one it is measured in here: by its place)
            const float cx = (x0 + x1) * .5f, cy = (y0 + y1) * .5f;
            if (x1 - x0 < 45.f && y1 - y0 < 130.f && cx > p.b[0] - 8.f && cx < p.b[2] + 8.f && cy > p.b[1] - 30.f && cy < p.b[3] + 30.f) return 1;
            continue;
        }
        if (p.tex == tex && std::fabs((x1 - x0) - (p.b[2] - p.b[0])) < 6.f && std::fabs((y1 - y0) - (p.b[3] - p.b[1])) < 6.f &&
            std::fabs((x0 + x1) - (p.b[0] + p.b[2])) < 12.f && std::fabs((y0 + y1) - (p.b[1] + p.b[3])) < 60.f) return 1;
    }
    return 0;
}
// Where the three go, in the view's units (240 high, W = 400 k wide; x from its left): in a row, the box and the panels as
// tall as the width takes, the room left shared out between and beside them; in a narrower view the panels one over the
// other beside the box, where that shows them larger (by the smallest scale of the two: the row from about 2.1:1 on)
struct EndPlace { float box, box_x; bool stacked; float panels, x, gap; };   // (scales; box_x: its middle; x: the panels' left end)
constexpr float kEndBoxW = 264.f, kEndBoxH = 243.f, kEndBoxMid = 130.2f;        // (the game's box with its frame: by -1.8..262.2 of the top buffer, its middle)
constexpr float kEndPanelH = 168.f, kEndWonW = 178.f, kEndStatusW = 142.f, kEndPanelsW = 318.f;   // (the touch buffer's: bx 16..184; by 143..321 and 3..145)
static EndPlace EndPlaces(float k) {
    const float W = 400.f * k, m = 6.f, tall = 240.f - 2.f * m;
    EndPlace e{};
    const float h = std::min(tall, (W - 3.f * m) / (kEndBoxW / kEndBoxH + kEndPanelsW / kEndPanelH));
    const float b = tall / kEndBoxH, p = std::min((tall - m) / (2.f * kEndPanelH), (W - 3.f * m - kEndBoxW * b) / kEndWonW);
    e.stacked = std::min(b, p) > h / kEndBoxH;
    e.box = e.stacked ? b : h / kEndBoxH; e.panels = e.stacked ? p : h / kEndPanelH; e.gap = m;
    const float bw = kEndBoxW * e.box, pw = (e.stacked ? kEndWonW : kEndPanelsW) * e.panels;
    const float room = std::max(m, (W - bw - pw) / 3.f);
    e.box_x = room + bw * .5f; e.x = room + bw + room;
    return e;
}
// the touch screen's two panels there: -1 not that screen
static int EndPanels(const RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    int layer = -1;
    for (int i = 0; i < n && layer < 0; i++) if (q[i].kind == 4 && (q[i].key == 0x36062976u || q[i].key == 0xCE02F1C6u)) layer = q[i].layer;   // "MODs Won", "MODs Status"
    if (layer < 0) return -1;
    thread_local double first = 0., last = 0.;
    const double now = NowS();
    if (now - last > .5) first = now;
    last = now;
    const float k = camera_k.load(std::memory_order_relaxed), W = 400.f * k, in = std::clamp(static_cast<float>((now - first) / .2), .02f, 1.f);
    const EndPlace e = EndPlaces(k);
    const float p = e.panels, up = e.stacked ? (kEndPanelH * p + e.gap) * .5f : 0.f;
    int kept = 0;
    for (int i = 0; i < n; i++) {
        mv[i] = RfOverlayMove{};
        if (q[i].layer != layer) continue;   // (the touch screen's frame)
        float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], q[i].bx[c]); b[1] = std::min(b[1], q[i].by[c]); b[2] = std::max(b[2], q[i].bx[c]); b[3] = std::max(b[3], q[i].by[c]); }
        const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
        if (cx > 186.f || cx < 0.f || cy < 0.f || cy > 324.f) continue;   // (the name over the panels)
        const bool won = cy > 144.f;
        mv[i].keep = 1; kept++;
        mv[i].dx = (120.f + (won ? up : -up)) / p - 100.f;
        mv[i].dy = e.stacked && !won ? (W - e.x - kEndWonW * .5f * p) / p - 74.f : (W - e.x) / p - 321.f;
        if (in < 1.f) mv[i].alpha = std::max(1e-3f, q[i].rgba[3] * in);
    }
    if (!kept) return 0;
    pl->dialog = 0; pl->cards = 0; pl->card_rgba[3] = 0.f;
    pl->sx = p; pl->sy = p / k; pl->x0 = 0; pl->y0 = 0;
    list_rows.store(0, std::memory_order_relaxed);
    menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
    menu_x0.store(120.f + up - 100.f * p, std::memory_order_relaxed); menu_y0.store((W - e.x - 321.f * p) / k, std::memory_order_relaxed);
    static float told; if (told != p) { told = p; std::fprintf(stderr, "menu: the mission's MODs: the top screen's box at the left at %.2f, MODs Won and MODs Status %s at %.2f\n", e.box, e.stacked ? "over one another right of it" : "right of it", p); }
    return 1;
}
// Each presented frame, while the touch screen shows nothing (its results' rows count as nothing) or those panels: the top
// screen's end-of-mission pieces, and the MODs' box moved. 1 while that box is placed here.
static int EndUpdate(bool look) {
    static bool box = false;
    const double now = NowS();
    RfEndScreen e{};
    if (look) ff_anark_end_screen(&e);
    // (a framed panel describing a choice, TopLayout, opens before the menu it goes with is on the touch screen: left out
    // from the start, or it showed for a moment as the game has it)
    if (e.choice) {
        hide_all.store(true, std::memory_order_relaxed);
        hide_until.store(now + .25, std::memory_order_relaxed);
        panel_until.store(now + .5, std::memory_order_relaxed);
    }
    {   // PWR_FF_END_LOG=1: what it found, at each change, and what looking costs
        static const bool on = std::getenv("PWR_FF_END_LOG") != nullptr; static int was = -1; static float wa, wy;
        if (on && look) {
            static double sum = 0., most = 0.; static int count = 0;
            const double t = NowS() - now; sum += t; most = std::max(most, t);
            if (++count == 300) { std::fprintf(stderr, "end: looking took %.3f ms a frame, at most %.3f\n", sum / count * 1e3, most * 1e3); sum = most = 0.; count = 0; }
        }
        const int is = e.results | e.mods << 1 | (e.name_pieces ? 4 : 0);
        if (on && (is != was || std::fabs(e.mods_alpha - wa) > .02f || std::fabs((e.mods ? e.mods_box[1] : e.name_pieces ? e.name[0].b[1] : 0.f) - wy) > 1.f)) {
            was = is; wa = e.mods_alpha; wy = e.mods ? e.mods_box[1] : e.name_pieces ? e.name[0].b[1] : 0.f;
            std::fprintf(stderr, "end: %.3f results %d (%.0f..%.0f) MODs %d alpha %.2f (%.0f %.0f %.0f %.0f), name %d pieces, first %.0f %.0f %.0f %.0f\n", now, e.results, e.results_box[1], e.results_box[3],
                         e.mods, e.mods_alpha, e.mods_box[0], e.mods_box[1], e.mods_box[2], e.mods_box[3], e.name_pieces, e.name[0].b[0], e.name[0].b[1], e.name[0].b[2], e.name[0].b[3]);
        }
    }
    if (e.results) end_results_until.store(now + .25, std::memory_order_relaxed);
    {
        // (held 0.1 s: a frame read while the game was changing the movie finds nothing now and then)
        static double names_until = 0.;
        std::lock_guard<std::mutex> hold(end_lock);
        if (e.name_pieces) { std::memcpy(end_name, e.name, sizeof end_name); names_until = now + .1; }
        if (e.name_pieces || now > names_until) end_names.store(e.name_pieces, std::memory_order_relaxed);
    }
    if (e.mods && e.mods_alpha > .02f) end_mods_until.store(now + .1, std::memory_order_relaxed);
    const bool on = now < end_mods_until.load(std::memory_order_relaxed);
    if (on) {
        const float k = camera_k.load(std::memory_order_relaxed);
        const EndPlace p = EndPlaces(k);
        SetPlace((1.f - 2.f * p.box_x / (400.f * k)) - (kEndBoxMid - 200.f) / 200.f / k * p.box, p.box);
    } else if (box) {   // (closed: the rest of the top screen's 2D, its "Saving...", where the game has it, at once)
        shift_from.store(0.f, std::memory_order_relaxed); shift_to.store(0.f, std::memory_order_relaxed);
        scale_from.store(1.f, std::memory_order_relaxed); scale_to.store(1.f, std::memory_order_relaxed);
    }
    box = on;
    return on ? 1 : 0;
}
// Blast Ball's Local Play list on the touch screen (its "Create", 11490A00): the menu's help for online play shows
// over it (src/rf/overlay.cpp DrawOnlineHelp), 2026-12-15
static std::atomic<double> local_play_until{0.};
extern "C" int ff_local_play_screen(void) { return NowS() < local_play_until.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" int ff_menu_shown(void) { return menu_on_top.load(std::memory_order_relaxed) ? 1 : 0; }   // (the touch screen's menu drawn on the view)
// (the online room's code at the view's top while this copy hosts, src/rf/overlay.cpp: its bottom, the view's fraction;
// the mission select's briefing goes under it)
static std::atomic<float> room_banner{0.f};
extern "C" void ff_room_banner(float bottom) { room_banner.store(bottom, std::memory_order_relaxed); }
extern "C" int ff_anark_layout(const RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    top_allowed = false; paint_placed = false;
    struct Held {   // (at each return: a layout without those menus lets their state go)
        Held() { held_ran.store(false, std::memory_order_relaxed); }
        ~Held() {
            if (held_ran.load(std::memory_order_relaxed)) return;
            const double far = NowS() + 100.;
            for (std::atomic<double>* u : {&camp_until, &blast_until, &lobby_until}) if (u->load(std::memory_order_relaxed) > far) u->store(0., std::memory_order_relaxed);
        }
    } held;
    for (int i = 0; i < n; i++)
        if (q[i].kind == 4 && q[i].key == 0x11490A00u) { local_play_until.store(NowS() + .25, std::memory_order_relaxed); break; }
    if (menu_on_top.load(std::memory_order_relaxed)) { const int won = EndPanels(q, n, mv, pl); if (won >= 0) return won; }
    // (in a mission the HUD is back but the state still holds the menu (hud_read, not hud_on): no menu; the HUD's own
    // map, which comes here too once the state holds the HUD, is not this)
    if (in_mission.load(std::memory_order_relaxed)) {   // (the HUD's buttons; its log, which reads as a menu)
        const int h = HudButtons(q, n, mv, pl);
        if (h == 1) return 1;
        if (h == 0 && menu_on_top.load(std::memory_order_relaxed)) return 0;   // (the HUD's touch screen: no menu of it)
    }
    if (in_mission.load(std::memory_order_relaxed) && hud_read.load(std::memory_order_relaxed) && !hud_on.load(std::memory_order_relaxed)) return 0;
    {   // PWR_FF_ANARK_SLOTS=1: every movie slot and the texts it shows, once a second (finding the top screen's boxes)
        static const bool slots = std::getenv("PWR_FF_ANARK_SLOTS") != nullptr; static double last;
        if (slots && NowS() - last > 1.0) { last = NowS(); ff_anark_log_slots(); }
    }
    if (menu_on_top.load(std::memory_order_relaxed) && DebriefLayout(q, n, mv, pl)) {
        // PWR_FF_TOP_TEST=1 (a test): the top screen's boxes over the debrief too (its commander's message: a typed one)
        static const bool test = std::getenv("PWR_FF_TOP_TEST") != nullptr;
        if (test) { menu_box[0] = menu_box[1] = 0.f; menu_box[2] = 240.f; menu_box[3] = 400.f; top_allowed = true; }
        return 1;
    }
    const int r = AnarkLayout(q, n, mv, pl);
    for (int i = 0; i < n; i++)   // (the port's own pieces: only the debrief's and the loadout's, which place them; Choose Side's)
        if ((q[i].key == RF_ANARK_KEY_TEAMS_HINT && !side_placed) || q[i].key == RF_ANARK_KEY_HOLD_TEXT || q[i].key == RF_ANARK_KEY_HOLD_BAR || q[i].key == RF_ANARK_KEY_LOADOUT_MODS ||
            q[i].key == RF_ANARK_KEY_LOADOUT_MSGS || q[i].key == RF_ANARK_KEY_LOADOUT_READY) mv[i].keep = 0;
    {   // the main menu's Manual tile (its symbol: the frame, icon and text) never drawn (rf.h ff_main_menu)
        uint32_t manual = 0; bool campaign = false;
        for (int i = 0; i < n; i++) {
            if (q[i].kind != 4) continue;
            if (q[i].key == FF_KEY_MANUAL && q[i].button) manual = q[i].button;
            if (q[i].key == FF_KEY_CAMPAIGN) campaign = true;
        }
        if (manual && campaign) for (int i = 0; i < n; i++) if (q[i].button == manual) mv[i].keep = 0;
    }
    // Which screen of the front end (2026-12-04, the user's video of the Customize screens): by a text of its own
    int screen = kScreenOther; uint32_t ok_button = 0; int counts = 0;
    for (int i = 0; i < n; i++) {
        if (q[i].kind != 4) continue;
        switch (q[i].key) {
        case 0x00000351u: counts++; break;                                   // (the MODs grid's counts, "x2")
        case 0x40C7B7B5u: case 0xC7403E3Eu: screen = kScreenVoice; break;   // "Language", "Edit Voice"
        case 0x72364473u: screen = kScreenPaint; break;                      // "Paint Jobs"
        case 0x2FE8AABDu: screen = kScreenMods; break;                       // the MODs screen's hint "Equip"
        case 0x23A65086u: screen = kScreenPreset; break;                     // "Select Messages"
        case 0x5812D7E0u: case 0xCC40A784u: screen = kScreenMissions; break; // "Select Mission" ("Hard Mode" with it on)
        case 0x3E977C51u: screen = kScreenLobby; break;                      // "Game Lobby"
        case 0x3B49D36Cu: ok_button = q[i].button; break;                    // (Set Preset's "OK")
        default: break;
        }
    }
    {   // the lobby's Message Options (Y in the lobby): sixteen messages to send, keys F3F9CDxx, and its Back; the loadout's
        // (its chat button, 2026-12-10) the same screen, keys C54748xx (before the loadout: over it)
        std::vector<uint32_t> seen;
        for (int i = 0; i < n; i++)
            if (q[i].kind == 4 && MessageRowKey(q[i].key) && std::find(seen.begin(), seen.end(), q[i].key) == seen.end()) seen.push_back(q[i].key);
        if (screen == kScreenOther && seen.size() >= 8) screen = kScreenMessages;
    }
    // (the loadout before the MODs grid's counts: its slots' numbers have the same key)
    bool solo_load = false;
    if (screen == kScreenOther && LoadoutShown(q, n)) screen = kScreenLoadout;
    else if (screen == kScreenOther && SoloLoadoutShown(q, n)) { screen = kScreenLoadout; solo_load = true; }
    if (screen == kScreenOther && (counts >= 8 || ff_anark_mods_grid())) screen = kScreenMods;
    // The loadout once READY is pressed in co-op (2026-12-15, the user's clip at 5:22: "duplicate screens or something.
    // it's not right"): the game slides the gear away and waits for the others, "WAITING FOR EVERYONE TO READY UP"
    // (8BF57029, in two of the touch screen's movies at once) and a countdown (772D29F0, on both screens). With the gear
    // gone it was no longer the loadout, and the few pieces left were scaled up to fill the view over the top screen's
    // panels at the game's size. Now the top screen's panels stay where the loadout has them, its countdown left out, and
    // the touch screen shows one waiting line with one countdown under them.
    uint32_t wait_inst = 0, wait_clock = 0;
    for (int i = 0; i < n; i++) {
        if (q[i].kind != 4) continue;
        if (q[i].key == 0x8BF57029u && !wait_inst) wait_inst = q[i].inst;
        if (q[i].key == 0x772D29F0u && !wait_clock) wait_clock = q[i].button;
    }
    const bool waiting = screen == kScreenOther && wait_inst && !pl->dialog;
    preset_on.store(false, std::memory_order_relaxed);
    top_screen = waiting ? kScreenLoadout : screen; top_dialog = pl->dialog != 0; top_anchor = false;
    // the top screen's boxes over a menu: not the title's, the file select's (its list beside the top screen's panel), the
    // results' (beside their box, moved by ff_ui_shift) or a mission's (its pause menu over the commander's messages in
    // play: the menu stays on top); not Blast Ball's Choose Side's (2026-12-14, the user, of "Use [R] to look around" in
    // the Mech before a match, its text taken out of the game's box onto a card of the port's at the view's bottom-right:
    // "you can keep the message in the box there. it doesn't need its own box": its teams at the top, out of the way)
    if (r && menu_on_top.load(std::memory_order_relaxed) && !title_on.load(std::memory_order_relaxed) && !in_mission.load(std::memory_order_relaxed) &&
        list_rows.load(std::memory_order_relaxed) != 3 && ShiftNow() == 0.f && ScaleNow() == 1.f && !side_placed) {
        const float k = camera_k.load(std::memory_order_relaxed);
        std::vector<uint32_t> preset_buttons;   // (Set Preset: its rows, and whether they got their box)
        bool preset_card = false, paint_card = false;
        auto touch_box = [&](int i, float b[4]) {
            b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f;
            for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], q[i].bx[c]); b[1] = std::min(b[1], q[i].by[c]); b[2] = std::max(b[2], q[i].bx[c]); b[3] = std::max(b[3], q[i].by[c]); }
        };
        // Pieces nowhere on the touch screen (Set Preset: one far under it) and dark strips taller than it (MODs: behind
        // its slots, the user: "some weird long vertical bar on the left hand side. I don't think that needs to be there")
        for (int i = 0; i < n; i++) {
            if (!mv[i].keep || mv[i].dialog) continue;
            float b[4]; touch_box(i, b);
            const RfAnarkQuad& a = q[i];
            const bool dark = a.kind == 2 && a.rgba[0] < .12f && a.rgba[1] < .12f && a.rgba[2] < .12f && a.rgba[3] > .5f && !a.additive;
            if (b[2] < -20.f || b[0] > 260.f || (dark && b[2] - b[0] >= 260.f && b[3] - b[1] < 200.f)) mv[i].keep = 0;
        }
        if (waiting) {   // (see above: the waiting line and its countdown, in a row under the panels)
            float T[4] = {1e9f, 1e9f, -1e9f, -1e9f}, C[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (int i = 0; i < n; i++) {
                const bool text = q[i].inst == wait_inst && q[i].kind == 4, clock = wait_clock && q[i].button == wait_clock;
                mv[i].keep = text || clock;
                if (!mv[i].keep) continue;
                float b[4]; touch_box(i, b);
                float* u = text ? T : C;
                u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]);
            }
            const float S = 1.25f, W = 400.f * k, gap = 6.f;
            const bool clocked = C[2] > C[0];
            const float tw = T[3] - T[1], cw = clocked ? C[3] - C[1] : 0.f, row = 64.f;   // (the row's middle, up, the view's units)
            const float right = (W - (tw + (clocked ? gap + cw : 0.f)) * S) * .5f;   // (the row's right end, in from the view's right)
            const float tdx = row / S - (T[0] + T[2]) * .5f, tdy = right / S - T[1];
            const float cdx = clocked ? row / S - (C[0] + C[2]) * .5f : 0.f, cdy = clocked ? (right / S + tw + gap) - C[1] : 0.f;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep) continue;
                const bool text = q[i].inst == wait_inst && q[i].kind == 4;
                mv[i].dx = text ? tdx : cdx; mv[i].dy = text ? tdy : cdy;
            }
            pl->sx = S; pl->sy = S / k; pl->x0 = pl->y0 = 0; pl->cards = 0;
            static bool told;
            if (!told) { told = true; std::fprintf(stderr, "menu: the loadout after READY: one waiting line and its countdown under the panels (the gear gone)\n"); }
        } else if (!pl->dialog && screen == kScreenLoadout && solo_load) {
            // The solo loadout (issue #5: solo play uses another layout, four slot cards and a TOOLKIT button, which
            // LoadoutShown does not tell, so none of the co-op layout was applied and READY could not be pressed with a pad):
            // the whole touch screen scaled evenly in the band under the top panels, the port's "READY [R]" under it at the
            // right; R and a click on it tap the game's READY (ff_menu_input, ff_panel_touch).
            const float m = 6.f, W = 400.f * k;
            const float fd = std::clamp(std::min((W - 3.f * m) / (360.f + 392.f), 240.f * .42f / 123.f), .3f, 1.f);
            const float th = std::clamp(16.f * fd, 8.f, 13.f);
            const float top = 240.f - m - 123.f * fd - m;
            const float bottom = m + th * 1.35f + m;
            const float s = std::clamp(std::min((top - bottom) / 240.f, (W - 2.f * m) / 320.f), .05f, 1.f);
            const float sy = s / k;
            uint32_t ready = 0;
            for (int i = 0; i < n; i++) if (q[i].kind == 4 && q[i].key == 0xD9EF7F8Bu && q[i].button) { ready = q[i].button; break; }
            auto port_word = [&](int i) { return q[i].key == RF_ANARK_KEY_LOADOUT_MODS || q[i].key == RF_ANARK_KEY_LOADOUT_MSGS || q[i].key == RF_ANARK_KEY_LOADOUT_READY; };
            float ready_box[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            int kept = 0;
            for (int i = 0; i < n; i++) {
                mv[i] = RfOverlayMove{};
                if (port_word(i)) continue;
                mv[i].keep = 1; kept++;
                if (ready && q[i].button == ready && q[i].kind == 2) {
                    float b[4]; touch_box(i, b);
                    ready_box[0] = std::min(ready_box[0], b[0]); ready_box[1] = std::min(ready_box[1], b[1]);
                    ready_box[2] = std::max(ready_box[2], b[2]); ready_box[3] = std::max(ready_box[3], b[3]);
                }
            }
            if (!kept) return 0;
            pl->sx = s; pl->sy = sy;
            pl->x0 = static_cast<int>(std::lround(bottom + ((top - bottom) - 240.f * s) * .5f));
            pl->y0 = static_cast<int>(std::lround(200.f - 160.f * sy));
            pl->clip = 0; pl->cards = 0; pl->card_rgba[3] = 0.f;
            loadout_fd = fd; loadout_gear_right = W; loadout_bottom = bottom;
            float reg[4] = {0.f, 0.f, 0.f, 0.f};
            float T[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (int i = 0; i < n; i++) {
                if (q[i].key != RF_ANARK_KEY_LOADOUT_READY) continue;
                float b[4]; touch_box(i, b);
                T[0] = std::min(T[0], b[0]); T[1] = std::min(T[1], b[1]); T[2] = std::max(T[2], b[2]); T[3] = std::max(T[3], b[3]);
            }
            if (T[2] - T[0] > .5f) {
                const float g = th * 1.35f / ((T[2] - T[0]) * s);
                const float ax = T[0], ay = T[1], bx = m, by = m / k;
                const float dx = (bx - pl->x0) / s - ax, dy = (by - pl->y0) * k / s - ay;
                for (int i = 0; i < n; i++) {
                    if (q[i].key != RF_ANARK_KEY_LOADOUT_READY) continue;
                    mv[i].keep = 1; mv[i].grow = g; mv[i].grow_x = ax; mv[i].grow_y = ay; mv[i].dx = dx; mv[i].dy = dy;
                }
                reg[0] = ax + (T[0] - ax) * g + dx; reg[2] = ax + (T[2] - ax) * g + dx;
                reg[1] = ay + (T[1] - ay) * g + dy; reg[3] = ay + (T[3] - ay) * g + dy;
            }
            int taps[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
            if (ready_box[2] > ready_box[0]) {
                taps[2][0] = std::clamp(static_cast<int>(320.f - (ready_box[1] + ready_box[3]) * .5f), 1, 318);
                taps[2][1] = std::clamp(static_cast<int>(240.f - (ready_box[0] + ready_box[2]) * .5f), 1, 238);
            }
            for (int line = 0; line < 3; line++) {
                for (int c = 0; c < 4; c++) loadout_reg[line][c].store(line == 2 ? reg[c] : 0.f, std::memory_order_relaxed);
                loadout_tap[line][0].store(taps[line][0], std::memory_order_relaxed); loadout_tap[line][1].store(taps[line][1], std::memory_order_relaxed);
            }
            loadout_ncells.store(0, std::memory_order_relaxed);
            loadout_toolkit.store(false, std::memory_order_relaxed);
            loadout_solo.store(true, std::memory_order_relaxed);
            loadout_until.store(NowS() + .25, std::memory_order_relaxed);
            menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
            menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
            static float told_solo = -1.f;
            if (std::fabs(told_solo - s) > .01f) {
                told_solo = s;
                std::fprintf(stderr, "menu: the solo loadout: the touch screen whole at %.2f under the panels, READY as a word (tap at %d,%d)\n", s, taps[2][0], taps[2][1]);
            }
        } else if (!pl->dialog && screen == kScreenLoadout) {
            loadout_solo.store(false, std::memory_order_relaxed);
            // The loadout. 2026-12-09 the touch screen whole over the view; 12-10 against its right edge, then its grid as
            // a block there with the port's "MODs" and "Messages" at the bottom-left. Then (2026-12-10, the user's
            // metroid2.png: the panels circled in blue drawn out to the top's corners, the players' bar and READY in red
            // to the bottom's middle and right corner, the grid's slots in yellow drawn into the space left: "The
            // messages in blue will be on the top of the screen. Make a text version of READY and have it flash like you
            // see. The players in lobby bar goes to bottom center. then pull the elements from gear load out and place
            // them in the space left ... You'll pull them directly and remove the bottom screen entirely"):
            // - the gear, the game's own pieces with nothing of the touch screen behind them (no card): the drones, the
            //   grid, the Marine's own column (what he takes, its brackets, the empty slot's hexagon) and the weight gauge
            //   (a strip 16 wide down the screen's right edge: track, the thumb's two slanted pieces seen through its mask,
            //   the fill's blocks from 37.6 up; shrunk to end at the drones' top); left out: the frame's bars and lights
            //   (middles under 36 or over 222 units up), the MOD and chat buttons (their symbols), READY's button, the
            //   column's backing and the long lines (beside the column, under the drones). In the band between the panels
            //   (ff_anark_top_layout, at the top) and the bottom's row, 8% of the width in from the left;
            // - the port's words at the bottom: "MODs [X]" and "Messages [L]" stacked at the left, "READY [R]" (green,
            //   pulsing with the game's READY glow) at the right; X, L, R and a click on them tap the game's buttons
            //   (ff_menu_input, ff_panel_touch).
            uint32_t ready = 0;   // (READY: its text's symbol)
            for (int i = 0; i < n; i++) if (q[i].kind == 4 && q[i].key == 0xD9EF7F8Bu && q[i].button) { ready = q[i].button; break; }
            auto port_word = [&](int i) { return q[i].key == RF_ANARK_KEY_LOADOUT_MODS || q[i].key == RF_ANARK_KEY_LOADOUT_MSGS || q[i].key == RF_ANARK_KEY_LOADOUT_READY; };
            auto gauge = [&](int i, const float b[4]) { return q[i].masked ? q[i].mask[3] <= 19.f : b[1] >= -2.f && b[3] <= 19.f; };
            auto edge = [&](const float b[4]) { const float cx = (b[0] + b[2]) * .5f; return cx < 36.f || cx > 222.f; };
            // (the symbols with a piece at the bottom or top and none between: the bars, the lights, MOD, chat)
            struct Gone { uint32_t button; float b[4]; bool mid; };
            std::vector<Gone> gone;
            float ready_box[4] = {1e9f, 1e9f, -1e9f, -1e9f}, glow = -1.f;
            for (int i = 0; i < n; i++) {
                float b[4]; touch_box(i, b);
                if (ready && q[i].button == ready && q[i].kind == 2) {
                    ready_box[0] = std::min(ready_box[0], b[0]); ready_box[1] = std::min(ready_box[1], b[1]);
                    ready_box[2] = std::max(ready_box[2], b[2]); ready_box[3] = std::max(ready_box[3], b[3]);
                    if (q[i].additive) glow = std::max(glow, q[i].rgba[3]);   // (its glow: the game pulses it)
                }
                if (port_word(i) || gauge(i, b) || !q[i].button || q[i].button == ready) continue;
                Gone* g = nullptr;
                for (Gone& e : gone) if (e.button == q[i].button) { g = &e; break; }
                if (!g) { gone.push_back({q[i].button, {1e9f, 1e9f, -1e9f, -1e9f}, false}); g = &gone.back(); }
                if (!edge(b)) { g->mid = true; continue; }
                g->b[0] = std::min(g->b[0], b[0]); g->b[1] = std::min(g->b[1], b[1]); g->b[2] = std::max(g->b[2], b[2]); g->b[3] = std::max(g->b[3], b[3]);
            }
            auto is_gone = [&](uint32_t button) { for (const Gone& e : gone) if (e.button == button) return !e.mid; return false; };
            constexpr float kLow = 30.f, kTop = 221.f, kWide = 330.f;   // (the gear: 30..221 up, 0..330 in from the right: the left column's frames reach past 320)
            const float kGauge = (217.f - 37.6f) / (243.f - 37.6f);
            for (int i = 0; i < n; i++) {
                float b[4]; touch_box(i, b);
                const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f, w = b[2] - b[0], h = b[3] - b[1];
                mv[i] = RfOverlayMove{};
                if (port_word(i)) continue;   // (below)
                const bool g = gauge(i, b);
                bool keep = q[i].masked || (cx >= 0.f && cx <= 240.f && cy >= 0.f && cy <= 320.f);
                if (!g && (edge(b) || is_gone(q[i].button) || (ready && q[i].button == ready))) keep = false;
                if (!g && !q[i].masked && (w > 200.f || (h > 100.f && w < 20.f) || (w > 150.f && h < 20.f))) keep = false;   // (backings, lines)
                if (!keep) continue;
                mv[i].keep = 1;
                // (under a mask: cut to where the mask's picture shows, as the game shows it through it: the thumb)
                if (q[i].masked) {
                    mv[i].cropped = 1; std::memcpy(mv[i].crop, q[i].mask, sizeof mv[i].crop);
                    RfAnarkQuad mq; float art[4];
                    if (ff_anark_mask_quad(q[i].masked, &mq) && ArtBox(mq, art)) {
                        mv[i].crop[0] = std::max(mv[i].crop[0], art[0]); mv[i].crop[1] = std::max(mv[i].crop[1], art[1]);
                        mv[i].crop[2] = std::min(mv[i].crop[2], art[2]); mv[i].crop[3] = std::min(mv[i].crop[3], art[3]);
                    }
                } else if (!g) {
                    mv[i].cropped = 1; mv[i].crop[0] = kLow; mv[i].crop[1] = -2.f; mv[i].crop[2] = kTop; mv[i].crop[3] = kWide;
                }
                if (g) { mv[i].grow = kGauge; mv[i].grow_x = 37.6f; mv[i].grow_y = 8.f; }
            }
            // The view's bands (the height is 240): the panels at the top at fd (ff_anark_top_layout: the item's, the
            // taller, 123 high), the bottom's row (the players' bar, the words) and the gear between at fb
            const float m = 6.f, W = 400.f * k;
            const float fd = std::clamp(std::min((W - 3.f * m) / (360.f + 392.f), 240.f * .42f / 123.f), .3f, 1.f);
            const float th = std::clamp(16.f * fd, 8.f, 13.f), pitch = th * 1.3f;   // (the words: a line's height)
            const float top = 240.f - m - 123.f * fd - m;
            const float bottom = std::max({m + 22.f * fd, 2.f * pitch + m, m + th * 1.35f}) + m;
            // (2026-12-10, the user's metroid3.png, the gear's sides drawn out to the view's: "make that middle section
            // fill up the space in the middle there. you can resize and upscale the images so that they fit"): as tall
            // as the band (up to 1.5 times its size), the Marine's column and the gauge against the right edge, the
            // grid's room from beside that column to the left edge (its width grown by at most three slots: past that
            // the gear in the middle) split in three equal sections, one per column. Each piece goes with its slot's
            // column (by its symbol: the cursor's A and B with their slot).
            // Then (metroid4.png, arrows out of every slot and drone: "you need to make those images larger physically on
            // the screen. that's what i said you may need to redraw ... they should fill in the empty space within their
            // section"): each slot and drone larger around its own middle, as far as the rows allow (a row every 34
            // units: g, at most 1.3), and each slot's frame (and its glow) drawn wider (sw) to fill its section; what is
            // in a slot (its picture, bars, count, the cursor's corners and its A and B) its own size times g, carried
            // out with the frame's ends.
            const float fb = std::clamp((top - bottom) / (kTop - kLow), .25f, std::min(1.5f, (W - 2.f * m) / kWide));
            const float spread = std::clamp((W - 2.f * m) / fb - kWide, 0.f, 3.f * 160.f);
            const float rr = 82.f, sec = (kWide + spread - rr) / 3.f;
            float shift[3];
            for (int c = 0; c < 3; c++) shift[c] = rr + sec * (static_cast<float>(c) + .5f) - (125.f + 80.f * static_cast<float>(c));
            struct Cell { float b[4], a[4]; bool drone; };   // (its quad's box, its art's)
            std::vector<Cell> cells;
            float art_h = 25.f, art_w = 62.f; bool measured = false;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || q[i].kind != 2 || q[i].additive || port_word(i)) continue;
                float b[4]; touch_box(i, b);
                const float h = b[2] - b[0], w = b[3] - b[1], cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                if (h >= 44.f && h <= 52.f && w >= 86.f && w <= 94.f) {
                    Cell c{{b[0], b[1], b[2], b[3]}, {b[0], b[1], b[2], b[3]}, false};
                    if (ArtBox(q[i], c.a) && !measured) { art_h = c.a[2] - c.a[0]; art_w = c.a[3] - c.a[1]; measured = true; }
                    cells.push_back(c);
                } else if (h >= 26.f && h <= 38.f && w >= 26.f && w <= 38.f && cx > 180.f && cy >= 80.f) {
                    cells.push_back({{b[0], b[1], b[2], b[3]}, {b[0], b[1], b[2], b[3]}, true});
                }
            }
            const float g = std::clamp(32.f / std::max(art_h, 1.f), 1.f, 1.3f);
            const float sw = std::clamp((sec - 8.f) / (art_w * g), 1.f, 2.5f);
            {
                std::unordered_map<uint32_t, std::array<float, 2>> span;   // (each symbol's kept pieces: their by)
                for (int i = 0; i < n; i++) {
                    if (!mv[i].keep || !q[i].button) continue;
                    float b[4]; touch_box(i, b);
                    auto it = span.find(q[i].button);
                    if (it == span.end()) span.emplace(q[i].button, std::array<float, 2>{b[1], b[3]});
                    else { it->second[0] = std::min(it->second[0], b[1]); it->second[1] = std::max(it->second[1], b[3]); }
                }
                // (a text's glyphs move as one: its middle; else each glyph went its own way, "x 3")
                std::unordered_map<uint32_t, std::array<float, 4>> text_box;
                for (int i = 0; i < n; i++) {
                    if (!mv[i].keep || q[i].kind != 4) continue;
                    float b[4]; touch_box(i, b);
                    auto it = text_box.find(q[i].inst);
                    if (it == text_box.end()) text_box.emplace(q[i].inst, std::array<float, 4>{b[0], b[1], b[2], b[3]});
                    else { auto& t = it->second; t[0] = std::min(t[0], b[0]); t[1] = std::min(t[1], b[1]); t[2] = std::max(t[2], b[2]); t[3] = std::max(t[3], b[3]); }
                }
                auto column = [](float y) { return y < 165.f ? 0 : y < 245.f ? 1 : 2; };
                for (int i = 0; i < n; i++) {
                    if (!mv[i].keep || port_word(i)) continue;
                    float b[4]; touch_box(i, b);
                    float px = (b[0] + b[2]) * .5f, py = (b[1] + b[3]) * .5f;
                    if (q[i].kind == 4) { const auto& t = text_box[q[i].inst]; px = (t[0] + t[2]) * .5f; py = (t[1] + t[3]) * .5f; }
                    float c = py;
                    // (a symbol over more than one column goes by the piece's own middle: two drones share one; and one
                    // inside a slot's art goes with that slot: 2026-12-10, the briefing's weight step, a slot's weight bar
                    // shared its symbol with a pip of the next column's, and went there)
                    bool in_art = false;
                    for (const Cell& e : cells)
                        if (!e.drone && px >= e.a[0] && px <= e.a[2] && py >= e.a[1] && py <= e.a[3]) { c = (e.b[1] + e.b[3]) * .5f; in_art = true; break; }
                    if (!in_art && q[i].button) { const auto& sp = span[q[i].button]; if (sp[1] - sp[0] < 110.f) c = (sp[0] + sp[1]) * .5f; }
                    if (c < 80.f) continue;   // (the Marine's column, the gauge)
                    const int col = column(c);
                    const float sh = shift[col];
                    // (its slot or drone: one of its own column whose quad holds its middle; the frames overlap their
                    // neighbors': the cursor's A and B sit where two meet)
                    const Cell* in = nullptr;
                    for (const Cell& e : cells) {
                        const float pad = e.drone ? 8.f : 3.f;
                        if (column((e.b[1] + e.b[3]) * .5f) != col) continue;
                        if (px >= e.b[0] - pad && px <= e.b[2] + pad && py >= e.b[1] - pad && py <= e.b[3] + pad) { in = &e; if (!e.drone) break; }
                    }
                    if (!in) { mv[i].dy += sh; continue; }
                    const float acx = (in->a[0] + in->a[2]) * .5f, acy = (in->a[1] + in->a[3]) * .5f;
                    const bool frame = !in->drone && std::fabs(b[0] - in->b[0]) < 2.f && std::fabs(b[2] - in->b[2]) < 2.f &&
                                       std::fabs(b[1] - in->b[1]) < 2.f && std::fabs(b[3] - in->b[3]) < 2.f;
                    if (in->drone || frame) {   // (the frame and its glow: larger and wider; a drone: larger)
                        mv[i].grow = g; mv[i].grow_x = acx; mv[i].grow_y = acy;
                        if (frame) { mv[i].stretch = sw; mv[i].stretch_c = acy; }
                        mv[i].dy += sh;
                    } else {   // (in a slot: its own size times g, where the larger, wider frame carries it; past the
                               // frame's art (the cursor's A and B) as far past its end as before, times g)
                        const float d = py - acy, half = (in->a[3] - in->a[1]) * .5f;
                        // (black ones past its art: the briefing's two dots at a lit slot's end, black on the 3DS's black
                        // between the columns and unseen there; here over the view in the wider gaps: 2026-12-10, the
                        // user's save at the loadout's briefing)
                        if (q[i].kind == 2 && std::fabs(d) > half && q[i].rgba[0] < .03f && q[i].rgba[1] < .03f && q[i].rgba[2] < .03f) { mv[i].keep = 0; continue; }
                        const float dd = std::fabs(d) <= half ? d * g * sw : std::copysign(half * g * sw + (std::fabs(d) - half) * g, d);
                        mv[i].grow = g; mv[i].grow_x = px; mv[i].grow_y = py;
                        mv[i].dx += acx + (px - acx) * g - px;
                        mv[i].dy += acy + dd - py + sh;
                    }
                }
            }
            // (for the mouse: each slot and drone as placed, ff_panel_touch)
            {
                int nc = 0;
                for (const Cell& e : cells) {
                    if (nc >= kLoadoutCells) break;
                    const float acx = (e.a[0] + e.a[2]) * .5f, acy = (e.a[1] + e.a[3]) * .5f;
                    const float sh = shift[acy < 165.f ? 0 : acy < 245.f ? 1 : 2], gy = e.drone ? g : g * sw;
                    const float v[7] = {acx, acy + sh, acx, acy, g, gy, 0.f};
                    for (int c = 0; c < 6; c++) loadout_cell[nc][c].store(v[c], std::memory_order_relaxed);
                    loadout_cell[nc][6].store(e.drone ? 18.f : (e.a[2] - e.a[0]) * .5f, std::memory_order_relaxed);
                    loadout_cell[nc][7].store(e.drone ? 18.f : (e.a[3] - e.a[1]) * .5f, std::memory_order_relaxed);
                    nc++;
                }
                loadout_ncells.store(nc, std::memory_order_relaxed);
            }
            for (int c = 0; c < 3; c++) loadout_shift[c].store(shift[c], std::memory_order_relaxed);
            pl->sx = fb; pl->sy = fb / k;
            pl->x0 = static_cast<int>(std::lround((top + bottom) * .5f - (kLow + kTop) * .5f * fb));
            const float wide = (kWide + spread) * fb, left = std::max(m, (W - wide) * .5f);   // (its left end, in from the view's left)
            pl->y0 = static_cast<int>(std::lround((W - left) / k - (kWide + spread) * pl->sy));
            pl->clip = 0; pl->cards = 0;
            loadout_fd = fd; loadout_gear_right = left + wide; loadout_bottom = bottom;
            // the words, each line's bottom corner at the view's bottom: MODs above Messages at the left (the buffer's y in
            // from the right is a line's largest at its left end), READY at the right (its smallest, at its right end)
            float reg[3][4] = {};
            for (int line = 0; line < 3; line++) {
                const uint32_t key = line == 2 ? RF_ANARK_KEY_LOADOUT_READY : line ? RF_ANARK_KEY_LOADOUT_MODS : RF_ANARK_KEY_LOADOUT_MSGS;
                float T[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                for (int i = 0; i < n; i++) {
                    if (q[i].key != key) continue;
                    float b[4]; touch_box(i, b);
                    T[0] = std::min(T[0], b[0]); T[1] = std::min(T[1], b[1]); T[2] = std::max(T[2], b[2]); T[3] = std::max(T[3], b[3]);
                }
                if (!(T[2] - T[0] > .5f)) continue;
                const float g = (line == 2 ? th * 1.35f : th) / ((T[2] - T[0]) * fb);
                const float ax = T[0], ay = line == 2 ? T[1] : T[3];
                const float bx = line == 2 ? m : m + line * pitch, by = line == 2 ? m / k : 400.f - m / k;
                const float dx = (bx - pl->x0) / fb - ax, dy = (by - pl->y0) * k / fb - ay;
                // (READY pulses with the game's glow of its button: its opacity's range as seen this visit, else once a second)
                float alpha = 0.f;
                if (line == 2) {
                    thread_local float lo = 1.f, hi = 0.f; thread_local double seen = 0.;
                    const double now = NowS();
                    if (now - seen > 1.) { lo = 1.f; hi = 0.f; }
                    seen = now;
                    float t;
                    if (glow >= 0.f) { lo = std::min(lo, glow); hi = std::max(hi, glow); }
                    if (glow >= 0.f && hi - lo > .05f) t = (glow - lo) / (hi - lo);
                    else t = .5f + .5f * static_cast<float>(std::sin(now * 2. * 3.14159265));
                    alpha = .3f + .7f * t;
                }
                for (int i = 0; i < n; i++) {
                    if (q[i].key != key) continue;
                    mv[i].keep = 1; mv[i].grow = g; mv[i].grow_x = ax; mv[i].grow_y = ay; mv[i].dx = dx; mv[i].dy = dy;
                    if (alpha > 0.f) mv[i].alpha = alpha;
                }
                reg[line][0] = ax + (T[0] - ax) * g + dx; reg[line][2] = ax + (T[2] - ax) * g + dx;
                reg[line][1] = ay + (T[1] - ay) * g + dy; reg[line][3] = ay + (T[3] - ay) * g + dy;
            }
            // where the game's buttons are (touch pixels), for the mouse and the pad: MOD's pieces at the bottom-left,
            // chat's at the bottom in the middle, READY's
            int taps[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
            for (const Gone& e : gone) {
                if (e.mid || !(e.b[2] > e.b[0])) continue;
                const float cx = (e.b[0] + e.b[2]) * .5f, cy = (e.b[1] + e.b[3]) * .5f;
                if (cx > 60.f) continue;
                const int t = cy > 230.f ? 1 : cy > 100.f && cy < 220.f ? 0 : -1;   // (1: MOD, 0: chat, as the lines)
                if (t < 0) continue;
                taps[t][0] = std::clamp(static_cast<int>(320.f - cy), 1, 318); taps[t][1] = std::clamp(static_cast<int>(240.f - std::max(cx, 8.f)), 1, 238);
            }
            if (ready_box[2] > ready_box[0]) {
                taps[2][0] = std::clamp(static_cast<int>(320.f - (ready_box[1] + ready_box[3]) * .5f), 1, 318);
                taps[2][1] = std::clamp(static_cast<int>(240.f - (ready_box[0] + ready_box[2]) * .5f), 1, 238);
            }
            for (int line = 0; line < 3; line++) {
                for (int c = 0; c < 4; c++) loadout_reg[line][c].store(reg[line][c], std::memory_order_relaxed);
                loadout_tap[line][0].store(taps[line][0], std::memory_order_relaxed); loadout_tap[line][1].store(taps[line][1], std::memory_order_relaxed);
            }
            loadout_until.store(NowS() + .25, std::memory_order_relaxed);
            menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
            menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
            static float told = -1.f;
            if (std::fabs(told - fb) > .01f) {
                told = fb;
                std::fprintf(stderr, "menu: the loadout: its gear at %.2f between the panels at the top (%.2f) and the bottom's row; MODs, Messages, READY as words (taps at %d,%d %d,%d %d,%d)\n",
                             fb, fd, taps[1][0], taps[1][1], taps[0][0], taps[0][1], taps[2][0], taps[2][1]);
            }
        }
        if (!pl->dialog && screen == kScreenMods) {
            // MODs (the user: "move the modes to the left hand side of the screen and have their descriptions on the
            // righthand side of the screen. and have it both centered"; and "just moving the dpad left to right caused the
            // picture to completely change": the selected MOD's big card and its name, which the game puts past the touch
            // screen's left edge, made the menu's size change): what is off the touch screen left out; the grid (its
            // pictures' box, kept while the screen stays: the cursor's frame adds a little at the edges) in the middle of
            // the view's left half
            static float box[4]; static double seen = 0.;
            const double now = NowS();
            if (now - seen > 1.) { box[0] = box[1] = 1e9f; box[2] = box[3] = -1e9f; }
            seen = now;
            // A cell scrolled off the touch screen goes whole (2026-12-08, the user's screenshot of a scrolled grid: "values
            // there that I don't think should be there"): its card's middle off the screen, the card went but its "%"
            // label, its count under it ("x2") and its "New!" badge, their middles still on it, floated over the grid.
            // Each piece goes with the nearest cell (a 48 x 48 picture: a MOD's card, its back, an empty slot) within
            // 36 units, and out with it.
            {
                struct Cell { float cx, cy; bool off; };
                std::vector<Cell> cells;
                for (int i = 0; i < n; i++) {
                    if (mv[i].dialog || q[i].kind != 2) continue;
                    float b[4]; touch_box(i, b);
                    const float w = b[2] - b[0], h = b[3] - b[1], cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                    if (w >= 40.f && w <= 56.f && h >= 40.f && h <= 56.f) cells.push_back({cx, cy, cx < 0.f || cx > 240.f || cy < 0.f || cy > 320.f});
                }
                int gone = 0;
                for (int i = 0; i < n && !cells.empty(); i++) {
                    if (!mv[i].keep || mv[i].dialog) continue;
                    float b[4]; touch_box(i, b);
                    const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                    const Cell* near = nullptr; float best = 36.f;
                    for (const Cell& c : cells) { const float d = std::max(std::fabs(c.cx - cx), std::fabs(c.cy - cy)); if (d <= best) { best = d; near = &c; } }
                    if (near && near->off) { mv[i].keep = 0; gone++; }
                }
                static int told = -1;
                if ((gone > 0) != (told > 0)) { told = gone; if (gone) std::fprintf(stderr, "menu: MODs: the cells scrolled off the touch screen left out whole (%d pieces)\n", gone); }
            }
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog) continue;
                float b[4]; touch_box(i, b);
                const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                if (cx < 0.f || cx > 240.f || cy < 0.f || cy > 320.f) { mv[i].keep = 0; continue; }
                if ((b[2] - b[0] > 240.f * .8f && b[3] - b[1] > 320.f * .8f) || q[i].kind != 2 || q[i].additive || q[i].rgba[3] < .3f) continue;
                box[0] = std::min(box[0], std::max(0.f, b[0])); box[1] = std::min(box[1], std::max(0.f, b[1]));
                box[2] = std::max(box[2], std::min(240.f, b[2])); box[3] = std::max(box[3], std::min(320.f, b[3]));
            }
            if (box[2] > box[0] && box[3] > box[1]) {
                const float my = 240.f * .02f / std::max(k, 1.f);
                const float sx = std::clamp(std::min(240.f * .8f / (box[2] - box[0]), (200.f - 3.f * my) * k / (box[3] - box[1])), .4f, 1.5f), sy = sx / k;
                pl->sx = sx; pl->sy = sy;
                pl->x0 = static_cast<int>(std::lround(120.f - (box[0] + box[2]) * .5f * sx));
                pl->y0 = static_cast<int>(std::lround(300.f - (box[1] + box[3]) * .5f * sy));
                menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
                menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
                static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: MODs: its grid in the view's left half, at %.2f\n", sx); }
            }
        }
        if (!pl->dialog && screen == kScreenPaint) {
            // Paint Jobs (2026-12-08, the user: "it displays 4 items. have it display the original 3 but not the outer 2.
            // Remove the amiibo button and move down the paint jobs text. Then move that whole thing to the right side of
            // the screen. the Box you put behind paint jobs extend that to all the foreground screen elements in that
            // area. Then move that section down and move the rotate mech button above it on the right hand side"):
            //   - what lies past the touch screen's edges left out, as the 3DS screen cuts it (the two outer tiles, their
            //     centers off it; a piece reaching past an edge cut there), and the game's dark strip behind the tiles,
            //     wider than the screen (the box below takes its place)
            //   - the amiibo button (its magenta frame's symbol: the port has no amiibo) left out, the "Paint Jobs" title
            //     (its text and bar) moved down into its place; Y and a touch there do nothing (ff_menu_input)
            //   - one dark box around the rest (the title, the three tiles, the arrows, OK), as the title's own card was,
            //   - all of it at the view's bottom-right, a little under half the view's height, at most 40% of its width
            uint32_t header = 0, amiibo = 0;
            for (int i = 0; i < n; i++) {
                if (q[i].kind == 4 && q[i].key == 0x72364473u) header = q[i].button;
                if (q[i].kind == 2 && q[i].button && q[i].rgba[0] > .9f && q[i].rgba[1] < .1f && q[i].rgba[2] > .9f) amiibo = q[i].button;
            }
            if (amiibo == header) amiibo = 0;
            thread_local float head_dx = 0.f; thread_local double seen = 0.;
            const double now = NowS();
            if (now - seen > 1.) head_dx = 0.f;
            seen = now;
            // the box: up and down, the title's top to OK's frame's bottom as they are now; across, the touch screen's
            // width always (the arrows bounce out to its edges when pressed: a box from what is drawn changed size)
            float T[4] = {1e9f, 0.f, -1e9f, 320.f};
            float A[4] = {1e9f, 1e9f, -1e9f, -1e9f}, H[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            bool tabs = false;   // (Blast Ball's: its amiibo button between the Indigo and Gold tabs, not under the title)
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || !q[i].button || (q[i].button != amiibo && q[i].button != header)) continue;
                float b[4]; touch_box(i, b);
                float* u = q[i].button == amiibo ? A : H;
                u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]);
            }
            if (amiibo && A[2] > A[0] && H[2] > H[0]) {
                for (int i = 0; i < n && !tabs; i++) {
                    if (!mv[i].keep || mv[i].dialog || q[i].kind != 4 || q[i].button == amiibo || q[i].button == header) continue;
                    float b[4]; touch_box(i, b);
                    tabs = (b[0] + b[2]) * .5f > A[0] && (b[0] + b[2]) * .5f < A[2];
                }
                const float d = A[0] - H[0];   // (the title's bottom to the amiibo button's)
                head_dx = tabs ? 0.f : d;   // (beside tabs: the title where it is, its bar being as wide as they are)
                amiibo_rect[0].store(static_cast<int>(320.f - A[3])); amiibo_rect[1].store(static_cast<int>(240.f - A[2]));
                amiibo_rect[2].store(static_cast<int>(320.f - A[1])); amiibo_rect[3].store(static_cast<int>(240.f - A[0]));
            }
            paint_until.store(now + .3, std::memory_order_relaxed);
            // the texts' boxes by button (a picture holding its button's text, OK's frame: the text a little wider across
            // stands for it, the frame's picture being mostly clear)
            struct Word { uint32_t button; float b[4]; };
            std::vector<Word> words;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || q[i].kind != 4 || !q[i].button) continue;
                Word* w = nullptr;
                for (Word& e : words) if (e.button == q[i].button) { w = &e; break; }
                if (!w) { words.push_back({q[i].button, {1e9f, 1e9f, -1e9f, -1e9f}}); w = &words.back(); }
                float b[4]; touch_box(i, b);
                w->b[0] = std::min(w->b[0], b[0]); w->b[1] = std::min(w->b[1], b[1]); w->b[2] = std::max(w->b[2], b[2]); w->b[3] = std::max(w->b[3], b[3]);
            }
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog) continue;
                const RfAnarkQuad& a = q[i];
                float b[4]; touch_box(i, b);
                const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                const bool dark = a.kind == 2 && a.rgba[0] < .12f && a.rgba[1] < .12f && a.rgba[2] < .12f && a.rgba[3] > .3f && !a.additive;
                if ((amiibo && a.button == amiibo) || cx < 0.f || cx > 240.f || cy < 0.f || cy > 320.f || (dark && b[3] - b[1] > 320.f)) { mv[i].keep = 0; continue; }
                if (b[0] < 0.f || b[1] < 0.f || b[2] > 240.f || b[3] > 320.f) {
                    mv[i].cropped = 1; mv[i].crop[0] = 0.f; mv[i].crop[1] = 0.f; mv[i].crop[2] = 240.f; mv[i].crop[3] = 320.f;
                    b[0] = std::max(b[0], 0.f); b[1] = std::max(b[1], 0.f); b[2] = std::min(b[2], 240.f); b[3] = std::min(b[3], 320.f);
                }
                if (header && a.button == header) mv[i].dx += head_dx;
                float e[4] = {b[0], b[1], b[2], b[3]};
                if (a.kind == 2 && a.button)
                    for (const Word& w : words) {
                        const float wx = (w.b[0] + w.b[2]) * .5f, wy = (w.b[1] + w.b[3]) * .5f;
                        if (w.button == a.button && wx > b[0] && wx < b[2] && wy > b[1] && wy < b[3]) { e[0] = w.b[0] - 5.f; e[1] = w.b[1]; e[2] = w.b[2] + 5.f; e[3] = w.b[3]; break; }
                    }
                e[0] += mv[i].dx; e[2] += mv[i].dx;
                T[0] = std::min(T[0], e[0]); T[2] = std::max(T[2], e[2]);
            }
            if (T[2] > T[0]) {
                const float m = 4.f, bh = T[2] - T[0] + 2.f * m, bw = T[3] - T[1];
                T[1] += m; T[3] -= m;   // (the margin across is inside the screen's width)
                const float sx = std::clamp(std::min(240.f * .48f / bh, 400.f * k * .4f / bw), .4f, 1.2f), sy = sx / k;
                const float mx = 240.f * .02f, my = mx / std::max(k, 1.f);
                pl->sx = sx; pl->sy = sy;
                pl->x0 = static_cast<int>(std::lround(mx - (T[0] - m) * sx)); pl->y0 = static_cast<int>(std::lround(my - (T[1] - m) * sy));
                menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
                menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
                paint_box[0] = pl->x0 + (T[0] - m) * sx; paint_box[1] = pl->y0 + (T[1] - m) * sy;
                paint_box[2] = pl->x0 + (T[2] + m) * sx; paint_box[3] = pl->y0 + (T[3] + m) * sy;
                paint_placed = true;
                if (pl->cards < RF_OVERLAY_CARDS) {
                    std::memcpy(pl->card[pl->cards++], paint_box, sizeof paint_box);
                    pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .01f; pl->card_rgba[2] = .03f; pl->card_rgba[3] = .7f;
                    paint_card = true;
                }
                static float told_w, told_h;
                if (std::fabs(bw - told_w) > 1.f || std::fabs(bh - told_h) > 1.f) {
                    told_w = bw; told_h = bh;
                    std::fprintf(stderr, "menu: Paint Jobs at the view's bottom-right, at %.2f, in one box (%.0f x %.0f of the touch screen's pixels), its title %.0f down%s\n",
                                 sx, bw, bh, -head_dx, amiibo ? ", without its amiibo button" : "");
                }
            }
        }
        if (!pl->dialog && screen == kScreenMissions) {
            // The mission select on one screen (2026-12-08, the user's video of it in Azahar beside ours: "I want to see
            // the 'select mission' text on the top left of the screen. it doesn't need the little banner thing that sits
            // below it ... The lower half contains the missions to be selected"; then: "since there's only 3 columns in
            // the mission select, render them all at once"): its title alone (its banner left out) at the view's
            // top-left; every planet's column side by side, as many rows as the 3DS screen shows (cut where the banner
            // began and at the screen's bottom: the rows scroll through as there), held still as the game slides them
            // from planet to planet (placed by the rows' whole span, which moves as one). Where the list goes, the
            // larger of two: between the lobby's players (bottom-left) and the planet's name (bottom-right), or across
            // the whole width above them; under the briefing either way (the top screen's last frame: ff_anark_top_layout)
            uint32_t title = 0;
            for (int i = 0; i < n; i++) if (q[i].kind == 4 && (q[i].key == 0x5812D7E0u || q[i].key == 0xCC40A784u)) title = q[i].button;
            float T[4] = {1e9f, 1e9f, -1e9f, -1e9f}, top = 240.f;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || q[i].button != title) continue;
                float b[4]; touch_box(i, b);
                if (q[i].kind == 2) { top = std::min(top, b[0]); mv[i].keep = 0; continue; }   // (the banner)
                T[0] = std::min(T[0], b[0]); T[1] = std::min(T[1], b[1]); T[2] = std::max(T[2], b[2]); T[3] = std::max(T[3], b[3]);
            }
            if (top < 150.f) top = 240.f;
            {   // PWR_FF_MISSIONS_LOG=1 (a test): what the list holds, each time it changes
                static const bool on = std::getenv("PWR_FF_MISSIONS_LOG") != nullptr;
                if (on) {
                    int pics = 0, texts = 0; std::vector<uint32_t> keys; float a1 = 0, sum = 0;
                    for (int i = 0; i < n; i++) {
                        if (mv[i].dialog || q[i].button == title) continue;
                        float b[4]; touch_box(i, b);
                        if (q[i].kind == 2) pics++;
                        else if (q[i].kind == 4 && std::find(keys.begin(), keys.end(), q[i].inst) == keys.end()) { keys.push_back(q[i].inst); texts++; sum += b[0]; }
                        if (q[i].key == 0xBC742D36u) a1 = std::max(a1, b[3]);
                    }
                    static int lp, lt; static double at0; static unsigned frame; frame++;
                    if (pics != lp || texts != lt) { const double t = NowS(); std::fprintf(stderr, "list: frame %u +%.1f ms: %d pictures, %d texts (were %d, %d), n %d, anchor %.2f\n", frame, (t - at0) * 1000., pics, texts, lp, lt, n, a1); at0 = t; lp = pics; lt = texts; }
                }
            }
            float L[4] = {0.f, 1e9f, top, -1e9f};   // (the list: from the screen's bottom to where the banner began)
            // (the chosen planet's column frame: its 256 x 256 corners; its symbol also holds its top bar and the bar down
            // its side, 3 wide and 416 tall, in the planet's color)
            auto corner = [](const float b[4]) { return std::fabs(b[3] - b[1] - 256.f) < 10.f && std::fabs(b[2] - b[0] - 256.f) < 10.f; };
            std::vector<uint32_t> frames;
            for (int i = 0; i < n; i++) {
                if (mv[i].dialog || q[i].kind != 2 || !q[i].button || q[i].button == title) continue;
                float b[4]; touch_box(i, b);
                if (corner(b) && std::find(frames.begin(), frames.end(), q[i].button) == frames.end()) frames.push_back(q[i].button);
            }
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || q[i].button == title) continue;
                float b[4]; touch_box(i, b);
                if (b[2] <= 0.f || b[0] >= top) { mv[i].keep = 0; continue; }
                // (the frames around the planets' columns, 256 x 256 each, and a frame's top bar: left out; 2026-12-08,
                // the user: "remove the outer bars from the mission list as well. all three of them. even though they
                // change colors")
                if (q[i].kind == 2 && std::fabs(b[3] - b[1] - 256.f) < 10.f && (std::fabs(b[2] - b[0] - 256.f) < 10.f || (b[2] - b[0] < 20.f && b[0] > 180.f))) { mv[i].keep = 0; continue; }
                // (and the bar down its side: 2026-12-13, the user's clip of a new mission: "You can see the line to the
                // right as well. then the line appears again": the frame's, in the planet's color, left over alone)
                if (q[i].kind == 2 && (std::find(frames.begin(), frames.end(), q[i].button) != frames.end() || (b[3] - b[1] < 8.f && b[2] - b[0] > 200.f))) { mv[i].keep = 0; continue; }
                if (b[0] < 0.f || b[2] > top) { mv[i].cropped = 1; mv[i].crop[0] = 0.f; mv[i].crop[1] = -4000.f; mv[i].crop[2] = top; mv[i].crop[3] = 4000.f; }
                // (its span across: the rows' pictures, a column wide: 256 x 20..70)
                if (q[i].kind == 2 && b[3] - b[1] > 240.f && b[3] - b[1] < 270.f && b[2] - b[0] >= 20.f && b[2] - b[0] <= 70.f) { L[1] = std::min(L[1], b[1]); L[3] = std::max(L[3], b[3]); }
            }
            {   // Steady across a turn (the rows' pictures animate as the game slides from planet to planet, so their span
                // changed: the list jumped about): from the left end of a column's first mission (M01 Excelcion, M02
                // Bion, M03 Talvania, and Hard Mode's H01-H03; the columns 201 units apart, the rows left-aligned 51 units
                // from their column's left edge), the three columns' span: Excelcion's left edge to Talvania's right
                static const uint32_t first[2][3] = {{0xBC742D36u, 0xB6FED8DCu, 0xB3160F30u}, {0x25AA2EB9u, 0x493F551Fu, 0x5D4AE9F3u}};
                float anchor = -1e9f;
                for (int i = 0; i < n && anchor < -1e8f; i++) {   // (whether shown now or not: scrolled out above, they are
                    // still where the game has them; 2026-12-08, the user's clip: with them dropped, moving down the list
                    // resized it)
                    if (q[i].kind != 4) continue;
                    for (int m = 0; m < 2; m++)
                        for (int c = 0; c < 3; c++)
                            if (q[i].key == first[m][c]) {
                                float b[4]; touch_box(i, b);
                                for (int j = 0; j < n; j++) if (q[j].inst == q[i].inst) { float e[4]; touch_box(j, e); b[3] = std::max(b[3], e[3]); }
                                anchor = b[3] + 201.f * static_cast<float>(c);   // (Excelcion's first mission's left end)
                            }
                }
                thread_local float last[2]; thread_local double at = 0.;   // (while a screen is rebuilt, none: the last)
                const double now = NowS();
                if (anchor > -1e8f) { L[1] = anchor - 609.f; L[3] = anchor + 51.f; last[0] = L[1]; last[1] = L[3]; at = now; }
                else if (now - at < 1.) { L[1] = last[0]; L[3] = last[1]; }
            }
            if (L[3] > L[1]) {
                const float mx = 240.f * .02f, my = mx / std::max(k, 1.f), gx = 2.f * mx, gy = 2.f * my;
                const float sq = k > 1.f ? 1.f / k : 1.f;
                const float brief = ms_brief_bottom > 0.f ? ms_brief_bottom : 240.f - mx - 112.5f * .46f;   // (the briefing's bottom; before the first: about where it goes)
                const float pleft = ms_planet_left > 0.f ? ms_planet_left : 200.f - 200.f * sq + 150.f * sq;
                const float ptop = ms_planet_top > 0.f ? ms_planet_top : 61.f;
                const float lw = ms_lobby_w > 0.f ? ms_lobby_w : 60.f, lht = ms_lobby_h > 0.f ? ms_lobby_h : 40.f;
                const float h = L[2] - L[0], w = L[3] - L[1];
                // (2026-12-08, the user's screenshot with the space for each drawn in: the missions across the whole
                // width between the briefing's band at the top and the planet's name at the bottom, as large as that
                // takes, in its middle)
                (void)pleft; (void)lw;
                const float base = std::max(ptop, lht) + 1.f, roof = brief - mx * .5f;
                const bool across = true;
                const float sx = std::clamp(std::min((roof - base) / h, (400.f - 2.f * my) * k / w), .2f, 1.2f), sy = sx / k;
                const float r0 = my, r1 = 400.f - my;
                pl->sx = sx; pl->sy = sy;
                // (not in whole pixels of the 3DS's screen, a 400th of the view each: 2026-12-13, the user: "the mission
                // selects shake when you move left or right between them": the game slides the list by parts of one, and
                // what was rounded each frame to hold it still hopped back and forth until the slide was over)
                pl->x0 = base + (roof - base - h * sx) * .5f - L[0] * sx;
                pl->y0 = r0 + (r1 - r0 - w * sy) * .5f - L[1] * sy;
                ms_title[0] = ms_title[1] = ms_title[2] = ms_title[3] = 0.f;
                if (T[2] > T[0]) {   // the title at the view's top-left (its own units: the list's scale)
                    const float dx = (240.f - mx - static_cast<float>(pl->x0)) / sx - T[2], dy = (400.f - my - static_cast<float>(pl->y0)) / sy - T[3];
                    for (int i = 0; i < n; i++) if (mv[i].keep && q[i].button == title) { mv[i].dx += dx; mv[i].dy += dy; }
                    ms_title[0] = 240.f - mx - (T[2] - T[0]) * sx; ms_title[1] = 400.f - my - (T[3] - T[1]) * sy; ms_title[2] = 240.f - mx; ms_title[3] = 400.f - my;
                }
                // Across the whole width (2026-12-08, the user: "then resize them to fill in more of that screen. that may
                // mean 'stretching' the textures"): the rows' pictures and the lines across them widened from the list's
                // middle; the names, medals and badges at their size, kept at their row's left end or right end (by
                // which half of the row they sit in), as far in as the game has them; what sits in a row's middle kept
                // there (a new mission's small yellow "New!" tag and its text: 2026-12-13, the user's clip, "a weird
                // yellow box within the box": both a unit or so off the middle, the text went to one end or the other
                // from frame to frame, out of its tag). A name stays at the left however long it is
                const float cl = (L[1] + L[3]) * .5f, wide = std::max(1.f, (r1 - r0) / (w * sy));
                if (wide > 1.01f) {
                    // (each row: its picture's box, and its ends where its art shows: the pictures have clear margins, which
                    // the widening widens too, so the names and medals keep to the art's ends)
                    struct RowB { float b[4], l, r; };
                    std::vector<RowB> rowsb;
                    for (int i = 0; i < n; i++) {
                        if (!mv[i].keep || mv[i].dialog || q[i].button == title || q[i].kind != 2) continue;
                        float b[4]; touch_box(i, b);
                        if (b[3] - b[1] >= 240.f && b[3] - b[1] <= 520.f && b[2] - b[0] >= 20.f && b[2] - b[0] <= 70.f) {
                            RowB r{{b[0], b[1], b[2], b[3]}, b[3], b[1]};
                            float a[4];
                            if (q[i].rgba[3] > .5f && ArtBox(q[i], a)) { r.l = a[3]; r.r = a[1]; }
                            bool dup = false;
                            for (RowB& e : rowsb)
                                if (std::fabs(e.b[0] - b[0]) < 1.f && std::fabs(e.b[1] - b[1]) < 1.f) { dup = true; e.l = std::min(e.l, r.l); e.r = std::max(e.r, r.r); }
                            if (!dup) rowsb.push_back(r);
                        }
                    }
                    struct TB { uint32_t inst; float b[4]; };
                    std::vector<TB> tbs;
                    for (int i = 0; i < n; i++) {
                        if (q[i].kind != 4) continue;
                        TB* t = nullptr;
                        for (TB& e : tbs) if (e.inst == q[i].inst) { t = &e; break; }
                        if (!t) { tbs.push_back({q[i].inst, {1e9f, 1e9f, -1e9f, -1e9f}}); t = &tbs.back(); }
                        float b[4]; touch_box(i, b);
                        t->b[0] = std::min(t->b[0], b[0]); t->b[1] = std::min(t->b[1], b[1]); t->b[2] = std::max(t->b[2], b[2]); t->b[3] = std::max(t->b[3], b[3]);
                    }
                    for (int i = 0; i < n; i++) {
                        if (!mv[i].keep || mv[i].dialog || q[i].button == title) continue;
                        float b[4]; touch_box(i, b);
                        if (q[i].kind == 2 && b[3] - b[1] >= 100.f) { mv[i].stretch = wide; mv[i].stretch_c = cl; continue; }
                        if (q[i].kind == 4) for (const TB& t : tbs) if (t.inst == q[i].inst) { std::memcpy(b, t.b, sizeof b); break; }
                        const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                        const RowB* row = nullptr;
                        for (const RowB& r : rowsb) if (cx > r.b[0] && cx < r.b[2] && cy > r.b[1] && cy < r.b[3]) { row = &r; break; }
                        if (row) {
                            const float mid = (row->b[1] + row->b[3]) * .5f;
                            const bool named = q[i].kind == 4 && row->b[3] - b[3] < 70.f;   // (names begin 51 in from the row's left)
                            mv[i].dy += ((named ? row->l : std::fabs(cy - mid) < 16.f ? mid : cy > mid ? row->l : row->r) - cl) * (wide - 1.f);
                        } else mv[i].dy += (cy - cl) * (wide - 1.f);
                    }
                }
                ms_stretch.store(wide, std::memory_order_relaxed); ms_stretch_c.store(cl, std::memory_order_relaxed);
                ms_until.store(NowS() + .3, std::memory_order_relaxed);
                menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
                menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
                static int told = -1; static float told_s;
                if (told != (across ? 1 : 0) || std::fabs(sx - told_s) > .02f) { told = across ? 1 : 0; told_s = sx; std::fprintf(stderr, "menu: the mission select: all its planets' missions at %.2f (%.0f x %.0f of the touch screen's pixels) across the view between the briefing and the planet's name (%.0f..%.0f up), its title at the top-left\n", sx, w, h, base, roof); }
            }
        }
        if (screen == kScreenLobby) {
            // The game's lobby on one screen (2026-12-09, the user's Steam clip of it beside Azahar's: "We should essentially
            // display the entire top screen in its entirety ... Put the text "Accept (A)", "Back (B)", "Message Options
            // (Y)" on the bottom right of the screen stacked up. A on top of the tower, then B, then Y. Customize and Ready
            // sit to the left and right of the screen respectively above the player names but below the mission
            // description"): the top screen as the game draws it, all of it (its briefing, the four pads, the players'
            // names under them: ff_anark_top_layout leaves it alone); of the touch screen only its two buttons, at the
            // touch screen's own size against the view's left and right edges, in the middle of the band between the
            // briefing's bottom and the players' emblems (and the hints at the right); and its button hints (the
            // footer's), each with its button's icon after its word, stacked at the view's bottom-right. Its title,
            // its players' list (the top screen names them) and "Preparing" are left out.
            auto grow_box = [](float u[4], const float b[4]) { u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]); };
            // (its buttons: symbols holding a text inside a picture of a button's size, 85..125 x 38..64 units)
            struct Btn { uint32_t button; float b[4], art[4]; bool art_ok; };
            std::vector<Btn> btns;
            for (int i = 0; i < n; i++) {
                if (mv[i].dialog || q[i].kind != 2 || !q[i].button || q[i].additive) continue;
                float b[4]; touch_box(i, b);
                const float w = b[3] - b[1], h = b[2] - b[0];
                if (w < 85.f || w > 125.f || h < 38.f || h > 64.f) continue;
                bool text = false;
                for (int j = 0; j < n && !text; j++) {
                    if (q[j].kind != 4 || q[j].button != q[i].button) continue;
                    float t[4]; touch_box(j, t);
                    const float cx = (t[0] + t[2]) * .5f, cy = (t[1] + t[3]) * .5f;
                    text = cx > b[0] && cx < b[2] && cy > b[1] && cy < b[3];
                }
                if (!text) continue;
                Btn* e = nullptr;
                for (Btn& x : btns) if (x.button == q[i].button) e = &x;
                if (!e) { btns.push_back({q[i].button, {1e9f, 1e9f, -1e9f, -1e9f}, {1e9f, 1e9f, -1e9f, -1e9f}, false}); e = &btns.back(); }
                grow_box(e->b, b);
                float a[4];
                if (q[i].rgba[3] > .3f && ArtBox(q[i], a)) { grow_box(e->art, a); e->art_ok = true; }   // (where its frame shows)
            }
            // (its hints: the texts of movies whose every piece lies in the touch screen's bottom 35 units; each drawn
            // twice, a shadow and itself, so one line per string key)
            bool low[32], has_text[32] = {};
            for (bool& f : low) f = true;
            for (int i = 0; i < n; i++) {
                float b[4]; touch_box(i, b);
                if (b[2] > 35.f && q[i].rgba[3] > .04f) low[q[i].layer & 31] = false;   // (not for a clear piece: "Press A to Skip" left there)
                if (q[i].kind == 4) has_text[q[i].layer & 31] = true;
            }
            auto icon_rank = [](uint32_t ch) {   // (the game's button icons, rf/ff_glyphs.cpp: A, B, Y, X first, in that order)
                switch (ch) {
                case 0x00B5: return 0; case 0x0183: return 1; case 0x266A: return 2; case 0x02A3: return 3;
                case 0x0279: case 0x0287: case 0x049B: case 0x0460: case 0x02A4: case 0x05D0: case 0x0193: case 0x266F: return 4;
                default: return -1;
                }
            };
            struct Line { uint32_t key; int rank; float b[4]; std::vector<int> quads; };
            std::vector<Line> lines;
            std::vector<float> icon_dy(static_cast<std::size_t>(n), 0.f);
            {
                std::vector<uint32_t> insts;
                for (int i = 0; i < n; i++)
                    if (!mv[i].dialog && q[i].kind == 4 && low[q[i].layer & 31] && has_text[q[i].layer & 31] && std::find(insts.begin(), insts.end(), q[i].inst) == insts.end())
                        insts.push_back(q[i].inst);
                for (uint32_t inst : insts) {
                    // its word's glyphs and its icon's (spaces left out); the icon put after the word, as far from it
                    // as it was before it
                    float W[4] = {1e9f, 1e9f, -1e9f, -1e9f}, I[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                    int rank = -1; uint32_t key = 0;
                    std::vector<int> mine;
                    for (int i = 0; i < n; i++) {
                        if (q[i].inst != inst || q[i].kind != 4) continue;
                        mine.push_back(i); key = q[i].key;
                        if (q[i].ch == 32) continue;
                        float b[4]; touch_box(i, b);
                        const int r = icon_rank(q[i].ch);
                        if (r >= 0) { grow_box(I, b); if (rank < 0 || r < rank) rank = r; }
                        else grow_box(W, b);
                    }
                    float B[4] = {W[0], W[1], W[2], W[3]};
                    if (I[2] > I[0] && W[2] > W[0]) {
                        float d = 0.f;
                        if (I[1] >= W[3] - .5f) d = (W[1] - (I[1] - W[3])) - I[3];   // (before the word: the buffer's y runs in from the right)
                        for (int i : mine) if (icon_rank(q[i].ch) >= 0) icon_dy[static_cast<std::size_t>(i)] = d;
                        const float moved[4] = {I[0], I[1] + d, I[2], I[3] + d};
                        grow_box(B, moved);
                    } else if (I[2] > I[0]) std::memcpy(B, I, sizeof B);
                    if (!(B[2] > B[0])) continue;
                    Line* l = nullptr;
                    for (Line& e : lines) if (e.key == key) l = &e;
                    if (!l) { lines.push_back({key, rank < 0 ? 9 : rank, {1e9f, 1e9f, -1e9f, -1e9f}, {}}); l = &lines.back(); }
                    grow_box(l->b, B);
                    l->quads.insert(l->quads.end(), mine.begin(), mine.end());
                }
                std::stable_sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) { return a.rank < b.rank; });
            }
            {   // (always, also with neither: after READY the game takes its buttons and hints away and shows its title,
                // the players' row and "Ready"; 2026-12-09, the user's clip at 2:07: "why did all that stuff appear on
                // screen. remove it": the lobby fell back to the plain layout, which drew them over the briefing)
                for (int i = 0; i < n; i++) if (!mv[i].dialog) { mv[i].keep = 0; mv[i].dx = mv[i].dy = 0.f; mv[i].shadow = 0.f; }
                const float mx = 240.f * .02f, my = mx / std::max(k, 1.f);
                const float S = 1.f, g = .85f / S;   // (the buttons at the touch screen's size; the hints a little smaller)
                // the hints: from the bottom up (the last in A, B, Y order at the bottom), right-aligned at the view's edge
                const float lh = 18.f;   // (the hints' font's line with its shadow; measured lines changed as they came in)
                const float pitch = lh * g;
                const int nl = static_cast<int>(lines.size());
                struct Reg { float b[4], gx, gy, g, dx, dy; };
                std::vector<Reg> regs;
                for (int li = 0; li < nl; li++) {
                    const Line& l = lines[static_cast<std::size_t>(li)];
                    const int from_bottom = nl - 1 - li;
                    const float tx = mx / S + static_cast<float>(from_bottom) * pitch, ty = mx / S;   // (its bottom-right corner)
                    const float gx = l.b[0], gy = l.b[1], dx = tx - gx, dy = ty - gy;
                    for (int i : l.quads) {
                        mv[i].keep = 1; mv[i].grow = g; mv[i].grow_x = gx; mv[i].grow_y = gy;
                        mv[i].dx = dx; mv[i].dy = dy + icon_dy[static_cast<std::size_t>(i)] * g;
                    }
                    regs.push_back({{tx, ty, tx + (l.b[2] - l.b[0]) * g, ty + (l.b[3] - l.b[1]) * g}, gx, gy, g, dx, dy});
                }
                // (as if all three hints showed: the game brings the buttons in before the hints, and the buttons moved up
                // as these came)
                const float stack_top = (mx / S + static_cast<float>(std::max(nl, 3)) * pitch) * S;   // (the buffer's units)
                // the buttons: in the band between the players' emblems (the top screen's, up to 34 units) or the hints,
                // and the briefing's bottom (its dark fill ends 124.6 up)
                const float lo = std::max(34.f, stack_top) + mx, hi = 124.6f - mx, xc = (lo + hi) * .5f;
                for (const Btn& bt : btns) {
                    const float* a = bt.art_ok ? bt.art : bt.b;
                    const bool left = (a[1] + a[3]) * .5f > 160.f;   // (the buffer's y runs in from the right)
                    const float dx = xc / S - (a[0] + a[2]) * .5f;
                    const float dy = left ? (400.f - my) * k / S - a[3] : my * k / S - a[1];
                    for (int i = 0; i < n; i++) {
                        if (mv[i].dialog || q[i].button != bt.button) continue;
                        mv[i].keep = 1; mv[i].dx = dx; mv[i].dy = dy;
                        if (q[i].kind == 2 && !q[i].additive) mv[i].shadow = 1.9f;   // (darker, as the menus' tiles)
                    }
                    regs.push_back({{bt.b[0] + dx, bt.b[1] + dy, bt.b[2] + dx, bt.b[3] + dy}, 0.f, 0.f, 1.f, dx, dy});
                }
                pl->sx = S; pl->sy = S / k; pl->x0 = 0; pl->y0 = 0;
                menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
                menu_x0.store(0.f, std::memory_order_relaxed); menu_y0.store(0.f, std::memory_order_relaxed);
                int nreg = 0;
                for (const Reg& r : regs) {
                    if (nreg >= 8) break;
                    const float v[9] = {r.b[0], r.b[1], r.b[2], r.b[3], r.gx, r.gy, r.g, r.dx, r.dy};
                    for (int c = 0; c < 9; c++) lobby_reg[nreg][c].store(v[c], std::memory_order_relaxed);
                    nreg++;
                }
                lobby_nreg.store(nreg, std::memory_order_relaxed);
                lobby_until.store(NowS() + .3, std::memory_order_relaxed);
                static int told = -1;
                const int now = static_cast<int>(btns.size()) * 16 + nl;
                if (now != told) {
                    told = now;
                    std::string order;
                    for (const Line& l : lines) { if (!order.empty()) order += ", "; order += l.rank == 0 ? "A" : l.rank == 1 ? "B" : l.rank == 2 ? "Y" : l.rank == 3 ? "X" : "?"; }
                    std::fprintf(stderr, "menu: the lobby on one screen: the top screen whole; %zu buttons at the view's edges (%.0f..%.0f up), %d hints stacked at the bottom-right (%s, each icon after its word); its title and players' list left out\n",
                                 btns.size(), lo, hi, nl, order.c_str());
                }
            }
        }
        if (!pl->dialog && screen == kScreenMessages) {
            // The lobby's Message Options (2026-12-09, the user's clip at 44 s: "only show the messages and not the
            // mission information on top. the messages should appear like they did in the other messages work we did.
            // smooth transitions between all boxes, one backdrop behind them all"): as Set Preset (below), its sixteen
            // messages (four columns: the game has two of them past the touch screen's right edge, its second page)
            // all shown in the view's middle on one dark box, held still as the game slides from page to page (placed
            // by the rows' span, which moves as one), their texts at full strength (the game dims a page's), the rows'
            // own bars left out but the cursor's (its bar, brackets and glow), the page arrow beside Back left out
            // (no other page), Back where the game has it; the top screen's own 2D (the briefing, the names) none
            // (ff_anark_top_layout)
            constexpr uint32_t kBack = 0x67A40957u;
            std::vector<uint32_t> rows;
            uint32_t back = 0;
            for (int i = 0; i < n; i++) {
                if (q[i].kind != 4 || !q[i].button) continue;
                if (MessageRowKey(q[i].key) && std::find(rows.begin(), rows.end(), q[i].button) == rows.end()) rows.push_back(q[i].button);
                if (q[i].key == kBack) back = q[i].button;
            }
            // each row's own bar (its one picture; the cursor's row has more), the span of them all
            std::vector<int> pics(rows.size(), 0);
            for (int i = 0; i < n; i++) {
                if (q[i].kind != 2 || mv[i].dialog) continue;
                const auto it = std::find(rows.begin(), rows.end(), q[i].button);
                if (it != rows.end()) pics[static_cast<std::size_t>(it - rows.begin())]++;
            }
            float L[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            std::vector<uint32_t> boxed;
            for (int i = 0; i < n; i++) {
                if (q[i].kind != 2 || mv[i].dialog || q[i].additive == 0) continue;   // (the bars are additive)
                const auto it = std::find(rows.begin(), rows.end(), q[i].button);
                if (it == rows.end() || std::find(boxed.begin(), boxed.end(), q[i].button) != boxed.end()) continue;
                float b[4]; touch_box(i, b);
                if (b[3] - b[1] < 120.f || b[3] - b[1] > 180.f || b[2] - b[0] > 50.f) continue;   // (a bar: 150 x 36; not the glow)
                boxed.push_back(q[i].button);
                L[0] = std::min(L[0], b[0]); L[1] = std::min(L[1], b[1]); L[2] = std::max(L[2], b[2]); L[3] = std::max(L[3], b[3]);
            }
            if (L[3] > L[1] && rows.size() >= 8) {
                const float dy = 160.f - (L[1] + L[3]) * .5f;   // (the rows' middle at the touch screen's: the view's)
                for (int i = 0; i < n; i++) {
                    if (mv[i].dialog) continue;
                    const auto it = std::find(rows.begin(), rows.end(), q[i].button);
                    if (it != rows.end()) {
                        mv[i].keep = 1; mv[i].dy += dy;
                        if (q[i].kind == 4) mv[i].alpha = 1.f;
                        else if (pics[static_cast<std::size_t>(it - rows.begin())] == 1) mv[i].keep = 0;   // (a row's bar)
                        continue;
                    }
                    if (back && q[i].button == back) continue;   // (Back where the game has it)
                    // what else is left of the movie: the page arrow (pictures alone beside Back) and the like
                    if (mv[i].keep && q[i].kind == 2) {
                        bool texted = false;
                        for (int j = 0; j < n && !texted; j++) texted = q[j].kind == 4 && q[j].button == q[i].button;
                        if (!texted) mv[i].keep = 0;
                    }
                }
                const float wide = L[3] - L[1] + 20.f, tall = std::max(L[2], 90.f) - 20.f;   // (to Back's bottom, about 20 up)
                const float sx = std::clamp(std::min(240.f * .8f / tall, 400.f * k * .94f / wide), .35f, 1.f), sy = sx / k;
                pl->sx = sx; pl->sy = sy;
                pl->x0 = static_cast<int>(std::lround(120.f - 120.f * sx)); pl->y0 = static_cast<int>(std::lround(200.f - 160.f * sy));
                menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
                menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
                preset_lo.store(L[0], std::memory_order_relaxed); preset_hi.store(L[2], std::memory_order_relaxed); preset_dy.store(dy, std::memory_order_relaxed);
                preset_on.store(true, std::memory_order_relaxed);
                preset_buttons = rows;
                const float m = 8.f;   // (the cursor's glow reaches 6 past its bar)
                if (pl->cards < RF_OVERLAY_CARDS) {
                    float* c = pl->card[pl->cards++];
                    c[0] = std::max(0.f, pl->x0 + (L[0] - m) * sx); c[1] = std::max(0.f, pl->y0 + (L[1] + dy - m) * sy);
                    c[2] = std::min(240.f, pl->x0 + (L[2] + m) * sx); c[3] = std::min(400.f, pl->y0 + (L[3] + dy + m) * sy);
                    pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .01f; pl->card_rgba[2] = .03f; pl->card_rgba[3] = .88f;
                    preset_card = true;
                }
                static const bool trace = std::getenv("PWR_FF_MSG_TRACE") != nullptr;   // (a test: each frame's rows' span)
                if (trace) std::fprintf(stderr, "messages: span %.1f..%.1f x %.1f..%.1f, %zu rows, %zu bars, moved %.1f\n", L[0], L[2], L[1], L[3], rows.size(), boxed.size(), dy);
                static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: the lobby's messages: all %zu in the view's middle at %.2f, in one box (%.0f x %.0f of the touch screen's pixels), nothing of the top screen's own\n", rows.size(), sx, L[3] - L[1] + 2.f * m, L[2] - L[0] + 2.f * m); }
            }
        }
        if (!pl->dialog && screen == kScreenPreset) {
            // Set Preset (the user: "those messages need to be centered ... it also moves over on the screen and looks
            // goofy. we should be able to display all the messages at once"): its four columns of messages (two of them past
            // the touch screen's edge, scrolled in by the game) all shown, held in the view's middle whatever the scroll;
            // the rest (its title, OK) where the game has them, at the scale the list fits
            std::vector<uint32_t>& rows = preset_buttons;
            for (int i = 0; i < n; i++)
                if (q[i].kind == 4 && ((q[i].key & 0xFFFFFF00u) == 0xB2EC5B00u || (q[i].key & 0xFFFFFF00u) == 0x10FD3900u) && q[i].button && std::find(rows.begin(), rows.end(), q[i].button) == rows.end())
                    rows.push_back(q[i].button);
            float L[4] = {1e9f, 1e9f, -1e9f, -1e9f};   // (each row's picture: not the cursor's glow, a little wider)
            std::vector<uint32_t> boxed;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || q[i].kind != 2 || std::find(rows.begin(), rows.end(), q[i].button) == rows.end() ||
                    std::find(boxed.begin(), boxed.end(), q[i].button) != boxed.end()) continue;
                boxed.push_back(q[i].button);
                float b[4]; touch_box(i, b);
                L[0] = std::min(L[0], b[0]); L[1] = std::min(L[1], b[1]); L[2] = std::max(L[2], b[2]); L[3] = std::max(L[3], b[3]);
            }
            if (L[3] > L[1]) {
                const float dy = 160.f - (L[1] + L[3]) * .5f;
                for (int i = 0; i < n; i++) {
                    if (!mv[i].keep || mv[i].dialog) continue;
                    float b[4]; touch_box(i, b);
                    const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                    const bool row = std::find(rows.begin(), rows.end(), q[i].button) != rows.end();
                    if (row || (cx > L[0] && cx < L[2] && cy > L[1] && cy < L[3] && q[i].button != ok_button)) mv[i].dy += dy;   // (and the presets' pad icons)
                }
                const float wide = L[3] - L[1] + 20.f;
                const float sx = std::clamp(std::min(240.f * .8f / 240.f, 400.f * k * .94f / wide), .35f, 1.f), sy = sx / k;
                pl->sx = sx; pl->sy = sy;
                pl->x0 = static_cast<int>(std::lround(120.f - 120.f * sx)); pl->y0 = static_cast<int>(std::lround(200.f - 160.f * sy));
                menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
                menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
                preset_lo.store(L[0], std::memory_order_relaxed); preset_hi.store(L[2], std::memory_order_relaxed); preset_dy.store(dy, std::memory_order_relaxed);
                preset_on.store(true, std::memory_order_relaxed);
                // One dark box around the messages (2026-12-06, the user's clip of moving the cursor across them: "some
                // boxes appear in different locations ... This very inconsistent. I think it would look better if you just
                // put a box around the section"): the box is where the game puts its sixteen rows (each row's bar, the
                // rows drawn from what was kept included), a little wider all round than the cursor's glow; the rows' own
                // bars are left out (the game's and the kept ones' differed as it scrolled), and so are the cards behind
                // each text (below). The cursor's row (its bar, glow and brackets) and the pad's markers stay.
                std::vector<int> pics(rows.size(), 0);
                for (int i = 0; i < n; i++) {
                    if (q[i].kind != 2) continue;
                    const auto it = std::find(rows.begin(), rows.end(), q[i].button);
                    if (it != rows.end()) pics[static_cast<std::size_t>(it - rows.begin())]++;
                }
                for (int i = 0; i < n; i++) {
                    if (q[i].kind != 2) continue;
                    const auto it = std::find(rows.begin(), rows.end(), q[i].button);
                    if (it != rows.end() && pics[static_cast<std::size_t>(it - rows.begin())] == 1) mv[i].keep = 0;   // (a row's bar; the cursor's has more)
                }
                // The page arrows beside OK (2026-12-06, the user: "the arrows to left or right of OK need to be
                // removed"): with all four columns shown there is no other page; they are the symbols of pictures alone
                // (no text) level with OK's text
                float okb[2] = {1e9f, -1e9f};
                std::vector<uint32_t> texted;
                for (int i = 0; i < n; i++) {
                    if (q[i].kind != 4 || !q[i].button) continue;
                    texted.push_back(q[i].button);
                    if (q[i].button == ok_button) for (int c = 0; c < 4; c++) { okb[0] = std::min(okb[0], q[i].bx[c]); okb[1] = std::max(okb[1], q[i].bx[c]); }
                }
                for (int i = 0; i < n && okb[1] > okb[0]; i++) {
                    if (q[i].kind != 2 || !q[i].button || q[i].button == ok_button || std::find(texted.begin(), texted.end(), q[i].button) != texted.end()) continue;
                    const float cx = (q[i].bx[0] + q[i].bx[1] + q[i].bx[2] + q[i].bx[3]) * .25f;
                    if (cx > okb[0] && cx < okb[1]) mv[i].keep = 0;
                }
                const float m = 8.f;   // (the cursor's glow reaches 6 past its bar)
                if (pl->cards < RF_OVERLAY_CARDS) {
                    float* c = pl->card[pl->cards++];
                    c[0] = std::max(0.f, pl->x0 + (L[0] - m) * sx); c[1] = std::max(0.f, pl->y0 + (L[1] + dy - m) * sy);
                    c[2] = std::min(240.f, pl->x0 + (L[2] + m) * sx); c[3] = std::min(400.f, pl->y0 + (L[3] + dy + m) * sy);
                    pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .01f; pl->card_rgba[2] = .03f; pl->card_rgba[3] = .88f;
                    preset_card = true;
                }
                static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: Set Preset: its %zu messages in the view's middle, at %.2f, in one box (%.0f x %.0f of the touch screen's pixels)\n", rows.size(), sx, L[3] - L[1] + 2.f * m, L[2] - L[0] + 2.f * m); }
            }
            static const bool trace = std::getenv("PWR_FF_PRESET_TRACE") != nullptr;   // (a test: each frame's box)
            if (trace && preset_card) std::fprintf(stderr, "preset: box %.1f %.1f %.1f %.1f at %.3f, %zu rows\n", pl->card[pl->cards - 1][0], pl->card[pl->cards - 1][1], pl->card[pl->cards - 1][2], pl->card[pl->cards - 1][3], pl->sx, rows.size());
            else if (trace) std::fprintf(stderr, "preset: no box (%zu rows)\n", rows.size());
        }
        auto placed_box = [&](int i, float b[4]) {
            b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f;
            for (int c = 0; c < 4; c++) {
                float bx = q[i].bx[c], by = q[i].by[c];
                if (mv[i].grow > 0.f) { bx = mv[i].grow_x + (bx - mv[i].grow_x) * mv[i].grow; by = mv[i].grow_y + (by - mv[i].grow_y) * mv[i].grow; }   // (as pica.c)
                const float x = pl->x0 + (bx + mv[i].dx) * pl->sx, y = pl->y0 + (by + mv[i].dy) * pl->sy;
                b[0] = std::min(b[0], x); b[1] = std::min(b[1], y); b[2] = std::max(b[2], x); b[3] = std::max(b[3], y);
            }
        };
        float u[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        menu_rects.clear(); menu_pics.clear();
        for (int i = 0; i < n; i++) {
            if (!mv[i].keep || mv[i].dialog) continue;
            float b[4]; placed_box(i, b);
            if (b[2] - b[0] > 240.f * .8f && b[3] - b[1] > 400.f * .8f) continue;   // (a backdrop)
            u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]);
            if (q[i].kind == 2 && q[i].rgba[3] > .05f && !q[i].additive)
                menu_pics.push_back({q[i], mv[i].dx, mv[i].dy, mv[i].grow, mv[i].grow_x, mv[i].grow_y, static_cast<float>(pl->x0), static_cast<float>(pl->y0), pl->sx, pl->sy});
            if (q[i].kind == 4 && q[i].rgba[3] > .05f) menu_rects.push_back({b[0], b[1], b[2], b[3]});   // (its texts: a picture's quad holds much clear)
            if (screen == kScreenPreset && ok_button && q[i].button == ok_button && q[i].kind == 4) {   // (Set Preset: its description under the OK)
                if (!top_anchor) { std::memcpy(anchor_box, b, sizeof b); top_anchor = true; }
                anchor_box[0] = std::min(anchor_box[0], b[0]); anchor_box[1] = std::min(anchor_box[1], b[1]);
                anchor_box[2] = std::max(anchor_box[2], b[2]); anchor_box[3] = std::max(anchor_box[3], b[3]);
            }
        }
        if (u[2] > u[0]) { std::memcpy(menu_box, u, sizeof u); top_allowed = true; }
        else if (pl->dialog) { menu_box[0] = menu_box[1] = 0.f; menu_box[2] = 240.f; menu_box[3] = 400.f; top_allowed = true; }   // (a dialog alone)
        // A dark box behind a text not on a picture of its own (2026-12-04, the user of Edit Voice: "a darker background is
        // needed for the language", "the text at the top is difficult to read. The Edit Voice"; of Paint Jobs: "The Paint
        // Jobs text is hard to read"): the texts as placed, a little wider; boxes that meet made one ("those box overlap the
        // Language box and it looks wrong"). Not on a tile (its picture under the text), not the Controls screen (its card),
        // not Paint Jobs (its one box).
        if (!ff_anark_controls_shown() && !paint_card && screen != kScreenMissions && screen != kScreenLoadout && !side_placed) {
            struct Pic { uint32_t button; float b[4]; };
            std::vector<Pic> pics;
            for (int i = 0; i < n; i++) {
                const RfAnarkQuad& a = q[i];
                const bool yellow = a.rgba[0] > .9f && a.rgba[1] > .9f && a.rgba[2] < .2f;
                if (!mv[i].keep || mv[i].dialog || a.kind != 2 || !a.button || a.additive || yellow) continue;
                Pic p{a.button, {}}; touch_box(i, p.b); pics.push_back(p);
            }
            struct Word { uint32_t inst, button; float t[4], b[4]; };
            std::vector<Word> words;
            for (int i = 0; i < n; i++) {
                const RfAnarkQuad& a = q[i];
                if (!mv[i].keep || mv[i].dialog || a.kind != 4) continue;
                Word* w = nullptr;
                for (Word& e : words) if (e.inst == a.inst) { w = &e; break; }
                if (!w) { words.push_back({a.inst, a.button, {1e9f, 1e9f, -1e9f, -1e9f}, {1e9f, 1e9f, -1e9f, -1e9f}}); w = &words.back(); }
                float t[4], b[4]; touch_box(i, t); placed_box(i, b);
                w->t[0] = std::min(w->t[0], t[0]); w->t[1] = std::min(w->t[1], t[1]); w->t[2] = std::max(w->t[2], t[2]); w->t[3] = std::max(w->t[3], t[3]);
                w->b[0] = std::min(w->b[0], b[0]); w->b[1] = std::min(w->b[1], b[1]); w->b[2] = std::max(w->b[2], b[2]); w->b[3] = std::max(w->b[3], b[3]);
            }
            std::vector<std::array<float, 4>> boxes;
            const float mx = 1.f, my = 4.f / std::max(k, 1.f);
            for (const Word& w : words) {
                if (!(w.b[2] > w.b[0])) continue;
                if (preset_card && std::find(preset_buttons.begin(), preset_buttons.end(), w.button) != preset_buttons.end()) continue;   // (in Set Preset's box)
                const float cx = (w.t[0] + w.t[2]) * .5f, cy = (w.t[1] + w.t[3]) * .5f;
                bool on = false;
                for (const Pic& p : pics) on |= p.button == w.button && cx > p.b[0] && cx < p.b[2] && cy > p.b[1] && cy < p.b[3];
                if (on) continue;
                boxes.push_back({std::max(0.f, w.b[0] - mx), std::max(0.f, w.b[1] - my), std::min(240.f, w.b[2] + mx), std::min(400.f, w.b[3] + my)});
            }
            for (bool merged = true; merged; ) {   // (boxes that meet: one)
                merged = false;
                for (std::size_t a = 0; a < boxes.size() && !merged; a++)
                    for (std::size_t b = a + 1; b < boxes.size() && !merged; b++) {
                        auto& A = boxes[a]; const auto& B = boxes[b];
                        if (A[0] <= B[2] + .5f && A[2] >= B[0] - .5f && A[1] <= B[3] + .5f && A[3] >= B[1] - .5f) {
                            A = {std::min(A[0], B[0]), std::min(A[1], B[1]), std::max(A[2], B[2]), std::max(A[3], B[3])};
                            boxes.erase(boxes.begin() + static_cast<std::ptrdiff_t>(b)); merged = true;
                        }
                    }
            }
            for (const auto& c : boxes) if (pl->cards < RF_OVERLAY_CARDS) std::memcpy(pl->card[pl->cards++], c.data(), sizeof(float) * 4);
            // (Set Preset's box as dark as its description's card under the OK)
            if (pl->cards) { pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .01f; pl->card_rgba[2] = .03f; pl->card_rgba[3] = preset_card ? .88f : .7f; }
        }
        // The tiles darker (2026-12-03, the user of the main menu's Campaign, Blast Ball, Training...: "kinda hard to read.
        // can you increase the opacity so they appear darker/easier to read"): each button's picture drawn first in black,
        // under itself (pica.c overlay_shadows), so the bright scene behind shows through less; not the yellow "New!"
        // badges, not glows (additive), not the Controls screen (its card), not Paint Jobs (2026-12-04, the user: "remove
        // the box you added to the back of the locks themselves there. it's not needed on this screen")
        if (!ff_anark_controls_shown() && screen != kScreenPaint && screen != kScreenLoadout)   // (the loadout: on its card)
            for (int i = 0; i < n; i++) {
                const RfAnarkQuad& a = q[i];
                const bool yellow = a.rgba[0] > .9f && a.rgba[1] > .9f && a.rgba[2] < .2f;
                if (mv[i].keep && !mv[i].dialog && a.kind == 2 && a.button && !a.additive && !yellow) mv[i].shadow = 1.9f;
            }
    }
    return r;
}

// The top screen's own text boxes over the menu (2026-12-03, the user's video of the main menu: the commander's "Go to
// MODs in the Customize menu..." and the descriptions ("Campaign: The Galactic Federation needs your help...") under the
// menu's tiles, "text upon text upon text"; "darken the background while the text box is on the screen until you press
// x (or A) to dismiss it", the descriptions "give a darker background"): drawn again over the menu where the game shows
// them (its 2D squeezed toward the middle in a wider view, pica_sw.c). A typed message (the commander's) over a dark wash
// across the whole view, for as long as the game shows it; a sentence (a description) on a dark card of its own when it
// meets the menu.
static int TopLayout(RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl);
// The top screen's boxes drawn again, each piece under a mask cut to the mask's box (anark_draw.cpp AssignMasks; 2026-12-10,
// the user's clip of the loadout's briefing: the commander's portrait, a picture on black that its frame's mask cuts,
// drawn whole: a dark square past the frame, "dark boxes over the screen")
extern "C" int ff_anark_top_layout(RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    const int r = TopLayout(q, n, mv, pl);
    if (r) for (int i = 0; i < n; i++) {
        if (!mv[i].keep || !q[i].masked || !(q[i].mask[2] > q[i].mask[0]) || !(q[i].mask[3] > q[i].mask[1])) continue;
        // (where the mask's picture shows: its own box holds clear margins, the portrait's a few pixels past its frame)
        float m[4]; std::memcpy(m, q[i].mask, sizeof m);
        RfAnarkQuad mq; float art[4];
        if (ff_anark_mask_quad(q[i].masked, &mq) && ArtBox(mq, art)) {
            m[0] = std::max(m[0], art[0]); m[1] = std::max(m[1], art[1]); m[2] = std::min(m[2], art[2]); m[3] = std::min(m[3], art[3]);
        }
        if (!(m[2] > m[0]) || !(m[3] > m[1])) continue;
        if (!mv[i].cropped) { mv[i].cropped = 1; std::memcpy(mv[i].crop, m, sizeof mv[i].crop); continue; }
        mv[i].crop[0] = std::max(mv[i].crop[0], m[0]); mv[i].crop[1] = std::max(mv[i].crop[1], m[1]);
        mv[i].crop[2] = std::min(mv[i].crop[2], m[2]); mv[i].crop[3] = std::min(mv[i].crop[3], m[3]);
    }
    return r;
}
static int TopLayout(RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    pl->top = 0; pl->tcards = 0;
    static const bool off = std::getenv("PWR_FF_TOP_BOXES") && std::getenv("PWR_FF_TOP_BOXES")[0] == '0';   // (A/B)
    if (!top_allowed || n <= 0 || off) return 0;
    // Under a dialog (2026-12-04, the user, of leaving the MODs screen: "We don't need that whole giant box to pull up for
    // save changes. I think you can just have it say 'save changes?' with the save and cancel buttons below it"): none of
    // the top screen's 2D (its panels, descriptions, messages), the dialog alone over the scene
    hide_all.store(top_dialog, std::memory_order_relaxed);
    if (top_dialog) {
        hide_until.store(NowS() + .25, std::memory_order_relaxed);
        static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: under a dialog, none of the top screen's own 2D\n"); }
        return 0;
    }
    const float k = camera_k.load(std::memory_order_relaxed), s = k > 1.f ? 1.f / k : 1.f;
    const float ty0 = 200.f - 200.f * s;
    {   // PWR_FF_TOP_LOG=1: the top screen's quads (once a second): each element's first quad and its bounds (the buffer's,
        // before the squeeze)
        // (PWR_FF_TOP_LOG=<seconds under 1>, e.g. .001: that often, for an animation)
        static const bool on = std::getenv("PWR_FF_TOP_LOG") != nullptr; static double last;
        static const double every = on && std::atof(std::getenv("PWR_FF_TOP_LOG")) > 0. ? std::min(1., std::atof(std::getenv("PWR_FF_TOP_LOG"))) : 1.;
        if (on && NowS() - last >= every) {
            last = NowS();
            std::fprintf(stderr, "top: %d quads (screen %d)\n", n, top_screen);
            for (int i = 0; i < n; i++) {
                if (i && q[i].inst == q[i - 1].inst) continue;
                float b[4] = {1e9f, 1e9f, -1e9f, -1e9f}; int g = 0;
                for (int j = i; j < n && q[j].inst == q[i].inst; j++, g++)
                    for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], q[j].bx[c]); b[1] = std::min(b[1], q[j].by[c]); b[2] = std::max(b[2], q[j].bx[c]); b[3] = std::max(b[3], q[j].by[c]); }
                std::fprintf(stderr, "top: %4d L%03x kind %d inst %08x button %08x key %08x quads %3d box %6.1f %6.1f %6.1f %6.1f tex %08x dim %08x %s rgba %.3f %.3f %.3f %.3f\n",
                             i, q[i].layer, q[i].kind, q[i].inst, q[i].button, q[i].key, g, b[0], b[1], b[2], b[3], q[i].tex << 3, q[i].dim,
                             q[i].additive ? "add" : "alpha", q[i].rgba[0], q[i].rgba[1], q[i].rgba[2], q[i].rgba[3]);
                if (q[i].masked) std::fprintf(stderr, "top:        mask %d box %.1f %.1f %.1f %.1f\n", q[i].masked, q[i].mask[0], q[i].mask[1], q[i].mask[2], q[i].mask[3]);
            }
        }
    }
    // each movie: its class and extent as the game shows it (squeezed); each text (an element): its extent so, and before
    // the squeeze (the game's own draws of it), its glyphs
    struct Text { uint32_t inst, key, button; int movie; float b[4], r[4]; int glyphs; };
    std::vector<Text> texts;
    int cls[16] = {}; float mb[16][4];
    for (auto& b : mb) { b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f; }
    bool message = false;
    for (int i = 0; i < n; i++) {
        const int m = q[i].layer & 15;
        cls[m] |= q[i].layer & (RF_ANARK_TOP_MESSAGE | RF_ANARK_TOP_SENTENCE);
        message |= (q[i].layer & RF_ANARK_TOP_MESSAGE) != 0;
        Text* t = nullptr;
        if (q[i].kind == 4) {
            for (Text& e : texts) if (e.inst == q[i].inst) { t = &e; break; }
            if (!t) { texts.push_back({q[i].inst, q[i].key, q[i].button, m, {1e9f, 1e9f, -1e9f, -1e9f}, {1e9f, 1e9f, -1e9f, -1e9f}, 0}); t = &texts.back(); }
            t->glyphs++;
        }
        for (int c = 0; c < 4; c++) {
            const float x = q[i].bx[c], y = ty0 + q[i].by[c] * s;
            mb[m][0] = std::min(mb[m][0], x); mb[m][1] = std::min(mb[m][1], y); mb[m][2] = std::max(mb[m][2], x); mb[m][3] = std::max(mb[m][3], y);
            if (t) {
                t->b[0] = std::min(t->b[0], x); t->b[1] = std::min(t->b[1], y); t->b[2] = std::max(t->b[2], x); t->b[3] = std::max(t->b[3], y);
                t->r[0] = std::min(t->r[0], x); t->r[1] = std::min(t->r[1], q[i].by[c]); t->r[2] = std::max(t->r[2], x); t->r[3] = std::max(t->r[3], q[i].by[c]);
            }
        }
    }
    auto meets = [](const float a[4], const float b[4]) { return a[0] < b[2] && a[2] > b[0] && a[1] < b[3] && a[3] > b[1]; };
    for (int i = 0; i < n; i++) { mv[i] = RfOverlayMove{}; mv[i].top = 1; }
    {   // each message's start and end (2026-12-08: a view left dark after the mission select's notice; which movie held it)
        static int was = -1;
        int now = -1;
        for (int i = 0; i < n && message && !top_dialog; i++) if (q[i].layer & RF_ANARK_TOP_MESSAGE) { now = q[i].layer & 15; break; }
        if (now != was) {
            if (now >= 0) std::fprintf(stderr, "menu: a message of the top screen's (its movie in slot %d) over the menu, the view darkened\n", now);
            else if (was >= 0) std::fprintf(stderr, "menu: the top screen's message gone\n");
            was = now;
        }
    }
    if (top_screen == kScreenLoadout && !top_dialog) {
        // The loadout (2026-12-09 the commander's box over the touch screen; 12-10 the top screen's 2D beside the grid,
        // then over most of the view). Now (2026-12-10, the user's metroid2.png: "The messages in blue will be on the top
        // of the screen ... The players in lobby bar goes to bottom center"): the top screen's 2D in pieces, each at fd
        // (ff_anark_layout): the mission's panel at the top-left and the item's at the top-right, side by side (their
        // pieces by where the game has them: 141 units up and over the mission's, under 27 the players' bar, between the
        // item's); the players' bar at the bottom in the middle; the commander's box (his movie: the one that showed a
        // typed text this visit) at the top in the middle, where the panels go once he is done (the gear fills the band
        // below and the bottom's row is too low for it), as tall as the item's panel. The game's dim (its panels'
        // backdrop) not drawn (2026-12-10, the user: "remove the background filter"). Fixed boxes: a panel opening
        // or closing does not move the rest.
        thread_local int his = -1; thread_local double seen = 0.;
        const double now = NowS();
        if (now - seen > 1.) his = -1;
        seen = now;
        for (int i = 0; i < n; i++) if (q[i].layer & RF_ANARK_TOP_TYPED) his = q[i].layer & 15;
        const float f = loadout_fd, m = 6.f, W = 400.f * k;
        constexpr float kMw = 360.f, kIw = 392.f;   // (the panels' widths: 20..380 and 4..396 in from the right)
        const float lx = std::max(m, (W - ((kMw + kIw) * f + m)) * .5f);   // (the pair's left end, in from the view's left)
        // (each group: its point (the buffer's x up, y in from the right) and where it goes: x = tx, y = ty (in from the left))
        struct Group { float gx, gy, tx, ty; };
        const Group mission{238.f, 380.f, 240.f - m, lx};
        const Group item{151.f, 396.f, 240.f - m, lx + kMw * f + m};
        const Group bar{3.5f, 200.f, m, W * .5f};
        const float fc = std::clamp(std::min(123.f * f / 85.f, (W - 2.f * m) / 372.f), .3f, 1.2f);   // (his box: 15..100 up, 13..385 in)
        const Group his_box{100.f, 199.f, 240.f - m, W * .5f};
        // (Y, the game's toolkit view: "[Y] AMMO DETAILS" (9085FA3F) and a dark fill the screen's size, the mission's
        // panel gone; its frame and the Marine's emblem the game draws otherwise, where it has them (not its movies':
        // not moved): its text where the game has it too, with that frame; its fill left out (it would hide the gear))
        bool toolkit = false; uint32_t top_clock = 0;
        for (int i = 0; i < n; i++) { toolkit |= q[i].kind == 4 && q[i].key == 0x9085FA3Fu; if (q[i].kind == 4 && q[i].key == 0x772D29F0u) top_clock = q[i].button; }
        loadout_toolkit.store(toolkit, std::memory_order_relaxed);
        int kept = 0; float dim[4] = {0.f, 0.f, 0.f, 0.f};
        for (int i = 0; i < n; i++) {
            float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], q[i].bx[c]); b[1] = std::min(b[1], q[i].by[c]); b[2] = std::max(b[2], q[i].bx[c]); b[3] = std::max(b[3], q[i].by[c]); }
            mv[i].keep = 0;
            if (b[3] - b[1] > 800.f) continue;   // (a dark line far past both sides, another movie's: never shown here)
            const RfAnarkQuad& a = q[i];
            if (a.kind == 4 && a.key == 0x772D29F0u) continue;   // (the countdown after READY: the touch screen's shows)
            if (top_clock && a.button == top_clock) continue;
            // (the item's "[Y] TOOLKIT" left out: no toolkit (2026-12-10, the user: "remove the Toolkit functionality";
            // ff_menu_input takes Y away there))
            if (a.kind == 4 && a.key == 0x4D9C69B4u) continue;
            const bool his_piece = (a.layer & 15) == his;
            // (the panels' dim: past the screen's every side; not the toolkit view's fill, which is inside it)
            if (!his_piece && a.kind == 2 && b[0] < -10.f && b[2] > 250.f && b[1] < -5.f && b[3] > 405.f) {
                if (!a.additive && a.rgba[3] > dim[3]) std::memcpy(dim, a.rgba, sizeof dim);
                continue;
            }
            const float cx = (b[0] + b[2]) * .5f;
            if (toolkit && !his_piece && cx >= 27.f) {   // (where the game has it: its 2D squeezed into the view's middle)
                if (a.kind == 2 && b[2] - b[0] >= 240.f * .8f && b[3] - b[1] >= 400.f * .8f) continue;   // (its fill)
                mv[i].keep = 1; kept++; mv[i].dy = 200.f * k - 200.f;
                continue;
            }
            const Group& g = his_piece ? his_box : cx < 27.f ? bar : cx >= 141.f ? mission : item;
            mv[i].keep = 1; kept++;
            mv[i].grow = &g == &his_box ? fc : f; mv[i].grow_x = g.gx; mv[i].grow_y = g.gy;
            mv[i].dx = g.tx - g.gx; mv[i].dy = (W - g.ty) - g.gy;   // (y = (by + dy) / k: the buffer's y in from the right)
            // (cut to the 3DS screen; the bar's strip reaches past its sides: to its icons)
            mv[i].cropped = 1; mv[i].crop[0] = -25.f; mv[i].crop[2] = 265.f;
            mv[i].crop[1] = &g == &bar ? 28.f : 0.f; mv[i].crop[3] = &g == &bar ? 372.f : 400.f;
        }
        // (the game's own left out by their textures: what its movies draw with; not all its 2D, which took the
        // ship's room behind with it here, a full-screen pass)
        int nh = 0;
        for (int i = 0; i < n; i++) {
            bool have = false; for (int h = 0; h < nh; h++) have |= hide_tex[h].load(std::memory_order_relaxed) == q[i].tex;
            if (!have && nh < kHideTex) hide_tex[nh++].store(q[i].tex, std::memory_order_relaxed);
        }
        hide_nrect.store(0, std::memory_order_relaxed); hide_n.store(nh, std::memory_order_relaxed);
        hide_all.store(false, std::memory_order_relaxed);
        hide_until.store(now + .25, std::memory_order_relaxed);
        // (the game's dim of its panels' backdrop not drawn (2026-12-10, the user: "remove the background filter that's
        // there. there's some odd opaque filter back there"): dim[] only keeps it out of the panels)
        (void)dim;
        static float told = -1.f;
        if (kept && std::fabs(told - f) > .01f) { told = f; std::fprintf(stderr, "menu: the loadout: the mission's and the item's panels side by side at the top at %.2f, the players' bar (and the commander's box) at the bottom in the middle\n", f); }
        static int told_toolkit = -1;
        if (told_toolkit != (toolkit ? 1 : 0)) {
            told_toolkit = toolkit ? 1 : 0;
            if (toolkit) std::fprintf(stderr, "menu: the loadout: the toolkit view (Y), its text where the game has it, with its frame (%d pieces)\n", kept);
            else std::fprintf(stderr, "menu: the loadout: the toolkit view closed\n");
        }
        if (!kept) return 0;
        // (placed by the moves alone: y = (by + dy) / k keeps each piece's shape at any width)
        pl->top = 1; pl->tsx = 1.f; pl->tsy = 1.f / k; pl->tx0 = 0; pl->ty0 = 0;
        pl->tdim_rgba[3] = 0.f; pl->tcards = 0;
        return 1;
    }
    if (message && !top_dialog) {   // the commander's: over a dark wash, as the game places it, pictures and all
        bool any = false;
        for (int i = 0; i < n; i++) { mv[i].keep = (cls[q[i].layer & 15] & RF_ANARK_TOP_MESSAGE) != 0; any |= mv[i].keep != 0; }
        if (!any) return 0;
        hide_n.store(0, std::memory_order_relaxed); hide_nrect.store(0, std::memory_order_relaxed);
        pl->top = 1; pl->tsx = 1.f; pl->tsy = s; pl->tx0 = 0; pl->ty0 = static_cast<int>(std::lround(ty0));
        pl->tdim_rgba[0] = pl->tdim_rgba[1] = pl->tdim_rgba[2] = 0.f; pl->tdim_rgba[3] = .88f;
        static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: the top screen's message over the menu (the view darkened behind it)\n"); }
        return 1;
    }
    if (top_screen == kScreenMessages) {
        // The lobby's Message Options (2026-12-09, the user: "only show the messages and not the mission information on
        // top"): none of the top screen's own 2D, the messages alone over the scene
        hide_all.store(true, std::memory_order_relaxed);
        hide_until.store(NowS() + .25, std::memory_order_relaxed);
        return 0;
    }
    if (top_screen == kScreenLobby) {
        // The lobby (2026-12-09, the user: "We should essentially display the entire top screen in its entirety"): its
        // briefing, the pads and the players' names as the game draws them, nothing of it moved or left out
        hide_n.store(0, std::memory_order_relaxed); hide_nrect.store(0, std::memory_order_relaxed);
        return 0;
    }
    if (top_screen == kScreenMissions && !top_dialog) {
        // The mission select (2026-12-08, the user: "The top center has the mission description with score ... the top
        // right can hold the Y Hard Mode setting ... on the lower right we'll still keep the users in the lobby ...
        // Planets remain in the background with the name"; then, below): the description's panel (what lies in its
        // dark fill: its frame, title, medals, text, high score), Hard Mode (its text and middle; not its band across the
        // screen) and the lobby's players (their emblems and names) placed below; the planet's name, ring and line left
        // where the game draws them. Moved pieces are left out where the game has them by place.
        // (the briefing's movie: the one holding the players' names or the Hard Mode toggle; 2026-12-08, the user's
        // screenshot with a white bar across the top: as the notice closed, its own dark box, of another movie, was
        // taken for the briefing's fill and held: the briefing small, the game's own header bar not left out)
        const int movie = MissionHome(q, n);
        if (movie < 0) return 0;
        // (away while "Confirm New Mission" is up, and before it: the players and Hard Mode keep their places then, where
        // they jumped from and to the game's own as it came and went; P as the game has it at rest, for those)
        float P[4] = {118.3f, 7.7f, 230.8f, 392.3f};
        const int fill_index = MissionPanel(q, n, movie, P);
        const bool panel = fill_index >= 0;
        const uint32_t fill_button = panel ? q[fill_index].button : 0;
        auto raw_box = [&](int i, float b[4]) {
            b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f;
            for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], q[i].bx[c]); b[1] = std::min(b[1], q[i].by[c]); b[2] = std::max(b[2], q[i].bx[c]); b[3] = std::max(b[3], q[i].by[c]); }
        };
        uint32_t hard = 0; std::vector<uint32_t> players;
        for (const Text& t : texts) {
            if (t.movie != movie) continue;
            if (t.key == 0xF88ECC5Bu || t.key == 0x671DFCE5u) hard = t.button;          // "[Y] Hard Mode", "[Y] Normal Mode"
            if (t.key == 0x1034B2D7u && t.button) players.push_back(t.button);           // (a player's name)
        }
        float Lb[4] = {1e9f, 1e9f, -1e9f, -1e9f}, H[4] = {1e9f, 1e9f, -1e9f, -1e9f}, HB[4] = {1e9f, 1e9f, -1e9f, -1e9f}, O[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        auto grow = [](float u[4], const float b[4]) { u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]); };
        for (int i = 0; i < n; i++) {
            if ((q[i].layer & 15) != movie || std::find(players.begin(), players.end(), q[i].button) == players.end()) continue;
            float b[4]; raw_box(i, b); grow(Lb, b);
        }
        enum { kLeft, kPanel, kHard, kLobby };
        std::vector<char> role(static_cast<std::size_t>(n), kLeft);
        for (int i = 0; i < n; i++) {
            if ((q[i].layer & 15) != movie) continue;
            float b[4]; raw_box(i, b);
            const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
            if (hard && q[i].button == hard) {
                grow(HB, b);
                if (b[3] - b[1] > 300.f) continue;   // (its band across the screen)
                float a[4]; if (q[i].kind == 2 && ArtBox(q[i], a)) std::memcpy(b, a, sizeof a);   // (its middle: where its pictures show)
                grow(H, b); role[static_cast<std::size_t>(i)] = kHard;
            } else if (Lb[2] > Lb[0] && cx >= Lb[0] - 2.f && cx <= Lb[2] + 2.f && cy >= Lb[1] - 2.f && cy <= Lb[3] + 2.f) {
                role[static_cast<std::size_t>(i)] = kLobby;
            } else if (panel && cx >= P[0] && cx <= P[2] && cy >= P[1] && cy <= P[3]) {
                role[static_cast<std::size_t>(i)] = kPanel;
            }
        }
        if (!panel && players.empty() && !hard) return 0;
        // the planet's name and its ring, as the game draws them (its text, and the pictures right of its text's left
        // end: not the line's end-bars far to its left)
        float nameleft = -1e9f;
        for (int i = 0; i < n; i++)
            if ((q[i].layer & 15) == movie && role[static_cast<std::size_t>(i)] == kLeft && q[i].kind == 4) { float b[4]; raw_box(i, b); grow(O, b); nameleft = std::max(nameleft, b[3]); }
        for (int i = 0; i < n; i++) {
            if ((q[i].layer & 15) != movie || role[static_cast<std::size_t>(i)] != kLeft || q[i].kind != 2) continue;
            float b[4]; raw_box(i, b);
            if (b[3] <= nameleft && b[3] - b[1] < 60.f) grow(O, b);
        }
        const float mx = 240.f * .02f, my = mx / std::max(k, 1.f);
        // Its size from the panel's own (384.6 x 112.5 units, alike with Hard Mode on), not what is drawn this frame
        // (2026-12-08, the user's screenshot with the game's own frame bar across the top: the panel's box as first seen,
        // mid-opening, had been held for the visit, the panel sized and the game's own left out by it); its place where
        // the game has it now
        const float pw = 384.6f, ph = 112.5f, hw = H[3] > H[1] ? H[3] - H[1] : 0.f;
        const bool titled = ms_title[3] > ms_title[1];
        const float tw = titled ? ms_title[3] - ms_title[1] : 0.f, gy = 2.f * my, gx = 2.f * mx;
        // (the left column as wide as the toggle, wider than the title: so the briefing's size does not follow the
        // list's, which follows it)
        // (2026-12-08, the user's screenshot with the space for each drawn in: the title and Hard Mode in the top-left
        // fifth of the width, the briefing in the rest of a band a quarter of the view's height at the top: as large as
        // that band takes, in its middle)
        (void)tw;
        const float left = 400.f * .21f, band = 240.f * .235f;
        const float f = std::clamp(std::min({1.3f, (400.f - 2.f * my - gy - left) / (pw * s), (band - mx) / ph}), .25f, 1.3f);
        pl->top = 1; pl->tsx = f; pl->tsy = s * f; pl->tdim_rgba[3] = 0.f; pl->tcards = 0;
        // (its top under the room's code while this copy hosts an online room: 2026-12-15, the user: "you can keep the room
        // code on top where it was"; the list below follows the briefing's bottom)
        const float top = 240.f - std::max(mx, room_banner.load(std::memory_order_relaxed) * 240.f + mx * .5f);
        pl->tx0 = static_cast<int>(std::lround(top - P[2] * f));
        pl->ty0 = static_cast<int>(std::lround((my + (400.f - left - gy)) * .5f - (P[1] + P[3]) * .5f * s * f));
        // (2026-12-08, the user's clip: "the mission description box at the top still doesn't fill that whole area": the
        // band is wider for its height than the panel, so its frame (its fill, its long bars, the title's bar) is widened
        // across the whole green part and its small pieces (corners, ends) moved out with it; its texts, medals and
        // pattern keep their size, in the middle)
        const float pc = (P[1] + P[3]) * .5f, wide = std::max(1.f, (400.f - left - gy - my) / (pw * s * f));
        // Its texts larger in the room the wider frame leaves (2026-12-08, the user: "increase the font size to fill in
        // more blank space. you can get creative with it"): the description 1.45 times from its top-left, kept at the
        // frame's left as far in as the game has it; the texts in the panel's bottom part (High Score; Hard Mode's label)
        // 1.3 times from their bottom-right, moved to the frame's right as far in; the title (in its bar) as it is
        struct PT { uint32_t inst; int glyphs; float b[4]; };
        std::vector<PT> pts;
        for (int i = 0; i < n; i++) {
            if (role[static_cast<std::size_t>(i)] != kPanel || q[i].kind != 4) continue;
            PT* t = nullptr;
            for (PT& e : pts) if (e.inst == q[i].inst) { t = &e; break; }
            if (!t) { pts.push_back({q[i].inst, 0, {1e9f, 1e9f, -1e9f, -1e9f}}); t = &pts.back(); }
            float b[4]; raw_box(i, b); grow(t->b, b); t->glyphs++;
        }
        const PT* desc = nullptr;
        for (const PT& t : pts) if (!desc || t.glyphs > desc->glyphs) desc = &t;
        const float inset = desc ? std::max(4.f, P[3] - desc->b[3]) : 20.f;
        const float frame_l = pc + (P[3] - pc) * wide, frame_r = pc + (P[1] - pc) * wide;
        const float tx0 = static_cast<float>(pl->tx0), ty0p = static_cast<float>(pl->ty0);
        // the planet's name as the game draws it (squeezed toward the middle): its top and its left end
        // (its left end as Excelcion's, the longest name, whatever planet is shown: the list's room the same for all)
        const float otop = O[2] > O[0] ? O[2] : 60.f, oleft = ty0 + std::max(O[3] > O[1] ? O[3] : 0.f, 146.f) * s;
        float hdx = 0.f, hdy = 0.f, ldx = 0.f, ldy = 0.f;
        if (H[2] > H[0]) {   // under the title (or at the top) at the left edge
            const float htop = titled ? ms_title[0] - gx * .5f : 240.f - mx;
            hdx = (htop - tx0) / f - H[2]; hdy = (400.f - my - ty0p) / (s * f) - H[3];
        }
        // (the players' size: their emblems and names, not the glow; their name plates, faint bars across 127 units
        // under them, cut to the emblem's width: the "little floaty man" alone at the bottom-left, its name still on a
        // dark bar, the list beside it)
        float LS[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        std::vector<int> plates;
        for (int i = 0; i < n; i++) {
            if (role[static_cast<std::size_t>(i)] != kLobby || q[i].additive) continue;
            float b[4]; raw_box(i, b);
            if (q[i].kind == 2 && b[3] - b[1] > 80.f) { plates.push_back(i); continue; }
            grow(LS, b);
        }
        // (steady over the visit: the emblem bobs and the planet's ring pulses, and the list's room followed them; the
        // players' size the largest plausible seen, their place a slow average of where the game has them, so the
        // emblem still bobs and a screen rebuilt (Hard Mode on or off: the emblem flies in) passes; the ring's top the
        // highest plausible seen)
        float lw_keep = 0.f, lh_keep = 0.f, l0 = LS[0], l3 = LS[3];
        {
            thread_local float avg0, avg3, maxw, maxh, keepTop; thread_local bool have; thread_local double seen = 0.;
            const double now = NowS();
            if (now - seen > 1.) { have = false; maxw = maxh = 0.f; keepTop = 0.f; }
            seen = now;
            if (LS[2] > LS[0]) {
                const float w = LS[3] - LS[1], h = LS[2] - LS[0];
                if (!have) { avg0 = LS[0]; avg3 = LS[3]; maxw = std::min(w, 80.f); maxh = std::min(h, 80.f); have = true; }
                else {
                    avg0 += (LS[0] - avg0) * .05f; avg3 += (LS[3] - avg3) * .05f;
                    if (w < 80.f && h < 80.f) { maxw += (w - maxw) * .05f; maxh += (h - maxh) * .05f; }   // (its size too: an average)
                }
                l0 = avg0; l3 = avg3; lw_keep = maxw; lh_keep = maxh;
            }
            if (O[2] > O[0] && O[2] < 90.f) keepTop = std::max(keepTop, O[2]);
            if (keepTop > 0.f) O[2] = keepTop;
        }
        if (Lb[2] > Lb[0] && LS[2] > LS[0]) {   // at the bottom-left
            ldx = (mx - tx0) / f - l0; ldy = (400.f - my - ty0p) / (s * f) - l3;
            ms_lobby_w = my + lw_keep * s * f; ms_lobby_h = mx + lh_keep * f;
        } else { ms_lobby_w = 0.f; ms_lobby_h = 0.f; }
        ms_brief_bottom = top - ph * f;   // (its usual bottom: the panel reopens for each mission, animating) ms_planet_top = O[2] > O[0] ? O[2] : otop; ms_planet_left = oleft;   // (O[2]: held, above)
        int nr = 0;
        auto hide_place = [&](const float r[4]) { if (nr < 4) { for (int c = 0; c < 4; c++) hide_rects[nr][c].store(r[c], std::memory_order_relaxed); nr++; } };
        {   // (the first: the briefing's; none while it is away, but for a frame or two after, whose draws may still hold it)
            static double shown; static float at[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            const double now = NowS();
            if (panel) { shown = now; std::memcpy(at, P, sizeof at); }
            const float none[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            hide_place(panel || now - shown < .035 ? at : none);
            ms_look.store(!panel, std::memory_order_relaxed);
        }
        if (HB[2] > HB[0]) hide_place(HB);
        if (Lb[2] > Lb[0]) hide_place(Lb);
        for (int i = 0; i < n; i++) {
            mv[i].keep = 0;
            switch (role[static_cast<std::size_t>(i)]) {
            case kPanel: {
                mv[i].keep = 1; mv[i].cropped = 1; std::memcpy(mv[i].crop, P, sizeof P);
                if (q[i].kind == 4 && wide > 1.01f) {
                    const PT* t = nullptr;
                    for (const PT& e : pts) if (e.inst == q[i].inst) { t = &e; break; }
                    if (t && t == desc && t->b[0] > P[0] + .3f * ph) {
                        mv[i].cropped = 0; mv[i].grow = 1.45f; mv[i].grow_x = t->b[2]; mv[i].grow_y = t->b[3];
                        mv[i].dy = (frame_l - inset - 8.f) - t->b[3];
                    } else if (t && t->b[2] < P[0] + .35f * ph) {
                        mv[i].cropped = 0; mv[i].grow = 1.3f; mv[i].grow_x = t->b[0]; mv[i].grow_y = t->b[1];
                        mv[i].dy = (frame_r + inset + 14.f) - t->b[1]; mv[i].dx = 5.f;   // (clear of the frame's corner)
                    }
                    break;
                }
                // (its frame's outline, the bars, brackets and corners of the fill's own symbol, left out: 2026-12-09,
                // the user's screenshot with them circled, "just remove the white bars"; red with Hard Mode on)
                if (q[i].kind == 2 && q[i].button == fill_button && i != fill_index) { mv[i].keep = 0; break; }
                if (wide > 1.01f) {   // (its fill and long bars across the green part)
                    float b[4]; raw_box(i, b);
                    if (b[3] - b[1] > .4f * pw) { mv[i].stretch = wide; mv[i].stretch_c = pc; }
                }
                break;
            }
            case kHard: mv[i].keep = 1; mv[i].dx = hdx; mv[i].dy = hdy; break;
            case kLobby:
                mv[i].keep = 1; mv[i].dx = ldx; mv[i].dy = ldy;
                if (std::find(plates.begin(), plates.end(), i) != plates.end() && LS[3] > LS[1]) {
                    mv[i].cropped = 1; mv[i].crop[0] = -1000.f; mv[i].crop[1] = LS[1] - 4.f; mv[i].crop[2] = 1000.f; mv[i].crop[3] = LS[3] + 4.f;
                }
                break;
            default: break;
            }
        }
        hide_nrect.store(nr, std::memory_order_relaxed); hide_n.store(0, std::memory_order_relaxed);
        hide_until.store(NowS() + .25, std::memory_order_relaxed);
        static float told_f;
        if (std::fabs(f - told_f) > .01f) {
            told_f = f;
            std::fprintf(stderr, "menu: the mission select: its briefing at the top-right at %.2f%s%s, the planet's name left to the game\n", f,
                         hw > 0.f ? ", Hard Mode under the title" : "", Lb[2] > Lb[0] ? ", the lobby's players at the bottom-left" : "");
        }
        return 1;
    }
    // A description (2026-12-04, the user's video of the Customize menus: the Paint Jobs screen's box over the whole
    // screen, its movie holding "Rotate Mech" far from the description too): its movie's longest text and the texts just
    // above or below it within a line and a half (its title), not the movie's other texts (left as the game draws them)
    // A choice described on a framed panel (2026-12-14, the user of Blast Ball's Customize: "it looks really bad. it should
    // just work like the rest of the menus like that"): the campaign's menus describe a choice in a title and a sentence on
    // a band; Blast Ball's (Customize, Solo Play's Settings) in a tall frame seen at an angle, the title at its top and the
    // sentence in its middle, so the card was as tall as the frame, over the menu's buttons, with parts of the frame left
    // around it. Its name and sentence go on a card like the campaign's instead, laid out again flat at the campaign's
    // sizes; the rest (the frame, the screen's name, the menu's own title already) and all else of the top screen's 2D is
    // left out, also while the frame opens with no text yet. Known by its frame: a dark square fill, and its outline's
    // many small pieces in the game's cyan.
    int panel_movie = -1;
    if ((top_screen == kScreenOther || top_screen == kScreenPaint) && !top_dialog) {
        int lines[16] = {}; bool fill[16] = {};
        for (int i = 0; i < n; i++) {
            if (q[i].kind != 2) continue;
            const float* c = q[i].rgba; const int m = q[i].layer & 15;
            if (std::fabs(c[0] - .259f) < .01f && std::fabs(c[1] - .8f) < .01f && std::fabs(c[2] - .988f) < .01f) lines[m]++;
            if (q[i].dim == 0x01000100u && c[0] < .12f && c[1] < .12f && c[2] < .12f && !q[i].additive) fill[m] = true;
        }
        bool framed = false;   // (Blast Ball's Paint Jobs: its descriptions are left out below, its frame here)
        for (int m = 0; m < 16 && panel_movie < 0 && !framed; m++) {
            if (!fill[m] || lines[m] < 10) continue;
            if (top_screen == kScreenPaint) framed = true;
            else if (meets(mb[m], menu_box)) panel_movie = m;
        }
        if (framed) {
            hide_all.store(true, std::memory_order_relaxed);
            hide_until.store(NowS() + .25, std::memory_order_relaxed);
            panel_until.store(NowS() + .5, std::memory_order_relaxed);
        }
    }
    if (panel_movie >= 0) {
        hide_all.store(true, std::memory_order_relaxed);
        hide_until.store(NowS() + .25, std::memory_order_relaxed);
        panel_until.store(NowS() + .5, std::memory_order_relaxed);
    }
    const Text* sen = nullptr;
    // (Set Preset's, "Assign message to [pad].", is shorter than the sentences looked for, and so is MODs' empty slot's
    // "Mod slot available.": 2026-12-08, the user's clip of the empty equipped slots, its panel left in the middle)
    for (const Text& t : texts)
        if (((cls[t.movie] & RF_ANARK_TOP_SENTENCE) || top_screen == kScreenPreset || (top_screen == kScreenMods && !top_dialog)) && (!sen || t.glyphs > sen->glyphs)) sen = &t;
    if (panel_movie >= 0) {
        sen = nullptr;
        for (const Text& t : texts) if (t.movie == panel_movie && (!sen || t.glyphs > sen->glyphs)) sen = &t;
    }
    if (!sen || sen->glyphs < 12) return 0;
    const int sm = sen->movie;
    Text* name = nullptr;   // (a panel's: the choice's name, the text nearest over its sentence)
    if (panel_movie >= 0)
        for (Text& t : texts)
            if (&t != sen && t.movie == sm && t.b[0] + t.b[2] > sen->b[0] + sen->b[2] && (!name || t.b[0] + t.b[2] < name->b[0] + name->b[2])) name = &t;
    // Left out with no box (2026-12-04, the user): Edit Voice's ("We don't need the little boxes at all ... it's obvious",
    // its "Save Changes" too: "remove that box completely"), Paint Jobs' ("the LOCKED text ... just remove that text
    // altogether"), and under a dialog the whole movie's (leaving the MODs screen: "We don't need that whole giant box to
    // pull up for save changes")
    const bool suppress = top_dialog || top_screen == kScreenVoice || top_screen == kScreenPaint;
    // MODs (2026-12-08, the user's screenshot of the MODs screen: "the bottom screen elements are trying to draw on the top
    // screen elements ... place and resize the mods on the left side of the screen and their description on the
    // righthand side of the screen ... resized dynamically depending on screen size"): the chosen MOD's panel (a dark fill
    // across the screen, its frame, a hex pattern, the MOD's card spinning in a picture the game renders, its name, text,
    // restriction and kind) went on being drawn in the middle, behind the grid, but for the description taken right. Now
    // all its texts and the card go right on the port's card, and the rest of the top screen's own 2D is left out.
    const bool mods = top_screen == kScreenMods && !top_dialog;
    if (!suppress && !mods && !meets(mb[sm], menu_box)) return 0;
    // Such a panel's card, as the campaign's (its texts' sizes, .746 and .469 of the font's): at the view's bottom-right, its
    // sentence in the widest lines (the campaign's 210 units at most) that leave it clear of the menu's buttons and texts;
    // else another corner; else where it covers the least. Kept for the same sentence while it stays clear (a button just
    // chosen grows for a moment).
    float panel_spot[2] = {}; const char* panel_where = nullptr;
    if (panel_movie >= 0) {
        // (it comes once the menu is all there, its buttons fading in one after another: it was placed before the OK it
        // must leave clear, and again after)
        thread_local std::size_t pieces = 0; thread_local double grew = 0., shown = 0.;
        const double now = NowS();
        const std::size_t count = menu_rects.size() + menu_pics.size();
        if (count > pieces) grew = now;
        pieces = count;
        if (now - shown > .3 && now - grew < .1) return 0;
        shown = now;
        constexpr float kName = .746f, kWords = .469f, kLine = 33.f;
        static constexpr float kWidths[5] = {210.f, 185.f, 160.f, 140.f, 120.f};
        static const char* const kNames[4] = {"bottom-right", "bottom-left", "top-right", "top-left"};
        std::vector<std::array<float, 4>> clear(menu_rects);
        for (const MenuPic& p : menu_pics) {
            float a[4];
            if (!ArtBox(p.q, a)) continue;
            float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (int c = 0; c < 4; c++) {
                float bx = a[c & 1 ? 2 : 0], by = a[c & 2 ? 3 : 1];
                if (p.grow > 0.f) { bx = p.grow_x + (bx - p.grow_x) * p.grow; by = p.grow_y + (by - p.grow_y) * p.grow; }
                const float x = p.x0 + (bx + p.dx) * p.sx, y = p.y0 + (by + p.dy) * p.sy;
                b[0] = std::min(b[0], x); b[1] = std::min(b[1], y); b[2] = std::max(b[2], x); b[3] = std::max(b[3], y);
            }
            if (b[3] - b[1] < 400.f * .8f) clear.push_back({b[0] - 2.f, b[1] - 2.f * s, b[2] + 2.f, b[3] + 2.f * s});
        }
        thread_local std::vector<RfAnarkQuad> words(256), title(256), best_words;
        auto extent = [&](std::vector<RfAnarkQuad>& v, int count, float up, float across, float b[4]) {   // (moved there, and what it then takes)
            b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f;
            for (int i = 0; i < count; i++) for (int c = 0; c < 4; c++) {
                RfAnarkQuad& a = v[static_cast<std::size_t>(i)];
                a.bx[c] += up; a.by[c] += across;
                const float y = ty0 + a.by[c] * s;
                b[0] = std::min(b[0], a.bx[c]); b[1] = std::min(b[1], y); b[2] = std::max(b[2], a.bx[c]); b[3] = std::max(b[3], y);
            }
        };
        float nb[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        const int title_n = name ? ff_anark_flat_text(name->inst, kName, 400.f, title.data(), 256) : 0;
        if (title_n) extent(title, title_n, 120.f + kLine * kName, 400.f, nb);
        const float edge = 240.f * .02f, side = edge / std::max(k, 1.f);
        thread_local uint32_t last_key = 0; thread_local int last = -1;
        int chosen = -1; float least = 1e30f, wb[4] = {};
        auto attempt = [&](int at, bool keep) {
            const float w = kWidths[at / 4];
            const int count = ff_anark_flat_text(sen->inst, kWords, w, words.data(), 256);
            if (!count) return;
            float b[4]; extent(words, count, 120.f, 200.f + w * .5f, b);
            const float h = std::max(b[2], nb[2]) - std::min(b[0], nb[0]) + 5.f, wide = std::max(b[3], nb[3]) - std::min(b[1], nb[1]) + 24.f * s;
            const float spot[2] = {at % 4 < 2 ? edge : 240.f - edge - h, at % 4 % 2 ? 400.f - side - wide : side};
            const float r[4] = {spot[0], spot[1], spot[0] + h, spot[1] + wide};
            float over = 0.f;
            for (const auto& e : clear)
                over += std::max(0.f, std::min(r[2], e[2]) - std::max(r[0], e[0])) * std::max(0.f, std::min(r[3], e[3]) - std::max(r[1], e[1]));
            if (keep ? over > 60.f : over > least - 1.f) return;
            least = over; chosen = at;
            std::memcpy(wb, b, sizeof wb); std::memcpy(panel_spot, spot, sizeof panel_spot);
            best_words.assign(words.begin(), words.begin() + count);
        };
        if (last >= 0 && last_key == sen->key) attempt(last, true);
        if (chosen < 0)
            for (int at = 0; at < 20 && least > 0.f; at++) attempt(at % 5 * 4 + at / 5, false);   // (each corner's widths, the widest first)
        if (chosen >= 0) {
            last = chosen; last_key = sen->key; panel_where = kNames[chosen % 4];
            auto replace = [&](uint32_t inst, const std::vector<RfAnarkQuad>& v, int count) {
                int at = 0;
                for (int i = 0; i < n; i++) {
                    if (q[i].inst != inst || q[i].kind != 4) continue;
                    const int layer = q[i].layer;
                    if (at < count) { q[i] = v[static_cast<std::size_t>(at++)]; q[i].layer = layer; }
                    else q[i].rgba[3] = 0.f;
                }
            };
            replace(sen->inst, best_words, static_cast<int>(best_words.size()));
            if (title_n) replace(name->inst, title, title_n);
            for (Text& t : texts) if (&t == sen) std::memcpy(t.b, wb, sizeof t.b);
            if (title_n) std::memcpy(name->b, nb, sizeof nb);
        }
    }
    float line = 1e9f;
    for (const Text& t : texts) if (t.movie == sm && t.b[2] - t.b[0] > 4.f) line = std::min(line, t.b[2] - t.b[0]);
    std::vector<char> in(texts.size(), 0);
    float G[4], R[4];
    for (std::size_t i = 0; i < texts.size(); i++) if (&texts[i] == sen) in[i] = 1;
    std::memcpy(G, sen->b, sizeof G); std::memcpy(R, sen->r, sizeof R);
    for (int pass = 0; pass < 2; pass++)
        for (std::size_t i = 0; i < texts.size(); i++) {
            const Text& t = texts[i];
            if (in[i] || t.movie != sm || (panel_where && &t != name)) continue;
            const float gap = std::max(t.b[0] - G[2], G[0] - t.b[2]);
            if (top_dialog || mods || panel_where || (t.b[1] < G[3] && t.b[3] > G[1] && gap <= line * 1.5f)) {   // (under a dialog, MODs: all its texts)
                in[i] = 1;
                G[0] = std::min(G[0], t.b[0]); G[1] = std::min(G[1], t.b[1]); G[2] = std::max(G[2], t.b[2]); G[3] = std::max(G[3], t.b[3]);
                R[0] = std::min(R[0], t.r[0]); R[1] = std::min(R[1], t.r[1]); R[2] = std::max(R[2], t.r[2]); R[3] = std::max(R[3], t.r[3]);
            }
        }
    {   // PWR_FF_CARD_TRACE=1 (a test): the card's sentence, the line it measures by, and each other text of its movie (taken
        // or not, its gap), when that changes
        static const bool trace = std::getenv("PWR_FF_CARD_TRACE") != nullptr;
        if (trace) {
            char line_s[512]; int o = std::snprintf(line_s, sizeof line_s, "card: sentence %08x (%d glyphs), line %.1f:", sen->key, sen->glyphs, line);
            for (std::size_t i = 0; i < texts.size() && o < 480; i++) {
                const Text& t = texts[i];
                if (&t == sen || t.movie != sm) continue;
                const float gap = std::max(t.b[0] - sen->b[2], sen->b[0] - t.b[2]);
                o += std::snprintf(line_s + o, sizeof line_s - (size_t)o, " %08x %s gap %.1f h %.1f;", t.key, in[i] ? "in" : "out", gap, t.b[2] - t.b[0]);
            }
            thread_local std::string last;
            static const bool every = std::getenv("PWR_FF_CARD_TRACE")[0] == '2';   // (2: every frame)
            if (every || last != line_s) { last = line_s; std::fprintf(stderr, "%s\n", line_s); }
        }
    }
    // MODs: the card's picture (a render target in VRAM) with its texts; a panel (its dark fill nearly the screen's size)
    std::vector<int> mods_pics;
    bool mods_panel = false;
    for (int i = 0; i < n && mods; i++) {
        if ((q[i].layer & 15) != sm || q[i].kind != 2) continue;
        const RfAnarkQuad& a = q[i];
        float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int c = 0; c < 4; c++) {
            const float x = a.bx[c], y = ty0 + a.by[c] * s;
            b[0] = std::min(b[0], x); b[1] = std::min(b[1], y); b[2] = std::max(b[2], x); b[3] = std::max(b[3], y);
        }
        const uint32_t pa = a.tex << 3;
        const bool dark = a.rgba[0] < .12f && a.rgba[1] < .12f && a.rgba[2] < .12f && a.rgba[3] > .5f && !a.additive;
        if (dark && b[2] - b[0] > 180.f && b[3] - b[1] > 300.f * s) mods_panel = true;
        // (the card's picture only with a MOD's description: an empty slot's panel, "MOD slot available.", keeps it,
        // showing nothing)
        if (pa >= 0x18000000u && pa < 0x18600000u && a.rgba[3] > .01f && (cls[sm] & RF_ANARK_TOP_SENTENCE)) {
            mods_pics.push_back(i);
            G[0] = std::min(G[0], b[0]); G[1] = std::min(G[1], b[1]); G[2] = std::max(G[2], b[2]); G[3] = std::max(G[3], b[3]);
        }
    }
    // what of the game's own goes: its texts by place, its pictures near them (the translucent band and ornaments behind a
    // description; under a dialog all the movie's) by texture; a MOD's panel: all the top screen's 2D
    int nr = 0, nh = 0;
    auto hide_place = [&](const float r[4]) { if (nr < 4) { for (int c = 0; c < 4; c++) hide_rects[nr][c].store(r[c], std::memory_order_relaxed); nr++; } };
    hide_place(R);
    if (mods_panel) hide_all.store(true, std::memory_order_relaxed);
    for (int i = 0; i < n; i++) {
        if ((q[i].layer & 15) != sm || q[i].kind != 2) continue;
        float cx = 0.f, cy = 0.f; for (int c = 0; c < 4; c++) { cx += q[i].bx[c] * .25f; cy += q[i].by[c] * .25f; }
        const float m = 30.f;
        if (top_dialog || (cx > R[0] - m && cx < R[2] + m && cy > R[1] - m && cy < R[3] + m)) {
            bool have = false; for (int h = 0; h < nh; h++) have |= hide_tex[h].load(std::memory_order_relaxed) == q[i].tex;
            if (!have && nh < kHideTex) hide_tex[nh++].store(q[i].tex, std::memory_order_relaxed);
        }
    }
    const float mx = 240.f * .02f, my = mx / std::max(k, 1.f);
    int kept = 0;
    if (suppress) {
        if (top_screen == kScreenPaint && !top_dialog) {
            // Paint Jobs' "Rotate Mech" and its stick: its symbol drawn again on a card of its own, the game's own left out
            // where it was; above the Paint Jobs box at the view's right edge (2026-12-08, the user: "move the rotate mech
            // button above it on the right hand side"; it was at the top-left), at the top-left if that box is not placed
            uint32_t rb = 0;
            for (const Text& t : texts) if (t.key == 0x60C0B1B0u) rb = t.button;
            float B[4] = {1e9f, 1e9f, -1e9f, -1e9f}, BR[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (int i = 0; i < n && rb; i++) {
                if (q[i].button != rb) continue;
                for (int c = 0; c < 4; c++) {
                    const float x = q[i].bx[c], y = ty0 + q[i].by[c] * s;
                    B[0] = std::min(B[0], x); B[1] = std::min(B[1], y); B[2] = std::max(B[2], x); B[3] = std::max(B[3], y);
                    BR[0] = std::min(BR[0], x); BR[1] = std::min(BR[1], q[i].by[c]); BR[2] = std::max(BR[2], x); BR[3] = std::max(BR[3], q[i].by[c]);
                }
            }
            if (B[2] > B[0]) {
                const float pad = 3.f;
                float dx = (240.f - mx - pad) - B[2], dy = (400.f - my - pad / std::max(k, 1.f)) - B[3];
                if (paint_placed) { dx = paint_box[2] + mx + pad - B[0]; dy = paint_box[1] + pad / std::max(k, 1.f) - B[1]; }
                for (int i = 0; i < n; i++) if (q[i].button == rb) { mv[i].keep = 1; kept++; }
                hide_place(BR);
                float* card = pl->tcard[pl->tcards++];
                card[0] = std::max(0.f, B[0] + dx - pad); card[1] = std::max(0.f, B[1] + dy - pad / std::max(k, 1.f));
                card[2] = std::min(240.f, B[2] + dx + pad); card[3] = std::min(400.f, B[3] + dy + pad / std::max(k, 1.f));
                pl->tx0 = static_cast<int>(std::lround(dx)); pl->ty0 = static_cast<int>(std::lround(ty0 + dy));
            }
        }
        hide_nrect.store(nr, std::memory_order_relaxed); hide_n.store(nh, std::memory_order_relaxed);
        hide_until.store(NowS() + .25, std::memory_order_relaxed);
        static int told = -1;
        if (told != top_screen * 2 + (top_dialog ? 1 : 0)) {
            told = top_screen * 2 + (top_dialog ? 1 : 0);
            std::fprintf(stderr, "menu: the top screen's description left out (%s)\n", top_dialog ? "under a dialog" : top_screen == kScreenVoice ? "Edit Voice" : paint_placed ? "Paint Jobs, its Rotate Mech above the menu at the right" : "Paint Jobs, its Rotate Mech at the top-left");
        }
        if (!kept) return 0;
        pl->top = 1; pl->tsx = 1.f; pl->tsy = s; pl->tdim_rgba[3] = 0.f;
        pl->tcard_rgba[0] = 0.f; pl->tcard_rgba[1] = .01f; pl->tcard_rgba[2] = .03f; pl->tcard_rgba[3] = .7f;
        return 1;
    }
    // Its card: from the top of the title's line, as far under the last line's letters as that is over the title's (the
    // user: "Add a little more to the bottom too. so there's equal dark space on the top and bottom"; the font's cells
    // reach about 7 units over the capitals, 2 under the last line), a little wider than the texts.
    const float py = 12.f * s, cb = G[0] - 5.f, ct = G[2], H = ct - cb, cr = G[1] - py, W = G[3] + py - cr;
    float spot[2]; const char* where = "bottom-right"; float least = 0.f;
    float f = 1.f;   // (its size: smaller only to fit)
    if (top_screen == kScreenMods) {
        // MODs: in the middle of the view's right half (the grid in the left's), as large as that half takes across, at
        // most 70% of the view's height and 1.6 times the game's own size
        // (a MOD's panel: sized as one holding a MOD's card and text, 320 units across, so the empty slots' short "Mod
        // slot available." is the same size as a MOD's text)
        const float Wf = mods_panel ? std::max(W, 320.f * s) : W;
        f = std::min({1.6f, (200.f - 3.f * my) / Wf, 240.f * .7f / H});
        spot[0] = 120.f - H * f * .5f; spot[1] = 100.f - W * f * .5f; where = "right half";
    } else if (top_screen == kScreenPreset && top_anchor) {
        // Set Preset (the user: "move the set preset text with its assign message ... below the ok"): under its OK (a few
        // units under the button's text: its frame), in line with it; on the view's bottom if there is no room
        spot[0] = std::max(mx, anchor_box[0] - 8.f - H); spot[1] = (anchor_box[1] + anchor_box[3]) * .5f - W * .5f; where = "under the OK";
    } else if (panel_where) {
        spot[0] = panel_spot[0]; spot[1] = panel_spot[1]; where = panel_where;
    } else {
        // Where (the user: "move the boxes to the bottom right of the screen" and, of Edit Voice, "rearrange the boxes again
        // so they don't overlap"): the view's bottom-right, else the bottom-left, the top-right, the top-left, the first
        // covering none of the menu's texts (the least if none does). Margins alike in the view's pixels.
        const float bottom = mx, topb = 240.f - mx - H;   // (on the bottom: below the menu's last row, the user's "below the voice line")
        const float spots[4][2] = {{bottom, my}, {bottom, 400.f - my - W}, {topb, my}, {topb, 400.f - my - W}};
        static const char* const names[4] = {"bottom-right", "bottom-left", "top-right", "top-left"};
        int best = 0; least = 1e30f;
        for (int c = 0; c < 4; c++) {
            const float r[4] = {spots[c][0], spots[c][1], spots[c][0] + H, spots[c][1] + W};
            float over = 0.f;   // (the menu's texts it would cover)
            for (const auto& e : menu_rects) {
                const float ox = std::max(0.f, std::min(r[2], e[2]) - std::max(r[0], e[0])), oy = std::max(0.f, std::min(r[3], e[3]) - std::max(r[1], e[1]));
                over += ox * oy;
            }
            if (over < least - .5f) { least = over; best = c; }
            if (least <= 0.f) break;
        }
        spot[0] = spots[best][0]; spot[1] = spots[best][1]; where = names[best];
    }
    float* card = pl->tcard[pl->tcards++];
    card[0] = std::max(0.f, spot[0]); card[1] = std::max(0.f, spot[1]);
    card[2] = std::min(240.f, spot[0] + H * f); card[3] = std::min(400.f, spot[1] + W * f);
    for (int i = 0; i < n; i++) {   // its texts drawn there
        if ((q[i].layer & 15) != sm || q[i].kind != 4) continue;
        for (std::size_t t = 0; t < texts.size(); t++) if (texts[t].inst == q[i].inst) { mv[i].keep = in[t]; break; }
    }
    for (int i : mods_pics) mv[i].keep = 1;   // (MODs: the card's picture)
    if (mods) {
        static int told_mods = -1;
        if (told_mods != (mods_panel ? 1 : 0) + (mods_pics.empty() ? 0 : 2)) {
            told_mods = (mods_panel ? 1 : 0) + (mods_pics.empty() ? 0 : 2);
            std::fprintf(stderr, "menu: MODs: the top screen's %s in the view's right half at %.2f%s\n", mods_panel ? "MOD panel's texts" : "description",
                         f, mods_pics.empty() ? "" : ", with the MOD's card (the rest of its 2D left out)");
        }
    }
    hide_nrect.store(nr, std::memory_order_relaxed); hide_n.store(nh, std::memory_order_relaxed);
    hide_until.store(NowS() + .25, std::memory_order_relaxed);
    pl->top = 1;
    // (a quad's x: its own times f from the card's corner; its y: as the game squeezes it, times f, so)
    pl->tsx = f; pl->tsy = s * f;
    pl->tx0 = static_cast<int>(std::lround(spot[0] - cb * f)); pl->ty0 = static_cast<int>(std::lround(spot[1] + (ty0 - cr) * f));
    pl->tdim_rgba[3] = 0.f;
    pl->tcard_rgba[0] = 0.f; pl->tcard_rgba[1] = .01f; pl->tcard_rgba[2] = .03f; pl->tcard_rgba[3] = .88f;
    static const char* told = nullptr;
    if (told != where) { told = where; std::fprintf(stderr, "menu: the top screen's description on a dark card at the view's %s%s\n", where, least > 0.f ? " (over the menu: no corner clear)" : ""); }
    return 1;
}
// What of a picture's quad its texture shows (texels over a quarter opaque), in the touch screen's buffer: b = x0 y0 x1
// y1; false when nothing does. A quad's texture is often larger than its art (the "Save changes?" frame's pillars: 75
// units of the 246 clear at the top). The texels' extent is kept per texture (this thread's: the GX thread's).
static bool ArtBox(const RfAnarkQuad& q, float b[4]) {
    const int w = static_cast<int>((q.dim >> 16) & 0x7ff), h = static_cast<int>(q.dim & 0x7ff), fmt = static_cast<int>(q.fmt & 15);
    const uint32_t addr = pa_to_va(q.tex << 3);
    if (!w || !h || !addr || fmt > 13 || w * h > 512 * 512) return false;
    struct Span { uint32_t tex, dim, fmt; float u0, v0, u1, v1; bool any; };
    thread_local std::vector<Span> spans;
    const Span* sp = nullptr;
    for (const Span& s : spans) if (s.tex == q.tex && s.dim == q.dim && s.fmt == q.fmt) { sp = &s; break; }
    if (!sp) {
        Span s{q.tex, q.dim, q.fmt, 1e9f, 1e9f, -1e9f, -1e9f, false};
        for (int y = 0; y < h; y++)   // (as pica_sw.c samples: texel row y holds v from y / h, read as memory row h - 1 - y)
            for (int x = 0; x < w; x++) {
                if ((pica_texel(addr, fmt, w, x, h - 1 - y) >> 24) <= 64) continue;
                s.any = true;
                s.u0 = std::min(s.u0, static_cast<float>(x) / w); s.u1 = std::max(s.u1, static_cast<float>(x + 1) / w);
                s.v0 = std::min(s.v0, static_cast<float>(y) / h); s.v1 = std::max(s.v1, static_cast<float>(y + 1) / h);
            }
        if (spans.size() >= 64) spans.erase(spans.begin());
        spans.push_back(s);
        sp = &spans.back();
    }
    if (!sp->any) return false;
    // the quad as P0 + s e1 + t e2 (e1 to its corner 3, e2 to its corner 1), u and v linear in s and t
    const float us = q.u[3] - q.u[0], ut = q.u[1] - q.u[0], vs = q.v[3] - q.v[0], vt = q.v[1] - q.v[0], det = us * vt - ut * vs;
    if (std::fabs(det) < 1e-9f) return false;
    b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f;
    for (int c = 0; c < 4; c++) {
        const float du = (c & 1 ? sp->u1 : sp->u0) - q.u[0], dv = (c & 2 ? sp->v1 : sp->v0) - q.v[0];
        const float s = std::clamp((du * vt - dv * ut) / det, 0.f, 1.f), t = std::clamp((dv * us - du * vs) / det, 0.f, 1.f);
        const float x = q.bx[0] + s * (q.bx[3] - q.bx[0]) + t * (q.bx[1] - q.bx[0]), y = q.by[0] + s * (q.by[3] - q.by[0]) + t * (q.by[1] - q.by[0]);
        b[0] = std::min(b[0], x); b[1] = std::min(b[1], y); b[2] = std::max(b[2], x); b[3] = std::max(b[3], y);
    }
    return true;
}
static int AnarkLayout(const RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl) {
    // The file select: the movie holding the "Reset Blacklist" text (its string key, in any language), without the button
    // holding it (2026-11-24, the user: "the blacklist is still there"); not the other movies (the background's scan lines
    // and panels, the footer of button hints, the vignette). Other menus: still the game's draws (ff_overlay_layout).
    constexpr uint32_t kResetBlacklist = 0xEAED4759u;
    int list_layer = -1; uint32_t blacklist = 0;
    for (int i = 0; i < n; i++)
        if (q[i].kind == 4 && q[i].key == kResetBlacklist) { list_layer = q[i].layer; blacklist = q[i].button; break; }
    {   // PWR_FF_ANARK_LOG=1: the quads (once a second): each element's first quad and its bounds in the touch screen's buffer
        static int on = -1; static double last; if (on < 0) on = std::getenv("PWR_FF_ANARK_LOG") != nullptr;
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); const double t = ts.tv_sec + ts.tv_nsec * 1e-9;
        if (on && t - last > 1.0) {
            last = t;
            std::fprintf(stderr, "anark: %d quads; file select %s (layer %d, blacklist button %08x)\n", n, list_layer >= 0 ? "yes" : "no", list_layer, blacklist);
            for (int i = 0; i < n; i++) {
                if (i && q[i].inst == q[i - 1].inst) continue;
                float b[4] = {1e9f, 1e9f, -1e9f, -1e9f}; int g = 0;
                for (int j = i; j < n && q[j].inst == q[i].inst; j++, g++)
                    for (int k = 0; k < 4; k++) { b[0] = std::min(b[0], q[j].bx[k]); b[1] = std::min(b[1], q[j].by[k]); b[2] = std::max(b[2], q[j].bx[k]); b[3] = std::max(b[3], q[j].by[k]); }
                std::fprintf(stderr, "anark: %4d L%d kind %d inst %08x button %08x key %08x quads %3d box %6.1f %6.1f %6.1f %6.1f tex %08x dim %08x fmt %x %s rgba %.3f %.3f %.3f %.3f\n",
                             i, q[i].layer, q[i].kind, q[i].inst, q[i].button, q[i].key, g, b[0], b[1], b[2], b[3], q[i].tex << 3, q[i].dim, q[i].fmt,
                             q[i].additive ? "add" : "alpha", q[i].rgba[0], q[i].rgba[1], q[i].rgba[2], q[i].rgba[3]);
                static const bool corners = std::getenv("PWR_FF_ANARK_LOG")[0] == '2';   // (2: its corners and texture coordinates too)
                if (corners)
                    std::fprintf(stderr, "anark:      corners %.1f,%.1f %.1f,%.1f %.1f,%.1f %.1f,%.1f uv %.3f,%.3f %.3f,%.3f %.3f,%.3f %.3f,%.3f%s mask %.1f %.1f %.1f %.1f\n",
                                 q[i].bx[0], q[i].by[0], q[i].bx[1], q[i].by[1], q[i].bx[2], q[i].by[2], q[i].bx[3], q[i].by[3],
                                 q[i].u[0], q[i].v[0], q[i].u[1], q[i].v[1], q[i].u[2], q[i].v[2], q[i].u[3], q[i].v[3],
                                 q[i].masked ? "" : " (no)", q[i].mask[0], q[i].mask[1], q[i].mask[2], q[i].mask[3]);
            }
        }
    }
    auto bounds = [&](int i, float b[4]) {
        b[0] = b[1] = 1e9f; b[2] = b[3] = -1e9f;
        for (int k = 0; k < 4; k++) { b[0] = std::min(b[0], q[i].bx[k]); b[1] = std::min(b[1], q[i].by[k]); b[2] = std::max(b[2], q[i].bx[k]); b[3] = std::max(b[3], q[i].by[k]); }
    };
    if (title_on.load(std::memory_order_relaxed) && !menu_on_top.load(std::memory_order_relaxed)) {
        // The title (2026-11-24, the user: "in the intro scene at the bottom of the screen we should try to fit in the
        // press start line as well"): its touch screen's START button (the symbol holding the "START" text: its frame,
        // glow and text), at the bottom middle of the view; not the HOME Menu line or the copyright.
        constexpr uint32_t kStart = 0x060D210Du;
        uint32_t button = 0;
        for (int i = 0; i < n && !button; i++) if (q[i].kind == 4 && q[i].key == kStart) button = q[i].button;
        if (!button) return 0;
        float u[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        int kept = 0;
        for (int i = 0; i < n; i++) {
            mv[i] = RfOverlayMove{};
            mv[i].keep = q[i].button == button;
            if (!mv[i].keep) continue;
            kept++;
            float b[4]; bounds(i, b);
            u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]);
        }
        if (!kept || !(u[2] > u[0]) || !(u[3] > u[1])) return 0;
        // its height a sixth of the view's at most, no wider than half the view; 3% of the view's height above its bottom
        const float k = camera_k.load(std::memory_order_relaxed);
        const float sx = std::min({1.f, 240.f / 6.f / (u[2] - u[0]), 400.f * k * .5f / (u[3] - u[1])}), sy = sx / k;
        pl->sx = sx; pl->sy = sy;
        pl->x0 = static_cast<int>(std::lround(240.f * .03f - u[0] * sx));
        pl->y0 = static_cast<int>(std::lround(200.f - (u[1] + u[3]) * .5f * sy));
        pl->cards = 0; pl->card_rgba[3] = 0.f;
        menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);   // (a click on it: a touch)
        menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
        return 1;
    }
    // (Blast Ball's match, play with its teams the touch screen's only menu: no radar; its teams laid out below, as on foot)
    if (!menu_on_top.load(std::memory_order_relaxed) && !(ff_anark_teams_only() && !hud_touch.load(std::memory_order_relaxed))) {
        // The HUD (2026-11-24): its radar is an image whose texture is the game's render target (VRAM 0x1F300000, the top
        // screen's scratch). Its quad goes on the top screen cropped to the radar (the touch screen's buffer x 36..212, y
        // 88..268) with its black dropped, sampling the copy of its picture the renderer kept as the game showed it
        // (pica.c map_hook; without one, the OpenGL renderer: its picture drawn into its target again, ff_overlay_layout).
        // At the view's bottom-left (2026-12-03, the user: at the top-right, where it went 2026-11-29, it sat behind the
        // game's score counter), drawn where the game begins the top screen's 2D HUD (pass 1: the map alone), so its messages
        // come over it ("it should appear behind the message coming to the hud"); at the screen's transfer (pass 0) only
        // if that did not happen this frame. With the touch screen brought up (T / right stick), at the transfer: also its
        // buttons (whole symbols with a piece inside the screen's middle: the three icons, the bottom-left button), not the
        // frame's bars, tabs and ornaments along the edges; all at the touch screen's shape against the view's right edge.
        int radar = -1;
        for (int i = 0; i < n && radar < 0; i++)
            if (q[i].kind == 2 && (q[i].tex << 3) >= 0x18000000u && (q[i].tex << 3) < 0x18600000u) radar = i;
        const bool kept = radar >= 0 && pica_map_kept(q[radar].tex);
        if (radar >= 0 && !kept && !pica_overlay_targets_drawn()) {   // (else its target holds the top screen's scratch)
            static unsigned skipped; if (!skipped++) std::fprintf(stderr, "anark: the radar left out of a frame (its picture neither kept nor drawn into its target)\n");
            radar = -1;
        }
        const bool all = hud_touch.load(std::memory_order_relaxed);
        if (!all && (!P::show_minimap.load(std::memory_order_relaxed) || P::hud_place[2].load(std::memory_order_relaxed) == kHudHidden))
            radar = -1;   // the HUD page's Area map off, or the map put among the hidden pieces
        if (radar >= 0 && kept && !all) MapArtUpdate(q[radar]);
        // The AUX ammo strip (piece 3, discussion #8): the play HUD's own quads along the touch screen's top (by under 84:
        // above the log's 80..255 and the buttons' 255..325), not its frame bar (layer 7)
        auto ammo_piece = [&](int i) {
            if (q[i].kind != 2 && q[i].kind != 4) return false;
            if ((q[i].layer & 15) == 7) return false;
            float b[4]; bounds(i, b);
            const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
            if (cy >= 84.f || b[2] - b[0] > 220.f || b[3] - b[1] > 330.f) return false;
            return cx >= 0.f && cx <= 240.f;
        };
        bool ammo_on = false;
        float ammo[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        if (!all && P::hud_place[3].load(std::memory_order_relaxed) != kHudHidden) {
            for (int i = 0; i < n; i++) if (ammo_piece(i)) {
                float b[4]; bounds(i, b);
                ammo[0] = std::min(ammo[0], b[0]); ammo[1] = std::min(ammo[1], b[1]);
                ammo[2] = std::max(ammo[2], b[2]); ammo[3] = std::max(ammo[3], b[3]);
            }
            ammo_on = ammo[2] > ammo[0] && ammo[3] > ammo[1];
        }
        // (the button prompt badges of the AUX strip are image quads stacked on one center: the X and ZR icons; left out,
        // the ammo icons and counts stay)
        std::vector<char> prompt_badge(static_cast<std::size_t>(n), 0);
        for (int i = 0; i < n; i++) {
            if (q[i].kind != 2 || !ammo_piece(i)) continue;
            float bi[4]; bounds(i, bi);
            for (int j = i + 1; j < n; j++) {
                if (q[j].kind != 2 || !ammo_piece(j)) continue;
                float bj[4]; bounds(j, bj);
                if (std::fabs((bi[0] + bi[2]) - (bj[0] + bj[2])) < 2.f && std::fabs((bi[1] + bi[3]) - (bj[1] + bj[3])) < 2.f)
                    prompt_badge[static_cast<std::size_t>(i)] = prompt_badge[static_cast<std::size_t>(j)] = 1;
            }
        }
        if (ammo_on) {
            for (int c = 0; c < 4; c++) ammo_native[c].store(ammo[c], std::memory_order_relaxed);
            ammo_seen.store(true, std::memory_order_relaxed);
            piece_at[3].store(NowS(), std::memory_order_relaxed);
        }
        if (pica_map_pass()) {   // under the HUD: the map and the ammo alone
            if (all || (!ammo_on && (radar < 0 || !kept))) return 0;
        } else if (!all && pica_map_done()) { radar = -1; ammo_on = false; }   // there already
        if (!all && radar < 0 && !ammo_on) return 0;
        std::vector<uint32_t> buttons;
        for (int i = 0; i < n && all; i++) {
            float b[4]; bounds(i, b);
            const float w = b[2] - b[0], h = b[3] - b[1];
            if (i != radar && q[i].button && w <= 120.f && h <= 300.f && b[0] < 209.f && b[2] > 35.f) buttons.push_back(q[i].button);
        }
        const float k = camera_k.load(std::memory_order_relaxed);
        if (all) {
            for (int i = 0; i < n; i++) {
                mv[i] = RfOverlayMove{};
                mv[i].keep = i == radar || (q[i].button && std::find(buttons.begin(), buttons.end(), q[i].button) != buttons.end());
                if (i == radar) { mv[i].alpha_from_color = 1; mv[i].cropped = 1; mv[i].crop[0] = 36.f; mv[i].crop[1] = 88.f; mv[i].crop[2] = 212.f; mv[i].crop[3] = 268.f; mv[i].kept = kept; }
            }
            const float sx = .85f, sy = sx / k;
            pl->sx = sx; pl->sy = sy;
            pl->x0 = static_cast<int>(std::lround(120.f - 120.f * sx));
            pl->y0 = static_cast<int>(std::lround(kMenuMargin / k));
            menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
            menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
            pl->cards = 0; pl->card_rgba[3] = 0.f;
            return 1;
        } else {   // the radar at the view's bottom-left (2026-12-03, the user: at the top-right it sat behind the game's
                   // score counter: "place it on the bottom left of the screen instead"), 34% of its height times the
                   // HUD page's Map size (1.15 = 100%), a fortieth of it in; Map within 16:9: from where a 16:9 view's
                   // left edge would be
            // (2026-12-10: in the place the HUD page gives it, HudPieceRect, on a dark backing: the user, "add a darker
            // background to the map")
            // (2026-12-11: its visible part, MapArt, in the place's corner, the backing and the crop fitted to it: the user,
            // "the map box is too big. it should fit snuggly and you should move the map up and to the right")
            const float sx = MapScale(), sy = sx / k;
            float a[4]; MapArt(a);
            float r[4];
            if (!HudPieceRect(2, r)) { r[1] = .96f; r[0] = r[1] - (a[3] - a[1]) * sy / 200.f; r[2] = -.95f; r[3] = r[2] + (a[2] - a[0]) * sx / 120.f; }
            float ar[4]; const bool ammo_rect = ammo_on && HudPieceRect(3, ar);
            const float as = AmmoScale(), asy = as / k;
            for (int i = 0; i < n; i++) {
                mv[i] = RfOverlayMove{};
                if (radar >= 0 && i == radar) {
                    mv[i].keep = 1; mv[i].alpha_from_color = 1; mv[i].cropped = 1; mv[i].kept = kept;
                    mv[i].grow = sx; mv[i].grow_x = a[0]; mv[i].grow_y = a[3];
                    mv[i].dx = (r[2] + 1.f) * 120.f - a[0];
                    mv[i].dy = (r[1] + 1.f) * 200.f * k - a[3];
                    const float p = 3.f / sx;   // (nothing of the picture past its backing)
                    mv[i].crop[0] = std::max(36.f, a[0] - p); mv[i].crop[1] = std::max(88.f, a[1] - p);
                    mv[i].crop[2] = std::min(212.f, a[2] + p); mv[i].crop[3] = std::min(268.f, a[3] + p);
                } else if (ammo_on && ammo_rect && ammo_piece(i)) {
                    if (prompt_badge[static_cast<std::size_t>(i)]) continue;
                    mv[i].keep = 1;
                    mv[i].grow = as; mv[i].grow_x = ammo[0]; mv[i].grow_y = ammo[3];
                    mv[i].dx = (ar[2] + 1.f) * 120.f - ammo[0] * as;
                    mv[i].dy = (ar[1] + 1.f) * 200.f * k - ammo[3];
                }
            }
            pl->sx = 1.f; pl->sy = 1.f / k; pl->x0 = pl->y0 = 0;
            pl->cards = 0; pl->card_rgba[3] = 0.f;
            if (radar >= 0 && kept) {
                const float pad = 3.f, cx0 = (r[2] + 1.f) * 120.f, cy0 = (r[1] + 1.f) * 200.f;
                pl->cards = 1;
                pl->card[0][0] = cx0 - pad; pl->card[0][1] = cy0 + (a[1] - a[3]) * sy - pad / k;
                pl->card[0][2] = cx0 + (a[2] - a[0]) * sx + pad; pl->card[0][3] = cy0 + pad / k;
                pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .015f; pl->card_rgba[2] = .035f; pl->card_rgba[3] = .7f;
            }
            return 1;
        }
    }
    const bool file_select = list_layer >= 0;
    const float k = camera_k.load(std::memory_order_relaxed);
    // A dialog (2026-11-24, the user, of the file select's "This profile will be deleted. Are you sure?": "Put those
    // questions overlayed on top with an opaque background and dim the things behind"): a movie of the second render
    // context (layer + 16: the menus, the pause menu and the Controls screen are of the main one) holding a text inside a
    // button, not a footer of button hints (the delete question; the Controls screen's "Save changes?", shown alone);
    // the last drawn if several. It is drawn after the menu, over a wash darkening the whole view and an opaque card of
    // its own, in the view's middle (45% of its height at most, 55% of its width); the mouse touches it there.
    // Not the game's "Press A to Skip" (2026-12-10, the user's save at the loadout's briefing, "what is happening there":
    // the commander's "Let's go over the basics one more time..." with that hint in such a movie read as a dialog, the
    // view went dark and the commander's box was left out: a black screen)
    int dialog_layer = -1;
    {
        bool text[32] = {}, low[32]; for (bool& f : low) f = true;
        for (int i = 0; i < n; i++) {
            const int L = q[i].layer & 31;
            float b[4]; bounds(i, b);
            // (what can be seen: 2026-12-13, the user's save in the Training Deck after leaving a Combat Sim, "what is
            // happening": the game's "Press A to Skip" stays at the screen's top in the hints' movie, all clear, and with
            // it "Back" and "Accept" under it read as a question: the menu washed black, the hints over it)
            if (q[i].rgba[3] <= .04f) continue;
            if (q[i].kind == 4 && q[i].button && !ff_anark_skip_hint(q[i].key)) text[L] = true;
            if (b[2] > 35.f) low[L] = false;
        }
        for (int L = 31; L >= 16; L--) if (text[L] && !low[L] && L != list_layer) { dialog_layer = L; break; }
    }
    auto add_dialog = [&]() {
        pl->dialog = 0;
        if (dialog_layer < 0) return;
        // Its content: its texts and every piece of a symbol holding one (the buttons' frames and glows, the question);
        // the rest is its frame (the file select's: two pillars, four black tiles at 85% and a tint nearly the screen's
        // size, all of one symbol): kept but for its dark fills and that tint, which the card and the wash replace. Sized
        // and placed by its content; the card around that.
        std::vector<uint32_t> holders;
        // (a countdown with it, as co-op's "Would you like to continue playing?" has, 772D29F0 in its circle: drawn with
        // it, not part of what places it. It comes a moment after the question, and the dialog was sized and placed again
        // by both: it jumped, then settled; 2026-12-15, the user's clip at 9:26)
        uint32_t clock = 0;
        for (int i = 0; i < n; i++)
            if ((q[i].layer & 31) == dialog_layer && q[i].kind == 4 && q[i].key == 0x772D29F0u) clock = q[i].button ? q[i].button : 1u;
        for (int i = 0; i < n; i++)
            if ((q[i].layer & 31) == dialog_layer && q[i].kind == 4 && q[i].button && q[i].button != clock) holders.push_back(q[i].button);
        float u[4] = {1e9f, 1e9f, -1e9f, -1e9f}, fr[4] = {1e9f, 1e9f, -1e9f, -1e9f};   // (fr: its frame's art)
        int kept = 0;
        for (int i = 0; i < n; i++) {
            if ((q[i].layer & 31) != dialog_layer) continue;
            float b[4]; bounds(i, b);
            mv[i] = RfOverlayMove{};
            const bool timer = (q[i].kind == 4 && q[i].key == 0x772D29F0u) || (clock > 1u && q[i].button == clock);
            const bool content = !timer && (q[i].kind == 4 || (q[i].button && std::find(holders.begin(), holders.end(), q[i].button) != holders.end()));
            const bool tint = b[2] - b[0] >= 200.f && b[3] - b[1] >= 280.f;
            const bool fill = q[i].kind == 2 && q[i].rgba[0] < .05f && q[i].rgba[1] < .05f && q[i].rgba[2] < .05f;
            if (!content && (tint || fill)) continue;
            mv[i].keep = 1; mv[i].dialog = 1; kept++;
            if (content) { u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]); }
            else if (q[i].kind == 2 && q[i].rgba[3] > .3f) {
                float a[4];
                if (ArtBox(q[i], a)) { fr[0] = std::min(fr[0], a[0]); fr[1] = std::min(fr[1], a[1]); fr[2] = std::max(fr[2], a[2]); fr[3] = std::max(fr[3], a[3]); }
            }
        }
        if (!kept || !(u[2] > u[0]) || !(u[3] > u[1])) return;
        const float s = std::clamp(std::min(240.f * .45f / (u[2] - u[0]), 400.f * k * .55f / (u[3] - u[1])), .8f, 2.5f);
        pl->dsx = s; pl->dsy = s / k;
        pl->dx0 = static_cast<int>(std::lround(120.f - (u[0] + u[2]) * .5f * s));
        pl->dy0 = static_cast<int>(std::lround(200.f - (u[1] + u[3]) * .5f * pl->dsy));
        const float pad = 14.f * s;   // (14 of the touch screen's pixels)
        pl->dcard[0] = static_cast<float>(pl->dx0) + u[0] * s - pad; pl->dcard[2] = static_cast<float>(pl->dx0) + u[2] * s + pad;
        pl->dcard[1] = static_cast<float>(pl->dy0) + u[1] * pl->dsy - pad / k; pl->dcard[3] = static_cast<float>(pl->dy0) + u[3] * pl->dsy + pad / k;
        // no card of its own (2026-11-24, the user, of the delete question's: "remove the opaque background ... it doesn't
        // look good"): the wash alone behind it (its rectangle is kept, unused, for placement)
        pl->dcard_rgba[0] = .01f; pl->dcard_rgba[1] = .035f; pl->dcard_rgba[2] = .07f; pl->dcard_rgba[3] = 0.f;
        pl->dim_rgba[0] = pl->dim_rgba[1] = pl->dim_rgba[2] = 0.f; pl->dim_rgba[3] = .6f;
        // "Save changes?" (2026-12-04, the user, of leaving Edit Voice: "it needs something to contrast it better with the
        // background. it blends in"; of leaving MODs: "just have it say 'save changes?' with the save and cancel buttons
        // below it ... with a box around it"): a dark box around it, the view washed darker
        // Its box exactly behind the dialog's own frame, where the frame's pictures show (2026-12-08, the user's screenshot
        // with the frame outlined: "The box you put behind save changes doesn't line up ... it should line up with whatever
        // light blue box is there"): it reached past the frame's sides and bottom and stopped short of its top.
        for (int i = 0; i < n; i++)
            if ((q[i].layer & 31) == dialog_layer && q[i].kind == 4 && q[i].key == 0x72F16F06u) {
                pl->dcard_rgba[0] = 0.f; pl->dcard_rgba[1] = .01f; pl->dcard_rgba[2] = .03f; pl->dcard_rgba[3] = .9f;
                pl->dim_rgba[3] = .85f;
                if (fr[2] > fr[0] && fr[3] - fr[1] >= (u[3] - u[1]) * .8f) {   // (a frame about as wide as the content: its pillars)
                    pl->dcard[0] = static_cast<float>(pl->dx0) + fr[0] * s; pl->dcard[2] = static_cast<float>(pl->dx0) + fr[2] * s;
                    pl->dcard[1] = static_cast<float>(pl->dy0) + fr[1] * pl->dsy; pl->dcard[3] = static_cast<float>(pl->dy0) + fr[3] * pl->dsy;
                    static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: \"Save changes?\": its box on its frame (%.0f..%.0f x %.0f..%.0f of the touch screen's pixels)\n", fr[0], fr[2], fr[1], fr[3]); }
                }
                break;
            }
        float ds = s;
        if (deck_placed) {   // (the Training Deck's Reset Scores: the game hides its menu meanwhile, so in the menu's
            // place beside the scores, on its card; in the view's middle it lay over them)
            const float in = 8.f, cw = (deck_card[3] - deck_card[1]) * k, ch = deck_card[2] - deck_card[0];
            ds = std::min({(ch - 2.f * in) / (u[2] - u[0]), (cw - 2.f * in) / (u[3] - u[1]), 1.6f});
            pl->dsx = ds; pl->dsy = ds / k;
            pl->dx0 = static_cast<int>(std::lround((deck_card[0] + deck_card[2]) * .5f - (u[0] + u[2]) * .5f * ds));
            pl->dy0 = static_cast<int>(std::lround((deck_card[1] + deck_card[3]) * .5f - (u[1] + u[3]) * .5f * pl->dsy));
            std::memcpy(pl->dcard, deck_card, sizeof deck_card);
            pl->dcard_rgba[0] = .01f; pl->dcard_rgba[1] = .02f; pl->dcard_rgba[2] = .035f; pl->dcard_rgba[3] = .9f;
            pl->dim_rgba[3] = .3f;
            deck_at = deck_held = NowS(); deck_look = 1.f;   // (its menu comes back on the card)
            for (int i = 0; i < n; i++) {   // (its frame's pillars, sized for the 3DS screen: left out)
                if (!mv[i].keep || !mv[i].dialog) continue;
                float b[4]; bounds(i, b);
                if (b[0] < u[0] - 4.f || b[1] < u[1] - 4.f || b[2] > u[2] + 4.f || b[3] > u[3] + 4.f) mv[i].keep = 0;
            }
            deck_until.store(NowS() + .1, std::memory_order_relaxed);
        }
        pl->dialog = 1;
        list_rows.store(0, std::memory_order_relaxed);   // (the mouse: the dialog, not the rows)
        menu_sx.store(ds, std::memory_order_relaxed); menu_sy.store(pl->dsy, std::memory_order_relaxed);
        menu_x0.store(static_cast<float>(pl->dx0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->dy0), std::memory_order_relaxed);
        static int told = -1;
        if (told != dialog_layer) { told = dialog_layer; std::fprintf(stderr, "menu: a dialog (movie %d) over the menu, %d pieces\n", dialog_layer & 15, kept); }
    };
    if (file_select) {
        // The file select (2026-11-24, the user's screenshot with two red lines): its three rows (each a frame, its glow,
        // badge, name, percentage and X button) between the top screen's Profile Info box's top and its "Profile 1"
        // banner's bottom (the top screen's buffer x 217.5 and 29.5, measured at 16:9), as large as fits right of the
        // Profile Info (by the art's visible edges: the X buttons' right at the touch buffer's y 47, the frames' left at
        // 270), the rows spaced to fill the height; one see-through card behind them all ("go back to having the opaque
        // background over the profile select"). Fixed bands (not what is drawn this frame: the rows slide in).
        SetShift(0.f);
        constexpr float kTop = 217.5f, kBottom = 29.5f, kRight = 47.f, kLeft = 270.3f;
        static const float band[3][2] = {{172.2f, 229.8f}, {121.8f, 179.4f}, {71.4f, 129.0f}};   // the frames' quads
        static const float vis[3][2] = {{179.7f, 223.3f}, {129.3f, 172.9f}, {78.9f, 122.5f}};    // their art inside
        int kept = 0;
        for (int i = 0; i < n; i++) {
            static int show_bl = -1; if (show_bl < 0) show_bl = std::getenv("PWR_FF_SHOW_BLACKLIST") != nullptr;   // (a test)
            mv[i] = RfOverlayMove{};
            mv[i].keep = q[i].layer == list_layer && (show_bl || !blacklist || q[i].button != blacklist);
            kept += mv[i].keep;
        }
        if (!kept) return 0;
        const float room = 400.f * k - (200.f * (k - 1.f) + 182.f) - 2.f * kMenuMargin;
        const float span = vis[0][1] - vis[2][0];
        const float s = std::max(.5f, std::min((kTop - kBottom) / span, room / (kLeft - kRight)));
        const float sx = s, sy = s / k;
        const float x0 = kTop - vis[0][1] * sx, y0 = kMenuMargin / k - kRight * sy;
        pl->sx = sx; pl->sy = sy; pl->x0 = static_cast<int>(std::lround(x0)); pl->y0 = static_cast<int>(std::lround(y0));
        // each row moved down (touch pixels) so the third's art ends at kBottom, the second halfway
        const float dx3 = std::min(0.f, (kBottom - static_cast<float>(pl->x0)) / sx - vis[2][0]);
        const float dx[3] = {0.f, dx3 * .5f, dx3};
        for (int i = 0; i < n; i++) {
            if (!mv[i].keep) continue;
            float b[4]; bounds(i, b);
            const float c = (b[0] + b[2]) * .5f;
            int r = 0;
            for (int j = 1; j < 3; j++) if (std::fabs(c - (band[j][0] + band[j][1]) * .5f) < std::fabs(c - (band[r][0] + band[r][1]) * .5f)) r = j;
            mv[i].dx = dx[r];
        }
        for (int r = 0; r < 3; r++) {   // where each row is now, for the mouse (ff_panel_touch)
            list_lo[r].store(band[r][0] + dx[r], std::memory_order_relaxed); list_hi[r].store(band[r][1] + dx[r], std::memory_order_relaxed);
            list_dx[r].store(dx[r], std::memory_order_relaxed);
        }
        list_rows.store(3, std::memory_order_relaxed);
        const float pad = 5.f;
        pl->cards = 1;
        pl->card[0][0] = kBottom - pad; pl->card[0][2] = kTop + pad;
        pl->card[0][1] = static_cast<float>(pl->y0) + kRight * sy - pad / k; pl->card[0][3] = static_cast<float>(pl->y0) + kLeft * sy + pad / k;
        pl->card_rgba[0] = .01f; pl->card_rgba[1] = .035f; pl->card_rgba[2] = .07f;   // msr2ds's card
        pl->card_rgba[3] = std::clamp(P::menu_backdrop.load(std::memory_order_relaxed), 0.f, 1.f);
        menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
        menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
        add_dialog();
        return 1;
    }
    list_rows.store(0, std::memory_order_relaxed);
    // Another menu (the pause menu, 2026-11-24: its own movie of a full-screen black backdrop and three buttons with their
    // texts, over the HUD's frame movie): the movies holding text, but not a footer of button hints (every piece in the
    // screen's bottom 35 pixels), without full-screen backdrops; placed by what they draw.
    int kept = 0;
    float u[4] = {1e9f, 1e9f, -1e9f, -1e9f};
    bool has_text[32] = {}, footer[32]; for (bool& f : footer) f = true;
    for (int i = 0; i < n; i++) {
        const int L = q[i].layer & 31;
        float b[4]; bounds(i, b);
        if (q[i].kind == 4 && q[i].rgba[3] > .04f) has_text[L] = true;   // (one that can be seen, as ff_anark_touch_state)
        if (b[2] > 35.f && (q[i].rgba[3] > .04f || !(L & 16))) footer[L] = false;   // (nor a clear piece, as above)
    }
    // A panel inside the movie (2026-12-03, the user's video of the Controls screen's Options: "I can't clear read what
    // it's saying"): the game hides what the movie drew so far under a dark backdrop across the whole screen and draws
    // the panel on it; the backdrops are left out here, so what it hides is left out instead (cut: the last such
    // backdrop after the movie's other pieces, in its draw order)
    int cut[32]; for (int& c : cut) c = -1;
    {
        bool seen[32] = {};
        for (int i = 0; i < n; i++) {
            const int L = q[i].layer & 31;
            float b[4]; bounds(i, b);
            const bool backdrop = b[2] - b[0] >= 230.f && b[3] - b[1] >= 310.f;
            const bool dark = q[i].kind == 2 && q[i].rgba[0] < .12f && q[i].rgba[1] < .12f && q[i].rgba[2] < .12f && q[i].rgba[3] > .3f && !q[i].additive;
            if (backdrop && dark && seen[L]) cut[L] = i;
            else if (!backdrop) seen[L] = true;
        }
        static int told = -1; int any = 0; for (int c : cut) any |= c >= 0;
        if (any != told) { told = any; if (any) std::fprintf(stderr, "menu: a panel over the rest of its movie (what it hides left out)\n"); }
    }
    for (int i = 0; i < n; i++) {
        const int L = q[i].layer & 31;
        float b[4]; bounds(i, b);
        const bool backdrop = b[2] - b[0] >= 230.f && b[3] - b[1] >= 310.f;
        mv[i] = RfOverlayMove{};
        mv[i].keep = has_text[L] && !footer[L] && !backdrop && L != dialog_layer && i > cut[L];
        if (!mv[i].keep) continue;
        kept++;
        u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]);
    }
    // Blast Ball's Match Over (2026-12-14, the user's save at a match's end, its touch screen's panel drawn over the top
    // screen's Match Results and their scores: "fix the screen"): its title and two buttons alone (New match, Exit), not
    // the panel's backdrop, scan lines and frame, which reach past the screen's sides (500 across); placed beside the
    // results' box as a mission's Retry and Quit are (below), on a dark card
    constexpr uint32_t kMatchOver = 0xEF0A9E12u, kNewMatch = 0x40B49400u, kExitMatch = 0x9E1E5C76u;
    bool match_over = false;
    {
        uint32_t own[3] = {}; int layer = -1;
        for (int i = 0; i < n; i++) {
            if (!mv[i].keep || q[i].kind != 4 || !q[i].button) continue;
            const int w = q[i].key == kMatchOver ? 0 : q[i].key == kNewMatch ? 1 : q[i].key == kExitMatch ? 2 : -1;
            if (w >= 0) { own[w] = q[i].button; layer = q[i].layer & 31; }
        }
        if (own[0] && (own[1] || own[2])) {
            match_over = true;
            // (should the title's symbol be the whole panel, backdrop and frame with it: then the title's text alone)
            float tb[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (int i = 0; i < n; i++) if (mv[i].keep && q[i].button == own[0]) { float b[4]; bounds(i, b); tb[0] = std::min(tb[0], b[0]); tb[1] = std::min(tb[1], b[1]); tb[2] = std::max(tb[2], b[2]); tb[3] = std::max(tb[3], b[3]); }
            const bool title_text = tb[2] - tb[0] > 150.f || tb[3] - tb[1] > 300.f;
            kept = 0; u[0] = u[1] = 1e9f; u[2] = u[3] = -1e9f;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep) continue;
                // (and other movies' pieces: only Match Over's own)
                if ((q[i].layer & 31) != layer || (q[i].button != own[0] && q[i].button != own[1] && q[i].button != own[2])) { mv[i].keep = 0; continue; }
                if (title_text && q[i].button == own[0] && !(q[i].kind == 4 && q[i].key == kMatchOver)) { mv[i].keep = 0; continue; }
                float b[4]; bounds(i, b);
                kept++;
                u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]);
            }
        }
    }
    // The co-op pause (2026-12-15, the user's clip at 6:11: "the pause ... there's something not right there"): its own
    // movie only ("Resume mission" D193CD89, "Mute Team Audio" 75CFB97C). The game plays on under it, and the HUD's touch
    // screen stays: its map's picture (a 256 x 256 the game draws the map into, which then held a copy of the world) and
    // its frame's bars were taken for the menu and centered with it, a framed picture behind the buttons and blue bars
    // beside them. On a dark card (nothing of the game's behind it: the world in play shows through)
    bool coop_pause = false;
    {
        int layer = -1; bool team = false;
        for (int i = 0; i < n; i++) {
            if (!mv[i].keep || q[i].kind != 4) continue;
            if (q[i].key == 0xD193CD89u && layer < 0) layer = q[i].layer & 31;
            team |= q[i].key == 0x75CFB97Cu;
        }
        if (layer >= 0 && team) {
            coop_pause = true;
            kept = 0; u[0] = u[1] = 1e9f; u[2] = u[3] = -1e9f;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep) continue;
                if ((q[i].layer & 31) != layer) { mv[i].keep = 0; continue; }
                float b[4]; bounds(i, b);
                kept++;
                u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]);
            }
            static bool told;
            if (!told) { told = true; std::fprintf(stderr, "menu: the co-op pause: its own menu alone, on a card (the HUD's touch screen under it left out)\n"); }
        }
    }
    if (!kept || !(u[2] > u[0]) || !(u[3] > u[1])) {   // nothing but a dialog (or nothing)
        if (dialog_layer < 0) {
            if (!deck_placed || deck_look <= 0.f || NowS() - deck_at > .2) return 0;
            // (the Training Deck between its Reset Scores' question and its menu coming back: the card alone)
            pl->sx = pl->sy = 1.f; pl->x0 = pl->y0 = 0; pl->cards = 1;
            std::memcpy(pl->card[0], deck_card, sizeof deck_card);
            pl->card_rgba[0] = .01f; pl->card_rgba[1] = .02f; pl->card_rgba[2] = .035f; pl->card_rgba[3] = .8f * deck_look;
            deck_until.store(NowS() + .1, std::memory_order_relaxed);
            return 1;
        }
        pl->sx = pl->sy = 1.f; pl->x0 = pl->y0 = 0; pl->cards = 0; pl->card_rgba[3] = 0.f;
        add_dialog();
        return pl->dialog;
    }
    float tall = 2.f * std::max(120.f - u[0], u[2] - 120.f), wide = 2.f * std::max(160.f - u[1], u[3] - 160.f);
    // The Controls screen (2026-12-03, the user's video: switching CONFIG A and B, "the boxes change in shape. that should
    // not be happening"): its tabs draw 292 and 344 pixels across (B wider), so placed by what each draws it changed size;
    // placed as the wider (and taller) one always, on a dark card of that size ("hard to read and need a background")
    const bool controls = ff_anark_controls_shown() != 0;
    if (controls) { tall = std::max(tall, 218.f); wide = std::max(wide, 344.f); }
    // Beside the top screen's own box (2026-12-02, the user, of a mission's results with its Retry / Quit drawn over the
    // scores: "make room for both of these objects by dynamically moving the results screen over to the left and then on
    // the right side of the screen have the retry and quit menu there"): the top screen's 2D (its box, the 3DS screen's
    // width at its shape) eases to the view's left edge (ff_ui_shift), the menu goes in the middle of the room left on the
    // right; both at one scale (the box's pixels and the touch screen's alike) as large as the view's width takes, the box
    // at most its own size (the 3DS screen's height) and the menu at most 85% of the height. Where that would leave the
    // box under 75% (16:9), over the box in the middle as before. Recognized by its buttons' texts (Retry, Quit).
    {
        constexpr uint32_t kRetry = 0xF3A4DF3Du, kQuit = 0xC11AA70Bu;
        bool side = match_over;
        for (int i = 0; i < n && !side; i++) side = mv[i].keep && q[i].kind == 4 && (q[i].key == kRetry || q[i].key == kQuit);
        // in the view's pixels (its 400 k across): the box 400 b, the menu wide s, three margins
        // Match Over in a narrower view than 21:9 (2026-12-15, the user's clip at 16:56 at 1.95:1, "that screen is all
        // messed up with bottom and top screens overlapping"): the box went under 75% there, and the menu over it. Its
        // box may go down to 55% (its scores stay readable), the menu to 45%; its height its own (it is centered on its
        // own middle, and its title lies at the touch screen's top edge: twice its distance from the middle was 238)
        const float own_tall = match_over ? u[2] - u[0] : tall, b_min = match_over ? .55f : .75f, s_min = match_over ? .45f : .55f;
        const float W = 400.f * k - 3.f * kMenuMargin, cap = 240.f * .85f / own_tall;
        float b = W / (400.f + wide), s = b;
        if (s > cap) { s = cap; b = (W - wide * s) / 400.f; }
        if (b > 1.f) { b = 1.f; s = std::min({(W - 400.f) / wide, cap, 1.4f}); }
        if (side && b >= b_min && s >= s_min) {
            const float m = kMenuMargin / k, box = 400.f * b / k;   // (the buffer's units across: the view's pixels over k)
            const float d = 200.f - box * .5f - m;                  // the box's move: to the view's left edge (the buffer's high y)
            const float mid = (m + (400.f - 2.f * m - box)) * .5f;  // the room's middle, from the view's right edge to the box
            const float sx = s, sy = s / k;
            pl->sx = sx; pl->sy = sy;
            pl->x0 = static_cast<int>(std::lround(120.f - 120.f * sx)); pl->y0 = static_cast<int>(std::lround(mid - 160.f * sy));
            pl->cards = 0; pl->card_rgba[3] = 0.f;
            if (match_over) {   // (Match Over's card: around its title and buttons, its middle level with the box's, the
                                // view's: 2026-12-14, the user's screenshot, a line through the box's middle, "center the
                                // right box with the left box"; they lie in the touch screen's upper part)
                pl->x0 = 120.f - (u[0] + u[2]) * .5f * sx;
                const float pad = 6.f;
                pl->cards = 1;
                pl->card[0][0] = static_cast<float>(pl->x0) + u[0] * sx - pad; pl->card[0][2] = static_cast<float>(pl->x0) + u[2] * sx + pad;
                pl->card[0][1] = static_cast<float>(pl->y0) + u[1] * sy - pad / k; pl->card[0][3] = static_cast<float>(pl->y0) + u[3] * sy + pad / k;
                pl->card_rgba[0] = .01f; pl->card_rgba[1] = .035f; pl->card_rgba[2] = .07f;
                pl->card_rgba[3] = std::clamp(P::menu_backdrop.load(std::memory_order_relaxed), 0.f, 1.f);
            }
            menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
            menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
            SetPlace(d / 200.f, b);
            static bool told; if (!told) { told = true; std::fprintf(stderr, "menu: beside the top screen's box (the box at %.2f, moved %.0f of the view's pixels left; the menu at %.2f)\n", b, d * k, s); }
            add_dialog();
            return 1;
        }
    }
    // The Training Deck (2026-12-13, the user: "we need to rework this menu. Share the screen between the two. The training
    // deck lower screen elements on the right and the descriptions on the left"): the top screen's box (its frame, the
    // Blast Ball picture or the choice's name, its description, Ranking Scores) at the view's left, the touch screen's
    // title and three buttons at its right on a dark card as tall as the box; each as large as the width lets both be, the
    // room left over shared out. By where the game draws them at rest (both open and close with an animation): the box
    // 18.7..381.3 across and 10.6..235 up of the top screen's 400 x 240, the menu 23..306 in from the right and 43..233
    // up of the touch screen's 320 x 240.
    {
        bool deck = false; uint32_t deck_title = 0;
        for (int i = 0; i < n && !deck; i++) if (mv[i].keep && q[i].kind == 4 && q[i].key == 0x097E9710u) { deck = true; deck_title = q[i].button; }   // "Training Deck"
        if (deck) {
            constexpr float kBoxW = 362.6f, kBoxH = 224.4f, kBoxMid = 122.8f, kMenuW = 283.f, kMenuH = 190.f, kMenuMidX = 138.f, kMenuMidY = 164.5f;
            const float W = 400.f * k, m = 6.f, pad = 8.f;
            // (the card's height is the box's; its width the menu's: b where the menu fills both)
            const float b = std::min(1.f, (kMenuH * (W - 3.f * m - 2.f * pad) + kMenuW * 2.f * pad) / (kMenuW * kBoxH + kMenuH * kBoxW));
            const float sm = (kBoxH * b - 2.f * pad) / kMenuH, cw = kMenuW * sm + 2.f * pad, room = std::max(m, (W - kBoxW * b - cw) / 3.f);
            const float up = 120.f + (kBoxMid - 120.f) * b, right = room + cw * .5f;   // (both's middle, up; the card's, in from the right)
            // Shooting Range and Combat Sim chosen: a panel of their own (Training, Rank Test) the game draws over the menu
            // on a black backing (5..265 up, 20..300 in), both left out here: its title and buttons (64..212 up, 32..288
            // in) in the menu's place on the card
            int back = -1;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || q[i].kind != 2 || q[i].additive || q[i].rgba[0] > .12f || q[i].rgba[1] > .12f || q[i].rgba[2] > .12f || q[i].rgba[3] < .3f) continue;
                float b[4]; bounds(i, b);
                if (b[2] - b[0] >= 220.f && b[3] - b[1] >= 250.f) back = i;
            }
            for (int i = 0; i <= back; i++) mv[i].keep = 0;
            const float sp = back < 0 ? sm : std::min((kBoxH * b - 2.f * pad) / 148.f, (cw - 2.f * pad) / 256.f);
            pl->sx = sp; pl->sy = sp / k;
            pl->x0 = up - kMenuMidX * sp; pl->y0 = right / k - (back < 0 ? kMenuMidY : 160.f) * pl->sy;
            pl->cards = 1;
            pl->card[0][0] = up - kBoxH * b * .5f; pl->card[0][2] = up + kBoxH * b * .5f;
            pl->card[0][1] = (right - cw * .5f) / k; pl->card[0][3] = (right + cw * .5f) / k;
            // The title and the card only with the buttons (2026-12-13, the user: "when you ... select rank it still displays
            // the training deck messaging for a few moments": the choice made, the game closes its panel and leaves the
            // title on the touch screen until the view has faded): the title as clear as they are; the card while they
            // show, and through the moment between the two menus (about .13 s without either), when the box beside it
            // stays open; a choice made closes the box too, and then the card goes with the buttons
            // (and its first menu, under the panel until then, not seen again: the game hides it a frame late)
            const float tall = pica_ui_box_tall();
            const bool open = tall > 1.6f;
            const double now = NowS();
            if (open || now - deck_at > .2) deck_chosen = false;
            else if (back >= 0) deck_chosen = true;
            if (deck_chosen && back < 0) for (int i = 0; i < n; i++) if (q[i].button != deck_title) mv[i].keep = 0;
            float seen = 0.f;
            for (int i = 0; i < n; i++) if (mv[i].keep && q[i].button != deck_title) seen = std::max(seen, q[i].rgba[3]);
            seen = std::min(1.f, seen * 2.f);
            if (now - deck_at > .2) deck_look = 0.f;   // (just opened)
            const float dt = static_cast<float>(std::clamp(now - deck_at, 0., .05));
            deck_at = now;
            if (seen > .04f) deck_held = now;
            deck_look = std::clamp(deck_look + (now - deck_held < .18 ? dt / .08f : -dt / .08f), 0.f, 1.f);
            if (!open) deck_look = std::min(deck_look, seen);
            static const bool trace = std::getenv("PWR_FF_DECK_TRACE") != nullptr;   // (a test)
            if (trace) std::fprintf(stderr, "deck: box %.2f tall, buttons %.2f, card %.2f\n", tall, seen, deck_look);
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || q[i].button != deck_title) continue;
                if (seen > .04f) mv[i].alpha = std::max(1e-3f, q[i].rgba[3] * seen); else mv[i].keep = 0;
            }
            if (deck_look <= 0.f) pl->cards = 0;
            pl->card_rgba[0] = .01f; pl->card_rgba[1] = .02f; pl->card_rgba[2] = .035f; pl->card_rgba[3] = .8f * deck_look;
            menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
            menu_x0.store(pl->x0, std::memory_order_relaxed); menu_y0.store(pl->y0, std::memory_order_relaxed);
            SetPlaceNow(1.f - 2.f * (room + kBoxW * b * .5f) / W, b);
            deck_placed = true;
            std::memcpy(deck_card, pl->card[0], sizeof deck_card);
            deck_until.store(NowS() + .1, std::memory_order_relaxed);
            static float told; if (told != b) { told = b; std::fprintf(stderr, "menu: the Training Deck: the top screen's box at the left at %.2f, the touch screen's buttons at the right at %.2f\n", b, sm); }
            add_dialog();   // (Reset Scores' question)
            return 1;
        }
    }
    // The campaign's choice of play (2026-12-15, the user: "in the campaign remove the local play button and have the online
    // button work as local play", "to be clear on campaign it is co-op on the campaign"): Solo Play and Online side by
    // side where the game has its three tiles, Local Play's left out; Online opens Local Play's co-op, where the port's
    // online rooms are: its place clicks Local Play's middle, its A taps it (ff_menu_input), as Blast Ball's Online
    {
        constexpr uint32_t kSolo = 0xFED6B52Du, kLocal = 0xD48BE3DBu, kOnline = 0x6B322A9Fu;
        uint32_t tile[3] = {}; int at = -1;
        for (int i = 0; i < n; i++) {
            if (!mv[i].keep || q[i].kind != 4) continue;
            const int c = q[i].key == kSolo ? 0 : q[i].key == kLocal ? 1 : q[i].key == kOnline ? 2 : -1;
            if (c < 0) continue;
            tile[c] = q[i].button;
            if (q[i].rgba[0] > .85f && q[i].rgba[3] > .95f) at = c;   // (the chosen one's text: white and opaque)
        }
        if (dialog_layer < 0 && tile[0] && tile[1] && tile[2]) {
            // (the tiles' art across, in from the touch screen's right: Solo Play 231..293, Local Play 96..228, Online
            // 30..92, 53..185 up; the two kept each go 67.5 toward the middle, the game's gap of 4 between them)
            constexpr float kMove = 67.5f;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || !q[i].button) continue;
                if (q[i].button == tile[1]) mv[i].keep = 0;
                else if (q[i].button == tile[0]) mv[i].dy -= kMove;
                else if (q[i].button == tile[2]) mv[i].dy += kMove;
            }
            // (a click on Solo Play goes where the game has it; on Online, the port's: ff_menu_input opens Local Play)
            const float reg[2][9] = {{53.f, 231.f - kMove, 185.f, 293.f - kMove, 0.f, 0.f, 1.f, 0.f, -kMove},
                                     {53.f, 30.f + kMove, 185.f, 92.f + kMove, 0.f, 0.f, -1.f, 0.f, 0.f}};
            for (int r = 0; r < 2; r++) for (int c = 0; c < 9; c++) lobby_reg[r][c].store(reg[r][c], std::memory_order_relaxed);
            lobby_nreg.store(2, std::memory_order_relaxed);
            const double now = NowS();
            lobby_until.store(now + kHeld, std::memory_order_relaxed);
            if (at >= 0) camp_at.store(at, std::memory_order_relaxed);
            camp_until.store(now + kHeld, std::memory_order_relaxed);
            held_ran.store(true, std::memory_order_relaxed);
            static bool told;
            if (!told) { told = true; std::fprintf(stderr, "menu: the campaign's choice of play: Solo Play and Online (Online opens Local Play's co-op)\n"); }
        }
    }
    // Blast Ball's screens (2026-12-13, the user: "move the ratings section from the top section up and shove in the BLAST
    // BALL with customize and pracitve across the bottom of the screen"): the touch screen's buttons in a row at the view's
    // bottom, above them the top screen's box (the player's rating and scores) with the choice's description under it,
    // 162..383 across and 10..232 up of its 400 x 240, as large as the room left is high, right of the middle where the
    // game has them (the Mech stands at the left). Two menus, the box the same over both: BLAST BALL, Customize, Practice;
    // and behind BLAST BALL, Solo Play, Local Play, Download Play, Online, its title at the view's top left. On the touch
    // screen some lie over others: the cursor's left and right go along the row (ff_menu_input)
    {
        // (each button's art: its text's key, its middle up and in from the right, its height and width)
        struct Piece { uint32_t key; float up, in, tall, wide; };
        constexpr uint32_t kBlast = 0x70A2400Cu;
        static constexpr Piece kFirst[3] = {{kBlast, 168.f, 160.f, 68.f, 206.f}, {0x79F8DCD8u, 108.5f, 222.5f, 61.f, 121.f}, {0x8F8F79C0u, 108.5f, 97.5f, 61.f, 121.f}};
        static constexpr Piece kSecond[4] = {{0x2F77C392u, 106.3f, 260.3f, 86.f, 63.f}, {0x30C4A380u, 118.7f, 158.3f, 56.f, 131.f}, {0x3B3481EDu, 61.3f, 160.f, 53.f, 131.f}, {0x3BDEC89Eu, 106.3f, 57.7f, 86.f, 63.f}};
        static constexpr Piece kTitle = {kBlast, 181.f, 160.f, 29.f, 253.f};
        uint32_t first[3] = {}, second[4] = {}; int at = -1; bool other = false, badge = false;
        float seen = 0.f;
        for (int i = 0; i < n; i++) {
            if (!mv[i].keep || q[i].kind != 4) continue;
            int b = -1;
            for (int c = 0; c < 3; c++) if (q[i].key == kFirst[c].key) { b = c; first[c] = q[i].button; }
            for (int c = 0; c < 4; c++) if (q[i].key == kSecond[c].key) { b = 10 + c; second[c] = q[i].button; }
            if (b < 0) { other = true; continue; }
            if (b == 0) { float r[4]; bounds(i, r); badge = r[0] + r[2] < 2.f * 178.f; }   // (the first menu's button, its text's middle 169 up; the title's is at 187)
            seen = std::max(seen, q[i].rgba[3]);
            if (q[i].rgba[0] > .85f && q[i].rgba[3] > .95f) at = b;   // (the chosen one's text: white and opaque)
        }
        const double now = NowS();
        const bool lately = now - blast_last < .2;   // (one menu giving way to the other: a few frames with only some of their pieces)
        const bool in_second = second[0] || second[1] || second[2] || second[3], in_first = !in_second && (first[1] || first[2] || badge);
        const bool whole = (first[0] && first[1] && first[2]) || (first[0] && second[0] && second[1] && second[2] && second[3]);
        if (dialog_layer < 0 && !other && (whole || (lately && (in_first || in_second || first[0])))) {
            static int menu = 1;
            const int was_menu = menu;
            menu = in_first ? 1 : 2;
            const Piece* const piece = menu == 1 ? kFirst : kSecond;
            const uint32_t* const button = menu == 1 ? first : second;
            // (2026-12-15, the user: "make Online open Local Play and remove Local Play and Download play buttons": the
            // second menu shows Solo Play and Online only; Online's place clicks Local Play's, its A taps it
            // (ff_menu_input): the port's online play is Local Play's, the game's own Online and Download Play have
            // nothing behind them here)
            static constexpr int kAll[4] = {0, 1, 2, 3}, kShown2[2] = {0, 3};
            const int* const shown = menu == 1 ? kAll : kShown2;
            const int count = menu == 1 ? 3 : 2;
            if (menu == 2)
                for (int i = 0; i < n; i++)
                    if (mv[i].keep && q[i].button && (q[i].button == second[1] || q[i].button == second[2])) mv[i].keep = 0;
            constexpr float kRow = 66.f, kTopH = 224.f, kTopMid = 121.f;
            const float W = 400.f * k, m = 7.f;
            float all = 0.f, high = 0.f;
            for (int j = 0; j < count; j++) { all += piece[shown[j]].wide; high = std::max(high, piece[shown[j]].tall); }
            const float sb = std::min({.9f, kRow / high, (W - 2.f * m - 16.f) / all * .95f});
            const float gap = std::min(24.f, (W - 2.f * m - all * sb) / static_cast<float>(count - 1));
            const float row = m + kRow * .5f, over = m + kRow + 4.f;   // (the row's middle, where the rest begins, up)
            const float room = 240.f - 5.f - over, b = std::min(1.f, room / kTopH);
            float in = (W + all * sb + gap * static_cast<float>(count - 1)) * .5f;   // (in from the view's right: the row's left end first)
            int regions = 0;
            for (int j = 0; j < count; j++) {
                const int c = shown[j];
                const float half = piece[c].wide * sb * .5f, dx = row / sb - piece[c].up, dy = (in - half) / sb - piece[c].in;
                in -= 2.f * half + gap;
                if (!button[c]) continue;
                for (int i = 0; i < n; i++) if (mv[i].keep && q[i].button == button[c]) { mv[i].dx += dx; mv[i].dy += dy; }
                float reg[9] = {piece[c].up - piece[c].tall * .5f + dx, piece[c].in - piece[c].wide * .5f + dy, piece[c].up + piece[c].tall * .5f + dx, piece[c].in + piece[c].wide * .5f + dy, 0.f, 0.f, 1.f, dx, dy};
                if (menu == 2 && c == 3) reg[6] = -1.f;   // (Online's place: the port's Online, ff_menu_input opens Local Play)
                for (int r = 0; r < 9; r++) lobby_reg[regions][r].store(reg[r], std::memory_order_relaxed);
                regions++;
            }
            const bool title = menu == 2 && first[0] && !badge;
            if (title) {
                const float dx = (240.f - m) / sb - kTitle.tall * .5f - kTitle.up, dy = (W - m) / sb - kTitle.wide * .5f - kTitle.in;
                for (int i = 0; i < n; i++) if (mv[i].keep && q[i].button == first[0]) { mv[i].dx += dx; mv[i].dy += dy; }
            }
            lobby_nreg.store(regions, std::memory_order_relaxed);
            lobby_until.store(now + kHeld, std::memory_order_relaxed);
            if (at >= 0 || menu != was_menu) blast_at.store((at >= 10) == (menu == 2) ? at : -1, std::memory_order_relaxed);
            blast_until.store(now + kHeld, std::memory_order_relaxed);
            held_ran.store(true, std::memory_order_relaxed);
            pl->sx = sb; pl->sy = sb / k; pl->x0 = pl->y0 = 0.f;
            // (a choice made or the screen left, the game closes the box and leaves the buttons until the next screen, over
            // a black one by then: they go with the box)
            const float box = pica_ui_box_tall(), dt = static_cast<float>(std::clamp(now - blast_last, 0., .05));
            if (!lately) { blast_opened = false; blast_look = 1.f; }
            blast_last = now;
            box_until.store(now + .1, std::memory_order_relaxed);
            if (box > 1.2f) blast_opened = true;
            blast_look = std::clamp(blast_look + (blast_opened && box < 1.2f ? -dt / .12f : dt / .12f), 0.f, 1.f);
            if (blast_look < 1.f)
                for (int i = 0; i < n; i++) if (mv[i].keep) { if (blast_look <= 0.f) mv[i].keep = 0; else mv[i].alpha = std::max(1e-3f, q[i].rgba[3] * blast_look); }
            seen *= blast_look;
            static const bool trace = std::getenv("PWR_FF_DECK_TRACE") != nullptr;   // (a test)
            if (trace) std::fprintf(stderr, "blast: menu %d, %d buttons, title %d, at %d, box %.2f tall, shown %.2f\n", menu, regions, title ? 1 : 0, at, box, blast_look);
            // (a soft dark bar behind the row and the title, see-through over the scene's bright green: as clear as they are)
            pl->cards = seen > 0.f ? title ? 2 : 1 : 0;
            pl->card[0][0] = 0.f; pl->card[0][1] = 0.f; pl->card[0][2] = over - 1.f; pl->card[0][3] = 400.f;
            pl->card[1][0] = 240.f - m - kTitle.tall * sb - 5.f; pl->card[1][1] = (W - m - kTitle.wide * sb - 5.f) / k; pl->card[1][2] = 240.f; pl->card[1][3] = 400.f;
            pl->card_rgba[0] = .01f; pl->card_rgba[1] = .02f; pl->card_rgba[2] = .035f; pl->card_rgba[3] = .55f * std::min(1.f, seen);
            menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
            menu_x0.store(0.f, std::memory_order_relaxed); menu_y0.store(0.f, std::memory_order_relaxed);
            // (the box: its middle 72.5 right of its screen's; 80 right of the view's)
            const float right = std::min(80.f, W * .5f - 6.f - 110.5f * b);
            SetPlaceNow((72.5f * b - right) / (W * .5f), b);
            rise_now.store((over + room * .5f - 120.f - (kTopMid - 120.f) * b) / 120.f, std::memory_order_relaxed);
            blast_placed = true;
            static float told[2]; float& t = told[menu - 1];
            if (t != sb) { t = sb; std::fprintf(stderr, "menu: Blast Ball%s: its %d buttons along the bottom at %.2f, the ratings over them at %.2f\n", menu == 1 ? "" : " (how to play)", count, sb, b); }
            return 1;
        }
    }
    // Blast Ball's match screen (2026-12-14, the user, of the plan to show its pieces as the campaign's HUD: "do as you said
    // except but the held power-up on the bottom left instead of bottom right"). Once the game turns it on (in the
    // training, the first power-up taken) the touch screen holds the arena's map (its left: 212..308 in from the right),
    // the teams' names with the score between them (its middle, 126..217 up), the power-up held with its button's hint
    // (its bottom right) and its frame and footer (another movie). Told by each team's name holding a number (Choose
    // Side's header holds both names, no number). The map where the HUD page puts the map (after the life bar there, if
    // it is there too), as tall as the campaign's map on its dark backing, the Map opacity; the score small at the top's
    // middle; the power-up at the bottom left, after whatever the HUD page puts there; nothing else of it
    {
        constexpr uint32_t kIndigo = 0xC299DDB3u, kGold = 0x94FA993Fu;
        uint32_t ib = 0, gb = 0; int layer = -1;
        for (int i = 0; i < n; i++)
            if (q[i].kind == 4 && (q[i].key == kIndigo || q[i].key == kGold)) { (q[i].key == kIndigo ? ib : gb) = q[i].button; layer = q[i].layer & 31; }
        bool numbered[2] = {false, false};
        if (ib && gb && ib != gb)
            for (int i = 0; i < n; i++)
                if (q[i].kind == 4 && q[i].key != kIndigo && q[i].key != kGold) { numbered[0] |= q[i].button == ib; numbered[1] |= q[i].button == gb; }
        if (numbered[0] && numbered[1]) {
            // (2026-12-14, the user's save at its rules' notice: "this message should appear over top of those hud elements
            // you added": drawn where the game begins the top screen's 2D, as the campaign's map, its notices over them;
            // at the transfer only if that did not come this frame)
            bb_match_until.store(NowS() + .3, std::memory_order_relaxed);
            if (!pica_map_pass() && pica_map_done()) { for (int i = 0; i < n; i++) mv[i].keep = 0; return 0; }
            // Only while the game shows its HUD, the Mech's life bar drawn (in the last .6 s: it may blink) (2026-12-14, the
            // user's save after a goal, the camera behind the Mech, the life bar gone and the pieces about the view: "the
            // hud icons are all over the place here. should they even be on the screen?"); under the rules' notice it is
            {   const bool shown = NowS() - piece_at[0].load(std::memory_order_relaxed) < .6;
                static int told = -1, lines = 0;
                if (told != (shown ? 1 : 0) && lines < 40) { told = shown ? 1 : 0; lines++; std::fprintf(stderr, "screen: Blast Ball's match screen %s\n", shown ? "shown (the game's HUD up)" : "hidden (the game's HUD down: the life bar not drawn)"); }
                if (!shown) { for (int i = 0; i < n; i++) mv[i].keep = 0; SetShift(0.f); return 0; }
            }
            enum { kOut, kMap, kScore, kPower };
            std::vector<int> group(static_cast<std::size_t>(n), kOut);
            float gm[4] = {1e9f, 1e9f, -1e9f, -1e9f}, fm[4] = {1e9f, 1e9f, -1e9f, -1e9f}, gs[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            float gp[4] = {1e9f, 1e9f, -1e9f, -1e9f}, slot[4] = {1e9f, 1e9f, -1e9f, -1e9f}, core[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            auto add = [](float u[4], const float b[4]) { u[0] = std::min(u[0], b[0]); u[1] = std::min(u[1], b[1]); u[2] = std::max(u[2], b[2]); u[3] = std::max(u[3], b[3]); };
            float slot_area = 0.f;
            for (int i = 0; i < n; i++) {
                if (mv[i].dialog || (q[i].layer & 31) != layer || q[i].key == RF_ANARK_KEY_TEAMS_HINT) continue;
                float b[4]; bounds(i, b);
                const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                if (b[3] - b[1] > 330.f) continue;   // (wider than the screen: after a goal its red bars along the top and bottom)
                if (cy > 200.f) {
                    group[static_cast<std::size_t>(i)] = kMap; add(gm, b);
                    if (q[i].kind == 2 && b[2] - b[0] >= 80.f && b[3] - b[1] >= 80.f) add(fm, b);   // (the field's halves)
                } else if (cx >= 120.f) {   // (core: its names, numbers and their shapes, not the names' glows)
                    group[static_cast<std::size_t>(i)] = kScore; add(gs, b);
                    if (q[i].kind == 4 || (q[i].kind == 2 && !q[i].additive)) add(core, b);
                }
                else {
                    group[static_cast<std::size_t>(i)] = kPower;
                    float a[4]; std::memcpy(a, b, sizeof a);
                    if (q[i].kind == 2 && !q[i].additive) ArtBox(q[i], a);
                    add(gp, a);
                    // (its slot: its 128 x 128 picture, else the largest)
                    const float area = (b[2] - b[0]) * (b[3] - b[1]) + (q[i].dim == 0x00800080u && !q[i].additive ? 1e6f : 0.f);
                    if (q[i].kind == 2 && area > slot_area) { slot_area = area; std::memcpy(slot, a, sizeof slot); }
                }
            }
            if (fm[2] > fm[0]) { gm[0] = fm[0] - 4.f; gm[1] = fm[1] - 4.f; gm[2] = fm[2] + 4.f; gm[3] = fm[3] + 4.f; }   // (and the goals' marks)
            if (slot_area > 0.f) std::memcpy(gp, slot, sizeof gp);   // (its slot, the button's hint by it)
            const float W = 400.f * k, now_k = std::max(k, 1e-3f);
            int place[4];
            for (int i = 0; i < 4; i++) { place[i] = P::hud_place[i].load(std::memory_order_relaxed); if (place[i] < 0 || place[i] > 4) place[i] = i == 3 ? 4 : i; }
            float edge = 1.f;
            if (P::hud_within_16_9.load(std::memory_order_relaxed) && kNative * k > 16.f / 9.f) edge = (16.f / 9.f) / (kNative * k);
            const bool cockpit = P::show_cockpit.load(std::memory_order_relaxed);
            const float top = cockpit ? .80f : .95f;
            const double now = NowS();
            // a rectangle at a HUD place (as HudPieceRect: across -1 at the view's right .. 1 its left, up -1..1) after the
            // game's pieces put there (drawn just now) and those given
            auto stack = [&](int at, const float (*before)[2], int nbefore, float w, float h, float r[4]) {
                const float side = .04f, gap = .03f;
                float cursor = at == 2 || at == 4 ? -.95f : top;
                auto put = [&](float pw, float ph, float* rr) {
                    if (at == 1 || at == 4) { rr[0] = -edge + side; rr[1] = rr[0] + pw; } else { rr[1] = edge - side; rr[0] = rr[1] - pw; }
                    if (at == 2 || at == 4) { rr[2] = cursor; rr[3] = cursor + ph; cursor = rr[3] + gap; } else { rr[3] = cursor; rr[2] = cursor - ph; cursor = rr[2] - gap; }
                };
                float t[4];
                for (int p = 0; p < 2; p++) {
                    if (place[p] != at || now - piece_at[p].load(std::memory_order_relaxed) > .3) continue;
                    float pw, ph; PieceSize(p, pw, ph);
                    if (pw > 0.f && ph > 0.f) put(pw, ph, t);
                }
                for (int j = 0; j < nbefore; j++) put(before[j][0], before[j][1], t);
                put(w, h, r);
            };
            // the scales: the map as tall as the campaign's (34% of the view times Map size), the score at .4, the power-up
            // at .5 of the touch screen's size
            const float sm = gm[2] > gm[0] ? 240.f * .34f * std::clamp(P::minimap_size.load(std::memory_order_relaxed) / 1.15f, .6f, 1.5f) / (gm[2] - gm[0]) : 0.f;
            constexpr float ss = .4f, sp = .5f;
            const bool map_on = sm > 0.f && P::show_minimap.load(std::memory_order_relaxed) && place[2] != kHudHidden;
            float mr[4] = {0, 0, 0, 0}, map_size[1][2] = {{(gm[3] - gm[1]) * sm / (W * .5f), (gm[2] - gm[0]) * sm / 120.f}};
            if (map_on) stack(place[2], nullptr, 0, map_size[0][0], map_size[0][1], mr);
            float pr[4] = {0, 0, 0, 0};
            const bool power_on = gp[2] > gp[0];
            if (power_on) stack(2, map_on && place[2] == 2 ? map_size : nullptr, map_on && place[2] == 2 ? 1 : 0, (gp[3] - gp[1]) * sp / (W * .5f), (gp[2] - gp[0]) * sp / 120.f, pr);
            const float opacity = std::clamp(P::minimap_opacity.load(std::memory_order_relaxed), 0.f, 1.f);
            for (int i = 0; i < n; i++) {
                if (mv[i].dialog) continue;
                const int g = group[static_cast<std::size_t>(i)];
                mv[i] = RfOverlayMove{};
                if (g == kOut || (g == kMap && !map_on) || (g == kPower && !power_on)) continue;
                mv[i].keep = 1;
                if (g == kMap) {   // (its right end and bottom at the place's)
                    mv[i].grow = sm; mv[i].grow_x = gm[0]; mv[i].grow_y = gm[1];
                    mv[i].dx = (mr[2] + 1.f) * 120.f - gm[0]; mv[i].dy = (mr[0] + 1.f) * W * .5f - gm[1];
                    mv[i].alpha = std::max(1e-3f, q[i].rgba[3] * opacity);
                } else if (g == kScore) {   // (its top at the HUD's, in the middle; not while the game's own shows there)
                    if (bb_top_score.load(std::memory_order_relaxed)) { mv[i].keep = 0; continue; }
                    mv[i].grow = ss; mv[i].grow_x = gs[2]; mv[i].grow_y = (gs[1] + gs[3]) * .5f;   // (under the FPS counter, when shown)
                    mv[i].dx = (top + 1.f) * 120.f - (P::show_fps.load(std::memory_order_relaxed) ? 11.f : 0.f) - gs[2]; mv[i].dy = W * .5f - mv[i].grow_y;
                } else {
                    mv[i].grow = sp; mv[i].grow_x = gp[0]; mv[i].grow_y = gp[3];   // (its left end and bottom at the place's)
                    mv[i].dx = (pr[2] + 1.f) * 120.f - gp[0]; mv[i].dy = (pr[1] + 1.f) * W * .5f - gp[3];
                }
            }
            pl->sx = 1.f; pl->sy = 1.f / now_k; pl->x0 = pl->y0 = 0.f;
            pl->cards = 0;
            for (int i = 0; i < RF_OVERLAY_CARDS; i++) pl->card_own[i] = 0;
            constexpr float pad = 3.f;
            if (map_on) {   // (the map's backing, as the campaign's, at the Map opacity)
                const int ci = pl->cards++;
                float* a = pl->card[ci];
                a[0] = (mr[2] + 1.f) * 120.f - pad; a[2] = (mr[3] + 1.f) * 120.f + pad;
                a[1] = (mr[0] + 1.f) * 200.f - pad / now_k; a[3] = (mr[1] + 1.f) * 200.f + pad / now_k;
                pl->card_own[ci] = 1;
                pl->card_rgba_of[ci][0] = 0.f; pl->card_rgba_of[ci][1] = .015f; pl->card_rgba_of[ci][2] = .035f; pl->card_rgba_of[ci][3] = .7f * opacity;
            }
            if (core[2] > core[0] && !bb_top_score.load(std::memory_order_relaxed)) {   // (the score's: its white names over a bright scene)
                float* a = pl->card[pl->cards++];
                const float tx = (top + 1.f) * 120.f - (P::show_fps.load(std::memory_order_relaxed) ? 11.f : 0.f), cy = (gs[1] + gs[3]) * .5f;
                a[0] = tx + (core[0] - gs[2]) * ss - pad; a[2] = tx + (core[2] - gs[2]) * ss + pad;
                a[1] = (W * .5f + (core[1] - cy) * ss) / now_k - pad / now_k; a[3] = (W * .5f + (core[3] - cy) * ss) / now_k + pad / now_k;
            }
            pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .015f; pl->card_rgba[2] = .035f; pl->card_rgba[3] = .6f;
            menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
            menu_x0.store(0.f, std::memory_order_relaxed); menu_y0.store(0.f, std::memory_order_relaxed);
            SetShift(0.f);
            side_placed = true;   // (no boxes of the port's behind its texts)
            {   static float told = -1.f;
                const bool game_score = bb_top_score.load(std::memory_order_relaxed);
                const float key = (map_on ? place[2] + 1 : 0) * 100.f + (power_on ? 1.f : 0.f) + (game_score ? 10.f : 0.f) + sm;
                if (told != key) {
                    told = key;
                    std::fprintf(stderr, "screen: Blast Ball's match screen as the HUD: its map %s (%.2f), %s, the power-up held %s (%.2f)\n",
                                 !map_on ? "not shown" : place[2] == 0 ? "top left" : place[2] == 1 ? "top right" : "bottom left", sm,
                                 game_score ? "its score not (the game's own on the top screen)" : "the score at the top's middle (0.40)",
                                 power_on ? "bottom left" : "not there", sp);
                }
            }
            add_dialog();
            return 1;
        }
    }
    // Blast Ball's Choose Side (2026-12-14, the user's save in its arena: "the bottom screen is still on screen here"). Two
    // steps, the touch screen listing who is on which side in both, drawn whole over the middle: first the top screen's
    // framed picture (Choose Side, then the side the player is on) with the player's name between the sides and its arrows
    // (left Indigo, right Gold) or, a side taken, OK under the table (A); then the arena, where the player walks onto the
    // side's pad and takes it with A (a tap does nothing there). The table split in two: Indigo's header and three rows at
    // the left, Gold's at the right, each on a dark card, the gap between header and rows (the touch screen's Mech
    // pictures, not drawn) closed. In the arena in the view's top corners, clear of the Mech and the player; with the
    // picture beside it, the picture as large as the room between takes, its top level with theirs, the name and arrows,
    // or OK, under it in the middle. The touch screen's 160..320 in from its right are Indigo's, 0..160 Gold's; its header
    // 191.5..236.5 up, its rows 54..156 with the picture and 37..143 in the arena, the name and arrows 158..190, OK under
    // 70. Only that table and those (texts nowhere else), or the middle as before
    {
        constexpr uint32_t kIndigo = 0xC299DDB3u, kGold = 0x94FA993Fu;
        constexpr float kHeadLo = 191.5f, kHeadHi = 236.5f, kGap = 4.f, kHalf = 160.f, kHead = 190.f, kBand = 157.f, kLow = 50.f;
        constexpr float kPicW = 320.f, kPicH = 228.3f, kPicTop = 235.f;   // (the picture's frame: 40..360 across of the top screen's 400, 6.7..235 up)
        uint32_t head = 0; bool indigo = false, gold = false, stray = false;
        for (int i = 0; i < n; i++) if (mv[i].keep && q[i].kind == 4 && (q[i].key == kIndigo || q[i].key == kGold)) { head = q[i].button; (q[i].key == kIndigo ? indigo : gold) = true; }
        float rlo = 1e9f, rhi = -1e9f; bool band = false, low = false;
        if (indigo && gold && head) {
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || q[i].key == RF_ANARK_KEY_TEAMS_HINT) continue;
                float b[4]; bounds(i, b);
                const float cx = (b[0] + b[2]) * .5f;
                if (cx >= kHead) { stray |= q[i].kind == 4 && q[i].button != head; continue; }   // (another text up there: not this screen)
                if (cx >= kBand) band = true;
                else if (cx < kLow) low = true;
                else { rlo = std::min(rlo, b[0]); rhi = std::max(rhi, b[2]); }
            }
        }
        if (indigo && gold && head && !stray && rhi > rlo) {
            const bool picture = band || low || rhi > 150.f;
            const float W = 400.f * k, m = 6.f, g = 10.f, c = std::min(.6f, W * .24f / kHalf), cw = kHalf * c;   // (g: room for a name's arrow)
            const float dxh = (240.f - m) / c - kHeadHi, dxr = dxh + kHeadLo - rhi - kGap;   // (the header's move up, the rows')
            float left = m, b = 1.f, under = 0.f;   // (Indigo's card's left end, the view's units; the picture's scale; its bottom)
            if (picture) {
                b = std::min({1.f, (W - 2.f * (m + cw + g)) / kPicW, (240.f - m - 12.f - 34.f * c) / kPicH});
                left = (W - 2.f * (cw + g) - kPicW * b) * .5f;
                under = 240.f - m - kPicH * b;
            }
            const float dyi = (W - left) / c - 2.f * kHalf, dyg = left / c, dym = W * .5f / c - kHalf;   // (Indigo's across, Gold's, the middle's)
            int regions = 0;
            struct Tap { uint32_t button; float dx, b[4]; };
            std::vector<Tap> taps;   // (the arrows and OK: where a click takes them)
            // (a name's arrow toward the other side, a side taken: 28 units across the middle, its own side's by its row's
            // name, not its middle, which lies on the line as it bobs)
            struct Name { float lo, hi; bool left; };
            std::vector<Name> names;
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || q[i].kind != 4 || q[i].button == head || q[i].key == RF_ANARK_KEY_TEAMS_HINT) continue;
                float b[4]; bounds(i, b);
                const float cx = (b[0] + b[2]) * .5f;
                if (cx >= kLow && cx < kBand) names.push_back({b[0], b[2], (b[1] + b[3]) * .5f >= kHalf});
            }
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog || q[i].key == RF_ANARK_KEY_TEAMS_HINT) continue;
                float b[4]; bounds(i, b);
                const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
                if (q[i].kind == 2 && b[3] - b[1] > 300.f) { mv[i].keep = 0; continue; }   // (the header's black bar across both)
                if ((cx >= kBand && cx < kHead) || cx < kLow) {   // the name and its arrows, or OK: under the picture, in the middle
                    const float mid = cx < kLow ? 40.3f : 174.3f;   // (their texts' middles)
                    mv[i].dx = under * .5f / c - mid; mv[i].dy = dym;
                    // (where its picture shows, not its glow's quad: OK's runs the table's width)
                    if (q[i].kind != 2 || q[i].additive || !q[i].button || !ArtBox(q[i], b)) continue;
                    Tap* t = nullptr;
                    for (Tap& e : taps) if (e.button == q[i].button) { t = &e; break; }
                    if (!t) { taps.push_back({q[i].button, mv[i].dx, {1e9f, 1e9f, -1e9f, -1e9f}}); t = &taps.back(); }
                    t->b[0] = std::min(t->b[0], b[0] + mv[i].dx); t->b[1] = std::min(t->b[1], b[1] + mv[i].dy);
                    t->b[2] = std::max(t->b[2], b[2] + mv[i].dx); t->b[3] = std::max(t->b[3], b[3] + mv[i].dy);
                    continue;
                }
                // (the rows' dark backings: shapes that filled them over the touch screen's pictures, patchy over the
                // scene; the card behind them instead)
                if (q[i].kind == 2 && !q[i].additive && cx < kBand && q[i].rgba[0] < .15f && q[i].rgba[1] < .15f && q[i].rgba[2] < .2f) { mv[i].keep = 0; continue; }
                bool left_side = cy >= kHalf;
                const bool header = cx >= kHead, arrow = q[i].kind == 2 && !q[i].additive && b[2] - b[0] <= 34.f && b[3] - b[1] <= 34.f;
                if (arrow) for (const Name& e : names) if (e.hi > b[0] && e.lo < b[2]) left_side = e.left;
                mv[i].dx = header ? dxh : dxr; mv[i].dy = left_side ? dyi : dyg;
                if (arrow) continue;   // (whole, past its card's inner edge)
                mv[i].cropped = 1; mv[i].crop[0] = 0.f; mv[i].crop[2] = 240.f;
                mv[i].crop[1] = left_side ? kHalf : 0.f; mv[i].crop[3] = left_side ? 2.f * kHalf : kHalf;
            }
            for (const Tap& t : taps) {
                if (regions >= 8 || !(t.b[2] > t.b[0])) continue;
                const float reg[9] = {t.b[0], t.b[1], t.b[2], t.b[3], 0.f, 0.f, 1.f, t.dx, dym};
                for (int r = 0; r < 9; r++) lobby_reg[regions][r].store(reg[r], std::memory_order_relaxed);
                regions++;
            }
            const double now = NowS();
            lobby_nreg.store(regions, std::memory_order_relaxed);
            lobby_until.store(now + .3, std::memory_order_relaxed);
            // The arena: its teams only while L3 (J) is held (2026-12-14, the user: "the indigo/gold thing should be able
            // to be brought up with the L3 button. it appears while you're holding the button"), in and out over .1 s;
            // meanwhile the port's "Hold L3 for teams" (anark_draw.cpp, the device's word for it) small at the view's top
            // left on a card of its own. With the picture they are how a side is taken: always, and no line
            const bool held = teams_hold.load(std::memory_order_relaxed);
            const float dt = static_cast<float>(std::clamp(now - side_last, 0., .05));
            if (now - side_last > .3) side_look = picture || held ? 1.f : 0.f;   // (just opened)
            side_last = now;
            side_look = picture ? 1.f : std::clamp(side_look + (held ? dt : -dt) / .1f, 0.f, 1.f);
            {   static int told = -1, lines = 0;
                if (!picture && told != (held ? 1 : 0) && lines < 40) { told = held ? 1 : 0; lines++; std::fprintf(stderr, "menu: Blast Ball's Choose Side (the arena): the teams %s\n", held ? "shown (L3 or J held)" : "hidden"); } }
            float hb[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (int i = 0; i < n; i++) {
                if (!mv[i].keep || mv[i].dialog) continue;
                if (q[i].key == RF_ANARK_KEY_TEAMS_HINT) {
                    if (picture || side_look >= 1.f) { mv[i].keep = 0; continue; }
                    float b[4]; bounds(i, b);
                    hb[0] = std::min(hb[0], b[0]); hb[1] = std::min(hb[1], b[1]); hb[2] = std::max(hb[2], b[2]); hb[3] = std::max(hb[3], b[3]);
                    continue;
                }
                if (side_look >= 1.f) continue;
                if (side_look <= 0.f) mv[i].keep = 0; else mv[i].alpha = std::max(1e-3f, q[i].rgba[3] * side_look);
            }
            pl->sx = c; pl->sy = c / k; pl->x0 = pl->y0 = 0.f;
            pl->cards = 0;
            for (int i = 0; i < 3; i++) pl->card_own[i] = 0;
            const float lo = (rlo + dxr) * c - 2.f, hi = 240.f - m + 2.f;
            if (side_look > 0.f) {
                float* a = pl->card[pl->cards++]; a[0] = lo; a[1] = (W - left - cw) / k; a[2] = hi; a[3] = (W - left) / k;
                float* g2 = pl->card[pl->cards++]; g2[0] = lo; g2[1] = left / k; g2[2] = hi; g2[3] = (left + cw) / k;
            }
            pl->card_rgba[0] = .01f; pl->card_rgba[1] = .02f; pl->card_rgba[2] = .035f; pl->card_rgba[3] = .88f * side_look;
            if (hb[2] > hb[0]) {   // (the line: half the table's text size, its top left corner kept as it grows)
                constexpr float kHintGrow = .5f, kHintPad = 4.f;
                // (in the Mech, waiting for the match, the game's life bar is at the top left: the line under it)
                float top = 240.f - m;
                if (play_view.load(std::memory_order_relaxed)) {   // (in the match: where the HUD page puts them, those at the top left)
                    for (int p = 0; p < 2; p++) {
                        float r[4];
                        if (P::hud_place[p].load(std::memory_order_relaxed) == 0 && now - piece_at[p].load(std::memory_order_relaxed) < .3 && HudPieceRect(p, r))
                            top = std::min(top, (r[2] + 1.f) * 120.f - 3.f);
                    }
                } else if (now - piece_at[0].load(std::memory_order_relaxed) < .3) top = std::min(top, (piece_native[0][2].load(std::memory_order_relaxed) + 1.f) * 120.f - 3.f);
                const float hx = (top - kHintPad) / c - hb[2], hy = (W - m - kHintPad) / c - hb[3];
                for (int i = 0; i < n; i++) {
                    if (!mv[i].keep || q[i].key != RF_ANARK_KEY_TEAMS_HINT) continue;
                    mv[i].grow = kHintGrow; mv[i].grow_x = hb[2]; mv[i].grow_y = hb[3]; mv[i].dx = hx; mv[i].dy = hy;
                    mv[i].alpha = std::max(1e-3f, q[i].rgba[3] * (1.f - side_look));
                }
                const int ci = pl->cards++;
                float* a = pl->card[ci];
                a[0] = top - 2.f * kHintPad - (hb[2] - hb[0]) * kHintGrow * c; a[2] = top;
                a[1] = (W - m - 2.f * kHintPad - (hb[3] - hb[1]) * kHintGrow * c) / k; a[3] = (W - m) / k;
                pl->card_own[ci] = 1;
                pl->card_rgba_of[ci][0] = .01f; pl->card_rgba_of[ci][1] = .02f; pl->card_rgba_of[ci][2] = .035f; pl->card_rgba_of[ci][3] = .7f * (1.f - side_look);
            }
            menu_sx.store(pl->sx, std::memory_order_relaxed); menu_sy.store(pl->sy, std::memory_order_relaxed);
            menu_x0.store(0.f, std::memory_order_relaxed); menu_y0.store(0.f, std::memory_order_relaxed);
            side_placed = true;
            // (the picture: smaller in the middle, its top level with the cards'; scaled around the view's middle)
            if (picture) {
                SetPlaceNow(0.f, b);
                side_until.store(now + .1, std::memory_order_relaxed);
                rise_now.store((240.f - m - 120.f - (kPicTop - 120.f) * b) / 120.f, std::memory_order_relaxed);
                blast_placed = true;
            } else SetShift(0.f);
            static float told[2]; float& t = told[picture ? 1 : 0];
            if (t != c * b) {
                t = c * b;
                if (picture) std::fprintf(stderr, "menu: Blast Ball's Choose Side: the top screen's picture in the middle at %.2f, Indigo's players left of it, Gold's right, at %.2f\n", b, c);
                else std::fprintf(stderr, "menu: Blast Ball's Choose Side (the arena): Indigo's players at the view's top left, Gold's at its top right, at %.2f\n", c);
            }
            add_dialog();
            return 1;
        }
    }
    SetShift(0.f);
    // In the view's middle (2026-11-25, the user's screenshot of the pause menu against the right edge: "the pause screen
    // is completely off centered"): the touch screen's middle (buffer 120, 160; the game centers the pause menu's buttons
    // there, 32..288 of its 320) at the view's (120, 200), so a menu keeps where the game puts it on its screen. As large
    // as fits: what it draws at most 85% of the view's height and half its width (the size it had against the edge).
    uint32_t menu_title_key = 0;
    // Sized by what it draws at rest (2026-12-14, Blast Ball's Customize): a button chosen grows 5% for a moment, and the
    // menu, sized anew each frame by its widest piece, shrank and grew back with each move of the cursor. Its extent is
    // taken once it has been the same for .12 s, and kept by menu (its topmost text) for the next time it opens.
    {
        uint32_t key = 0; float up = -1e9f;
        for (int i = 0; i < n; i++) if (mv[i].keep && q[i].kind == 4 && q[i].bx[0] > up + 2.f) { up = q[i].bx[0]; key = q[i].key; }
        struct Rest { uint32_t key; float tall, wide; };
        thread_local std::vector<Rest> rests{{0x319B1C03u, 238.f, 256.f}, {0x26166AD1u, 239.f, 300.f}};   // (Blast Ball's Customize and Settings: their buttons open larger too, the first time as well)
        thread_local float now_tall = 0.f, now_wide = 0.f; thread_local uint32_t now_key = 0; thread_local double since = 0.;
        const double now = NowS();
        if (key != now_key || std::fabs(tall - now_tall) > .5f || std::fabs(wide - now_wide) > .5f) { now_key = key; now_tall = tall; now_wide = wide; since = now; }
        Rest* rest = nullptr;
        for (Rest& r : rests) if (r.key == key) { rest = &r; break; }
        if (now - since >= .12) {
            if (!rest) { if (rests.size() >= 64) rests.erase(rests.begin()); rests.push_back({key, tall, wide}); rest = &rests.back(); }
            rest->tall = tall; rest->wide = wide;
        }
        if (rest) { tall = rest->tall; wide = rest->wide; }
        menu_title_key = key;
    }
    const float scale = std::max(.5f, std::min(240.f * .85f / tall, 400.f * k * .5f / wide));
    {   static float told_t, told_w;
        bool lobby = false;   // (the lobby: placed by ff_anark_layout; what it draws here changed every frame, a line each)
        for (int i = 0; i < n && !lobby; i++) lobby = q[i].kind == 4 && q[i].key == 0x3E977C51u;
        lobby = lobby || LoadoutShown(q, n) || menu_title_key == 0x23A65086u;   // (the loadout and Set Preset too: ff_anark_layout places them whole)
        if (!lobby &&(std::fabs(tall - told_t) > 1.f || std::fabs(wide - told_w) > 1.f)) {
            told_t = tall; told_w = wide;
            std::fprintf(stderr, "menu: in the view's middle: what it draws %.0f x %.0f of the touch screen's pixels, at %.2f (title %08x)%s\n", wide, tall, scale, menu_title_key, ff_anark_controls_shown() ? " (the Controls screen)" : "");
        }
    }
    const float sx = scale, sy = scale / k;
    const float x0 = 120.f - 120.f * sx, y0 = 200.f - 160.f * sy;
    pl->sx = sx; pl->sy = sy; pl->x0 = static_cast<int>(std::lround(x0)); pl->y0 = static_cast<int>(std::lround(y0));
    pl->cards = 0; pl->card_rgba[3] = 0.f;
    if (controls || coop_pause) {   // the card: the size it is placed at, a margin around (the buffer's pixels)
        const float m = coop_pause ? 8.f : 4.f;
        float* c = pl->card[0];
        c[0] = std::max(0.f, pl->x0 + (120.f - tall * .5f) * sx - m); c[2] = std::min(240.f, pl->x0 + (120.f + tall * .5f) * sx + m);
        c[1] = std::max(0.f, pl->y0 + (160.f - wide * .5f) * sy - m / k); c[3] = std::min(400.f, pl->y0 + (160.f + wide * .5f) * sy + m / k);
        pl->cards = 1;
        pl->card_rgba[0] = 0.f; pl->card_rgba[1] = .01f; pl->card_rgba[2] = .03f; pl->card_rgba[3] = coop_pause ? .7f : .85f;
    }
    menu_sx.store(sx, std::memory_order_relaxed); menu_sy.store(sy, std::memory_order_relaxed);
    menu_x0.store(static_cast<float>(pl->x0), std::memory_order_relaxed); menu_y0.store(static_cast<float>(pl->y0), std::memory_order_relaxed);
    add_dialog();
    return 1;
}
// The mouse on the file select (video.c, rf_panel_touch): the rows are moved apart (ff_anark_layout), so a click on a row
// where it is drawn goes to where the game has it on its touch screen. wx, wy in a window of ww x wh; tx, ty: the touch
// screen's pixels (320 x 240).
extern "C" int ff_panel_touch(float wx, float wy, float ww, float wh, int* tx, int* ty) {
    const bool preset = preset_on.load(std::memory_order_relaxed);
    const bool missions = NowS() < ms_until.load(std::memory_order_relaxed) && ms_stretch.load(std::memory_order_relaxed) > 1.01f;
    const bool lobby = NowS() < lobby_until.load(std::memory_order_relaxed);
    const bool loadout = NowS() < loadout_until.load(std::memory_order_relaxed);
    if (!menu_on_top.load(std::memory_order_relaxed) || (list_rows.load(std::memory_order_relaxed) != 3 && !preset && !missions && !lobby && !loadout) || !s.panel_on) return 0;
    const float px = s.panel_f.x * ww, py = s.panel_f.y * wh, pw = s.panel_f.w * ww, ph = s.panel_f.h * wh;
    if (!(pw > 1.f) || !(ph > 1.f)) return 0;
    const float fx = (wx - px) * 320.f / pw, fy = (wy - py) * 240.f / ph;
    if (loadout) {   // the loadout (ff_anark_layout): its words tap the game's MOD and chat buttons; its block where the game has it; elsewhere nothing
        const float bx = 240.f - fy, by = 320.f - fx;   // (the touch screen's units as placed)
        if (loadout_solo.load(std::memory_order_relaxed)) {   // (the solo loadout: the whole touch screen as the game has it)
            float r[4]; for (int c = 0; c < 4; c++) r[c] = loadout_reg[2][c].load(std::memory_order_relaxed);
            const int t0 = loadout_tap[2][0].load(std::memory_order_relaxed), t1 = loadout_tap[2][1].load(std::memory_order_relaxed);
            if (r[2] > r[0] && t0 >= 0 && bx >= r[0] - 3.f && bx <= r[2] + 3.f && by >= r[1] - 3.f && by <= r[3] + 3.f) { *tx = t0; *ty = t1; return 1; }
            if (bx >= 0.f && bx <= 240.f && by >= 0.f && by <= 320.f) { *tx = std::clamp(static_cast<int>(fx), 0, 319); *ty = std::clamp(static_cast<int>(fy), 0, 239); return 1; }
            *tx = *ty = -1; return 1;
        }
        for (int line = 0; line < 3; line++) {
            float r[4]; for (int c = 0; c < 4; c++) r[c] = loadout_reg[line][c].load(std::memory_order_relaxed);
            const int t0 = loadout_tap[line][0].load(std::memory_order_relaxed), t1 = loadout_tap[line][1].load(std::memory_order_relaxed);
            if (r[2] > r[0] && t0 >= 0 && bx >= r[0] - 3.f && bx <= r[2] + 3.f && by >= r[1] - 3.f && by <= r[3] + 3.f) { *tx = t0; *ty = t1; return 1; }
        }
        // (a slot or drone, larger and wider: back through its scale to where the game has it)
        const int nc = std::min(kLoadoutCells, loadout_ncells.load(std::memory_order_relaxed));
        for (int c = 0; c < nc; c++) {
            float v[8]; for (int j = 0; j < 8; j++) v[j] = loadout_cell[c][j].load(std::memory_order_relaxed);
            if (!(v[4] > 0.f) || !(v[5] > 0.f)) continue;
            if (std::fabs(bx - v[0]) > v[6] * v[4] + 2.f || std::fabs(by - v[1]) > v[7] * v[5] + 2.f) continue;
            const float ox = v[2] + (bx - v[0]) / v[4], oy = v[3] + (by - v[1]) / v[5];
            *tx = std::clamp(static_cast<int>(320.f - oy), 0, 319); *ty = std::clamp(static_cast<int>(240.f - ox), 0, 239);
            return 1;
        }
        // (the grid's columns as moved apart: the nearest's move taken back)
        float gy = by;
        if (by >= 80.f) {
            int best = 0; float d = 1e9f;
            for (int c = 0; c < 3; c++) {
                const float sc = loadout_shift[c].load(std::memory_order_relaxed), e = std::fabs(by - (125.f + 80.f * static_cast<float>(c) + sc));
                if (e < d) { d = e; best = c; }
            }
            gy = by - loadout_shift[best].load(std::memory_order_relaxed);
        }
        // (outside the gear: nothing; READY, MOD and chat are where their words are)
        if (bx < 30.f || bx > 221.f || gy < 0.f || gy > 330.f) { *tx = *ty = -1; return 1; }
        *tx = std::clamp(static_cast<int>(320.f - gy), 0, 319); *ty = std::clamp(static_cast<int>(fy), 0, 239);
        return 1;
    }
    if (lobby) {   // the lobby's buttons and hints, moved (ff_anark_layout): a click on one goes where the game has it; elsewhere nothing
        const float bx = 240.f - fy, by = 320.f - fx;   // (where it is drawn, in the touch screen's units as placed)
        const int nr = std::min(8, lobby_nreg.load(std::memory_order_relaxed));
        for (int r = 0; r < nr; r++) {
            float v[9]; for (int c = 0; c < 9; c++) v[c] = lobby_reg[r][c].load(std::memory_order_relaxed);
            if (bx < v[0] || bx > v[2] || by < v[1] || by > v[3]) continue;
            if (v[6] < 0.f) {   // (the port's Online: ff_menu_input opens Local Play)
                const double was = online_click.exchange(NowS(), std::memory_order_relaxed);
                if (NowS() - was > .5) std::fprintf(stderr, "menu: the port's Online clicked\n");
                *tx = *ty = -1; return 1;
            }
            if (!(v[6] > 0.f)) continue;
            const float ox = v[4] + (bx - v[7] - v[4]) / v[6], oy = v[5] + (by - v[8] - v[5]) / v[6];   // (back through the move and the scale)
            *tx = static_cast<int>(320.f - oy); *ty = static_cast<int>(240.f - ox);
            return 1;
        }
        *tx = *ty = -1;
        return 1;
    }
    if (missions) {   // the mission list widened across (ff_anark_layout): a click where a row is drawn goes where the game has it
        const float w = ms_stretch.load(std::memory_order_relaxed), c = ms_stretch_c.load(std::memory_order_relaxed);
        const float by = c + ((320.f - fx) - c) / w;   // (the buffer's y runs in from the right: 320 - x)
        *tx = static_cast<int>(320.f - by); *ty = static_cast<int>(fy);
        return 1;
    }
    float bx = 240.f - fy;   // the touch screen's buffer x (up from its bottom)
    if (preset) {
        // Set Preset's rows, moved across by preset_dy (ff_anark_layout): a click on one goes where the game has it; on
        // one the game does not show now (its other two columns), nothing
        if (bx < preset_lo.load(std::memory_order_relaxed) || bx > preset_hi.load(std::memory_order_relaxed)) return 0;
        const float t = fx + preset_dy.load(std::memory_order_relaxed);
        if (t < 0.f || t >= 320.f) { *tx = *ty = -1; return 1; }
        *tx = static_cast<int>(t); *ty = static_cast<int>(fy);
        return 1;
    }
    const float lo = list_lo[2].load(std::memory_order_relaxed), hi = list_hi[0].load(std::memory_order_relaxed);
    bool on_row = false;
    for (int r = 0; r < 3 && !on_row; r++)
        if (bx >= list_lo[r].load(std::memory_order_relaxed) && bx <= list_hi[r].load(std::memory_order_relaxed)) { bx -= list_dx[r].load(std::memory_order_relaxed); on_row = true; }
    if (!on_row && bx > lo && bx < hi) { *tx = *ty = -1; return 1; }   // between the rows (spaced apart): nothing there
    *tx = static_cast<int>(fx); *ty = static_cast<int>(240.f - bx);
    return 1;
}
// the game's 2D on the top screen squeezed along the screen by this (pica_sw.c pica_top_ui)
extern "C" float ff_ui_squeeze(void) { const float k = camera_k.load(std::memory_order_relaxed); return k > 1.f ? 1.f / k : 1.f; }
// In play, the HUD's side panels (the life bar on the left, the score on the right: pica_sw.c, its tilted 2D) moved from
// the 3DS screen's edges out to the view's (2026-12-03, the user: "in ultrawide the life bar and score meter need to go
// to the outer edges of the hud"); HUD within 16:9: to a 16:9 view's. In NDC across, how far.
extern "C" float ff_hud_edge(void) {
    const float k = camera_k.load(std::memory_order_relaxed);
    if (k <= 1.f || !ff_hud_up()) return 0.f;
    float edge = 1.f;
    if (P::hud_within_16_9.load(std::memory_order_relaxed) && kNative * k > 16.f / 9.f) edge = (16.f / 9.f) / (kNative * k);
    return std::max(0.f, edge - 1.f / k);
}
// The HUD's pieces in play: the life bar, the score (pica_sw.c, the game's tilted 2D) and the area map (ff_anark_layout)
// in the places the HUD page gives them (2026-12-10, the user: "permit those 3 hud elements to be moveable like we did for
// a link between screens. so they can be top left, top right, or bottom left of the screen"), pieces in one place stacked
// from its edge in that order; the top ones against the view's top with the cockpit frame off ("with the suit mech hub off
// you should move the life and score to the top of the screen"), under the frame's band with it. In NDC of the view:
// across + toward the left (the top screen is turned), down + toward the top; Map within 16:9: from a 16:9 view's sides.
std::atomic<float> piece_native[2][4];   // the life bar's and the score's last frame as the game draws them (pica_sw.c, before the squeeze)
std::atomic<bool> piece_seen[2];
extern "C" void ff_hud_piece_native(int piece, const float b[4]) {
    if (piece < 0 || piece > 1) return;
    for (int i = 0; i < 4; i++) piece_native[piece][i].store(b[i], std::memory_order_relaxed);
    piece_seen[piece].store(true, std::memory_order_relaxed);
}
// pica_sw.c: the life bar (0) or the score (1) drawn this frame (before the HUD page may leave it out): when last
extern "C" void ff_hud_piece_drawn(int piece) {
    if (piece >= 0 && piece <= 1) piece_at[piece].store(NowS(), std::memory_order_relaxed);
}
float MapScale() { return 240.f * .34f * std::clamp(P::minimap_size.load(std::memory_order_relaxed) / 1.15f, .6f, 1.5f) / 176.f; }
float AmmoScale() { return 240.f * .34f / 176.f; }   // the AUX ammo strip: as dense as the map at its default size
// The map's visible part (2026-12-11, the user: "the map box is too big. it should fit snuggly ... you gave it a giant
// box"): the radar's crop (touch screen buffer 36..212 up, 88..268 in) held the whole picture, mostly clear around the
// rooms. The picture's texels that show (pica_map_box: read back from the GPU now and then, red plus blue as its alpha)
// mapped through the radar quad's texture coordinates, within the crop, eased over about 0.1 s (a new room's picture, the
// whole area's map) so it does not jump. The layout puts that part in the place's corner, its backing and crop around it;
// PieceSize stacks by it. Without a read-back (OpenGL) the whole crop. Written by the GX thread.
std::atomic<float> map_art[4]{36.f, 88.f, 212.f, 268.f};
void MapArt(float a[4]) { for (int i = 0; i < 4; i++) a[i] = map_art[i].load(std::memory_order_relaxed); }
void MapArtUpdate(const RfAnarkQuad& q) {
    float uv[4], want[4] = {36.f, 88.f, 212.f, 268.f};
    const int got = pica_map_box(uv);
    if (got == 2) return;   // (nothing shows: kept as it was)
    if (got == 1) {
        // the quad as P0 + s e1 + t e2 (e1 to its corner 3, e2 to its corner 1), u and v linear in s and t (as ArtBox)
        const float us = q.u[3] - q.u[0], ut = q.u[1] - q.u[0], vs = q.v[3] - q.v[0], vt = q.v[1] - q.v[0], det = us * vt - ut * vs;
        if (std::fabs(det) < 1e-9f) return;
        float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int c = 0; c < 4; c++) {
            const float du = (c & 1 ? uv[2] : uv[0]) - q.u[0], dv = (c & 2 ? uv[3] : uv[1]) - q.v[0];
            const float s = std::clamp((du * vt - dv * ut) / det, 0.f, 1.f), t = std::clamp((dv * us - du * vs) / det, 0.f, 1.f);
            const float x = q.bx[0] + s * (q.bx[3] - q.bx[0]) + t * (q.bx[1] - q.bx[0]), y = q.by[0] + s * (q.by[3] - q.by[0]) + t * (q.by[1] - q.by[0]);
            b[0] = std::min(b[0], x); b[1] = std::min(b[1], y); b[2] = std::max(b[2], x); b[3] = std::max(b[3], y);
        }
        b[0] = std::max(b[0], 36.f); b[1] = std::max(b[1], 88.f); b[2] = std::min(b[2], 212.f); b[3] = std::min(b[3], 268.f);
        if (!(b[2] - b[0] >= 8.f) || !(b[3] - b[1] >= 8.f)) return;
        std::memcpy(want, b, sizeof want);
    }
    static double last;
    const double now = NowS();
    const float dt = static_cast<float>(std::clamp(now - last, 0.0, 0.1)), e = 1.f - std::exp(-dt / .05f);
    last = now;
    for (int i = 0; i < 4; i++) { const float v = map_art[i].load(std::memory_order_relaxed); map_art[i].store(v + (want[i] - v) * e, std::memory_order_relaxed); }
    static const bool log = std::getenv("PWR_FF_MAP_BOX") != nullptr;
    static double told;
    if (log && now - told >= 2.0) {
        told = now;
        std::fprintf(stderr, "mapbox: in the touch screen's buffer %.1f..%.1f up, %.1f..%.1f in (radar quad %.1f,%.1f %.1f,%.1f %.1f,%.1f %.1f,%.1f uv %.3f,%.3f %.3f,%.3f %.3f,%.3f %.3f,%.3f)\n",
                     want[0], want[2], want[1], want[3], q.bx[0], q.by[0], q.bx[1], q.by[1], q.bx[2], q.by[2], q.bx[3], q.by[3],
                     q.u[0], q.v[0], q.u[1], q.v[1], q.u[2], q.v[2], q.u[3], q.v[3]);
    }
}
// a piece's size in the view (across, down; 0 when not there)
void PieceSize(int piece, float& across, float& down) {
    across = down = 0.f;
    const float k = camera_k.load(std::memory_order_relaxed), squeeze = k > 1.f ? 1.f / k : 1.f;
    if (piece < 2) {
        if (!piece_seen[piece].load(std::memory_order_relaxed)) return;
        across = (piece_native[piece][1].load(std::memory_order_relaxed) - piece_native[piece][0].load(std::memory_order_relaxed)) * squeeze;
        down = piece_native[piece][3].load(std::memory_order_relaxed) - piece_native[piece][2].load(std::memory_order_relaxed);
        return;
    }
    if (piece == 3) {
        if (!ammo_seen.load(std::memory_order_relaxed)) return;
        float b[4]; for (int c = 0; c < 4; c++) b[c] = ammo_native[c].load(std::memory_order_relaxed);
        const float sx = AmmoScale(), sy = sx / std::max(k, 1e-3f);
        across = (b[3] - b[1]) * sy / 200.f; down = (b[2] - b[0]) * sx / 120.f;
        return;
    }
    if (!P::show_minimap.load(std::memory_order_relaxed)) return;
    const float sx = MapScale(), sy = sx / std::max(k, 1e-3f);
    float a[4]; MapArt(a);   // (its visible part)
    across = (a[3] - a[1]) * sy / 200.f; down = (a[2] - a[0]) * sx / 120.f;
}
// where a piece goes: its rectangle (across a0..a1, down d0..d1)
bool HudPieceRect(int piece, float r[4]) {
    if (piece < 0 || piece > 3) return false;
    int place[4];
    for (int i = 0; i < 4; i++) { place[i] = P::hud_place[i].load(std::memory_order_relaxed); if (place[i] < 0 || place[i] > 4) place[i] = i == 3 ? 4 : i; }
    if (place[piece] == kHudHidden) return false;   // (not shown)
    const float k = camera_k.load(std::memory_order_relaxed);
    float edge = 1.f;
    if (P::hud_within_16_9.load(std::memory_order_relaxed) && kNative * k > 16.f / 9.f) edge = (16.f / 9.f) / (kNative * k);
    const float side = .04f, gap = .03f;
    const float top = P::show_cockpit.load(std::memory_order_relaxed) ? .80f : .95f, bottom = -.95f;
    const int at = place[piece];
    float cursor = at == 2 || at == 4 ? bottom : top;
    for (int i = 0; i < 4; i++) {
        if (place[i] != at) continue;
        float w, h; PieceSize(i, w, h);
        if (w <= 0.f || h <= 0.f) { if (i == piece) return false; continue; }
        if (at == 1 || at == 4) { r[0] = -edge + side; r[1] = r[0] + w; } else { r[1] = edge - side; r[0] = r[1] - w; }
        if (at == 2 || at == 4) { r[2] = cursor; r[3] = cursor + h; cursor = r[3] + gap; } else { r[3] = cursor; r[2] = cursor - h; cursor = r[2] - gap; }
        if (i == piece) return true;
    }
    return false;
}
// pica_sw.c: play's view (its 2D gone through at the 3DS's 5:3 too: a state loaded before the game first set up its
// cameras left the view at 5:3, and the cockpit and the HUD's pieces stayed as the game draws them, 2026-12-11)
static std::atomic<int> shown_now{0};   // (Shown, each frame)
// ff_patches.cpp: the tangents of half the world's view, across and up, as drawn (the mouse's reach while locked on)
extern "C" void ff_view_tan(float* across, float* up) { *across = view_tan[0].load(std::memory_order_relaxed); *up = view_tan[1].load(std::memory_order_relaxed); }
// video.c: the mouse is play's (it aims): the HUD shows, and not the whole touch screen brought up over it (T), which it
// points at
extern "C" int ff_mouse_play(void) {
    return shown_now.load(std::memory_order_relaxed) == static_cast<int>(Shown::Hud) && !hud_touch.load(std::memory_order_relaxed) &&
           !play_notice.load(std::memory_order_relaxed) ? 1 : 0;
}
// video.c: a notice of the game's over play waits for its button (a click: A)
extern "C" int ff_play_notice(void) { return play_notice.load(std::memory_order_relaxed) ? 1 : 0; }
// pica.c: Blast Ball's match screen is the HUD now: drawn where the game begins the top screen's 2D, as the map (under its
// notices, the life bar, the reticle)
extern "C" int ff_bb_match_up(void) { return NowS() < bb_match_until.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" int ff_play_view(void) { return rf_single() && play_view.load(std::memory_order_relaxed) ? 1 : 0; }
// pica_sw.c: the life bar (0) or the score (1) put among the hidden pieces (2026-12-11, the user: "give the ability to
// remove hud objects. right now we can move them around, but not remove them completely"): its draws left out in play
extern "C" int ff_hud_piece_hidden(int piece) {
    return piece >= 0 && piece <= 1 && rf_single() && play_view.load(std::memory_order_relaxed) &&
           P::hud_place[piece].load(std::memory_order_relaxed) == kHudHidden;
}
// pica_sw.c: how far the life bar's (0) or the score's (1) draws move (across after the squeeze, down), in play
extern "C" int ff_hud_piece_shift(int piece, float* dy, float* dx) {
    if (piece < 0 || piece > 1 || !rf_single() || !play_view.load(std::memory_order_relaxed) || !piece_seen[piece].load(std::memory_order_relaxed)) return 0;
    float r[4];
    if (!HudPieceRect(piece, r)) return 0;
    const float k = camera_k.load(std::memory_order_relaxed), squeeze = k > 1.f ? 1.f / k : 1.f;
    const int at = P::hud_place[piece].load(std::memory_order_relaxed);
    const float a0 = piece_native[piece][0].load(std::memory_order_relaxed) * squeeze, a1 = piece_native[piece][1].load(std::memory_order_relaxed) * squeeze;
    const float d0 = piece_native[piece][2].load(std::memory_order_relaxed), d1 = piece_native[piece][3].load(std::memory_order_relaxed);
    *dy = at == 1 || at == 4 ? r[0] - a0 : r[1] - a1;
    *dx = at == 2 || at == 4 ? r[2] - d0 : r[3] - d1;
    return 1;
}

// main.c, once the game's code is loaded
extern "C" void ff_patches_module_loaded(void);   // ff_patches.cpp
extern "C" void ff_patches_frame(void);
// The main menu's input without its Manual (rf.h): down does nothing from Customize or Controls (the tiles above it), a
// touch on its place does nothing, and should the Manual be chosen anyway (the game's own memory of the last tile), up
// takes the cursor back off it (pressed for 3 updates, let go for 6, so the game sees a new press)
// The port's Online (Blast Ball's second menu, the campaign's choice of play) opens Local Play, whose tile is not shown:
// the game's cursor steered onto it by presses of the port's own (one 50 ms press each 120 ms), then A pressed there (4
// polls, let go 4). A touch on Local Play's tile only chose it (2026-12-15: a quick A or a click stayed on the menu), as a
// touch on a tile not chosen does. While it goes the player's moves and A are not the game's, nor A after it until let go
// (else it would press the next screen's first button).
struct GoLocal { int phase = -1; double since = 0., pulse = 0., pressed = 0.; bool swallow = false; };
// (shown: the menu still there; gone, a press of A begun is finished and the steering given up)
static bool GoLocalStep(GoLocal& g, uint32_t* buttons, int at, int target, const char* what, bool shown = true) {
    constexpr uint32_t kA = 1u, kRight = 1u << 4, kLeft = 1u << 5;
    constexpr uint32_t moves = kRight | kLeft | 1u << 6 | 1u << 7 | 1u << 28 | 1u << 29 | 1u << 30 | 1u << 31;
    const double t = NowS();
    if (g.swallow) { if (*buttons & kA) *buttons &= ~kA; else g.swallow = false; }
    if (g.phase < 0) return false;
    if (!shown) { g.phase = -1; g.swallow = true; return false; }   // (the menu gone: its A taken, or left)
    *buttons &= ~(moves | kA);
    going_until.store(std::max(going_until.load(std::memory_order_relaxed), t + .4), std::memory_order_relaxed);
    if (g.phase == 0) {
        if (t - g.since > 1.5) { g.phase = -1; std::fprintf(stderr, "menu: %s: Local Play not reached, left as it is\n", what); return true; }
        if (at != target) {
            if (t - g.pulse > .12) g.pulse = t;
            if (t - g.pulse < .05) *buttons |= at > target ? kLeft : kRight;
            return true;
        }
        g.phase = 1; g.pressed = t;
    }
    if (t - g.pressed < .07) *buttons |= kA;   // (A held 70 ms, then let go)
    else if (t - g.pressed > .5) { g.phase = -1; g.swallow = true; }
    return true;
}
// (a click on the port's Online not yet taken: taken once, within 1.5 s, by the menu showing then; the game's next look at
// its buttons can come half a second after a click when its frames are slow)
static bool OnlineClicked() {
    double c = online_click.load(std::memory_order_relaxed);
    return c > 0. && NowS() - c < 1.5 && online_click.compare_exchange_strong(c, 0., std::memory_order_relaxed);
}
static void GoLocalStart(GoLocal& g, uint32_t* buttons, const char* what) {
    g.phase = 0; g.since = NowS(); g.pulse = 0.; g.swallow = true;
    going_until.store(g.since + .6, std::memory_order_relaxed);
    *buttons &= ~1u;
    std::fprintf(stderr, "menu: %s Online chosen: Local Play (the port's online play)\n", what);
}
extern "C" void ff_menu_input(uint32_t* buttons, int* cy, int* touch, int* tx_io, int* ty_io) {
    const int tx = *tx_io, ty = *ty_io;
    {   // The loadout's MODs (X), Messages (L) and READY (R) (2026-12-10; rf.h RF_ANARK_KEY_LOADOUT_*): the game has no button
        // for its MOD, chat and READY buttons (touch only; Start pauses) and leaves X, L and R unused there; a press taps
        // the button's place (held 4 polls, then let go 4, so the game sees a whole tap). Not over a touch already down.
        static int tap = -1, frames = 0; static uint32_t prev = 0;
        const bool on = NowS() < loadout_until.load(std::memory_order_relaxed);
        const uint32_t pressed = *buttons & ~prev;
        prev = *buttons;
        if (!on) tap = -1;
        else {
            if (tap < 0 && !*touch && (pressed & ((1u << 10) | (1u << 9) | (1u << 8)))) {
                tap = (pressed & (1u << 10)) ? 1 : (pressed & (1u << 9)) ? 0 : 2; frames = 0;
                static const char* const kNames[3] = {"Messages (L)", "MODs (X)", "READY (R)"};
                if (loadout_tap[tap][0].load(std::memory_order_relaxed) < 0) tap = -1;
                else std::fprintf(stderr, "menu: the loadout: %s pressed, a tap on its button\n", kNames[tap]);
            }
            *buttons &= ~((1u << 10) | (1u << 9) | (1u << 8));
            // (and Y, the game's toolkit view, removed (2026-12-10, the user: "remove the Toolkit functionality"); left
            // to close the view should it be up, from a state saved with it)
            if (!loadout_toolkit.load(std::memory_order_relaxed)) *buttons &= ~(1u << 11);
        }
        if (tap >= 0) {
            if (frames < 4) { *touch = 1; *tx_io = loadout_tap[tap][0].load(std::memory_order_relaxed); *ty_io = loadout_tap[tap][1].load(std::memory_order_relaxed); }
            if (++frames >= 8) tap = -1;
        }
    }
    {   // The HUD's map and log (ff_hud_map_toggle, ff_hud_log_toggle): a tap on its button, as the loadout's
        static int tap = -1, frames = 0;
        const int req = hud_request.exchange(0, std::memory_order_relaxed);
        if (req && tap < 0 && !*touch && ff_hud_buttons_up()) {
            const int lit = hud_lit.load(std::memory_order_relaxed), last = hud_last_map.load(std::memory_order_relaxed);
            tap = req == 1 ? (lit == 1 ? 2 : lit == 2 ? 1 : last) : (lit == 0 ? last : 0);
            frames = 0;
            if (hud_tap[tap][0].load(std::memory_order_relaxed) <= 0) tap = -1;
            else { static const char* const nm[3] = {"the log", "the map near the player", "the whole map"}; std::fprintf(stderr, "hud: %s pressed: %s\n", req == 1 ? "the map's button (R3)" : "the log's button (L3)", nm[tap]); }
        }
        if (tap >= 0) {
            if (frames < 4) { *touch = 1; *tx_io = hud_tap[tap][0].load(std::memory_order_relaxed); *ty_io = hud_tap[tap][1].load(std::memory_order_relaxed); }
            if (++frames >= 8) tap = -1;
        }
    }
    {   // Blast Ball's three buttons in a row (ff_anark_layout): right of BLAST BALL is Customize, under it on the game's touch
        // screen, then Practice; left back along them (from Customize up). Decided as the direction is pressed and kept
        // until it comes up, so one press is one step
        constexpr uint32_t kRight = 1u << 4, kLeft = 1u << 5, kUpBit = 1u << 6, kDownBit = 1u << 7, kCRight = 1u << 28, kCLeft = 1u << 29, kCUpBit = 1u << 30, kCDownBit = 1u << 31;
        static uint32_t was = 0, turned = 0;   // (turned: what the direction held is for the game)
        static int want = -1;                    // (the second menu: where the cursor is steered)
        static double pulse_at = 0.;             // (the second menu: when the last steering press began)
        static GoLocal go;                       // (Online chosen: on to Local Play)
        const uint32_t now = *buttons & (kRight | kLeft | kCRight | kCLeft);
        const uint32_t moves = kRight | kLeft | kCRight | kCLeft | kUpBit | kDownBit | kCUpBit | kCDownBit;
        const int at = blast_at.load(std::memory_order_relaxed);
        if (NowS() >= blast_until.load(std::memory_order_relaxed) || !menu_on_top.load(std::memory_order_relaxed)) { turned = 0; want = -1; GoLocalStep(go, buttons, at, 11, "Blast Ball's Online", false); }
        else if (at >= 10) {
            // The second menu as two buttons, Solo Play and Online (ff_anark_layout; 10..13: Solo Play, Local Play,
            // Download Play, Online): left and right go between them, the game's cursor steered past the two it no longer
            // shows by presses of the port's own (one 50 ms press each 120 ms) until it is on the one wanted; up and down
            // do nothing. A on Online (or a click on it) opens Local Play (GoLocalStep)
            const double t = NowS();
            const bool fresh_a = (*buttons & 1u) && !go.swallow;
            if (go.phase < 0 && t - go.since > 1. && ((at == 13 && fresh_a) || OnlineClicked())) { want = -1; GoLocalStart(go, buttons, "Blast Ball's"); }
            if (!GoLocalStep(go, buttons, at, 11, "Blast Ball's Online")) {
                if (now & ~was) want = (now & (kRight | kCRight)) ? 13 : 10;
                if ((at == 11 || at == 12) && want < 0) want = 13;   // (on a hidden one somehow: to Online)
                *buttons &= ~moves;
                if (want >= 0 && at != want) {
                    if (t - pulse_at > .12) pulse_at = t;
                    if (t - pulse_at < .05) *buttons |= want == 13 ? kRight : kLeft;
                } else want = -1;
            }
        } else {
            if (now & ~was) turned = (now & (kRight | kCRight)) && at == 0 ? kDownBit : (now & (kLeft | kCLeft)) && at == 1 ? kUpBit : 0u;
            if (!now) turned = 0;
            if (turned) { *buttons &= ~moves; *buttons |= turned; }
        }
        was = now;
    }
    {   // The campaign's choice of play as two tiles, Solo Play and Online (ff_anark_layout): left and right go between them,
        // the game's cursor steered past Local Play's (no longer shown) by presses of the port's own, as on Blast Ball's
        // second menu; A on Online (or a click on it) opens Local Play (GoLocalStep)
        constexpr uint32_t kRight = 1u << 4, kLeft = 1u << 5, kCRight = 1u << 28, kCLeft = 1u << 29;
        constexpr uint32_t moves = kRight | kLeft | kCRight | kCLeft | 1u << 6 | 1u << 7 | 1u << 30 | 1u << 31;
        static uint32_t was = 0;
        static int want = -1;
        static double pulse_at = 0.;
        static GoLocal go;
        const uint32_t now = *buttons & (kRight | kLeft | kCRight | kCLeft);
        const int at = camp_at.load(std::memory_order_relaxed);
        if (NowS() >= camp_until.load(std::memory_order_relaxed) || at < 0 || !menu_on_top.load(std::memory_order_relaxed)) { want = -1; GoLocalStep(go, buttons, at, 1, "the campaign's Online", false); }
        else {
            const double t = NowS();
            const bool fresh_a = (*buttons & 1u) && !go.swallow;
            if (go.phase < 0 && t - go.since > 1. && ((at == 2 && fresh_a) || OnlineClicked())) { want = -1; GoLocalStart(go, buttons, "the campaign's (co-op)"); }
            if (!GoLocalStep(go, buttons, at, 1, "the campaign's Online")) {
                if (now & ~was) want = (now & (kRight | kCRight)) ? 2 : 0;
                if (at == 1 && want < 0) want = 2;   // (on Local Play's, which is not shown: to Online)
                *buttons &= ~moves;
                if (want >= 0 && at != want) {
                    if (t - pulse_at > .12) pulse_at = t;
                    if (t - pulse_at < .05) *buttons |= want == 2 ? kRight : kLeft;
                } else want = -1;
            }
        }
        was = now;
    }
    uint32_t chosen = 0; int r[4];
    static int pulse;
    if (NowS() < paint_until.load(std::memory_order_relaxed)) {
        // Paint Jobs without its amiibo button (ff_anark_layout; the port has no amiibo, its scan would wait for one): Y
        // (the button's shortcut) and a touch on its place (the title is drawn there now) do nothing
        static bool told;
        if ((*buttons & (1u << 11)) && !told) { told = true; std::fprintf(stderr, "menu: Paint Jobs: Y (amiibo) left out\n"); }
        *buttons &= ~(1u << 11);
        if (*touch && tx >= amiibo_rect[0].load(std::memory_order_relaxed) && tx <= amiibo_rect[2].load(std::memory_order_relaxed) &&
            ty >= amiibo_rect[1].load(std::memory_order_relaxed) && ty <= amiibo_rect[3].load(std::memory_order_relaxed)) *touch = 0;
    }
    if (!ff_main_menu(&chosen, r)) { pulse = 0; return; }
    constexpr uint32_t kDown = 1u << 7, kUp = 1u << 6, kCDown = 1u << 31, kCUp = 1u << 30;   // (HID: D-pad, circle pad)
    if (chosen == FF_KEY_CONTROLS_TITLE) chosen = FF_KEY_CONTROLS;
    if (chosen == FF_KEY_MANUAL_TITLE) chosen = FF_KEY_MANUAL;
    if (chosen == FF_KEY_CUSTOMIZE || chosen == FF_KEY_CONTROLS) {
        *buttons &= ~(kDown | kCDown);
        if (*cy < 0) *cy = 0;
    }
    if (chosen == FF_KEY_MANUAL) {
        *buttons &= ~(kDown | kCDown); if (*cy < 0) *cy = 0;
        if (pulse == 0) { pulse = 9; std::fprintf(stderr, "menu: the Manual was chosen: the cursor goes back up\n"); }
    }
    if (pulse > 0) { if (pulse > 6) *buttons |= kUp; else *buttons &= ~(kUp | kCUp); pulse--; }
    if (*touch && tx >= r[0] && tx <= r[2] && ty >= r[1] && ty <= r[3]) *touch = 0;
}
extern "C" int ff_in_mission(void) { return in_mission.load(std::memory_order_relaxed) ? 1 : 0; }
// state.c: in a mission or not and what the touch screen shows, kept in a state (2026-12-13, the user's state made on the
// pause menu: "load the state and unpause the game ... there's another screen that appears sideways"): a state loaded was
// not in a mission until its HUD showed, so closing the pause menu left the HUD's pieces drawn as a menu for the HUD's
// 0.4 s hold, the radar's picture (the screen's copy) among them, and until then the cockpit, the field of view and the
// pause menu's cards were not play's. Bit 0: known; 1 in_mission; 2 menu_from_hud; 4 and 5 Shown.
// A state without it (an older one): in a mission once its touch screen shows a pause menu (pause_tells, ff_compose).
static std::atomic<int> load_shown{-1};       // a state's Shown, for ff_compose to take
static std::atomic<bool> pause_tells{false};
static bool PauseKey(uint32_t key) { return key == 0xD193CD89u || key == 0x2C84E624u; }   // "Resume mission", the training's
extern "C" uint32_t ff_play_state(void) {
    return 1u | (in_mission.load(std::memory_order_relaxed) ? 2u : 0u) | (menu_from_hud.load(std::memory_order_relaxed) ? 4u : 0u) |
           (static_cast<uint32_t>(shown_now.load(std::memory_order_relaxed)) & 3u) << 4;
}
// a state loaded: the above; the view at the shape the state's cameras were set up for (2026-12-11: the user's state loaded 6 s after the start, before the game had set up any camera, left the view at
// the 3DS's 5:3): the state's (view_k), else (a state from before) the one the cameras were last set up for in this
// session, else the window's
extern "C" float ff_view_k(void) { return camera_k.load(std::memory_order_relaxed); }
extern "C" void ff_state_loaded(float view_k, uint32_t play) {
    const bool told = (play & 1u) != 0;
    in_mission.store(told && (play & 2u), std::memory_order_relaxed);
    if (told) {
        menu_from_hud.store((play & 4u) != 0, std::memory_order_relaxed);
        load_shown.store(static_cast<int>(play >> 4 & 3u), std::memory_order_relaxed);
        std::fprintf(stderr, "state: %s, the touch screen showing %s (as the state was made)\n", play & 2u ? "in a mission" : "not in a mission",
                     kShownName[play >> 4 & 3u]);
    }
    pause_tells.store(!told, std::memory_order_relaxed);
    // (PWR_FF_STATE_VIEW=<k>, a test: as if the state had been made in a view 5:3 times k wide)
    static const char* const test_k = std::getenv("PWR_FF_STATE_VIEW");
    if (test_k) view_k = static_cast<float>(std::atof(test_k));
    const float most = (32.f / 9.f) / kNative + .01f;
    const bool known = view_k >= 1.f && view_k <= most;
    const float k = known ? view_k : camera_set.load(std::memory_order_relaxed) ? camera_k.load(std::memory_order_relaxed)
                                                                               : wide_k.load(std::memory_order_relaxed);
    camera_k.store(k, std::memory_order_relaxed);
    std::fprintf(stderr, "state: the view at %.3f:1 (%s)\n", kNative * k,
                 known ? "as the state was made" : camera_set.load(std::memory_order_relaxed) ? "an older state: as this session set up its cameras" : "an older state: the window's");
}
extern "C" void ff_module_loaded(void) {
    ff_patches_module_loaded();
    if (!rt_add_call_hook(kSetPerspective, PerspectiveHook)) std::fprintf(stderr, "screen: no room for the camera hook\n");
    if (!rt_add_call_hook(kAtan, FovFromWidthHook)) std::fprintf(stderr, "screen: no room for the field of view hook\n");
    if (!rt_add_call_hook(kPerspective, PerspectiveFovHook)) std::fprintf(stderr, "screen: no room for the Display page's field of view\n");
    if (!rt_add_call_hook(kCullPlanes, CullPlanesHook)) std::fprintf(stderr, "screen: no room for the culling's margin\n");
}

extern "C" void ff_touch_toggle(void) {
    s.touch = !s.touch;
    std::fprintf(stderr, "screen: the touch screen %s\n", s.touch ? "shown (T / right stick)" : "hidden again");
}

extern "C" int ff_panel_visible(void) { return s.panel_on ? 1 : 0; }

extern "C" void ff_single_layout(float ww, float wh, float top[4], float panel[4]) {
    top[0] = s.top_f.x * ww; top[1] = s.top_f.y * wh; top[2] = s.top_f.w * ww; top[3] = s.top_f.h * wh;
    panel[0] = s.panel_f.x * ww; panel[1] = s.panel_f.y * wh; panel[2] = s.panel_f.w * ww; panel[3] = s.panel_f.h * wh;
}

// PWR_MEMDUMP=<dir>:<s>[,<s>...] (a test, for reverse-engineering the game's interface objects): at those run times,
// every memory region of the game into <dir>/<n>_<base>.bin (through a buffer: the regions are committed lazily), and
// <dir>/<n>_regions.txt. Read with work/re/memsnap.py.
extern "C" {
#include "kernel.h"
}
static void MemDump(double now) {
    static int state = -1; static double t0, at[8]; static int nat, next; static char dir[512];
    if (state < 0) {
        state = 0;
        const char* e = std::getenv("PWR_MEMDUMP");
        const char* c = e ? std::strrchr(e, ':') : nullptr;
        if (e && c && c > e) {
            std::snprintf(dir, sizeof dir, "%.*s", static_cast<int>(c - e), e);
            for (const char* p = c + 1; *p && nat < 8;) { at[nat++] = std::atof(p); while (*p && *p != ',') p++; if (*p) p++; }
            state = 1; t0 = now;
        }
    }
    if (state != 1 || next >= nat || now - t0 < at[next]) return;
    uint32_t base[256], size[256], st[256];
    const int n = k_region_list(base, size, st, 256);
    char fn[640];
    std::snprintf(fn, sizeof fn, "%s/%d_regions.txt", dir, next);
    FILE* list = std::fopen(fn, "w");
    static std::vector<uint8_t> buf;
    for (int i = 0; i < n; i++) {
        if (!st[i] || size[i] > (96u << 20)) continue;
        if (list) std::fprintf(list, "%08x %08x %x\n", base[i], size[i], st[i]);
        buf.resize(size[i]);
        std::memcpy(buf.data(), g_mem + base[i], size[i]);
        std::snprintf(fn, sizeof fn, "%s/%d_%08x.bin", dir, next, base[i]);
        if (FILE* f = std::fopen(fn, "wb")) { std::fwrite(buf.data(), 1, buf.size(), f); std::fclose(f); }
    }
    if (list) std::fclose(list);
    std::fprintf(stderr, "memdump: snapshot %d at %.1f s (%d regions) in %s\n", next, now - t0, n, dir);
    next++;
}

// A notice of the game's over play, waiting for its button (2026-12-14, the user's save in Blast Ball's training at its
// rules, "The first team to three or the team with the most points ...", with OK: "I can't move past this screen"): a
// message's movie on the top screen (RF_ANARK_TOP_MESSAGE) holding a text inside a button that also holds a glow (its
// highlight). Play's controls had it: a PlayStation pad's Cross, Space, a click were play's, not OK. Meanwhile the menus'
// controls (A or Cross, Space, Enter choose), the mouse let go, a click OK (video.c ff_mouse_event).
// With it, Blast Ball's own score on the top screen (2026-12-14, the user's save, its match begun: the port's copy of the
// touch screen's under it): its two hexagons, gold and indigo (128 x 128 pictures), in sight; in the training before the
// match they wait above the screen's top (256..291 up)
static bool PlayNotice() {
    thread_local std::vector<RfAnarkQuad> q(4096);
    const int n = ff_anark_top_quads(q.data(), static_cast<int>(q.size()));
    bool notice = false, gold = false, indigo = false;
    for (int i = 0; i < n; i++) {
        const RfAnarkQuad& a = q[static_cast<std::size_t>(i)];
        if (a.kind == 2 && !a.additive && a.dim == 0x00800080u && a.rgba[3] > .05f) {
            float lo = 1e9f, hi = -1e9f;
            for (int c = 0; c < 4; c++) { lo = std::min(lo, a.bx[c]); hi = std::max(hi, a.bx[c]); }
            if ((lo + hi) * .5f < 240.f && hi > 0.f) {
                gold |= a.rgba[0] > .8f && a.rgba[1] > .7f && a.rgba[2] < .3f;
                indigo |= a.rgba[0] < .3f && a.rgba[1] < .3f && a.rgba[2] > .6f;
            }
        }
        if (notice || !(a.layer & RF_ANARK_TOP_MESSAGE) || a.kind != 4 || !a.button || a.rgba[3] <= .05f) continue;
        for (int j = 0; j < n; j++)
            if (q[j].button == a.button && q[j].kind == 2 && q[j].additive && q[j].rgba[3] > .05f) { notice = true; break; }
    }
    const double now = NowS();
    if (gold && indigo) bb_top_score_at.store(now, std::memory_order_relaxed);
    bb_top_score.store(now - bb_top_score_at.load(std::memory_order_relaxed) < 1.0, std::memory_order_relaxed);
    return notice;
}
extern "C" void ff_compose(const uint8_t* bottom, double now, float ww, float wh, RfFrame* out) {
    MemDump(now);
    {   // PWR_FF_TOP_PLAY_LOG=1 (a test): the top screen's quads once a second whatever shows (TopLayout's PWR_FF_TOP_LOG: over menus)
        static const bool on = std::getenv("PWR_FF_TOP_PLAY_LOG") != nullptr; static double last;
        if (on && now - last >= 1.0) {
            last = now;
            thread_local std::vector<RfAnarkQuad> q(4096);
            const int n = ff_anark_top_quads(q.data(), static_cast<int>(q.size()));
            std::fprintf(stderr, "topplay: %d quads\n", n);
            for (int i = 0; i < n; i++) {
                if (i && q[i].inst == q[i - 1].inst) continue;
                float b[4] = {1e9f, 1e9f, -1e9f, -1e9f}; int g = 0;
                for (int j = i; j < n && q[j].inst == q[i].inst; j++, g++)
                    for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], q[j].bx[c]); b[1] = std::min(b[1], q[j].by[c]); b[2] = std::max(b[2], q[j].bx[c]); b[3] = std::max(b[3], q[j].by[c]); }
                std::fprintf(stderr, "topplay: %4d L%03x kind %d inst %08x button %08x key %08x quads %3d box %6.1f %6.1f %6.1f %6.1f tex %08x dim %08x %s rgba %.3f %.3f %.3f %.3f\n",
                             i, q[i].layer, q[i].kind, q[i].inst, q[i].button, q[i].key, g, b[0], b[1], b[2], b[3], q[i].tex << 3, q[i].dim,
                             q[i].additive ? "add" : "alpha", q[i].rgba[0], q[i].rgba[1], q[i].rgba[2], q[i].rgba[3]);
            }
        }
    }
    ff_patches_frame();
    wide_k.store(ViewAspect(ww, wh) / kNative, std::memory_order_relaxed);
    {   // In play the view takes the window's shape at once (the world's projection follows it each frame, above): a state
        // loaded in a 16:9 window that then went ultrawide stayed 16:9 (2026-12-11), as did a window changed mid-mission
        const float wk = wide_k.load(std::memory_order_relaxed), ck = camera_k.load(std::memory_order_relaxed);
        if (play_view.load(std::memory_order_relaxed) && std::fabs(wk - ck) > 1e-3f) {
            camera_k.store(wk, std::memory_order_relaxed);
            std::fprintf(stderr, "screen: in play the view follows the window: %.3f:1\n", kNative * wk);
        }
    }
    const float dt = s.last < 0.0 ? 0.f : static_cast<float>(std::clamp(now - s.last, 0.0, 0.1));
    s.last = now;
    static int colors = -1, ab = -1;
    if (colors < 0) { colors = std::getenv("PWR_FF_STATE_COLORS") != nullptr; ab = std::getenv("PWR_FF_STATE_AB") != nullptr; }
    static bool end_placed = false;   // (the box of a mission's MODs moved, EndUpdate)
    if (bottom || !colors) {
        // what the touch screen shows: from the game's state (anark_draw.cpp). PWR_FF_STATE_COLORS=1: from its colors, as
        // before; PWR_FF_STATE_AB=1 (a test): both, logged at each change of either.
        uint32_t keys[4] = {};
        const int st = colors ? -1 : ff_anark_touch_state(keys);
        const Shown by_state = st == 3 ? Shown::Title : st == 2 ? Shown::Menu : st == 1 ? Shown::Hud : Shown::Blank;
        end_placed = rf_single() && EndUpdate(st == 0 || (st == 2 && ff_anark_mods_won())) != 0;
        const Shown by_colors = (colors || ab) && bottom ? Classify(bottom) : Shown::Blank;
        Shown read = colors ? by_colors : by_state;
        if (read == Shown::Menu && ff_hud_log_open()) read = Shown::Hud;   // (the mission's log: play)
        // Blast Ball's match (2026-12-14, the user: "the hud settings from the main game don't seem to carry over to
        // blastball"): the game leaves its teams on the touch screen through it, which read as a menu, so none of play's
        // settings (the cockpit frame, the HUD's places, the field of view) or controls (the pad's and keys' play layout,
        // the mouse's aim) held there. The teams the only menu and the Mech's life bar drawn (not on foot, choosing a side):
        // play; its teams while L3 (J) is held (ff_anark_layout, as before)
        if (read == Shown::Menu && ff_anark_teams_only() && NowS() - piece_at[0].load(std::memory_order_relaxed) < .3) {
            read = Shown::Hud;
            static bool told; if (!told) { told = true; std::fprintf(stderr, "screen: Blast Ball's match: play, its teams on the touch screen (shown while L3 or J is held)\n"); }
        }
        if (ab && !colors) {
            static Shown last_a = Shown::Blank, last_b = Shown::Blank; static uint32_t last_key = 0;
            if (by_state != last_a || by_colors != last_b || keys[0] != last_key) {
                static const char* nm[4] = {"blank", "hud", "menu", "title"};
                std::fprintf(stderr, "state: colors %s, game state %s (texts %08x %08x %08x %08x)\n", nm[static_cast<int>(by_colors)],
                             nm[static_cast<int>(by_state)], keys[0], keys[1], keys[2], keys[3]);
                last_a = by_state; last_b = by_colors; last_key = keys[0];
            }
        }
        menu_soon.store(read == Shown::Menu, std::memory_order_relaxed);
        hud_read.store(read == Shown::Hud, std::memory_order_relaxed);
        if (const int from = load_shown.exchange(-1, std::memory_order_relaxed); from >= 0) {   // (a state loaded: as it was made)
            s.shown = s.candidate = static_cast<Shown>(from); s.candidate_frames = 0; s.candidate_since = now; s.touch = false;
        }
        if (pause_tells.load(std::memory_order_relaxed)) {   // (an older state: its pause menu, or its HUD, below)
            if (read == Shown::Menu && std::any_of(keys, keys + 4, PauseKey)) {
                s.shown = s.candidate = Shown::Menu; s.candidate_frames = 0; s.candidate_since = now; s.touch = false;
                menu_from_hud.store(true, std::memory_order_relaxed);
                in_mission.store(true, std::memory_order_relaxed);
                pause_tells.store(false, std::memory_order_relaxed);
                std::fprintf(stderr, "screen: in a mission (its pause menu shows: an older state)\n");
            } else if (in_mission.load(std::memory_order_relaxed)) pause_tells.store(false, std::memory_order_relaxed);
        }
        if (read != s.candidate) { s.candidate = read; s.candidate_frames = 0; s.candidate_since = now; }
        // the HUD takes 0.4 s: choosing a profile flashes its touch screen orange for 0.2 s (2026-11-24)
        const double hold = s.candidate == Shown::Hud ? 0.4 : 0.08;
        if (++s.candidate_frames >= 3 && now - s.candidate_since >= hold && s.shown != s.candidate) {
            const Shown before = s.shown;
            s.shown = s.candidate;
            if (s.shown != Shown::Hud) s.touch = false;   // the toggle is play's: a menu or a cutscene ends it
            static double blank_at;
            if (s.shown == Shown::Blank) blank_at = now;
            const bool was = in_mission.load(std::memory_order_relaxed);
            if (s.shown != Shown::Menu) menu_from_hud.store(false, std::memory_order_relaxed);
            else if (before == Shown::Hud) menu_from_hud.store(true, std::memory_order_relaxed);
            if (s.shown == Shown::Hud) in_mission.store(true, std::memory_order_relaxed);
            else if (s.shown == Shown::Title || (before == Shown::Blank && now - blank_at >= 1.0)) in_mission.store(false, std::memory_order_relaxed);
            if (in_mission.load(std::memory_order_relaxed) != was) std::fprintf(stderr, "screen: %s\n", was ? "out of the mission" : "in a mission");
            std::fprintf(stderr, "screen: the touch screen shows %s\n", kShownName[static_cast<int>(s.shown)]);
        }
    }
    shown_now.store(static_cast<int>(s.shown), std::memory_order_relaxed);
    const bool menu = s.shown == Shown::Menu;
    // A pad's buttons (2026-11-24, the user: "make xbox A and playstation X be the accept button and B or circle be the back
    // buttons by default like we did on msr2ds"): the menus' layout (glyphs.cpp, input.c: the bottom face button is the
    // game's A, the right one its B) everywhere but play (the HUD), as are the icons; play keeps the game's own layout
    // by position (the right face button fires).
    // The Controls screen lists play's buttons: its icons follow play's layout (its own buttons, OK and the tabs, are
    // chosen in the menus' layout still).
    // (looked for in a menu too while Blast Ball's match screen is up: the game's own score, for the port's)
    const bool scanned = rf_single() && (s.shown == Shown::Hud || ff_bb_match_up()) && PlayNotice();
    const bool notice = s.shown == Shown::Hud && scanned;
    if (play_notice.exchange(notice, std::memory_order_relaxed) != notice) {
        static int lines; if (lines++ < 40) std::fprintf(stderr, "screen: %s\n", notice ? "a notice of the game's waits for its button: the menus' controls (A, Cross, Space, Enter, a click), the mouse let go" : "the notice gone: play's controls");
    }
    rf_buttons_state(s.shown != Shown::Hud || notice, (s.shown != Shown::Hud || notice) && !ff_anark_controls_shown());
    menu_on_top.store(menu && rf_single(), std::memory_order_relaxed);
    if ((!menu && !end_placed) || !rf_single()) SetShift(0.f);   // (no menu beside the top screen's 2D: back in the middle)
    hud_on.store(s.shown == Shown::Hud && rf_single(), std::memory_order_relaxed);
    play_view.store(in_mission.load(std::memory_order_relaxed) &&
                    (s.shown == Shown::Hud || (s.shown == Shown::Menu && menu_from_hud.load(std::memory_order_relaxed))), std::memory_order_relaxed);
    hud_touch.store(s.shown == Shown::Hud && s.touch && rf_single(), std::memory_order_relaxed);
    title_on.store(s.shown == Shown::Title && rf_single(), std::memory_order_relaxed);
    const bool touch_hud = s.shown == Shown::Hud && s.touch;
    const bool title_shown = s.shown == Shown::Title && rf_single() && menu_sx.load(std::memory_order_relaxed) > 0.f;
    const bool want_side = false;   // (the touch screen is never shown beside the view: its pieces are drawn on it)
    const bool want_map = s.shown == Shown::Hud && !s.touch;
    const float step = dt / 0.25f;
    s.side = std::clamp(s.side + (want_side ? step : -step), 0.f, 1.f);
    s.map = std::clamp(s.map + (want_map ? step : -step), 0.f, 1.f);

    Box side_top, side_panel;
    Side(ww, wh, side_top, side_panel);
    const float e = Ease(s.side);
    const Box top = Lerp(Full(ww, wh), side_top, e);
    s.quads.clear();
    // Nothing of the touch screen's picture is ever shown (the rule, 2026-11-24): its menus, the HUD's map and its pieces
    // are drawn on the top screen by the game's own draws (pica.c, ff_overlay_layout).
    // where the mouse touches: the panel beside the view, or the menu drawn on the top screen (its 320 x 240 in the view)
    Box touch_box = side_panel;
    if ((menu || touch_hud || title_shown) && s.side <= .5f) {
        // the whole touch screen where its pieces were placed (ff_overlay_layout) in the top screen's color buffer: x up from
        // the screen's bottom, y in from its right edge
        const float sx = menu_sx.load(std::memory_order_relaxed), sy = menu_sy.load(std::memory_order_relaxed);
        const float x0 = menu_x0.load(std::memory_order_relaxed), y0 = menu_y0.load(std::memory_order_relaxed);
        if (sx > 0.f && sy > 0.f)
            touch_box = {top.x + (400.f - y0 - 320.f * sy) / 400.f * top.w, top.y + (240.f - x0 - 240.f * sx) / 240.f * top.h,
                         320.f * sy / 400.f * top.w, 240.f * sx / 240.f * top.h};
    }
    s.panel_on = s.side > .5f || menu || touch_hud || title_shown;
    if (ww > 0.f && wh > 0.f) {
        s.top_f = {top.x / ww, top.y / wh, top.w / ww, top.h / wh};
        s.panel_f = {touch_box.x / ww, touch_box.y / wh, touch_box.w / ww, touch_box.h / wh};
    }
    out->top[0] = top.x; out->top[1] = top.y; out->top[2] = top.w; out->top[3] = top.h;
    if (s.panel_on) { out->panel[0] = touch_box.x; out->panel[1] = touch_box.y; out->panel[2] = touch_box.w; out->panel[3] = touch_box.h; }
    else { out->panel[0] = out->panel[1] = out->panel[2] = out->panel[3] = 0.f; }
    out->quads = s.quads.data();
    out->count = static_cast<int>(s.quads.size());
}
