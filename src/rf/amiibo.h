// Federation Force's amiibo rewards without amiibo (2026-12-09, the user: "turn all the amiibo unlocks on by default
// and add the amiibo switches in the menu"). Two Paint Jobs screens take an amiibo (their Y, "Place amiibo!"), each
// turning the scanned figure into one paint job (0x613198 and 0x5542EC): the campaign's (0x7AAB00's list; owned when
// the byte at the game object (*0x80DE70) + 0x2F00 + 0x0A + id is 0) and the second one, Blast Ball's (0x7A807C's
// list, its unlocks Blast Ball feats; owned when the word at + 0x3140 + 0x84 + 4 * id is not 0). A figure switched on
// here makes the screens' lists see its paint jobs as owned (rf/ff_patches.cpp hooks their two reads); the save
// writers (0x1E4F10, 0x1E50F8) still see the save's own, so nothing is written to the saves.
// Shared by the menu (overlay.cpp) and the runtime; header-only.

#pragma once

#include <array>
#include <atomic>

namespace MSR::Amiibo {

struct Figure {
    const char* name;       ///< the amiibo
    const char* rewards;    ///< what it gives, as the menu says it
    int paint_job;          ///< the campaign's paint job (its id)
    int blast_ball;         ///< Blast Ball's
};

/// In the menu's order; a figure's bit in `enabled` is its index. Any amiibo not named here gives the campaign's
/// X-ray and Blast Ball's Skull; the Mario figures give X-ray too.
inline constexpr std::array<Figure, 10> Figures = {{
    {"Samus", "Bounty Hunter paint job, Samus in Blast Ball", 0x1A, 0x16},
    {"Zero Suit Samus", "Zero Suit paint job, Zero Suit in Blast Ball", 0x1B, 0x17},
    {"Metroid", "Flying Life-Form paint job, Floating Parasite in Blast Ball", 0x1C, 0x18},
    {"Mario", "X-ray paint job, Mario in Blast Ball", 0x19, 0x13},
    {"Luigi", "X-ray paint job, Luigi in Blast Ball", 0x19, 0x12},
    {"Peach", "X-ray paint job, Peach in Blast Ball", 0x19, 0x14},
    {"Rosalina", "X-ray paint job, Rosalina in Blast Ball", 0x19, 0x15},
    {"Bowser", "X-ray paint job, Bowser in Blast Ball", 0x19, 0x10},
    {"Bowser Jr.", "X-ray paint job, Bowser Jr. in Blast Ball", 0x19, 0x11},
    {"Any other amiibo", "X-ray paint job, Skull in Blast Ball", 0x19, 0x19},
}};

inline constexpr unsigned All = (1u << Figures.size()) - 1u;

/// The figures counted as scanned (bits by Figures' index): all of them unless the player turns some off.
inline std::atomic<unsigned> enabled{All};

}  // namespace MSR::Amiibo
