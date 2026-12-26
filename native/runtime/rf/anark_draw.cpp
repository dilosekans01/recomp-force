// Federation Force's touch-screen movies drawn by the port from the game's own state (option B, 2026-11-24): each shown
// Anark element read from memory and turned into quads, which pica.c draws on the top screen with the game's textures.
// The game's draws of the touch screen are not used. Found from memory snapshots of the file select matched against the
// game's own draws of it (work/re: anark_vs_draws.py, anark_text.py, dd_parse.py), USA release:
//
//   render order  each movie's scene (slot +0) keeps its draw list: scene +4 points at the head of a ring of 0x40-byte
//                 render nodes linked by +0; an element's own node is its instance +0x20. Movies of render context
//                 0x1400008c (slot +0x5C) are drawn first, then the others (the footer of button hints), each in slot order.
//   shown         instance +0x10 bit 0x20 (shown with its parents); kind = record flags & 0x3F: 2 an image, 4 a text.
//   placement     instance +0x24: its world matrix, 4x4 column-major, in the touch screen's pixels from its middle, y up
//                 (orthographic: z only orders).
//   color         definition +0x44, +0x48, +0x4C: red, green, blue; instance +0x18: its opacity with its parents'.
//   image         a 100 x 100 quad around its origin (texture top-left at the element's top-left), its texture: the
//                 definition's +0x68 an id into the game's resource table (0x866288, by its low 16 bits) giving a texture
//                 record: +0x18 its size as register 0x082 takes it, +0x24 its data's physical address >> 3, +0x2C its
//                 format. Definition +0x60: 4 additive blending, 0 alpha blending.
//   text          definition +0x70 its string (UTF-16; or a string object whose first word points 12 bytes on, at its
//                 characters), +0x78 its font's resource id, +0x54 / +0x58 its box's width and height, +0x66 flags (bits
//                 0-1 the alignment: 0 left, 1 middle, 2 right; bits 2-3 vertical: 0 top, 1 middle, 2 bottom; 0x40 no
//                 wrapping). Laid out as the game's code does (0x2D1B20, 0x1C8200): the box's local space has y down.
//   font          ASCII glyph c at font + c * 0x18 - 0x264, others by a binary search of the u16 codes at font +0x78
//                 (+0x74 of them), glyph 0x80 + i at font[+0x7C] + i * 0x18. A glyph: u0, v0, u1, v1 (floats), then
//                 s8 its advance's adjustment, u8 its width + 1, u8 the line's height, u8 its top above the baseline,
//                 s8 an extra adjustment, u8 flags (0x80: kerned, 0x7F its texture page), u16 its code. The advance:
//                 font s16 +0x6A + adjustment + extra + kerning, the kerning pairs at font[+0x984] (+0x988 of them,
//                 8 bytes: key (next << 16 | this), value), used when the next glyph is kerned. Line height u16 +0x64,
//                 ascent u16 +0x66; the pages' texture ids at +0x08 (count +0x04).
#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "rf.h"
#include "cpu.h"
extern "C" {
#include "kernel.h"
#include "gpu.h"
uint32_t pica_texel(uint32_t addr, int fmt, int w, int x, int y);
int ff_hud_log_open(void);   // ff_screen.cpp
int rf_glyph_device(void);   // glyphs.cpp: the device the icons are for (MSR::ButtonGlyphs::Device)
}

