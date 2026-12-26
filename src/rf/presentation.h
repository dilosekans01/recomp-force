// Copyright 2026 Samus Returns port
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// State shared by the frontend, core (layout, touch, HID) and the Vulkan renderer for the
// single-screen Samus Returns presentation. Header-only and inert until the frontend sets
// `enabled`, so builds without the game folder behave exactly like upstream.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace MSR::Presentation {

/// Single 16:9 screen: the top screen fills the window and the bottom screen's HUD elements
/// (energy, missiles, Aeion, map, DNA and Metroid counts) are composited onto it.
inline std::atomic<bool> enabled{false};

/// Widen the top screen to 16:9: depth-tested world draws are squeezed by NativeAspect /
/// WideAspect before clipping, revealing more of the level, and presentation stretches it back.
inline std::atomic<bool> widescreen{true};

inline constexpr float NativeAspect = 400.f / 240.f;
inline constexpr float WideAspect = 16.f / 9.f;
inline constexpr float WideScale = NativeAspect / WideAspect; // 15/16

/// Ultrawide: with widescreen, the view fills a window wider than 16:9, up to 32:9, the squeeze
/// following it; off, it stays 16:9 there, with bars at the sides. Everything stays on the one
/// screen: the HUD at the view's corners, the menus centered.
inline std::atomic<bool> ultrawide{true};
inline constexpr float UltraAspect = 32.f / 9.f;
/// Fill 16:10 (recomp-force, #38): with widescreen, in play, the view fills a window taller than 16:9,
/// down to 16:10 (the Steam Deck, most laptops, a Mac in fullscreen), with 16:9's width and more of
/// the level above and below; off, it stays 16:9 there, with bars above and below.
inline std::atomic<bool> fill_16_10{true};
inline constexpr float TallAspect = 16.f / 10.f;
/// The view's aspect in effect, set by the single-screen layout from the window (recomp-force's
/// compositor.cpp): 16:10 to 32:9 with widescreen, else 5:3.
inline std::atomic<float> view_aspect{WideAspect};
/// The narrowest view at its full height: 16:9 with widescreen, else the 3DS's 5:3. A view wider than it
/// shows more at the sides; one narrower (16:10) keeps its width and shows more above and below.
inline float ViewFloor() {
    return widescreen.load(std::memory_order_relaxed) ? WideAspect : NativeAspect;
}
/// The squeeze of the world draws across the view: NativeAspect / its aspect (WideScale at 16:9, and at
/// 16:10, which keeps 16:9's width).
inline float ViewScale() {
    const float a = view_aspect.load(std::memory_order_relaxed);
    return NativeAspect / std::max(a, ViewFloor());
}
/// The squeeze up the view: 1 down to 16:9, 0.9 at 16:10 (a ninth more of the level above and below).
inline float ViewScaleV() {
    const float a = view_aspect.load(std::memory_order_relaxed);
    return a / std::max(a, ViewFloor());
}

/// The player's camera zoom: above 1 closer, below 1 wider. It scales the top screen's world draws
/// (the depth-tested draws the widescreen squeeze takes; the sky and other backdrops, drawn
/// without depth test, keep filling the screen) and leaves 2D layers and the HUD as they are.
inline std::atomic<float> zoom{1.f};
/// The scale in effect, set by the renderer each frame: the zoom in play, eased in and out, and
/// 1 on the title screens (renderer_vulkan.cpp DrawRfScreens).
inline std::atomic<float> world_zoom{1.f};
/// recomp-force: the game draws everything a view wider than the 3DS's shows (widescreen, ultrawide,
/// a zoom below 1), its camera's field of view widened for it (camera_fov.cpp). Off (the menu's
/// "Draw only the 3DS's view"), as in the emulator-based 1.x: it draws what the 3DS's own view
/// shows, and objects appear at the edges as they come within it; fewer draws.
inline std::atomic<bool> wide_culling{true};

