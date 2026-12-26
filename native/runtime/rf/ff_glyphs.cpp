// Federation Force's button icons for the player's device (2026-11-24, the user: "change the buttons prompts as well. On
// xbox there probably doesn't need to be much change but button glyphs for playstation need to be added"). The game
// writes its prompts as characters of its own fonts ("Press µ to fire", "ƃ Back"), each a white outline picture in a
// font page texture: µ A, ƃ B, ʣ X, ♪ Y (a letter in a ring), ɹ L, ʇ R, қ ZL, Ѡ ZR (a letter or two in a box), ʤ the
// Circle Pad and א the C-Stick (rings), Ɠ the D-pad, ♯ the 3DS. As the renderer uploads a font page (pica_vk.c, via
// glyphs.cpp rf_glyph_sheet / rf_glyph_patch) those cells are drawn again: the letter of the pad button bound to each
// (an Xbox pad's, as SDL names them by position, in the layout the icons follow now: the menus' or play's), a
// PlayStation pad's symbols, the keyboard's key, LB / RB / LT / RT or L1 / R1 / L2 / R2 in the boxes, the sticks as rings
// with L or R in them. A Nintendo pad keeps the game's own (its sticks too become L and R rings). The fonts are found from
// the game's resource table (0x866288, 16-bit ids; a font: its page count +4, its pages' ids +8, line height u16 +0x64,
// the ASCII glyph c at font + c * 0x18 - 0x264 whose +0x16 is c, the other codes at +0x78 / +0x74, their glyphs at +0x7C;
// a glyph u0, v0, u1, v1 with v down from the page's top, +0x15 its page), so a page is known by its address.
#include <algorithm>
#include <chrono>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <SDL.h>
#include "rf.h"
#include "cpu.h"
#include "rf/button_glyphs.h"
extern "C" {
#include "kernel.h"
#include "gpu.h"
#include "input.h"
}

extern "C" int rf_glyph_device(void);              // glyphs.cpp: the device the icons are for (MSR::ButtonGlyphs::Device)
extern "C" int rf_glyph_key(int control);          // glyphs.cpp: the key or mouse button its icon shows now (KEY_MOUSE), or -1
extern "C" int rf_glyph_pad_button(int control);   // glyphs.cpp: the pad button (SDL) a control's icon shows now, or -1