namespace {

using u32 = std::uint32_t;

// The game's movie slots: its table begins at 0x865FF0 (0x865FEC points there), four before the nine at 0x866000 that
// were read alone until 2026-12-08 (the user's mission select: its "Hard Mode is now available" notice, a top-screen
// movie of the second render context, sits in the second of the four and was never seen). The nine keep their indices
// 0-8; the four are 9-12.
constexpr u32 kLayers = 0x866000, kLayerCount = 13, kLayersBefore = 0x865FF0;
inline u32 SlotAt(u32 i) { return i < 9 ? rd32(kLayers + 4 * i) : i < 13 ? rd32(kLayersBefore + 4 * (i - 9)) : 0; }
constexpr u32 kShownOnTouchScreen = 0x01010001u;
constexpr u32 kResources = 0x866288;
constexpr u32 kInstanceSize = 0xA4, kBlockHeader = 0x14;
constexpr u32 kMainContext = 0x1400008Cu;

// "Press B to Skip" (its variants: the briefings', cutscenes' and the debrief's)
constexpr uint32_t kSkipHints[] = {0x81CD580Eu, 0xBA23C8C4u, 0x772D29F0u};
bool SkipHint(uint32_t key) { return std::find(std::begin(kSkipHints), std::end(kSkipHints), key) != std::end(kSkipHints); }

bool Heap(u32 a) { return a >= 0x14000000u && a < 0x18000000u && k_region_state(a) != 0; }
// A slot's movie is drawn only while its holder (slot +0x10: the object that shows it, whose draw, 0x637584, renders the
// movie through 0x2B0EB0) has its own flag (+0x24) set: the slot's flags stay "shown" after its holder stopped drawing
// it (2026-12-10, the user's save at the loadout's briefing: the dialog frame's four black tiles at 85%, left over from
// an earlier screen, drawn by the port over the loadout as "dark boxes" the game never shows)
inline bool HolderDraws(u32 slot) {
    const u32 holder = rd32(slot + 0x10);
    return !Heap(holder) || rd8(holder + 0x24) != 0;
}
float F(u32 a) { const u32 b = rd32(a); float f; std::memcpy(&f, &b, 4); return std::isfinite(f) ? f : 0.f; }
int S8(u32 a) { return static_cast<std::int8_t>(rd8(a)); }
int S16(u32 a) { return static_cast<std::int16_t>(rd16(a)); }
u32 Resource(u32 id) { return rd32(kResources + (id & 0xffff) * 4); }

struct Element { u32 inst, parent, rec, def, flags, button, key; int layer; };
// a map by address (never 0) for the walks below: a table kept from one use to the next, cleared by counting up. The
// standard library's, made and freed an entry at a time for some hundred elements three times a frame, were most of the 2%
// of the Switch's GX thread and 7% of its main thread the walks took (2026-12-22)
class AddrMap {
public:
    struct Cell { u32 first = 0, use = 0; std::size_t second = 0; };
    void clear() { n = 0; if (!++now) { for (Cell& x : cells) x.use = 0; now = 1; } }
    bool emplace(u32 key, std::size_t value) {   // false: there already (as it was)
        if (cells.empty() || n * 2 >= cells.size()) grow();
        Cell& x = place(key);
        if (x.use == now) return false;
        x = Cell{key, now, value}; n++;
        return true;
    }
    const Cell* find(u32 key) { if (cells.empty()) return end(); const Cell& x = place(key); return x.use == now ? &x : end(); }
    static const Cell* end() { return nullptr; }
private:
    Cell& place(u32 key) {
        const std::size_t mask = cells.size() - 1;
        for (std::size_t i = (key * 0x9E3779B1u) >> 12 & mask;; i = (i + 1) & mask) if (cells[i].use != now || cells[i].first == key) return cells[i];
    }
    void grow() {
        std::vector<Cell> old(cells.empty() ? 1024 : cells.size() * 2);
        old.swap(cells);
        for (const Cell& x : old) if (x.use == now) place(x.first) = x;
    }
    std::vector<Cell> cells; u32 now = 1; std::size_t n = 0;
};

// every element of a movie (depth-first), with the nearest symbol (0xC7) above it
// Each instance once (2026-12-08, the user's MODs screen with 65 MODs: with the cursor on the equipped slots, two of the
// grid's small pip images each listed the other as a child, the walk went round them to its 6000 elements, and the
// equipped slots and the grid's first cells, later in its order, were never reached: not drawn)
void Walk(u32 root, int layer, std::vector<Element>& out) {
    struct Item { u32 inst, parent, button; };
    thread_local std::vector<Item> stack;
    thread_local AddrMap seen;
    seen.clear(); stack.clear(); stack.push_back({root, 0, 0});
    while (!stack.empty() && out.size() < 6000) {
        const Item it = stack.back(); stack.pop_back();
        if (!Heap(it.inst) || !seen.emplace(it.inst, 0)) continue;
        const u32 rec = rd32(it.inst);
        if (!Heap(rec) || rd32(rec + 4) != it.inst) continue;
        Element e{};
        e.inst = it.inst; e.parent = it.parent; e.rec = rec; e.def = rd32(rec + 8); e.flags = rd32(rec); e.layer = layer;
        e.button = (e.flags & 0xff) == 0xC7 ? it.inst : it.button;
        e.key = (e.flags & 0x3f) == 4 && Heap(e.def) ? rd32(e.def + 0x60) : 0;
        out.push_back(e);
        const u32 block = rd32(it.inst + 4);
        if ((e.flags & 0x3f) == 4 || !Heap(block)) continue;   // (a text's +4 is its text state, not children)
        u32 kids[64]; int nk = 0;
        for (u32 k = 0; k < 64; k++) {
            const u32 child = block + kBlockHeader + kInstanceSize * k;
            if (!Heap(child)) break;
            const u32 crec = rd32(child);
            if (!Heap(crec) || rd32(crec + 4) != child) break;
            kids[nk++] = child;
        }
        for (int k = nk - 1; k >= 0; k--) stack.push_back({kids[k], it.inst, e.button});
    }
}

struct Texture { u32 tex, dim, fmt; float w, h; bool ok; };
Texture TextureOf(u32 id) {
    Texture t{};
    if (!id) return t;
    const u32 r = Resource(id);
    if (!Heap(r)) return t;
    t.dim = rd32(r + 0x18); t.tex = rd32(r + 0x24); t.fmt = rd32(r + 0x2C) & 0xf;
    t.w = static_cast<float>((t.dim >> 16) & 0x7ff); t.h = static_cast<float>(t.dim & 0x7ff);
    t.ok = t.tex && t.w > 0.f && t.h > 0.f;
    return t;
}

// half the screen's width: the touch screen's 160, the top screen's 200 (ff_anark_top_quads); and the top screen's
// perspective: its movies are seen through a camera of 40 degrees up and down (120 / tan 20 = 329.7: a point at depth w
// lands at its x, y times 329.7 / w, measured 2026-12-03 from the main menu's description band, depth 295, against the
// game's draw of it), the touch screen's flat (0)
thread_local float half_w = 160.f, persp_f = 0.f;
void Corner(const float m[16], float x, float y, float& bx, float& by) {
    float wx = m[0] * x + m[4] * y + m[12], wy = m[1] * x + m[5] * y + m[13];
    if (persp_f > 0.f) {
        const float w = -(m[2] * x + m[6] * y + m[14]);
        if (w > 1.f) { wx *= persp_f / w; wy *= persp_f / w; }
    }
    bx = 120.f + wy; by = half_w - wx;   // the screen's projection (c0 = y / 120, c1 = -x / half_w)
}

void Matrix(u32 inst, float m[16]) { for (int i = 0; i < 16; i++) m[i] = F(inst + 0x24 + 4 * i); }

void Base(const Element& e, RfAnarkQuad& q) {
    q.inst = e.inst; q.button = e.button; q.key = e.key; q.kind = static_cast<int>(e.flags & 0x3f); q.layer = e.layer;
    q.rgba[0] = F(e.def + 0x44); q.rgba[1] = F(e.def + 0x48); q.rgba[2] = F(e.def + 0x4C);
    q.rgba[3] = std::clamp(F(e.inst + 0x18), 0.f, 1.f);
}

void Image(const Element& e, std::vector<RfAnarkQuad>& out) {
    const Texture t = TextureOf(rd32(e.def + 0x68));
    if (!t.ok) return;
    RfAnarkQuad q{};
    Base(e, q);
    if (!(q.rgba[3] > 0.f)) return;
    q.tex = t.tex; q.dim = t.dim; q.fmt = t.fmt; q.additive = rd32(e.def + 0x60) == 4;
    float m[16]; Matrix(e.inst, m);
    static const float cx[4] = {-50.f, -50.f, 50.f, 50.f}, cy[4] = {50.f, -50.f, -50.f, 50.f};
    static const float cu[4] = {0.f, 0.f, 1.f, 1.f}, cv[4] = {0.f, 1.f, 1.f, 0.f};
    for (int k = 0; k < 4; k++) { Corner(m, cx[k], cy[k], q.bx[k], q.by[k]); q.u[k] = cu[k]; q.v[k] = cv[k]; }
    out.push_back(q);
}

// the characters of a text's string (at most kTextMax: the Japanese ones, with their readings, pass 1800)
constexpr int kTextMax = 2048;
int TextChars(u32 p, std::uint16_t* c, int max) {
    if (!Heap(p)) return 0;
    if (rd32(p) == p + 12) p += 12;   // a string object: its characters follow it
    int n = 0;
    while (n < max) { const std::uint16_t ch = static_cast<std::uint16_t>(rd16(p + 2 * static_cast<u32>(n))); if (!ch) break; c[n++] = ch; }
    return n;
}

struct Font {
    u32 at = 0;
    int spacing = 0, line = 0, ascent = 0;
    u32 glyph(std::uint16_t c, u32* index) const {   // its entry (0 if none) and index
        if (c <= 0x7f) { *index = c; return at + c * 0x18u - 0x264u; }
        const u32 n = rd32(at + 0x74), codes = rd32(at + 0x78);
        if (!Heap(codes) || n > 4096) return 0;
        u32 lo = 0, hi = n;
        while (lo < hi) { const u32 mid = (lo + hi) / 2; const u32 v = rd16(codes + 2 * mid); if (v < c) lo = mid + 1; else hi = mid; }
        if (lo >= n || rd16(codes + 2 * lo) != c) return 0;
        *index = 0x80 + lo;
        return rd32(at + 0x7C) + lo * 0x18u;
    }
    int kern(u32 cur, u32 next) const {
        const u32 pairs = rd32(at + 0x984), n = rd32(at + 0x988);
        if (!Heap(pairs) || n > 65536) return 0;
        const u32 key = next << 16 | cur;
        u32 lo = 0, hi = n;
        while (lo < hi) { const u32 mid = (lo + hi) / 2; if (rd32(pairs + 8 * mid) < key) lo = mid + 1; else hi = mid; }
        return lo < n && rd32(pairs + 8 * lo) == key ? static_cast<int>(rd32(pairs + 8 * lo + 4)) : 0;
    }
};

// a text element's string laid out as the game does; or another string in its font, color and place (nowrap: one line)
void TextWith(const Element& e, const std::uint16_t* chars, int nc, bool nowrap, std::vector<RfAnarkQuad>& out, float alpha = -1.f, u32 font_id = 0);
void Text(const Element& e, std::vector<RfAnarkQuad>& out) {
    std::uint16_t chars[kTextMax];
    const int nc = TextChars(rd32(e.def + 0x70), chars, kTextMax);
    TextWith(e, chars, nc, false, out);
}
// (set while a text is laid out flat for the port's card, ff_anark_flat_text: its place, and its box's width for its lines,
// the string's own line breaks taken as spaces)
struct Flat { float m[16], width; };
thread_local const Flat* flat = nullptr;
void TextWith(const Element& e, const std::uint16_t* chars, int nc, bool nowrap, std::vector<RfAnarkQuad>& out, float alpha, u32 font_id) {
    if (!nc) return;
    {   // PWR_FF_ANARK_TEXT=1 (a test): each text's characters once (its codes beyond printable ASCII in hex)
        static int on = -1; if (on < 0) on = std::getenv("PWR_FF_ANARK_TEXT") != nullptr;
        thread_local std::vector<u32> seen;
        if (on && std::find(seen.begin(), seen.end(), e.inst ^ chars[0] ^ static_cast<u32>(nc) << 20) == seen.end() && seen.size() < 400) {
            seen.push_back(e.inst ^ chars[0] ^ static_cast<u32>(nc) << 20);
            std::string t;
            for (int i = 0; i < nc; i++) { char b[12]; if (chars[i] >= 32 && chars[i] < 127) { b[0] = static_cast<char>(chars[i]); b[1] = 0; } else std::snprintf(b, sizeof b, "<%04x>", chars[i]); t += b; }
            // (its box, its font's line, and how large a unit of it is on the screen)
            float m[16]; Matrix(e.inst, m);
            const float size = std::hypot(m[0], m[1]) * (persp_f > 0.f && m[14] < -1.f ? persp_f / -m[14] : 1.f);
            const u32 font = Resource(font_id ? font_id : rd32(e.def + 0x78));
            std::fprintf(stderr, "anark: text %08x key %08x flags %04x box %.0f x %.0f line %d size %.3f: %s\n", e.inst, e.key, rd16(e.def + 0x66), F(e.def + 0x54), F(e.def + 0x58), Heap(font) ? rd16(font + 0x64) : 0, size, t.c_str());
        }
    }
    Font f; f.at = Resource(font_id ? font_id : rd32(e.def + 0x78));   // (font_id: another element's font, in this one's place)
    if (!Heap(f.at) || !Heap(f.at + 0x988)) return;
    f.spacing = S16(f.at + 0x6A); f.line = rd16(f.at + 0x64); f.ascent = rd16(f.at + 0x66);
    // (a font's own size: 1 for the Western ones; the Japanese are one drawing, the small font's 0.5)
    auto font_scale = [](u32 at) { const float s = F(at + 0x88); return s > .05f && s < 8.f ? s : 1.f; };
    const float fs = font_scale(f.at);
    struct Pages { u32 n; Texture tex[RF_FONT_PAGES]; };
    auto pages_of = [](u32 at) {
        Pages p; p.n = std::min<u32>(rd32(at + 4), RF_FONT_PAGES);
        for (u32 k = 0; k < p.n; k++) p.tex[k] = TextureOf(rd32(at + 8 + 4 * k));
        return p;
    };
    const Pages page = pages_of(f.at);
    RfAnarkQuad base{};
    Base(e, base);
    if (alpha >= 0.f) base.rgba[3] = alpha;   // (the port's words in a hidden element's font)
    if (!(base.rgba[3] > 0.f)) return;
    const float W = flat ? flat->width : F(e.def + 0x54), H = F(e.def + 0x58);
    const u32 flags = flat ? 1u : rd16(e.def + 0x66);   // (flat: each line in the middle, from the top)
    const int align = static_cast<int>(flags & 3), valign = static_cast<int>((flags >> 2) & 3);
    const bool wrap = !(flags & 0x40) && !nowrap, no_readings = flags & 0x200;   // (0x200: as the mission list's)
    // The string's markup (the game's text tags): {p} a new line; {clr:RRGGBB}..{/clr} a color; {ts:S}..{/ts} a size;
    // {vs:N}..{/vs} the lines' spacing (the font's own without one); {rb}..{/rb}{rt}..{/rt} a word and its reading over it (the Japanese
    // text's); others ({tp:..} the typewriter's pace, {sys}, {0} slots the game fills before) left out.
    struct G { u32 entry, index; float adv, scale, vs; std::uint16_t ch; bool tinted; float rgb[3]; };
    std::vector<G> g;
    struct Reading { int first, end; std::vector<std::uint16_t> ch; };
    std::vector<Reading> readings;
    {
        std::vector<float> scales{fs}, spacings{static_cast<float>(S16(f.at + 0x6C))};   // (the font's own spacing: 0 in the Western ones)
        int word = -1; bool reading = false;
        std::vector<std::array<float, 3>> colors;
        for (int i = 0; i < nc; i++) {
            if (chars[i] == '{') {
                int j = i + 1; std::string tag;
                while (j < nc && j - i <= 24 && chars[j] != '}' && chars[j] >= 32 && chars[j] < 127) tag += static_cast<char>(chars[j++]);
                if (j < nc && chars[j] == '}') {
                    auto num = [&](std::size_t at) { return static_cast<float>(std::atof(tag.c_str() + at)); };
                    if (tag == "p" && flat) {
                        G c{0, 0, 0.f, scales.back(), spacings.back(), 32, false, {}};
                        c.entry = f.glyph(32, &c.index);
                        if (!g.empty() && g.back().ch != 32) g.push_back(c);
                    }
                    else if (tag == "p") g.push_back({0, 0, 0.f, scales.back(), spacings.back(), 10, false, {}});
                    else if (tag.rfind("clr:", 0) == 0) {
                        const unsigned long v = std::strtoul(tag.c_str() + 4, nullptr, 16);
                        colors.push_back({static_cast<float>((v >> 16) & 0xff) / 255.f, static_cast<float>((v >> 8) & 0xff) / 255.f, static_cast<float>(v & 0xff) / 255.f});
                    }
                    else if (tag == "/clr") { if (!colors.empty()) colors.pop_back(); }
                    else if (tag.rfind("ts:", 0) == 0) scales.push_back(fs * std::clamp(num(3), .1f, 8.f));
                    else if (tag == "/ts") { if (scales.size() > 1) scales.pop_back(); }
                    else if (tag.rfind("vs:", 0) == 0) spacings.push_back(num(3));
                    else if (tag == "/vs") { if (spacings.size() > 1) spacings.pop_back(); }
                    else if (tag == "rb") word = static_cast<int>(g.size());
                    else if (tag == "/rb") { if (word >= 0 && static_cast<int>(g.size()) > word) readings.push_back({word, static_cast<int>(g.size()), {}}); word = -1; }
                    else if (tag == "rt") reading = true;
                    else if (tag == "/rt") reading = false;
                    i = j;
                    continue;
                }
            }
            if (reading) {
                if (!readings.empty() && !no_readings) readings.back().ch.push_back(chars[i]);
                continue;
            }
            G c{0, 0, 0.f, scales.back(), spacings.back(), flat && chars[i] == 10 ? static_cast<std::uint16_t>(32) : chars[i], !colors.empty(), {}};
            if (c.tinted) for (int k = 0; k < 3; k++) c.rgb[k] = colors.back()[static_cast<std::size_t>(k)];
            if (c.ch != 10) { c.entry = f.glyph(c.ch, &c.index); if (!c.entry) c.entry = f.glyph('?', &c.index); }
            g.push_back(c);
        }
    }
    const int ng = static_cast<int>(g.size());
    for (int i = 0; i < ng; i++) {
        G& c = g[static_cast<std::size_t>(i)];
        if (!c.entry) continue;
        int adv = f.spacing + S8(c.entry + 0x10) + S8(c.entry + 0x14);
        if (i + 1 < ng && g[static_cast<std::size_t>(i) + 1].entry && (rd8(g[static_cast<std::size_t>(i) + 1].entry + 0x15) & 0x80))
            adv += f.kern(c.index, g[static_cast<std::size_t>(i) + 1].index);
        c.adv = static_cast<float>(adv) * c.scale;
    }
    // lines: at new lines, and (wrapping) before a word that would end past the box's width
    std::vector<std::pair<int, int>> lines;   // [first, end)
    {
        int start = 0, last_space = -1; float pen = 0.f;
        for (int i = 0; i < ng; i++) {
            if (g[static_cast<std::size_t>(i)].ch == 10) { lines.push_back({start, i}); start = i + 1; pen = 0.f; last_space = -1; continue; }
            if (g[static_cast<std::size_t>(i)].ch == 32) last_space = i;
            pen += g[static_cast<std::size_t>(i)].adv;
            if (wrap && W > 0.f && pen > W && last_space > start) {
                lines.push_back({start, last_space});
                start = last_space + 1; last_space = -1; pen = 0.f;
                for (int k = start; k <= i; k++) pen += g[static_cast<std::size_t>(k)].adv;
            }
        }
        lines.push_back({start, ng});
    }
    // each line's height: the font's line times its largest size, plus its spacing
    std::vector<float> line_h(lines.size());
    float total_h = 0.f;
    for (std::size_t L = 0; L < lines.size(); L++) {
        float sc = 0.f, vs = 0.f;
        for (int i = lines[L].first; i < lines[L].second; i++) { sc = std::max(sc, g[static_cast<std::size_t>(i)].scale); vs = g[static_cast<std::size_t>(i)].vs; }
        if (sc <= 0.f) sc = fs;
        line_h[L] = (static_cast<float>(f.line) + (L + 1 < lines.size() ? vs : 0.f)) * sc;
        total_h += line_h[L];
    }
    float top = 0.f;
    if (valign == 1) top = std::round((H - total_h) * 0.5f);
    else if (valign == 2) top = std::floor(H - total_h);
    float m[16]; Matrix(e.inst, m);
    if (flat) std::memcpy(m, flat->m, sizeof m);
    // the font the game keeps for readings (0x816898), and their size in this text
    Font rf; Pages own{}; float rs = 0.f;
    if (!readings.empty() && !no_readings) {
        rf.at = rd32(0x816898u);
        if (!Heap(rf.at) || !Heap(rf.at + 0x988)) rf.at = f.at;
        const float part = F(e.def + 0x7C);
        if (part > .05f && part < 8.f) { rs = font_scale(rf.at) * part; own = pages_of(rf.at); }
    }
    float y = top;
    for (std::size_t L = 0; L < lines.size(); L++) {
        float T = 0.f, sc = 0.f;
        for (int i = lines[L].first; i < lines[L].second; i++) { T += g[static_cast<std::size_t>(i)].adv; sc = std::max(sc, g[static_cast<std::size_t>(i)].scale); }
        if (sc <= 0.f) sc = fs;
        float x = 0.f;
        if (align == 1) x = static_cast<float>(static_cast<int>(W - T) >> 1);
        else if (align == 2) x = static_cast<float>(static_cast<int>(W - T));
        const float baseline = y + static_cast<float>(f.ascent) * sc;
        // one glyph of a font at the pen: its picture starts its own offset (+0x14) from there
        auto glyph = [&](const Pages& p, u32 entry, float pen, float base_y, float scale, const G& c, std::uint16_t ch) {
            const u32 pg = rd8(entry + 0x15) & 0x7f;
            const float u0 = F(entry), v0 = F(entry + 4), u1 = F(entry + 8), v1 = F(entry + 12);
            if (pg >= p.n || !p.tex[pg].ok || !(u1 > u0) || !(v1 > v0)) return;
            RfAnarkQuad q = base;
            if (c.tinted) for (int k = 0; k < 3; k++) q.rgba[k] = c.rgb[k];
            q.tex = p.tex[pg].tex; q.dim = p.tex[pg].dim; q.fmt = p.tex[pg].fmt; q.additive = 0;
            q.ch = ch;
            const float x0 = pen + static_cast<float>(S8(entry + 0x14)) * scale, x1 = x0 + (u1 - u0) * p.tex[pg].w * scale;
            const float y0 = base_y - static_cast<float>(rd8(entry + 0x13)) * scale, y1 = y0 + (v1 - v0) * p.tex[pg].h * scale;
            const float lx[4] = {x0, x0, x1, x1}, ly[4] = {y0, y1, y1, y0};
            const float lu[4] = {u0, u0, u1, u1}, lv[4] = {v0, v1, v1, v0};
            for (int k = 0; k < 4; k++) { Corner(m, lx[k], ly[k], q.bx[k], q.by[k]); q.u[k] = lu[k]; q.v[k] = lv[k]; }
            out.push_back(q);
        };
        for (int i = lines[L].first; i < lines[L].second; i++) {
            const G& c = g[static_cast<std::size_t>(i)];
            for (const Reading& r : readings) {
                if (r.first != i || r.ch.empty() || !c.entry || !(rs > 0.f)) continue;
                // its reading, as the game does (0x2D28C0..0x2D35C8): in the middle of the word from where its first picture
                // starts, a line of the readings' font over the word's line
                float word = 0.f, wide = 0.f;
                for (int k = r.first; k < std::min(r.end, lines[L].second); k++) word += g[static_cast<std::size_t>(k)].adv;
                std::vector<u32> entries; u32 at = 0;
                for (const std::uint16_t ch : r.ch) {
                    u32 en = rf.glyph(ch, &at);
                    if (!en) en = rf.glyph('?', &at);
                    entries.push_back(en);
                    if (en) wide += static_cast<float>(S16(rf.at + 0x6A) + S8(en + 0x10) + S8(en + 0x14)) * rs;
                }
                float pen = x + static_cast<float>(S8(c.entry + 0x14)) * c.scale + (word - wide) * .5f;
                const float over = baseline - fs * static_cast<float>(f.ascent + rd16(rf.at + 0x64)) + rs * static_cast<float>(rd16(rf.at + 0x66));
                for (std::size_t k = 0; k < entries.size(); k++) {
                    if (!entries[k]) continue;
                    glyph(own, entries[k], pen, over, rs, c, r.ch[k]);
                    pen += static_cast<float>(S16(rf.at + 0x6A) + S8(entries[k] + 0x10) + S8(entries[k] + 0x14)) * rs;
                }
            }
            if (c.entry) glyph(page, c.entry, x, baseline, c.scale, c, c.ch);
            x += c.adv;
        }
        y += line_h[L];
    }
}

// The port's own words in the game's language, the game's own where it has them (Europe's Spanish says some otherwise).
// The icons (\u02A3 X, \u0279 L, \u0287 R, \u0460 ZR) are the game's characters for its buttons; #: the button's name
struct PortWords { const char16_t *mods, *messages, *ready, *stats, *teams; };
const PortWords& Words() {
    static constexpr PortWords
        en{u"MODs \u02A3", u"Messages \u0279", u"READY \u0287", u"Hold \u0460 for stats", u"Hold # for teams"},
        fr{u"MOD \u02A3", u"Messages \u0279", u"PR\u00CAT \u0287", u"Maintenez \u0460 : stats", u"Maintenez # : \u00E9quipes"},
        de{u"MODs \u02A3", u"Nachrichten \u0279", u"BEREIT \u0287", u"\u0460 halten: Statistik", u"# halten: Teams"},
        it{u"MOD \u02A3", u"Messaggi \u0279", u"OK \u0287", u"Tieni premuto \u0460: statistiche", u"Tieni premuto #: squadre"},
        es{u"MODs \u02A3", u"Mensajes \u0279", u"LISTO \u0287", u"Mantener \u0460: estad\u00EDsticas", u"Mantener #: equipos"},
        es_europe{u"Mejoras \u02A3", u"Mensajes \u0279", u"A PUNTO \u0287", u"Mantener \u0460: estad\u00EDsticas", u"Mantener #: equipos"},
        // (characters the Japanese release's font has: 1,045 of them)
        ja{u"チップ \u02A3", u"メッセージ \u0279", u"出撃 \u0287", u"\u0460長押しで成績を表示", u"# 長押しでチーム表示"};
    switch (rf_settings_language()) {
    case 0: return ja;
    case 2: return fr;
    case 3: return de;
    case 4: return it;
    case 5: return rf_settings_region() == 2 ? es_europe : es;
    default: return en;
    }
}
// One line of the port's own words where a text element is (its place and size: ff_screen.cpp moves them), in its font
// or another's (font_id), white as the game's descriptions, under the key a layout knows them by
void PortLine(const Element& e, u32 font_id, const char16_t* s, u32 key, std::vector<RfAnarkQuad>& out, const float* rgb = nullptr) {
    int n = 0; while (s[n]) n++;
    ff_glyph_font_used(Resource(font_id ? font_id : rd32(e.def + 0x78)));   // (its icons drawn as the device's: the font's pages known)
    const std::size_t from = out.size();
    TextWith(e, reinterpret_cast<const std::uint16_t*>(s), n, true, out, 1.f, font_id);
    for (std::size_t i = from; i < out.size(); i++) {
        out[i].key = key; out[i].button = 0;
        out[i].rgba[0] = rgb ? rgb[0] : .918f; out[i].rgba[1] = rgb ? rgb[1] : .98f; out[i].rgba[2] = rgb ? rgb[2] : 1.f; out[i].rgba[3] = 1.f;
    }
}

}  // namespace

