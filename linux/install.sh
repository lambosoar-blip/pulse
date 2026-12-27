#!/bin/sh
# Puts Pulse in your own app menu. Nothing outside your home folder is touched. To undo: sh install.sh remove
cd "$(dirname "$0")" || exit 1
D="${XDG_DATA_HOME:-$HOME/.local/share}"; B="$HOME/.local/bin"
if [ "$1" = remove ]; then
  rm -f "$B/pulse-monitor" "$D/applications/pulse-monitor.desktop" "$D/icons/hicolor/scalable/apps/pulse-monitor.svg"; echo "Pulse was removed."; exit
fi
mkdir -p "$B" "$D/applications" "$D/icons/hicolor/scalable/apps" &&
install -m 755 pulse-monitor "$B/pulse-monitor" &&
install -m 644 icon.svg "$D/icons/hicolor/scalable/apps/pulse-monitor.svg" &&
sed "s|^Exec=.*|Exec=\"$B/pulse-monitor\"|" pulse-monitor.desktop > "$D/applications/pulse-monitor.desktop" &&
echo "Done. Look for Pulse in your app menu."
