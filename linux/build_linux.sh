#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$ROOT_DIR/build_linux"
DIST_DIR="$ROOT_DIR/dist"
VERSION="1.5.0"

UNAME_M="$(uname -m)"
if [[ "$UNAME_M" == "aarch64" || "$UNAME_M" == "arm64" ]]; then
    DEB_ARCH="arm64"
    PKG_ARCH="arm64"
else
    DEB_ARCH="amd64"
    PKG_ARCH="x86_64"
fi

echo "[1/4] Configuring & building WinkUp Linux v${VERSION} (${PKG_ARCH})..."
cmake -S "$SCRIPT_DIR" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR" -j"$(nproc)"

echo "[2/4] Running unit tests..."
ctest --test-dir "$BUILD_DIR" --output-on-failure

mkdir -p "$DIST_DIR"

echo "[3/4] Packaging WinkUp_Linux_${PKG_ARCH}.deb..."
DEB_ROOT="$BUILD_DIR/deb_pkg"
rm -rf "$DEB_ROOT"
mkdir -p "$DEB_ROOT/DEBIAN" \
         "$DEB_ROOT/usr/bin" \
         "$DEB_ROOT/usr/share/winkup/ui" \
         "$DEB_ROOT/usr/share/applications" \
         "$DEB_ROOT/usr/share/icons/hicolor/256x256/apps"

install -m 755 "$BUILD_DIR/winkup" "$DEB_ROOT/usr/bin/winkup"
cp -rf "$ROOT_DIR/ui/"* "$DEB_ROOT/usr/share/winkup/ui/"
install -m 644 "$SCRIPT_DIR/packaging/winkup.desktop" "$DEB_ROOT/usr/share/applications/winkup.desktop"
install -m 644 "$ROOT_DIR/ui/winkup-icon.png" "$DEB_ROOT/usr/share/icons/hicolor/256x256/apps/winkup.png"

cat > "$DEB_ROOT/DEBIAN/control" <<EOF
Package: winkup
Version: ${VERSION}
Section: utils
Priority: optional
Architecture: ${DEB_ARCH}
Maintainer: HD-819 <https://github.com/HD-819/WinkUp>
Depends: libgtk-3-0, libwebkit2gtk-4.1-0 | libwebkit2gtk-4.0-37, libcurl4, libx11-6, libxtst6
Recommends: tesseract-ocr, tesseract-ocr-chi-sim, tesseract-ocr-eng, wl-clipboard, grim, slurp, libayatana-appindicator3-1
Description: Lightweight global text lookup, translator & offline OCR
 WinkUp is a lightweight native C++20 global word lookup, multi-source
 translator, and multi-engine screenshot OCR tool for Linux (X11 & Wayland).
EOF

dpkg-deb --build --root-owner-group "$DEB_ROOT" "$DIST_DIR/WinkUp_Linux_${PKG_ARCH}.deb"

echo "[4/4] Packaging WinkUp_Linux_${PKG_ARCH}.tar.gz..."
TAR_STAGE="$BUILD_DIR/tar_stage/WinkUp_Linux_${PKG_ARCH}"
rm -rf "$BUILD_DIR/tar_stage"
mkdir -p "$TAR_STAGE/ui"
install -m 755 "$BUILD_DIR/winkup" "$TAR_STAGE/winkup"
cp -rf "$ROOT_DIR/ui/"* "$TAR_STAGE/ui/"
install -m 644 "$SCRIPT_DIR/packaging/winkup.desktop" "$TAR_STAGE/winkup.desktop"
install -m 644 "$ROOT_DIR/ui/winkup-icon.png" "$TAR_STAGE/winkup.png"
install -m 755 "$SCRIPT_DIR/packaging/install.sh" "$TAR_STAGE/install.sh"
install -m 755 "$SCRIPT_DIR/packaging/uninstall.sh" "$TAR_STAGE/uninstall.sh"

tar -C "$BUILD_DIR/tar_stage" -czf "$DIST_DIR/WinkUp_Linux_${PKG_ARCH}.tar.gz" "WinkUp_Linux_${PKG_ARCH}"

echo "[OK] Linux packages ready:"
ls -lh "$DIST_DIR/WinkUp_Linux_${PKG_ARCH}.deb" "$DIST_DIR/WinkUp_Linux_${PKG_ARCH}.tar.gz"