extern "C" uint32_t ff_text_hash(uint32_t text, uint32_t n) {
    std::uint32_t h = 2166136261u;
    for (u32 i = 0; i < n; i++) { const std::uint32_t c = rd16(text + 2u * i); h = (h ^ (c & 0xFF)) * 16777619u; h = (h ^ (c >> 8)) * 16777619u; }
    return h;
}
extern "C" int ff_anark_skip_hint(uint32_t key) { return SkipHint(key) ? 1 : 0; }
// PWR_FF_ANARK_SLOTS=1 (ff_screen.cpp's log, once a second): every movie slot, its flags and render context, and the
// texts it shows (finding the top screen's own text boxes)
extern "C" void ff_anark_log_slots(void) {
    if (!g_mem) return;   // (the launcher draws through ff_compose before the game's memory exists)
    // (written only when it changed: the log caps repeated lines)
    std::string out; char line[256];
    for (u32 i = 0; i < kLayerCount; i++) {
        const u32 slot = SlotAt(i);
        if (!Heap(slot)) continue;
        const u32 scene = rd32(slot);
        std::snprintf(line, sizeof line, "anark slot %u: flags %08x context %08x\n", i, rd32(slot + 0x58), rd32(slot + 0x5C)); out += line;
        if (!Heap(scene)) continue;
        std::vector<Element> els;
        Walk(rd32(scene + 0xC), static_cast<int>(i), els);
        int shown = 0;
        for (const Element& e : els) {
            static const bool all = std::getenv("PWR_FF_ANARK_SLOTS") && std::getenv("PWR_FF_ANARK_SLOTS")[0] == '2';   // (2: hidden ones too)
            const bool hidden = !(rd32(e.inst + 0x10) & 0x20);
            if ((hidden && !all) || !Heap(e.def) || (e.flags & 0x3f) != 4) continue;
            std::uint16_t c[64]; const int n = TextChars(rd32(e.def + 0x70), c, 63);
            char str[64]; for (int k = 0; k < n; k++) str[k] = c[k] >= 32 && c[k] < 127 ? static_cast<char>(c[k]) : '?'; str[n] = 0;
            float m[16]; Matrix(e.inst, m);
            std::snprintf(line, sizeof line, "anark slot %u:   text key %08x button %08x at %.0f %.0f %.0f \"%s\"%s %08x\n", i, e.key, e.button, m[12], m[13], m[14], str, hidden ? " (hidden)" : "", rd32(e.inst + 0x10)); out += line;
            if (++shown >= 40) break;
        }
    }
    static std::string last;
    if (out != last) { last = out; std::fputs(out.c_str(), stderr); }
}
// Set Preset's messages (2026-12-04, the user: "we should be able to display all the messages at once"): its four
// columns of four, two on the touch screen; the game scrolls them two at a time and stops drawing (and moving) the two
// past the screen's left edge. Each row as last drawn (its picture, its text, the d-pad marker of a message on the pad)
// is kept, with its place across the list relative to the others (the list moves as one); a row the game hides is drawn
// from that, where it would be. ff_screen.cpp then holds the whole list still in the view's middle. A marker a row on
// screen now shows (the same arm of the pad) is not drawn on a kept one: a message moved to that arm.
namespace {
constexpr u32 kPresetTitle = 0x23A65086u;   // "Select Messages"
// (and the lobby's Message Options, Y in the lobby (2026-12-09, the user: "the messages should appear like they did in
// the other messages work we did"): the same screen of the game's with the messages to send, keys F3F9CDxx, no title,
// a Back (67A40957) for its OK)
constexpr u32 kLobbyMessagesBack = 0x67A40957u;
// (and the loadout's, its chat button (2026-12-10): the same screen, its messages keyed C54748xx)
bool LobbyMessageKey(u32 key) { return (key & 0xFFFFFF00u) == 0xF3F9CD00u || (key & 0xFFFFFF00u) == 0xC5474800u; }
// (Set Preset's own: the campaign's messages, and Blast Ball's, "Hello." to "GOAL!" (2026-12-14, the user of Blast Ball's
// Customize: "make it look like the others", "and work like the others"))
bool SetPresetKey(u32 key) { return (key & 0xFFFFFF00u) == 0xB2EC5B00u || (key & 0xFFFFFF00u) == 0x10FD3900u; }
bool PresetRowKey(u32 key) { return SetPresetKey(key) || LobbyMessageKey(key); }
thread_local double lobby_messages_seen;                         // (when a lobby message row was last drawn by the game)
struct PresetRow { std::vector<RfAnarkQuad> q; float anchor; u32 marker; float arm[2]; };
// (per thread, like the quads they fill: both the GX thread (pica.c, the menus drawn) and the presenting one (ff_screen.cpp,
// the screen's state) run this. Shared, the two replaced the same rows' vectors at once: a block freed twice, the heap
// corruption that closed the game on Set Preset, 2026-12-03)
thread_local std::unordered_map<u32, PresetRow> preset_rows;    // (by the message's key)
thread_local std::unordered_map<u32, float> preset_place;       // (its place across the list: the text's start, relative)
struct PresetCursor { u32 key = 0; std::vector<RfAnarkQuad> q; float anchor = 0.f; };
thread_local PresetCursor preset_cursor;                         // (the cursor's row as last at rest)
thread_local float preset_base;                                  // (place - drawn place, as last seen)
thread_local bool preset_based;
thread_local double preset_turning;                              // (until when the game is turning its page)
thread_local double preset_seen;                                 // (when Set Preset was last on)
thread_local double preset_cursor_seen;                          // (when the game's cursor last showed)
void Box4(const RfAnarkQuad& a, float b[4]) {
    b[0] = std::min({a.bx[0], a.bx[1], a.bx[2], a.bx[3]}); b[1] = std::min({a.by[0], a.by[1], a.by[2], a.by[3]});
    b[2] = std::max({a.bx[0], a.bx[1], a.bx[2], a.bx[3]}); b[3] = std::max({a.by[0], a.by[1], a.by[2], a.by[3]});
}
void PresetFill(std::vector<RfAnarkQuad>& quads, std::size_t from, std::size_t max) {
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    bool on = false, lobby_rows = false, lobby_back = false;
    for (std::size_t i = from; i < quads.size() && !on; i++) {
        if (quads[i].kind != 4) continue;
        on = quads[i].key == kPresetTitle;
        lobby_rows |= LobbyMessageKey(quads[i].key);
        lobby_back |= quads[i].key == kLobbyMessagesBack;
    }
    // (the lobby's: while its rows show, and through a page turn's frames without any while its Back stays)
    if (lobby_rows) lobby_messages_seen = now;
    on |= lobby_rows || (lobby_back && now - lobby_messages_seen < .5);
    if (!on) return;
    if (now - preset_seen > 1.) {   // (a new visit: nothing kept from the last, its markers may have changed since)
        preset_rows.clear(); preset_place.clear(); preset_cursor = PresetCursor{}; preset_based = false; preset_turning = 0.;
    }
    preset_seen = now;
    struct Live { u32 key, button; float anchor; float box[4]; bool pic, selected; float alpha; };
    std::vector<Live> live;
    for (std::size_t i = from; i < quads.size(); i++) {
        const RfAnarkQuad& a = quads[i];
        if (a.kind != 4 || !PresetRowKey(a.key) || !a.button) continue;
        float b[4]; Box4(a, b);
        Live* l = nullptr;
        for (Live& e : live) if (e.key == a.key) { l = &e; break; }
        if (!l) { live.push_back({a.key, a.button, -1e9f, {}, false, false, 0.f}); l = &live.back(); }
        l->anchor = std::max(l->anchor, b[3]);   // (the text's start: the rows' texts begin alike)
        l->alpha = std::max(l->alpha, a.rgba[3]);
    }
    static const bool trace = std::getenv("PWR_FF_PRESET_TRACE") != nullptr;   // (a test: each frame's rows)
    if (trace) {
        std::string t; char b[96];
        static std::atomic<int> threads{0}; thread_local const int thread = threads++;
        std::snprintf(b, sizeof b, "preset: t%d %zu quads, %zu rows live:", thread, quads.size() - from, live.size()); t += b;
        for (const Live& l : live) {
            int pics = 0; float pa = 0.f, tc = 0.f;
            for (std::size_t i = from; i < quads.size(); i++) {
                if (quads[i].button != l.button) continue;
                if (quads[i].kind == 2) { pics++; pa = std::max(pa, quads[i].rgba[3]); }
                else tc = std::max(tc, quads[i].rgba[0]);
            }
            std::snprintf(b, sizeof b, " %02x a%.2f c%.2f p%d/%.2f@%.0f", l.key & 0xFF, l.alpha, tc, pics, pa, l.anchor); t += b;
        }
        int other = 0; float oa = 0.f;   // (pictures of no row: the pad's markers and the rest)
        for (std::size_t i = from; i < quads.size(); i++) {
            bool row = false; for (const Live& l : live) row |= quads[i].button == l.button;
            if (!row && quads[i].kind == 2) { other++; oa = std::max(oa, quads[i].rgba[3]); }
        }
        std::snprintf(b, sizeof b, "; %d other pictures (up to %.2f), %zu rows kept\n", other, oa, preset_rows.size()); t += b;
        std::fputs(t.c_str(), stderr);
    }
    // The game's page change (2026-12-06, the user's clip of moving the cursor between the middle columns: "the game
    // jumps/flashes. This should be smooth"): it slides the two columns shown out while fading them, draws no row at all
    // for a frame or two, then slides the other two in (measured at 60 FPS: 11 frames, then 2 more before its cursor
    // shows; the last frames of the slide come back to .6 and over while still moving, and a frame read while it moves
    // its rows can hold some old places and some new). A row is at rest when not faded below .6 (the columns off its
    // screen rest at .68). While any is not, and a little after, every row is drawn from its copy kept at rest, at its
    // place as last known, and the cursor from its own copy on the row it was on: the list in its box does not change at
    // all while the game turns its page; the game's cursor shows on its new row once the page is still.
    std::vector<u32> row_buttons;
    for (Live& l : live) {
        row_buttons.push_back(l.button);
        int pics = 0;
        for (std::size_t i = from; i < quads.size(); i++) {
            if (quads[i].button != l.button || quads[i].kind != 2) continue;
            if (!pics++) { Box4(quads[i], l.box); l.pic = true; }   // (its picture first: the row)
        }
        l.selected = pics > 1;   // (the cursor's brackets and glow)
    }
    bool moving = live.empty(), cursor_at_rest = false;
    for (const Live& l : live) { moving |= l.alpha < .6f; cursor_at_rest |= l.selected && l.alpha >= .6f; }
    if (moving) preset_turning = now + .12;
    else if (cursor_at_rest) preset_turning = 0.;   // (over once the game shows its cursor again, every row at rest)
    const bool turning = now < preset_turning;
    // the places across the list, from the rows at rest drawn now (those already placed fix the rest: their offsets'
    // median); while the page turns, as they were last
    if (!turning || !preset_based) {
        std::vector<float> offs;
        for (const Live& l : live) {
            if (l.alpha < .6f) continue;
            const auto it = preset_place.find(l.key);
            if (it != preset_place.end()) offs.push_back(it->second - l.anchor);
        }
        if (!offs.empty()) {
            std::nth_element(offs.begin(), offs.begin() + static_cast<std::ptrdiff_t>(offs.size() / 2), offs.end());
            preset_base = offs[offs.size() / 2]; preset_based = true;
        } else if (!preset_based) {
            for (const Live& l : live) if (l.alpha >= .6f) { preset_base = -l.anchor; preset_based = true; break; }
        }
        if (preset_based) for (const Live& l : live) if (l.alpha >= .6f) preset_place[l.key] = l.anchor + preset_base;
    }
    if (!preset_based) return;   // (the screen fading in the first time: as the game draws it)
    // the pad's markers: other symbols inside a row's picture (a dark disc, the cross, the lit arm)
    struct Marker { u32 button; float arm[2]; std::size_t row; };   // (the cursor's row shows one too: the arm being set)
    std::vector<Marker> markers;
    for (std::size_t i = from; i < quads.size(); i++) {
        const RfAnarkQuad& a = quads[i];
        if (a.kind != 2 || !a.button || std::find(row_buttons.begin(), row_buttons.end(), a.button) != row_buttons.end()) continue;
        bool seen = false; for (const Marker& m : markers) seen |= m.button == a.button;
        if (seen) continue;
        float b[4]; Box4(a, b);
        const float cx = (b[0] + b[2]) * .5f, cy = (b[1] + b[3]) * .5f;
        for (std::size_t r = 0; r < live.size(); r++)
            if (live[r].pic && cx > live[r].box[0] && cx < live[r].box[2] && cy > live[r].box[1] && cy < live[r].box[3]) {
                // which arm: its smallest piece's middle from its largest's
                float big = -1.f, small = 1e9f, bc[2] = {}, sc[2] = {};
                for (std::size_t j = from; j < quads.size(); j++) {
                    if (quads[j].button != a.button) continue;
                    float e[4]; Box4(quads[j], e);
                    const float area = (e[2] - e[0]) * (e[3] - e[1]);
                    if (area > big) { big = area; bc[0] = (e[0] + e[2]) * .5f; bc[1] = (e[1] + e[3]) * .5f; }
                    if (area < small) { small = area; sc[0] = (e[0] + e[2]) * .5f; sc[1] = (e[1] + e[3]) * .5f; }
                }
                markers.push_back({a.button, {std::round((sc[0] - bc[0]) * .5f), std::round((sc[1] - bc[1]) * .5f)}, r});
                break;
            }
    }
    // keep the rows at rest (not while the page turns): a plain one as it is (with its pad marker); the cursor's as the
    // cursor's (its brackets, glow and marker), and as a plain row (its text and picture) only until it is seen without
    // the cursor
    bool cursor_live = false, cursor_copy = false;
    for (std::size_t r = 0; r < live.size(); r++) {
        const Live& l = live[r];
        if (l.alpha < .6f) continue;
        if (l.selected) { cursor_live = true; preset_cursor_seen = now; }
        if (turning) continue;
        PresetRow row; row.anchor = l.anchor; row.marker = 0;
        if (l.selected) {
            int pics = 0;
            for (std::size_t i = from; i < quads.size(); i++)
                if (quads[i].button == l.button && (quads[i].kind == 4 || !pics++)) row.q.push_back(quads[i]);
            preset_cursor.q.clear();
            for (std::size_t i = from; i < quads.size(); i++) if (quads[i].button == l.button) preset_cursor.q.push_back(quads[i]);
            for (const Marker& m : markers)
                if (m.row == r) for (std::size_t i = from; i < quads.size(); i++) if (quads[i].button == m.button) preset_cursor.q.push_back(quads[i]);
            preset_cursor.key = l.key; preset_cursor.anchor = l.anchor;
            if (!preset_rows.count(l.key)) preset_rows[l.key] = std::move(row);
            continue;
        }
        for (std::size_t i = from; i < quads.size(); i++) if (quads[i].button == l.button) row.q.push_back(quads[i]);
        for (const Marker& m : markers)
            if (m.row == r) {
                for (std::size_t i = from; i < quads.size(); i++) if (quads[i].button == m.button) row.q.push_back(quads[i]);
                row.marker = m.button; row.arm[0] = m.arm[0]; row.arm[1] = m.arm[1];
            }
        preset_rows[l.key] = std::move(row);
    }
    // the rows that give way to their copies (they and their markers left out here): while the page turns, all that
    // have one; else those the game is fading, and the cursor's row for the frame the game draws it without the cursor
    // when moving it to another (that one not drawn yet; a cursor gone longer is on OK)
    const bool held = !cursor_live && now - preset_cursor_seen < .06;
    std::vector<u32> drop, copied;
    std::vector<char> dropped(live.size(), 0);
    for (std::size_t r = 0; r < live.size(); r++) {
        const Live& l = live[r];
        const bool cursor = (turning || held) && preset_cursor.key == l.key;
        const bool has = preset_rows.count(l.key) || cursor;
        if ((l.alpha >= .6f && !turning && !cursor) || !has) continue;
        dropped[r] = 1; copied.push_back(l.key); drop.push_back(l.button);
        for (const Marker& m : markers) if (m.row == r) drop.push_back(m.button);
    }
    if (!drop.empty())
        quads.erase(std::remove_if(quads.begin() + static_cast<std::ptrdiff_t>(from), quads.end(),
                                   [&](const RfAnarkQuad& a) { return a.button && std::find(drop.begin(), drop.end(), a.button) != drop.end(); }),
                    quads.end());
    // the rows hidden or given way: where they would be now (the cursor's row as the cursor's while the page turns or the
    // game draws no cursor: also the frame it moves its cursor between rows, drawing neither)
    auto draw = [&](u32 key, const std::vector<RfAnarkQuad>& q, float anchor, u32 marker, bool arm_taken) {
        const auto it = preset_place.find(key);
        if (it == preset_place.end()) return true;
        const float shift = it->second - preset_base - anchor;
        for (const RfAnarkQuad& c : q) {
            if (quads.size() >= max) return false;
            if (arm_taken && c.button == marker) continue;   // (its marker: that arm is another message's now)
            RfAnarkQuad d = c;
            for (float& y : d.by) y += shift;
            quads.push_back(d);
        }
        return true;
    };
    for (const auto& [key, row] : preset_rows) {
        bool shown = false;
        for (std::size_t r = 0; r < live.size(); r++) shown |= live[r].key == key && !dropped[r];
        if (shown) continue;
        if ((turning || !cursor_live) && key == preset_cursor.key) {
            cursor_copy = true;
            if (!draw(key, preset_cursor.q, preset_cursor.anchor, 0, false)) break;
            continue;
        }
        bool arm_taken = false;
        for (const Marker& m : markers)
            arm_taken |= row.marker && !dropped[m.row] && !live[m.row].selected && m.arm[0] == row.arm[0] && m.arm[1] == row.arm[1];
        if (!draw(key, row.q, row.anchor, row.marker, arm_taken)) break;
    }
    // Every message at full strength (2026-12-06, the user's clip of scrolling them: "very inconsistent"): all sixteen
    // show at once in one box (ff_screen.cpp), so the game's dimming of the two columns off its touch screen would only
    // make rows differ
    for (std::size_t i = from; i < quads.size(); i++)
        if (quads[i].kind == 4 && PresetRowKey(quads[i].key)) quads[i].rgba[3] = 1.f;
    if (trace) {   // (what is drawn: rows, those from copies, the cursor's pieces)
        std::vector<u32> keys; int cursor = 0;
        for (std::size_t i = from; i < quads.size(); i++) {
            if (quads[i].kind == 4 && PresetRowKey(quads[i].key) && std::find(keys.begin(), keys.end(), quads[i].key) == keys.end()) keys.push_back(quads[i].key);
            if (quads[i].kind == 2 && quads[i].tex == 0x20b1b680u >> 3) cursor++;   // (its glow)
        }
        std::fprintf(stderr, "preset: drawn %zu rows, %zu from copies, %d cursor glows (%s %02x), %s\n", keys.size(), copied.size(), cursor,
                     cursor_copy ? "kept, on" : "the game's, last on", preset_cursor.key & 0xFF, turning ? "turning" : "at rest");
    }
}
}   // namespace

