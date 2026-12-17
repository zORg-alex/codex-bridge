#!/bin/sh
# Build codex-chats. No dependencies besides a C11 compiler (zstd decoder is vendored in src/zstd).
#   Native (Linux/macOS/MinGW shell):  ./build.sh                 -> bin/codex-chats[.exe]
#   Windows from Linux:                ./build.sh windows         -> bin/codex-chats.exe (needs x86_64-w64-mingw32-gcc)
#   Override compiler:                 CC="zig cc" ./build.sh
set -e
cd "$(dirname "$0")"
mkdir -p bin
case "${1:-native}" in
  windows) CC=${CC:-x86_64-w64-mingw32-gcc}; OUT=bin/codex-chats.exe; EXTRA="-static -lshell32" ;;
  native)  CC=${CC:-cc}; case "$(uname -s 2>/dev/null)" in MINGW*|MSYS*|CYGWIN*) OUT=bin/codex-chats.exe; EXTRA="-static -lshell32";; *) OUT=bin/codex-chats; EXTRA="";; esac ;;
  *) echo "usage: ./build.sh [native|windows]"; exit 2 ;;
esac
$CC -O2 -s -std=c11 -D_GNU_SOURCE -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -DZSTD_MULTITHREAD=0 \
  -Isrc/zstd -Isrc/zstd/common src/codex_chats.c src/zstd/common/*.c src/zstd/decompress/*.c \
  -o "$OUT" $EXTRA
echo "built $OUT"
