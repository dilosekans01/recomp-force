#!/usr/bin/env python3
"""The Switch's package: dist/recomp-force-<version>-switch.zip, unzipped to the top of an SD card.

    python tools/package/switch.py <build folder> [--devkitpro <folder>]

switch/recomp-force/recomp-force.nro and, beside it in doc/, the licenses. No game file or native code is in it.
"""
import argparse
import os
import re
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

LIBRARIES = """recomp-force.nro also contains these libraries, as devkitPro builds them for the Switch:

libnx (ISC), https://github.com/switchbrew/libnx
Mesa 20.1: EGL, OpenGL and the nouveau driver (MIT), https://mesa3d.org, https://github.com/devkitPro/mesa
SDL 2 (zlib license), https://libsdl.org, https://github.com/devkitPro/SDL
newlib (BSD and similar), https://sourceware.org/newlib
the GCC runtime libraries (GPL-3.0 with the GCC Runtime Library Exception), https://gcc.gnu.org
"""


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("build", type=Path)
    p.add_argument("--devkitpro", type=Path, default=os.environ.get("DEVKITPRO", "/opt/devkitpro"))
    a = p.parse_args()
    text = (ROOT / "native" / "CMakeLists.txt").read_text(encoding="utf-8")
    version = re.search(r'RF_NATIVE_VERSION\s+"([^"]+)"', text)
    if not version:
        sys.exit("no RF_NATIVE_VERSION in native/CMakeLists.txt")
    nro = a.build / "recomp-force.nro"
    if nro.read_bytes()[0x10:0x14] != b"NRO0":
        sys.exit(f"{nro} is not an .nro")
    files = {
        "recomp-force.nro": nro,
        "doc/LICENSE-GPL-3.0.txt": ROOT / "native" / "LICENSE",
        "doc/LICENSE-GPL-2.0.txt": ROOT / "license.txt",
        "doc/LICENSE-Dear-ImGui.txt": ROOT / "externals" / "rf-imgui" / "LICENSE.txt",
        "doc/LICENSE-OFL-Montserrat.txt": ROOT / "externals" / "open_source_archives" / "OFL-Montserrat.txt",   # (the system font in the .nro)
        "doc/LICENSE-AMD-FidelityFX.txt": ROOT / "native" / "runtime" / "shaders" / "fsr" / "LICENSE-AMD-FidelityFX.txt",
    }
    licenses = Path(a.devkitpro) / "portlibs" / "switch" / "licenses"
    for name, folder in (("libpng", "switch-libpng"), ("zstd", "switch-libzstd"), ("zlib", "switch-zlib")):
        files[f"doc/LICENSE-{name}.txt"] = licenses / folder / "LICENSE"
    out = ROOT / "dist" / f"recomp-force-{version.group(1)}-switch.zip"
    out.parent.mkdir(exist_ok=True)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, path in files.items():
            z.write(path, f"switch/recomp-force/{name}")
        z.writestr("switch/recomp-force/doc/LIBRARIES.txt", LIBRARIES)
    print(f"{out} ({out.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
