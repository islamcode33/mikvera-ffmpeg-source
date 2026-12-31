#!/usr/bin/env python3
"""Assemble licences, BUILDINFO.json and the hosting source bundle."""
import hashlib
import json
import os
import shutil
import subprocess
import sys

OUT = "/out"
SOURCES = "/sources"
SCRIPTS = "/scripts"
BUNDLE_INPUT = "/bundle-input"
BASE_IMAGE = sys.argv[1]

FFMPEG_VERSION = "9.1"
FFMPEG_SHA256 = "1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433"

LICENCE_FILES = [
    ("licences/COPYING.LGPLv2.1.txt", "/work/ffmpeg/COPYING.LGPLv2.1"),
    ("licences/LICENSE.md", "/work/ffmpeg/LICENSE.md"),
    ("licences/GPL-3.txt", "/usr/share/common-licenses/GPL-3"),
    ("licences/GCC-Runtime-Library-Exception-3.1.txt", os.path.join(SCRIPTS, "GCC-Runtime-Library-Exception-3.1.txt")),
    ("licences/GCC-mingw-w64-copyright.txt", "/usr/share/doc/gcc-mingw-w64-x86-64/copyright"),
    ("licences/mingw-w64-runtime-notices.txt", "/usr/share/doc/mingw-w64-common/copyright"),
]


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def ensure_nonempty(path, required_text=None):
    size = os.path.getsize(path)
    if size == 0:
        raise RuntimeError("Empty licence file: " + path)
    if required_text:
        with open(path, "r", encoding="utf-8", errors="replace") as stream:
            if required_text not in stream.read():
                raise RuntimeError("Licence file missing " + required_text + ": " + path)