// the MODs screen's grid (its slots' counts, texts mostly empty: none of them drawn) among the last quads made on this
// thread (ff_screen.cpp's layout, right after)
static thread_local bool mods_grid;
// the masks' own pictures among the last quads made on this thread (a quad's masked: its number + 1)
static thread_local std::vector<RfAnarkQuad> mask_quads;
extern "C" int ff_anark_mask_quad(int masked, RfAnarkQuad* out) {
    if (!g_mem) return 0;   // (the launcher draws through ff_compose before the game's memory exists)
    if (masked < 1 || masked > static_cast<int>(mask_quads.size())) return 0;
    *out = mask_quads[static_cast<std::size_t>(masked - 1)];
    return 1;
}
// Masks (type 3 elements, 2026-12-09, the loadout's scroll bar): what lies under the symbol holding a shown mask the
// game draws with the mask's picture as a second texture, its alpha times the mask's, so two large slanted cyan pieces
// show only inside the bar (its thumb). Each such quad of the movie (from `from` on) gets the mask's box (several: where
// they overlap); a layout may cut it there (ff_screen.cpp). The top screen's boxes too (2026-12-10: the commander's
// portrait over the loadout, a picture on black cut by its frame's mask, drawn whole: "dark boxes")
void AssignMasks(const std::vector<Element>& elements, std::vector<RfAnarkQuad>& quads, std::size_t movie_from) {
    if (mask_quads.size() > 4096) mask_quads.clear();   // (the top screen's alone, called again and again)
    struct Mask { u32 parent; float b[4]; int index; };
    std::vector<Mask> masks;
    for (const Element& e : elements) {
        if ((e.flags & 0x3f) != 3 || !Heap(e.def) || !(rd32(e.inst + 0x10) & 0x20)) continue;
        std::vector<RfAnarkQuad> tmp; Image(e, tmp);
        if (tmp.empty()) continue;
        Mask m{e.parent, {1e9f, 1e9f, -1e9f, -1e9f}, static_cast<int>(mask_quads.size())};
        for (int c = 0; c < 4; c++) {
            m.b[0] = std::min(m.b[0], tmp[0].bx[c]); m.b[1] = std::min(m.b[1], tmp[0].by[c]);
            m.b[2] = std::max(m.b[2], tmp[0].bx[c]); m.b[3] = std::max(m.b[3], tmp[0].by[c]);
        }
        masks.push_back(m);
        mask_quads.push_back(tmp[0]);
    }
    if (!masks.empty()) {
        thread_local AddrMap parent_of; parent_of.clear();
        for (const Element& e : elements) parent_of.emplace(e.inst, e.parent);
        for (std::size_t k = movie_from; k < quads.size(); k++) {
            RfAnarkQuad& q = quads[k];
            u32 a = q.inst;
            for (int depth = 0; a && depth < 64; depth++) {
                const auto it = parent_of.find(a);
                if (it == parent_of.end()) break;
                a = static_cast<u32>(it->second);
                for (const Mask& m : masks) {
                    if (m.parent != a) continue;
                    if (!q.masked) { std::memcpy(q.mask, m.b, sizeof q.mask); q.masked = m.index + 1; }
                    else {
                        q.mask[0] = std::max(q.mask[0], m.b[0]); q.mask[1] = std::max(q.mask[1], m.b[1]);
                        q.mask[2] = std::min(q.mask[2], m.b[2]); q.mask[3] = std::min(q.mask[3], m.b[3]);
                    }
                }
            }
        }
    }
}
// A movie's elements and its draw list (a ring from the head node scene +4 points at), as indices of them in its order.
// The game updates a movie on its own thread while this one reads it: it hides the elements and shows them again one by
// one (measured on the mission select, 60 of them: 0.1 to 0.6 ms, a step every 0.04 to 0.8 ms), now and then links the
// draw list anew. Read in the middle of that, a screen lacked pieces for a frame (2026-12-13, the user's clip of the
// mission select shaking: at a planet's turn whole columns gone for one frame, or a lone mission's name). So with fewer
// shown than this movie's last reading had, or shown ones not in the list, it is read again until that is over: as many
// as before, or their number the same for 0.9 ms (they really went), 3 ms at most. lost: how many fewer it then is.
struct LastRead { int shown = 0, lacks = 0; };   // (lacks: shown ones this movie's list lacks for good)
thread_local std::unordered_map<u32, LastRead> movies_read;   // (by slot)
bool ReadMovie(u32 slot, u32 scene, int layer, std::vector<Element>& elements, AddrMap& by_node, std::vector<std::size_t>& order, int* lost = nullptr) {
    thread_local std::vector<char> in;
    using Clock = std::chrono::steady_clock;
    const u32 head = rd32(scene + 4);
    LastRead& last = movies_read[slot];
    const Clock::time_point start = Clock::now();
    Clock::time_point since = start;
    for (int tries = 1, before = -1;; tries++) {
        elements.clear(); by_node.clear(); order.clear();
        Walk(rd32(scene + 0xC), layer, elements);
        for (std::size_t i = 0; i < elements.size(); i++) {
            const u32 node = rd32(elements[i].inst + 0x20);
            if (Heap(node)) by_node.emplace(node, i);
        }
        if (!Heap(head)) return false;
        in.assign(elements.size(), 0);
        u32 node = rd32(head);
        for (int guard = 0; Heap(node) && node != head && guard < 6000; guard++, node = rd32(node)) {
            const auto it = by_node.find(node);
            if (it != by_node.end()) { order.push_back(it->second); in[it->second] = 1; }
        }
        int shown = 0, missing = 0;
        for (std::size_t i = 0; i < elements.size(); i++) {
            const u32 kind = elements[i].flags & 0x3f;
            if ((kind != 2 && kind != 4) || !Heap(elements[i].def) || !(rd32(elements[i].inst + 0x10) & 0x20)) continue;
            shown++;
            missing += !in[i];
        }
        const Clock::time_point now = Clock::now();
        if (shown != before) { before = shown; since = now; }
        const bool listed = node == head && missing <= last.lacks;
        const bool done = listed && (shown >= last.shown || now - since >= std::chrono::microseconds(900)), late = now - start >= std::chrono::milliseconds(3);
        if (done || late) {
            static const bool trace = std::getenv("PWR_FF_MOVIE_TRACE") != nullptr;   // (a test: each movie read again)
            if (trace && tries > 1) std::fprintf(stderr, "anark: layer %d read %d times over %.2f ms: %d shown (before %d), %d not listed%s\n", layer, tries,
                                                 std::chrono::duration<double, std::milli>(now - start).count(), shown, last.shown, missing, done ? "" : ", given up");
            if (lost) *lost = last.shown - shown;
            last.shown = shown;
            if (node == head) last.lacks = missing;
            return true;
        }
        std::this_thread::yield();
    }
}
extern "C" int ff_anark_touch_quads(RfAnarkQuad* out, int max) {
    if (!g_mem) return 0;   // (the launcher draws through ff_compose before the game's memory exists)
    mask_quads.clear();
    struct Movie { u32 slot, scene; int layer; bool main; };
    std::vector<Movie> movies;
    for (u32 i = 0; i < kLayerCount; i++) {
        const u32 slot = SlotAt(i);
        if (!Heap(slot) || (rd32(slot + 0x58) & kShownOnTouchScreen) != kShownOnTouchScreen || !HolderDraws(slot)) continue;
        const u32 scene = rd32(slot);
        if (!Heap(scene)) continue;
        // (a quad's layer: the slot, plus 16 when the movie is not of the main render context: dialogs are drawn there)
        const bool main = rd32(slot + 0x5C) == kMainContext;
        // (a movie in two slots at once, as the pause menu's "Are you sure you want to exit the game?" can be, is one: the
        // game draws it twice on the same spot, but placed as a dialog and as a menu under it, it showed a second,
        // smaller question with its Yes and No behind the first; 2026-12-13, the user: "why are there yes/nos on the
        // screen")
        if (std::any_of(movies.begin(), movies.end(), [&](const Movie& m) { return m.scene == scene; })) {
            static bool told; if (!told) { told = true; std::fprintf(stderr, "anark: a movie in two of the game's slots (%u the second): drawn once\n", i); }
            continue;
        }
        movies.push_back({slot, scene, static_cast<int>(i) | (main ? 0 : 16), main});
    }
    std::stable_sort(movies.begin(), movies.end(), [](const Movie& a, const Movie& b) { return a.main > b.main; });
    // (per thread: pica.c builds the menus' quads on the GPU's thread, ff_screen.cpp reads the screen's state on the
    // presenting one)
    thread_local std::vector<Element> elements;
    thread_local std::vector<RfAnarkQuad> quads;
    thread_local AddrMap by_node; by_node.clear();
    thread_local std::vector<std::size_t> order;
    quads.clear();
    int counts = 0;
    // the loadout (its MOD button holds a label "MODs", key F3A2938D, that the game never shows) and what the port's
    // "MODs" and "Messages" take (below): the place and size of a text of its grid ("x3") or of its READY, and the game's
    // hints' font (its button icons are its own characters there: "[B] Back", "Accept [A]", "[Y] Message Options" of the
    // lobby's footer, a movie still loaded, hidden; in the grid's font those characters are letters, icons only once the
    // port draws the device's over them; a hidden text's own place is nothing: its glyphs are laid out to no size)
    bool mods_label = false, have_place = false, ready_shown = false; u32 hint_font = 0; Element place_of{};
    for (const Movie& mv : movies) {
        int lost = 0;
        bool missions = false;   // (the mission select: its title)
        bool question = false;   // ("Save changes?")
        const bool listed = ReadMovie(mv.slot, mv.scene, mv.layer, elements, by_node, order, &lost);
        for (std::size_t i = 0; i < elements.size(); i++) {
            missions |= (elements[i].flags & 0x3f) == 4 && (elements[i].key == 0x5812D7E0u || elements[i].key == 0xCC40A784u);
            question |= (elements[i].flags & 0x3f) == 4 && elements[i].key == 0x72F16F06u;
            if ((elements[i].flags & 0x3f) == 4 && elements[i].key == 0xF3A2938Du) mods_label = true;
            if ((elements[i].flags & 0x3f) == 4 && !hint_font && Heap(elements[i].def) &&
                (elements[i].key == 0x85AAFF34u || elements[i].key == 0x95C0E1EBu || elements[i].key == 0x40BE4FFBu)) hint_font = rd32(elements[i].def + 0x78);
        }
        // the movie's draw list, in its order
        if (!listed) continue;
        // (the mission select as a planet's turn ends: a new mission's row stays hidden for some ms as the game loads, with
        // a long frame on top, so it was gone for up to 46 ms: until it is back, 60 ms at most, the list as last whole)
        struct Held { u32 slot = 0; std::chrono::steady_clock::time_point at{}; std::vector<RfAnarkQuad> quads; };
        thread_local Held held;
        if (missions && lost >= 2 && held.slot == mv.slot && std::chrono::steady_clock::now() - held.at < std::chrono::milliseconds(60)) {
            quads.insert(quads.end(), held.quads.begin(), held.quads.end());
            movies_read[mv.slot].shown += lost;
            continue;
        }
        const u32 head = rd32(mv.scene + 4);
        const std::size_t movie_from = quads.size();
        const Element* hint = nullptr;
        Element teams_of{}; bool teams_seen = false;   // (Blast Ball's Choose Side: its table's "Indigo")
        for (const std::size_t at : order) {
            const Element& e = elements[at];
            if (!(rd32(e.inst + 0x10) & 0x20) || !Heap(e.def)) continue;   // not shown
            const u32 kind = e.flags & 0x3f;
            const std::size_t before = quads.size();
            if (kind == 2) Image(e, quads);
            else if (kind == 4) Text(e, quads);
            if (kind == 4 && SkipHint(e.key) && quads.size() > before) hint = &e;
            if (kind == 4 && e.key == 0x00000351u) counts++;
            if (kind == 4 && e.key == 0xC299DDB3u && quads.size() > before) { teams_of = e; teams_seen = true; }
            if (kind == 4 && !have_place && (e.key == 0x0001791Cu || e.key == 0xD9EF7F8Bu) && quads.size() > before) { place_of = e; have_place = true; }
            if (kind == 4 && e.key == 0xD9EF7F8Bu && quads.size() > before) ready_shown = true;
            if (quads.size() >= static_cast<std::size_t>(max)) break;
        }
        AssignMasks(elements, quads, movie_from);   // (the masks' boxes)
        {   // PWR_FF_ANARK_WALK=1 (a test, once a second): the movie's images and texts not drawn, why, and where they would be
            static const bool walk = std::getenv("PWR_FF_ANARK_WALK") != nullptr; thread_local double last = 0.;
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); const double now = ts.tv_sec + ts.tv_nsec * 1e-9;
            if (walk && now - last > 1.) {
                last = now;
                std::vector<char> listed(elements.size(), 0);
                for (u32 nd = rd32(head), g = 0; Heap(nd) && nd != head && g < 6000; g++, nd = rd32(nd)) { const auto it = by_node.find(nd); if (it != by_node.end()) listed[it->second] = 1; }
                int shown = 0, hidden = 0, unlisted = 0;
                for (std::size_t k = 0; k < elements.size(); k++) {
                    const Element& e = elements[k];
                    const u32 kind = e.flags & 0x3f;
                    if ((kind != 2 && kind != 4) || !Heap(e.def)) continue;
                    const bool vis = (rd32(e.inst + 0x10) & 0x20) != 0;
                    if (vis && listed[k]) { shown++; continue; }
                    vis ? unlisted++ : hidden++;
                    std::vector<RfAnarkQuad> tmp; if (kind == 2) Image(e, tmp); else Text(e, tmp);
                    float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                    for (const RfAnarkQuad& a : tmp) for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], a.bx[c]); b[1] = std::min(b[1], a.by[c]); b[2] = std::max(b[2], a.bx[c]); b[3] = std::max(b[3], a.by[c]); }
                    if (!tmp.empty() && b[2] > 0.f && b[0] < 240.f && b[3] > 0.f && b[1] < 320.f)
                        std::fprintf(stderr, "walk: L%d kind %u inst %08x parent %08x button %08x flags10 %08x node %08x %s box %.1f %.1f %.1f %.1f\n", mv.layer, kind, e.inst, e.parent, e.button,
                                     rd32(e.inst + 0x10), rd32(e.inst + 0x20), vis ? "not in the draw list" : "hidden", b[0], b[1], b[2], b[3]);
                }
                std::fprintf(stderr, "walk: L%d %zu elements, %d shown, %d hidden, %d not in the draw list\n", mv.layer, elements.size(), shown, hidden, unlisted);
                // (the movie's elements of other kinds than images, texts and symbols: masks, type 3)
                for (const Element& e : elements) {
                    const u32 kind = e.flags & 0x3f;
                    if (kind == 2 || kind == 4 || kind == 7 || kind == 0) continue;
                    std::vector<RfAnarkQuad> tmp; if (Heap(e.def)) Image(e, tmp);
                    float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                    for (const RfAnarkQuad& a : tmp) for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], a.bx[c]); b[1] = std::min(b[1], a.by[c]); b[2] = std::max(b[2], a.bx[c]); b[3] = std::max(b[3], a.by[c]); }
                    std::fprintf(stderr, "walk: L%d element kind %u (flags %08x) inst %08x parent %08x button %08x def %08x shown %d box %.1f %.1f %.1f %.1f tex %08x\n", mv.layer, kind, e.flags, e.inst, e.parent, e.button, e.def,
                                 (rd32(e.inst + 0x10) & 0x20) ? 1 : 0, b[0], b[1], b[2], b[3], tmp.empty() ? 0u : tmp[0].tex << 3);
                }
                // (the draw list's elements of other kinds than images and texts, in its order: masks, type 3)
                for (u32 nd = rd32(head), g = 0, at = 0; Heap(nd) && nd != head && g < 6000; g++, nd = rd32(nd)) {
                    const auto it = by_node.find(nd);
                    if (it == by_node.end()) continue;
                    const Element& e = elements[it->second];
                    const u32 kind = e.flags & 0x3f;
                    at++;
                    // (and images of a blending other than alpha (0) or additive (4))
                    if (kind == 4 || (kind == 2 && (!Heap(e.def) || rd32(e.def + 0x60) == 0 || rd32(e.def + 0x60) == 4))) continue;
                    if (kind == 2) std::fprintf(stderr, "walk: L%d list #%u image blending %u (def +0x5C %08x +0x64 %08x)\n", mv.layer, at, rd32(e.def + 0x60), rd32(e.def + 0x5C), rd32(e.def + 0x64));
                    std::vector<RfAnarkQuad> tmp; if (Heap(e.def)) Image(e, tmp);
                    float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
                    for (const RfAnarkQuad& a : tmp) for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], a.bx[c]); b[1] = std::min(b[1], a.by[c]); b[2] = std::max(b[2], a.bx[c]); b[3] = std::max(b[3], a.by[c]); }
                    std::fprintf(stderr, "walk: L%d list #%u kind %u (flags %08x) inst %08x parent %08x button %08x shown %d box %.1f %.1f %.1f %.1f tex %08x\n", mv.layer, at, kind, e.flags, e.inst, e.parent, e.button,
                                 (rd32(e.inst + 0x10) & 0x20) ? 1 : 0, b[0], b[1], b[2], b[3], tmp.empty() ? 0u : tmp[0].tex << 3);
                }
            }
        }
        // ("Save changes?", 2026-12-14: as it opens its buttons came a frame before its text, and as the cursor moved it was
        // now and then read with some of its pieces, its text not among them: without it, it was no longer that question,
        // and for that frame it was laid out as another, larger and with nothing dark behind it. Without its text: as last
        // whole, for 60 ms at most, or nothing of it)
        if (question) {
            thread_local Held whole;
            const auto now = std::chrono::steady_clock::now();
            bool text = false;
            for (std::size_t i = movie_from; i < quads.size() && !text; i++) text = quads[i].key == 0x72F16F06u;
            const bool fresh = whole.slot == mv.slot && now - whole.at < std::chrono::milliseconds(60);
            if (text && !(lost >= 2 && fresh)) {
                whole.slot = mv.slot; whole.at = now; whole.quads.assign(quads.begin() + static_cast<std::ptrdiff_t>(movie_from), quads.end());
            } else {
                quads.resize(movie_from);
                if (fresh) { quads.insert(quads.end(), whole.quads.begin(), whole.quads.end()); if (lost > 0) movies_read[mv.slot].shown += lost; }
            }
        }
        if (missions) { held.slot = mv.slot; held.at = std::chrono::steady_clock::now(); held.quads.assign(quads.begin() + static_cast<std::ptrdiff_t>(movie_from), quads.end()); }
        PresetFill(quads, movie_from, static_cast<std::size_t>(max));
        // Blast Ball's Choose Side (2026-12-14): in its arena the teams show while L3 (J) is held, the port's line saying so
        // in its table's font, the device's word for the button (ff_screen.cpp places it, or leaves it out)
        if (teams_seen && quads.size() + 64 < static_cast<std::size_t>(max)) {
            const int dev = rf_glyph_device();   // (1 the keyboard, 2 an Xbox pad)
            std::u16string line = Words().teams;
            line.replace(line.find(u'#'), 1, dev == 1 ? u"J" : dev == 2 ? u"LS" : u"L3");
            PortLine(teams_of, 0, line.c_str(), RF_ANARK_KEY_TEAMS_HINT, quads);
        }
        // with a skip hint (2026-12-03, the mission's debrief): the port's "Hold [ZR] for stats" in the hint's font and
        // color, its icon the game's own ZR (drawn as the device's button bound to it, ff_glyphs.cpp), and a copy of the
        // hint's bar (the images of the symbol holding it); ff_screen.cpp keeps them only where it wants them
        if (hint && quads.size() + 64 < static_cast<std::size_t>(max)) {
            const char16_t* const hold = Words().stats;
            const std::size_t bar_from = quads.size();   // (the bar first: under the text)
            for (std::size_t i = movie_from; i < bar_from && hint->button; i++)
                if (quads[i].kind == 2 && quads[i].button == hint->button) { RfAnarkQuad c = quads[i]; c.key = RF_ANARK_KEY_HOLD_BAR; c.button = 0; quads.push_back(c); }
            const std::size_t text_from = quads.size();
            TextWith(*hint, reinterpret_cast<const std::uint16_t*>(hold), static_cast<int>(std::char_traits<char16_t>::length(hold)), true, quads);
            for (std::size_t i = text_from; i < quads.size(); i++) { quads[i].key = RF_ANARK_KEY_HOLD_TEXT; quads[i].button = 0; }
        }
    }
    // The loadout's MOD and chat buttons as words (2026-12-10, the user: "move the mods and messages. Place them on the
    // bottom left. you can keep it as text ... so no icons or anything. Text you create that does that functionality"):
    // each with its pad button after it, as the lobby's hints (X and L: the game leaves both unused there)
    if (mods_label && have_place && quads.size() + 64 < static_cast<std::size_t>(max)) {
        PortLine(place_of, hint_font, Words().mods, RF_ANARK_KEY_LOADOUT_MODS, quads);
        PortLine(place_of, hint_font, Words().messages, RF_ANARK_KEY_LOADOUT_MSGS, quads);
        // (and READY as words, 2026-12-10, the user: "Make a text version of READY and have it flash": green as the
        // game's, R after it, while the game shows its button)
        static const float kGreen[3] = {.35f, 1.f, .35f};
        if (ready_shown) PortLine(place_of, hint_font, Words().ready, RF_ANARK_KEY_LOADOUT_READY, quads, kGreen);
    }
    {   // PWR_FF_TEX_TGA=1 (a test): each texture of the touch screen's pieces once, as user/tex-debug/<address>.tga
        static const bool on = std::getenv("PWR_FF_TEX_TGA") != nullptr;
        thread_local std::unordered_set<u32> done;
        for (std::size_t i = 0; on && i < quads.size(); i++) {
            const RfAnarkQuad& q = quads[i];
            const int w = static_cast<int>((q.dim >> 16) & 0x7ff), h = static_cast<int>(q.dim & 0x7ff), fmt = static_cast<int>(q.fmt & 15);
            if (!w || !h || w > 512 || h > 512 || fmt > 13 || !done.insert(q.tex).second) continue;
            const u32 addr = pa_to_va(q.tex << 3);
            if (!addr) continue;
            char fn[96]; std::snprintf(fn, sizeof fn, "user/tex-debug/%08x.tga", q.tex << 3);
            FILE* f = std::fopen(fn, "wb");
            if (!f) continue;
            const unsigned char hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<unsigned char>(w & 255), static_cast<unsigned char>(w >> 8),
                                           static_cast<unsigned char>(h & 255), static_cast<unsigned char>(h >> 8), 32, 8};
            std::fwrite(hdr, 1, 18, f);
            for (int y = 0; y < h; y++)   // (TGA rows bottom first; memory row h - 1 - y is the picture's row y from the top)
                for (int x = 0; x < w; x++) {
                    const u32 t = pica_texel(addr, fmt, w, x, y);
                    const unsigned char px[4] = {static_cast<unsigned char>((t >> 16) & 255), static_cast<unsigned char>((t >> 8) & 255),
                                                 static_cast<unsigned char>(t & 255), static_cast<unsigned char>(t >> 24)};
                    std::fwrite(px, 1, 4, f);
                }
            std::fclose(f);
        }
    }
    mods_grid = counts >= 8;
    {   // the HUD's radar (its picture: a quad sampling the game's target at VRAM 0x18000000..0x18600000) kept, and given
        // back while the mission's log shows instead (2026-12-10, the user: the log "removes the map"): drawn from the
        // picture the renderer kept (pica.c), its last
        thread_local RfAnarkQuad radar; thread_local bool have_radar = false;
        bool found = false;
        for (const RfAnarkQuad& q : quads)
            if (q.kind == 2 && (q.tex << 3) >= 0x18000000u && (q.tex << 3) < 0x18600000u) { radar = q; have_radar = found = true; break; }
        if (!found && have_radar && ff_hud_log_open() && quads.size() < static_cast<std::size_t>(max)) quads.push_back(radar);
    }
    const int n = static_cast<int>(std::min<std::size_t>(quads.size(), static_cast<std::size_t>(max)));
    if (n) std::memcpy(out, quads.data(), static_cast<std::size_t>(n) * sizeof(RfAnarkQuad));
    return n;
}
extern "C" int ff_anark_mods_grid(void) { return mods_grid ? 1 : 0; }

