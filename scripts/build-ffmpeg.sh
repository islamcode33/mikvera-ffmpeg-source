#!/bin/sh
set -eu

export PKG_CONFIG_PATH=/out/lib/pkgconfig
mkdir -p /out/licences-evidence
{
  echo "== gcc version =="
  x86_64-w64-mingw32-gcc --version 2>&1 || true
  echo "== libgcc =="
  x86_64-w64-mingw32-gcc -print-libgcc-file-name 2>&1 || true
  echo "== packages =="
  dpkg-query -W gcc-mingw-w64-x86-64 mingw-w64-x86-64-dev mingw-w64-common binutils-mingw-w64-x86-64 libc6-dev 2>&1 || true
} > /out/licences-evidence/build-tools.txt

cd /work/ffmpeg
if ! sh /scripts/configure-line.txt > /out/licences-evidence/configure.log 2>&1; then
  echo "=== ffbuild/config.log tail ==="
  tail -n 160 /work/ffmpeg/ffbuild/config.log 2>/dev/null || true
  tail -n 160 /out/licences-evidence/configure.log 2>/dev/null || true
  exit 1
fi
test -f ffbuild/config.mak || { echo "configure did not produce ffbuild/config.mak"; tail -n 160 /work/ffmpeg/ffbuild/config.log 2>/dev/null || true; exit 1; }
make -j 2 > /out/licences-evidence/make.log 2>&1

# Evidence before make install (DLLs are built but not yet installed/stripped by install step).
for dll in libavutil/avutil-*.dll libswresample/swresample-*.dll libswscale/swscale-*.dll libavcodec/avcodec-*.dll libavformat/avformat-*.dll libavfilter/avfilter-*.dll; do
  [ -f "$dll" ] || continue
  base=$(basename "$dll")
  {
    echo "== dll =="
    echo "$base"
    echo "== nm runtime symbols (pthread/gcc/mingw/crt) =="
    x86_64-w64-mingw32-nm "$dll" 2>/dev/null | grep -E 'pthread|__gcc|libgcc|mingw|crt|msvcrt|_pei_|_CRT' || true
    echo "== strings runtime markers =="
    strings "$dll" 2>/dev/null | grep -E 'libgcc|mingw|winpthread|pthread|msvcrt|GCC|_pei_|crt' | sort -u || true
  } > "/out/licences-evidence/$base.txt"
done

make install
