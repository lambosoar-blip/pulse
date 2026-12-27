# Pulse

A lightweight activity monitor and health check for Windows 10 and Linux.

![The Activity screen, shown with sample data](images/activity.png)

*The picture shows sample data.*

## Get it on Windows 10

One small file, nothing to install.

1. Download [Pulse.zip](Pulse.zip) and open it.
2. Drag Pulse out, then double-click it.
3. Windows may warn you, because the app is unsigned. Click **More info**, then **Run anyway**.

## Get it on Linux

For 64-bit Intel and AMD PCs, on systems from 2020 or later.

- **Ubuntu, Mint, Debian:** download [Pulse-Linux.deb](Pulse-Linux.deb), double-click it and choose Install.
- **Other Linux:** download [Pulse-Linux.tar.gz](Pulse-Linux.tar.gz), unpack it, open a terminal in the Pulse folder and run `sh install.sh`. It needs GTK 3, which most desktops already have.

Then open Pulse from your app menu.

![Pulse on Linux, shown with sample data](images/linux.png)

## What it does

- **Activity:** live graphs for processor, memory, disk, network and graphics, and a list of apps you can sort and close.
- **Temperatures:** processor, graphics (NVIDIA) and battery, where the PC shares them. On Windows the processor figure comes from the PC's built-in heat sensor; on Linux it comes from the chip itself. Linux also covers AMD graphics.
- **Health check:** drive space and condition, memory, battery wear, crashes and sudden shutdowns, startup apps, plus drivers, antivirus and firewall on Windows, and background services on Linux.
- **Save report:** puts a text file with all of this on your desktop.

Pulse runs without administrator rights and sends nothing over the internet. It follows your system's light or dark setting.

## Build it

- **Windows version:** the source is in [`source`](source). On Linux with mingw-w64 installed, run `sh source/build.sh`, which creates `source/Pulse.exe`.
- **Linux version:** the source is in [`linux`](linux). With the GTK 3 development files and `pip install ziglang`, run `sh linux/build.sh`, which creates both downloads.
