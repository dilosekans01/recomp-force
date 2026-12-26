# recomp-force: Samus Returns without an emulator

`recomp-force` runs Metroid: Samus Returns the way
[Woohoo! Flight School](https://github.com/thefixinhixon/woohoo-flight-school) runs Pilotwings Resort: the game's
ARM code is native code recompiled from the player's own dump, and everything around it (the 3DS kernel, the system
services, the PICA200 GPU, the DSP) is a small hand-written runtime instead of an emulator. Azahar is not part of it.

```
your dump ──> tools/rf/recomp/build_module.py ──> user/rf/recomp/rf_aot.dll   (the same library the launcher's
                                                                                  "Native code" Build makes)
recomp-force.exe ── loads the dump's .code, ExHeader and RomFS straight from the dump file (a compressed .zcci too)
               ── loads rf_aot.dll and checks it (module version, sizeof(Ctx), SHA-256 of aot_runtime.h)
               ── runtime/dispatch.cpp: one host thread per guest thread, function to function through the module
               ── runtime/kernel.c, services.c, fs.c, gsp.c, dsp.c, pica*.c, video.c, input.c (from Woohoo! Flight School)
```

## Status (2026-11-02)

**Works:** boot, the game's own start-up (kernel objects, threads, timers, srv/APT/fs/cfg/hid/gsp/dsp/ir/nfc),
loading from the RomFS inside the dump, the title screen, the file select with the player's saves, and gameplay
(walking, jumping, room transitions, the pause map) at 30, 60, 90, 120 or 144 FPS (`--fps`, else the settings'). Audio runs (no underruns in
tests). Tested on Windows with an RTX 5090 at 1x-10x internal resolution (4K = 9x), and on a 100% save.

**Samus Returns' own features** (`runtime/rf/`, C++ sharing `src/rf`'s headers with the emulator-based build):
- The player's settings: `user/rf/settings.ini`, as the launcher writes it (`--settings`; by default
  `user/rf/settings.ini`, or `../rf/settings.ini` from `user/native`). Its frame rate applies unless `--fps` says.