namespace {

using u32 = std::uint32_t;
namespace G = MSR::ButtonGlyphs;

constexpr u32 kResources = 0x866288, kResourceCount = 0x26000;
bool Heap(u32 a) { return a >= 0x14000000u && a < 0x18000000u && k_region_state(a) != 0; }
u32 Resource(u32 id) { return rd32(kResources + (id & 0xffff) * 4); }

struct Page { u32 va, w, h, font; int index; };
std::mutex lock;
std::vector<Page> pages;
u32 scanned_at;   // SDL_GetTicks of the last scan

bool IsFont(u32 at) {
    if (!Heap(at) || !Heap(at + 0x988)) return false;
    const u32 n = rd32(at + 4), line = rd16(at + 0x64);
    if (n < 1 || n > RF_FONT_PAGES || line < 6 || line > 96) return false;
    const u32 a = at + 0x41 * 0x18 - 0x264;   // 'A'
    return Heap(a + 0x18) && rd16(a + 0x16) == 0x41 && rd32(at + 0x74) < 4096 && Heap(rd32(at + 0x78)) && Heap(rd32(at + 0x7C));
}

void Scan() {
    std::vector<Page> found;
    for (u32 i = 0; i < kResourceCount; i++) {
        const u32 at = rd32(kResources + 4 * i);
        if (!IsFont(at)) continue;
        bool dup = false;
        for (const Page& p : found) dup |= p.font == at;
        if (dup) continue;
        const u32 n = rd32(at + 4);
        for (u32 k = 0; k < n; k++) {
            const u32 r = Resource(rd32(at + 8 + 4 * k));
            if (!Heap(r)) continue;
            const u32 dim = rd32(r + 0x18);
            found.push_back({pa_to_va(rd32(r + 0x24) << 3), (dim >> 16) & 0x7ff, dim & 0x7ff, at, static_cast<int>(k)});
        }
    }
    if (found.size() != pages.size()) std::fprintf(stderr, "glyphs: %zu font pages with button icons\n", found.size());
    pages = std::move(found);
}

// a glyph's entry (0 if the font lacks it)
u32 Glyph(u32 font, u32 code) {
    if (code < 0x80) return font + code * 0x18 - 0x264;
    const u32 n = rd32(font + 0x74), codes = rd32(font + 0x78);
    u32 lo = 0, hi = n;
    while (lo < hi) { const u32 mid = (lo + hi) / 2; if (rd16(codes + 2 * mid) < code) lo = mid + 1; else hi = mid; }
    return lo < n && rd16(codes + 2 * lo) == code ? rd32(font + 0x7C) + lo * 0x18 : 0;
}

// What an icon is: a face (a ring with a letter or symbol), a shoulder or trigger (a box with one or two letters), a stick;
// or a solid one, a white letter on the glyph's own glossy black disc or key (Blast Ball's arena's "A" to take a side,
// 2026-12-14, the user: "it still has an A instead of X for my playstation controller"), its letter painted over and the
// device's drawn there (PatchSolid)
enum Kind { Face, Box, Stick, Solid };
struct Icon { u32 code; Kind kind; int control; char side; };
const Icon kIcons[] = {
    {0x00B5, Face, C_A, 0}, {0x0183, Face, C_B, 0}, {0x02A3, Face, C_X, 0}, {0x266A, Face, C_Y, 0},
    {0x0279, Box, C_L, 0}, {0x0287, Box, C_R, 0}, {0x049B, Box, C_ZL, 0}, {0x0460, Box, C_ZR, 0},
    {0x02A4, Stick, -1, 'L'}, {0x05D0, Stick, -1, 'R'},
    {0x0466, Solid, C_A, 'A'}, {0x046E, Solid, C_B, 'B'}, {0x0472, Solid, C_Y, 'Y'}, {0x0496, Solid, C_L, 'L'}, {0x0498, Solid, C_R, 'R'},
};

// Drawing: white, its alpha the stroke's coverage (4 x 4 samples), in the cell's picture space (x right, y down).
struct Art {
    struct Seg { float ax, ay, bx, by; };
    std::vector<Seg> segs;
    std::vector<float> rings;   // radii around the middle
    float box_w = 0.f, box_h = 0.f, box_r = 0.f;   // a rounded box around the middle (when box_w > 0)
    float width = 1.f, cx = 0.f, cy = 0.f;
    mutable bool gridded = false; mutable float grid_half = 0.f, bx0 = 0.f, by0 = 0.f, bx1 = 0.f, by1 = 0.f;   // (cover's)
    mutable int gw = 0, gh = 0; mutable std::vector<std::vector<int>> grid;
    void text(const std::string& t, float height) {   // centered on (cx, cy): LetterStrokes' 4 x 6 grid
        const float unit = height / 6.f, adv = 5.5f * unit;
        const float total = static_cast<float>(t.size()) * 4.f * unit + static_cast<float>(t.size() - 1) * 1.5f * unit;
        float x = cx - total * .5f;
        const float y = cy - 3.f * unit;
        for (char c : t) {
            const std::vector<float>& s = G::LetterStrokes(c);
            for (std::size_t i = 0; i + 3 < s.size(); i += 2) {
                if (s[i] < 0.f) { i -= 1; continue; }
                if (s[i + 2] < 0.f) { i += 1; continue; }
                segs.push_back({x + s[i] * unit, y + s[i + 1] * unit, x + s[i + 2] * unit, y + s[i + 3] * unit});
            }
            x += adv;
        }
    }
    void symbol(u32 sym, float s) {   // a PlayStation symbol, s the cell's size
        const float k = s * .17f;
        switch (sym) {
        case G::Cross: segs.push_back({cx - k, cy - k, cx + k, cy + k}); segs.push_back({cx - k, cy + k, cx + k, cy - k}); break;
        case G::Square:
            segs.push_back({cx - k, cy - k, cx + k, cy - k}); segs.push_back({cx + k, cy - k, cx + k, cy + k});
            segs.push_back({cx + k, cy + k, cx - k, cy + k}); segs.push_back({cx - k, cy + k, cx - k, cy - k}); break;
        case G::Triangle: {   // point up
            const float r = s * .22f, ty = cy + s * .03f;
            const float ax = cx, ay = ty - r, bx = cx + r * .866f, by = ty + r * .5f, dx = cx - r * .866f, dy = by;
            segs.push_back({ax, ay, bx, by}); segs.push_back({bx, by, dx, dy}); segs.push_back({dx, dy, ax, ay}); break;
        }
        default: break;   // Circle: a ring (below)
        }
    }
    // (squared lengths, one root: std::hypot made a device's change of icons take half a second at a high internal
    // resolution, 2026-12-14)
    float distance(float px, float py) const {
        float d2 = 1e18f;
        for (const Seg& g : segs) {
            const float dx = g.bx - g.ax, dy = g.by - g.ay, l = dx * dx + dy * dy;
            const float t = l > 0.f ? std::clamp(((px - g.ax) * dx + (py - g.ay) * dy) / l, 0.f, 1.f) : 0.f;
            const float ex = px - g.ax - t * dx, ey = py - g.ay - t * dy;
            d2 = std::min(d2, ex * ex + ey * ey);
        }
        float d = std::sqrt(d2);
        if (!rings.empty()) {
            const float r0 = std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy));
            for (float r : rings) d = std::min(d, std::fabs(r0 - r));
        }
        if (box_w > 0.f) {   // the rounded box's outline
            const float qx = std::fabs(px - cx) - (box_w * .5f - box_r), qy = std::fabs(py - cy) - (box_h * .5f - box_r);
            const float out = std::hypot(std::max(qx, 0.f), std::max(qy, 0.f)) + std::min(std::max(qx, qy), 0.f) - box_r;
            d = std::min(d, std::fabs(out));
        }
        return d;
    }
    // how much of the texel (x, y)..(x + 1, y + 1) lies within half of the strokes: 0..16 (4 x 4 samples), sampled only
    // where an edge can cross it (its middle within a texel's half diagonal of one). The strokes are sorted once into
    // 8 x 8 texel cells by what can reach each, so a texel measures only those near it (2026-12-14: a keyboard's keys
    // on the 1024 x 1024 font page took 135 ms a page, each time the icons changed)
    int cover(float x, float y, float half) const {
        constexpr float kCell = 8.f;
        if (!gridded || grid_half != half) {
            gridded = true; grid_half = half;
            bx0 = by0 = 1e9f; bx1 = by1 = -1e9f;
            for (const Seg& g : segs) {
                bx0 = std::min({bx0, g.ax, g.bx}); bx1 = std::max({bx1, g.ax, g.bx});
                by0 = std::min({by0, g.ay, g.by}); by1 = std::max({by1, g.ay, g.by});
            }
            float r = box_w > 0.f ? std::max(box_w, box_h) * .5f : 0.f;
            for (float q : rings) r = std::max(r, q);
            if (r > 0.f) { bx0 = std::min(bx0, cx - r); bx1 = std::max(bx1, cx + r); by0 = std::min(by0, cy - r); by1 = std::max(by1, cy + r); }
            const float reach = half + 1.5f;
            bx0 -= reach; by0 -= reach; bx1 += reach; by1 += reach;
            gw = std::max(1, static_cast<int>((bx1 - bx0) / kCell) + 1); gh = std::max(1, static_cast<int>((by1 - by0) / kCell) + 1);
            grid.assign(static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh), {});
            for (std::size_t i = 0; i < segs.size(); i++) {
                const Seg& g = segs[i];
                const int cx0 = std::max(0, static_cast<int>((std::min(g.ax, g.bx) - reach - bx0) / kCell)), cx1 = std::min(gw - 1, static_cast<int>((std::max(g.ax, g.bx) + reach - bx0) / kCell));
                const int cy0 = std::max(0, static_cast<int>((std::min(g.ay, g.by) - reach - by0) / kCell)), cy1 = std::min(gh - 1, static_cast<int>((std::max(g.ay, g.by) + reach - by0) / kCell));
                for (int gy = cy0; gy <= cy1; gy++)
                    for (int gx = cx0; gx <= cx1; gx++) grid[static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(gx)].push_back(static_cast<int>(i));
            }
        }
        if (x + 1.f < bx0 || x > bx1 || y + 1.f < by0 || y > by1) return 0;
        const int gx = std::clamp(static_cast<int>((x + .5f - bx0) / kCell), 0, gw - 1), gy = std::clamp(static_cast<int>((y + .5f - by0) / kCell), 0, gh - 1);
        const std::vector<int>& near = grid[static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(gx)];
        auto dist = [&](float px, float py) {   // (as distance, from the strokes near alone)
            float d2 = 1e18f;
            for (const int i : near) {
                const Seg& g = segs[static_cast<std::size_t>(i)];
                const float dx = g.bx - g.ax, dy = g.by - g.ay, l = dx * dx + dy * dy;
                const float t = l > 0.f ? std::clamp(((px - g.ax) * dx + (py - g.ay) * dy) / l, 0.f, 1.f) : 0.f;
                const float ex = px - g.ax - t * dx, ey = py - g.ay - t * dy;
                d2 = std::min(d2, ex * ex + ey * ey);
            }
            float d = std::sqrt(d2);
            if (!rings.empty()) {
                const float r0 = std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy));
                for (float r : rings) d = std::min(d, std::fabs(r0 - r));
            }
            if (box_w > 0.f) {
                const float qx = std::fabs(px - cx) - (box_w * .5f - box_r), qy = std::fabs(py - cy) - (box_h * .5f - box_r);
                const float out = std::sqrt(std::max(qx, 0.f) * std::max(qx, 0.f) + std::max(qy, 0.f) * std::max(qy, 0.f)) + std::min(std::max(qx, qy), 0.f) - box_r;
                d = std::min(d, std::fabs(out));
            }
            return d;
        };
        if (near.empty() && rings.empty() && !(box_w > 0.f)) return 0;
        const float dc = dist(x + .5f, y + .5f);
        if (dc > half + .75f) return 0;
        if (dc < half - .75f) return 16;
        int n = 0;
        for (int sy = 0; sy < 4; sy++)
            for (int sx = 0; sx < 4; sx++)
                n += dist(x + (static_cast<float>(sx) + .5f) / 4.f, y + (static_cast<float>(sy) + .5f) / 4.f) < half;
        return n;
    }
};

