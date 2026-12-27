# Pulse

A lightweight activity monitor and health check for Windows 10. One small file, nothing to install.

![The Activity screen, shown with sample data](images/activity.png)

*The picture shows sample data.*

## Get it

1. Download [Pulse.zip](Pulse.zip) and open it.
2. Drag Pulse out, then double-click it.
3. Windows may warn you, because the app is unsigned. Click **More info**, then **Run anyway**.

## What it does

- **Activity:** live graphs for processor, memory, disk, network and graphics, and a list of apps you can sort and close.
- **Temperatures:** processor, graphics (NVIDIA) and battery, where the PC shares them. The processor figure comes from the PC's built-in heat sensor, not the chip's cores.
- **Health check:** drive space and condition, memory, battery wear, crashes and sudden shutdowns, drivers, startup apps, antivirus and firewall.
- **Save report:** puts a text file with all of this on your desktop.

Pulse needs no administrator rights and sends nothing over the internet. It follows Windows' light or dark setting.

## Build it

The source is in [`source`](source). On Linux with mingw-w64 installed, run `sh source/build.sh`, which creates `source/Pulse.exe`.
