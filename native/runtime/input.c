/* hid:USER input: host keyboard/mouse (window events only, never raw devices) -> the HID shared memory the game reads.
 * Shared memory layout (3dbrew "HID Shared Memory"; inferred, not yet checked against the game's reader):
 *   0x00 pad:   s64 tick of last index reset, s64 previous, u32 latest index, ..., 0x1C u32 current buttons,
 *               0x20 s16 circle x, s16 circle y, 0x28 8 entries {u32 current, pressed, released; s16 cx, cy}
 *   0xA8 touch: s64 tick, s64 previous, u32 latest index, ..., 0xC0 raw {u16 x, u16 y, u32 valid},
 *               0xC8 8 entries {u16 x, u16 y, u32 valid}
 * The host updates once per VBlank and signals the PAD0 event. */
#include <stdatomic.h>
#include "input.h"
#include "rf/rf.h"
#include <SDL.h>
#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { B_A = 1 << 0, B_B = 1 << 1, B_SELECT = 1 << 2, B_START = 1 << 3, B_RIGHT = 1 << 4, B_LEFT = 1 << 5, B_UP = 1 << 6, B_DOWN = 1 << 7,
       B_R = 1 << 8, B_L = 1 << 9, B_X = 1 << 10, B_Y = 1 << 11, B_TOUCH = 1 << 20,
       B_CRIGHT = 1u << 28, B_CLEFT = 1u << 29, B_CUP = 1u << 30, B_CDOWN = 1u << 31 };
#define CIRCLE_MAX 0x9C

static pthread_mutex_t I = PTHREAD_MUTEX_INITIALIZER;
static KObject *shmem, *pad_event;
static uint32_t keys, prev_buttons;          /* digital buttons from keys */
static int stick_l, stick_r, stick_u, stick_d;   /* the circle pad from keys: bit 0 its bound keys, bit 1 the arrows */
static int touch_down, touch_x, touch_y;
static atomic_int touch_given;   /* the game's touch screen is touched (by a finger, a tap of ours, a menu's button) */
int input_touch_given(void) { return atomic_load_explicit(&touch_given, memory_order_relaxed); }
static uint32_t pad_keys;                    /* digital buttons from a gamepad: what its held buttons pressed (pad_recount) */
static int pad_cl, pad_cr, pad_cu, pad_cd;   /* the circle pad from pad buttons bound to it */
static unsigned char pad_held[SDL_CONTROLLER_BUTTON_MAX];   /* each held pad button's control + 1 as at its press (0: none) */
static unsigned char trigger_held[2];                        /* the same for the triggers as buttons (PAD_TRIGGER_LEFT, _RIGHT) */
static unsigned char raw_held[12];           /* each held raw joystick button's control + 1 as at its press */
static int rstick_dpad;                      /* the option: the right stick is the D-pad, the pad's D-pad the circle pad */
static uint32_t rstick_bits;                 /* the D-pad direction the right stick holds */
static int pad_x, pad_y;                     /* gamepad stick, -32768..32767 */
static int mouse_fire, mouse_aim;            /* the mouse in play (video.c): Y, and L with the circle pad toward aim_x/y */
static float aim_x, aim_y;

void input_bind(KObject *mem, KObject *pad0) { pthread_mutex_lock(&I); shmem = mem; pad_event = pad0; pthread_mutex_unlock(&I); }

/* The 3DS buttons the player binds (the settings overlay's Controls tab, as the emulator-based build's rows): a key
 * (SDL keycode) and a gamepad button (SDL_GameControllerButton) each, -1 for none. The keyboard's defaults are a PC
 * layout for playing with the mouse (2026-11-03, the user's: "the jump is space, move is classic WASD ... L R become
 * Q E, TAB is the start menu ... left Shift is LT and the C button or the mouse wheel cycles the weapons"): WASD = the
 * circle pad, Space = B (jump), Q/E = L/R, Left Shift = ZL (Morph Ball), C = ZR (the next beam), Tab = Start,
 * Backspace = Select (the settings); F = A (Aeion, confirm), R = X (melee counter), V = Y (shoot; the mouse too),
 * 1/2/3/4 = D-pad up/left/right/down (the Aeion abilities in the order the game gives them). Arrows are the circle pad
 * too and Enter is A where they are not bound. The pad by position (east = A, south = B, north = X, west = Y) in play,
 * the menus' layout below in menus and dialogs, its triggers ZL and ZR, its left stick the circle pad. The left mouse
 * button on the bottom screen touches; in play the left button elsewhere shoots, the right one aims and the wheel
 * changes beams (video.c). ZL and ZR are the triggers' taps (Morph Ball, next beam: rf_trigger); Select opens the
 * settings (the game takes Select as Start), unless video.c's select_layout says otherwise. The right stick can be
 * the D-pad, the pad's D-pad then the circle pad (rstick_dpad, below). */
static const char *const ctrl_label[C_COUNT] = { "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Start", "Select (settings)",
                                                 "D-pad up", "D-pad down", "D-pad left", "D-pad right",
                                                 "Circle Pad up", "Circle Pad down", "Circle Pad left", "Circle Pad right" };
static const char *const ctrl_key[C_COUNT] = { "a", "b", "x", "y", "l", "r", "zl", "zr", "start", "select", "up", "down", "left", "right",
                                               "circle_up", "circle_down", "circle_left", "circle_right" };
static const uint32_t ctrl_bit[C_COUNT] = { B_A, B_B, B_X, B_Y, B_L, B_R, 0, 0, B_START, B_SELECT, B_UP, B_DOWN, B_LEFT, B_RIGHT, 0, 0, 0, 0 };
#define KEY_DEFAULTS { SDLK_f, SDLK_SPACE, SDLK_r, SDLK_v, SDLK_q, SDLK_e, SDLK_LSHIFT, SDLK_c, SDLK_TAB, SDLK_BACKSPACE, \
                       SDLK_1, SDLK_4, SDLK_2, SDLK_3, SDLK_w, SDLK_s, SDLK_a, SDLK_d }
#define PAD_DEFAULTS { SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_Y, SDL_CONTROLLER_BUTTON_X, \
                       SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PAD_TRIGGER_LEFT, PAD_TRIGGER_RIGHT, \
                       SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_DPAD_UP, \
                       SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT, -1, -1, -1, -1 }
