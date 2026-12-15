// Federation Force's interface as the game holds it (2026-11-24, the user's "option B": the touch screen's menus rebuilt
// from the game's own objects, not copied). The game's menus are Anark movies; found from memory snapshots of the file
// select (work/re: memsnap.py, anark_movies.py, anark_match.py), USA release:
//
//   0x866000   9 render layers' movie slots (pointers; 0 for none). A slot: +0x00 its scene, +0x04 its root record,
//              +0x58 flags: bit 0 loaded, bit 16 shown, bit 24 on the touch screen (0x01010001: shown there). 0x86CF00
//              lists every loaded movie's slot (the title, the main menu, the lobby, the pause menu...).
//   scene      +0x0C its root instance.
//   instance   0xA4 bytes: +0x00 its record, +0x04 its children's block, +0x08 its parent instance; its world matrix,
//              translation at +0x54, +0x58, +0x5C (the touch screen's pixels from its middle, y up; z -600, the footer's
//              -1020). A block: a 0x14-byte header, then instances one after another, as many as point back at their
//              records.
//   record     12 bytes: flags (low byte the kind: 0xC4 a text, 0xC7 a symbol's instance, e.g. a button; 0xC2 a group,
//              0xC5 a component, 0xC6 a hit region, 0xC0 an image), its instance, its definition.
//   text def   +0x60 the string's key (language-independent: "Reset Blacklist" 0xEAED4759, "New" 0x8C60571D,
//              "Accept" 0x95C0E1EB), +0x70 the string (UTF-16) in the language in effect.
//
// The game draws each element with its world matrix as the Anark shader's c8..c10 (translation in their w), so a draw is
// matched to its element by that translation (pica.c records it, RfOverlayDraw.model): ff_screen.cpp then knows what
// each draw is (its movie, its button, its text) and draws only what belongs on the top screen.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include "rf.h"
#include "cpu.h"
extern "C" {
#include "kernel.h"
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
constexpr u32 kInstanceSize = 0xA4, kBlockHeader = 0x14;

bool Heap(u32 a) { return a >= 0x14000000u && a < 0x18000000u && k_region_state(a) != 0; }
float F(u32 a) { const u32 b = rd32(a); float f; std::memcpy(&f, &b, 4); return std::isfinite(f) ? f : 0.f; }

void Walk(u32 root, int layer, std::vector<RfAnarkNode>& out) {
    // breadth-first, from the root's instance; at most 2000 elements a movie (the file select has 66)
    std::vector<std::pair<u32, u32>> queue{{root, 0}};
    for (std::size_t q = 0; q < queue.size() && out.size() < 4000 && queue.size() < 2000; q++) {
        const u32 inst = queue[q].first, parent = queue[q].second;
        if (!Heap(inst)) continue;
        const u32 rec = rd32(inst);
        if (!Heap(rec) || rd32(rec + 4) != inst) continue;
        RfAnarkNode n{};
        n.inst = inst; n.parent = parent; n.flags = rd32(rec); n.layer = layer;
        n.x = F(inst + 0x54); n.y = F(inst + 0x58); n.z = F(inst + 0x5C);
        const u32 def = rd32(rec + 8);
        n.key = (n.flags & 0xff) == 0xC4 && Heap(def) ? rd32(def + 0x60) : 0;
        out.push_back(n);
        const u32 block = rd32(inst + 4);
        if (!Heap(block)) continue;
        for (u32 k = 0; k < 64; k++) {
            const u32 child = block + kBlockHeader + kInstanceSize * k;
            if (!Heap(child)) break;
            const u32 crec = rd32(child);
            if (!Heap(crec) || rd32(crec + 4) != child) break;
            queue.push_back({child, inst});
        }
    }
}

}  // namespace

// Every element of the movies shown on the touch screen, each with its layer (0..8)
extern "C" int ff_anark_touch_nodes(RfAnarkNode* out, int max) {
    if (!g_mem) return 0;   // (the launcher draws through ff_compose before the game's memory exists)
    std::vector<RfAnarkNode> nodes;
    for (u32 i = 0; i < kLayerCount; i++) {
        const u32 slot = SlotAt(i);
        if (!Heap(slot) || (rd32(slot + 0x58) & kShownOnTouchScreen) != kShownOnTouchScreen) continue;
        {   // (drawn only while its holder, slot +0x10, has its flag +0x24: anark_draw.cpp HolderDraws)
            const u32 holder = rd32(slot + 0x10);
            if (Heap(holder) && !(rd32(holder + 0x24) & 0xFF)) continue;
        }
        const u32 scene = rd32(slot);
        if (!Heap(scene)) continue;
        Walk(rd32(scene + 0xC), static_cast<int>(i), nodes);
    }
    const int n = static_cast<int>(std::min<std::size_t>(nodes.size(), static_cast<std::size_t>(max)));
    for (int i = 0; i < n; i++) out[i] = nodes[i];
    return n;
}