// the label a device gives a pad button in a box (shoulders, triggers), or its letter on a face
std::string BoxLabel(int dev, int button) {
    const bool ps = dev == G::PlayStation;
    switch (button) {
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return ps ? "L1" : "LB";
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return ps ? "R1" : "RB";
    case PAD_TRIGGER_LEFT: return ps ? "L2" : "LT";
    case PAD_TRIGGER_RIGHT: return ps ? "R2" : "RT";
    case SDL_CONTROLLER_BUTTON_LEFTSTICK: return ps ? "L3" : "LS";
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return ps ? "R3" : "RS";
    default: return "";
    }
}

// what a key's icon says: its character, a few letters of its name (ESC, TAB), " " for the space bar (drawn as its
// bracket); "" for a mouse button (MouseArt) or a key without either
std::string KeyChar(int control) {
    const int sym = rf_glyph_key(control);
    if (sym < 0 || KEY_IS_MOUSE(sym)) return "";
    switch (sym) {
    case SDLK_SPACE: return " ";
    case SDLK_ESCAPE: return "ESC";
    case SDLK_TAB: return "TAB";
    case SDLK_RETURN: case SDLK_KP_ENTER: return "ENT";
    case SDLK_BACKSPACE: return "BSP";
    case SDLK_LSHIFT: case SDLK_RSHIFT: return "SH";
    case SDLK_LCTRL: case SDLK_RCTRL: return "CTL";
    case SDLK_LALT: case SDLK_RALT: return "ALT";
    }
    const char* name = input_key_name(sym);
    std::string t;
    for (const char* p = name; *p && t.size() < 3; p++) {
        const char c = *p >= 'a' && *p <= 'z' ? static_cast<char>(*p - 32) : *p;
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) t += c;
    }
    return t;
}

// a key's character or letters around the middle, height the height of one (more are smaller); the space bar's bracket
void KeyText(const std::string& k, float s, float height, Art& a) {
    if (k == " ") {
        const float hw = s * .21f, top = a.cy - s * .063f, bot = a.cy + s * .105f;
        a.segs.push_back({a.cx - hw, top, a.cx - hw, bot}); a.segs.push_back({a.cx - hw, bot, a.cx + hw, bot});
        a.segs.push_back({a.cx + hw, bot, a.cx + hw, top});
    } else a.text(k, k.size() == 1 ? height : k.size() == 2 ? height * .72f : height * .52f);
}
// A mouse in a cell of size s (2026-12-13): its outline, the buttons' line across and between them, and the one meant
// (SDL's number; 4, 5: "M4", "M5" under the line; 0: none) or the wheel (KEY_WHEEL_UP, _DOWN as 6) filled
void MouseArt(int button, float s, Art& a) {
    const float w = s * .54f, h = s * .82f, top = a.cy - h * .5f, line = a.cy - h * .06f;
    a.box_w = w; a.box_h = h; a.box_r = w * .46f;
    a.segs.push_back({a.cx - w * .5f, line, a.cx + w * .5f, line});
    if (button == 2 || button == 6) {
        for (float y = top + h * .1f; y < line - h * .06f; y += a.width * .5f) a.segs.push_back({a.cx - w * .07f, y, a.cx + w * .07f, y});
    } else a.segs.push_back({a.cx, top, a.cx, line});
    if (button == 1 || button == 3) {   // (its quarter filled, following the rounded corner)
        const float side = button == 1 ? -1.f : 1.f, r = a.box_r;
        for (float y = top + a.width * .4f; y < line; y += a.width * .5f) {
            const float in = y < top + r ? r - std::sqrt(std::max(0.f, r * r - (top + r - y) * (top + r - y))) : 0.f;
            const float edge = w * .5f - in;
            if (edge > 0.f) a.segs.push_back({a.cx, y, a.cx + side * edge, y});
        }
    } else if (button == 4 || button == 5) {
        Art t; t.cx = a.cx; t.cy = line + (a.cy + h * .5f - line) * .46f;
        t.text(std::string(1, static_cast<char>('0' + button)), h * .26f);
        a.segs.insert(a.segs.end(), t.segs.begin(), t.segs.end());
    }
}
// a control's mouse button for MouseArt (-1: it has a key, or nothing)
int MouseButtonOf(int control) {
    const int sym = rf_glyph_key(control);
    if (!KEY_IS_MOUSE(sym)) return -1;
    return sym >= KEY_WHEEL_UP ? 6 : sym & 0xF;
}

