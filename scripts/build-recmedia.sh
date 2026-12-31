#!/bin/sh
set -eu

cd /work/bridge
SRCS=$(ls *.c | tr '\n' ' ')
x86_64-w64-mingw32-gcc -shared -O2 -pipe -Wall -Wextra -std=c11 \
  -I/out/include \
  -L/out/lib -L/out/bin \
  -static-libgcc \
  -o /out/bin/RecMedia.dll \
  $SRCS \
  -lavformat -lavcodec -lavfilter -lavutil -lswresample -lmfplat -lmfuuid -lole32

# Evidence for RecMedia.dll (before any strip/install step; none used here).
mkdir -p /out/licences-evidence
{
  echo "== dll =="
  echo "RecMedia.dll"
  echo "== nm runtime symbols (pthread/gcc/mingw/crt) =="
  x86_64-w64-mingw32-nm /out/bin/RecMedia.dll 2>/dev/null | grep -E 'pthread|__gcc|libgcc|mingw|crt|msvcrt|_pei_|_CRT' || true
  echo "== strings runtime markers =="
  strings /out/bin/RecMedia.dll 2>/dev/null | grep -E 'libgcc|mingw|winpthread|pthread|msvcrt|GCC|_pei_|crt' | sort -u || true
} > /out/licences-evidence/RecMedia.dll.txt

# Copy to /out root for convenience; bundle step will flatten.
cp /out/bin/RecMedia.dll /out/RecMedia.dll

# Optional test tool (not shipped, not in DLL list). Built only when sources are present.
if [ -f /work/tools/mftest.c ]; then
  mkdir -p /out/tools
  x86_64-w64-mingw32-gcc -O2 -pipe -Wall -Wextra -std=c11 \
    -I/out/include \
    -I/work/bridge \
    -L/out/lib -L/out/bin \
    -static-libgcc \
    -o /out/tools/mftest.exe \
    /work/tools/mftest.c /work/bridge/mfdecode.c \
    -lavformat -lavcodec -lavutil -lmfplat -lmfuuid -lole32 \
    || echo "WARNING: mftest.exe build failed (non-fatal)"
  echo "mftest step done"
fi
