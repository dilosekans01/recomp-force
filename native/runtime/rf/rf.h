/* Samus Returns' own features on recomp-force, as the emulator-based build has them (src/rf): the player's settings,
 * the amiibo extras and cheats. C interface for the runtime; the parts live in runtime/rf/ (C++, sharing src/rf's
 * headers). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Reads the launcher's settings (user/rf/settings.ini, [General]) into the settings overlay (overlay_host.cpp), which
   publishes them: the single-screen presentation's options, the extras, the frame rate. Missing keys keep the main
   build's defaults. Returns 0 when the file was read. */
int rf_settings_load(const char *path);
/* Game frame rate the settings ask for (30, 60, 90, 120 or 144). */
int rf_settings_frame_rate(void);
/* The game's releases the port runs, by title ID (main.c, from the dump): one code and the same files, but for the file
   with their IDs (ini/skuinfo) */
#define RF_PROGRAM_USA 0x000400000016E300ull
#define RF_PROGRAM_EUR 0x0004000000175200ull
#define RF_PROGRAM_JPN 0x000400000016CE00ull
extern uint64_t g_program_id;
/* The game's language (a 3DS system language: 1 English, 2 French, 5 Spanish, 3 German, 4 Italian, 8 Dutch) and the
   console region (1 USA, 2 Europe): the European release's, or what the language needs */
int rf_settings_language(void);
int rf_settings_region(void);
/* The hash (FNV-1a) of n of the game's characters (UTF-16) at a guest address: how the port knows the game's sentences it
   says otherwise, in each language (anark_draw.cpp, ff_patches.cpp) */
uint32_t ff_text_hash(uint32_t text, uint32_t n);
int rf_settings_wide_culling(void);          /* the game draws all of a wider view (the menu's "Draw only the 3DS's view" off) */
/* The player's name in the game's lobbies (its screen name from the friends service, frd:u GetMyScreenName, and the
   console's user name): settings.ini [General] player_name, at most 10 characters; "Player" when none is given */
const char *rf_settings_player_name(void);
/* local play over the internet: settings.ini [General] join_address, "host[:port],...": hosts a search asks besides this
   network's (the menu's Join address; uds.c) */
void rf_settings_join_address(char *out, size_t size);
/* online rooms (uds_online.c): settings.ini [General] online_mode (0 off, 1 direct first, 2 relay only), online_public
   (this copy's rooms listed for everyone), room_code (a room to join; empty: the public rooms are shown) */
int rf_settings_online_mode(void);
int rf_settings_online_public(void);
void rf_settings_room_code(char *out, size_t size);
void rf_state_quick_save(void);             /* state.c: the settings' Quick save and Quick load (main thread) */
void rf_state_quick_load(void);
const char *rf_state_message(void);          /* state.c: "Saved", "Loaded"... once, for the screen */
int rf_fxaa(void);                           /* FXAA on the game's picture (#51) */
int rf_smooth_packs(void);                   /* texture packs' textures filtered smoothly (#51) */
int rf_grade(float *v);                      /* brightness, contrast, saturation into v[0..2] (#25); 0 when all are 1 */
float rf_bloom(void);                        /* the player's Bloom setting, 1 = the game's glow as drawn */
int rf_hdr(float *peak, float *paper);       /* HDR on; its brightness in nits (0 = the display's) */
/* stereoscopic 3D (#17): 0 off, 1 side by side at half width (each eye squeezed into half the window: 3D TVs, Acer
   SpatialLabs), 2 side by side at full width (each eye half the window at its own shape: VR viewers, a double-wide
   window); *depth the 3DS's 3D slider (0..1), *swap the eyes swapped (the right eye on the left) */
int rf_stereo(float *depth, int *swap);
int  rf_settings_save(void);           /* the overlay's player settings back into the settings file; 0 when written */
const char *rf_settings_file(void);    /* settings.ini */

/* recomp-force's exit code asking the launcher to start it again (the overlay's Restart) */
#define RF_EXIT_RESTART 75
#define RF_EXIT_LAUNCHER 76   /* the game's menu: Open the launcher (the Switch) */

/* ---- Discord Rich Presence (discord.cpp; the Game tab's setting). Not in the Android app. ---- */
void rf_discord_start(int launcher);         /* the connection to the Discord app: the launcher's ("In the launcher") or the game's */
void rf_discord_hold(int held);              /* the launcher while the game runs: its presence cleared, its connection closed */
void rf_discord_scenario(const char *path);  /* layered_fs.cpp: a package read whole (packs/maps/<scenario>/<scenario>.pkg: the area) */
void rf_discord_tick(void);                  /* main.c, every 2 s on the main thread: the Metroids left (FF: mission, players) */
int rf_discord_available(void);              /* a build with the project's Discord application (the menu's switch) */
void rf_discord_stop(void);                  /* the end: the presence cleared */
/* The area a map folder is in, as the game's pause map names it ("s050_area5": "Area 4"), NULL for other folders */
const char *rf_scenario_area(const char *scenario);
/* Bug reports from the game's menu (launcher.cpp, the REPORT tab): its user folder at the start, each frame's news
   for the menu (overlay_host.cpp), and a report under way stopped when the game closes */
void rf_report_game_start(const char *user_dir);
void rf_report_tick(void);
void rf_report_stop(void);