// What a face button (SDL's, by position) shows inside its ring: a PlayStation pad's symbol, an Xbox pad's letter; s the
// size of the cell the ring is in (the ring's radius .42 s)
void FaceMark(int dev, int b, float s, Art& a) {
    if (dev == G::PlayStation) {
        static const u32 sym[4] = {G::Cross, G::Circle, G::Square, G::Triangle};
        if (sym[b] == G::Circle) a.rings.push_back(s * .2f); else a.symbol(sym[b], s);
    } else {
        static const char letter[4] = {'A', 'B', 'X', 'Y'};
        a.text(std::string(1, letter[b]), s * .42f);
    }
}

// The art for one icon on this device, or false to keep the game's.
bool Build(const Icon& icon, int dev, float cw, float ch, Art& a) {
    const float s = std::min(cw, ch);
    a.cx = cw * .5f; a.cy = ch * .5f;
    a.width = std::max(1.1f, s * .075f);
    if (icon.kind == Stick) {   // any device: the left or right stick
        if (dev == G::Unknown) return false;
        if (dev == G::Keyboard) {   // the mouse aims; the four keys that move
            if (icon.side == 'R') { MouseArt(0, s, a); return true; }
            // the keys that move, whichever they are: one above three (their letters would be 5 pixels high)
            const float k = s * .27f, gap = s * .32f;
            a.width = std::max(1.f, s * .07f);
            const auto key = [&](float x, float y) {
                for (float t = -k * .5f + a.width * .5f; t <= k * .5f - a.width * .4f; t += a.width * .5f)
                    a.segs.push_back({x - k * .5f + a.width * .5f, y + t, x + k * .5f - a.width * .5f, y + t});
            };
            key(a.cx, a.cy - gap * .5f);
            for (int n = -1; n <= 1; n++) key(a.cx + gap * static_cast<float>(n), a.cy + gap * .5f);
            return true;
        }
        a.rings.push_back(s * .42f);
        a.rings.push_back(s * .27f);
        a.text(std::string(1, icon.side), s * .26f);
        return true;
    }
    if (dev == G::Keyboard) {
        if (const int m = MouseButtonOf(icon.control); m >= 0) { MouseArt(m, s, a); return true; }
        const std::string k = KeyChar(icon.control);
        if (k.empty()) return false;
        if (k.size() > 1 && k != " ") a.width = std::max(1.f, s * .06f);
        if (icon.kind == Face) { a.rings.push_back(s * .42f); KeyText(k, s, s * .4f, a); }
        else { a.box_w = cw * .86f; a.box_h = ch * .62f; a.box_r = s * .12f; KeyText(k, s, s * .36f, a); }
        return true;
    }
    if (dev != G::Xbox && dev != G::PlayStation) return false;   // a Nintendo pad (or none yet): the game's icons
    const int b = rf_glyph_pad_button(icon.control);
    if (b >= SDL_CONTROLLER_BUTTON_A && b <= SDL_CONTROLLER_BUTTON_Y) {   // a face button
        a.rings.push_back(s * .42f);
        FaceMark(dev, b, s, a);
        return true;
    }
    const std::string label = BoxLabel(dev, b);
    if (label.empty()) return false;   // bound to something else (the D-pad, Back...): the game's icon
    a.box_w = cw * .9f; a.box_h = ch * .62f; a.box_r = s * .12f;
    a.width = std::max(1.f, s * .065f);
    a.text(label, s * .3f);
    return true;
}

// The briefings' and dialogs' "go on" button (2026-11-25, the user: "when clicking continue through text, it still uses
// (A) to continue. Add a glyph for playstation"): not a character of the fonts but a texture of its own, 32 x 32 A4, an A
// in a ring (its ring's middle at 15.5, 15.5 with the rows top first as uploaded; outer radius ~10.5, 2 texels thick;
// the A within 7.5 of the middle), drawn white at the text box's corner. Known by the CityHash64 of its bytes
// (glyphs.cpp rf_glyph_sheet; PWR_RF_TRACE=1 lists the other 32 x 32 alpha textures'). The game's ring is kept and what
// is inside drawn again as the font's A icon is (the button the game's A is bound to in the layout the icons follow now):
// a PlayStation pad's symbol, an Xbox pad's letter when that is not A, the keyboard's key; the game's own A otherwise.
constexpr std::uint64_t kGoOnHash = 0x072225d0216aeca6ull;   // (USA)
constexpr int kGoOnSheet = 0x80;
// The loadout's B (2026-12-10, the user: "what is the B button supposed to be there? I don't have a nintendo controller
// so that looks like a mistake or something that needs a new glyph"): beside the cursor's slot the game shows A (take
// one: the "go on" A above) and B (put one back) as pictures; its B is one of its own too, 32 x 32 A4, a B in a ring as
// the A is (lit once something can be put back, dark otherwise: the game's). Drawn again the same way, for the button
// bound to the game's B.
constexpr std::uint64_t kBackHash = 0x4c149e588dff20edull;   // (USA; at 0x20AB8B00 on the loadout)
constexpr int kBackSheet = 0x82;

