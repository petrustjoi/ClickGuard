#!/usr/bin/env bash
# Cross-compiles ClickGuard.exe (Windows x64, fully static, no runtime needed).
# Requires: mingw-w64, python3 + Pillow (for the icon).
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build dist

python3 tools/make_icon.py

x86_64-w64-mingw32-windres -I src res/app.rc -O coff -o build/app.res.o

LIBS="-lgdiplus -ldwmapi -lcomctl32 -lshell32 -ltaskschd -lole32 -loleaut32 -luuid -ladvapi32 -luser32 -lgdi32 -lversion -lwinhttp"
CXXFLAGS="-std=c++17 -O2 -s -static -static-libgcc -static-libstdc++ -municode -mwindows -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DNTDDI_VERSION=0x0A000000 -Wall -Wno-unknown-pragmas"

x86_64-w64-mingw32-g++ $CXXFLAGS \
  src/main.cpp src/engine.cpp src/install.cpp build/app.res.o \
  -o dist/ClickGuard.exe \
  $LIBS

if [ "${1:-}" = "--all-arch" ]; then
  cp -f dist/ClickGuard.exe dist/ClickGuard-x64.exe
  i686-w64-mingw32-windres -I src res/app.rc -O coff -o build/app32.res.o
  i686-w64-mingw32-g++ $CXXFLAGS \
    src/main.cpp src/engine.cpp src/install.cpp build/app32.res.o \
    -o dist/ClickGuard-x86.exe \
    $LIBS
  ls -la dist/ClickGuard.exe dist/ClickGuard-x64.exe dist/ClickGuard-x86.exe
else
  ls -la dist/ClickGuard.exe
fi
