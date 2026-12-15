recomp-force - Metroid: Samus Returns on PC, without an emulator
=================================================================

The game's code runs as native code that is built on your PC from your own copy of the
game. A small 3DS runtime of its own stands in for the console: no emulator is involved.
Nothing of the game comes with this program.

You need
--------
- A decrypted dump of Metroid: Samus Returns (USA): a .3ds, .cci or .cxi file, or one
  compressed by Azahar (.zcci, .zcxi), which is read as it is.
- A graphics card with Vulkan 1.3 (a Mac: Apple Silicon, M1 or newer, and macOS 13 or newer).
- About 1 GB of free space and an internet connection for the first build (it downloads
  the build tools: Zig, capstone and, on Windows and macOS, Python; about 105 MB).

First start
-----------
1. Windows: unpack the zip anywhere you can write to and start recomp-force.exe.
   Linux / Steam Deck: make the AppImage executable and start it.
   macOS: unzip it, move recomp-force.app to Applications (or anywhere) and open it. The app is
   not notarized: the first time, macOS refuses to open it; choose Open Anyway in System
   Settings, Privacy & Security (or run: xattr -dr com.apple.quarantine recomp-force.app).
2. Game tab, "Game file": choose your dump with Browse... or type its path.
3. "Build the native code". This takes a few minutes the first time, then it is done.
4. Play.

The same menu opens in the game with F1 or the controller's Select / View / Back button.
The launcher comes back when the game closes.

recomp-force-direct.exe, beside recomp-force.exe, starts the game straight away, without the
launcher: use it for a desktop shortcut, Steam or a frontend. When the game cannot start yet
(no game file, or the native code needs building), it opens the launcher. On Linux and macOS,
the launcher makes it once the native code is built: recomp-force-direct.sh beside the AppImage,
recomp-force-direct.app beside recomp-force.app.

Android
-------
The Android app (recomp-force-<version>-android-arm64.apk: Android 10 or newer, a 64-bit
phone or handheld with Vulkan 1.3, and a controller) cannot build the native code itself:
the PC version builds it for the app.
1. On the PC, with your game file chosen: Game tab, "Build for Android" (a few minutes).
2. Install the APK and start it once, so it makes its folder.
3. Connect the device to the PC over USB and open its storage. In
   Android/data/io.github.gminustwo.recompforce/files/user, put your game file, and copy the
   PC's user/rf/recomp-android folder into the user/rf folder there.
4. Start the app: the launcher finds both. Play.
The Back button opens the game's menu (Restart, Quit). Saves and settings are in the same
user folder on the device. There are no touch controls: use a controller (or a keyboard).

Updates
-------
When a new version is out, the launcher's Game tab says so when it starts. "Update now"
downloads it and replaces this program's files where they are (the same folder, the same
AppImage or the same app), then starts the new version. Your saves, settings, mods and the native code are
kept: you build the native code once, and an update only asks you to rebuild it in the rare
case the new version needs it. "What's new" opens the release's page.

Your files
----------
Everything goes in the user folder ("Open the user folder" on the Game tab):
- Windows: user\ beside recomp-force.exe
- Linux: ~/.local/share/recomp-force/user, or a user/ folder beside the AppImage if you make one
- macOS: ~/Library/Application Support/recomp-force/user, or a user/ folder beside recomp-force.app
  if you make one
It holds your saves (native-save), settings, the native code and its build tools, game mods
(mods/game) and texture packs (mods/textures). To bring saves from a 3DS or an emulator, use
"Import saves..." on the Game tab and choose the folder they are in (a Checkpoint or JKSM
backup, or the emulator's folder); your current saves are kept in rf/save-backups. Or copy
them into native-save/savedata/profile0, profile1 and profile2.

Controls
--------
Keyboard and mouse (change them in the menu's Controls tab):
  Move WASD             Jump Space             Shoot left mouse button or V
  Aim at the pointer    hold the right mouse button
  Free Aim Q            Missiles E             Morph Ball Left Shift
  Change beam C or the mouse wheel             Aeion F    Melee counter R
  Super Missiles: hold E, then C or the mouse wheel (again for Missiles)
  File select: open a file; Down goes past Options to Copy, Right to Delete
  Pause map: Left/Right choose map pins, information or settings, A opens it
  Map pins: the D-pad or stick chooses a pin (Up: those on the map); A picks it
    up, the stick moves it, A places it (B puts it back); X / Square removes a
    map pin; Delete all at the bar's end
  World map: the D-pad or the stick chooses an area, A shows its map
  Aeion abilities 1 2 3 4                      Pause menu Tab
  Touch navigation T    Settings F1            Quick save F5, quick load F8
  Fullscreen F11
The picture fills ultrawide screens (up to 32:9) in play; the menu's Display tab has the
option (Ultrawide needs Widescreen, and turns it on). Controllers are read by button
position. The button icons in the game follow the device you used last (Xbox, PlayStation,
Nintendo or the keyboard's keys).

Licenses
--------
recomp-force is free software under the GNU GPL version 3 or later (LICENSE-GPL-3.0.txt). The
parts from the emulator-based Samus Returns port are GPL 2.0 or later (LICENSE-GPL-2.0.txt).
zstd, which reads compressed game files, is BSD (LICENSE-zstd.txt). shaderc, which compiles
the game's vertex shaders for the graphics card, is Apache 2.0 (in the Windows zip:
LICENSE-shaderc.txt).
The macOS app also holds MoltenVK and shaderc (Apache 2.0), SDL 2 (zlib) and libpng (libpng
license), each with its license beside this file. The Android app holds shaderc (Apache 2.0)
too, built from the Android NDK's copy, with SDL 2, libpng and zstd.
Dear ImGui and AMD FidelityFX FSR 1 are MIT. Metroid: Samus Returns belongs to Nintendo; this
program contains none of it.