// what goes inside a picture's ring or disc for the button bound to control (C_A, C_B), around art.cx, art.cy: a
// PlayStation pad's symbol, an Xbox pad's letter, the keyboard's key; s the cell a ring of radius .42 s would be drawn in.
// False to keep the game's picture: a Nintendo pad (or none yet), an Xbox pad's letter that is the game's own
bool InsideArt(int control, float s, Art& art) {
    const int dev = rf_glyph_device();
    if (dev == G::Keyboard) {
        const std::string key = KeyChar(control);
        if (key.empty()) return false;
        KeyText(key, s, s * .4f, art);
        return true;
    }
    if (dev != G::Xbox && dev != G::PlayStation) return false;
    const int b = rf_glyph_pad_button(control);
    const int own = control == C_B ? SDL_CONTROLLER_BUTTON_B : SDL_CONTROLLER_BUTTON_A;
    if (b < SDL_CONTROLLER_BUTTON_A || b > SDL_CONTROLLER_BUTTON_Y || (dev == G::Xbox && b == own)) return false;
    FaceMark(dev, b, s, art);
    return true;
}

// a ring's inside drawn again for the button bound to control (C_A, C_B), the game's ring kept
void PatchFace(uint8_t* rgba, u32 w, u32 h, int control) {
    if (w < 32 || w != h || w % 32) return;
    const float k = static_cast<float>(w) / 32.f, s = 23.8f * k;   // (s: the cell a ring of radius 10 would be drawn in)
    Art art;
    art.cx = art.cy = 15.5f * k;
    art.width = 2.f * k;
    if (!InsideArt(control, s, art)) return;
    const float clear = 8.2f * k, half = art.width * .5f;   // (the ring's inner edge from 8.4)
    for (u32 y = 0; y < h; y++) {
        for (u32 x = 0; x < w; x++) {
            uint8_t* px = rgba + (static_cast<std::size_t>(y) * w + x) * 4;
            const float fx = static_cast<float>(x), fy = static_cast<float>(y);
            if (std::hypot(fx + .5f - art.cx, fy + .5f - art.cy) < clear) px[3] = 0;
            const int cover = art.cover(fx, fy, half);
            px[3] = std::max(px[3], static_cast<uint8_t>(cover * 255 / 16));
        }
    }
}
void PatchGoOn(uint8_t* rgba, u32 w, u32 h) { PatchFace(rgba, w, h, C_A); }

// A solid icon's cell (x0..x1, y0..y1 of a font page, rows top first): the white letter on the glyph's black disc or key
// (its texels over half opaque and bright, within the shape's middle) painted over row by row with the shape's own
// shading from either side of it, and the device's mark drawn white where the letter was, as tall. The game's kept on a
// Nintendo pad (or none yet), and on an Xbox pad where its letter is the game's.
void PatchSolid(uint8_t* rgba, u32 w, int x0, int y0, int x1, int y1, const Icon& icon, int dev) {
    if (dev != G::Keyboard && dev != G::Xbox && dev != G::PlayStation) return;
    // (worked on in a copy of the cell, written back once: the page is the GPU's upload memory, slow to read, and read
    // texel by texel it took 30 ms an icon on a 1024 x 1024 page, 2026-12-14)
    const std::size_t cw = static_cast<std::size_t>(x1 - x0), row = cw * 4;
    thread_local std::vector<uint8_t> cell;
    cell.resize(row * static_cast<std::size_t>(y1 - y0));
    for (int y = y0; y < y1; y++) std::memcpy(cell.data() + static_cast<std::size_t>(y - y0) * row, rgba + (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x0)) * 4, row);
    auto at = [&](int x, int y) { return cell.data() + static_cast<std::size_t>(y - y0) * row + static_cast<std::size_t>(x - x0) * 4; };
    int s0 = x1, s1 = x0 - 1, t0 = y1, t1 = y0 - 1;   // (the shape)
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) if (at(x, y)[3] > 128) { s0 = std::min(s0, x); s1 = std::max(s1, x); t0 = std::min(t0, y); t1 = std::max(t1, y); }
    if (s1 - s0 < 8 || t1 - t0 < 8) return;
    const float mx = (s0 + s1) * .5f, my = (t0 + t1) * .5f, hx = (s1 - s0) * .5f, hy = (t1 - t0) * .5f;
    int l0 = x1, l1 = x0 - 1, m0 = y1, m1 = y0 - 1;   // (the letter)
    for (int y = t0; y <= t1; y++)
        for (int x = s0; x <= s1; x++) {
            const uint8_t* p = at(x, y);
            if (p[3] < 128 || p[0] + p[1] + p[2] < 3 * 170 || std::fabs(x - mx) > hx * .8f || std::fabs(y - my) > hy * .8f) continue;
            l0 = std::min(l0, x); l1 = std::max(l1, x); m0 = std::min(m0, y); m1 = std::max(m1, y);
        }
    if (l1 < l0 || m1 < m0) return;
    const float H = static_cast<float>(m1 - m0 + 1);
    Art art;
    art.cx = (l0 + l1 + 1) * .5f - static_cast<float>(x0); art.cy = (m0 + m1 + 1) * .5f - static_cast<float>(y0);
    art.width = std::max(1.f, H * .16f);
    const bool face = icon.control == C_A || icon.control == C_B || icon.control == C_X || icon.control == C_Y;
    if (dev == G::Keyboard) {
        if (const int m = MouseButtonOf(icon.control); m >= 0) { art.width = std::max(1.f, H * .1f); MouseArt(m, H * 1.3f, art); }
        else {
            const std::string k = KeyChar(icon.control);
            if (k.empty()) return;
            if (k.size() > 1 && k != " ") art.width = std::max(1.f, H * .11f);
            KeyText(k, H * 2.4f, k.size() == 1 ? H : H * 1.25f, art);
        }
    } else {
        const int b = rf_glyph_pad_button(icon.control);
        if (face && b >= SDL_CONTROLLER_BUTTON_A && b <= SDL_CONTROLLER_BUTTON_Y) {
            static const char letter[4] = {'A', 'B', 'X', 'Y'};
            if (dev == G::Xbox && letter[b] == icon.side) return;   // (the game's own)
            if (dev == G::PlayStation) {
                static const u32 sym[4] = {G::Cross, G::Circle, G::Square, G::Triangle};
                if (sym[b] == G::Circle) art.rings.push_back(H * .46f); else art.symbol(sym[b], H * 2.8f);
            } else art.text(std::string(1, letter[b]), H);
        } else {
            const std::string label = BoxLabel(dev, b);
            if (label.empty()) return;   // (bound to something else: the game's)
            art.width = std::max(1.f, H * .12f);
            art.text(label, label.size() > 1 ? H * .8f : H);
        }
    }
    // the letter painted over: each row, from just left of it to just right, the shape's colors either side blended
    const int pad = std::max(1, static_cast<int>(H * .1f));
    const int a0 = std::max(s0 + 1, l0 - pad), a1 = std::min(s1 - 1, l1 + pad);
    for (int y = std::max(t0, m0 - pad); y <= std::min(t1, m1 + pad); y++) {
        const uint8_t *L = at(std::max(s0, a0 - 1), y), *R = at(std::min(s1, a1 + 1), y);
        for (int x = a0; x <= a1; x++) {
            uint8_t* p = at(x, y);
            if (p[3] < 128) continue;
            const float t = (static_cast<float>(x - a0) + .5f) / static_cast<float>(a1 - a0 + 1);
            for (int c = 0; c < 3; c++) p[c] = static_cast<uint8_t>(std::lround(L[c] + (R[c] - L[c]) * t));
        }
    }
    const float half = art.width * .5f;
    for (int y = t0; y <= t1; y++)
        for (int x = s0; x <= s1; x++) {
            uint8_t* p = at(x, y);
            if (p[3] < 128) continue;
            const int cover = art.cover(static_cast<float>(x - x0), static_cast<float>(y - y0), half);
            const float m = static_cast<float>(cover) / 16.f;
            for (int c = 0; c < 3; c++) p[c] = static_cast<uint8_t>(std::lround(p[c] + (255.f - p[c]) * m));
        }
    for (int y = y0; y < y1; y++) std::memcpy(rgba + (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x0)) * 4, cell.data() + static_cast<std::size_t>(y - y0) * row, row);
}

