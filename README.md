# Recomp Force

[![release](https://img.shields.io/github/v/release/gminustwo/recomp-force?filter=v%2A&sort=semver&display_name=tag&label=release&color=orange)](https://github.com/gminustwo/recomp-force/releases/latest)
[![downloads](https://img.shields.io/github/downloads/gminustwo/recomp-force/total?label=downloads&color=brightgreen)](https://github.com/gminustwo/recomp-force/releases)
[![Discord](https://img.shields.io/discord/1565552459299160188?label=Discord&logo=discord&logoColor=white&color=5865F2)](https://discord.gg/TKyzP4zdD3)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/rengar)

> [!IMPORTANT]
> **Bug reports:**
>
> Use the **Bug report** form on [Issues](https://github.com/gminustwo/recomp-force/issues/new/choose) and attach the
> log of the play session where the problem happened. Each play session writes its own, in `user/logs/`, named by the
> date and time it started (the newest 10 are kept). [Reporting a problem](#reporting-a-problem) says where to find it
> on each platform.

> [!NOTE]
> **No game files are included.** You need your own decrypted dump of *Metroid Prime: Federation Force* for the
> Nintendo 3DS: the USA, European or Japanese release. Nothing from the game is in this repository or in the release
> downloads: the game's code is recompiled on your computer from your dump the first time you set it up.

*Metroid Prime: Federation Force* (Nintendo 3DS, 2016) as a native, single-screen game for Windows, macOS (Apple
Silicon) and Linux, including the Steam Deck. The game's ARM code is recompiled ahead of time into native code; no
emulator runs it. Downloads are on the [releases page](https://github.com/gminustwo/recomp-force/releases).

Chat and news: the project's Discord server, https://discord.gg/TKyzP4zdD3 (also **Join the recomp-force Discord** in the
launcher; bug reports go on [Issues](https://github.com/gminustwo/recomp-force/issues), feature requests on
[Discussions](https://github.com/gminustwo/recomp-force/discussions/categories/feature-requests)).
To support the project: [Buy Me a Coffee](https://buymeacoffee.com/rengar).

## Features

- **One screen.** The 3DS's two screens become one view: the touch screen's menus are rebuilt on the main screen from
  the game's own drawing, piece by piece (mission select, lobby, loadout, MODs, Blast Ball), and the HUD - health,
  score, the radar map, your AUX ammo and how much of it is left - sits at the view's edges. The HUD tab puts each piece
  in a corner or takes it off, and sizes the map
- **Widescreen and ultrawide** (16:9, 21:9, 32:9): the game draws and culls the wider view itself; the field of view
  can be widened, with the Mech's arm and cockpit keeping their size; **Fill 16:10 screens** for the Steam Deck
- **Internal resolution** from 1x (240p) to 10x (2400p; 9x is 4K), or matched to the window; AMD FSR 1 upscaling,
  anisotropic filtering, HDR on Windows
- **30, 60, 90, 120 or 144 FPS** (30 is the original), V-Sync on or off, and video presets, including one for the
  Steam Deck (60 FPS with texture packs)
- **Controls:** controllers play as a New 3DS does (the right stick aims); keyboard and mouse with mouse aim, as in a
  PC shooter; everything can be rebound (Controls tab); stick dead zones; the game's button prompts drawn for your
  device - Xbox, PlayStation, Nintendo or the keyboard - in the game's own font; a Nintendo menu layout option
- **Online play** for Local Play: Blast Ball and the campaign's co-op over the internet with a room code, through a
  private relay - no router setup, and no one sees anyone's address; players on the same network find each other as
  on a 3DS. For co-op, the host chooses a mission first: the room shows up for the others once the host is in the
  lobby
- **Texture packs:** the **Textures** tab downloads and installs AI-upscaled packs (2x and 4x) for you; packs of your
  own go in `user/mods/textures`. To make one, **Dump game textures** (off by default) saves the game's textures as it
  draws them, in `user/dump/textures`
- **Precompile shaders** (Display tab, on by default): the shaders saved from earlier sessions are built before the game
  starts drawing, so they cause no stutter in play
- **Cheats** (Cheats tab): infinite health, infinite AUX ammo, mission time held at 0
- **amiibo rewards:** the paint jobs that amiibo unlock, switched on in the menu (your saves are not changed)
- **Save states** on a controller chord (Back + RB to save, Back + LB to load), quick save and load on the keyboard
- **Bug reports from the game:** **Open the bug report form** (in the launcher and the game's menu) opens the form
  on [Issues](https://github.com/gminustwo/recomp-force/issues) and your logs folder, to drag the log in
- **Discord status** (Game tab): your Discord profile shows what you are playing (in the menus, on a mission, Blast
  Ball) and with how many players, through the Discord app on your computer
- **In-place updates:** the launcher finds a new release and installs it where the program is, keeping your saves,
  settings, texture packs and the native code

## Known issues

- macOS packages are not built by the release workflow. Build the macOS app from source with
  `tools/package/macos.sh` (see [Build](#build)).

## Play

**You need**

- A decrypted dump of *Metroid Prime: Federation Force*: the USA release (title ID `000400000016E300`), the European one
  (`0004000000175200`) or the Japanese one (`000400000016CE00`), as `.3ds`, `.cci` or `.cxi`, or compressed by Azahar
  (`.zcci`, `.zcxi`). Encrypted dumps are refused. Recomp Force never asks for keys. The USA and European releases play in
  English, French, German, Italian or Spanish: choose the language in the launcher's Game tab. The Japanese release plays
  in Japanese, the only language it has.
- A graphics card with Vulkan 1.3. On a Mac built from source: Apple Silicon (M1 or newer) and macOS 13 or newer.
- About 1 GB of free space, and an internet connection for the first build (it downloads its build tools, about
  105 MB).

**Install and start**

1. Download your system's file from the [releases page](https://github.com/gminustwo/recomp-force/releases):
   - **Windows (x64):** `recomp-force-<version>-windows-x64.zip`. Unzip it anywhere you can write to (not Program
     Files) and start `recomp-force.exe`.
   - **Linux / Steam Deck (x86_64):** `recomp-force-<version>-x86_64.AppImage`. Make it executable (`chmod +x`, or
     Properties -> Permissions in your file manager) and start it.

   macOS is not in the release downloads. Build the macOS app from source with `tools/package/macos.sh` (see
   [Build](#build)). The app is not notarized: the first time, macOS refuses to open it; choose **Open Anyway** in
   System Settings > Privacy & Security (or run `xattr -dr com.apple.quarantine recomp-force.app`).
2. On the launcher's **Game** tab, under **Game file**, choose your dump with **Browse...** (or type its path).
3. Click **Build the native code**. This recompiles the game's code from your dump, on your own computer. It takes a
   few minutes, once.
4. Click **Play**.

The launcher comes back when the game closes. In the game, **F1** or the controller's **Select / View / Back** button
opens the same menu.

**Without the launcher:** `recomp-force-direct.exe`, beside `recomp-force.exe` in the Windows zip, goes straight into
the game: use it for a desktop shortcut, Steam or a frontend. On Linux and macOS the launcher makes it once the
native code is built: `recomp-force-direct.sh` beside the AppImage, `recomp-force-direct.app` beside
`recomp-force.app`. When the game can't start yet (no game file, or the native code needs building), the launcher
opens instead.

**Updates:** when a newer release is out, the Game tab says so when the launcher starts. **Update now** downloads it
and puts it in place of this one (the same folder, AppImage or app), then starts it. Your saves, settings, texture
packs and native code are kept; an update only asks you to rebuild the native code in the rare case it needs it. On a
Mac, an app opened from the folder it was unzipped in runs from a read-only copy and can't update itself: move it
first.

**Steam Deck:** the Display tab's **Steam Deck: 60 FPS with texture packs** preset sets 3x internal resolution (the
Deck's 720p), 60 FPS and V-Sync; for even frames, set the Deck's refresh rate to 60 Hz. To play from Game Mode, add
`recomp-force-direct.sh` to Steam as a non-Steam game. In text fields (the room code, the player name), the A button
brings up the Deck's keyboard.

**Mac:** Macs have no Vulkan of their own, so the app includes MoltenVK, which runs the renderer on Metal. The first
time an effect appears, its shaders compile; they are kept for later sessions.

## Playing online

The game's Local Play is the 3DS's local wireless; Recomp Force carries it over your network, and over the internet
through room codes.

- **Host:** choose **Online** (Blast Ball's second menu, or the campaign's), then **Create**. The room code shows at
  the top of the screen and in the menu (F1, Co-op tab): give it to your friends.
- **Join:** in the menu (F1 or Select), Co-op tab, type the code in **Room code**, close the menu and refresh the game
  list (the game's button for it). The host's game shows up there.
- **Online play** (Co-op tab) chooses how: **private relay** (the default: everyone's play goes through the relay, and
  no one sees anyone's address), **direct first** (players connect straight to each other when they can, else through
  the relay; they may see each other's address), or **off** (this network only). **List the games I host for
  everyone** puts your room on a public list as well.
- On the same network no code is needed: the game's list finds the host as on a 3DS. **Join address** takes a host's
  address on another network if you'd rather not use a room.

The room service only connects players; it never sees the game.

## Controls

Keyboard and mouse (change them in the menu's Controls tab):

| | |
| --- | --- |
| Move | WASD |
| Aim | the mouse |
| Fire | left mouse button |
| Lock on | right mouse button |
| Jump | Space |
| Sidestep / jump | Left Shift |
| AUX fire | F |
| Next AUX | R or the mouse wheel |
| A (the game's "Hold A ...") | E or Enter |
| Chat messages | 1 2 3 4 |
| Pause menu | Esc |
| Map | Tab or M |
| Recomp Force's menu | F1 |
| Fullscreen | F11 |

On a controller the game plays as on a New 3DS, the right stick aiming. In menus on Xbox and PlayStation controllers,
A / Cross accepts and B / Circle goes back; the **Nintendo menu layout** option keeps the game's own.

### On Android

**Experimental:** it has been run in Android's emulator only, not on a phone yet. The app is
`recomp-force-<version>-android-arm64.apk`. It needs Android 10 or newer on a 64-bit phone or handheld with Vulkan 1.1 or
newer (1.3 is the best tested), and a **controller** (a handheld's own is fine): it has no touch controls. It can't build
the native code itself, so the PC version builds it:

1. On the PC, with your game file chosen: Game tab, **Build for Android** (a few minutes).
2. Copy your game file and the PC's `user/rf/recomp-android` folder to the device, into its Download folder for example.
3. Install the APK (allow your browser or file manager to install apps when Android asks) and start it.
4. On its Game tab, **Browse...** takes the game file and **Choose recomp-android...** the folder (open it, then **Use this
   folder**). The app copies both into its own folder. Then **Play**.

The first minutes stutter while its shaders compile; they are kept. Android's Back button opens the settings. For a new
version, install the new APK over the old one: saves, settings and the game stay. Uninstalling the app deletes them.

### On Switch (homebrew)

**Experimental, and not in the releases yet:** it has to be built from the source (see [Build](#build)). On a first-model Switch, in the hand, at 2x resolution and with the 60 FPS setting, the main menu, the
loadout screen and the two missions measured ran at 60 FPS, Blast Ball at 55 to 58 and the debriefing at 55. It needs a
Switch that already runs Atmosphère and the homebrew menu, and a game to start the menu from.

1. Unzip the `recomp-force-<version>-switch.zip` you built to the top of the SD card: it makes `switch/recomp-force/recomp-force.nro`.
2. On a PC, with your game file chosen: Game tab, **Build for Switch** (a few minutes).
3. Copy your game file to `switch/recomp-force/user` on the SD card, and the PC's `user/rf/recomp-switch` folder to
   `switch/recomp-force/user/rf`. (A `recomp-android` folder from an earlier version still works, but slower.)
4. Hold **R** while starting any game, until the homebrew menu opens, and choose Recomp Force there. Started from the
   album, the homebrew menu has too little memory for it.

The first start takes a while (it compiles its shaders). It starts at 60 FPS and 2x resolution; the
settings, opened with **-**, show only what the Switch has. **Skip the launcher** on the Game tab starts the game at once;
the launcher is then under **Open the launcher** in the game's settings, or hold **-** while it starts. The game runs the graphics chip at its safe rate for the battery (460 MHz on the first Switch models,
614 on later ones) and faster while it charges; docked, the system's own rates stay. Started from a tile
on the HOME menu, Restart and Open the launcher start it again; started from the homebrew menu, they go back there. It has no online rooms, in-app updates or bug report form: for a new version, copy the new `.nro` over the
old one. Local play with others on the same network is there, but untested.

**Texture packs** made of PNG files are too heavy for the Switch. `tools/textures/make_bc7_pack.py` (in the source) turns
one into a single compressed file the graphics chip reads as it is:

```
python tools/textures/make_bc7_pack.py "HD textures (1080p)" "your pack" --scale 2
```

It needs Python with numpy and Pillow, and gcc or clang. Copy the folder it makes to `switch/recomp-force/user/mods/textures`
on the SD card. The PC version loads such a pack too. It holds the game's art, so keep it to yourself.

## Your files

Everything goes in the user folder (**Open the user folder** on the Game tab):

- Windows: `user\` beside `recomp-force.exe` (or `%LOCALAPPDATA%\recomp-force\user` if that folder can't be written)
- Linux and Steam Deck: `~/.local/share/recomp-force/user`, or a `user/` folder beside the AppImage if you make one
- macOS: `~/Library/Application Support/recomp-force/user`, or a `user/` folder beside `recomp-force.app` if you
  make one
- Switch: `switch/recomp-force/user` on the SD card
- Android: `Android/data/io.github.gminustwo.recompforce/files/user` (over USB from a PC)

It holds your saves (`native-save/recomp-force`; up to 0.0.3 they were in `native-save` itself, which the other 3DS ports
use too when they are in the same folder: they are copied on the first start, and the old copy stays), settings, the logs, the native code and its build tools, and texture packs
(`mods/textures`). To bring saves from a 3DS or an emulator, use **Import saves...** on the Game tab and choose the
folder they are in (a Checkpoint or JKSM backup, or the emulator's folder); your current saves are kept in
`rf/save-backups`.

## Reporting a problem

**Open the bug report form**, in the launcher or in the game's menu (F1), opens the **Bug report** form on
[Issues](https://github.com/gminustwo/recomp-force/issues/new/choose) in your browser and your logs folder beside it,
so you can drag the log in. Or open the Issues page yourself and pick **Bug report**: the form asks for what helps. Please check the open issues first, and report one problem per issue.
What to have at hand:

- **The version**: at the bottom of the launcher's Game tab, e.g. "recomp-force 0.0.3". A newer version may already
  fix it: the Game tab offers updates.
- **What happened and where**: the mission (or menu, Blast Ball, the launcher) and the moment, whether it happens
  every time, and how to get there. Online, say who hosted.
- **The session log (required)**: a bug report needs the log of the play session where the problem happened. Every
  start of the game writes a new one, named by the date and time it started (the newest 10 are kept), so a later start
  never overwrites it - but if you started the game again afterwards, the newest log is from that later start: pick the
  right one by its date and time, and drag it into the issue. It's in the `logs` folder of the user folder (**Open the
  user folder** on the Game tab):
  - Windows: `user\logs` next to `recomp-force.exe` (or `%LOCALAPPDATA%\recomp-force\user\logs` if that folder can't
    be written)
  - Steam Deck / Linux: `~/.local/share/recomp-force/user/logs`, or `user/logs` beside the AppImage if you made a
    `user` folder there
  - macOS: `~/Library/Application Support/recomp-force/user/logs`, or `user/logs` beside `recomp-force.app` if you
    made a `user` folder there
  - Switch: `switch/recomp-force/user/logs` on the SD card
  - Android: `Android/data/io.github.gminustwo.recompforce/files/user/logs` (over USB from a PC)

  It lists your settings, your PC, the frame rate every 30 seconds, the screens and missions, online play, and what
  the game was doing in a freeze or a crash. Your home folder is written as `%USERPROFILE%` or `~`, so you can attach
  it as it is.
- **Your setup**: the controller (and whether Steam starts the game), your display, aspect ratio and frame rate, a
  texture pack if you use one, your CPU and graphics card.
- **A screenshot or a short video** for anything you can see.

Ideas and feature requests go on
[Discussions > Feature Requests](https://github.com/gminustwo/recomp-force/discussions/categories/feature-requests)
instead, where others can upvote them; if someone asked already, upvote theirs.

## How it works

The game's ARM code is recompiled ahead of time into a native library, built on the player's computer from their own
dump (`tools/rf/recomp/`, into `user/rf/recomp/`). Everything around it - the 3DS kernel, the system services, the
PICA200 GPU on Vulkan (or OpenGL), the DSP, local wireless - is a small runtime of its own (`native/runtime/`). Federation Force's
own features (the single screen, the HUD, the menus, online play, mouse aim) are in `native/runtime/rf/` and
`src/rf/`. More in [native/README.md](native/README.md) and [tools/rf/recomp/README.md](tools/rf/recomp/README.md).

## Build

No dump is needed to build: the program holds nothing from the game. It needs CMake, Ninja, GCC or Clang, SDL 2, the
Vulkan headers and loader, glslc, zstd, and libpng with zlib; online play also needs libdatachannel and its libraries,
which `tools/build_netdeps.sh <prefix>` builds from pinned sources (pass the prefix as `-DRF_NETDEPS=<prefix>`). The
version is `RF_NATIVE_VERSION` in `native/CMakeLists.txt`.

```sh
cmake -S native -B build -G Ninja && cmake --build build
```

The Switch version needs devkitPro's devkitA64, libnx, switch-mesa, switch-sdl2, switch-libpng and switch-zstd, and the
Vulkan SDK (its headers and `glslc`):

```sh
cmake -S native -B build-switch -G Ninja -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-switch
python tools/package/switch.py build-switch   # -> dist/recomp-force-<version>-switch.zip
```

The Android app needs the Android SDK with NDK 27.3.13750724, JDK 17 or newer, and the sources of SDL 2, zstd and libpng:

```sh
cd native/android
./gradlew assembleRelease -Prf.sdl2=<SDL 2 source> -Prf.zstd=<zstd source> -Prf.png=<libpng source>
```

It is signed with the debug key; `RF_ANDROID_KEYSTORE`, `RF_ANDROID_KEYSTORE_PASS` and `RF_ANDROID_KEY_ALIAS` sign it with
your own.

`tools/package/` makes each release package in `dist/`: `windows.py` (the Windows zip, built with MSYS2 UCRT64),
`appimage.sh` (the Linux AppImage) and `macos.sh` (the macOS app, on a Mac). The release workflow builds the Windows,
Linux and Android packages only. The launcher's updater reads the GitHub releases of `RF_UPDATE_REPO`
(`gminustwo/recomp-force`) and takes the file ending in `-windows-x64.zip`, `-x86_64.AppImage` or `-macos-arm64.zip`.
The packages hold no user folder and nothing from the game.

## Credits

Recomp Force is built on [msr2ds](https://github.com/gminustwo/msr2ds), the native PC port of *Metroid: Samus Returns*:
its recompiler, launcher and 3DS runtime, which in turn is adapted from
[Woohoo! Flight School](https://github.com/thefixinhixon/woohoo-flight-school)'s.

## Legal

Recomp Force is a fan project. It is not affiliated with, endorsed by or sponsored by Nintendo or Next Level Games.
*Metroid Prime: Federation Force* is a trademark of Nintendo. No game files, game code, assets or fonts are included -
not in this repository and not in the release downloads. You must provide your own legally obtained copy of the game.

## License

`native/` is GPL-3.0-or-later (`native/LICENSE`); `src/` and `tools/`, from the emulator-based port it grew from, stay
GPL-2.0-or-later (`license.txt`). Dear ImGui and AMD FidelityFX FSR 1 are MIT; bcdec and bc7enc (compressed
textures) are MIT or public domain. Online play uses libdatachannel and
libjuice (MPL 2.0), usrsctp (BSD), plog (MIT) and Mbed TLS (Apache 2.0). The system font stand-in is Montserrat (SIL
OFL 1.1). The macOS app also holds MoltenVK and shaderc (Apache 2.0), SDL 2 (zlib) and libpng; the packages carry each
license beside the program. The license covers Recomp Force's code only - it grants nothing for Nintendo's game,
which you must supply yourself.