// The top screen's own movies (slot +0x58 flags 0x00010001: shown, not on the touch screen), in its buffer (2026-12-03:
// the main menu's descriptions and the commander's messages under the menu the port draws over them, the user: "text
// upon text upon text"). Each movie's class in its quads' layer (rf.h): a typed message, a sentence.
thread_local bool top_choice = false;   // (the last ff_anark_top_quads found one of Blast Ball's framed panels, by its texts)
thread_local std::vector<Element> top_texts;   // (the top screen's texts of the last ff_anark_top_quads)
// One of the top screen's texts laid out again, flat, for a card of the port's (ff_screen.cpp TopLayout): at a size (the
// buffer's units for one of its font's) and in lines of at most that width (the buffer's units), each in the middle of it;
// from the buffer's 0, 0 down (x below 0) and to the right (y below 0). How many quads.
extern "C" int ff_anark_flat_text(uint32_t inst, float size, float width, RfAnarkQuad* out, int max) {
    if (!g_mem) return 0;   // (the launcher draws through ff_compose before the game's memory exists)
    // (each text's last flat layout, for a frame that has none: the game rewrites its texts while the renderer reads them,
    // and now and then a text is missing from its movie or has no glyphs for that frame. Blast Ball's Local Play card
    // showed its title and sentence as the game draws them for it, larger and without the card: 2026-12-15, the user's clip,
    // "the Create has a blinky box", about 3% of frames at 144 fps)
    struct Kept { uint32_t inst; float size, width; double at; std::vector<RfAnarkQuad> quads; };
    thread_local std::vector<Kept> kept;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    auto from_kept = [&]() {
        for (const Kept& k : kept)
            if (k.inst == inst && k.size == size && k.width == width && now - k.at < .5) {
                const int n = static_cast<int>(k.quads.size());
                if (n > max) return 0;
                std::memcpy(out, k.quads.data(), static_cast<std::size_t>(n) * sizeof(RfAnarkQuad));
                return n;
            }
        return 0;
    };
    const Element* e = nullptr;
    for (const Element& t : top_texts) if (t.inst == inst) { e = &t; break; }
    if (!e || !(size > 0.f) || !Heap(e->def)) return from_kept();
    Flat place{};
    place.m[0] = size; place.m[5] = -size; place.m[10] = 1.f; place.m[13] = -120.f; place.m[15] = 1.f;
    place.width = width / size;
    thread_local std::vector<RfAnarkQuad> quads;
    quads.clear();
    const float was_w = half_w, was_f = persp_f;
    half_w = 0.f; persp_f = 0.f; flat = &place;
    Text(*e, quads);
    flat = nullptr; half_w = was_w; persp_f = was_f;
    // (its spaces are quads too, and it has more of them than the game's own, line breaks taken as spaces: none)
    quads.erase(std::remove_if(quads.begin(), quads.end(), [](const RfAnarkQuad& q) { return q.ch == 32; }), quads.end());
    const int n = static_cast<int>(quads.size());
    if (!n) return from_kept();
    if (n > max) return 0;
    std::memcpy(out, quads.data(), static_cast<std::size_t>(n) * sizeof(RfAnarkQuad));
    Kept* k = nullptr;
    for (Kept& c : kept) if (c.inst == inst && c.size == size && c.width == width) { k = &c; break; }
    if (!k) {   // (a few: the oldest's place taken)
        if (kept.size() < 16) { kept.emplace_back(); k = &kept.back(); }
        else { k = &kept[0]; for (Kept& c : kept) if (c.at < k->at) k = &c; }
        k->inst = inst; k->size = size; k->width = width;
    }
    k->at = now; k->quads.assign(quads.begin(), quads.end());
    return n;
}
// Online described as the port's (2026-12-15: Blast Ball's Online opens Local Play, and the campaign's opens Local Play's
// co-op, where the port's online play is; ff_screen.cpp): the game's sentences about Nintendo Network written over in the
// game's memory where its texts are kept, so the game draws the port's as its own; none longer than the game's. The
// game's are known by their length and hash, in each language (French and Spanish: the USA's and Europe's; Japanese last).
struct OnlineText { int campaign; char16_t first; u32 n, hash; const char16_t* port; };
static constexpr char16_t kBlastFr[] = u"Jouez \u00E0 Blast Ball entre{p}amis sur internet, par code.";
static constexpr char16_t kBlastEs[] = u"Juega a Blast Ball con amigos{p}por internet, con un c\u00F3digo.";
static constexpr char16_t kCampFr[] = u"Faites \u00E9quipe en ligne ! Cr\u00E9ez{p}un groupe ou rejoignez un ami{p}avec son code.";
static constexpr char16_t kCampEs[] = u"\u00A1Forma equipo en l\u00EDnea! Crea un{p}grupo o \u00FAnete al de un amigo{p}con su c\u00F3digo.";
static constexpr OnlineText kOnlineTexts[] = {
    {0, u'C', 58, 0x20E0AE4Eu, u"Play Blast Ball with friends{p}over the internet, by code."},
    {0, u'C', 91, 0xE06A628Du, kBlastFr},
    {0, u'S', 82, 0xA6C89D58u, u"Spiele Blast Ball mit Freunden{p}\u00FCber das Internet, per Code."},
    {0, u'C', 47, 0xD06998A0u, u"Gioca a Blast Ball{p}online, con un codice."},
    {0, u'C', 74, 0x58DF5882u, kBlastEs}, {0, u'C', 79, 0x48A810F3u, kBlastEs},
    {1, u'G', 86, 0x38226EA3u, u"Team up on missions online!{p}Create a squad, or join one{p}with a friend's room code."},
    {1, u'{', 107, 0x878FC42Bu, kCampFr}, {1, u'C', 89, 0x042BC955u, kCampFr},
    {1, u'S', 96, 0x162A43D8u, u"Bestreite Missionen online!{p}Erstelle ein Team oder tritt{p}per Raumcode einem bei."},
    {1, u'A', 84, 0x9CFA2F44u, u"Affronta le missioni online!{p}Crea una squadra o entra in{p}quella di un amico."},
    {1, u'C', 79, 0x29C5A0C9u, kCampEs}, {1, u'{', 120, 0xD22A9456u, kCampEs},
    {0, u'{', 56, 0x32E0A404u, u"{vs:4}{ts:1.05}{p}ルームコードを使って{p}友達とオンラインで対戦しよう。{/ts}{/vs}"},
    {1, u'{', 60, 0xB641C3C5u, u"{vs:6}オンラインでチームを作るか、{p}友達のルームコードで参加して{p}一緒にミッションへ出撃しよう。{/vs}"},
};
static constexpr u32 Length(const char16_t* t) { u32 n = 0; while (t[n]) n++; return n; }
static constexpr bool NoneLonger() { for (const OnlineText& t : kOnlineTexts) if (Length(t.port) > t.n) return false; return true; }
static_assert(NoneLonger(), "the port's sentence must fit where the game's is");
static bool HasText(u32 p, const char16_t* t) {
    u32 i = 0;
    for (; t[i]; i++) if (rd16(p + 2u * i) != t[i]) return false;
    return rd16(p + 2u * i) == 0;
}
// 1: written over, 2: the port's already, 0: neither
static int OnlineSentence(u32 p, const OnlineText& t) {
    if (!Heap(p) || !Heap(p + 2u * t.n)) return 0;
    if (HasText(p, t.port)) return 2;
    if (rd16(p) != t.first || rd16(p + 2u * t.n) || ff_text_hash(p, t.n) != t.hash) return 0;
    const u32 n = Length(t.port);
    for (u32 i = 0; i < t.n; i++) { const std::uint16_t c = i < n ? static_cast<std::uint16_t>(t.port[i]) : 0; std::memcpy(g_mem + p + 2u * i, &c, 2); }
    static bool told[2];
    if (!told[t.campaign]) { told[t.campaign] = true; std::fprintf(stderr, "anark: %s Online described as the port's online play\n", t.campaign ? "the campaign's" : "Blast Ball's"); }
    return 1;
}
// (before Online is chosen: the game lays a sentence out when it is first shown, from its text then, and the first time
// it showed the game's own. Each menu's other descriptions are kept by it, so where the top screen's texts are kept the
// sentences are looked for, each page of them once (and the pages either side), and written over there; again after a
// state's load)
static void OnlineSentenceNear(u32 text) {
    static u32 found[2] = {};
    static const OnlineText* as[2] = {};
    static std::vector<u32> pages;
    bool all = true;
    for (int k = 0; k < 2; k++) {
        if (found[k] && !OnlineSentence(found[k], *as[k])) { found[k] = 0; pages.clear(); }   // (another game's memory: looked for again)
        all = all && found[k];
    }
    if (all || !Heap(text)) return;
    const u32 page = text & ~0xFFFu;
    if (std::find(pages.begin(), pages.end(), page) != pages.end() || pages.size() > 4096) return;
    pages.push_back(page);
    for (u32 at = page - 0x1000u; at <= page + 0x1000u; at += 0x1000u) {
        if (!Heap(at) || !Heap(at + 0xFFEu)) continue;
        for (u32 a = at; a < at + 0x1000u; a += 2) {
            const unsigned c = rd16(a);
            for (const OnlineText& t : kOnlineTexts)
                if (!found[t.campaign] && (c == t.first || c == t.port[0]) && OnlineSentence(a, t)) { found[t.campaign] = a; as[t.campaign] = &t; }
        }
    }
}
extern "C" int ff_anark_top_quads(RfAnarkQuad* out, int max) {
    if (!g_mem) return 0;   // (the launcher draws through ff_compose before the game's memory exists)
    constexpr u32 kShownOnTop = 0x00010001u;
    thread_local std::vector<Element> elements;
    thread_local std::vector<RfAnarkQuad> quads;
    thread_local AddrMap by_node; by_node.clear();
    thread_local std::vector<std::size_t> order;
    quads.clear();
    half_w = 200.f; persp_f = 120.f / std::tan(20.f * 3.14159265f / 180.f);
    top_texts.clear(); top_choice = false;
    for (u32 i = 0; i < kLayerCount; i++) {
        const u32 slot = SlotAt(i);
        if (!Heap(slot) || (rd32(slot + 0x58) & kShownOnTouchScreen) != kShownOnTop || !HolderDraws(slot)) continue;
        const u32 scene = rd32(slot);
        if (!Heap(scene)) continue;
        if (!ReadMovie(slot, scene, static_cast<int>(i), elements, by_node, order)) continue;
        const std::size_t from = quads.size();
        int cls = 0;
        for (const std::size_t at : order) {
            const Element& e = elements[at];
            // (Customize's panel: "Paint Job", "Messages", "Voice"; Solo Play's Settings'; Paint Jobs' "Rotate Mech", which
            // ff_screen.cpp draws again by its menu)
            if ((e.flags & 0x3f) == 4 && (e.key == 0xC6F3F3ACu || e.key == 0x49D71A59u || e.key == 0x86162DEFu || e.key == 0xD8543F32u || e.key == 0x60C0B1B0u)) top_choice = true;
            if ((e.flags & 0x3f) == 4 && Heap(e.def)) OnlineSentenceNear(rd32(e.def + 0x70));
            if (!(rd32(e.inst + 0x10) & 0x20) || !Heap(e.def)) continue;   // not shown
            const u32 kind = e.flags & 0x3f;
            const std::size_t before = quads.size();
            if (kind == 2) Image(e, quads);
            else if (kind == 4) {
                Text(e, quads);
                if (quads.size() > before) {
                    top_texts.push_back(e);
                    std::uint16_t c[64]; const int n = TextChars(rd32(e.def + 0x70), c, 63);
                    // (a message only while it can be seen: its letters not all clear, not squashed flat either way, on
                    // the screen; 2026-12-08, the user's clip: after the mission select's notice's OK the view stayed
                    // dark, the game's notice closed (its box collapsed) while its text was still "shown")
                    float b[4] = {1e9f, 1e9f, -1e9f, -1e9f}, a = 0.f;
                    for (std::size_t k = before; k < quads.size(); k++) {
                        a = std::max(a, quads[k].rgba[3]);
                        for (int v = 0; v < 4; v++) { b[0] = std::min(b[0], quads[k].bx[v]); b[1] = std::min(b[1], quads[k].by[v]); b[2] = std::max(b[2], quads[k].bx[v]); b[3] = std::max(b[3], quads[k].by[v]); }
                    }
                    static const bool any = std::getenv("PWR_FF_MSG_ANY") != nullptr;   // (a test: the rule before)
                    const bool seen = any || (a > .05f && b[2] - b[0] > 4.f && b[3] - b[1] > 4.f && b[2] > 0.f && b[0] < 240.f && b[3] > 0.f && b[1] < 400.f);
                    // (a typed message, the commander's; or a sentence in a movie of the second render context: a notice
                    // over the screen, the mission select's "Hard Mode is now available...", 2026-12-08)
                    if (n >= 4 && c[0] == '{' && c[1] == 't' && c[2] == 'p' && c[3] == ':') { if (seen) cls |= RF_ANARK_TOP_MESSAGE; }
                    else if (n >= 24 && rd32(slot + 0x5C) != kMainContext) { if (seen) cls |= RF_ANARK_TOP_MESSAGE; }
                    else if (n >= 24) cls |= RF_ANARK_TOP_SENTENCE;
                    // (typed anywhere in its markup: the commander's lines over the loadout, ff_screen.cpp)
                    for (int k = 0; k + 3 < n && seen; k++)
                        if (c[k] == '{' && c[k + 1] == 't' && c[k + 2] == 'p' && c[k + 3] == ':') { cls |= RF_ANARK_TOP_TYPED; break; }
                }
            }
            if (quads.size() >= static_cast<std::size_t>(max)) break;
        }
        AssignMasks(elements, quads, from);
        for (std::size_t k = from; k < quads.size(); k++) quads[k].layer = static_cast<int>(i) | RF_ANARK_TOP | cls;
        if (quads.size() >= static_cast<std::size_t>(max)) break;
    }
    half_w = 160.f; persp_f = 0.f;
    {   // Blast Ball's Local Play: its description ("Create Game" and its sentence) is now and then read while the game
        // rewrites it (2026-12-15, the user's clip: "the Create has a blinky box"): for a frame it was missing, half there,
        // or its title elsewhere and smaller, and the port's card for it jumped. Until it is whole and in place again,
        // 150 ms at most, it is as it last was whole (and ff_anark_flat_text lays its texts out as they last were).
        constexpr u32 kTitle = 0x235F25E5u, kSentence = 0x6E441D24u;
        thread_local std::vector<RfAnarkQuad> whole;
        thread_local std::chrono::steady_clock::time_point at{};
        thread_local float title_box[4], sentence_box[4];
        int layer = -1;
        for (const RfAnarkQuad& a : quads) if (a.key == kSentence) { layer = a.layer & 15; break; }
        float tb[4] = {1e9f, 1e9f, -1e9f, -1e9f}, sb[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (const RfAnarkQuad& a : quads) {
            if ((a.layer & 15) != layer || (a.key != kTitle && a.key != kSentence)) continue;
            float* b = a.key == kTitle ? tb : sb;
            for (int v = 0; v < 4; v++) { b[0] = std::min(b[0], a.bx[v]); b[1] = std::min(b[1], a.by[v]); b[2] = std::max(b[2], a.bx[v]); b[3] = std::max(b[3], a.by[v]); }
        }
        const auto now = std::chrono::steady_clock::now();
        const bool fresh = !whole.empty() && now - at < std::chrono::milliseconds(150);
        // (in place: the title and the sentence where they were, to a unit: the frames between are the game's own a
        // little smaller, its title 1.6 units in on each side, and moved)
        bool in_place = tb[2] > tb[0] && sb[2] > sb[0];
        for (int v = 0; v < 4 && in_place && fresh; v++) in_place = std::fabs(tb[v] - title_box[v]) <= 1.f && std::fabs(sb[v] - sentence_box[v]) <= 1.f;
        if (layer >= 0 && in_place) {
            whole.clear();
            for (const RfAnarkQuad& a : quads) if ((a.layer & 15) == layer) whole.push_back(a);
            std::memcpy(title_box, tb, sizeof tb); std::memcpy(sentence_box, sb, sizeof sb);
            at = now;
        } else if (fresh) {
            quads.erase(std::remove_if(quads.begin(), quads.end(), [&](const RfAnarkQuad& a) {
                return (layer >= 0 && (a.layer & 15) == layer) || a.key == kTitle || a.key == kSentence;
            }), quads.end());
            quads.insert(quads.end(), whole.begin(), whole.end());
        }
    }
    const int n = static_cast<int>(std::min<std::size_t>(quads.size(), static_cast<std::size_t>(max)));
    if (n) std::memcpy(out, quads.data(), static_cast<std::size_t>(n) * sizeof(RfAnarkQuad));
    return n;
}

// A mission's end on the top screen (2026-12-12, the user's clip of it; rf.h): its results' box, its MODs' box, and the
// player's name and points beside that one
extern "C" int ff_anark_end_screen(RfEndScreen* out) {
    if (!g_mem) return 0;   // (the launcher draws through ff_compose before the game's memory exists)
    constexpr uint32_t kPoints = 0x65F57BBEu;   // "7336 pts"
    constexpr u32 kShownOnTop = 0x00010001u, kFillDim = 0x02000100u;   // (a box's dark fill: a 512 x 256 picture)
    *out = RfEndScreen{};
    thread_local std::vector<RfAnarkQuad> q(4096);
    const int n = ff_anark_top_quads(q.data(), static_cast<int>(q.size()));
    out->choice = top_choice ? 1 : 0;
    int points_slot = -1;
    for (int i = 0; i < n; i++) {
        const RfAnarkQuad& a = q[static_cast<std::size_t>(i)];
        if (a.kind == 4 && a.key == kPoints) points_slot = a.layer & 15;
        if (a.kind != 2 || a.additive || a.dim != kFillDim || std::max({a.rgba[0], a.rgba[1], a.rgba[2]}) > .12f) continue;
        float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int c = 0; c < 4; c++) { b[0] = std::min(b[0], a.bx[c]); b[1] = std::min(b[1], a.by[c]); b[2] = std::max(b[2], a.bx[c]); b[3] = std::max(b[3], a.by[c]); }
        const float w = b[3] - b[1], h = b[2] - b[0];
        // (in the screen's middle: not the MODs' box on its way in from the right, for a frame as wide)
        if (h > 180.f && w > 340.f && w < 410.f && std::fabs((b[1] + b[3]) * .5f - 200.f) < 15.f) { out->results = 1; std::memcpy(out->results_box, b, sizeof b); }
        else if (h > 180.f && w > 240.f && w < 290.f && !out->mods) { out->mods = 1; out->mods_alpha = a.rgba[3]; std::memcpy(out->mods_box, b, sizeof b); }   // (the first: the glow over it is another, fainter)
    }
    if (points_slot < 0) return out->results | out->mods;
    // the name's panel: the symbols over the points' text, up to the last that holds none of the boxes' fills
    thread_local std::vector<Element> els;
    els.clear();
    const u32 slot = SlotAt(static_cast<u32>(points_slot));
    if (!Heap(slot) || (rd32(slot + 0x58) & kShownOnTouchScreen) != kShownOnTop || !Heap(rd32(slot))) return out->results | out->mods;
    Walk(rd32(rd32(slot) + 0xC), points_slot, els);
    std::unordered_map<u32, u32> parent;
    std::unordered_set<u32> boxes;   // (every symbol over a fill)
    u32 text = 0;
    for (const Element& e : els) { parent[e.inst] = e.parent; if (e.key == kPoints) text = e.inst; }
    for (const Element& e : els)
        if ((e.flags & 0x3f) == 2 && Heap(e.def) && TextureOf(rd32(e.def + 0x68)).dim == kFillDim)
            for (u32 p = e.inst, guard = 0; p && guard < 64; guard++) { boxes.insert(p); const auto it = parent.find(p); p = it == parent.end() ? 0 : it->second; }
    u32 top = 0;
    for (u32 p = text, guard = 0; p && !boxes.count(p) && guard < 64; guard++) { top = p; const auto it = parent.find(p); p = it == parent.end() ? 0 : it->second; }
    if (!top) return out->results | out->mods;
    {   // PWR_FF_END_LOG=1: the symbols over the points' text (finding the panel)
        static const bool on = std::getenv("PWR_FF_END_LOG") != nullptr; static u32 told;
        if (on && told != top) {
            told = top;
            for (const Element& e : els) {
                if (!(rd32(e.inst + 0x10) & 0x20)) continue;
                std::string chain; char s[16];
                for (u32 p = e.inst, guard = 0; p && guard < 12; guard++) { std::snprintf(s, sizeof s, " %05x", p & 0xfffff); chain += s; const auto it = parent.find(p); p = it == parent.end() ? 0 : it->second; }
                std::fprintf(stderr, "end: kind %02x key %08x:%s\n", e.flags & 0xff, e.key, chain.c_str());
            }
            std::fprintf(stderr, "end: the points' text %05x, its panel %05x\n", text & 0xfffff, top & 0xfffff);
        }
    }
    for (int i = 0; i < n; i++) {
        const RfAnarkQuad& a = q[static_cast<std::size_t>(i)];
        bool in = false;
        for (u32 p = a.inst, guard = 0; p && !in && guard < 64; guard++) { in = p == top; const auto it = parent.find(p); p = it == parent.end() ? 0 : it->second; }
        if (!in) continue;
        RfTopPiece* t = nullptr;
        if (out->name_pieces && out->name[out->name_pieces - 1].inst == a.inst) t = &out->name[out->name_pieces - 1];   // (a text: its glyphs as one)
        else if (out->name_pieces < RF_END_NAME_PIECES) { t = &out->name[out->name_pieces++]; *t = RfTopPiece{a.inst, a.tex, a.kind == 4, {1e9f, 1e9f, -1e9f, -1e9f}}; }
        else break;
        for (int c = 0; c < 4; c++) { t->b[0] = std::min(t->b[0], a.bx[c]); t->b[1] = std::min(t->b[1], a.by[c]); t->b[2] = std::max(t->b[2], a.bx[c]); t->b[3] = std::max(t->b[3], a.by[c]); }
    }
    return 1;
}

