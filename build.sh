#!/bin/sh
# Builds focus.exe with MinGW-w64 (used by CI; works on Linux/macOS too).
# Version = <VERSION file>.<build>, build = commits since VERSION last changed, starting at 1.
# Usage: ./build.sh [suffix]   e.g. ./build.sh -dev
set -e
cd "$(dirname "$0")"
MM=$(tr -d ' \r\n' < VERSION)
MAJOR=${MM%%.*}
MINOR=${MM#*.}
BASE=$(git log -1 --format=%H -- VERSION)
BUILD=$(( $(git rev-list --count "$BASE"..HEAD) + 1 ))
VER="$MAJOR.$MINOR.$BUILD"
STR="$VER${1:-}"
CC=${CC:-x86_64-w64-mingw32-gcc}
WINDRES=${WINDRES:-x86_64-w64-mingw32-windres}

"$WINDRES" -DVER_MAJOR="$MAJOR" -DVER_MINOR="$MINOR" -DVER_BUILD="$BUILD" -DVER_STRING="\\\"$STR\\\"" \
    res/focus.rc -O coff -o focus_res.o
"$CC" -std=gnu11 -Wall -Wextra -Werror -Os -s -static -municode -mwindows \
    -DFOCUS_VERSION="\"$STR\"" main.c focus_res.o -o focus.exe -lws2_32 -lshell32 -lgdi32
rm -f focus_res.o
echo "$VER" > .version
echo "built focus.exe $STR"