// The mission select's "Confirm New Mission" (2026-12-13, the user: "needs to be updated in case you're using a
// playstation controller or keyboard/mouse"): its A is another picture, 32 x 32 ETC1A4 in color: a white A (8..24 across
// and down) on a glossy black disc (its middle at 16, 16, radius 15; darkest at the bottom, lighter in streaks). The
// letter is painted over with the disc's own shading, each row from just left of the letter to just right of it, and the
// device's mark drawn on it as large as the A was.
constexpr std::uint64_t kDiscAHash = 0x482dc581af3bacd2ull;   // (USA; at 0x14AB8700 on the mission select)
constexpr int kDiscASheet = 0x83;

void PatchDisc(uint8_t* rgba, u32 w, u32 h, int control) {
    if (w < 32 || w != h || w % 32) return;
    const u32 k = w / 32;
    const float f = static_cast<float>(k);
    Art art;
    art.cx = art.cy = 16.f * f;
    art.width = 2.6f * f;
    if (!InsideArt(control, 38.f * f, art)) return;
    const float half = art.width * .5f;
    const u32 left = 6 * k, right = 26 * k;   // (the letter lies between; the disc reaches past both in its rows)
    for (u32 y = 6 * k; y < 26 * k; y++) {
        uint8_t* row = rgba + static_cast<std::size_t>(y) * w * 4;
        float a[3] = {}, b[3] = {};   // (the disc's color at either side, k texels of it)
        for (u32 i = 0; i < k; i++)
            for (int c = 0; c < 3; c++) { a[c] += row[(left - 1 - i) * 4 + static_cast<u32>(c)]; b[c] += row[(right + i) * 4 + static_cast<u32>(c)]; }
        for (u32 x = left; x < right; x++) {
            const float t = (static_cast<float>(x - left) + .5f) / static_cast<float>(right - left);
            const int cover = art.cover(static_cast<float>(x), static_cast<float>(y), half);
            const float m = static_cast<float>(cover) / 16.f;
            for (int c = 0; c < 3; c++) {
                const float disc = (a[c] + (b[c] - a[c]) * t) / f;
                row[x * 4 + static_cast<u32>(c)] = static_cast<uint8_t>(std::lround(std::clamp(disc + (255.f - disc) * m, 0.f, 255.f)));
            }
            row[x * 4 + 3] = 255;
        }
    }
}

// The Circle Pad's picture (2026-12-08, the user, of Paint Jobs' "Rotate Mech": "make it clear you're supposed to use the
// L stick. Maybe replace the stick image with one you make"): a 32 x 32 A4 texture of its own (the 3DS's pad seen from
// above: two rings), drawn white over the hint. Drawn again whole: on a pad (any, and before one is known) a stick, a ring
// with an L in it, turned left and right by the arrows either side; on the keyboard the keys bound to the Circle Pad's
// left and right, between the arrows.
constexpr std::uint64_t kStickHash = 0x5cfb2015a3331274ull;   // (USA; at 0x166CB080 on the Paint Jobs screen)
constexpr int kStickSheet = 0x81;