// What the touch screen shows, from the game's state (option B, 2026-11-24; it replaced ff_screen.cpp's reading of the
// touch screen's colors, kept for A/B as PWR_FF_STATE_COLORS=1): 3 the title (its START: "START", "Return to the HOME
// Menu", the copyright), 2 a menu (a movie with a text inside a button, not a footer of button hints along the screen's
// bottom, not a "Press B to Skip" alone: the briefings' and cutscenes', not the HUD's movie), 1 the HUD (its radar: an image whose texture is
// a render target in VRAM), 0 neither. *texts: the menu's texts' keys, the first 4 (for telling screens apart).
// the Controls screen ("Combat", "Movement": its lists of play's buttons) shown, as ff_anark_touch_state last saw
static std::atomic<bool> controls_shown{false};
extern "C" int ff_anark_controls_shown(void) { return controls_shown.load(std::memory_order_relaxed) ? 1 : 0; }
// Blast Ball's teams (its Choose Side's table, "Indigo" C299DDB3) the only menu on the touch screen: the game leaves them
// there through a match (ff_screen.cpp ff_compose: with the Mech's life bar drawn, play)
static std::atomic<bool> teams_only{false};
extern "C" int ff_anark_teams_only(void) { return teams_only.load(std::memory_order_relaxed) ? 1 : 0; }
// the MODs won in a mission ("MODs Won", "MODs Status") on the touch screen, likewise
static std::atomic<bool> mods_won{false};
extern "C" int ff_anark_mods_won(void) { return mods_won.load(std::memory_order_relaxed) ? 1 : 0; }
// The main menu (rf.h ff_main_menu): its Manual and Campaign tiles on the touch screen; the chosen tile: the key of the
// top screen's description title (a shown text there with one of the tiles' keys)
static std::atomic<bool> main_menu{false};
static std::atomic<uint32_t> main_chosen{0};
static std::atomic<int> manual_rect[4];
static void MainMenuUpdate(const RfAnarkQuad* q, int n) {
    uint32_t manual = 0; bool campaign = false;
    for (int i = 0; i < n; i++) {
        if (q[i].kind != 4) continue;
        if (q[i].key == FF_KEY_MANUAL && q[i].button) manual = q[i].button;
        if (q[i].key == FF_KEY_CAMPAIGN) campaign = true;
    }
    const bool on = manual && campaign;
    if (on) {   // the Manual tile's place: its symbol's quads, in touch pixels (x = 320 - buffer y, y = 240 - buffer x)
        float b[4] = {1e9f, 1e9f, -1e9f, -1e9f};
        for (int i = 0; i < n; i++) {
            if (q[i].button != manual) continue;
            for (int k = 0; k < 4; k++) { b[0] = std::min(b[0], q[i].bx[k]); b[1] = std::min(b[1], q[i].by[k]); b[2] = std::max(b[2], q[i].bx[k]); b[3] = std::max(b[3], q[i].by[k]); }
        }
        manual_rect[0].store(static_cast<int>(320.f - b[3])); manual_rect[1].store(static_cast<int>(240.f - b[2]));
        manual_rect[2].store(static_cast<int>(320.f - b[1])); manual_rect[3].store(static_cast<int>(240.f - b[0]));
        uint32_t chosen = 0;
        constexpr u32 kShownOnTop = 0x00010001u;
        static const uint32_t kTiles[] = {FF_KEY_CAMPAIGN, 0x0D9B96C3u, 0xC0CB7E74u, FF_KEY_CUSTOMIZE, FF_KEY_CONTROLS, FF_KEY_MANUAL,
                                          FF_KEY_CONTROLS_TITLE, FF_KEY_MANUAL_TITLE};
        thread_local std::vector<Element> els;
        for (u32 i = 0; i < kLayerCount && !chosen; i++) {
            const u32 slot = SlotAt(i);
            if (!Heap(slot) || (rd32(slot + 0x58) & kShownOnTouchScreen) != kShownOnTop || !HolderDraws(slot)) continue;
            const u32 scene = rd32(slot);
            if (!Heap(scene)) continue;
            els.clear();
            Walk(rd32(scene + 0xC), static_cast<int>(i), els);
            for (const Element& e : els)
                if ((e.flags & 0x3f) == 4 && (rd32(e.inst + 0x10) & 0x20) && std::find(std::begin(kTiles), std::end(kTiles), e.key) != std::end(kTiles)) { chosen = e.key; break; }
        }
        main_chosen.store(chosen, std::memory_order_relaxed);
    }
    if (main_menu.exchange(on) != on) std::fprintf(stderr, "menu: the main menu %s\n", on ? "(its Manual hidden and out of reach)" : "left");
}
extern "C" int ff_main_menu(uint32_t* chosen, int rect[4]) {
    if (!main_menu.load(std::memory_order_relaxed)) return 0;
    if (chosen) *chosen = main_chosen.load(std::memory_order_relaxed);
    if (rect) for (int k = 0; k < 4; k++) rect[k] = manual_rect[k].load(std::memory_order_relaxed);
    return 1;
}
extern "C" int ff_anark_touch_state(uint32_t* texts) {
    if (!g_mem) return 0;   // (the launcher draws through ff_compose before the game's memory exists)
    constexpr uint32_t kCombat = 0x7DFBB3B0u, kMovement = 0x6DFE3B1Eu;
    constexpr uint32_t kStart = 0x060D210Du;
    thread_local std::vector<RfAnarkQuad> q(4096);
    const int n = ff_anark_touch_quads(q.data(), static_cast<int>(q.size()));
    MainMenuUpdate(q.data(), n);
    // radar_in: the movies holding the radar. The HUD's own movie is never a menu (2026-12-02, the user's video of the
    // training's "keep the allied Mech alive" part: there the HUD's movie also holds texts inside buttons, its weapon
    // panel's ammo count, and the whole touch screen was drawn over the view as a menu, its radar's picture being the
    // top screen's copy of the scene by then: "2 screens appearing")
    // scores: a mission's results there, a row for each player with its score, is not a menu either (2026-12-12, the user's
    // clip of a mission's end, its rows drawn over the top screen's results: "keep the top screen displayed as is
    // originally and have none of the bottom screen elements"): nothing of it is shown. Told by its texts: the rows'
    // names, scores and numbers and no other; with any other (Retry and Quit) it is a menu (2026-12-13, the user's save in
    // the lobby, "something missing from the screen about getting the mission ready to go": the lobby's "Preparing" is the
    // score's text too, and Customize, READY and the hints were left out with it)
    constexpr uint32_t kScore = 0xB455296Du, kPlayer = 0x3A940CC5u, kNumber = 0x000002C9u, kModsWon = 0x36062976u, kModsStatus = 0xCE02F1C6u;
    bool scores[32] = {}, others[32] = {}, won = false;
    bool radar = false, has_text[32] = {}, footer[32], radar_in[32] = {}, controls = false;
    for (bool& f : footer) f = true;
    for (int i = 0; i < n; i++) {
        const int L = q[static_cast<std::size_t>(i)].layer & 31;
        const RfAnarkQuad& a = q[static_cast<std::size_t>(i)];
        float top = -1e9f;
        for (int k = 0; k < 4; k++) top = std::max(top, a.bx[k]);
        // (a footer of button hints is a movie of the second render context, layer + 16; a menu of the main one still
        // sliding up from the screen's bottom is not one: 2026-12-04, the Campaign submenu once never read as a menu)
        // (nor because of a clear piece higher up, the "Press A to Skip" left in the hints' movie: 2026-12-13)
        if ((top > 35.f && a.rgba[3] > .04f) || !(L & 16)) footer[L] = false;
        // (a text that can be seen: 2026-12-12, once in some twenty runs the MODs' panels had closed, faded out, and their
        // "OK" still counted: the touch screen went on reading as a menu, the card behind that text a small dark square
        // over the commander's message after it)
        const bool seen = a.kind != 4 || a.rgba[3] > .04f;
        if (a.kind == 4 && !seen) {
            static const bool on = std::getenv("PWR_FF_END_LOG") != nullptr; static uint32_t told;
            if (on && told != a.key) { told = a.key; std::fprintf(stderr, "end: the touch screen's text %08x all but clear (opacity %.4f)\n", a.key, a.rgba[3]); }
        }
        if (a.kind == 4 && a.button && seen && !SkipHint(a.key)) has_text[L] = true;
        if (a.kind == 4 && (a.key == kCombat || a.key == kMovement)) controls = true;
        if (a.kind == 4 && a.key == kScore) scores[L] = true;
        if (a.kind == 4 && a.key != kScore && a.key != kPlayer && a.key != kNumber) others[L] = true;
        if (a.kind == 4 && seen && (a.key == kModsWon || a.key == kModsStatus)) won = true;
        if (a.kind == 4 && a.key == kStart) { if (texts) { texts[0] = kStart; texts[1] = texts[2] = texts[3] = 0; } return 3; }
        if (a.kind == 2 && (a.tex << 3) >= 0x18000000u && (a.tex << 3) < 0x18600000u) radar = radar_in[L] = true;
    }
    for (int L = 0; L < 32; L++) if (scores[L] && !others[L]) has_text[L] = false;
    mods_won.store(won, std::memory_order_relaxed);
    int nt = 0; bool menu = false;
    int teams_layer = -1; bool other_menu = false;
    for (int i = 0; i < n; i++) {
        const RfAnarkQuad& a = q[static_cast<std::size_t>(i)];
        if (a.kind == 4 && a.key == 0xC299DDB3u && a.rgba[3] > .04f) teams_layer = a.layer & 31;
    }
    for (int i = 0; i < n; i++) {
        const RfAnarkQuad& a = q[static_cast<std::size_t>(i)];
        const int L = a.layer & 31;
        if (!has_text[L] || footer[L] || radar_in[L]) continue;
        if (L != teams_layer) other_menu = true;
        menu = true;
        if (texts && a.kind == 4 && a.key && nt < 4 && (nt == 0 || texts[nt - 1] != a.key)) texts[nt++] = a.key;
    }
    if (texts) for (int i = nt; i < 4; i++) texts[i] = 0;
    controls_shown.store(menu && controls, std::memory_order_relaxed);
    teams_only.store(menu && teams_layer >= 0 && !other_menu, std::memory_order_relaxed);
    {   // The log (2026-12-04, the user's video: the Campaign submenu never drawn, the touch screen read as showing nothing
        // for 9 s): texts in the touch screen's movies but no menu or HUD read for 3 s, once a time: what each movie held
        static double since = -1.0; static bool told;
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); const double t = ts.tv_sec + ts.tv_nsec * 1e-9;
        bool any = false; for (bool h : has_text) any |= h;
        if (!menu && !radar && any) {
            if (since < 0.0) since = t;
            if (!told && t - since > 3.0) {
                told = true;
                std::fprintf(stderr, "menu: texts on the touch screen but no menu read for 3 s; its movies:\n");
                for (int L = 0; L < 32; L++) {
                    int count = 0; float b[4] = {1e9f, 1e9f, -1e9f, -1e9f}, a0 = 1e9f, a1 = -1e9f; uint32_t keys[3] = {}; int nk = 0;
                    for (int i = 0; i < n; i++) {
                        const RfAnarkQuad& a = q[static_cast<std::size_t>(i)];
                        if ((a.layer & 31) != L) continue;
                        count++; a0 = std::min(a0, a.rgba[3]); a1 = std::max(a1, a.rgba[3]);
                        for (int k = 0; k < 4; k++) { b[0] = std::min(b[0], a.bx[k]); b[1] = std::min(b[1], a.by[k]); b[2] = std::max(b[2], a.bx[k]); b[3] = std::max(b[3], a.by[k]); }
                        if (a.kind == 4 && nk < 3 && (nk == 0 || keys[nk - 1] != a.key)) keys[nk++] = a.key;
                    }
                    if (!count) continue;
                    const u32 slot = SlotAt(static_cast<u32>(L & 15));
                    std::fprintf(stderr, "menu:   layer %d (slot flags %08x): %d quads, texts %08x %08x %08x, inside %.0f..%.0f x %.0f..%.0f, opacity %.2f..%.2f%s%s%s\n",
                                 L, Heap(slot) ? rd32(slot + 0x58) : 0u, count, keys[0], keys[1], keys[2], b[0], b[2], b[1], b[3], a0, a1,
                                 has_text[L] ? ", texts in buttons" : "", footer[L] ? ", read as a footer" : "", radar_in[L] ? ", read as the HUD's radar" : "");
                }
            }
        } else { since = -1.0; told = false; }
    }
    return menu ? 2 : radar ? 1 : 0;
}
