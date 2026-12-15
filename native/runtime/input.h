/* host input -> hid:USER shared memory (input.c) */
#ifndef PWR_INPUT_H
#define PWR_INPUT_H
#include "kernel.h"
void input_bind(KObject *mem, KObject *pad0);   /* hid:USER GetIPCHandles created these */
int input_key(int sdl_keycode, int down);        /* through the bindings below: the control it works now (or worked, coming up), or -1 */
/* The mouse's buttons and wheel as keys (2026-12-13, as PrimeRecomp's bindings): a binding takes one as it takes a key */
#define KEY_MOUSE(b) (0x20000000 | (b))         /* b: SDL_BUTTON_LEFT (1) .. SDL_BUTTON_X2 (5) */
#define KEY_WHEEL_UP 0x20000010
#define KEY_WHEEL_DOWN 0x20000011
#define KEY_IS_MOUSE(k) ((k) > 0x20000000 && (k) <= KEY_WHEEL_DOWN)
const char *input_key_name(int key);            /* "E", "Mouse Left", "Wheel Up" */
int input_key_shown(int c, int menu);           /* the key a control's prompt names, in play or in menus (-1: none) */
void input_tap(int c);                          /* a control pressed and let go again (a wheel's notch, Left Alt in menus) */
/* The mouse's motion in play, in counts (right and down positive): summed by video.c, taken by the game's aiming once per
   frame of it (rf/ff_patches.cpp) */
void input_look_add(float dx, float dy);
int input_look_take(float *dx, float *dy);      /* 0 when it has not moved */
void input_pad_sdl(int sdl_button, int down);   /* a game controller's button (SDL_GameControllerButton), through the bindings */
/* The bindings (the settings overlay's Controls tab): the 3DS buttons in its order, then the circle pad's four directions
   (keys or pad buttons; the left stick and the arrows move it too), a key and a pad button each (-1: none) */
enum { C_A, C_B, C_X, C_Y, C_L, C_R, C_ZL, C_ZR, C_START, C_SELECT, C_UP, C_DOWN, C_LEFT, C_RIGHT,
       C_CUP, C_CDOWN, C_CLEFT, C_CRIGHT, C_COUNT };
const char *input_control_label(int c);         /* "A", ..., "D-pad right" */
const char *input_control_key(int c);           /* its settings.ini name */
int *input_key_binds(void);                     /* C_COUNT SDL keycodes */
int *input_pad_binds(void);                     /* C_COUNT SDL_GameControllerButtons */
void input_default_keys(void);
int input_keys_are_old_defaults(void);          /* Federation Force: the keys as they were by default before mouse aiming */
void input_default_pad(void);
void input_game_defaults(int samus_returns);   /* the game's own pad defaults (Federation Force: RT fires) */
int input_key_control(int sdl_keycode);         /* the control bound to it, or -1 */
int input_pad_control(int sdl_button);
int input_pad_control_now(int sdl_button);      /* the same, in the menus' layout while it applies (rf_menu_buttons) */
int input_pad_bound(int c, int menu);           /* the pad button control c has (menu: in the menus' layout), or -1 */
void input_binding_text(int c, char *buf, size_t n);   /* "Key X, Gamepad B" */
void input_bind_key(int c, int sdl_keycode);
void input_bind_pad(int c, int sdl_button);
/* The triggers as buttons a control can be bound to (#35), pressed past the press point (input_trigger_press, % of their
   travel) and let go under 60% of it; ZL and ZR's by default. Beyond SDL's buttons, so a pad button is never one. */
#define PAD_TRIGGER_LEFT 100
#define PAD_TRIGGER_RIGHT 101
/* Gamepad combos for the settings' Quick save and Quick load: the buttons held together, a bit each (input_combo_bit),
   0 for none; video.c sets them off in play */
enum { COMBO_SAVE, COMBO_LOAD, COMBO_COUNT };
unsigned input_combo_bit(int sdl_button);        /* an SDL_GameControllerButton or PAD_TRIGGER_*: its bit (0: none) */
unsigned input_combo(int which);
void input_set_combo(int which, unsigned mask);  /* taken from the other one if it had the same */
void input_combo_text(int which, char *buf, size_t n);   /* "Back + LB", "" for none */
void input_set_trigger_press(int percent);       /* 10..90 */
int input_trigger_press(void);                    /* the press point, % */
int input_trigger_pulled(int right, int value, int *held);   /* a trigger's axis (0..32767) -> pressed or not, with *held its state */
void input_pad_button(int pos_button, int down); /* raw joysticks, positional: 0=south 1=east 2=west 3=north 4=L 5=R 6=select 7=start 8..11=dpad up/down/left/right */
void input_pad_release(void);                   /* the pad went away: its buttons come up */
void input_pad_stick(int x, int y);             /* -32768..32767, y up positive */
void input_pad_rstick(int x, int y);            /* the right stick, the same: the D-pad under the option below */
void input_zlzr(int right, int down);           /* ZL (0) or ZR (1) pressed or let go (key or pad, through the bindings) */
int input_zr_held(void);                        /* ZR held (a key or pad button bound to it: RB by default) */
/* The Circle Pad Pro's (ir.c): the right stick (-1..1, y up; dead zone applied) and ZL, ZR held */
void input_cpp(float *x, float *y, int *zl, int *zr);
/* the sticks' dead zones (a share of full tilt, 0..0.5), the right stick's aim curve (1 = linear .. 4) and whether it goes
   to the game as it is (original: no curve, the game's own dead zone kept) */
void input_set_sticks(float dz_left, float dz_right, float curve, int original, int as_3ds);
void input_aim_scale(float *kx, float *ky);   /* the game's aim speeds across / up and down times these for the right stick now */
void input_set_right_stick_dpad(int on);        /* the Aeion abilities (D-pad) on the right stick, the pad's D-pad the circle pad */
int input_right_stick_dpad(void);
void input_touch(int down, int x, int y);       /* bottom-screen pixel coordinates */
void input_mouse(int fire, int aim, float x, float y);   /* the mouse in play: Shoot, and Free Aim toward (x, y) (unit, y up) */
void input_update(void);                        /* once per VBlank */
void input_release_all(void);                 /* settings overlay opened: nothing stays held in the game */
int input_stick_active(void);                   /* circle pad deflected (keys or gamepad): flying, for the auto screen layout */
uint32_t input_buttons(void);                   /* current digital buttons (HID bit layout: bit 2 = Select, bit 3 = Start) */
/* free look (freelook.c): the right stick orbits the chase camera when enabled */
void freelook_enable(int on);
void freelook_stick(int x, int y);              /* -32768..32767, y up positive */
/* draw distance multiplier 1..4 (drawdist.c); applied when the game loads its settings */
void drawdist_set(int k);
#endif