void PatchStick(uint8_t* rgba, u32 w, u32 h) {
    if (w < 32 || w != h || w % 32) return;
    const int dev = rf_glyph_device();
    const float k = static_cast<float>(w) / 32.f, c = 15.5f * k;
    Art art;
    art.cx = art.cy = c;
    art.width = 2.f * k;
    auto chevrons = [&](float in, float out, float half) {   // "<" at the left, ">" at the right, their points outward
        art.segs.push_back({c - in, c - half, c - out, c}); art.segs.push_back({c - out, c, c - in, c + half});
        art.segs.push_back({c + in, c - half, c + out, c}); art.segs.push_back({c + out, c, c + in, c + half});
    };
    const std::string l = KeyChar(C_CLEFT), r = KeyChar(C_CRIGHT);
    if (dev == G::Keyboard && !l.empty() && !r.empty()) {
        art.cx = c - 5.5f * k; art.text(l, 9.f * k);
        art.cx = c + 5.5f * k; art.text(r, 9.f * k);
        art.cx = c;
        chevrons(13.f * k, 15.f * k, 3.5f * k);
    } else {
        art.rings.push_back(8.f * k);
        art.text("L", 8.f * k);
        chevrons(11.5f * k, 14.5f * k, 3.5f * k);
    }
    const float half = art.width * .5f;
    for (u32 y = 0; y < h; y++) {
        for (u32 x = 0; x < w; x++) {
            uint8_t* px = rgba + (static_cast<std::size_t>(y) * w + x) * 4;
            const float fx = static_cast<float>(x), fy = static_cast<float>(y);
            const int cover = art.cover(fx, fy, half);
            px[0] = px[1] = px[2] = 0;   // (an A4 texture's color, as the game's own decodes: drawn white, 1 - color)
            px[3] = static_cast<uint8_t>(cover * 255 / 16);
        }
    }
}

// The L and R on Blast Ball's Paint Jobs' tabs, Indigo and Gold (2026-12-14, the user, on a DualSense with the game's R on
// R2: "the button prompt is wrong. its L1 and R2. Not L and R"): not the font's either, 32 x 32 A4 each, a letter in a box
// leaning outward toward the top (its inside 9..21 across and 8..22 down at its narrowest, its middle at 15.5). The box is
// kept, the label of what the control is bound to put in it: L1, LB, R2, RT..., a face button's mark, the keyboard's key;
// a mouse button's picture in its place. The game's own for a Nintendo pad, or when bound to something without a label.
constexpr std::uint64_t kTabLHash = 0xe94b6b081fe5855bull, kTabRHash = 0x0158ab7f77e5f8c6ull;   // (USA; at 0x166C6E80, 0x14AC1380)
constexpr int kTabLSheet = 0x84, kTabRSheet = 0x85;

void PatchTab(uint8_t* rgba, u32 w, u32 h, int control) {
    if (w < 32 || w != h || w % 32) return;
    const int dev = rf_glyph_device();
    const float k = static_cast<float>(w) / 32.f;
    Art art;
    art.cx = art.cy = 15.5f * k;
    art.width = 1.6f * k;
    bool whole = false;   // (the box too goes)
    if (dev == G::Keyboard) {
        if (const int m = MouseButtonOf(control); m >= 0) { MouseArt(m, 22.f * k, art); whole = true; }
        else {
            const std::string key = KeyChar(control);
            if (key.empty()) return;
            if (key.size() > 2) art.width = 1.3f * k;
            KeyText(key, 24.f * k, 10.f * k, art);
        }
    } else if (dev == G::Xbox || dev == G::PlayStation) {
        const int b = rf_glyph_pad_button(control);
        const std::string label = BoxLabel(dev, b);
        if (b >= SDL_CONTROLLER_BUTTON_A && b <= SDL_CONTROLLER_BUTTON_Y) FaceMark(dev, b, 22.f * k, art);
        else if (!label.empty()) { art.width = 1.4f * k; art.text(label, 6.7f * k); }   // (two characters clear of the box's sides)
        else return;
    } else return;
    const float half = art.width * .5f;
    for (u32 y = 0; y < h; y++) {
        for (u32 x = 0; x < w; x++) {
            uint8_t* px = rgba + (static_cast<std::size_t>(y) * w + x) * 4;
            const float fx = static_cast<float>(x), fy = static_cast<float>(y), tx = fx / k, ty = fy / k;
            if (whole || (tx >= 9.f && tx < 22.f && ty >= 8.f && ty < 23.f)) px[3] = 0;
            const int cover = art.cover(fx, fy, half);
            px[3] = std::max(px[3], static_cast<uint8_t>(cover * 255 / 16));
        }
    }
}

}  // namespace

// glyphs.cpp rf_glyph_sheet: one of the game's button icons that is a texture of its own, by its bytes' hash (a sheet
// id from 0x80), 0 if not
extern "C" int ff_glyph_icon(std::uint64_t hash) {
    if (hash == kGoOnHash) return kGoOnSheet;
    if (hash == kStickHash) return kStickSheet;
    if (hash == kBackHash) return kBackSheet;
    if (hash == kDiscAHash) return kDiscASheet;
    if (hash == kTabLHash) return kTabLSheet;
    if (hash == kTabRHash) return kTabRSheet;
    return 0;
}

// glyphs.cpp rf_glyph_sheet: a font page of the game (a sheet id from 0x100), 0 if not
extern "C" int ff_glyph_sheet(u32 va, u32 w, u32 h) {
    std::lock_guard<std::mutex> g(lock);
    for (int pass = 0; pass < 2; pass++) {
        for (std::size_t i = 0; i < pages.size(); i++)
            if (pages[i].va == va && pages[i].w == w && pages[i].h == h && IsFont(pages[i].font)) return 0x100 + static_cast<int>(i);
        // not one known: the fonts again (textures of a font page's size only; at most twice a second until some are
        // found, then every 5 s: the fonts load once, at the start)
        const u32 now = SDL_GetTicks();
        if (pass || w < 64 || h < 64 || (scanned_at && now - scanned_at < (pages.empty() ? 500u : 5000u))) break;
        scanned_at = now;
        Scan();
    }
    return 0;
}

