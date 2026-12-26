Recomp Force - Metroid Prime: Federation Force on PC, without an emulator
=========================================================================

The game's code runs as native code that is built on your PC from your own copy of the
game. A small 3DS runtime of its own stands in for the console: no emulator is involved.
Nothing of the game comes with this program.

You need
--------
- A decrypted dump of Metroid Prime: Federation Force, the USA release (title ID
  000400000016E300), the European one (0004000000175200) or the Japanese one
  (000400000016CE00): a .3ds, .cci or .cxi file, or one compressed by Azahar (.zcci, .zcxi),
  which is read as it is. Encrypted dumps are refused.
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

Playing online
--------------
Blast Ball's Local Play also works over the internet: its Online button opens it. (The
campaign's Online opens its co-op the same way: the host chooses a mission first, and the room
shows up for the others once the host is in the lobby.) The host chooses Create and gives the room code shown at the top of
the screen to friends; they type it in the menu (F1 or Select), Co-op tab, Room code, then
refresh the game list. Play goes through a private relay, so no one sees anyone's address.
Players on the same network find each other as on a 3DS.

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
It holds your saves (native-save/recomp-force), settings, the logs, the native code and its build tools, and
texture packs (mods/textures). To bring saves from a 3DS or an emulator, use "Import saves..."
on the Game tab and choose the folder they are in (a Checkpoint or JKSM backup, or the
emulator's folder); your current saves are kept in rf/save-backups.

Controls
--------
Keyboard and mouse (change them in the menu's Controls tab):
  Move WASD             Jump Space             Fire left mouse button
  Aim the mouse         Lock on right mouse button
  Sidestep / jump Left Shift                   AUX fire F
  Next AUX R or the mouse wheel                A (the game's "Hold A") E or Enter
  Chat messages 1 2 3 4                        Pause menu Esc
  Map Tab or M          Settings F1            Fullscreen F11
Controllers play as a New 3DS does: the right stick aims. The button icons in the game follow
the device you used last (Xbox, PlayStation, Nintendo or the keyboard's keys). Back + RB held
saves a state, Back + LB held loads it.

Licenses
--------
Recomp Force is free software under the GNU GPL version 3 or later (LICENSE-GPL-3.0.txt). The
parts from the emulator-based port it grew from are GPL 2.0 or later (LICENSE-GPL-2.0.txt).
zstd, which reads compressed game files, is BSD (LICENSE-zstd.txt). shaderc, which compiles
the game's vertex shaders for the graphics card, is Apache 2.0 (in the Windows zip:
LICENSE-shaderc.txt). Online play uses libdatachannel, libjuice (MPL 2.0), usrsctp (BSD),
plog (MIT) and Mbed TLS (Apache 2.0): the LICENSE-online-*.txt files. The system font
stand-in is Montserrat (SIL OFL 1.1, LICENSE-OFL-Montserrat.txt).
The macOS app also holds MoltenVK and shaderc (Apache 2.0), SDL 2 (zlib) and libpng (libpng
license), each with its license beside this file.
Dear ImGui and AMD FidelityFX FSR 1 are MIT. Metroid Prime: Federation Force belongs to
Nintendo; this program contains none of it and is not affiliated with Nintendo.