/* ---- game mods (mods.cpp, layered_fs.cpp; the launcher's Mods and Textures tabs) ---- */
/* The user folder (ending in '/'), settings.ini and recomp-force's folder; then, before the dump is read, the enabled
   mods and texture packs (the packs only when none were given with --texture-pack) */
void rf_mods_init(const char *user, const char *settings, const char *exe);
void rf_mods_boot(int packs_given);
int  rf_mods_exheader(uint8_t *ex, size_t size);             /* 1: the first mod's exheader.bin is in ex */
int  rf_mods_code(uint8_t **code, uint32_t *size, uint32_t room);   /* 1: changed (code.bin, IPS, BPS), -1: does not fit */
/* The RomFS the game reads: the dump's level-3 image, or one rebuilt with the mods' files (rf_romfs_layered) */
int      rf_romfs_open(const char *dump, uint64_t offset, uint64_t size);
int      rf_romfs_layered(void);
uint64_t rf_romfs_size(void);
size_t   rf_romfs_read(uint64_t offset, size_t length, uint8_t *out);
/* A read of the game file for the game failed (fs.c, rf_romfs_read): the log names the file and why (dump_error) */
void     rf_romfs_read_failed(uint64_t offset, uint64_t length);

/* Rewrites the game's instructions for the extras that are on (src/rf/cheats.h Patches: galleries, Fusion Mode, the
   Fusion suit, Hard Mode), after .code is in memory. The recompiled code hands each rewritten word to interp.c. */
void rf_apply_patches(void);
/* Once the native code is loaded: the functions holding the words it does not check (patches added since players
   built theirs) run on the interpreter. */
void rf_patches_module_loaded(void);
void rf_draw_lists_install(void);   /* the level's pieces past the 3DS's budget of 300, for the wider view (draw_lists.cpp) */

/* ---- the single 16:9 screen (compositor.cpp; the emulator-based build's DrawRfScreens) ---- */
/* One quad over the view, in window (drawable) pixels: a region of the bottom screen (style[3] = mode 0 plain,
   1 luma-keyed, 3 drawn over black), a solid fill (mode 2), or a sprite of one of the game's atlases (source 3; mode 4
   an additive one tinted, 5 tinted by color, 6 additive tinted by color). rf.frag reads these as they are. */
typedef struct {
    float dst[4];     /* x, y, w, h */
    float src[4];     /* bottom screen u0, v0, u1, v1 (0..1, screen-oriented) */
    float style[4];   /* opacity, key low (mode 3: gain), key high, mode */
    int feather;      /* soft edge in percent of the quad; bits 8-11 keep the left, top, right, bottom edges hard */
    int circle;       /* circular mask radius in percent (0: none) */
    int source;       /* 1: the beam slots as held (video.c's copy of the bottom screen before R, rf_beams_held);
                         2: the menu as last seen (video.c's copy of the bottom screen while it read as one, rf_menu_live);
                         3: one of the game's atlases, atlas (rf_gui_atlas; src in it, 0..1) */
    int atlas;        /* source 3: RF_ATLAS_* */
    float color[4];   /* fill color */
    int turn;         /* src turned in dst by quarter turns (RfGuiItem.turn; rf.vert) */
} RfQuad;

typedef struct {
    float top[4];     /* where the top screen goes (x, y, w, h): the view, moved aside in the gallery */
    float panel[4];   /* the bottom screen's panel (menus; touches map into it while rf_panel_visible()) */
    const RfQuad *quads;   /* to draw after the top screen, in order; valid until the next call */
    int count;
} RfFrame;

/* Metroid Prime: Federation Force's single screen (ff_screen.cpp): what compositor.cpp's rf_compose, rf_single_layout,
   rf_panel_visible and rf_touch_toggle do when the game is not Samus Returns */
void ff_compose(const uint8_t *bottom, double now, float ww, float wh, RfFrame *out);
void ff_single_layout(float ww, float wh, float top[4], float panel[4]);
int  ff_panel_visible(void);
void ff_touch_toggle(void);

void rf_set_single(int on);       /* the single-screen layout is on: widescreen squeeze, backdrop skip, compositor */
int  rf_single(void);
float ff_ui_squeeze(void);          /* ff_screen.cpp: the game's top-screen 2D squeezed along the screen by this (its wider view) */
/* Federation Force's menus on the top screen (pica.c records the touch screen's draws, ff_screen.cpp picks and places
   them). A recorded draw: its bounds in the touch screen's color buffer (x0, y0, x1, y1: x across the screen's height,
   0..240, y along its width, 0..320 from the screen's RIGHT edge), texture 0 (address, size 0x082, format, unit enables
   0x080), vertex count, blend 0x101, stage 0's constant color, shader entry. */
