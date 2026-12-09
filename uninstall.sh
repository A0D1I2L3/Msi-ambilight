#!/bin/sh
# Remove the per-user installation (keeps the configuration file).
set -eu

SELF=$0
case "$SELF" in
    /*) ;;
    *) SELF=$(pwd)/$SELF ;;
esac
if command -v readlink >/dev/null 2>&1; then
    SELF=$(readlink -f "$SELF" 2>/dev/null || printf '%s\n' "$SELF")
fi
cd "$(dirname "$SELF")"

BINDIR=${BINDIR:-$HOME/.local/bin}
APPDIR=${APPDIR:-$HOME/.local/share/applications}

rm -f "$BINDIR/msi-ambilight" "$BINDIR/msi-ambilight-toggle"
rm -f "$APPDIR/msi-ambilight.desktop"

if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$APPDIR" 2>/dev/null || true
fi

echo "Removed binary, toggle and launcher."
echo "Config kept at ${XDG_CONFIG_HOME:-$HOME/.config}/msi-ambilight/config"
echo "The udev rule (if installed) is system-wide and was left in place."