- The single 16:9 screen (`--layout=single`, F9 cycles to it): `compositor.cpp` ports the emulator build's compositor
  (renderer_vulkan.cpp DrawRfScreens): the bottom screen is classified each frame (`bottom_classifier.h`) and its HUD
  pieces (energy, beam slots, the minimap following Samus's marker where the game's own minimap draws it: its icon's
  place on the screen, read from the game's interface (`minimap.cpp`, 2026-11-12; found by its color, a Missile
  Reload Station's red icon once took its place). On another version of the game it is still found by its deep red,
  so a red map pin is not taken for it, with the map's thin orange lines, the elevator shafts, left out (#40, #44), and
  taken far from its last place only once it holds there 0.75 s; the counters), menus (a panel, the title menus without
  their backdrop), prompts and the gallery layout are drawn over the view by `rf.vert`/`rf.frag`. `pica_vk.c`
  squeezes the top screen's world draws to 16:9 and applies the camera zoom in clip space, and leaves out the title
  menus' backdrop quads (out of play only: the map pins tool draws the same ones once a pin is placed, #43). When an
  area's last Metroid dies, the DNA scanner has the game's map show the way on (the minimap's +0x22A, cleared by the
  game's own time; `minimap.cpp rf_map_focus`, 2026-11-14): the whole bottom screen then shows over the view as an
  elevator's map does, at most 15 s at a time (`PWR_TEST_DNA_SCAN=<s>` sets the minimap going so, that long into play;
  its time is not counted down then). The mouse touches the panel while it shows. The map's brightness setting (1-2)
  brightens the minimap's colors in `rf.frag`, scaled as a whole where one would pass 1 (for HDR, where it showed at
  paper white beside the expanded highlights). While R is held (missiles, Power Bombs) the HUD
  keeps the beams in its beam slots (2026-11-03): the game draws the missiles in them then (the touch screen's choice
  of missile), so `video.c` draws the slots from its copy of the bottom screen's slot column, made each frame R is not
  held, from a press while the HUD shows until 350 ms after R comes up (the beams flash back in), and their
  classification waits; the missile counter lights as the game lights it. In Morph Ball the game grays the beam row,
  but the beam can still be changed: the lit slot is then the one with by far the most of its pixels over 120
  (`bottom_classifier.h` ReadBeamSlots; before, the HUD kept its highlight on the old slot, over a dimmed icon, and
  RT tapped the same slot again). Since 2026-11-16 that copy and that reading are only the fallback: the beam slots'
  icons are the game's own sprites (`gui_assets.cpp`: `gui/textures/texturehudopaque.bctex` from the RomFS, with the
  mods' files, or the texture pack's replacement of it; source 3, `rf.frag` mode 4, tinted as the touch screen shows
  them), drawn at the state the game holds (`cheats.cpp rf_samus_beam`: the beam from her gun component's gun in use,
  told by the primary slot holding it, as the usual beam has a gun per upgrade; Morph Ball from the game object's
  player handles; which slots show from her inventory). The touch screen's slots had
  shown Beam Burst's frame over the first two as a blob and a smear, and in Morph Ball the Ice Beam's had faded out
  while the Grapple Beam's had not (the user's recording). The usual beam's slot shows her best beam (Plasma, Spazer,
  Wave or the Power Beam's icon), as the game's does. The DNA and Metroid counters (2026-11-17) are drawn the same way:
  the numbers are her items `ITEM_ADN` and `ITEM_METROID_TOTAL_COUNT` less `ITEM_METROID_COUNT` (what the game's HUD
  `UpdateDNACounter`, 0x4F7B4C, writes into the touch screen's bar), in its `digital_hefty` font
  (`system/fonts/mlsix16.bfont` and the glyph atlas `defaultfnt.bctex`, both inside `packs/system/*.pkg`: a package is
  a table of CRC-32 name hashes without the final inversion, start and end); the icons are the bar's sprites from
  `texturehud.bctex`, and the Metroid radar's three layers and its flare take the colors its logic gives them each
  frame (`cheats.cpp rf_metroid_radar`: the logic object, vtable 0x6E4FEC, found on the heap on a worker), its pulse
  included. `gui_assets.cpp` holds these atlases and fonts (sprites and glyphs pulled in half a texel: drawn larger
  than the game draws them, a rectangle's edge otherwise took in the next sprite). A picture on the bottom screen with a cyan edge, such as the
  ship's cockpit after a file's Continue, is not taken for a menu (it had shown as the panel, its outline over the view for about a second):
  the pause menu's pages stand over its bottom bar, a rule in the last rows, which the picture lacks. The panel
  shows the bottom screen only while it reads as a menu: when it stops, the panel holds and fades out on `video.c`'s
  copy of the menu as last seen (2026-11-12; live, the cockpit picture flashed over the view for 0.2 s).
- Fill 16:10 screens (2026-11-06, issue 38; on by default, `settings.ini` `fill_16_10`, never on without Widescreen,
  as Ultrawide): in play the view also takes a window's aspect when it is taller than 16:9, down to 16:10 (the Steam
  Deck, most laptops, a Mac in fullscreen below its notch), keeping 16:9's width and showing more above and below:
  `presentation.h` ViewScaleV squeezes the world up the view (0.9 at 16:10, `rf_world_scale`'s clip x), and the
  camera's gain takes the larger of the two squeezes (1/0.9). The mouse's aim reads the same scale. Off, 16:9 with bars
  above and below. Where a room's camera limits hold the 3DS's frame at its edge, the extra rows (5.5% at the top and
  the bottom) may show past the room.
- Ultrawide (2026-11-03; the Display tab's Ultrawide, on by default, `settings.ini` `ultrawide`): in play the view
  takes the window's aspect when it is wider than 16:9, up to 32:9, everything still on the one screen
  (`compositor.cpp` ViewAspectWanted; wider still, bars at the sides). It widens Widescreen (16:9), so it is never on
  without it (2026-11-04): turning it on turns Widescreen on, Widescreen off turns it off, and a settings file with
  Ultrawide but not Widescreen reads as neither (`settings.cpp`). The world's squeeze becomes 5:3 over the view's
  aspect (`P::view_aspect`, `presentation.h` ViewScale: 15/16 at 16:9, 15/32 at 32:9), and the camera's field of view
  widens to match (`camera_fov.cpp`: a gain of about 2.1 at 32:9, 3.05 with the smallest zoom), so the game shows and
  culls for the whole width. The HUD keeps to the view's corners, or to its middle 16:9's (the HUD tab's "HUD within
  16:9", `hud_within_16_9`); menus stay centered. The title menus, the gallery and the prologue stay 16:9, as the game
  draws their scenes for its own view and their art (the title's logo) as camera-facing quads without depth test,
  which would stretch; the view eases between the two (~0.4 s). The picture is rendered 400 x 240 times the internal
  resolution and stretched across, so a wide view is softer across than up: a higher internal resolution, or the FSR
  filter, sharpens it. `--window_aspect=21:9` (or `32:9`, `2.37`) opens the single layout's window at that shape.
- Input: RT taps the next beam slot, LT the minimap (Morph Ball), as injected touches while the HUD shows (C and
  Left Shift too, and the mouse wheel: down the next beam, up the one before). With R held the game shows Missile,
  Super Missile and Power Bomb in the beam slots and chooses Super Missiles only by touch: RT (or the wheel) then taps
  Missile or Super Missile, whichever is not lit (`compositor.cpp rf_trigger`; the lit one is read from the bottom
  screen 120 ms into R's hold, and an RT before that waits for it; the choice lasts between holds, and in Morph Ball R
  lights the Power Bomb by itself, so nothing is tapped then). A missile tap ends when R comes up. The pad's
  Back/Select opens the settings panel (`select_layout`: `settings`, or true for the next layout, false for 3DS
  Select). Every pad SDL can map is open; the one used last is read.
- The buttons as the player's device names them (`rf/glyphs.cpp`, `src/rf/button_glyphs.h`), from the last input
  (a pad's button or a stick pushed past half way, a key, a mouse button) and SDL's controller type: an Xbox pad (and
  Steam's virtual pads, and pads SDL cannot name) shows the game's letter icons as Xbox labels those buttons, a
  PlayStation pad its symbols (drawn into the icons as the game cuts its letters), a Nintendo pad the game's own, the
  keyboard the letter or digit of the key bound to each (the space bar's sign for Space, the game's icon where the
  key's name is longer). The icons are redrawn in the game's three icon textures as `pica_vk.c` uploads them (the font
  sheet, the interface atlas and the top screen's atlas with the dialogs' A and B; a texture pack's too; uploaded again
  when the device changes; `PWR_RF_TRACE=1` lists the hashes of textures of a sheet's size that are not it). The control reminders beside the menus, the Controls tab's
  reference and the settings' footer name the same buttons (the keys by name, the circle pad's and touch navigation's
  from the bindings). `RF_BUTTON_ICONS=xbox|playstation|nintendo|keyboard` forces one.
- Choosing and going back (2026-11-03): an Xbox or PlayStation pad chooses with its bottom face button (A, Cross:
  3DS A) and goes back with its right one (B, Circle: 3DS B) in the game's menus, its dialogs over play ("Save your
  progress?"), touch navigation and the settings, while in play the bottom button stays B (jump) and the right one A,
  as bound (`input.c` input_pad_bound, the menus' layout). The layout applies unless the HUD shows: from the
  classifier's Menu at once, from anything else once held 300 ms (a dialog over play shows the emblem below, as
  cutscenes and loading do; `compositor.cpp` rf_buttons_state), and while the top screen's message box shows, the HUD
  below or not (USMComposition, `gui_tree.cpp rf_gui_dialog`: a Recharge Station's "Ammo is already filled to
  capacity." keeps the HUD, and until 2026-11-18 its A, drawn as the pad's bottom button, was Jump there and did
  nothing). A button keeps the 3DS button it pressed until it
  comes up, so the button that chose Continue does not jump. The reminders follow, and the icons: the bottom screen's
  and text's from a Menu or a Prompt held 300 ms until the HUD shows (the menus' check mark shows A or Cross there; a
  dialog over play keeps play's, as its text names play's buttons), the dialogs' "A check mark" and "B cross" always.
  A Nintendo pad keeps the game's layout, which its labels already match; SDL is asked for every pad's buttons by
  position (SDL 2 gave a Nintendo pad's by label, so its A came as the bottom button). `PWR_RF_TRACE=1` logs the
  layouts changing. The Controls tab's "Nintendo menu layout" (off by default; `settings.ini` `[native_controls]`
  `menu_confirm_right`; recomp-force issue 1) turns the menus' layout off for every pad: menus, dialogs, touch navigation and
  the settings then choose with the button bound to the game's A and go back with the one bound to its B (by default
  the right and bottom ones), and the icons and reminders name those (`glyphs.cpp` ChooseButton, BackButton).
- The Aeion abilities on the right stick (2026-11-03; the Controls tab's checkbox, in the launcher and the game's menu,
  `settings.ini` `[native_controls]` `right_stick_dpad`): the right stick pushed past half way is the 3DS D-pad in the
  one direction it is pushed furthest (let go under a third), and the pad's D-pad moves the circle pad as the left
  stick does, whatever its buttons are bound to (`input.c` input_pad_rstick; a raw joystick's hat too). Touch
  navigation still steps with the D-pad. The Controls rows and reference name the right stick and the D-pad then.
- Federation Force's keyboard and mouse (`input.c`, `video.c` `ff_mouse_frame`, `rf/ff_patches.cpp` `MouseSample`), after
  PrimeRecomp's: the mouse turns the view itself, 0.044 degrees a count at sensitivity 1 (Controls tab: Mouse aim, Mouse
  sensitivity, Invert vertical), captured while the HUD shows and let go in menus and cutscenes; locked on it moves the
  reticle around the target. WASD moves, the left button fires, the right locks on, the wheel or R cycles AUX ammo and F
  or a side button uses it, Space jumps, Left Shift sidesteps, E acts (the game's A), Tab or M is the map, J the log, Esc
  the pause menu, the arrows aim too. In menus Space or Enter accepts, Esc or Left Alt goes back, Q and E are L and R.
  Mouse buttons and the wheel can be bound like keys. Tests: `PWR_TEST_LOOK`, `PWR_TEST_MOUSE`, `PWR_FF_MOUSE_TRACE=1`.
- Samus Returns' mouse aiming (`video.c`, `input.c`): in play the left button shoots (3DS Y; on the bottom screen it still touches)
  and the right one held is Free Aim (3DS L) with the circle pad all the way toward the pointer from Samus: her
  entity's position (Samus's handle at the game +0xFC, then +0xFC..+0x104, about her arm cannon's height) seen by the
  game's camera (`rf_samus_view`), then the zoom and the 16:9 squeeze, then the top screen's place in the window. The
  pointer is a crosshair over the top screen in play and hides while a pad is in use until the mouse moves.
- Touch navigation (`src/rf/touch_nav.cpp`, compiled in as it is): T (the pad's L3 too, while a menu showed, until
  2026-11-17: the user, "Remove the L3 stick pointer control. It's no longer needed", the D-pad working the pause and
  file select's touch buttons; the settings' reference names it on the keyboard only), puts
  a highlight on the touch screen's buttons (a free cursor where none are known); the D-pad, the circle pad's keys,
  arrows or left stick move it, the pad's choosing button (above), A's key or Return touches (hold to drag), its back
  button, B's key or Escape leaves.
  The panel shows meanwhile and the game gets no other input. The classifier's page is published only once it has
  held for 3 frames and 80 ms, like its state: menus sliding in read as no page for a few frames.
- The settings menu (F1 or Select) is the emulator build's own: `src/rf/overlay.cpp` (Dear ImGui) compiled in as it is,
  drawn last in the presentation pass with dynamic rendering (`rf/overlay_host.cpp`), so its tabs and look are the same.
  The player's options are its `PlayerSettings` in the same `settings.ini`; display and sound changes apply at once
  and go to `settings.ini` `[native]`, which the launcher takes over when recomp-force exits. The resolution goes up to
  4x. Restart exits with code 75 and the launcher starts it again. recomp-force's own rows: Bloom (the game's glow,
  0-100%, default 75%: `pica_vk.c bloom_scale` scales the combiner constant of the pass that adds the blurred,
  downscaled scene), HDR (below), and since 2.0.6 Anti-aliasing (FXAA, #51), Smooth texture packs (#51: a pack's
  replacement sampled linearly where the game's registers ask for nearest, `tex_packed` in both renderers' `sampler_for`)
  and brightness, contrast and saturation (#25, 50-150%). FXAA and the colors run in the pass that turns each screen
  upright at the internal resolution (`hi_screen`, `present.frag` mode 4 and `mode.w`), before FSR or the stretch to
  the window, so the HUD (drawn from the bottom screen) gets the same colors; a screen decoded on the CPU gets them in
  its final quad instead. The Controls tab rebinds a key and a pad button per 3DS button (`input.c`, `settings.ini`
  `[native_controls]`); Select's binding opens the menu, ZL and ZR are the triggers' taps.
- The title menus from the game's interface (2026-11-17, `gui_tree.cpp`): the title's prompt ("Press A to Start",
  the prologue's pages) and the file select (its files, a file's choices, its dialogs) are drawn from the game's own
  tree of display objects instead of the touch screen's copy, with its sprites and fonts (`gui_assets.cpp`), its
  colors, animations and state. The GUI manager (`*0x76F240`) keeps the title menus' root first in its list at +0x244.
  Display objects hold their drawn rectangle (+0x10, +0x1C: fractions of 320x240), scale (+0x24), color (+0x30), screen
  (+0x40: 1 the touch screen), visibility (+0x44) and a name record (+0xD0); containers list their children from +0xFC
  ({child, next}); sprites their texture's path hash (+0x114), rectangle (+0x118), blend (+0x12C: 1 additive), sheet
  item (+0x150) and flips (+0x15D, +0x15E); labels their UTF-16 text (+0xF8, +0xFC), font (+0x148, whose resource names
  its file by hash) and alignment (+0x15C). Text runs in lines of 1.2 times the font's size, broken at `|` (the game's
  line break) or where a word would pass the box, the block centered in a taller box; `@[NAME]` embeds a button's icon.
  The see-through panel leaves out the backdrop sprites as the renderer left them out of the copy; while the panel fades
  after a file is chosen it shows the last live frame's. Other menus, and any screen whose tree cannot be read, keep the
  copy; `PWR_GUI_COPY=1` draws the copy instead, to compare. On the file select the D-pad also reaches Copy and Delete
  (`compositor.cpp rf_footer_input`, from `input.c`): with a file open, Up and Down are one list, the file's choices
  then Copy and round again, a step a press and repeating while held; on a choice it gives the game the presses that
  take its choice there (counted, as the interface shows a new choice only after its animation; the game wraps, so
  from Copy one Down is Continue), on Copy the game keeps its choice and it is drawn unchosen. Right from Copy is
  Delete, A taps the button chosen (an injected touch); the buttons the list used are kept from the game until
  released, and the chosen footer button is lit as the game lights its chosen buttons.
- The pause menu from the game's interface too (2026-11-17): its map, Samus and map pins pages are drawn from the
  in-game root (the GUI manager's first element in play, vtable 0x6E4C98, which holds the HUD and the pause menu's
  IngameMenuComposition; read only while a menu or prompt shows). The map's rooms are a tile grid (vtable 0x6E4DB8:
  54 x 31 cells of 10 pixels over the area, each a tile of `texturehud.bctex`, the u, v of its corners kept by the mesh
  it builds: vtable 0x6E78C0, columns +0x14, rows +0x18, cells +0x6C, column by column; wholly transparent tiles
  skipped. Each corner's color is at +0x70 (RGBA floats, 64 bytes a cell): 0.25 for the rooms Samus has been in, 0.15
  for those a Scan Pulse showed but she has not been in, which the game draws at 60%; until 2026-11-18 the colors were
  left out and a scan drew its rooms as visited. It is reached by the game's own pointers: the grid's +0xF4 is its drawing object (second vtable 0x6E8560 at
  +0x10), whose +0xE8 is the render object, whose +0x44 is the mesh (0x104 bytes made at 0x1748C4). Each is a block of
  the game's heap, right after the grid on a fresh heap and elsewhere in a longer session; until 2026-11-17 the mesh
  was looked for next to the grid, and the user's maps showed no rooms, the surface's too once another area's map had
  been looked at),
  the doors, items and Samus's icon sprites, all clipped to the map's view (the container MinimapHang). The HUD's text
  class (0x6E5CA0: text +0x12C, font +0x11C, alignment +0x120) is drawn as labels are; a label's lines are its line
  height apart (+0x158). The game's button icons in the font and interface atlases follow the player's device as
  `glyphs.cpp` draws them into the game's own uploads (`rf_glyph_patch`). The D-pad works the touch buttons
  (`compositor.cpp PauseInput`, through the same input hook as the file select's footer): on the map page Left and Right
  go along the toolbar (the world map, map pins, information, settings; the amiibo button drawn darkened and passed
  over), A taps the one chosen and the D-pad no longer moves the map (input.c keeps the menus' D-pad, its own bits, the
  pad's D-pad bound to the circle pad and the arrow keys, from the game; the analog stick and WASD still move it); on
  the map pins tool Left and Right choose a pin and LT held (video.c `rf_trigger_hold`) puts a finger on it that the
  stick moves, lifted when LT is let go, where the game places the pin. The drag holds whatever the touch screen's
  reading says meanwhile (the bar changes under a pin taken up). The Samus page keeps the game's own D-pad.
  Between two pause pages the game shows its emblem on the touch screen for some 0.2 s (the classifier reads Logo):
  the panel stays through it, its background with it, the last page's contents fading out in 0.12 s and the next
  page's fading in as it comes (at most 0.8 s, not once play is back), every frame drawn at the game's frame rate.
- The HUD's minimap from the game's interface too (2026-11-17, `gui_tree.cpp rf_gui_minimap`): in play only the touch
  screen's map view is walked (IngameMenuComposition / IngameMinimap / MinimapHang, found by their names and kept while
  they are there): its tile grid, doors, items, Samus's icon and the DNA scanner's light, past the view's edges too, over
  the game's Background sprite tinted as the game tints it (0.34, 0.57, 0.84), in the same window round Samus's marker
  as before (`minimap.cpp`), with the map's brightness. The tiles the game's own atlas draws all but invisible (the map's
  empty cells, alpha 3 of 255; the HD pack draws them as dashes) are left out of it; `gui_assets.cpp` keeps each atlas's
  own alpha for that when a pack replaces its pixels. The background and the map's dark fill round the rooms (tiles with
  no pixel brighter than 72 of 255) are drawn at half their colors, darker than the touch screen's, so the rooms stand
  out over play. `PWR_GUI_COPY=1` draws the copied bottom screen instead.
- The Aeion abilities' page over the view (2026-11-18, `compositor.cpp AbilitiesOverlay`): when Samus gains an Aeion
  ability the game shows a page on the touch screen after the top screen's "- Lightning Armor -" box and dims the top
  screen. That page is the container AbilitiesCore (`gui_tree.cpp rf_gui_abilities`, found by name and checked with
  every container above it; the pause's Samus page lists the abilities otherwise and keeps it hidden), so it is read
  from the game at once, not from the bottom screen's picture, and the panel is kept away until the touch screen no
  longer reads as a menu. Over the view, from the game's interface: the title, the four slots as the game lays them out
  on the D-pad (ScanningPulseBase up, EnergyShieldBase left, EnergyWaveBase right, PhaseDisplacementBase down, an icon
  each once found, the new one lit), each on a light plate as the counters are, and the description (LabelInfoBig) in
  the top screen's own message box (USMComposition: its corners, edges and middle stretched round two lines; its
  interface lays the top screen's 400 pixels across 320). The box's A shows while a page waits to turn; the last page
  closes on B (Back), not A, and shows the box's B icons in the A's place on the A's base (the box's own B corner, the
  A's base unturned at the left, is left out). Each shows once the label has read typed out for 0.1 s: a page turning,
  the game writes the page and its typed count apart, and the label can read typed out for a moment.
  The game slides the page in and out on the touch screen (the label up 2 pixels a frame as it comes, down as it goes,
  the cross across): the overlay is drawn from the page as it comes and stands, and fades out on it as it stood once
  the label goes down again from the highest it came (until then the text shook as the page went, its box read a
  moment after its glyphs). Told by the way it moves, not by frames it holds still: at 120 FPS the window's frames
  outnumber the game's, and the page was taken for going as it came. The description is a paged label: CLabel +0x168 its pages, +0x17C the page shown,
  +0x190 that page's length and +0x194 how much of it is typed out (an embedded sprite one character). `Label` draws that
  page only, typed out as far as the game has (until 2026-11-18 every page was laid out at once, the first in the box
  and the rest past it). A label of one page is typed out too: the pause's Samus page types each description with its
  sound, and it was drawn whole at once (the user: "it sounds like text is appearing ... but when you look text is just
  there"); the labels the game shows at once count all their characters typed. +0x190 is not relied on: it reads
  another number for a moment now and then. `rf_gui_named` finds objects by name shown or not, on either screen.
- Map pins on the map with the D-pad (2026-11-17, `compositor.cpp PauseInput`): the pins placed on the map are sprites
  named `MarkerX<column>Y<row>` (sheet item Marker_A) in the map's view. On the map pins tool Up goes to those a finger
  can take (in the view, above the bar; left to right), Left and Right choose one (lit by a square), Down goes back to
  the bar. Y (the left face button) removes it as a finger does: on the pin 0.15 s, to the bar in 0.25 s (the game's
  DeleteComposition, 42-278 x 215-242, shows while a placed pin is held; dropped there, the game takes it off), lifted
  0.1 s later. LT held moves it as a bar pin is moved. The bar ends with the tool's Delete all button
  (ButtonSelectMarkersBase/Icon, the corner at the right), which A taps: the game asks "Remove all pins from current
  area?" itself. `PWR_TEST_TOUCH=<s>:<x>:<y>,...` (input.c) puts a test finger on the touch screen, going in a straight
  line between its points, `<s>:-` lifting it (a background window's posted clicks do not reach the touch screen).
  Then (the user: "they use the circle stick or dpad to go to different markers ... Then they use A to select the
  marker"): the stick chooses as the D-pad does (past 0x60 of 0x9C, repeating after 0.4 s every 0.15 s; not while the
  D-pad is pressed, which comes as the circle pad's too under the right stick option), and is kept from the game there
  (the map's view no longer moves with it on this tool). The map's pins are chosen by where they lie (the nearest the way
  pressed, along it plus twice aside; Down past the lowest: the bar). A puts a finger on the pin chosen, the stick (or
  the D-pad) moves it at 160 pixels a second, A again lifts it there; B takes it back to where it was taken from and
  lifts it there 0.1 s later (a bar pin goes back to the bar, a map pin to its place). A drag ends, lifted, once the
  pause screen has been gone 0.5 s. The bar's choice is kept while its pins are hidden (a pin held, one dropped) and
  over a moment's other reading. `PWR_TEST_PAD` takes `sleft`, `sright`, `sup` and `sdown` for the left stick.
  Then (the user: "allow the circle stick to move the pin around the whole map of the area ... Make this smooth like
  it would be on the regular pause screen"): the finger stays in the map's view (MinimapHang's rectangle, which the
  tree walk keeps: `rf_gui_map_view`; 6 pixels in; a bar pin rises into it from the bar), and the stick pushed past
  its edge goes to the game as the circle pad (that axis only; `take` bit 4 tells input.c to keep the stick as given):
  the game moves its map with the circle pad while a finger is down, as on the map page, so the map scrolls under the
  pin at the game's own pace. (The game does not scroll it for a finger held at the edge.) A pin can no longer be
  dragged onto the bar to remove it: X does, and B puts one back.
- The world map (2026-11-17): its pixels read as the map pins page, and the pins' D-pad took the game's own from it
  (choosing an area did nothing). `gui_tree.cpp` keeps the opacity of WorldMapComposition (0x26965E43; there on the
  map page too, at opacity 0) as it walks the tree (`rf_gui_world_map`); over half, `PauseFromTree` gives the world map
  a page of its own (3), where `PauseInput` takes nothing: the D-pad and the stick choose an area, A shows its map, as
  the game does. `P::world_map` gives it its own help.
- **Fit the pause screen to the window** (HUD tab, `fit_pause`, on by default since 2026-11-17, the user: "I want the
  full screen pause screen to become the default"): the touch screen's menus over play
  (the pause pages and what they open, an elevator's, the panel between two pages) laid out over the whole window from
  the game's interface, as tall as the window, every piece where its anchor says (`RfGuiItem.anchor`, decided by
  `gui_tree.cpp`): as the 3DS draws it in the middle (the map's view widened to the window: the tree walk's clip of
  MinimapHang reaches half the extra width past each side of the screen it reaches, `rf_gui_map_margin` from the last
  frame's, so the grid's cells and icons there are read and the map fills the screen), unless it (or the first group on its way down narrower than 40%
  of the screen) is against the screen's left or right edge (within 2 pixels), a tab that goes to the window's edge with
  what lies in it (its icons, siblings; a tab hidden this frame too, short and in a bar: the pins tool's Delete all
  corner); a wider piece with an end against an edge (backgrounds, bars, a bar's halves) is stretched between its ends,
  40% of it at each end keeping its shape where that end goes and its middle taking the rest; the map's view and what it
  holds (and the pin a finger holds) in the middle, its clip opened to the window's width. The map page's explored
  percentage and pins count (PercentComposition, 5 pixels in from the left edge) goes to the left edge by its name
  (`gui_tree.cpp LeftAnchored`, 2026-11-18: it stood in the middle's place). So does the Samus page's description bar,
  its slanted start against the Back tab (DescriptionOrnament02) and its text (LabelInfoBig), and its line
  (ButtonOrnament, from the middle to the right edge) is stretched from the left edge's place (`compositor.cpp
  LeftEnded`): it stood apart from the Back tab by half the window's extra width. A line from an edge into the
  middle (a sprite at most 12 pixels tall, four times as wide: the titles' header lines, HeaderUp) is stretched too,
  whatever its width, so it still meets its tab. A piece whose anchor changes (a column the game slides in from past the
  edge) moves to its new place over 0.1 s, kept by its name and which of the pieces so named it is (the headers' two
  HeaderUp lines shared one place by name alone, and the right one was drawn across the title). A screen drawn as the touch
  screen's copy stays 4:3 in the middle. The mouse touches the piece under it (`rf_panel_touch`, by its anchor); touch
  mode's cursor goes by the piece it is on. Decided while the panel shows and kept while it fades out; taken at once
  when the panel was hidden, eased in 0.15 s otherwise. (A first try stretched the 4:3 screen to the window: "looks
  weird", the user said.)
- The pause map's buttons on it (2026-11-17, `compositor.cpp PauseExtras`; the user, of the help text beside the pause
  screen and the file select: "we no longer need but I do want them to be re-worked"): the game's own D-pad icons
  (D-LEFT, D-RIGHT, embedded sprites) 2 pixels outside the toolbar's first and last bases, and outside the pins' bar
  (10 pixels before its first pin; past its last pin by 48, where the count "x10" ends), in the bars on the pause
  screen fitted to a wider window, else above them, 2 pixels over their tops (there the corners' buttons are beside
  the bars' ends; the pins' right one short of the remove button's box), and, a pin on the map chosen, the box the
  game's popups show "✔ Ⓐ" in (ButtonUpWindow, `texturehud` 3,181 61x25) 1 pixel above the Delete all corner, holding
  the file select's bin (Icon_Erase, `texturehudopaque` 110,378) and the 3DS Y's icon (drawn as the player's pad names
  that button: X on Xbox, Square on PlayStation). They are pieces added to the interface's (with the anchors of those
  they sit by), so they fade, slide and fit as those do. recomp-force shows no help column beside its menus any more
  (`overlay.cpp DrawControlHints`): only touch navigation's (T) is named, always (the "Menu help text" option is gone
  from its settings: the user, "you can remove the menu help text from the launcher menu").
  (GuiQuads lit a chosen button's base by its name, and with a pin chosen, which has none, lit every unnamed piece: the
  icons came out blue. It needs a base now.)
- The pause's Controls page names play's buttons (2026-11-17, `compositor.cpp ControlsIcons`; the user: "the controls
  on the pause menu should reflect the controls weve mapped to the game"). Its icons (ControlsComposition, tagged by
  the tree walk: `RfGuiItem.group`) are the game's face and shoulder icons, which in menus show the menus' layout (A
  chooses), so Jump (3DS B) read B where play has it on the pad's A. Each shows play's binding instead
  (`input_pad_bound(c, 0)`): the face icon that shows that button now (`glyphs.cpp rf_glyph_play_face`), the L or R
  icon for a shoulder, the game's D-pad icons for a direction, else its name in digital_medium ("LT"); Select Aeion
  reads "RS" with the Aeion abilities on the right stick. In play, the face and shoulder icons a text embeds (the Samus
  page's "Press @[Y] rapidly to fire") are tagged by their sheet item (`sprite`) and shown the same way; the title's
  "Press @[A_ALT] to Start" is a menu's and stays. The keyboard's icons show the keys bound in play already.
- Save states (`state.c`, `state.h`): the menu's Quick save and Quick load, F5 and F8. The guest's memory (the
  reservation's committed pages, without the game's code) and every part that keeps state, in sections, zlib-compressed
  on a worker thread into `<user>/states/native-quick.state` (~13 MiB); a state of other game files or game mods is
  refused. Saving stops the game's threads where their registers are their whole state (`kernel.c k_freeze`: at a
  scheduling point, or blocked in a wait or sleep; never inside a nested call) and lets the GX worker finish. Loading
  reads the file first, then every guest thread leaves what it was doing (`k_abandon_all`) and parks in `thread_body`;
  memory, objects, threads, services, GSP, PICA, DSP and open files are put back, a wait is issued again, threads the
  state lacks end and missing ones start. Render targets are made again from guest memory.
- HDR (`video.c`, `shaders/hdr.frag`, `win/hdr_win.c`): with the player's HDR on and the display in HDR mode (DXGI's
  color space; its peak and Windows' SDR white from DXGI and the display configuration), an HDR10 (or scRGB)
  swapchain. The game is drawn as before; hdr.frag expands its highlights towards the peak (default at most 1000 nits)
  and lays the interface (HUD pieces, menus, the settings: their own layer) over it at paper white. Under the
  interface's cards and dims (from a quarter of coverage) the picture is not expanded, so they darken it as in SDR
  (2026-11-03: behind the file select the title scene's highlights, expanded first, stayed brighter than the menu).
  Behind the title menus (the file select) the view darkens by 25-60% as the Title menu background setting says
  (20% before), the pause menu's by 45%.
  The expansion starts at 75% of SDR white's luminance and moves the color halfway to white by SDR white (2026-11-15,
  the user: brightness or saturation "way too high"; from 50%, lit surfaces such as the title's lime-green planet rim
  and a Chozo statue's teal metal reached the peak fully saturated). `PWR_HDR_DUMP=<s>,...` writes the HDR pass's inputs
  at those run times and `tools/dev/hdr_sim.py` works out the picture from them for any settings (views and false-color
  maps over paper white), as captures of an HDR10 window cannot be judged; `PWR_HDR_KNEE`, `PWR_HDR_DESAT` change the
  curve in the game. The settings' **Reset HDR to the defaults** puts back the display's own values.
- Hard Mode from the start (2026-11-03, the Game tab, on by default): the game offers Hard only in a beaten save's New
  Game. With it on, every New Game opens the difficulty list (Normal, Hard, Fusion) and so does a new file's Play
  (`cheats.h`: its handler branches to the New Game's), which the game otherwise starts on Normal. The list was made
  for a used slot, so `rf/patches.cpp` adapts it to an empty one with three call hooks on the file select (the
  dispatcher's `rt_add_call_hook`): the change to the list leaves from the used slot's "Start a new game?" state (the
  new-file panel's way out fades everything out for the game's start), the list's Back goes to the files rather than
  a used slot's Continue / New Game / Options, the questions say "Start a new game?" rather than "Current data will be
  erased", and Yes starts the game as a new file's Play does. The difficulty is the slot summary's +0x7C, as the
  game's own Yes handlers write it. The patched word is newer than the players' native code, which does not check it:
  `dispatch.cpp` `rt_code_patchable` turns off the two recompiled functions holding it, so the interpreter runs them
  (quietly: not listed as code the native code lacks), and no rebuild is needed. `PWR_CALL_TRACE=<hex>[,<hex>...]`
  logs each call of those ARM functions (r0-r3, lr), as used to follow the file select's states (0x4E40A0).
- The amiibo extras (galleries, Fusion Mode, the Fusion suit) and the cheats (energy, missiles, Aeion kept full):
  `cheats.h`'s patches follow the settings each VBlank; `cheats.cpp` refills as the emulator build's
  ApplyRfRefills, calling the components' setters on the game thread from a trap at the frame limiter.
- The Fusion suit switched in play (`cheats.cpp`, the emulator build's ApplyRfSuitSwap): the same ARM stub
  (`src/rf/suit_swap.h`) at the same place loads the other suit family, rebuilds Samus's model components and
  releases the first family, one command per frame on the game thread, called from the frame limiter's trap with
  its last instruction turned into a return; the fallback interpreter runs it (silently: `rt_quiet_range`), and
  the effects hanging from her bones are moved to the bones of the same names. The family it loads lands in the space
  the area's sub-areas take turns in (packs/maps/<area>/subareas), until the next area load, so the game's package
  heap is 8 MB larger (`patches.cpp` WidenPackageHeap: 28 MB, the linear memory asked for at 0x704B18 and a call hook
  on the heap set-up 0x51BB14). At 20 MB a sub-area loaded again after a switch found no block its size (TLSF takes
  one from a larger size class) and its models never came: in Area 2 an Alpha Metroid fought unseen (2026-11-18).
  The swap takes only the components of the entities behind the game object's handles +0xF0 and +0xF4 (component
  +0x08): components left from earlier loads keep the vtable and pointers to live resources. It also releases each
  component's old model on screen once the instance shows the new one (`ReleaseShown`, 0x18FA6C), whose reference the
  stub leaves counted as the destructor does; until then the old family's suit package and common.pkg stayed in the
  heap. A switch and a switch back now leave the package heap as an area load leaves it.
- Texture packs: `textures.cpp` reads the packs the launcher passes (`--texture-pack <folder>`, the Textures tab's
  enabled ones, highest priority first) in Azahar's format and matches textures as the emulator build does: by default
  the legacy hash, CityHash64 (`src/common/cityhash.cpp`) of the texture decoded exactly as Azahar's rasterizer cache
  decodes it (bottom-up rows, color formats as stored, the others as RGBA8, Azahar's ETC1); `use_new_hash` in a
  pack.json hashes the guest bytes. PNGs (libpng; without it packs are left out) load on worker threads, flipped as
  `flip_png_files` says, and `pica_vk.c` gives each replacement mipmaps down past the game's own levels by its scale.
  The workers also work out the legacy hash (from a copy of the texture; the game's texture shows meanwhile) and
  prepare each replacement's upload: its staging buffer and image (`pica_vk.c` stage_make), so the GX thread only
  records the copy and the mipmaps. `PWR_TEXPACK_SYNC=1` does both on the GX thread, as before (A/B).
- Game mods (`rf/mods.cpp`, `rf/layered_fs.cpp`): the launcher's Mods list (`<user>/mods/game`, `settings.ini`
  `[game_mods]`, read and written as QSettings does by `rf/ini.cpp`) and the Textures list. The game parses its
  RomFS image itself, so with mods the image is rebuilt as the emulator's LayeredFS does: each mod's `romfs/` replaces
  or adds files, `romfs_ext/` removes (`.stub`) or patches (`.ips`, `.bps`) them, the first mod listed winning. A
  mod's `exheader.bin` and `code.bin` replace the dump's, and its code patches apply (BPS, then IPS from the lowest
  priority up). The recompiled functions covering a word a mod changed are turned off and run on the fallback
  interpreter (`dispatch.cpp` `rt_code_changed`, from the function ranges `rf_aot_region_spans` the module exports
  since 2026-11-02, one entry per run of a function's code: an older module asks for a rebuild; `PWR_CODE_MOD_TRACE=1`
  lists the functions each changed word turns off); code a mod adds runs there too, its threads included. A Randovania
  seed is such a mod (41 changed words, 14 functions interpreted, 60 FPS); its loader's OpenProcess and
  ControlProcessMemory succeed; with one the Fusion suit setting stays off, as in the emulator build.
- The Mods and Textures tabs follow their folders (2026-11-04, `overlay_host.cpp` ModsScanner): while one of them
  shows, in the launcher or the game, a thread of its own scans the folders again about once a second, so a pack or
  mod copied in with the menu open appears with what it holds (a pack's texture count grows while it is copied), and
  in the game the restart that loads it is offered. The lists used to be read only when the menu started, when the
  game ended and after a change in the menu: after a first install a pack copied in stayed unlisted, though the game
  loaded it. A scan that began before a change in the menu is dropped, and `ini.cpp` reads or replaces a file under
  one lock (on Windows a file open in one thread cannot be replaced from another).
- Save import (2026-11-04, the launcher's Game tab, `launcher.cpp` the saves section; the emulator-based build's
  `src/rf/saves.cpp`, which went with it): Import saves... asks for a folder (the shell's folder picker; zenity or
  kdialog on Linux) and looks under it, 12 folders deep and 20000 folders at most on a worker thread, for one holding
  `profileN` folders with `.bmssv` files: a Checkpoint or JKSM backup, an emulator's `.../001bb200/data/00000001`, an
  installation's `native-save/savedata`. The game's title folder comes first, then saves in use before a launcher's
  `save-backups`, then the newest; the saves here are never offered. Once confirmed, the folder is copied beside the
  saves, the current ones are copied to `user/rf/save-backups/<date-time>/savedata`, and the copy takes their place
  (a failure leaves them as they were). Azahar's `00000001.metadata` is not needed. Open saves folder shows
  `user/native-save/recomp-force/savedata`.
- Code the module lacks (reached only through pointers computed at run time): `interp_full.c` interprets it (ARMv6K
  ARM and Thumb, VFPv2) until the module's code is reached, where the emulator build uses its JIT. Each such address
  is logged once and added to `user/rf/recomp-jit-entries-core-native.txt`, which the launcher's next build of the
  native code takes.
- Command lists are copied as the game queues them: the runtime's hook (from Woohoo! Flight School) on Samus Returns'
  GX enqueue (0x1AE170), called by the dispatcher on entry. Run late from guest memory at a higher internal resolution,
  the little set-up lists the game builds in a scratch buffer had been rewritten: the bottom screen drew into the wrong
  target or not at all, and the file select flashed black or shifted in about one frame of four.
- Shaders preloaded (`pica_vk.c`, the emulator build's shader seed): `pwr_shaders.bin` keeps every generated vertex
  shader (key and SPIR-V) and pipeline key the game has used, and at start-up they are all built again on four threads
  (with `pwr_pipelines.bin`, the driver's cache, about 15 ms), so an effect seen in an earlier session no longer waits
  for its shaders. A file from another build of the shader generators is dropped and written again;
  `--preload-shaders=off` (the launcher's "Preload shaders") leaves it alone.
  With the Display tab's **Precompile shaders** (on by default) they are all built before the game draws, as in the
  other 3DS ports, with a panel that shows how far; off, they are built while the game goes on.

**The internal resolution** (1x-10x; 9x = 2160p/4K) reaches the screen: the game renders its scene into a 240x400
target and TextureCopies it into a 256x512 texture its final composite samples. `pica_vk_texture_copy` makes that copy
from the target's image at the internal resolution (an alias), which `tex_get` uses while the texture's bytes are
still that copy's. Until 2026-11-02 the whole picture came out at 1x whatever `--resolution` said.
The bottom screen too (2026-11-02, the compositor's minimap, icons, counters and pause map; they were blurry and
texture packs looked squeezed): its DisplayTransfer copies the first 320 of 400 lines, and the scan-out copy now takes
those from the 240x320 target the game drew its bottom screen into. Its guest bytes are still made for the compositor's
page classification.

**The renderer never waits for the GPU in a normal frame** (2026-11-02): batches are submitted without waiting, six
batch sets (command buffers, rings, fence) taking turns (a frame is about 10 batches). A target's download reaches
guest memory only when something reads those bytes (a GX command over them, a texture there, a save state), when its
set comes round again, or at the VBlank tick if its batch is done. The TextureCopy above and the bloom/light-shaft
chain's 2x2 downscales of it (`pica_vk_transfer_gpu`) run between aliases on the GPU; their guest bytes are made from
the image (`alias_writeback`) only if something reads them, which nothing does in a usual frame. The scan-out
DisplayTransfer copies the target's image into the image video.c shows, skipping the CPU copy. All of it at every
internal resolution, 1x included. `PWR_VK_NO_GPUCOPY=1` goes back to the CPU copies (A/B), `PWR_VK_SYNC=1` waits for
every batch.

**OpenGL** (2026-11-08, recomp-force issue 34; Windows, and Linux untried: CMake's `RF_OPENGL`): for graphics without Vulkan
(Intel's before the 6th generation on Windows, issue 24) or without its 1.3. `--renderer=auto|vulkan|opengl` (the
Display tab's Graphics API, `settings.ini` `[native]` `renderer`, which the launcher passes on and uses for its own
window): auto takes Vulkan where its device has 1.3, else OpenGL, else Vulkan in its 1.1 mode (below; the CPU presenter
where the device has not even 1.1).
- The presenter (`video_gl.c`, `gl_load.c`): an OpenGL 3.3 core context (the newest core profile the driver has) on the
  same window, laid out and drawn as video.c's Vulkan path, with the same shaders: `present`, `rf`, `fsr_easu` and
  `fsr_rcas` keep their Vulkan-only lines under `#ifdef VULKAN` (glslc defines it; their SPIR-V is unchanged, byte for
  byte), and CMake embeds their text (`cmake/glsl2inc.cmake`, which puts FidelityFX's headers in place of the includes).
  FSR needs OpenGL 4.0, else sharp bilinear. The settings menu is Dear ImGui's OpenGL 3 backend (`overlay.cpp`
  InitOpenGL, DrawOpenGL). No HDR. The game's frames are presented without waiting for the display, as main.c paces
  them to its vblanks: a swap that waited held up the renderer's context (on NVIDIA every write-back waited for the next
  vblank: 7 FPS on the title screen instead of 27); the launcher waits (V-Sync).
- The PICA renderer (`pica_gl.c`): pica_vk.c's design on OpenGL 3.3, its public functions forwarding there. Its own
  context, sharing the presenter's, current on the GX worker (gsp.c runs no GX commands on the game's threads with
  OpenGL). `pica.vert`, `pica_vs.vert` and `pica.frag` are the Vulkan renderer's (as above; the LUTs, the vertex shader
  program and the attributes are texture buffers, storage buffers being OpenGL 4.3; the depth range is Vulkan's through
  glClipControl, else `CLIP_Z`). Draws run as they come.
  - Programs: a vertex shader (pica_vsgen.c's translation of the game's, which it also writes as GLSL 3.30,
    `pica_vsgen_glsl`: the raw vertex bytes through `RAW()`, a texture buffer from word `d.perm.w` on; or pica.vert for
    CPU-shaded vertices) with pica.frag specialized for the draw (pica_vk.c's 30 specialization constants, written as
    GLSL constants; `PWR_VK_NOSPEC=1` keeps to the generic one, which reads them from the uniforms). They are compiled
    and linked on a thread of their own with a third shared context, a fence saying when one is ready; until then a draw
    takes its translation with the generic fragment shader, else the interpreter's or pica.vert's program (made at the
    start). On NVIDIA a link takes 300-900 ms (the driver compiles there), so an effect seen for the first time shows
    the generic program for a moment. (The generator's source changed, so Vulkan players' saved translations,
    `pwr_shaders.bin`, are built again once, in the background.)
  - `pwr_gl_programs.bin` (beside `pwr_shaders.bin`): the translations and every program made, with its binary where
    the driver gives one (glGetProgramBinary: OpenGL 4.1 or ARB_get_program_binary), saved by the compile thread when
    idle (at most every 5 s) and at exit. At the start (the launcher's Preload shaders; not with `PWR_NO_PRELOAD=1`)
    every program in it is made again from its binary before it is wanted: 4 ms each on NVIDIA, 74-82 programs in
    well under a second on the second run, against 300-900 ms each the first time. Stamped with the generators' and
    shaders' sources and the driver (vendor, renderer, version): after an update of either they are made from their
    shaders again. 11 MB after a few minutes of play on NVIDIA.
  - A draw's data (its uniforms, attributes or CPU-shaded vertices, indices) goes into one buffer: mapped for good with
    OpenGL 4.4 (ARB_buffer_storage), a ring of four 16 MB parts with a fence each, else mapped per draw without the
    driver's synchronization and replaced when full (`PWR_GL_NO_PERSISTENT=1` takes that way). Textures, samplers,
    vertex arrays and framebuffers (kept per texture pair, for copies and read-backs too) are bound only when they
    change.
  - Each command list's GPU time is a timer query, for main.c's load line ("GPU drawing"). OpenGL's elapsed time
    counts the gaps where the GPU waited for the driver, so it reads higher than Vulkan's timestamps.
  - The GX copies on the GPU (the aliases: the scene's TextureCopy, the bloom chain's halvings) and the scan-out of each
    screen at the internal resolution, which the presenter shows after a fence (and the renderer's next copy waits for
    the presenter's fence after its use, all under `scan_lock`); the bottom screen is also read back at 1x for the
    compositor.
  - Write-backs without waiting: each color target drawn in a list, and each alias, is read back at 1x into a pixel
    buffer of its own with a fence after it, and lands in guest memory only when something reads its bytes. Landing is a
    fence wait and a buffer map, so the main thread does it too, in the presenter's context, where the VBlank and the
    save states ask (the GX worker idle then); a loaded state drops every read-back pending.
  On an RTX 5090 in play at 3x, the machine otherwise idle (2026-11-08): 59-60 of 60 FPS, GX commands 4.1-4.5 ms a
  frame (Vulkan's 4.1, OpenGL's 5 before the programs were specialized and the draw data put in one buffer), at 1x 57-60;
  quick save and load work; the pictures match Vulkan's. With another program keeping the GPU busy OpenGL falls behind
  where Vulkan stays at 60: 40-50 FPS with it at 60%, 18-20 at 85%. There each read-back's glReadPixels into its pixel
  buffer waits (0.2 ms a call idle, 1-2 ms shared), whatever the read format (BGRA too), the timer queries or the way
  the draw data goes up; the version before, built again for comparison under the same load, made 30 FPS where this
  one made 45-50. The first version (CPU vertex shading, waiting write-backs, CPU copies) made 23 FPS, the screens at 1x.
  Every translation of a session (62 structured, and 32 in the dispatcher form with `PWR_VSGEN_FLAT=1`), the
  specialized fragment shader and every other shader check as GLSL 3.30 core with glslangValidator. `PWR_GL_CPU_VS=1`
  shades on the CPU, `PWR_VK_NO_GPUCOPY=1` copies on the CPU (25 and 54 FPS with the version before). Not yet: a Linux
  build, older hardware.
  Comparing screenshots with Vulkan's: with HDR on (the test profile's `hdr=true`) a capture of Vulkan's HDR10 window
  looks washed out and glowing; OpenGL has no HDR, so compare with `hdr=false`.

**The Vulkan 1.1 mode** (2026-11-09, recomp-force issue 53: an Adreno 640, Vulkan 1.1, had no picture at all; the Galaxy
Note 10's GPUs, Adreno 640 and Mali-G76, are the same): where the device has Vulkan 1.1 but not 1.3's dynamic rendering
and demote to helper invocation (phones' GPUs of about 2019-2021, older PCs' drivers), the hardware renderer and the GPU
presenter run on Vulkan 1.1 (`g_vk_rp`, `vk_rp.h`). On a PC `--renderer=auto` still tries OpenGL first there, as before;
`--renderer=vulkan` takes this mode; Android has no OpenGL and takes it.
- Render passes stand in for dynamic rendering (`vk_rp.c`): cached by formats, layout and load/store ops, and framebuffers
  by pass, views and size, made the first time and destroyed with their views (`vk_rp_forget`, from the image frees).
  pica_vk.c's passes keep their attachments in GENERAL as before; the presenter's in COLOR_ATTACHMENT_OPTIMAL, its
  barriers unchanged. The depth attachment of a pass that does not use it is neither loaded nor stored where the device
  has `VK_KHR/EXT_load_store_op_none`, as with 1.3. The settings menu gets the presenter's render pass (Dear ImGui's
  `RenderPass`, API 1.1).
- Extended dynamic state (cull mode, depth test, write and compare op, stencil test and ops) is part of each pipeline,
  `PKey.ds` (`ds_pack`: in what was the key's padding, so `pwr_shaders.bin`'s keys keep their size; with 1.3 it stays
  0); the stencil reference and masks stay dynamic. About twice the pipelines (127 against 52 in the first minute).
- SPIR-V 1.3: pica.vert, pica_vs.vert, pica.frag and pica_nd.frag are built twice (`*.11.inc`: discard as OpKill, where
  1.3's SPIR-V 1.6 makes it a demote), the presenter's shaders once for both (they use nothing newer), and pica_vsgen.c's
  translations for the device's version (`vsgen_env`). `pwr_shaders.bin` is stamped with the mode (" vk11"). No HDR.
- `PWR_VK11=1` takes the mode on any device, the instance asking for Vulkan 1.1 so that the validation layer holds the
  program to it. On an RTX 5090 at 3x (2026-11-09): the same picture as 1.3's (screenshots with `hdr=false`: 0.3 of 255
  apart on average, the water's animation), the same GPU time, 60 FPS; the launcher, the settings menu, FSR, quick save
  and load; the validation layer (SDK 1.4.363) silent throughout. Not yet tried on a phone.
- #53's window error (`vkCreateSwapchainKHR`: `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR` at the first swapchain, Android 10):
  the log now lists what was asked and the surface's capabilities, and the surface is made again for one more try.
- `PWR_VK_NO_PUSH=1`: descriptor sets in place of push descriptors, as on Mali GPUs (`vk_push.c`; checked on an RTX 5090
  for #52, 2026-11-09: the same picture, the validation layer silent, the GX commands about 3 ms slower a frame).
- `PWR_NO_VULKAN=1` acts as if there were no Vulkan, `=13` as if its device had neither 1.3 nor 1.1 (the CPU presenter;
  the loader ignores `VK_DRIVER_FILES` in an elevated process); `PWR_GL_DEBUG=1` a debug context with the driver's messages in the log (it
  slows the game); `PWR_GL_PROF=1` where the renderer's time goes, every 2 s; `PWR_GL_DUMPVS=1` each translation to
  `vs_<key>.vert`; `PWR_VSGEN_TRACE=1` each program as it is made or loaded, with its time.

**Known issues:**
- 30 FPS paced by the display (2026-11-06): the game's 33 ms limit runs a little short of two 60 Hz VBlanks, so with a
  VBlank on every tick it ran at 30.3 FPS and caught up with a 50 ms frame every 50 frames (1.65 s), a stutter. While it
  keeps up, main() now gives the game a VBlank on every other tick (30 Hz; presentation, the menu and the HUD stay at
  60): 30.0 FPS, no frame over 34 ms in play. More than one late frame in half a second goes back to every tick, which
  let an overloaded game run faster (19.8 FPS against 17.7 at 30 Hz on one processor thread), and a second at 30 returns
  to 30 Hz (one 50 ms frame then). `PWR_VBLANK60=1`: every tick always.
- 120 and 144 FPS: the frame limit becomes 8 or 6 ms and main() runs VBlank at that rate, presenting through a
  mailbox swapchain; a VBlank held back while the GX worker lags is delivered as soon as it catches up. The game sends
  ~30 GX commands a frame one after the other, so a frame is their work plus the hand-offs between its threads and the
  worker (2026-11-02: a blocked guest thread is woken alone, a higher-priority one preempts at the next loop head,
  small commands run on the calling thread, sleeps are exact to the microsecond). Measured on an RTX 5090 in gameplay
  with the GPU never waited for (above): 144 holds 142.5-143 at 4x and at 9x (4K) once a room is loaded, 60 holds
  59.5 at 9x, 1x about 131 (it waited for the GPU before: about 94). A busy PC (a video playing) costs 10-15 FPS at
  144. `PWR_GX_STATS=1` prints the worker's time per command type, the hand-off latencies, token waits, where a
  list's time goes, the GPU's busy time per frame (timestamps) and its waits by cause; `PWR_EVTRACE=<s>` records
  256 Ki events (svcs, token, GX) to evtrace.txt.
- No stutter (2026-11-02, the user: "SERIOUSLY bad jitter and stutter" when firing): vertex shaders compile on two
  background threads, unoptimized (11-22 ms instead of 250-360 ms on the GX thread), draws using the interpreter shader
  until theirs and its pipeline are ready; `pwr_shaders.bin` is stamped with a hash of `pica_vsgen.c` (CMake), so a
  rebuild no longer throws it away; the log (stderr) is buffered and written with the 2 s stats (unbuffered, those
  writes cost ~19 ms on the VBlank thread every 2 s); the shader/pipeline cache saves and the infinite energy/Aeion heap
  scan run on threads of their own. The 2 s line shows `frame-max` and the frames over 10/20/50 ms; `PWR_HITCH=<ms>`
  logs each longer frame with the GX worker's and the main loop's share. Every frame over 200 ms gets a line (always
  on, at most 40 a run; main.c long_frames, 2026-11-15: freezes of 0.3-0.5 s in a player's log that the 2 s lines could
  not place): the watchdog thread samples, every 25 ms from 50 ms into a frame, the main thread's and the GX thread's
  stages and what the game's frame thread does (kernel.c k_frame_where: its svc and service, a wait for the run token
  with the thread that runs meanwhile, or a wait outside the kernel), and the line gives each one's time. At 9x/144 while firing: 144.0 FPS, longest
  frame 7.1 ms; from an empty cache no frame over 20 ms. `PWR_LOG_UNBUFFERED=1`, `PWR_VSGEN_SYNC=1`,
  `PWR_VSGEN_OPT=<0-2>` go back to the old behavior for comparison.
- 90, 120 and 144 FPS hold steady (2026-11-02): the GX worker no longer waits for the GPU in a frame. The bottom
  screen's pixels for the compositor come from a read-back of its scan-out copy (no CPU copy waiting for the target),
  twelve batch sets, and VBlank follows the display's own vblanks (DWM) when the frame rate is its refresh. At 9x
  while firing: 144.0 FPS, longest frame 7.1 ms; 120.0, 8.5 ms.
- Camera zoom without objects popping in at the edges (rf/camera_fov.cpp): the scene's render camera is given a field
  of view wide enough for the zoomed (and 16:9) view (a call hook on its set-up, 0x173A70 called by the camera's
  manager, widens the field of view it is handed), and the renderer scales the world draws back, so the picture is the
  same and the game culls for all of it. The game's camera (vtable 0x6D1FD4) keeps its own field of view, and for its
  update (0x33715C, which keeps the view inside the room's camera limits from the render camera's last field of view)
  the render camera gets the game's values back: the camera stays where it is at zoom 1 (2026-11-03, the user: when
  it moved between a large room's areas at a zoom under 1 the focus drifted; the first version widened the game
  camera's own field of view, and the limits moved it).
- The GX queue is never full for the game (gsp.c's enqueue hook waits for the worker): with two threads queueing, a
  failed enqueue let the other thread's command in first and the file select's bottom screen jittered at 144 FPS.
- Texture dumping (#64, rf/textures.cpp): the renderers offer each texture they draw with to `rf_texture_dump` when its
  bytes are new or dumping started since (`g_rf_dump_gen`); the pack workers hash it as the packs are read and write
  `tex1_<w>x<h>_<hash>_<fmt>_mip0.png` (powers of two only, as Azahar) with a `pack.json`, when no pack needs them.
  A dump read back as a pack gives each texel of all 14 formats as the game's (checked offline, 2026-11-14).
- A lost GPU explains itself (`vk_diag.c`, 2026-11-14: an RTX 5090 lost twice in play, the picture frozen while the
  game and its sound went on, not reproduced with the same save, settings, fullscreen HDR10 and Steam's Vulkan layers):
  where the driver has them (NVIDIA's), `VK_NV_device_diagnostic_checkpoints` markers on each batch, pass, copy,
  read-back and part of a frame's presentation, and `VK_EXT_device_fault`; on the first `VK_ERROR_DEVICE_LOST` the log
  lists the last markers reached (a pass with its target) and the driver's fault report. No measurable cost (144 FPS,
  GPU 1.7 ms a frame either way); `PWR_VK_NO_DIAG=1` leaves both off.
- Not here: the randomizer's remote connection (Randovania's tracker: no `soc:U`).
- Linux: the public AppImage ships it (`tools/package/appimage.sh`, when Vulkan's headers and glslc or
  glslangValidator are there). Tested on a Steam Deck OLED (RADV, 2026-11-03), at the landing site with the 4x texture
  pack, `PWR_GX_STATS=1` and `--fps=144` for the most it does:
  - The GPU's vertex work had been most of its frame (`PWR_VK_CPU_VS=1` took it off: 11 ms of GPU a frame at 2x became
    3.8). The dispatcher form of the translated shaders compiled to 20-46k instructions with all 256 VGPRs, 100 of them
    spilled: 55 FPS at 4x, 74 at 2x, and 20-38 in play at 4x. The structured form (`pica_vsgen.c`
    generate_structured: 40 VGPRs, ~2.5k instructions, no spills) gives 77-80 at 4x, 98-104 at 3x, 95-111 at 2x, and 60
    held at 4x in play; the picture is the dispatcher's (0.01-0.04% of pixels differ, by the animation's timing, one
    second after a quick load). `PWR_VSGEN_FLAT=1` keeps the dispatcher (A/B). The interpreter shader (`pica_vs.vert`,
    a new program's draws until its translation is built) is as heavy, for those moments only.
  - The game never exited: once its window closed (or Restart, or SIGTERM) `exit()`'s static destructors waited in
    glibc's `pthread_cond_destroy` for the texture packs' PNG workers, which never leave their condition variable. On
    Linux main() now ends with `_exit` after the shutdown.
  - "Match window" (`--resolution=0`, which the launcher had turned into 2x as the option refused 0) follows the top
    screen as shown, the nearest 240-line multiple: 3x on the Deck's 1280x800 (it was 4x by the window's height).
  - Hitches as new textures came in (walking into new rooms with the 4x pack): the GX thread decoded each new texture
    per texel through `pica_texel` (39 ms for a 1024x1024 ETC1 texture and its mipmaps), worked out its legacy hash for
    the pack (20 ms) and copied the replacement into a new staging buffer and image (up to 17 ms + 1-5 ms). Now
    `pica_decode_level` decodes by tiles and ETC1 blocks, shared with the worker pool (ETC1 1024x1024: ~3 ms; the same
    texels as `pica_texel`, checked on every format), and the pack's work is the workers' (texture packs, above). A
    walk through new rooms at 3x: 68 frames over 20 ms before, 2 now (60 FPS but for those).
  - The settings' Display tab on a Steam Deck (its firmware's names, `overlay_host.cpp` SteamDeck) starts with a preset:
    3x, 60 FPS and V-Sync, which held 60 there with the 4x pack (~100 FPS without a limit); it suggests the Deck's
    refresh rate at 60 Hz, as 60 FPS on the OLED's 90 Hz shows frames for one refresh or two in turn.

**From the launcher:** once the native code is built, the Game tab's "Without the emulator (experimental)" makes Play
start `recomp-force` (beside the exe) with `--layout=single --scale=3 --resolution=<the launcher's> --filter=fsr`, plus
`--fullscreen=borderless`, `--fps=60`, `--preload-shaders=off`, `--vsync=off` and `--volume=<0-100>` as set there; the
game mods and texture packs it finds itself (`--texture-pack <folder>` instead, for tests). It runs in
`user/native/` (log: `recomp-force.log`) with saves in `user/native-save/recomp-force/`, a copy of the emulator's on the first start.

- The Android app (2026-11-04, README.md Android): the program as `libmain.so` in SDL's activity. AArch64 builds take aot_runtime.h's SSE intrinsics from `src/core/arm/rf_aot/a64/` (MXCSR on FPCR: rounding, flush-to-zero; fsqrt, frinti/fcvtzs), which is part of their runtime hash; the native code is built on a PC (`build_module.py --target android-arm64`, Zig, no imports, 16 KB pages) and copied to the app's private folder before `dlopen` (`android.c`). Vulkan's functions are loaded at run time there (volk, `vk_load.c`; Vulkan 1.3's from the device, under their extensions' names where needed, as `vk13_load.c` does on Windows, where `vulkan-1.dll` may be older than 1.3), push descriptors from descriptor sets where the device has none (`vk_push.c`, the emulator's gfxstream), the swapchain is identity-transformed at the window's size (SUBOPTIMAL is expected), and the window's surface is made again after the background (`recreate_surface`). Back is F1 in play, Escape in the launcher.

## Build and run

Windows (MSYS2 UCRT64: gcc, cmake, ninja, SDL2, zstd, Vulkan headers and loader, shaderc):

```sh
cmake -S native -B build -G Ninja && cmake --build build -j 8
cd <a folder with user/rf/recomp/rf_aot.dll and user/rf/game-path.txt>   # run/ (../run.ps1 does this), test/
PATH=/c/msys64/ucrt64/bin:$PATH <repo>/build/recomp-force.exe [--dump <dump.cci>] [--mute]
```

Keyboard, mouse and gamepad (`runtime/input.c`, rebindable in the menu's Controls tab; a PC layout for the mouse since
2026-11-03): WASD = circle pad (arrows too), Space = B (jump), F = A (Aeion, confirm; Enter too), R = X (melee
counter), V = Y (shoot), Q/E = L/R, Left Shift = ZL (Morph Ball), C = ZR (the next beam), Tab = Start, Backspace =
Select (the menu), 1/2/3/4 = D-pad up/left/right/down (the Aeion abilities), T = touch navigation; in play the mouse's
left button shoots, the right one held aims at the pointer and the wheel changes beams; the pad by position in play
(bottom = B, jump; right = A), and in menus and dialogs an Xbox or PlayStation pad's bottom button chooses and its
right one goes back. F1 opens the menu, F5 quick saves, F8 quick loads, F9 switches the screen layout, F11 fullscreen.

**What a slow computer is short of** (2026-11-06), in every `recomp-force.log`, so the logs players send answer it: at boot
`video: Vulkan device ...` gives the graphics' kind (discrete, integrated), memory and driver, and `native: running at
...` the settings that decide the load (internal resolution, frame rate, V-Sync, upscaling, anisotropic filtering,
power-saving waits, the wider view) and the processor, its threads and the memory. Every 2 s, `native: load: ...` gives,
per game frame: the game's thread at work (its frame less its time waiting or asleep, kernel.c `g_k_frame_idle_ns`; the
thread that runs the frame limiter), the GX commands' time (worker and inline, gsp.c `g_gx_busy_ns`), the GPU's drawing
(the 3D batches' timestamps, now always on; not the upscaling and HUD after them), and how many processor threads the
program kept busy. Under 95% of the frame rate asked for, it names the likeliest shortage: the graphics (GPU drawing at
80% of the frame or more), one processor thread (GX commands at 80%), the game's own work (80%), or every thread busy.
Measured overloaded (one processor thread, `PWR_VK_CPU_VS=1`): 21 of 30 FPS, GX commands 45-49 ms a frame, "one processor
thread (GX commands)".

**Tiled GPUs (phones, recomp-force issue 37, 2026-11-08).** An Adreno 830 (Snapdragon 8 Elite) at 4x with the HD textures:
about 40 of 60 FPS, "short of the graphics", 21 ms of GPU a frame (an RTX 5090: 0.8 ms at 3x; the phone's GPU has very
roughly 1/25 of its throughput, so the size of the work, not one mistake, is most of it). Every pass loaded and stored
its color and depth attachments, and four in five of a frame's passes (the full-screen effects after the scene, on the
eye targets) have the scene's depth buffer set without testing or writing it: a tiled GPU read and wrote that whole
depth/stencil image for nothing each time (about 15 MB a pass at 4x). Now such a pass leaves it alone (pica_vk.c
begin_rendering: VK_ATTACHMENT_LOAD_OP_NONE and STORE_OP_NONE, where the device has VK_KHR/EXT_load_store_op_none; the
log's `video: depth left alone by passes that don't use it: ...` says which; `PWR_VK_DEPTH_LOADSTORE=1` as before). The
2 s `native: vk draws=...` line splits the passes and the GPU's time: `passes=N (M without depth) gpu-ms=T (passes with
depth D, without F)`, T less D and F being the copies, read-backs and uploads between them (on the RTX 5090 at 4x about
40% of T). Both eyes are drawn every frame (29 draws each in play, the second shown only with stereoscopic 3D, below; the
model an original 3DS; reporting a 2DS changes nothing: the game never asks), and the eyes' copies feed each other's
effects, so leaving one out would take the game's own code. Image layouts stay GENERAL (Adreno may keep such images
uncompressed): not measured, as no phone was at hand.

**Stereoscopic 3D (#17, 2026-11-19).** Samus Returns does its 3D itself: it reads the 3D slider from the shared page
every frame (a float at 0x1FF81080; "3D on" while it is above 0 and the byte at 0x1FF81084 is 0: 0x19FFCC; the value:
0x21B630) into its stereo camera (0x2172C4), draws both eyes (interleaved draw by draw: targets 1F08CA00 and 1F0EA600 in
the test state), and gives the top screen a right-eye framebuffer (FrameBufferInfo +8; the format's bit 5, 0x321 here,
the LCD's 3D mode). gsp.c keeps that framebuffer (`ScreenSource.right`) and writes the slider every VBlank: the menu's
3D depth while video.c shows both eyes (`video_stereo`), else 0 as before, so a save state cannot keep another value.
The presenter draws each eye's screens into an image of its own (`target`, `target_r`), the interface once into
`ui_layer` at the same size, and hdr.frag each eye with the interface over it into its half of the swapchain image (its
mode 0 for SDR; an sRGB swapchain is told, as it encodes what is written). Everything is laid out for one eye's window:
at half width the whole window, squeezed into its half (3D TVs, Acer SpatialLabs); at full width half the window, whose
shape the game's wider view then takes through `rf_compose` (VR players, a double-wide window). The mouse is taken in
either half (`stereo_window_x`). The log says `video: stereoscopic 3D: side by side at ... width, each eye WxH` and the
depth and eyes once they have held for a second. Measured on the test state in a 1280x720 window at half width: at 0
the two eyes are the same picture; at 100% the right eye's picture is 20-27 px right of the left's (of a 640-px
half), the scene behind the screen, the HUD at 0 px; at full width (2560x720) and 50%, 19-27 px of a 1280-px eye. With
3D off the picture is unchanged (diffed against the previous build at the same moment: only what moves differs). The
Vulkan presenter only: with OpenGL the log says so and the slider stays at 0. The camera zoom and the wider view
(camera_fov.cpp) scale the picture in clip space, and the parallax with it; not compensated.

**The Bloom setting and the GPU's bloom chain (2026-11-19).** `bloom_scale` lowers the glow pass's constant for draws
that sample a scaled DisplayTransfer's output (`bloom_out`). Only the CPU's path (`pica_vk_display_transfer`) noted
those; a chain done on the GPU (`pica_vk_transfer_gpu`) without ever taking that path was not, and its glow stayed at
full strength whatever the setting. In the test state the left eye's chain was noted and the right eye's was not: with
Bloom at 0 the right eye came out 1.49x brighter on average (1.000 with `PWR_VK_NO_GPUCOPY=1`, and with only that
chain's transfers on the CPU). Both paths note them now (`bloom_out_note`, the 16 most recent, as the game's buffers
can move between areas; pica_gl.c the same). OpenGL's picture is unchanged (the same mean brightness before and after).

**The lighting setup per material, not with Qualcomm's Adreno driver (#37, #58, 2026-11-17).** 2.0.9 built each material's lighting setup
into its fragment shader (pica_int.h `pica_sc_light`: specialization constants 30-37), which took the scene's GPU time
on a Ryzen's integrated Radeon at 4x from 23.1 to 17.9 ms. On Adreno 830s (driver 512.800.64 and .72) the shader
compiler crashed building it: a `pica_vk: pipeline creation failed`, then SIGSEGV in `libllvm-qgl.so` inside
`vkCreateGraphicsPipelines` at the title's first lit draw (and at the start, preloading such pipelines from
`pwr_shaders.bin`); `PWR_VK_DBG=nolight` (the constants zeroed) and `simplefs` ran. Now:
- pica.frag's light loop is 2.0.8's again (2.0.9 had moved its body into a function taking the LUT array, with unroll
  hints on it and on the loop over the LUTs), its reads of the setup through `L_*()`. Specialized, the driver still
  unrolls it: 19.1 ms there with the setup built in, 25.1 without.
- With Qualcomm's own driver (`VK_DRIVER_ID_QUALCOMM_PROPRIETARY`, or vendor 0x5143 without Vulkan 1.2's driver ID)
  lighting reads the registers, as in 2.0.8: the key's `SC_LNUM` gets bit 31
  (pica.frag `L_SPEC`), so lit pipelines no longer multiply per material either, and saved keys with a setup built in are
  not preloaded. The log says `pica_vk: lighting read from the registers, ...`; `PWR_VK_LIGHT_SPEC=1` builds it in there
  (to try the rewritten loop on a phone), `=0` leaves it out elsewhere. Mesa's Turnip on the same GPUs (a GPU driver the
  player installed, below) has its own compiler and builds it in.

**A GPU driver the player installs (Android, #58, #66, 2026-11-18).** On an Adreno GPU the launcher's Game tab has a GPU
driver: an Adreno driver package as Azahar, Eden and other emulators take them (a `.zip` with `meta.json`, whose
`libraryName` is the driver's library, and the libraries; Mesa's Turnip and the like). Its Install button opens the
system's file picker; `RfActivity`/`GpuDrivers.java` unpack the package into the app's private `files/gpu_drivers/<name>/`
(Android loads code only from there) and tell the launcher (`rf_gpu_driver_installed`). `settings.ini [native]
gpu_driver` keeps the folder's name, and Play gives the game `--gpu-driver=<name>`. The game loads it with libadrenotools
(`externals/libadrenotools`, `vk_load.c`) in place of the phone's driver: the Android build takes every Vulkan function
through volk (`externals/volk`, forced into every source; `-DRF_VOLK=ON` builds a PC's that way, which ran the game on
the RTX 5090), so they come from whichever library was loaded. libadrenotools' loader is its own library
(`librf_adrenotools.so`), opened only then, as liblinkernsbypass inside it patches the system's linker as it loads; its
hooks (`libhook_impl.so`, `libmain_hook.so`) are opened by name from the app's native library folder, so the APK is
packaged with its libraries unpacked (`useLegacyPackaging`). With that driver the window's surface comes from its own
`vkCreateAndroidSurfaceKHR` (SDL's Vulkan library is the system's). The launcher always takes the system's driver, so a
driver that fails cannot keep the player from changing it. A driver that cannot be loaded, or cannot open the graphics
(`video_init`: the window and Vulkan opened again), leaves the game on the system's, and
`user/rf/gpu-driver-failed.txt` has the launcher say why; a game that ended while opening the graphics with one (the
safe levels' marker naming `recomp-force.log`) has the launcher go back to the system's, without a safe level for it.
`pwr_pipelines.bin` is used only when its header has this GPU's vendor, device and cache UUID (a switch of drivers on the
same GPU: the driver's own check of it is not relied on). Not tried on a phone yet: no Adreno device here.

**Macs: the window's drawable outside the queue (2026-11-18).** On an M3 Max at 6x, 120 FPS and V-Sync, 2.1.0 made 30-60
FPS in play (46 on average over 50 s after a quick load; the app through `--direct`, 61-77), at times 120 after half a
minute or more: what had looked like a cold start. `sample` showed why: MoltenVK takes the window's next CAMetalDrawable
only when a submission first uses the swapchain image, inside `vkQueueSubmit`, and sleeps there until the compositor
gives one back. The presenter's submission did that holding the queue (`queue_lock`) and the scan-out lock, so the GX
thread waited behind the display (a quarter of its time, in `video_queue_submit` and `pica_vk_scanout_invalidate`), the
main thread 42% of its own in `[CAMetalLayer nextDrawable]`. The log's presenting waits never showed it: the acquire
returns at once. Now, on a Mac:
- `video_frame` takes the drawable right after the acquire, outside both locks, by asking for the image's Metal texture
  (`VK_EXT_metal_objects`, `vkExportMetalObjectsEXT`; video.c `export_metal`); its wait is the log's "next image".
  `PWR_MVK_LATE_DRAWABLE=1` leaves it to MoltenVK (A/B).
- MoltenVK encodes submissions and presents into Metal on its own queue (`MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0`,
  set unless the environment has it), not on the thread that submits: the GX thread's flush went from 0.9 to 0.15 ms a
  frame (5.6 in 2.1.0, its lock waits included). MoltenVK 1.4.2's `vkQueueWaitIdle` waits for that queue first, so
  `sets_idle` and `scanouts_drop` (a quick load, a rescale) still find the GPU idle.
- The game's threads (its guest threads, the GX worker and the texture decoders it waits for, the timers, the DSP
  clock) are user-interactive (kernel.c `k_game_thread`), as the main thread is; at the default QoS another program's
  work took their time: with 14 busy threads of another process, 95 FPS (77-116, frames of 33-42 ms), now 119 (116-120,
  none over 22 ms).
- The log's `video: MoltenVK asynchronous queue submissions; the window's drawable taken after the acquire
  (VK_EXT_metal_objects)` says which are on.

Measured on the same quick state, 50 s after its load: 119.8 FPS (118-120) with both, 120 with either alone; the app from
a fresh unzip through `--direct`, 119.4 to 119.5 in three runs against 60.5, 76.6 and 67.6 for 2.1.0; quick save and
quick load (the pad's combos), no MoltenVK errors, `vs-failed=0`. With `--fps=144 --vsync=off`: about 140 at 6x and 9x
(GPU 3.4 and 5.8 ms a frame). Tried and left: passes that neither test nor write depth (four in five) loading and storing
the scene's depth (MoltenVK makes `LOAD_OP_NONE`/`STORE_OP_NONE` Metal's load and store, and has no
`VK_EXT_dynamic_rendering_unused_attachments` to leave it out): discarding it, as a timing test only, changed nothing
(5.9 ms of GPU a frame at 9x either way).

**Macs: effects seen for the first time (2026-11-18).** After those fixes the user still saw dips (100-117 of 120 FPS,
frames of 40-130 ms) in their first session of the new build: its `pwr_shaders.bin` was an older generator's, so ~680
pipelines and ~170 vertex shaders were made again in play, 100 or more in each interval with a dip. A draw whose
pipeline is still compiling uses its generic one, and Apple's GPUs ran that about 17 times as long as a specialized
pipeline: with every draw on it (`PWR_VK_NOSPEC=1`) 69 ms of GPU a frame at 7x on an M3 Max, against about 4. Metal
compiles what it has not cached in 30 ms or more, a fifth of them 200-480 ms; with Metal's cache warm the same run had no
stalls, even without the saved pipelines. Measured from empty caches (a copy of the app under another bundle identifier
gets an empty Metal cache, and no `pwr_*.bin`), through start-up and a quick load at 7x: 1.97 s of frame time over the
8.3 ms budget, frames over 50 ms in the teens. Now, on a Mac:
- The generic pipeline does less (pica.frag `GENERIC_SELECTS`, CMake's `RF_FRAG_DEFS`): the combiner's selections as
  selects, no array indexed at run time, the light loop's LUT mask worked out once, stages that pass Previous through
  left out. 52.8 ms where it was 69 (its six combiner stages had been 54 of them, one stage 7.6, lighting about 15).
  Paused pictures at 6x, old and new, specialized and generic: 0.0005-0.001 of 255 apart on average, as two runs of the
  same build. Built without the define (every other platform) its SPIR-V is the same, byte for byte, and the OpenGL
  text checks as GLSL 3.30 both ways: untried elsewhere, and Adreno's compiler has crashed on light-loop changes (#37).
- More pipeline compile threads (pica_vk.c `pipe_threads`): the performance cores less two, 3 to 8 (`PWR_VK_PIPE_THREADS`
  sets it; the log's `pica_vk: N pipeline compile threads`). From empty caches, with the new shader: 1.59 s over budget
  with three, 1.23 with six, 1.14 with eight (three runs each); start-up's first interval 60 FPS, 76, 84.
Together 1.19 s where it was 1.97, frames over 50 ms 8 where 17-19. Tried and left: Metal's concurrent compilation
(`MVK_CONFIG_SHOULD_MAXIMIZE_CONCURRENT_COMPILATION`, no change), a `switch` for the sources (Metal flattens it: no
better), the texture pack's mipmaps (no cost). The rest is the generic pipeline itself: it chooses at run time what a
specialized one has built in, about 13 times the work; a cheaper stand-in would take another design.

**Crashes and memory on Windows (#70, 2026-11-18).** An i3-1215U (Intel UHD, 3.7 GB of RAM) slowed down after a while,
then crashed with `exception c0000005 at ucrtbase.dll+0x511eb`, and the log could say nothing more: which thread, what it
touched, how it got there (the offset names nothing without that Windows' own ucrtbase; here it lands in `ldexp`). The
crash report (main.c `log_flush_on_crash`) now says which thread (the main thread or the GX thread, by the stages'
thread IDs, or a game's thread `kN`), the address an access violation read or wrote, and on x64 the calls that led there
(unwound from the crash's context with `RtlLookupFunctionEntry`/`RtlVirtualUnwind`), each as module+offset with the
module's nearest exported name: a `memcpy` into address 0x10 on the main thread logged `#0 ucrtbase.dll+0xee4b3
(memmove+0x1e3)`, `#1 recomp-force.exe+0x216218`, ... Every 2 s, `native: memory: this program N MB committed, M MB in
RAM; the computer ... of its commit limit` (as Linux and Android have theirs). Measured here in play at 2x: about 1.8 GB
committed and 0.9 GB in RAM on the Ryzen's integrated Radeon (`PWR_VK_DEVICE=1`; 2.2 GB on the RTX 5090), steady; at 1x
only about 70 MB less. The renderer's own Vulkan memory was 531 MB in 161 allocations, about 500 MB of it the twelve
batch sets' rings (43 MB a set at 2x: vertices 4, indices 4, uniforms 4, light tables 2, uploads 8, downloads ~12,
attributes 8, programs 2 MB), host-visible and so system RAM on integrated graphics. Measured over the title, two saves
in play (walking, the pause map) at 2x, the most a batch used / the largest single allocation: indices 342 / 54 KB,
uniforms 896 / 2.3 KB, light tables 294 / 24.5 KB, attributes 1.4 MB / 432 KB, programs 297 / 16.9 KB, uploads 8.1 /
5.3 MB (full while loading), downloads 750 / 375 KB, vertices unused (GPU vertex shaders). A full ring only ends the
batch sooner, but a draw that does not fit an empty one is dropped. Now indices 1 MB (a draw's most: 768 KB), uniforms
2, light tables 1, attributes 4 and programs 1 MB, each at least 2.3x its batch's most: 32 MB a set, about 130 MB less
(1732 MB committed on the integrated Radeon, from about 1815). The same runs again: the same peaks, the same three or
four full rings (uploads, while loading), no draw dropped, 30 of 30 FPS. Vertices (the CPU-shaded draws: shaders not
yet translated, Android's interpreter), downloads (a whole target's read-back must fit) and uploads are as they were.

Debugging switches (environment, as in Woohoo! Flight School; on Android `user/env.txt` in the app's folder, one
`NAME=value` a line, the log listing each): `PWR_SKIP=<first>-<last>` (drop those draws of every
frame, counted from each top-screen swap: bisects an artifact to its draws; with `PWR_SKIP_DUMP=<frame>` it prints their
state in that frame instead), `PWR_GX_COPYLOG=1` (each distinct TextureCopy once), `PWR_GXDUMP=<frame>` (VRAM after
every GX command of that game frame, `gxdump_<n>_<cmd>.bin`: decode the tiled surfaces to see where an artifact appears), `PWR_TRACE=1` (kernel calls and IPC),
`PWR_HANG_AT=<s>` (every thread and what it waits on), `PWR_RENDERER=sw` (the software rasterizer),
`PWR_DRAWDBG=<target>,<shader>,<after s>,<count>` (draw state), `PWR_PEEK=<addr>,<words>` (guest memory), `PWR_CALL_TRACE=<hex>[,<hex>...]` (each call of
those ARM functions: r0-r3, lr).
`RF_NATIVE_ENTRIES_OUT=<file>` collects code the module lacks, for `build_module.py --extra`. `PWR_TEX_TRACE=1` lists
each texture sampled into each target once, with the targets it lies in (how render-to-texture flows);
`PWR_TEXPACK_TRACE=1` lists each texture a pack replaces, each one of 128 px or more the packs are asked about (the file
name that would replace it, found or not, and the alias it was found as) and each replacement dropped because the game
rewrote its texture; `PWR_AIM_TRACE=1` logs why mouse aiming cannot place Samus, each time the reason changes. `PWR_SEQ=<presented frame>,<count>[,<every>]` writes both
screens of those frames (or of every `<every>`th) as PPM files (seq_*): one-frame glitches such as the file select's
flashes show up there.

## Adapting Woohoo! Flight School's runtime

- `cpu.h` mirrors `RfAot::Ctx` field for field (`dispatch.cpp` checks every offset at compile time), so the C runtime
  reads guest registers directly. Memory is Woohoo's 4 GiB reservation; every page of `Ctx::pages` points into it.
- Guest threads run `rt_run` (the dispatcher) instead of a recompiled C function: system calls come back as
  `Exit::Svc`, time slices end at loop heads (`kSlice`, about 1 ms) and become scheduling points (`k_slice_end`).
- Samus Returns needed beyond Pilotwings: `svcQueryMemory` (a region map), timers (one host thread), thread priority,
  `CreateMemoryBlock`, `GetSystemInfo`, `GetProcessInfo` (type 20 is the linear heap's physical offset: without it the
  game hands the GPU virtual addresses), `OutputDebugString`; services `APT:A`, `ir:USER`, `nfc:u` and aliases.
- The GPU's vertex and index buffers are offsets from the attribute base in physical address space. Samus Returns sets
  that base to VRAM and keeps its buffers in FCRAM, so the sum is converted to a virtual address, not the base
  (`pica_sw.c` `vtx_va`).
- The RomFS is read in place from the dump (`fs.c`), not extracted.
- Compressed dumps (2026-11-03, recomp-force issue 22): Azahar's Z3DS (`.zcci`, `.zcxi`: a 0x20-byte header, metadata, then
  zstd's seekable format, 256 KiB frames each compressed on its own and their sizes in a seek table at the end) are read
  in place too: `dump.c` serves the loader (`main.c`), the RomFS (`fs.c`, through the one handle `g_dump`) and the game
  mods' rebuilt RomFS (`layered_fs.cpp`), decompressing the frames a read covers (whole ones straight into the game's
  buffer, partial ones through an 8 MiB cache) with zstd's decoder: the system's libzstd, or built from
  `RF_ZSTD_SOURCE` (the emulator-based build's `externals/zstd`; the Linux release). The recompiler, which reads the
  dump itself in Python, is given the image's start decompressed (`launcher.cpp` WriteImageStart: up to the ExeFS's
  end, a few MB). A 1 GiB dump is 527 MB as a `.zcci`; reading it all takes about 0.8 s of CPU.
- The TEV combiner buffer lags one stage, as the hardware (Citra's model): Samus Returns' post-processing composite
  adds the scene (stage 0) and the bloom (stage 1) through it.
- DisplayTransfer bit 5 (no swizzle conversion, tiled to tiled) for the bloom and light-shaft downscales, and with
  scaling the output size register is the size before it (halved for the image written, as Citra reads it): taken as
  the real size, the downscaled textures had twice their tile-row stride and the landing site showed bright bars.
- Depth targets that a GX copy reads are written back to guest memory after each list (D16/D24/D24S8).
- `interp.c` runs the single instruction the module hands back (patched words: the frame limit, the interface's
  time steps): data processing, B/BL, VMOV.F32. `--fps=60` writes the same patches as the main build.

## License

The files in this folder that come from Woohoo! Flight School keep its license, GPL-3.0-or-later (`LICENSE`); the
rest of `native/` is offered under the same terms. The files under `src/` and `tools/` come from the Azahar-based
Samus Returns port and stay GPL-2.0-or-later (`../license.txt`); Dear ImGui (`externals/rf-imgui`) is MIT. Third-party parts: AMD FidelityFX FSR 1 (MIT, `runtime/shaders/fsr/`), the overlay font from DejaVu
Sans Mono (Bitstream Vera license, `runtime/font_ui.h`). No game code or data is in this folder.
