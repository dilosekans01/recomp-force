#!/bin/bash
# Builds the Linux release on a Linux system (here: WSL Ubuntu 24.04): dist/recomp-force-<version>-<arch>.AppImage, where
# <arch> is this system's (x86_64 or aarch64; build the aarch64 one on an AArch64 Linux system).
#   tools/package/appimage.sh [build folder] [SDL2 source folder] [zstd source folder]
# Needs: cmake, ninja, g++, the Vulkan headers and loader (libvulkan-dev), glslc or glslangValidator, libpng and zlib
# headers, and SDL2: the system's (libsdl2-dev), or built statically from a source folder (the second argument; the
# emulator-based build's externals/sdl2/SDL is one); zstd the same way (libzstd-dev, or the third argument: the
# emulator-based build's externals/zstd). LINUXDEPLOY: the linuxdeploy AppImage (it collects libpng and
# the others the program links; the system keeps glibc, the Vulkan loader, X11, Wayland and the sound servers).
# RF_NETDEPS: online rooms' libraries (tools/build_netdeps.sh; default ~/recomp-force-netdeps, built there when missing).
# RF_JOBS: parallel compiles (default 8). The AppImage holds the program, recomp/ (the recompiler: the launcher
# builds the native code from the player's dump with it) and the licenses. No game code or data.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
build="${1:-$HOME/recomp-force-build}"
mkdir -p "$build" && build="$(cd "$build" && pwd)"   # (absolute: linuxdeploy runs from inside it)
sdl="${2:-}"
zstd="${3:-}"
jobs="${RF_JOBS:-8}"
arch="$(uname -m)"
case "$arch" in x86_64|aarch64) ;; *) echo "no AppImage for $arch (x86_64 or aarch64)" >&2; exit 1 ;; esac
linuxdeploy="${LINUXDEPLOY:-$HOME/samus-build/build/appimage-tools/linuxdeploy-$arch.AppImage}"
version="$(sed -n 's/^set(RF_NATIVE_VERSION "\([^"]*\)").*/\1/p' "$root/native/CMakeLists.txt" | tr -d '\r')"
[ -n "$version" ] || { echo "no RF_NATIVE_VERSION in native/CMakeLists.txt" >&2; exit 1; }
[ -x "$linuxdeploy" ] || { echo "no linuxdeploy at $linuxdeploy (set LINUXDEPLOY)" >&2; exit 1; }

netdeps="${RF_NETDEPS:-$HOME/recomp-force-netdeps}"
repo="${RF_UPDATE_REPO:-gminustwo/recomp-force}"
JOBS="$jobs" bash "$root/tools/build_netdeps.sh" "$netdeps"
cmake -S "$root/native" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release ${sdl:+-DRF_SDL2_SOURCE="$sdl"} \
      ${zstd:+-DRF_ZSTD_SOURCE="$zstd"} -DRF_NETDEPS="$netdeps" -DRF_UPDATE_REPO="$repo"
ninja -C "$build" -j "$jobs" recomp-force

appdir="$build/AppDir"
rm -rf "$appdir"
mkdir -p "$appdir/usr/bin" "$appdir/usr/share/recomp-force" "$appdir/usr/share/applications" \
         "$appdir/usr/share/icons/hicolor/512x512/apps" "$appdir/usr/share/doc/recomp-force"
cp "$build/recomp-force" "$appdir/usr/bin/recomp-force"
strip -s "$appdir/usr/bin/recomp-force"
# the recompiler, where the launcher looks for it: usr/share/recomp-force/recomp/tools/rf/recomp/build_module.py
grep -v '^#' "$root/tools/rf/recomp/bundle_files.txt" | tr -d '\r' | while read -r file; do
  [ -n "$file" ] || continue
  mkdir -p "$appdir/usr/share/recomp-force/recomp/$(dirname "$file")"
  cp "$root/$file" "$appdir/usr/share/recomp-force/recomp/$file"
done
# the open-source 3DS system font and bad word list (externals/open_source_archives): sysdata/ beside the program, where
# sysdata.c looks after the player's user/sysdata/ (without them the game stops at its first screen)
mkdir -p "$appdir/usr/bin/sysdata"
cp "$root/externals/open_source_archives/shared_font.app.romfs" "$root/externals/open_source_archives/bad_word_list.app.romfs" "$appdir/usr/bin/sysdata/"
cp "$root/externals/open_source_archives/OFL-Montserrat.txt" "$appdir/usr/share/doc/recomp-force/LICENSE-OFL-Montserrat.txt"
cp "$root/tools/package/README.txt" "$appdir/usr/share/doc/recomp-force/README.txt"
cp "$root/native/LICENSE" "$appdir/usr/share/doc/recomp-force/LICENSE-GPL-3.0.txt"
cp "$root/license.txt" "$appdir/usr/share/doc/recomp-force/LICENSE-GPL-2.0.txt"
cp "$root/externals/rf-imgui/LICENSE.txt" "$appdir/usr/share/doc/recomp-force/LICENSE-Dear-ImGui.txt"
cp "$root/native/runtime/shaders/fsr/LICENSE-AMD-FidelityFX.txt" "$appdir/usr/share/doc/recomp-force/"
for f in "$netdeps"/licenses/*; do cp "$f" "$appdir/usr/share/doc/recomp-force/LICENSE-online-$(basename "$f")"; done   # online rooms' libraries
if [ -n "$zstd" ]; then cp "$zstd/LICENSE" "$appdir/usr/share/doc/recomp-force/LICENSE-zstd.txt"   # zstd, BSD
elif [ -f /usr/share/doc/libzstd1/copyright ]; then cp /usr/share/doc/libzstd1/copyright "$appdir/usr/share/doc/recomp-force/LICENSE-zstd.txt"; fi
cp "$root/tools/package/recomp-force.png" "$appdir/usr/share/icons/hicolor/512x512/apps/recomp-force.png"
cat > "$appdir/usr/share/applications/recomp-force.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Metroid Prime: Federation Force
Comment=recomp-force $version: the game's code built from your own dump, without an emulator
Exec=recomp-force
Icon=recomp-force
Categories=Game;
Terminal=false
EOF

mkdir -p "$root/dist"
export APPIMAGE_EXTRACT_AND_RUN=1 OUTPUT="$root/dist/recomp-force-$version-$arch.AppImage"
rm -f "$OUTPUT"
(cd "$build" && "$linuxdeploy" --appdir "$appdir" --executable "$appdir/usr/bin/recomp-force" \
  --desktop-file "$appdir/usr/share/applications/recomp-force.desktop" \
  --icon-file "$appdir/usr/share/icons/hicolor/512x512/apps/recomp-force.png" \
  --exclude-library "libvulkan.so*" --output appimage)   # the system's Vulkan loader finds its own drivers
ls -la "$OUTPUT"