typedef struct { float box[4]; uint32_t tex, dim, fmt, texon, n, blend, konst, entry; int ok; float model[12]; uint32_t cbuf, cdims, fb[5]; } RfOverlayDraw;   /* fb: its 0x116, 0x117, 0x11C, 0x11D, 0x11E */   /* model: the Anark shader's c8..c10 (its element's matrix, translation in w) */   /* ok: 1 box known, 0 not, -1 another target (never drawn again) */
/* What ff_screen.cpp wants of it: drawn or not, and moved by (dx, dy) of the touch screen's pixels before it is placed */
typedef struct { int keep; float dx, dy; int own_target, alpha_from_color, cropped; float crop[4]; int dialog, kept, top; float shadow; float stretch, stretch_c; float grow, grow_x, grow_y; float alpha; } RfOverlayMove;   /* alpha (> 0): its opacity this, not the game's */   /* grow (> 0): scaled by this around (grow_x, grow_y), then stretch (> 0): its y (the buffer's, across the screen) widened by this around stretch_c, then dx dy */   /* shadow: drawn first in black, its opacity times this (the menu's pass) */   /* kept: (a quad) its texture
                                                                             is the map's picture kept on the GPU (pica.c map_hook) */   /* cropped: (a quad) only its
                                                                             part inside crop (bx0, by0, bx1, by1) drawn */   /* alpha_from_color: its black
                                                                             drops out (its alpha from its red and blue) */   /* own_target: drawn again into its own target as
                                                                             it was (an off-screen picture a later draw shows) */
/* The placement of the kept draws in the top screen's color buffer (240 x 400): scale across (sx) and along (sy) the
   screen, offset (x0, y0); and up to 8 backings drawn behind them (x0, y0, x1, y1 in the top screen's color buffer),
   in one color (RGBA 0..1). 0 when no menu goes on the top screen. */
#define RF_OVERLAY_CARDS 24   /* (the menus' cards: dark boxes behind texts, 2026-12-04) */
typedef struct {
    float sx, sy, x0, y0;   /* (x0, y0: whole pixels but where a layout holds still what the game slides, the mission select) */
    int cards; float card[RF_OVERLAY_CARDS][4], card_rgba[4];
    /* a dialog over the menu (its quads' moves have dialog set): drawn after the rest, over a wash of dim_rgba across the
       whole screen and its own card (dcard, dcard_rgba), placed by dsx, dsy, dx0, dy0 */
    int dialog; float dsx, dsy; int dx0, dy0; float dim_rgba[4], dcard[4], dcard_rgba[4];
    /* the top screen's own text boxes drawn again over the menu (their quads' moves have top set; ff_anark_top_layout):
       after the menu, before a dialog, over a wash of tdim_rgba across the screen and cards (tcard, tcard_rgba), placed by
       tsx, tsy, tx0, ty0 */
    int top, tcards; float tsx, tsy; int tx0, ty0; float tdim_rgba[4], tcard[4][4], tcard_rgba[4];
    /* the menu's pass (not a dialog's or the top screen's boxes) cut to this rectangle of the top screen's color buffer
       (x0 y0 x1 y1, pixels, inclusive): the loadout's touch screen drawn whole, cut where the 3DS screen ends */
    int clip; int clip_rect[4];
    /* a card of its own color (card_own[c] set: card_rgba_of[c], not card_rgba): the loadout's dim beside its black block */
    unsigned char card_own[RF_OVERLAY_CARDS]; float card_rgba_of[RF_OVERLAY_CARDS][4];
} RfOverlayPlace;
int ff_overlay_layout(const RfOverlayDraw *draws, int n, RfOverlayMove *moves, RfOverlayPlace *place);
/* anark.cpp: an element of the game's Anark movies (its instance, parent instance, record flags: the low byte its kind,
   0xC4 a text, 0xC7 a symbol such as a button; its translation in the touch screen's pixels from the middle, y up; a
   text's string key; the render layer of its movie, 0..8) */
typedef struct { uint32_t inst, parent, flags, key; float x, y, z; int layer; } RfAnarkNode;
int ff_anark_touch_nodes(RfAnarkNode *out, int max);   /* the elements of the movies shown on the touch screen */
/* Option B (2026-11-24): the touch screen's movies drawn by the port itself from the game's state, not from its draws.
   A quad of an image or of one glyph of a text, in the order the game draws them: its corners in the touch screen's
   color buffer (bx: 0..240 across the screen's height, up from its bottom; by: 0..320 along its width, in from its RIGHT
   edge; corners top-left, bottom-left, bottom-right, top-right as the element shows them), texture coordinates, color
   (RGBA 0..1, its opacity in alpha), texture (physical address >> 3 as register 0x085 takes it, size as 0x082, format as
   0x08E), additive blending or not; and what it belongs to (its element's instance, kind 2 image / 4 text, the nearest
   symbol above it, e.g. a button, its text's string key, its movie's render layer). */
typedef struct {
    float bx[4], by[4], u[4], v[4], rgba[4];
    uint32_t tex, dim, fmt; int additive;
    uint32_t inst, button, key; int kind, layer;
    uint32_t ch;   /* (a text's glyph) its character, as the game's string holds it (its button icons: rf/ff_glyphs.cpp) */
    /* under a mask (an element of type 3 in a symbol above it: the game draws the piece with the mask's picture as a second
       texture, its alpha times the mask's): the mask's box (bx0 by0 bx1 by1), which a layout may cut it to */
    int masked; float mask[4];   /* (masked: its mask's number + 1, ff_anark_mask_quad) */
} RfAnarkQuad;
int ff_anark_mask_quad(int masked, RfAnarkQuad *out);   /* anark_draw.cpp: that mask's own picture (this thread's last quads) */
/* quads the port adds to the touch screen's (anark_draw.cpp, wherever the game shows a skip hint): "Hold [ZR] for stats"
   in the hint's font and color, and a copy of the hint's bar (ff_screen.cpp places them on the mission's debrief) */
