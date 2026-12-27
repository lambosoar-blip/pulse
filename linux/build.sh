#!/bin/sh
# Builds Pulse for Linux and packs it. Needs the GTK 3 development files and zig (pip install ziglang), which is
# used so the program also runs on older systems than the one it is built on.
set -e; cd "$(dirname "$0")"; V=1.1; O="$PWD/out"; rm -rf "$O"; mkdir -p "$O"
L=$(pkg-config --variable=libdir gtk+-3.0)
python3 -m ziglang c++ -target x86_64-linux-gnu.2.31 -std=c++17 -Os -s -Wall -Wno-misleading-indentation pulse.cpp -o "$O/pulse-monitor" $(pkg-config --cflags gtk+-3.0 | tr " " "\n" | grep -vxE -- "-I/usr/include(/[a-z0-9_]+-linux-gnu)?") \
  -Wl,--allow-shlib-undefined "$L/libgtk-3.so" "$L/libgdk-3.so" "$L/libpangocairo-1.0.so" "$L/libpango-1.0.so" "$L/libcairo.so" "$L/libgdk_pixbuf-2.0.so" "$L/libgio-2.0.so" "$L/libgobject-2.0.so" "$L/libglib-2.0.so" -ldl -lpthread
# Debian, Ubuntu and Mint package
P="$O/deb"; mkdir -p "$P/DEBIAN" "$P/usr/bin" "$P/usr/share/applications" "$P/usr/share/icons/hicolor/scalable/apps"
install -m 755 "$O/pulse-monitor" "$P/usr/bin/"; install -m 644 pulse-monitor.desktop "$P/usr/share/applications/"; install -m 644 icon.svg "$P/usr/share/icons/hicolor/scalable/apps/pulse-monitor.svg"
cat > "$P/DEBIAN/control" <<END
Package: pulse-monitor
Version: $V
Architecture: amd64
Maintainer: Pulse <noreply@github.com>
Depends: libc6 (>= 2.31), libgtk-3-0 | libgtk-3-0t64, libglib2.0-0 (>= 2.64) | libglib2.0-0t64
Section: utils
Priority: optional
Homepage: https://github.com/lambosoar-blip/pulse
Description: Lightweight activity monitor and health check
 Live graphs, temperatures, a list of running apps and a plain-language health check.
END
dpkg-deb --root-owner-group --build "$P" ../Pulse-Linux.deb >/dev/null
# Any other Linux
T="$O/Pulse"; mkdir "$T"; install -m 755 "$O/pulse-monitor" install.sh "$T/"; install -m 644 icon.svg pulse-monitor.desktop "$T/"
tar -C "$O" --owner=0 --group=0 --numeric-owner -czf ../Pulse-Linux.tar.gz Pulse
ls -l ../Pulse-Linux.*