static const int key_default[C_COUNT] = KEY_DEFAULTS;
static int pad_default[C_COUNT] = PAD_DEFAULTS;
static int key_bind[C_COUNT] = KEY_DEFAULTS, pad_bind[C_COUNT] = PAD_DEFAULTS;
/* Federation Force's keyboard and mouse (2026-12-13, the user: "build in mouse aiming. use metroid prime recomp as a guide
   for how the mouse and keyboard should behave"), PrimeRecomp's defaults on this game's CONFIG B: WASD move, the mouse
   aims (rf/ff_patches.cpp), the left button fires (R), the right one locks on (ZL), Space jumps (B), Left Shift is L (a
   jump, a sidestep while moving), F uses AUX ammo (ZR: PrimeRecomp's missile), R or the wheel cycles it (X), E is A (the
   game's "Hold A to ..."; Enter is A too), 1 to 4 the chat messages, Esc the pause menu (Start), Tab or M the map. */
#define FF_KEYS { SDLK_e, SDLK_SPACE, SDLK_r, SDLK_v, SDLK_LSHIFT, KEY_MOUSE(SDL_BUTTON_LEFT), KEY_MOUSE(SDL_BUTTON_RIGHT), SDLK_f, \
                  SDLK_ESCAPE, SDLK_BACKSPACE, SDLK_1, SDLK_4, SDLK_2, SDLK_3, SDLK_w, SDLK_s, SDLK_a, SDLK_d }
static const int key_default_ff[C_COUNT] = FF_KEYS;
const char *input_control_label(int c) { return c >= 0 && c < C_COUNT ? ctrl_label[c] : ""; }
const char *input_control_key(int c) { return c >= 0 && c < C_COUNT ? ctrl_key[c] : ""; }
int *input_key_binds(void) { return key_bind; }
int *input_pad_binds(void) { return pad_bind; }
extern int g_samus_returns;
void input_default_keys(void) { memcpy(key_bind, g_samus_returns ? key_default : key_default_ff, sizeof key_bind); }
int input_keys_are_old_defaults(void) { return !g_samus_returns && !memcmp(key_bind, key_default, sizeof key_bind); }
const char *input_key_name(int key) {
    switch (key) {
    case KEY_MOUSE(SDL_BUTTON_LEFT): return "Mouse Left";    case KEY_MOUSE(SDL_BUTTON_RIGHT): return "Mouse Right";
    case KEY_MOUSE(SDL_BUTTON_MIDDLE): return "Mouse Middle";
    case KEY_MOUSE(SDL_BUTTON_X1): return "Mouse 4";         case KEY_MOUSE(SDL_BUTTON_X2): return "Mouse 5";
    case KEY_WHEEL_UP: return "Wheel Up";                    case KEY_WHEEL_DOWN: return "Wheel Down";
    }
    return key >= 0 ? SDL_GetKeyName(key) : "";
}
void input_default_pad(void) { memcpy(pad_bind, pad_default, sizeof pad_bind); }
/* Federation Force (2026-11-24, the user: "swap RB and RT so RT fires"): its CONFIG B fires with A or R and uses AUX ammo
   with Y or ZR, so R goes on the right trigger and ZR on the right shoulder (the defaults; main.c, before the settings) */
void input_game_defaults(int samus_returns) {
    if (samus_returns) return;
    pad_default[C_R] = PAD_TRIGGER_RIGHT; pad_default[C_ZR] = SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    pad_bind[C_R] = PAD_TRIGGER_RIGHT; pad_bind[C_ZR] = SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    memcpy(key_bind, key_default_ff, sizeof key_bind);
}
/* the control a key or pad button is bound to, or -1 */
int input_key_control(int sym) { for (int c = 0; c < C_COUNT; c++) if (key_bind[c] == sym) return c; return -1; }
int input_pad_control(int button) { for (int c = 0; c < C_COUNT; c++) if (pad_bind[c] == button) return c; return -1; }
/* The menus' layout (2026-11-03, the user: "I want A to mean select/accept and B to mean back, regardless of controller
   type (so X on PS and O for back). but then in game the controls stay that the bottom button remains jump and the east
   buttons remains the action it was"; then "in game it also needs to change too": the dialogs over play): unless the
   HUD shows, if the pad is not a Nintendo one (rf_menu_buttons, glyphs.cpp; a Nintendo pad's labels already are the
   game's layout), the bottom face button is 3DS A (choose) and the right one 3DS B (back), whatever they do in play;
   the buttons bound to A and B for play do nothing there. A button keeps what it pressed until it comes up
   (pad_held), so a menu closing under it does not make it another button. The Controls tab's Nintendo menu layout
   turns this off for every pad (rf_menu_buttons is then 0: menus take the bindings, as play does). */
int input_pad_bound(int c, int menu) {
    if (c < 0 || c >= C_COUNT) return -1;
    if (menu && (c == C_A || c == C_B)) return c == C_A ? SDL_CONTROLLER_BUTTON_A : SDL_CONTROLLER_BUTTON_B;
    const int b = pad_bind[c];
    return menu && (b == SDL_CONTROLLER_BUTTON_A || b == SDL_CONTROLLER_BUTTON_B) ? -1 : b;
}
/* The Aeion abilities on the right stick (2026-11-03, the user: "an option that transfers the d-pad functionality for
   selecting aeion abilities to the right control stick and then the d-pad can move like the left stick"; the settings'
   Controls tab, settings.ini [native_controls] right_stick_dpad): the right stick pushed past half way is the 3DS D-pad
   in the one direction it is pushed furthest (input_pad_rstick), and the pad's D-pad buttons move the circle pad,
   whatever they are bound to. Touch navigation still steps with the D-pad (video.c). */