#define RF_ANARK_KEY_HOLD_TEXT 0xF57A7501u
#define RF_ANARK_KEY_HOLD_BAR  0xF57A7502u
/* and on the loadout (where its MOD button is): "MODs [X]" and "Messages [L]", the port's words for its MOD and chat
   buttons, in the game's font (ff_screen.cpp places them at the view's bottom-left; X, L and a click there tap the buttons) */
#define RF_ANARK_KEY_LOADOUT_MODS 0xF57A7503u
#define RF_ANARK_KEY_LOADOUT_MSGS 0xF57A7504u
#define RF_ANARK_KEY_TEAMS_HINT 0xF57A7506u      /* Blast Ball's Choose Side, its arena: "Hold L3 for teams" */
#define RF_ANARK_KEY_LOADOUT_READY 0xF57A7505u   /* "READY [R]" (R and a click tap the game's READY) */
int ff_anark_skip_hint(uint32_t key);   /* anark_draw.cpp: a text key of the game's "Press B to Skip" (its variants) */
/* anark_draw.cpp: the top screen's own movies as quads, in its buffer (x up from its bottom 0..240, y in from its right
   edge 0..400), a quad's layer its slot + 32, + 64 when its movie shows a typed message (a "{tp:" text: the commander's
   boxes), + 128 when it shows a sentence (a text of 24 characters or more: the menus' descriptions) */
int ff_anark_top_quads(RfAnarkQuad* out, int max);
int ff_anark_flat_text(uint32_t inst, float size, float width, RfAnarkQuad* out, int max);   /* one of its texts again, flat, in lines of a width */
#define RF_ANARK_TOP 32
#define RF_ANARK_TOP_MESSAGE 64
#define RF_ANARK_TOP_SENTENCE 128
/* + 256 when it shows a typed text ("{tp:" in its markup, anywhere: the loadout's commander lines begin "{vs:-5}{tp:0.03}",
   so they were not messages by the rule above) */
#define RF_ANARK_TOP_TYPED 256
/* anark_draw.cpp: a mission's end on the top screen (2026-12-12): its results' box (its dark fill, nearly the 3DS
   screen's width), the box of the MODs won (its fill, 265 wide, at the screen's right), and beside it the player's name and
   points, their pieces (a text as one; boxes in the buffer's units, before the squeeze). 0 when none of them shows */
#define RF_END_NAME_PIECES 24
typedef struct { uint32_t inst, tex; int text; float b[4]; } RfTopPiece;
typedef struct { int choice; /* (one of Blast Ball's framed panels describing a choice is there, seen or not yet) */ int results, mods, name_pieces; float results_box[4], mods_box[4], mods_alpha; RfTopPiece name[RF_END_NAME_PIECES]; } RfEndScreen;
int ff_anark_end_screen(RfEndScreen* out);
int ff_anark_mods_won(void);          /* the touch screen shows the mission's "MODs Won" and "MODs Status" */
int ff_end_results(void);             /* ff_screen.cpp: a mission's results box is on the top screen (its band cut to it) */
int ff_top_piece_hidden(uint32_t tex, float x0, float y0, float x1, float y1);   /* ff_screen.cpp: a top-screen 2D draw (its bounds in the buffer, before the squeeze) left out: the name beside the MODs' box, and what lies off the 3DS screen while that box is moved */
/* ff_screen.cpp: which of them go over the menu the port drew (ff_anark_layout's), and how; 0 none */
int ff_anark_top_layout(RfAnarkQuad* q, int n, RfOverlayMove* mv, RfOverlayPlace* pl);   /* (q: a framed panel's texts laid out again) */
int ff_top_draw_hidden(uint32_t tex);   /* ff_screen.cpp: a top-screen 2D draw with this texture (register 0x085's address) left out */
int ff_top_place_hidden(float bx, float by);   /* ff_screen.cpp: a top-screen 2D draw centered there (its buffer, before the squeeze) left out */
/* The main menu without its Manual (2026-12-03, the user: the manual opens on the HOME Menu, which the port has not, and
   the game froze waiting for it: "Remove that box completely from being drawn and accessed. when you hit down it should
   stop at customize and controls"). The texts' keys of its tiles (the top screen's description of the chosen one has
   its tile's key), anark_draw.cpp: the main menu shown, the chosen tile, the Manual tile's place on the touch screen. */
#define FF_KEY_CAMPAIGN  0x40DEE44Du
#define FF_KEY_CUSTOMIZE 0xD8FF2FBBu
#define FF_KEY_CONTROLS  0x383C19FBu
#define FF_KEY_MANUAL    0x659DE4F8u
#define FF_KEY_CONTROLS_TITLE 0xA90E2FCCu   /* (the top screen's titles of these two have keys of their own) */
#define FF_KEY_MANUAL_TITLE   0x1BF45F36u
int ff_main_menu(uint32_t* chosen, int manual_rect[4]);   /* 1 shown; *chosen its tile's key (0 unknown); the Manual's x0 y0 x1 y1 in touch pixels */
void ff_menu_input(uint32_t* buttons, int* cy, int* touch, int* tx, int* ty);   /* input.c's buttons, circle pad's y and touch, as the main menu allows (the loadout: X and L tap its MOD and chat buttons) */
float ff_hud_edge(void);                /* ff_screen.cpp: the HUD's side panels moved out to the view's edges (NDC), in play */
int ff_anark_touch_quads(RfAnarkQuad *out, int max);   /* every visible image and glyph of the shown touch-screen movies */
int ff_anark_touch_state(uint32_t *texts);
int ff_anark_mods_grid(void);         /* the MODs screen's grid among the touch screen's quads just made (this thread) */
int ff_anark_teams_only(void);       /* Blast Ball's teams the touch screen's only menu (through a match) */
int ff_anark_controls_shown(void);   /* the Controls screen (its lists of play's buttons) is shown */   /* from the game's state: 2 a menu, 1 the HUD, 0 neither (texts: its first 4 keys) */
/* ff_screen.cpp: which quads go on the top screen and where (moves: one per quad; dx, dy in the touch screen's color
   buffer pixels before the placement); 0 when none */
