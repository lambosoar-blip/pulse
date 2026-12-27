#!/bin/sh
# Builds Pulse.exe on Linux with mingw-w64. Pass -DDEMO and an output name for the sample-data version.
set -e; cd "$(dirname "$0")"
x86_64-w64-mingw32-windres pulse.rc -O coff -o /tmp/pulse-res.o
x86_64-w64-mingw32-g++ -std=c++17 -Os -Wall -Wno-misleading-indentation -DUNICODE -D_UNICODE -municode -mwindows -static -s -ffunction-sections -fdata-sections -Wl,--gc-sections $1 pulse.cpp /tmp/pulse-res.o -o "${2:-Pulse.exe}" \
 -lgdiplus -lcomctl32 -lpdh -ldxgi -lwevtapi -lwbemuuid -lole32 -loleaut32 -lsetupapi -lcfgmgr32 -lpowrprof -liphlpapi -lversion -lshell32 -ladvapi32 -lgdi32 -luser32 -luuid