def copy_file(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copyfile(src, dst)


# Do not export FFmpeg install examples/share payloads.
shutil.rmtree(os.path.join(OUT, "share"), ignore_errors=True)

# Flatten installed DLLs into /out so P/Invoke finds them beside the exe assets.
dll_sources = []
for folder in (OUT, os.path.join(OUT, "bin"), os.path.join(OUT, "lib")):
    if os.path.isdir(folder):
        for name in sorted(os.listdir(folder)):
            if name.lower().endswith(".dll"):
                dll_sources.append(os.path.join(folder, name))
for path in dll_sources:
    target = os.path.join(OUT, os.path.basename(path))
    if os.path.abspath(path) != os.path.abspath(target):
        shutil.copyfile(path, target)
        os.remove(path)

dlls = []
for name in sorted(os.listdir(OUT)):
    if name.lower().endswith(".dll"):
        path = os.path.join(OUT, name)
        dlls.append({
            "name": name,
            "size": os.path.getsize(path),
            "sha256": sha256_file(path),
        })
if not dlls:
    raise RuntimeError("No DLLs were built")

# Verify imports with objdump: no libgcc/winpthreads DLLs, no unexpected imports.
built_names = {d["name"].lower() for d in dlls}
allowed_system = {"kernel32.dll", "msvcrt.dll", "user32.dll", "advapi32.dll", "bcrypt.dll", "ole32.dll", "mfplat.dll"}
forbidden = {"libgcc_s_seh-1.dll", "libgcc_s_dw2-1.dll", "libwinpthread-1.dll", "libstdc++-6.dll"}
for d in dlls:
    dump = subprocess.check_output(
        ["x86_64-w64-mingw32-objdump", "-p", os.path.join(OUT, d["name"])],
        text=True,
    )
    imports = set()
    for line in dump.splitlines():
        line = line.strip()
        if line.startswith("DLL Name:"):
            imports.add(line.split(":", 1)[1].strip().lower())
    unexpected = imports - built_names - allowed_system
    if forbidden & imports or unexpected:
        raise RuntimeError(
            "Unexpected imports in " + d["name"] + ": " + ", ".join(sorted(unexpected))
        )

# Licences.
licence_names = []
for relative, source in LICENCE_FILES:
    target = os.path.join(OUT, relative)
    copy_file(source, target)
    ensure_nonempty(target)
    licence_names.append(relative)
ensure_nonempty(os.path.join(OUT, "licences/COPYING.LGPLv2.1.txt"), "GNU LESSER GENERAL PUBLIC LICENSE")
ensure_nonempty(os.path.join(OUT, "licences/GPL-3.txt"), "GNU GENERAL PUBLIC LICENSE")
ensure_nonempty(os.path.join(OUT, "licences/GPL-3.txt"), "END OF TERMS AND CONDITIONS")
ensure_nonempty(os.path.join(OUT, "licences/GCC-Runtime-Library-Exception-3.1.txt"), "GCC RUNTIME LIBRARY EXCEPTION")

with open(os.path.join(OUT, "licences/CREDITS.md"), "w", encoding="utf-8") as stream:
    stream.write(
        "# Third-party credits\n\n"
        "This build bundles LGPL-licensed FFmpeg " + FFMPEG_VERSION + " shared libraries.\n\n"
        "FFmpeg is Copyright (c) the FFmpeg developers, licensed under the GNU Lesser General\n"
        "Public License version 2.1 or later (see COPYING.LGPLv2.1.txt and LICENSE.md).\n"
        "FFmpeg is built without --enable-gpl, --enable-nonfree and --enable-version3.\n\n"
        "The compiler runtime and mingw-w64 headers/libraries are statically linked:\n"
        "GCC GPLv3 with the GCC Runtime Library Exception 3.1 and mingw-w64 runtime notices\n"
        "(see GPL-3.txt, GCC-Runtime-Library-Exception-3.1.txt, GCC-mingw-w64-copyright.txt and\n"
        "mingw-w64-runtime-notices.txt).\n"
    )
licence_names.append("licences/CREDITS.md")

packages = {}
output = subprocess.check_output(["dpkg-query", "-W", "-f=${Package}|${Version}\n"], text=True)
for line in output.splitlines():
    if "|" in line:
        name, version = line.split("|", 1)
        packages[name] = version

with open(os.path.join(SCRIPTS, "configure-line.txt"), "r", encoding="utf-8") as stream:
    configure_lines = [line.strip() for line in stream if line.strip() and not line.startswith("#") and line.strip() != "set -eu" and line.strip() != "cd /work/ffmpeg"]
configure_line = " ".join(line.rstrip("\\").strip() for line in configure_lines)

info = {
    "baseImage": BASE_IMAGE,
    "baseDigest": BASE_IMAGE.split("@")[-1] if "@" in BASE_IMAGE else "",
    "buildTool": {
        "gccMingw": subprocess.check_output(["x86_64-w64-mingw32-gcc", "-dumpversion"], text=True).strip(),
        "nasm": subprocess.check_output(["nasm", "-v"], text=True).strip(),
        "python3": subprocess.check_output(["python3", "--version"], text=True).strip(),
    },
    "packages": packages,
    "sources": {
        "ffmpeg": {
            "version": FFMPEG_VERSION,
            "url": "https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz",
            "sha256": FFMPEG_SHA256,
        },
    },
    "configureLine": configure_line,
    "licenceFiles": licence_names,
    "dlls": dlls,
}

with open(os.path.join(OUT, "BUILDINFO.json"), "w", encoding="utf-8") as stream:
    json.dump(info, stream, indent=2, ensure_ascii=False)
    stream.write("\n")

# Hosting source bundle: exact sources, scripts, Dockerfile, patches and configure line.
bundle = os.path.join(OUT, "source-bundle")
os.makedirs(os.path.join(bundle, "src"), exist_ok=True)
os.makedirs(os.path.join(bundle, "patches"), exist_ok=True)
os.makedirs(os.path.join(bundle, "engine", "dll"), exist_ok=True)
copy_file(os.path.join(SOURCES, "ffmpeg-9.1.tar.xz"), os.path.join(bundle, "src/ffmpeg-9.1.tar.xz"))
copy_file(os.path.join(BUNDLE_INPUT, "Dockerfile"), os.path.join(bundle, "Dockerfile"))
copy_file(os.path.join(BUNDLE_INPUT, "build.ps1"), os.path.join(bundle, "build.ps1"))
for name in os.listdir(SCRIPTS):
    if name in ("build-dav1d.sh", "dav1d-cross.ini"):
        continue
    copy_file(os.path.join(SCRIPTS, name), os.path.join(bundle, "scripts", name))
# Bridge source (our code).
os.makedirs(os.path.join(bundle, "bridge"), exist_ok=True)
bridge_src = os.path.join(BUNDLE_INPUT, "bridge")
if os.path.isdir(bridge_src):
    for name in sorted(os.listdir(bridge_src)):
        copy_file(os.path.join(bridge_src, name), os.path.join(bundle, "bridge", name))
with open(os.path.join(bundle, "patches/README.txt"), "w", encoding="utf-8") as stream:
    stream.write("No patches applied to FFmpeg sources.\n")
with open(os.path.join(bundle, "configure-line.txt"), "w", encoding="utf-8") as stream:
    stream.write("sh scripts/configure-line.txt\n" + configure_line + "\n")
with open(os.path.join(bundle, "README.md"), "w", encoding="utf-8") as stream:
    stream.write(
        "# Mikvera FFmpeg DLL source bundle\n\n"
        "This folder contains the exact sources, scripts, and build definition used to\n"
        "produce the Windows x64 LGPL FFmpeg DLLs.\n\n"
        "## Prerequisites\n"
        "- Windows with Docker Desktop running (Linux containers).\n"
        "- PowerShell (Windows PowerShell 5.1 or PowerShell 7+).\n\n"
        "## Build\n"
        "From this folder:\n\n"
        "```powershell\n"
        ".\\build.ps1\n"
        "```\n\n"
        "The script verifies the source tarball SHA-256 hash, builds the Docker image\n"
        "with a 2 GB memory cap, and exports the DLLs to `engine\\dll\\` inside this\n"
        "folder. A successful run exits with code 0 and prints the DLL sizes/hashes.\n\n"
        "Use `-Attached` to stream Docker output in the current console instead of the\n"
        "default detached log mode.\n\n"
        "## Contents\n"
        "- `src/` - exact FFmpeg source tarball.\n"
        "- `Dockerfile` and `scripts/` - reproducible cross-build (Debian + mingw-w64).\n"
        "- `build.ps1` - build entry point.\n"
        "- `configure-line.txt` - FFmpeg configure invocation.\n"
        "- `patches/` - source patches (none).\n"
        "- `licences/` and `BUILDINFO.json` - licence texts and build provenance.\n"
    )
copy_file(os.path.join(OUT, "BUILDINFO.json"), os.path.join(bundle, "BUILDINFO.json"))
for relative in licence_names:
    copy_file(os.path.join(OUT, relative), os.path.join(bundle, relative))

print("Built", len(dlls), "DLLs:", ", ".join(d["name"] for d in dlls))