int ff_anark_layout(const RfAnarkQuad *quads, int n, RfOverlayMove *moves, RfOverlayPlace *place);
/* Federation Force's map (pica.c): ff_anark_layout's pass (1: where the game begins the top screen's 2D HUD, the map
   alone; 0: at the screen's transfer), whether the map went under the HUD this frame, whether a quad's texture (as
   0x085 holds it) is the target whose picture is kept on the GPU, whether the radar was drawn again into its target
   this frame (no kept picture: the OpenGL renderer) */
int pica_map_pass(void);
int pica_map_done(void);
int pica_ammo_done(void);   /* ...the AUX ammo with it */
int pica_map_kept(uint32_t tex);
int pica_map_box(float uv[4]);   /* the kept map picture's visible part (texture coordinates): 1, 2 none shows, 0 not known */
int pica_overlay_targets_drawn(void);
int ff_hud_up(void);       /* ff_screen.cpp: the HUD shows, its map drawn by the port */
int ff_map_alone(void);    /* ...and nothing else of the touch screen goes on the top screen (no T toggle) */
int ff_panel_touch(float wx, float wy, float ww, float wh, int *tx, int *ty);   /* the mouse on moved pieces (0: as the panel maps) */
void ff_module_loaded(void);        /* ff_screen.cpp: its hooks, once the game's code is loaded */
/* Each presented frame: classifies the bottom screen (320x240 RGBA rows, or NULL), advances the fades from the
   host time (s) and the 3DS buttons (Start opens the pause menu), lays out a ww x wh window. */
void rf_compose(const uint8_t *bottom, double now, unsigned buttons, float ww, float wh, RfFrame *out);
void rf_single_layout(float ww, float wh, float top[4], float panel[4]);
/* R held (missiles): the HUD's beam slots come from video.c's copy of the bottom screen made before (quads with
   source 1); video.c copies the slots' column each frame this is 0 */
int  rf_beams_held(void);
/* The bottom screen reads as a menu this frame: video.c copies it, and the panel's quads with source 2 sample that copy
   while it does not (the panel fading out as the game draws something else there) */
int  rf_menu_live(void);
int  rf_panel_visible(void);
/* pica_vk: the clip-space scale of the top screen's world draws (x down the screen, y across: widescreen and zoom) */
void rf_world_scale(float *sx, float *sy);
/* pica_sw.c: the same for the game's interface on the top screen, without the zoom (its own shape in a wider view) */
void rf_ui_scale(float *sx, float *sy);
int rf_menus_now(void);      /* glyphs.cpp: the buttons mean the menus' (everything but play's HUD) */
int rf_world_in_play(void);   /* the compositor's "in play" (the zoom applies) */
void rf_camera_frame(double now);   /* each VBlank: the game's camera gets the field of view the zoomed view needs (camera_fov.cpp) */
float rf_fov_gain(float px);   /* the renderer: how much wider than the game's that field of view is, for a draw with the camera's projection (x scale px) */
int rf_samus_view(float *h, float *v);   /* Samus on the top screen in the game's own view (5:3, zoom 1): h right, v up, -1..1; 0 if none */
int rf_map_marker(float *x, float *y);   /* minimap.cpp: her marker on the HUD's map as the game draws it (bottom screen pixels); 0 if none */
int rf_map_focus(void);   /* minimap.cpp: the game's map shows a place of its own (1: the DNA scanner's way, 2: another); 0 if not */
int rf_input_pad_active(void);   /* the last input came from a gamepad (glyphs.cpp) */
void rf_input_device(int pad, int sdl_type);   /* video.c: the input just used (0 = keyboard/mouse), for the button names and icons (glyphs.cpp) */
void rf_input_bindings_changed(void);
/* Unless the HUD shows, an Xbox or PlayStation pad chooses with its bottom face button and goes back with its right one
   (glyphs.cpp; input.c input_pad_bound): rf_buttons_state (compositor.cpp, each frame) says whether its buttons and its
   icons follow that layout, rf_menu_buttons whether a pad's buttons do now, rf_pad_choose the SDL button that
   chooses (touch mode, the settings). */
void rf_buttons_state(int input, int icons);
int rf_menu_buttons(void);
int rf_pad_choose(void);
int rf_pad_back(void);   /* the SDL button that goes back there */
/* The Controls tab's Nintendo menu layout (off by default): no menus' layout for any pad; menus choose with the button
   bound to the game's A and go back with the one bound to its B */
