#!/usr/bin/env bash
# Packs a Linux engine bundle as one AppImage (run by container-build.sh --bundle with
# BUNDLE_ARCHIVE=1). The bundle is the AppDir: reliberty-builder takes its bundle from the folder
# it is in, which in the mounted AppImage is the read-only AppDir. AppRun starts the window, or
# with --cli first reliberty-builder-cli.
#
#   make_appimage.sh <bundle> <x86_64|aarch64> <svg_to_ico> <out.AppImage>
#
# No appimagetool (it runs only on the target architecture): the AppImage type-2 runtime from the
# image (/opt/appimage) followed by the squashfs of the AppDir is the whole format.
set -euo pipefail

BUNDLE="$1"
ARCH="$2"
SVG_TO_ICO="$3"
OUT="$4"
SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WORK="$OUT.work"

rm -rf "$WORK" "$OUT"
mkdir -p "$WORK"
# Hard links: the AppDir is the bundle plus four files, without a second copy of ~300 MB.
cp -al "$BUNDLE" "$WORK/AppDir"
APPDIR="$WORK/AppDir"

cat > "$APPDIR/AppRun" <<'APPRUN'
#!/bin/sh
# reliberty-builder: the window; `--cli ...` runs reliberty-builder-cli instead.
HERE="$(dirname "$(readlink -f "$0")")"
if [ "${1:-}" = --cli ]; then
    shift
    exec "$HERE/reliberty-builder-cli" "$@"
fi
exec "$HERE/reliberty-builder" "$@"
APPRUN
chmod +x "$APPDIR/AppRun"

cat > "$APPDIR/reliberty-builder.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=reliberty builder
Comment=Builds reliberty from your copy of GTA IV (Xbox 360)
Exec=reliberty-builder
Icon=reliberty-builder
Categories=Game;
Terminal=false
DESKTOP
"$SVG_TO_ICO" --png 256 "$SRC/docs/logo/reliberty-icon.svg" "$APPDIR/reliberty-builder.png"
ln -s reliberty-builder.png "$APPDIR/.DirIcon"

mksquashfs "$APPDIR" "$WORK/AppDir.squashfs" -comp zstd -root-owned -noappend -quiet
cat "/opt/appimage/runtime-$ARCH" "$WORK/AppDir.squashfs" > "$OUT"
chmod +x "$OUT"
rm -rf "$WORK"
echo "make_appimage.sh: $OUT ($(( $(stat -c %s "$OUT") / 1000000 )) MB)"