void input_set_right_stick_dpad(int on) { pthread_mutex_lock(&I); rstick_dpad = on != 0; rstick_bits = 0; pthread_mutex_unlock(&I); }
int input_right_stick_dpad(void) { return rstick_dpad; }
static int dpad_circle(int button) {   /* the circle pad direction a pad's D-pad button is under the option, else -1 */
    if (!rstick_dpad) return -1;
    switch (button) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return C_CUP;     case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return C_CDOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return C_CLEFT; case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return C_CRIGHT;
    }
    return -1;
}
static int key_rx, key_ry;             /* the right stick from keys (the arrows in play) */
static int rs_x, rs_y, zl_on, zr_on;   /* the right stick and ZL, ZR: the Circle Pad Pro's (input_cpp) */
void input_zlzr(int right, int down) { pthread_mutex_lock(&I); if (right) zr_on = down; else zl_on = down; pthread_mutex_unlock(&I); }
static int key_zl, key_zr;   /* (from keys and the mouse: keys_recount) */
int input_zr_held(void) { return zr_on || key_zr; }
/* The sticks' shaping (2026-11-25, the user: "the control stick sensitivity. its very finicky ... add sensitivity
   [settings]", the Controls tab's Sticks and Aiming, published through rf/ff_patches.cpp): each stick's dead zone (a share
   of full tilt, round: within it the stick reads 0, past it the rest of its travel is spread over the whole range, so
   full tilt stays full), and for the right stick an aim curve and Federation Force's own dead zone skipped.
   Measured (PWR_TEST_RSWEEP, 2026-11-25): the game reads the Circle Pad Pro's stick as a vector of length g = (c - 40)
   / 105, c = 146.4 v in whole steps (v the report's share of full tilt; its dead zone 40 of 145, round: nothing below
   v = 0.277, full at 0.996), and its aim then ignores g under about 0.07 (0.057 did nothing, 0.076 turned): the first
   quarter and more of the stick did nothing. Its aim on a New 3DS (0x324708) turns at speed x g_x across but at speed x
   g_y |g_y| up and down (squared: half tilt looked up at 6 degrees a second of 120), and speeds up past g_x^2 + g_y^2 =
   0.6 (the fast turn, rf/ff_patches.cpp's speeds make it no faster). So for the rates wanted, r = t^curve times the
   stick's direction (t its tilt past the dead zone): g = (r_x, sign(r_y) sqrt|r_y|), its length brought within the game's
   working range (0.0762, its first step that turns, .. 1) by a factor f, sent as v = 0.33 + 0.67 (|g| - 0.0762) / 0.9238
   (0.33: c 48), and the game's speeds times 1/f across and 1/f^2 up and down (input_aim_scale): the view turns from
   the first touch past the dead zone, from 0, both ways at the curve's rate. "Original": the stick as the game takes it
   (only the dead zone above; the game's dead zones and its own response). */
static float dz_stick[2] = {0.05f, 0.05f}, aim_curve = 2.f, aim_kx = 1.f, aim_ky = 1.f;
static int aim_original;
/* Sticks as on a 3DS (2026-11-30, the user: "whatever was the controller movement system from azahar, bring those in. it
   doesn't feel the same"; the default since): both sticks as Azahar gives them to the game (its SDL analog input, HID and
   Circle Pad Pro code; the user's Azahar profile has no dead zone, which is Azahar's own default): each stick's x, y
   (y up) brought within the unit circle, nothing else. The left one becomes the circle pad as round(x * 0x9A) (0x9A
   its calibrated reach, not 0x9C), the average of its last three readings, which Azahar takes 234 times a second (so
   those within 2 / 234 s here); the right one the Circle Pad Pro's 0x800 + 0x7FF x (ir.c); the game's own aiming
   (rf/ff_patches.cpp leaves its speeds). The dead zones, curve and speeds above are then unused. */