void rf_set_menu_confirm_right(int on);
int rf_menu_confirm_right(void);
int rf_glyph_sheet(const uint8_t *level0, uint32_t w, uint32_t h, int fmt);   /* pica_vk.c: one of the face-button icon sheets (1, 2) or 0 */
void rf_glyph_patch(int sheet, uint8_t *rgba, uint32_t w, uint32_t h);
unsigned rf_glyph_version(void);
void rf_glyph_bump(void);   /* sheets found late: the renderer identifies its textures again (pica_vk.c) */
#define RF_FONT_PAGES 23   /* the most texture pages a font of the game holds (its header's room for them, +0x08 to +0x64): the Japanese ones pass 8 */
void ff_glyph_font_used(uint32_t font);   /* ff_glyphs.cpp: the port lays out icons in this font (anark_draw.cpp): its pages scanned if they were not */
/* The pause's Controls page names play's buttons in a menu (compositor.cpp ControlsIcons): the game's face icon (0-3:
   A, B, X, Y) that shows now the pad button play binds control (C_*) to, -1 when none does (pad_button: that button,
   -1 unbound), -2 when the icons need no change (the keyboard's and an unknown device's follow the bindings) */
int rf_glyph_play_face(int control, int *pad_button);
/* a pad button's (or trigger's: PAD_TRIGGER_*) short name on the device in use: "LT", "RS", "View" ... */
const char *rf_pad_label(int button);
/* pica_vk: each draw into the bottom screen's target (1 if it is a full-screen backdrop quad of the title menus);
   returns 1 to leave it out. rf_bottom_frame at each display transfer. */
int  rf_skip_bottom_draw(int quad_backdrop);
void rf_bottom_frame(void);
/* The pad's triggers (input_bridge.cpp): 0 = LT, Morph Ball (taps the minimap); 1 = RT, the next beam (taps its slot);
   2 = the beam before (the mouse wheel up); with R held, 1 and 2 switch between Missile and Super Missile (taps those
   slots). Only while the HUD shows. input.c then holds the tap rf_injected_touch gives (1 while it lasts; a missile
   tap ends when R, in the buttons the game gets, comes up). */
void rf_trigger(int which);
int  rf_injected_touch(unsigned buttons, int *x, int *y);
/* The menus' touch buttons on the D-pad (compositor.cpp: the file select's Copy and Delete, the pause menu's toolbar
   and map pins): input.c's buttons and circle pad, which it may keep from the game, the D-pad as the menus mean it
   (its bits or the circle pad's digital directions), *take |= 1 to keep that D-pad from the game (|= 2: the analog
   stick too), and its tap at x, y (1 while it holds) */
int  rf_footer_input(uint32_t *buttons, uint32_t dpad, int *take, int *cx, int *cy, int *x, int *y);
void rf_trigger_hold(int which, int down);   /* video.c: ZL (0) or ZR (1) pressed or let go (the map pins' drag) */
/* Touch navigation (src/rf/touch_nav.cpp): a highlight over the touch screen's buttons, moved with the pad or keys */
int  rf_touch_active(void);
void rf_touch_toggle(void);             /* T (keyboard) */
void rf_touch_step(int dx, int dy);
void rf_touch_finger(int down);         /* press (hold to drag) and lift */
void rf_touch_close(void);
void rf_touch_frame(float stick_x, float stick_y, int any_held);   /* each frame: stick (-1..1, y up), anything held */
int  rf_input_blocked(void);            /* the game gets no pad input (touch navigation, until its closing button is up) */
int  rf_station_map(void);              /* a Teleport Station's area map shows, where the D-pad chooses the station */

/* ---- cheats (cheats.cpp; the emulator-based build's ApplyRfRefills) ---- */
void rf_cheats_frame(double now);   /* each VBlank: the extras' patches follow the settings, refills, setter calls queued */
float rf_item(uint32_t key, const char *name);   /* cheats.cpp: Samus's item by key global and name; -1: cannot tell */
int rf_metroid_radar(float rgba[4][4]);   /* cheats.cpp: the Metroid radar sprites' colors (base, color, highlight, flare); 0: not found yet */
int rf_samus_beam(int *morph);   /* cheats.cpp: her beam (0 usual, 1 Ice, 2 Grapple; -2 another gun in use, -1 cannot tell) and Morph Ball (1/0/-1) */
struct CPU;
int rf_game_hook(struct CPU *c);

/* ---- the saves' folder (launcher.cpp) ---- */
const char *rf_save_default(void);   /* where the saves are when PWR_SAVE_DIR names no other: this game's own folder in user/native-save */
void rf_save_own(void);              /* the saves of before copied there, once */
void rf_save_backup(const char *savedata);   /* the save there copied to user/rf/save-backups, before the game formats it */

/* ---- texture packs (textures.cpp; Azahar's custom textures, as the emulator-based build loads them) ---- */
int  rf_textures_add_pack(const char *dir);   /* the enabled packs, highest priority first, before the game starts */
void rf_textures_start(void);
int  rf_textures_active(void);
/* pica_vk: new bytes of a texture (level 0, w x h, PICA format; content = its hash of all levels): the pack's hash when
   a pack replaces it (its PNG then loads on a worker), else 0. *pending: not known yet (a worker works out the legacy
   hash); ask again later with the same content. */
uint64_t rf_texture_find(const uint8_t *level0, uint32_t w, uint32_t h, int fmt, uint64_t content, int *pending);
/* "Dump game textures" (#64, settings.ini [native] dump_textures; the game's start reads it): the renderers offer a
   texture to rf_texture_dump (as rf_texture_find) when its bytes are new or its dump_gen is not g_rf_dump_gen, which
   is 0 while not dumping and changes each time dumping starts. Each is written once, on a worker. */
