#!/usr/bin/env bash
# Build the NMS DSX proxy (XINPUT9_1_0.dll) and its helper with MinGW-w64.
set -e
cd "$(dirname "$0")"

find_tool() {
  local name="$1"
  if command -v "$name" >/dev/null 2>&1; then command -v "$name"; return; fi
  find /c/Users/"$USER"/AppData/Local/Microsoft/WinGet/Packages \
       -maxdepth 6 -name "$name" 2>/dev/null | head -1
}

CXX=$(find_tool x86_64-w64-mingw32-g++.exe)
CC=$(find_tool x86_64-w64-mingw32-gcc.exe)
if [ -z "$CXX" ] || [ -z "$CC" ]; then
  echo "MinGW-w64 not found" >&2
  exit 1
fi

mkdir -p build
"$CXX" -O2 -shared -static -std=c++17 -o build/XINPUT9_1_0.dll main.cpp xinput9_1_0.def -lsetupapi -lhid
"$CC" -O2 -static -mwindows -o build/nms-dsx-helper.exe dsxhelper.c -lws2_32
echo "built $(pwd)/build/XINPUT9_1_0.dll and $(pwd)/build/nms-dsx-helper.exe"