static int sticks_3ds = 1;
#define AIM_V0 0.33f     /* the report's share of full tilt where the game's aim starts to turn */
#define AIM_G0 0.0762f   /* the game's g there (8 of its 105 steps) */
void input_aim_scale(float *kx, float *ky) { pthread_mutex_lock(&I); *kx = aim_kx; *ky = aim_ky; pthread_mutex_unlock(&I); }
void input_set_sticks(float dz_left, float dz_right, float curve, int original, int as_3ds) {
    pthread_mutex_lock(&I);
    sticks_3ds = as_3ds != 0;
    dz_stick[0] = dz_left < 0 ? 0 : dz_left > 0.5f ? 0.5f : dz_left;
    dz_stick[1] = dz_right < 0 ? 0 : dz_right > 0.5f ? 0.5f : dz_right;
    aim_curve = curve < 1 ? 1 : curve > 4 ? 4 : curve;
    aim_original = original != 0;
    pthread_mutex_unlock(&I);
}
/* a stick through its dead zone: x, y (-1..1) scaled so the length past the dead zone runs 0..1 */
static void dead_zone(float *x, float *y, float dz) {
    const float m = sqrtf(*x * *x + *y * *y);
    if (m <= dz || m <= 0) { *x = *y = 0; return; }
    const float out = m >= 1 ? 1 : (m - dz) / (1 - dz);
    *x *= out / m; *y *= out / m;
}
void input_cpp(float *x, float *y, int *zl, int *zr) {
    pthread_mutex_lock(&I);
    float fx = rs_x / 32767.f, fy = rs_y / 32767.f;
    if (key_rx || key_ry) { fx = (float)key_rx; fy = (float)key_ry; }
    {   /* PWR_TEST_RSTICK=x,y,from,to (a test: the right stick held there from..to seconds after the start, as no test
           can move a pad's stick) */
        static int test = -1; static float tx, ty, t0, t1;
        if (test < 0) { const char *e = getenv("PWR_TEST_RSTICK"); test = e && sscanf(e, "%f,%f,%f,%f", &tx, &ty, &t0, &t1) == 4; }
        const float now = (float)SDL_GetTicks() / 1000.f;
        if (test && now >= t0 && now < t1) { fx = tx; fy = ty; }
        /* PWR_TEST_RSWEEP=from,step,n,axis (a test): from that second, the right stick at 1/n, 2/n ... of full tilt, each
           for step seconds, to the right (axis 0), up (1) or up and right (2), then let go */
        static int sweep = -1, sn, sax; static float s0, sdt, sbase = -1.f, sinc;   /* (,base,inc: base + k inc instead) */
        if (sweep < 0) { const char *e = getenv("PWR_TEST_RSWEEP"); const int n = e ? sscanf(e, "%f,%f,%d,%d,%f,%f", &s0, &sdt, &sn, &sax, &sbase, &sinc) : 0;
                         sweep = n >= 4 && sn > 0 && sdt > 0; if (n < 6) sbase = -1.f; }
        if (sweep && now >= s0 && now < s0 + sdt * sn) {
            const int k = (int)((now - s0) / sdt);
            const float v = sbase >= 0.f ? sbase + (float)k * sinc : (float)(k + 1) / (float)sn;
            fx = sax == 1 ? 0.f : sax == 2 ? v * 0.70710678f : v; fy = sax == 0 ? 0.f : sax == 2 ? v * 0.70710678f : v;
        }
    }
    dead_zone(&fx, &fy, dz_stick[1]);
    const float m = sqrtf(fx * fx + fy * fy);
    aim_kx = aim_ky = 1.f;
    if (!aim_original && m > 0) {   /* the curve, the game's squared vertical undone, its dead zones skipped (above) */
        const float c = powf(m > 1 ? 1 : m, aim_curve), rx = c * fx / m, ry = c * fy / m;
        const float gx = rx, gy = ry < 0 ? -sqrtf(-ry) : sqrtf(ry), g = sqrtf(gx * gx + gy * gy);
        if (g > 0) {
            const float target = g < AIM_G0 ? AIM_G0 : g > 1.f ? 1.f : g, f = target / g;
            const float v = fminf(1.f, AIM_V0 + (1.f - AIM_V0) * (target - AIM_G0) / (1.f - AIM_G0));
            aim_kx = 1.f / f; aim_ky = 1.f / (f * f);
            fx = gx / g * v; fy = gy / g * v;
        } else fx = fy = 0;
    }
    *x = fx; *y = fy; *zl = zl_on || key_zl; *zr = zr_on || key_zr;
    pthread_mutex_unlock(&I);
}
void input_pad_rstick(int x, int y) {
    const int ax = abs(x), ay = abs(y), m = ax > ay ? ax : ay;
    pthread_mutex_lock(&I);
    rs_x = x; rs_y = y;
    uint32_t bit = 0;
    if (rstick_dpad && m >= (rstick_bits ? 11000 : 16000))   /* past half way; let go under a third */
        bit = ax > ay ? (x > 0 ? B_RIGHT : B_LEFT) : (y > 0 ? B_UP : B_DOWN);
    rstick_bits = bit;
    pthread_mutex_unlock(&I);
}
int input_pad_control_now(int button) {
    const int circle = dpad_circle(button);
    if (circle >= 0) return circle;
    const int menu = rf_menu_buttons();
    if (menu && (button == SDL_CONTROLLER_BUTTON_A || button == SDL_CONTROLLER_BUTTON_B)) return button == SDL_CONTROLLER_BUTTON_A ? C_A : C_B;
    const int c = input_pad_control(button);
    return menu && (c == C_A || c == C_B) ? -1 : c;
}
/* "Key X, Gamepad B" */
/* the Switch's menu (overlay.h SwitchMenu): its own buttons' names, and no keys */
static int switch_menu(void) {
#ifdef __SWITCH__
    return 1;
#else
    static int test = -1;
    if (test < 0) test = getenv("PWR_SWITCH_MENU") != NULL;
    return test;
#endif
}
static const char *pad_name(int b) {
    if (switch_menu()) switch (b) {   /* (SDL's buttons are by place: its south is Nintendo's B) */
    case SDL_CONTROLLER_BUTTON_A: return "B";
    case SDL_CONTROLLER_BUTTON_B: return "A";
    case SDL_CONTROLLER_BUTTON_X: return "Y";
    case SDL_CONTROLLER_BUTTON_Y: return "X";
    case SDL_CONTROLLER_BUTTON_BACK: return "Minus";
    case SDL_CONTROLLER_BUTTON_START: return "Plus";
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return "L";
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "R";
    case PAD_TRIGGER_LEFT: return "ZL"; case PAD_TRIGGER_RIGHT: return "ZR";
    }
    switch (b) {
    case SDL_CONTROLLER_BUTTON_A: return "A"; case SDL_CONTROLLER_BUTTON_B: return "B";
    case SDL_CONTROLLER_BUTTON_X: return "X"; case SDL_CONTROLLER_BUTTON_Y: return "Y";
    case SDL_CONTROLLER_BUTTON_BACK: return "Back"; case SDL_CONTROLLER_BUTTON_GUIDE: return "Guide";
    case SDL_CONTROLLER_BUTTON_START: return "Start"; case SDL_CONTROLLER_BUTTON_LEFTSTICK: return "L3";
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return "R3"; case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return "LB";
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "RB"; case SDL_CONTROLLER_BUTTON_DPAD_UP: return "D-pad up";
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return "D-pad down"; case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return "D-pad left";
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return "D-pad right"; case SDL_CONTROLLER_BUTTON_MISC1: return "Share";
    case SDL_CONTROLLER_BUTTON_PADDLE1: return "Paddle 1"; case SDL_CONTROLLER_BUTTON_PADDLE2: return "Paddle 2";
    case SDL_CONTROLLER_BUTTON_PADDLE3: return "Paddle 3"; case SDL_CONTROLLER_BUTTON_PADDLE4: return "Paddle 4";
    case SDL_CONTROLLER_BUTTON_TOUCHPAD: return "Touchpad";
    case PAD_TRIGGER_LEFT: return "LT"; case PAD_TRIGGER_RIGHT: return "RT";
    }
    return "button";
}
/* the triggers' press point (#35: "the second there's any activity on the trigger the action would happen"; the
   Controls tab, settings.ini [native_controls] trigger_press): pressed past it, let go under 60% of it */
static int trigger_press = 50;
void input_set_trigger_press(int percent) { trigger_press = percent < 10 ? 10 : percent > 90 ? 90 : percent; }
int input_trigger_press(void) { return trigger_press; }
int input_trigger_pulled(int right, int value, int *held) {
    (void)right;
    const int press = trigger_press * 32767 / 100, release = press * 6 / 10;
    *held = *held ? value > release : value > press;
    return *held;
}
void input_binding_text(int c, char *buf, size_t n) {
    if (c < 0 || c >= C_COUNT) { snprintf(buf, n, "Not set"); return; }
    char key[64] = "", pad[48] = "";
    const char *const of = switch_menu() ? "" : "Gamepad ";
    if (key_bind[c] >= 0 && !switch_menu()) { const char *k = input_key_name(key_bind[c]); snprintf(key, sizeof key, "%s%s", KEY_IS_MOUSE(key_bind[c]) ? "" : "Key ", k && *k ? k : "?"); }
    static const char *const dir[4] = { "up", "down", "left", "right" };
    const int own = pad_bind[c] >= 0 && dpad_circle(pad_bind[c]) < 0;   /* a pad button that is still its own */
    if (rstick_dpad && c >= C_UP && c <= C_RIGHT)   /* the option: the right stick (and a button bound here that is not the D-pad) */
        snprintf(pad, sizeof pad, "%s%s%sright stick %s", of, own ? pad_name(pad_bind[c]) : "", own ? " / " : "", dir[c - C_UP]);
    else if (rstick_dpad && c >= C_CUP)   /* the option: the D-pad (and the left stick, as always) */
        snprintf(pad, sizeof pad, "%s%s%sD-pad %s", of, own ? pad_name(pad_bind[c]) : "", own ? " / " : "", dir[c - C_CUP]);
    else if (pad_bind[c] >= 0) snprintf(pad, sizeof pad, "%s%s", of, pad_name(pad_bind[c]));
    snprintf(buf, n, "%s%s%s", key, key[0] && pad[0] ? ", " : "", pad[0] || key[0] ? pad : "Not set");
}
/* a key or pad button for control c: taken from any other control that had it */
void input_bind_key(int c, int sym) {
    if (c < 0 || c >= C_COUNT) return;
    for (int o = 0; o < C_COUNT; o++) if (key_bind[o] == sym) key_bind[o] = -1;
    key_bind[c] = sym; input_release_all();
}
void input_bind_pad(int c, int button) {
    if (c < 0 || c >= C_COUNT) return;
    for (int o = 0; o < C_COUNT; o++) if (pad_bind[o] == button) pad_bind[o] = -1;
    pad_bind[c] = button; input_release_all();
}
/* Gamepad combos for Quick save and Quick load (2026-11-14, the user: "multiple button combos such as back+L on the
   controller for save state and back+R to load state"; the settings' main and Controls tabs, which take whatever is
   held when a 5 s count ends; settings.ini [native_controls] quick_save_combo, quick_load_combo): a bit per SDL
   button, the triggers (past their press point) bits 24 and 25. video.c sets them off. By default (2026-12-03, the
   user: "make the save state default select and R and the load state default select and L"): Back + RB saves, Back +
   LB loads. */