extern volatile unsigned g_rf_dump_gen;
void rf_textures_set_dump(int on);
void rf_texture_dump(const uint8_t *level0, uint32_t w, uint32_t h, int fmt, uint64_t content);
/* pica.c: memory the GPU wrote (render targets drawn into; gsp.c: GX copies of such memory), which the dump leaves out:
   the game's own pictures, new every frame. Recently = in the last 10 s. */
void pica_gpu_wrote(uint32_t start, uint32_t end);
int pica_gpu_wrote_recently(uint32_t start, uint32_t end);
unsigned rf_textures_dumped(void);   /* this session's, including those already in the folder */
/* pica_vk: what prepares a replacement's upload on the workers (make: pixels -> its own handle, any thread; drop: a
   handle never taken). Not with PWR_TEXPACK_SYNC=1. */
void rf_textures_set_stager(void *(*make)(const uint8_t *rgba, uint32_t w, uint32_t h), void (*drop)(void *staged));
/* The replacement's RGBA rows (in pica_vk's order): 2 with its prepared upload in *staged (the caller's now), 1 with
   the pixels only (the caller uploads them; always when !want_staged), 0 while loading or being prepared, -1 when it
   cannot be read */
int  rf_texture_take(uint64_t key, int want_staged, void **staged, const uint8_t **rgba, uint32_t *w, uint32_t *h);
/* A pack in one file (bc7_pack.h) holds BC7 blocks. A renderer that uploads those as they are says so once
   (rf_textures_accept_bc7, before the game draws); then what rf_texture_take gives for one is its levels in a row, and
   rf_texture_bc7 says how many (0: RGBA rows as ever). rf_bc7_decode: the first level's pixels. */
void rf_textures_accept_bc7(void);
int  rf_texture_bc7(uint64_t key);
void rf_bc7_decode(const uint8_t *blocks, uint32_t w, uint32_t h, uint8_t *rgba);
void rf_texture_done(uint64_t key);          /* uploaded: the pixels may go */
/* A copy of the replacement's RGBA rows (pica_vk's order: bottom-up), malloc'd for the caller: 1, 0 while loading, -1
   when it cannot be read (gui_assets.cpp: the game's atlases) */
int  rf_texture_copy(uint64_t key, uint8_t **rgba, uint32_t *w, uint32_t *h);

/* ---- the game's interface pictures (gui_assets.cpp): its sprite sheets and fonts, drawn as the compositor's quads
   with source 3. All main thread; they start loading on the first call. ---- */
enum { RF_ATLAS_HUD_OPAQUE, RF_ATLAS_HUD, RF_ATLAS_FONT, RF_ATLAS_WHITE, RF_ATLAS_MAINMENU, RF_ATLAS_COUNT };
/* An atlas (RGBA8, rows top-down) and its version: 0 until it is read, a new one when a pack's replacement arrives.
   The pixels stay valid until the version changes. */
unsigned rf_gui_atlas(int atlas, const uint8_t **rgba, uint32_t *w, uint32_t *h);
/* The game's own alpha of an atlas (w x h of the game's, rows top-down), a texture pack's or not; 0 until it is read */
int rf_gui_atlas_game_alpha(int atlas, const uint8_t **alpha, uint32_t *w, uint32_t *h);
enum {
    RF_SPRITE_POWER, RF_SPRITE_ICE, RF_SPRITE_GRAPPLE, RF_SPRITE_WAVE, RF_SPRITE_SPAZER, RF_SPRITE_PLASMA,   /* beams */
    RF_SPRITE_DNA_COUNT, RF_SPRITE_METROID_BASE, RF_SPRITE_METROID_COLOR, RF_SPRITE_METROID_HIGHLIGHT,
    RF_SPRITE_FLARE, RF_SPRITE_ERASE, RF_SPRITE_UP_WINDOW, RF_SPRITE_COUNT
};
/* A sprite's atlas and rectangle in it (u0, v0, u1, v1): 1, or 0 while that atlas is not there */
int rf_gui_sprite(int sprite, int *atlas, float uv[4]);
enum { RF_FONT_HEFTY, RF_FONT_BIG, RF_FONT_MEDIUM, RF_FONT_SMALL, RF_FONT_COUNT };   /* digital_hefty, _big, ... */
/* A glyph of a font, in RF_ATLAS_FONT: its rectangle (uv), size, left bearing, height of its top above the baseline
   and advance, in the font's pixels */
typedef struct { float uv[4]; float w, h, left, top, advance; } RfGlyph;
int rf_gui_font(int font, float *size, float *ascent);   /* 1 when the font can be drawn; ascent: baseline below the top */
int rf_gui_glyph(int font, unsigned code, RfGlyph *glyph);
/* By the game's own names' hashes (the packages' CRC-32 of a path): a font file's (RF_FONT_*), a texture's
   (RF_ATLAS_*); -1 for one not loaded here */
int rf_gui_font_by_file(uint32_t hash);
int rf_gui_atlas_by_path(uint32_t hash);
/* A sprite a label's text embeds, @[NAME]: its atlas, rectangle and size in its atlas' pixels; 0 if unknown */
int rf_gui_embedded(const char *name, size_t length, int *atlas, float uv[4], float *w, float *h);

