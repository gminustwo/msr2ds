#!/usr/bin/env python3
"""The Switch's package: dist/msr2ds-<version>-switch.zip, unzipped to the top of an SD card.

    python tools/package/switch.py <build folder> [--devkitpro <folder>]

switch/msr-native/msr-native.nro and, beside it in doc/, the licenses. No game file or native code is in it.
"""
import argparse
import os
import re
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

LIBRARIES = """msr-native.nro also contains these libraries, as devkitPro builds them for the Switch:

libnx (ISC), https://github.com/switchbrew/libnx
Mesa 20.1: EGL, OpenGL and the nouveau driver (MIT), https://mesa3d.org, https://github.com/devkitPro/mesa
SDL 3 (zlib license), https://libsdl.org, with the Switch support of tools/switch/sdl3-switch.patch
newlib (BSD and similar), https://sourceware.org/newlib
the GCC runtime libraries (GPL-3.0 with the GCC Runtime Library Exception), https://gcc.gnu.org
"""


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("build", type=Path)
    p.add_argument("--devkitpro", type=Path, default=os.environ.get("DEVKITPRO", "/opt/devkitpro"))
    a = p.parse_args()
    text = (ROOT / "native" / "CMakeLists.txt").read_text(encoding="utf-8")
    version = re.search(r'MSR_NATIVE_VERSION\s+"([^"]+)"', text)
    if not version:
        sys.exit("no MSR_NATIVE_VERSION in native/CMakeLists.txt")
    nro = a.build / "msr-native.nro"
    if nro.read_bytes()[0x10:0x14] != b"NRO0":
        sys.exit(f"{nro} is not an .nro")
    files = {
        "msr-native.nro": nro,
        "doc/LICENSE-GPL-3.0.txt": ROOT / "native" / "LICENSE",
        "doc/LICENSE-GPL-2.0.txt": ROOT / "license.txt",
        "doc/LICENSE-Dear-ImGui.txt": ROOT / "externals" / "msr-imgui" / "LICENSE.txt",
        "doc/LICENSE-AMD-FidelityFX.txt": ROOT / "native" / "runtime" / "shaders" / "fsr" / "LICENSE-AMD-FidelityFX.txt",
    }
    licenses = Path(a.devkitpro) / "portlibs" / "switch" / "licenses"
    for name, folder in (("libpng", "switch-libpng"), ("zstd", "switch-libzstd"), ("zlib", "switch-zlib")):
        files[f"doc/LICENSE-{name}.txt"] = licenses / folder / "LICENSE"
    out = ROOT / "dist" / f"msr2ds-{version.group(1)}-switch.zip"
    out.parent.mkdir(exist_ok=True)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, path in files.items():
            z.write(path, f"switch/msr-native/{name}")
        z.writestr("switch/msr-native/doc/LIBRARIES.txt", LIBRARIES)
    print(f"{out} ({out.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