/// HUD element size relative to the game's own pixels (1 = same size as on the 3DS).
inline std::atomic<float> hud_scale{.6f};
inline std::atomic<float> hud_opacity{1.f};
inline std::atomic<float> minimap_opacity{0.85f};
inline std::atomic<float> minimap_brightness{1.f};   ///< 1-2: the map's colors brightened (recomp-force)
inline std::atomic<float> minimap_size{1.15f};
inline std::atomic<bool> show_minimap{true};
inline std::atomic<bool> show_counters{true};
inline std::atomic<bool> show_abilities{true};
/// On a view wider than 16:9 (ultrawide), the HUD's corners are those of its middle 16:9.
inline std::atomic<bool> hud_within_16_9{false};
/// recomp-force: the Mech's cockpit frame and its lights around the view in play (the HUD page; pica_sw.c)
inline std::atomic<bool> show_cockpit{true};
/// The frames-a-second counter shown (at the view's top middle; the overlay draws it): what the port puts there goes under it
inline std::atomic<bool> show_fps{false};
/// recomp-force: the field of view in play, up and down in degrees (the game's 60 to 120; rf/ff_screen.cpp CameraUpdateHook)
inline std::atomic<float> field_of_view{60.f};
/// recomp-force: where the HUD's life bar, score, area map and AUX ammo go in play (0 top left, 1 top right, 2 bottom left;
/// rf/ff_screen.cpp HudPieceRect); pieces in one place stack from its edge in that order
inline std::atomic<int> hud_place[4]{0, 1, 2, 1};

/// recomp-force's sticks (the Controls tab's Sticks and Aiming; native/runtime/rf/ff_patches.cpp hands them to input.c
/// and the game): each stick's dead zone (a share of full tilt), the right stick's aim speeds in degrees a second at full
/// tilt, its curve (1 = linear), and Original aiming (the game's own speeds, dead zone and fast turn).
inline std::atomic<float> stick_deadzone_left{.05f};
inline std::atomic<float> stick_deadzone_right{.05f};
inline std::atomic<float> aim_speed_x{200.f};
inline std::atomic<float> aim_speed_y{120.f};
inline std::atomic<float> aim_curve{2.f};
inline std::atomic<bool> aim_original{false};
/// Both sticks as a 3DS with a Circle Pad Pro gives them, as Azahar passes them (input.c): the dead zones, aim speeds and
/// curve above unused, the game's own aiming
inline std::atomic<bool> sticks_as_3ds{true};
/// The mouse aims in play (recomp-force): sensitivity 1 = 0.044 degrees a count, as PrimeRecomp's
inline std::atomic<bool> mouse_aim{true}, mouse_invert{false};   // recomp-force: the mouse aims in play
inline std::atomic<float> mouse_sens{1.f};
/// The controller's sticks as they are (left x, y, right x, y; -1..1, y up), for the Controls tab's pictures.
inline std::atomic<float> stick_raw[4] = {};

/// Height of the bottom-screen panel (pause menu, file select...) relative to the game view.
inline std::atomic<float> panel_scale{1.f};
/// The pause screen (the touch screen's menus over play) laid out over the whole window: its bars and backgrounds to
/// the window's edges, its buttons, text and columns keeping their shape at the sides and middle, the map wider.
inline std::atomic<bool> fit_pause{true};

/// Opacity of the dark card behind the title menus (file select, gallery...), which are drawn
/// without their backdrop over the game view.
inline std::atomic<float> menu_backdrop{.75f};

/// recomp-force's picture: the game's glow (1 = as drawn), HDR output and its brightness (nits, 0 = the display's).
inline std::atomic<float> bloom{.75f};
inline std::atomic<bool> hdr{false};
inline std::atomic<float> hdr_peak{0.f};
inline std::atomic<float> hdr_paper{0.f};
/// FXAA on the game's picture, texture packs filtered smoothly, and the picture's brightness, contrast and saturation (1 = as drawn).
inline std::atomic<bool> fxaa{false};
inline std::atomic<bool> smooth_packs{false};
inline std::atomic<float> brightness{1.f};
inline std::atomic<float> contrast{1.f};
inline std::atomic<float> saturation{1.f};
/// recomp-force's stereoscopic 3D (#17): 0 off, 1 side by side at half width, 2 at full width (PlayerSettings::stereo);
/// the 3DS's 3D slider (0..1) and the eyes swapped.
inline std::atomic<int> stereo{0};
inline std::atomic<float> stereo_depth{1.f};
inline std::atomic<bool> stereo_swap{false};

