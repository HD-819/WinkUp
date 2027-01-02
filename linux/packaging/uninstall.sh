#!/usr/bin/env bash
set -euo pipefail

pkill -x winkup >/dev/null 2>&1 || true
rm -f "${HOME}/.local/bin/winkup"
rm -rf "${HOME}/.local/share/winkup/ui"
rm -f "${HOME}/.local/share/applications/winkup.desktop"
rm -f "${HOME}/.local/share/icons/hicolor/256x256/apps/winkup.png"

echo "[OK] WinkUp uninstalled (user data in ~/.local/share/winkup/userdata.sqlite was preserved)."
