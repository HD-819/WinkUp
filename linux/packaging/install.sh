#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_DIR="${HOME}/.local/bin"
SHARE_DIR="${HOME}/.local/share/winkup"
APP_DIR="${HOME}/.local/share/applications"
ICON_DIR="${HOME}/.local/share/icons/hicolor/256x256/apps"

mkdir -p "$BIN_DIR" "$SHARE_DIR/ui" "$APP_DIR" "$ICON_DIR"

install -m 755 "$SCRIPT_DIR/winkup" "$BIN_DIR/winkup"
cp -rf "$SCRIPT_DIR/ui/"* "$SHARE_DIR/ui/"
install -m 644 "$SCRIPT_DIR/winkup.png" "$ICON_DIR/winkup.png"

sed "s|Exec=/usr/bin/winkup|Exec=${BIN_DIR}/winkup|g" "$SCRIPT_DIR/winkup.desktop" > "$APP_DIR/winkup.desktop"
chmod 644 "$APP_DIR/winkup.desktop"

if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$APP_DIR" >/dev/null 2>&1 || true
fi

echo "[OK] WinkUp installed to ${BIN_DIR}/winkup"
echo "     Run 'winkup' (ensure ~/.local/bin is in PATH) or launch from your application menu."
echo "     Wayland tip: bind 'winkup --lookup' and 'winkup --ocr' to desktop shortcuts."
