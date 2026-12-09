#!/bin/sh
# Build and install msi-ambilight for the current user.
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

need() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "error: '$1' is required but was not found" >&2
        exit 1
    }
}

need cc
need make

if command -v pkg-config >/dev/null 2>&1; then
    pkg-config --exists wayland-client || {
        echo "error: wayland-client development files not found" >&2
        exit 1
    }
fi

make
make install

# hidraw permission rule -----------------------------------------------------
RULE=/etc/udev/rules.d/60-msi-ambilight.rules
if [ -e "$RULE" ] || grep -qs 'idProduct}=="1601"' /usr/lib/udev/rules.d /etc/udev/rules.d 2>/dev/null; then
    echo "hidraw permission rule already present."
elif [ "$(id -u)" -eq 0 ]; then
    install -m 644 data/60-msi-ambilight.rules "$RULE"
    udevadm control --reload
    udevadm trigger --subsystem-match=hidraw
    echo "Installed $RULE"
elif sudo -n true 2>/dev/null; then
    sudo install -m 644 data/60-msi-ambilight.rules "$RULE"
    sudo udevadm control --reload
    sudo udevadm trigger --subsystem-match=hidraw
    echo "Installed $RULE"
else
    cat <<EOF

One manual step is needed so the keyboard is usable without root:

  sudo install -m 644 data/60-msi-ambilight.rules $RULE
  sudo udevadm control --reload
  sudo udevadm trigger --subsystem-match=hidraw

EOF
fi

cat <<EOF

Done.
  Toggle:   msi-ambilight-toggle
  Config:   ~/.config/msi-ambilight/config
  Ident:    msi-ambilight --test
  Off:      msi-ambilight --off
EOF
