# Mikvera FFmpeg source bundle

This bundle contains the exact FFmpeg source archive, build definition, bridge source, configure line, licence texts, and shipped-DLL hashes for Mikvera.

It belongs to Mikvera 1.0.0 for Windows (x64).

## FFmpeg version

- FFmpeg: 9.1
- Archive: see src/
- Archive SHA-256: see src/*.sha256
- Signature: see src/*.asc if present.

## How to rebuild

Prerequisites: Windows with Docker Desktop (Linux containers) and PowerShell.

1. Verify the FFmpeg archive hash in src/*.sha256 (and the official FFmpeg signature .asc when present).
2. From this folder run:

    .\build.ps1

3. The script verifies the source tarball SHA-256 hash, builds the Docker image, and exports DLLs to engine\dll\.
4. Compare the produced DLL SHA-256 hashes with SHIPPED-DLL-SHA256.txt and BUILDINFO.json.
5. Expected difference after a rebuild = only timestamps and checksum.

Configure line (also in configure-line.txt / BUILDINFO.json):

    ./configure --prefix=/out --target-os=mingw32 --arch=x86_64 --cross-prefix=x86_64-w64-mingw32- --pkg-config=pkg-config --enable-cross-compile --enable-shared --disable-static --disable-programs --disable-doc --disable-autodetect --disable-network --disable-avdevice --disable-everything --disable-gpl --disable-version3 --disable-nonfree --enable-w32threads --extra-cflags="-O2" --extra-ldflags="-static-libgcc" --extra-ldsoflags="-static-libgcc" --enable-protocol=file --enable-demuxer=matroska,mov --enable-parser=flac --enable-decoder='pcm_*',flac --enable-filter=asrc_abuffer,vsrc_buffer,asink_abuffer,vsink_buffer,scale,format,aformat,aresample,silencedetect,astats,ebur128,blackdetect,freezedetect

## How to use your own DLLs in the app

Mikvera loads FFmpeg/bridge DLLs from its engine folder. To use your own compatible build:

1. Build or obtain compatible replacement DLLs (same names/ABI expected by the app).
2. Open Mikvera > Menu > Settings > FFmpeg libraries (advanced), or the button in About.
3. Select the folder containing your DLLs and BUILDINFO.json/licences as needed.
4. The app uses the selected engine folder; use the built-in setting to clear it and return to the bundled engine.

You may modify the LGPL-covered libraries and reverse engineer for debugging such modifications (see the app About/licence notices).

## Licences

- FFmpeg (src/) is licensed under the GNU Lesser General Public License, version 2.1 or later. The libraries are built without --enable-gpl, --enable-version3 and --enable-nonfree. See licences/COPYING.LGPLv2.1.txt.
- FFmpeg is a trademark of Fabrice Bellard. Mikvera is not made or endorsed by the FFmpeg project.
- bridge/ and tools/ are not part of FFmpeg. Copyright (c) 2026 Islamcode. They are included so that the build can be checked and repeated.

## Contents

- src/ - exact FFmpeg source archive + hash (+ .asc signature when present)
- Dockerfile, build.ps1, scripts/ - reproducible build
- bridge/ - RecMedia bridge source
- tools/ - build tools used by Dockerfile (e.g. mftest.c) and make-source-bundle.ps1
- configure-line.txt - FFmpeg configure invocation
- BUILDINFO.json - build provenance
- licences/ - licence texts
- patches/ - source patches (none, see README.txt)
- SHIPPED-DLL-SHA256.txt - shipped DLL hashes

No dav1d is included.