/* ---- the title menus' touch screen as the game holds it (gui_tree.cpp) ---- */
/* One sprite or glyph of it, in touch-screen pixels, in the order the game draws them */
typedef struct {
    float x, y, w, h;
    float uv[4];        /* in atlas (flips applied) */
    float color[4];     /* the game's (may pass 1) */
    float clip[4];      /* drawn only inside x0, y0, x1, y1 (the pause map's view) */
    int atlas;          /* RF_ATLAS_* */
    int additive;       /* blended additively (the game's Additive), else by alpha */
    int glyph;          /* part of a label's text */
    uint32_t name;      /* the object's name hash (CRC-32 of its name: ButtonSelectCopyBase ...) */
    uint32_t sprite;    /* a sprite's sheet item's name hash (Button_Selected ...) */
    int anchor;         /* where it goes on a touch screen drawn wider than 4:3 (RF_ANCHOR_*) */
    uint32_t group;     /* the named container it lies in where one matters (ControlsComposition: the pause's Controls page) */
    int turn;           /* a sprite the game turns: quarter turns (1 a quarter clockwise on the screen, 3 counterclockwise);
                           x, y, w, h are then the turned picture's rectangle (RfQuad.turn) */
} RfGuiItem;
/* RfGuiItem.anchor: kept to the middle (as the 3DS draws it), to the left or right edge (a piece, or its group, against
   that edge of the screen, or lying in one that is), stretched between its ends (a piece wider than 60% of the screen
   in no narrower group, with an end against an edge: backgrounds, bars, a bar's halves; each end keeps its shape where it goes,
   rf_anchor_end), or the map's (the middle, its view opened to the width) */
enum { RF_ANCHOR_MIDDLE, RF_ANCHOR_LEFT, RF_ANCHOR_RIGHT, RF_ANCHOR_STRETCH, RF_ANCHOR_MAP };
/* where an end of a piece at x (touch-screen pixels) goes: against the left or right edge, or with the middle */
static inline int rf_anchor_end(float x) { return x <= 2.f ? RF_ANCHOR_LEFT : x >= 318.f ? RF_ANCHOR_RIGHT : RF_ANCHOR_MIDDLE; }
/* This frame's (main thread): the count, 0 when the game holds no interface tree here (the title menus' root, or in
   play the in-game root with the HUD and the pause menu). Valid until the next call. */
int rf_gui_tree(const RfGuiItem **items);
/* The Aeion abilities' page the game shows on the touch screen when Samus gains an Aeion ability (AbilitiesCore): 1
   while it shows. Main thread. */
int rf_gui_abilities(void);
/* The top screen's message box (USMComposition: an item's name, "Use the Teleport Station?", a Recharge Station's
   message): 1 while it shows. Main thread. */
int rf_gui_dialog(void);
/* The HUD's opacity as the game holds it (0 to 1), -1 when it has none: in play's buttons from its first fade in after a
   load, before the bottom screen reads as the HUD (compositor.cpp). Main thread. */
float rf_gui_hud_alpha(void);
/* Objects of the in-game interface by their name hashes, shown or not, on either screen: each as rf_gui_tree's pieces
   (a sprite with its picture; anything else its rectangle and color, atlas -1), w 0 for one not found. The count found.
   Main thread. */
int rf_gui_named(const uint32_t *names, int count, RfGuiItem *items);
/* A paged label of the in-game interface by its name hash: 2 when its page is typed out and another follows on A, 1
   typed out and the last, 0 while it types, -1 for none. Main thread. */
int rf_gui_label_waits(uint32_t name);
/* The pause map's world map (SR388's areas; the Teleport Station's too): its opacity in rf_gui_tree's last call, 0 when
   it is not shown */
float rf_gui_world_map(void);
/* The pause map's view (MinimapHang) in rf_gui_tree's last call: x0, y0, x1, y1 in touch-screen pixels and 1, else 0 */
int rf_gui_map_view(float view[4]);
/* The pause map's view widened by so many touch-screen pixels at each side of the screen it reaches, from the next
   rf_gui_tree call on (the pause screen fitted to a wider window: the map fills it). Main thread. */
void rf_gui_map_margin(float margin);
/* In play: the HUD's minimap (the touch screen's map view and what it holds, not clipped to it), its view's rectangle
   in view (x, y, w, h, touch-screen pixels); 0 where there is none. Its dark fill round the rooms in colors times shade
   (its background's). Main thread; valid until the next call. */
int rf_gui_minimap(const RfGuiItem **items, float view[4], float shade);
/* The mouse at wx, wy (a window of ww x wh) on the pause screen fitted to the window: the touch-screen point under it in
   tx, ty and 1; 0 where the panel is drawn as the game draws it (mapped to its rectangle then). Main thread. */
int rf_panel_touch(float wx, float wy, float ww, float wh, int *tx, int *ty);
/* layered_fs.cpp: a RomFS file by its path (with the game mods' files), malloc'd for the caller; NULL if not there */
uint8_t *rf_romfs_file(const char *path, size_t *size);
void rf_textures_stats(unsigned *textures, unsigned *loaded, unsigned *failed);    /* dispatch.cpp, at the frame limiter's trap: runs the queued calls; 0 when it was ours */

/* kernel.c: the calling thread below the game's, for work no frame waits for (texture decodes, scans, cache saves) */
void k_background_thread(void);

#ifdef __cplusplus
}
#endif