#define COMBO_LT (1u << 24)
#define COMBO_RT (1u << 25)
static unsigned combo[COMBO_COUNT] = { 1u << SDL_CONTROLLER_BUTTON_BACK | 1u << SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,
                                       1u << SDL_CONTROLLER_BUTTON_BACK | 1u << SDL_CONTROLLER_BUTTON_LEFTSHOULDER };
unsigned input_combo_bit(int b) {
    if (b == PAD_TRIGGER_LEFT) return COMBO_LT;
    if (b == PAD_TRIGGER_RIGHT) return COMBO_RT;
    return b >= 0 && b < SDL_CONTROLLER_BUTTON_MAX && b < 24 ? 1u << b : 0;
}
unsigned input_combo(int i) { return i >= 0 && i < COMBO_COUNT ? combo[i] : 0; }
void input_set_combo(int i, unsigned mask) {
    if (i < 0 || i >= COMBO_COUNT) return;
    for (int o = 0; o < COMBO_COUNT; o++) if (o != i && mask && combo[o] == mask) combo[o] = 0;
    combo[i] = mask;
}
void input_combo_text(int i, char *buf, size_t n) {
    const unsigned m = input_combo(i);
    size_t len = 0;
    if (n) buf[0] = 0;
    for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX + 2; b++) {   /* SDL's order (Back before the shoulders), the triggers last */
        const int button = b < SDL_CONTROLLER_BUTTON_MAX ? b : b == SDL_CONTROLLER_BUTTON_MAX ? PAD_TRIGGER_LEFT : PAD_TRIGGER_RIGHT;
        if (!(m & input_combo_bit(button)) || len >= n) continue;
        const int w = snprintf(buf + len, n - len, "%s%s", len ? " + " : "", pad_name(button));
        if (w > 0) len += (size_t)w;
    }
}
/* What a key does now (2026-12-13, PrimeRecomp's ways): in menus (everything but play's HUD) Space and Enter choose (the
   game's A), Escape goes back (B; Left Alt too, video.c), Q and E are L and R, whatever they do in play, and the mouse
   points and clicks (video.c); in play the arrows turn the view (the right stick), and the mouse's buttons, if no control
   has them, do as by default: left fires, right locks on, the side ones use AUX ammo, the wheel cycles it. The arrows move
   the circle pad in menus, and Enter is A, where they are not bound. *bit: 2 for the arrows (the D-pad as menus mean it). */