// anark_draw.cpp: the port lays out icons in this font (the loadout's "MODs [X]"). Its pages not among those known (they
// came while scans waited their 5 s, after a quick state's load): the fonts scanned again now (at most once a second)
// and the renderer told to look at its textures again (rf_glyph_bump), so the icons replace the font's own letters
extern "C" void rf_glyph_bump(void);
extern "C" void ff_glyph_font_used(u32 font) {
    std::lock_guard<std::mutex> g(lock);
    if (!IsFont(font)) return;
    const u32 n = std::min<u32>(rd32(font + 4), RF_FONT_PAGES);
    bool known = true;
    for (u32 k = 0; k < n && known; k++) {
        const u32 r = Resource(rd32(font + 8 + 4 * k));
        if (!Heap(r)) continue;
        const u32 va = pa_to_va(rd32(r + 0x24) << 3);
        bool f = false;
        for (const Page& p : pages) f |= p.va == va && p.font == font;
        known = f;
    }
    if (known) return;
    const u32 now = SDL_GetTicks();
    if (scanned_at && now - scanned_at < 1000u) return;
    scanned_at = now;
    Scan();
    rf_glyph_bump();
    std::fprintf(stderr, "glyphs: a font the port writes icons in was not scanned: scanned again\n");
}

// glyphs.cpp rf_glyph_patch: the button icons on a font page (RGBA, row 0 at v = 0; the page's size or a whole
// multiple of it, a texture pack's)
extern "C" void ff_glyph_patch(int sheet, uint8_t* rgba, u32 w, u32 h) {
    if (sheet == kGoOnSheet) { PatchGoOn(rgba, w, h); return; }
    if (sheet == kStickSheet) { PatchStick(rgba, w, h); return; }
    if (sheet == kBackSheet) { PatchFace(rgba, w, h, C_B); return; }
    if (sheet == kDiscASheet) { PatchDisc(rgba, w, h, C_A); return; }
    if (sheet == kTabLSheet) { PatchTab(rgba, w, h, C_L); return; }
    if (sheet == kTabRSheet) { PatchTab(rgba, w, h, C_R); return; }
    std::lock_guard<std::mutex> g(lock);
    const std::size_t i = static_cast<std::size_t>(sheet - 0x100);
    if (sheet < 0x100 || i >= pages.size() || !IsFont(pages[i].font)) return;
    const Page& p = pages[i];
    if (!p.w || w % p.w || h * p.w != p.h * w) return;
    {   // PWR_FF_GLYPH_LIST=1 (a test): every character beyond ASCII on this page, its cell's texture coordinates (once a page)
        static const bool list = std::getenv("PWR_FF_GLYPH_LIST") != nullptr;
        static std::vector<u32> told;
        if (list && std::find(told.begin(), told.end(), p.va) == told.end()) {
            told.push_back(p.va);
            const u32 n = rd32(p.font + 0x74), codes = rd32(p.font + 0x78);
            for (u32 j = 0; j < n && j < 4096; j++) {
                const u32 code = rd16(codes + 2 * j), e = rd32(p.font + 0x7C) + j * 0x18;
                if (code < 0x80 || static_cast<int>(rd8(e + 0x15) & 0x7f) != p.index) continue;
                float uv[4];
                for (int k = 0; k < 4; k++) { const u32 b = rd32(e + 4 * static_cast<u32>(k)); std::memcpy(&uv[k], &b, 4); }
                std::fprintf(stderr, "glyphs: font %08x page %d (%08x): %04x at %.3f %.3f %.3f %.3f\n", p.font, p.index, p.va, code, uv[0], uv[1], uv[2], uv[3]);
            }
        }
    }
    const int dev = rf_glyph_device();
    static const bool timed = std::getenv("PWR_FF_GLYPH_TIME") != nullptr;   // (a test: each page's patch, how long)
    const auto t0 = std::chrono::steady_clock::now();
    struct Told { const Page* p; std::chrono::steady_clock::time_point t0; u32 w, h; ~Told() {
        if (p) std::fprintf(stderr, "glyphs: page %08x at %ux%u patched in %.1f ms\n", p->va, w, h, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()); } }
        told{timed ? &p : nullptr, t0, w, h};
    for (const Icon& icon : kIcons) {
        const u32 e = Glyph(p.font, icon.code);
        if (!e || static_cast<int>(rd8(e + 0x15) & 0x7f) != p.index) continue;
        float uv[4];
        for (int k = 0; k < 4; k++) { const u32 b = rd32(e + 4 * static_cast<u32>(k)); std::memcpy(&uv[k], &b, 4); }
        if (!(uv[2] > uv[0]) || !(uv[3] > uv[1]) || uv[0] < 0.f || uv[3] > 1.f) continue;
        const int x0 = static_cast<int>(std::lround(uv[0] * static_cast<float>(w))), x1 = static_cast<int>(std::lround(uv[2] * static_cast<float>(w)));
        const int y0 = static_cast<int>(std::lround(uv[1] * static_cast<float>(h))), y1 = static_cast<int>(std::lround(uv[3] * static_cast<float>(h)));
        const float cw = static_cast<float>(x1 - x0), ch = static_cast<float>(y1 - y0);
        const auto ti = std::chrono::steady_clock::now();
        struct IconTold { bool on; u32 code; int kind, cw, ch; std::chrono::steady_clock::time_point t; ~IconTold() {
            if (on) std::fprintf(stderr, "glyphs:   icon %04x (kind %d) %dx%d: %.1f ms\n", code, kind, cw, ch, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count()); } }
            icon_told{timed && w >= 1024, icon.code, static_cast<int>(icon.kind), x1 - x0, y1 - y0, ti};
        if (icon.kind == Solid) { if (cw >= 12.f && ch >= 12.f && x1 <= static_cast<int>(w) && y1 <= static_cast<int>(h)) PatchSolid(rgba, w, x0, y0, x1, y1, icon, dev); continue; }
        Art art;
        if (cw < 6.f || ch < 6.f || !Build(icon, dev, cw, ch, art)) continue;
        const float half = art.width * .5f;
        for (int y = 0; y < y1 - y0; y++) {
            uint8_t* row = rgba + static_cast<std::size_t>(y0 + y) * w * 4;   // (row 0 at v = 0: the glyphs' tops have the lower v)
            for (int x = 0; x < x1 - x0; x++) {
                const int cover = art.cover(static_cast<float>(x), static_cast<float>(y), half);
                uint8_t* px = row + static_cast<std::size_t>(x0 + x) * 4;
                px[0] = px[1] = px[2] = 255;
                px[3] = static_cast<uint8_t>(cover * 255 / 16);
            }
        }
    }
}