/// What the bottom screen is showing, classified from its pixels by the renderer.
enum class Bottom : int {
    Unknown, ///< Nothing classified yet: hidden.
    Hud,     ///< Gameplay HUD: composite its elements onto the game view.
    Logo,    ///< Idle emblem shown during cutscenes and loading: hidden.
    Menu,    ///< Framed menus (pause, file select): the whole screen as a centered panel.
    Prompt,  ///< Text on the bare backdrop (title prompt, prologue): floating, like subtitles.
};
inline std::atomic<int> bottom{static_cast<int>(Bottom::Unknown)};

/// Which framed menu is showing, for touch navigation targets.
enum class Page : int {
    Other,
    PauseMap,   ///< Pause menu, map page (toolbar at the bottom)
    PauseSamus, ///< Pause menu, Samus page (equipment grid)
    MapPins,    ///< Pause menu, map pins tool (pins along the bottom)
    FileList,   ///< File select, choosing a file
    FileOpen,   ///< File select, a file opened (Continue, New Game, Options; copy and delete)
    Gallery,    ///< Gallery viewer: the art on the top screen, only its counter on the bottom
};
inline std::atomic<int> page{static_cast<int>(Page::Other)};

/// The gameplay HUD's beam slots (bottom screen, right): 0 the Aeion ability, i.e. the usual
/// beam; 1 the Ice Beam; 2 the Grapple Beam. One is lit at a time; tapping another lights it.
/// The lit one (-1: not known) and the ones holding an item (bits), as the HUD last showed
/// them with the row lit: in Morph Ball the game grays it out and they are kept.
inline std::atomic<int> beam_slot{-1};
inline std::atomic<int> beam_slots{0};

/// Touch navigation (Tab, or L3 in the menus): the touch screen is shown and a highlight, moved with the D-pad
/// or left stick, marks where A taps. A rectangle (native bottom-screen pixels) when snapping
/// between known buttons, otherwise a free cursor at touch_x/touch_y.
inline std::atomic<bool> touch_mode{false};
inline std::atomic<int> touch_x{160};
inline std::atomic<int> touch_y{120};
inline std::atomic<int> touch_x0{0}, touch_y0{0}, touch_x1{0}, touch_y1{0};

/// The file select's footer buttons chosen with the D-pad (recomp-force's compositor, 2026-11-17): the name hash of the
/// icon of Copy (ButtonSelectCopyIcon) or Delete (ButtonSelectEraseIcon) the D-pad is on, 0 for none.
inline std::atomic<uint32_t> footer_focus{0};
/// The pause menu's touch buttons chosen with the D-pad (recomp-force's compositor): the chosen one's icon name hash
inline std::atomic<uint32_t> pause_focus{0};
/// The pause map's world map shows (recomp-force's compositor, from the game's interface): SR388's areas, the Teleport
/// Station's too. The pixels read it as the map pins page; its controls are the game's own.
inline std::atomic<bool> world_map{false};

/// A tap injected into the touch screen until this steady-clock time (ns), at tap_x/tap_y.
inline std::atomic<long long> touch_tap_until{0};
/// The touch screen is held at tap_x/tap_y (touch navigation, A held: drag).
inline std::atomic<bool> touch_hold{false};
inline std::atomic<int> tap_x{0};
inline std::atomic<int> tap_y{0};

/// Where the bottom-screen panel is drawn, in framebuffer pixels (for the overlay's hints).
inline std::atomic<int> panel_x0{0}, panel_y0{0}, panel_x1{0}, panel_y1{0};

/// Emulated time (us) when the game last saw Start pressed (HID). From gameplay it opens the
/// pause menu, whose first frames are its text over a still-black screen: the renderer must not
/// take them for a prompt.
inline std::atomic<long long> start_pressed_us{-1};

/// The title menus' bottom-screen backdrop was left out of the last bottom frame
/// (vk_rasterizer.cpp): the panel is composited as drawn over black, letting the game show
/// through.
inline std::atomic<bool> backdrop_removed{false};

/// The player asked to see the whole bottom screen (to touch the map, for instance).
inline std::atomic<bool> force_panel{false};

/// The bottom-screen panel is on screen, so touches should reach the game.
inline std::atomic<bool> panel_visible{false};

/// A menu over play that no Start press opened (an elevator's map, recomp-force's compositor): the pause menu's control
/// hints stay away.
inline std::atomic<bool> menu_unasked{false};

/// The settings overlay is open: the game keeps running but receives no input.
inline std::atomic<bool> block_game_input{false};

} // namespace MSR::Presentation