enum { K_RUP = C_COUNT, K_RDOWN, K_RLEFT, K_RRIGHT };   /* the right stick, all the way */
static int key_now(int sym, int *bit) {
    const int menu = !g_samus_returns && rf_menus_now(), c = input_key_control(sym);
    *bit = 1;
    if (menu) {
        switch (sym) {
        case SDLK_SPACE: case SDLK_RETURN: case SDLK_KP_ENTER: return C_A;
        case SDLK_ESCAPE: return C_B;
        case SDLK_q: return C_L;
        case SDLK_e: return C_R;
        }
        if (KEY_IS_MOUSE(sym)) return -1;
    }
    if (c >= 0) return c;
    const int look = !g_samus_returns && !menu;
    if (!look) *bit = 2;
    switch (sym) {
    case SDLK_LEFT: return look ? K_RLEFT : C_CLEFT;  case SDLK_RIGHT: return look ? K_RRIGHT : C_CRIGHT;
    case SDLK_UP: return look ? K_RUP : C_CUP;        case SDLK_DOWN: return look ? K_RDOWN : C_CDOWN;
    case SDLK_RETURN: case SDLK_KP_ENTER: return C_A;
    case KEY_MOUSE(SDL_BUTTON_LEFT): return C_R;      case KEY_MOUSE(SDL_BUTTON_RIGHT): return C_ZL;
    case KEY_MOUSE(SDL_BUTTON_X1): case KEY_MOUSE(SDL_BUTTON_X2): return C_ZR;
    case KEY_WHEEL_UP: case KEY_WHEEL_DOWN: return C_X;
    }
    return -1;
}
int input_key_shown(int c, int menu) {
    if (c < 0 || c >= C_COUNT) return -1;
    if (menu && !g_samus_returns) {
        switch (c) { case C_A: return SDLK_SPACE; case C_B: return SDLK_ESCAPE; case C_L: return SDLK_q; case C_R: return SDLK_e; }
    }
    return key_bind[c];
}
/* Each key held and what it pressed: it stays that until the key comes up (a menu opening under it does not change it) */
#define TAP_KEY 0x2FFFFFFF
static struct { int sym, c, bit; } key_held[24];
static void keys_recount(void) {   /* under I */
    keys = 0; stick_l = stick_r = stick_u = stick_d = 0; key_rx = key_ry = key_zl = key_zr = 0;
    for (size_t i = 0; i < sizeof key_held / sizeof *key_held; i++) {
        if (!key_held[i].sym) continue;
        const int c = key_held[i].c, bit = key_held[i].bit;
        switch (c) {
        case C_CLEFT: stick_l |= bit; break;  case C_CRIGHT: stick_r |= bit; break;
        case C_CUP: stick_u |= bit; break;    case C_CDOWN: stick_d |= bit; break;
        case K_RLEFT: key_rx--; break;        case K_RRIGHT: key_rx++; break;
        case K_RUP: key_ry++; break;          case K_RDOWN: key_ry--; break;
        case C_ZL: key_zl = 1; break;         case C_ZR: key_zr = 1; break;
        default: if (c >= 0 && c < C_COUNT) keys |= ctrl_bit[c];
        }
    }
}
static int key_hold(int sym, int c, int bit, int down) {   /* under I: what it pressed (coming up), or c */
    int free_at = -1, was = -1;
    for (int i = 0; i < (int)(sizeof key_held / sizeof *key_held); i++) {
        if (key_held[i].sym == sym) { was = key_held[i].c; key_held[i].sym = 0; free_at = i; }
        else if (!key_held[i].sym && free_at < 0) free_at = i;
    }
    if (down && c >= 0 && free_at >= 0) { key_held[free_at].sym = sym; key_held[free_at].c = c; key_held[free_at].bit = bit; }
    keys_recount();
    return down ? c : was;
}
int input_key(int sym, int down) {
    int bit = 1;
    const int c = down ? key_now(sym, &bit) : -1;
    pthread_mutex_lock(&I);
    const int did = key_hold(sym, c, bit, down);
    pthread_mutex_unlock(&I);
    return did;
}
/* Taps (input_tap): each 50 ms down and 50 ms up, so the game sees every one, three waiting at most */
static int tap_queue[3], tap_count; static double tap_until; static int tap_down;
void input_tap(int c) {
    pthread_mutex_lock(&I);
    if (tap_count < 3) tap_queue[tap_count++] = c;
    pthread_mutex_unlock(&I);
}
static void taps_update(void) {   /* under I, each update */
    const double t = (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
    if ((!tap_count && !tap_down) || t < tap_until) return;
    if (tap_down) key_hold(TAP_KEY, -1, 1, tap_down = 0);
    else {
        key_hold(TAP_KEY, tap_queue[0], 1, tap_down = 1);
        tap_queue[0] = tap_queue[1]; tap_queue[1] = tap_queue[2]; tap_count--;
    }
    tap_until = t + 0.05;
}
static float look_dx, look_dy; static double look_at;
void input_look_add(float dx, float dy) {
    const double t = (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
    pthread_mutex_lock(&I);
    if (t - look_at > 0.25) look_dx = look_dy = 0;   /* (what the game left untaken meanwhile: a pause, a loading) */
    look_dx += dx; look_dy += dy; look_at = t;
    pthread_mutex_unlock(&I);
}
int input_look_take(float *dx, float *dy) {
    const double t = (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
    pthread_mutex_lock(&I);
    if (t - look_at > 0.25) look_dx = look_dy = 0;
    *dx = look_dx; *dy = look_dy; look_dx = look_dy = 0;
    pthread_mutex_unlock(&I);
    return *dx != 0 || *dy != 0;
}
/* under I: the pad's buttons and its circle pad from what each held button pressed */
static void pad_recount(void) {
    pad_keys = 0; pad_cu = pad_cd = pad_cl = pad_cr = 0;
    for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX + 12 + 2; b++) {
        const int c = (b < SDL_CONTROLLER_BUTTON_MAX ? pad_held[b] : b < SDL_CONTROLLER_BUTTON_MAX + 12 ? raw_held[b - SDL_CONTROLLER_BUTTON_MAX]
                       : trigger_held[b - SDL_CONTROLLER_BUTTON_MAX - 12]) - 1;
        if (c == C_CUP) pad_cu = 1; else if (c == C_CDOWN) pad_cd = 1; else if (c == C_CLEFT) pad_cl = 1; else if (c == C_CRIGHT) pad_cr = 1;
        else if (c >= 0) pad_keys |= ctrl_bit[c];
    }
}
/* a gamepad button through the bindings (controllers with an SDL mapping), the menus' layout in menus */
void input_pad_sdl(int button, int down) {
    const int trigger = button == PAD_TRIGGER_LEFT || button == PAD_TRIGGER_RIGHT;
    if (!trigger && (button < 0 || button >= SDL_CONTROLLER_BUTTON_MAX)) return;
    const int c = down ? input_pad_control_now(button) : -1;
    static int tr = -1; if (tr < 0) tr = getenv("PWR_INPUT_TRACE") != NULL;
    if (tr && down && (button == SDL_CONTROLLER_BUTTON_A || button == SDL_CONTROLLER_BUTTON_B))
        fprintf(stderr, "input: pad %s -> 3DS %s\n", button == SDL_CONTROLLER_BUTTON_A ? "A" : "B", c == C_A ? "A" : c == C_B ? "B" : c < 0 ? "nothing" : "another button");
    pthread_mutex_lock(&I);
    if (trigger) trigger_held[button - PAD_TRIGGER_LEFT] = (unsigned char)(c + 1);
    else pad_held[button] = (unsigned char)(c + 1);
    pad_recount();
    pthread_mutex_unlock(&I);
}
/* raw joysticks (no SDL mapping, video.c): positional layout, south = 3DS B, east = A, west = Y, north = X; in menus
   south = A and east = B, and under the right stick option the hat moves the circle pad, as the mapped pads */
void input_pad_button(int b, int down) {
    static const int map[12] = { C_B, C_A, C_Y, C_X, C_L, C_R, C_SELECT, C_START, C_UP, C_DOWN, C_LEFT, C_RIGHT };
    if (b < 0 || b >= 12) return;
    int c = map[b];
    if (down && b < 2 && rf_menu_buttons()) c = b == 0 ? C_A : C_B;
    if (down && b >= 8 && rstick_dpad) c = C_CUP + (b - 8);
    pthread_mutex_lock(&I);
    raw_held[b] = down ? (unsigned char)(c + 1) : 0;
    pad_recount();
    pthread_mutex_unlock(&I);
}
/* the pad in use went away: none of its buttons stay held */
void input_pad_release(void) {
    pthread_mutex_lock(&I); memset(pad_held, 0, sizeof pad_held); memset(raw_held, 0, sizeof raw_held); memset(trigger_held, 0, sizeof trigger_held); pad_recount(); pthread_mutex_unlock(&I);
}

void input_pad_stick(int x, int y) {
    static int tr = -1; if (tr < 0) tr = getenv("PWR_INPUT_TRACE") != NULL;   /* (on the sticks' events only) */
    if (tr) fprintf(stderr, "input: pad left stick %d,%d\n", x, y);
    pthread_mutex_lock(&I); pad_x = x; pad_y = y; pthread_mutex_unlock(&I);
}

/* the mouse in play (video.c): fire = the left button (3DS Y, Shoot); aim = the right one, Free Aim (L held) with the
   circle pad all the way toward (x, y), a unit vector, y up */
void input_mouse(int fire, int aim, float x, float y) {
    pthread_mutex_lock(&I); mouse_fire = fire; mouse_aim = aim; aim_x = x; aim_y = y; pthread_mutex_unlock(&I);
}
void input_touch(int down, int x, int y) {
    static int tr = -1; if (tr < 0) tr = getenv("PWR_INPUT_TRACE") != NULL;
    if (tr) fprintf(stderr, "input: touch %s %d,%d\n", down ? "down" : "up", x, y);
    pthread_mutex_lock(&I);
    touch_down = down && x >= 0 && x < 320 && y >= 0 && y < 240;
    if (touch_down) { touch_x = x; touch_y = y; }
    pthread_mutex_unlock(&I);
}

void input_release_all(void) {
    pthread_mutex_lock(&I); pad_keys = 0; pad_cl = pad_cr = pad_cu = pad_cd = 0;
    memset(key_held, 0, sizeof key_held); tap_count = tap_down = 0; keys_recount(); zl_on = zr_on = 0; look_dx = look_dy = 0;
    memset(pad_held, 0, sizeof pad_held); memset(raw_held, 0, sizeof raw_held); memset(trigger_held, 0, sizeof trigger_held); rstick_bits = 0;
    pad_x = pad_y = 0; touch_down = 0;
    mouse_fire = mouse_aim = 0; pthread_mutex_unlock(&I);
}
int input_stick_active(void) {
    pthread_mutex_lock(&I); int a = stick_l || stick_r || stick_u || stick_d || pad_cl || pad_cr || pad_cu || pad_cd ||
                                    abs(pad_x) > 6000 || abs(pad_y) > 6000; pthread_mutex_unlock(&I);
    return a;
}
static uint32_t mouse_buttons(void) { return (mouse_fire ? B_Y : 0) | (mouse_aim ? B_L : 0); }
uint32_t input_buttons(void) { pthread_mutex_lock(&I); uint32_t b = keys | pad_keys | rstick_bits | mouse_buttons(); pthread_mutex_unlock(&I); return b; }

/* PWR_TEST_TOUCH=<s>:<x>:<y>,...: a test finger on the touch screen (its pixels) from that run time on, going in a
   straight line to the next point, and <s>:- lifting it, e.g. "22:75:228,22.5:140:120,22.8:-" (tests of the touch
   screen without a mouse: a background window's posted clicks do not reach it, 2026-11-17). 1 while it is down. */
static int test_touch(int *x, int *y) {
    static int state = -1; static const char *script; static double t0;
    if (state < 0) { script = getenv("PWR_TEST_TOUCH"); state = script != NULL; t0 = (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency(); }
    if (!state) return 0;
    const double t = (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency() - t0;
    double pt = -1, px = 0, py = 0; int down = 0;
    for (const char *p = script; p && *p; ) {
        char *end; const double at = strtod(p, &end);
        if (end == p || *end != ':') break;
        p = end + 1;
        int lift = *p == '-', nx = 0, ny = 0;
        if (!lift) { nx = (int)strtol(p, &end, 10); p = end; if (*p == ':') p++; ny = (int)strtol(p, &end, 10); p = end; }
        while (*p && *p != ',') p++;
        if (*p == ',') p++;
        if (at > t) {   /* the next point: on the way to it while down */
            if (down && !lift && pt >= 0 && at > pt) { const double k = (t - pt) / (at - pt); px += (nx - px) * k; py += (ny - py) * k; }
            break;
        }
        pt = at; down = !lift; px = nx; py = ny;
    }
    if (!down) return 0;
    *x = (int)lround(px); *y = (int)lround(py);
    return 1;
}

void input_update(void) {
    pthread_mutex_lock(&I);
    taps_update();
    uint32_t base = shmem ? shmem->addr : 0;
    if (base < 0x1000) { pthread_mutex_unlock(&I); return; }   /* not mapped by the game yet */
    /* the circle pad: its digital directions (keys, and pad buttons bound to it: the D-pad under the right stick option),
       else the analog stick's */
    const int dx = (stick_r || pad_cr) - (stick_l || pad_cl), dy = (stick_u || pad_cu) - (stick_d || pad_cd);
    /* the left stick through its dead zone (the Controls tab; it was a square 18%) */
    float lx = pad_x / 32767.f, ly = pad_y / 32767.f;
    dead_zone(&lx, &ly, sticks_3ds ? 0.f : dz_stick[0]);   /* (with none: within the unit circle) */
    int ax, ay;
    if (sticks_3ds) {   /* as Azahar (above): round(x * 0x9A), averaged with its readings of the last 2 / 234 s */
        static int hx[2], hy[2]; static double ht[2] = {-1, -1};
        const double t = (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
        const int nx = (int)roundf(lx * 0x9A), ny = (int)roundf(ly * 0x9A);
        int sx = nx, sy = ny, n = 1;
        for (int k = 0; k < 2; k++) if (ht[k] >= 0 && t - ht[k] <= 2.0 / 234.0 + 1e-4) { sx += hx[k]; sy += hy[k]; n++; }
        ax = sx / n; ay = sy / n;   /* (whole steps, toward zero, as Azahar's sum / 3) */
        hx[1] = hx[0]; hy[1] = hy[0]; ht[1] = ht[0]; hx[0] = nx; hy[0] = ny; ht[0] = t;
    } else { ax = (int)lrintf(lx * CIRCLE_MAX); ay = (int)lrintf(ly * CIRCLE_MAX); }
    int cx = dx * CIRCLE_MAX, cy = dy * CIRCLE_MAX;
    if (!cx && !cy) { cx = ax; cy = ay; }
    if (mouse_aim) { cx = (int)lrintf(aim_x * CIRCLE_MAX); cy = (int)lrintf(aim_y * CIRCLE_MAX); }
    uint32_t btn = keys | pad_keys | rstick_bits | mouse_buttons();
    /* A Teleport Station's area map (#69; 2026-11-22, the user: "the mouse does work but the wasd keys do not work on
       that"): the game chooses the station with the D-pad's Left and Right only, its circle pad moving the map, while
       the world map before it takes either. There the circle pad's digital Left and Right (WASD, the arrows, a pad's
       D-pad under the right stick option) are the D-pad's; the analog stick still moves the map. */
    if (dx && !mouse_aim && rf_station_map()) { btn |= dx > 0 ? B_RIGHT : B_LEFT; cx = 0; }
    if (rf_input_blocked()) { btn = 0; cx = cy = 0; }   /* Samus Returns' touch navigation has the pad (rf/compositor.cpp) */
    if (cx > 0x28) btn |= B_CRIGHT; if (cx < -0x28) btn |= B_CLEFT;
    if (cy > 0x28) btn |= B_CUP;    if (cy < -0x28) btn |= B_CDOWN;
    /* the D-pad as the menus mean it: the 3DS D-pad's bits, the pad's D-pad bound to the circle pad (the right stick
       option) and the arrow keys (stick_* bit 1); not the circle pad's own keys (WASD) nor the analog stick */
    const int mx = (pad_cr || (stick_r & 2)) - (pad_cl || (stick_l & 2)), my = (pad_cu || (stick_u & 2)) - (pad_cd || (stick_d & 2));
    const int kx = ((stick_r & 1) != 0) - ((stick_l & 1) != 0), ky = ((stick_u & 1) != 0) - ((stick_d & 1) != 0);
    const uint32_t dpad = rf_input_blocked() ? 0 : (btn & (B_RIGHT | B_LEFT | B_UP | B_DOWN)) | (mx > 0 ? B_RIGHT : 0) |
                          (mx < 0 ? B_LEFT : 0) | (my > 0 ? B_UP : 0) | (my < 0 ? B_DOWN : 0);
    int td = touch_down, tx = touch_x, ty = touch_y, take_dpad = 0;
    int test_x = 0, test_y = 0;
    const int test_down = test_touch(&test_x, &test_y);
    if (rf_footer_input(&btn, dpad, &take_dpad, &cx, &cy, &tx, &ty)) td = 1;   /* Samus Returns: the menus' touch buttons on the D-pad */
    else if (rf_injected_touch(btn, &tx, &ty)) td = 1;   /* Samus Returns: a beam, missile or Morph Ball tap (rf/compositor.cpp) */
    else if (test_down) { td = 1; tx = test_x; ty = test_y; }
    else { tx = touch_x; ty = touch_y; }
    if (take_dpad) {   /* the D-pad is the menu's (the pause map's toolbar): the game keeps the stick and the WASD keys */
        btn &= ~(B_RIGHT | B_LEFT | B_UP | B_DOWN | B_CRIGHT | B_CLEFT | B_CUP | B_CDOWN);
        if (!(take_dpad & 4) && !mouse_aim && (dx || dy)) {   /* (4: the stick as the menu gave it, a map pin's push) */
            cx = kx * CIRCLE_MAX; cy = ky * CIRCLE_MAX;
            if (!cx && !cy) { cx = ax; cy = ay; }
        }
        if (take_dpad & 2) cx = cy = 0;   /* (the stick too: a pin dragged with it) */
        if (cx > 0x28) btn |= B_CRIGHT; if (cx < -0x28) btn |= B_CLEFT;
        if (cy > 0x28) btn |= B_CUP;    if (cy < -0x28) btn |= B_CDOWN;
    }
    {   /* Federation Force's main menu without its Manual (rf/ff_screen.cpp ff_menu_input) */
        extern int g_samus_returns; extern void ff_menu_input(uint32_t *buttons, int *cy, int *touch, int *tx, int *ty);
        if (!g_samus_returns) ff_menu_input(&btn, &cy, &td, &tx, &ty);   /* (and the loadout's MODs and Messages: a tap) */
        if (cy >= -0x28) btn &= ~B_CDOWN;
    }
    if (td) btn |= B_TOUCH;
    atomic_store_explicit(&touch_given, td, memory_order_relaxed);
    uint64_t now = k_ticks();
    /* pad ring */
    uint32_t idx = (rd32(base + 0x10) + 1) & 7;
    if (idx == 0) { uint64_t t = rd32(base) | (uint64_t)rd32(base + 4) << 32; wr32(base + 8, (uint32_t)t); wr32(base + 12, (uint32_t)(t >> 32)); wr32(base, (uint32_t)now); wr32(base + 4, (uint32_t)(now >> 32)); }
    uint32_t e = base + 0x28 + idx * 0x10;
    wr32(e, btn); wr32(e + 4, btn & ~prev_buttons); wr32(e + 8, ~btn & prev_buttons);
    {   /* PWR_INPUT_TRACE: the circle pad as the game gets it, on each change */
        static int tr = -1, lx0, ly0; if (tr < 0) tr = getenv("PWR_INPUT_TRACE") != NULL;
        if (tr && (cx != lx0 || cy != ly0)) { lx0 = cx; ly0 = cy; fprintf(stderr, "input: circle pad %d, %d\n", cx, cy); }
    }
    wr16(e + 12, (uint32_t)cx); wr16(e + 14, (uint32_t)cy);
    wr32(base + 0x1C, btn); wr16(base + 0x20, (uint32_t)cx); wr16(base + 0x22, (uint32_t)cy);
    wr32(base + 0x10, idx);
    prev_buttons = btn;
    /* touch ring */
    uint32_t tb = base + 0xA8, ti = (rd32(tb + 0x10) + 1) & 7;
    if (ti == 0) { uint64_t t = rd32(tb) | (uint64_t)rd32(tb + 4) << 32; wr32(tb + 8, (uint32_t)t); wr32(tb + 12, (uint32_t)(t >> 32)); wr32(tb, (uint32_t)now); wr32(tb + 4, (uint32_t)(now >> 32)); }
    uint32_t te = tb + 0x20 + ti * 8;
    wr16(te, td ? (uint32_t)tx : 0); wr16(te + 2, td ? (uint32_t)ty : 0); wr32(te + 4, (uint32_t)td);
    wr16(tb + 0x18, td ? (uint32_t)tx : 0); wr16(tb + 0x1A, td ? (uint32_t)ty : 0); wr32(tb + 0x1C, (uint32_t)td);
    wr32(tb + 0x10, ti);
    KObject *ev = pad_event;
    pthread_mutex_unlock(&I);
    if (ev) k_signal(ev);
}
