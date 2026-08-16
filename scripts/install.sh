#!/usr/bin/env bash
# Install siphon for the current user. No root, nothing outside $HOME.
#
#   scripts/install.sh              install binaries, host manifest, units
#   scripts/install.sh --uninstall  take all of it back out
#
# Everything lands under $HOME on purpose. A download manager is a per-user
# tool: it writes to that user's Downloads directory, holds that user's session
# cookies, and is driven by that user's browser. There is nothing here a second
# user on the machine should inherit.
set -euo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"

BIN_DIR="$HOME/.local/bin"
UNIT_DIR="$HOME/.config/systemd/user"
STATE_DIR="$HOME/.local/state/siphon"
SHARE_DIR="$HOME/.local/share/siphon"

# Chrome and its relatives each read their own directory. Installing into every
# one that exists is cheaper than asking which browser is in use.
BROWSER_DIRS=(
    "$HOME/.config/google-chrome/NativeMessagingHosts"
    "$HOME/.config/chromium/NativeMessagingHosts"
    "$HOME/.config/BraveSoftware/Brave-Browser/NativeMessagingHosts"
    "$HOME/.config/microsoft-edge/NativeMessagingHosts"
    "$HOME/.config/vivaldi/NativeMessagingHosts"
)
HOST_ID="com.siphon.host"
APP_DIR="$HOME/.local/share/applications"
ICON_DIR="$HOME/.local/share/icons/hicolor/128x128/apps"

uninstall() {
    echo "removing siphon"
    [ "${SIPHON_INSTALL_NO_SYSTEMD:-0}" = "1" ] || \
        systemctl --user disable --now siphond.socket siphond.service 2>/dev/null || true
    rm -f "$UNIT_DIR/siphond.service" "$UNIT_DIR/siphond.socket"
    [ "${SIPHON_INSTALL_NO_SYSTEMD:-0}" = "1" ] || systemctl --user daemon-reload 2>/dev/null || true
    rm -f "$BIN_DIR/siphond" "$BIN_DIR/siphon" "$BIN_DIR/siphon-host" \
          "$BIN_DIR/siphon-gui"
    rm -f "$APP_DIR/siphon.desktop" "$ICON_DIR/siphon.png"
    for dir in "${BROWSER_DIRS[@]}"; do rm -f "$dir/$HOST_ID.json"; done
    rm -rf "$SHARE_DIR"
    echo "left alone: $STATE_DIR (unfinished downloads) and ~/.config/siphon (the extension key)"
    exit 0
}

[ "${1:-}" = "--uninstall" ] && uninstall

BUILD_DIR="bin/Release"
for b in siphond siphon siphon-host; do
    [ -x "$BUILD_DIR/$b" ] || {
        echo "missing $BUILD_DIR/$b -- build first:"
        echo "    premake5 gmake && make -C build -j\$(nproc) config=release"
        exit 1
    }
done

EXT_ID="$(cat packaging/extension-id.txt)"

mkdir -p "$BIN_DIR" "$UNIT_DIR" "$STATE_DIR" "$SHARE_DIR" "$HOME/Downloads"

echo "binaries  -> $BIN_DIR"
install -m 755 "$BUILD_DIR/siphond"     "$BIN_DIR/siphond"
install -m 755 "$BUILD_DIR/siphon"      "$BIN_DIR/siphon"
install -m 755 "$BUILD_DIR/siphon-host" "$BIN_DIR/siphon-host"

# The desktop app is optional: it is the one artifact that needs Qt6, and
# premake skips it when Qt is not installed. Refusing to install anything
# because a GUI is missing would be the wrong trade on a headless machine.
if [ -x "$BUILD_DIR/siphon-gui" ]; then
    install -m 755 "$BUILD_DIR/siphon-gui" "$BIN_DIR/siphon-gui"

    mkdir -p "$APP_DIR" "$ICON_DIR"
    # The icon is drawn in code rather than shipped as a file, so it is written
    # out here -- a .desktop entry naming an icon that does not exist gets a
    # blank square in the launcher and no error anywhere.
    "$BIN_DIR/siphon-gui" --write-icon "$ICON_DIR/siphon.png" 2>/dev/null || true

    echo "desktop   -> $APP_DIR/siphon.desktop"
    cat > "$APP_DIR/siphon.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=siphon
GenericName=Download Manager
Comment=Fast, resumable downloads
Exec=$BIN_DIR/siphon-gui %u
Icon=siphon
Terminal=false
Categories=Network;FileTransfer;
MimeType=x-scheme-handler/http;x-scheme-handler/https;
StartupNotify=true
StartupWMClass=siphon-gui
DESKTOP
    chmod 644 "$APP_DIR/siphon.desktop"
    command -v update-desktop-database >/dev/null 2>&1 && \
        update-desktop-database "$APP_DIR" 2>/dev/null || true
fi

# The extension is loaded unpacked from here rather than from the source tree,
# so moving or deleting the checkout does not silently break the browser half.
echo "extension -> $SHARE_DIR/extension"
rm -rf "$SHARE_DIR/extension"
cp -r extension "$SHARE_DIR/extension"
./scripts/pack-extension.sh --stamp-only "$SHARE_DIR/extension"

# The native messaging manifest. allowed_origins cannot contain a wildcard, so
# it names the one extension id -- which is stable only because manifest.json
# pins the public key.
for dir in "${BROWSER_DIRS[@]}"; do
    parent="$(dirname "$dir")"
    [ -d "$parent" ] || continue          # that browser is not installed
    mkdir -p "$dir"
    cat > "$dir/$HOST_ID.json" <<EOF
{
  "name": "$HOST_ID",
  "description": "siphon download manager",
  "path": "$BIN_DIR/siphon-host",
  "type": "stdio",
  "allowed_origins": [
    "chrome-extension://$EXT_ID/"
  ]
}
EOF
    echo "host      -> $dir/$HOST_ID.json"
done

echo "units     -> $UNIT_DIR"
install -m 644 packaging/siphond.socket  "$UNIT_DIR/siphond.socket"
install -m 644 packaging/siphond.service "$UNIT_DIR/siphond.service"

if [ "${SIPHON_INSTALL_NO_SYSTEMD:-0}" = "1" ]; then
    # Set by tests/install-test.sh, which runs this whole script against a
    # throwaway HOME. Touching the real session's systemd from a test would
    # leave units pointing at a temporary directory.
    echo "          (skipping systemctl: SIPHON_INSTALL_NO_SYSTEMD=1)"
else
    systemctl --user daemon-reload
    # Enable the *socket*, not the service: that is what makes the daemon start
    # on demand and stay stopped the rest of the time.
    systemctl --user enable --now siphond.socket
fi

echo
echo "installed. check it:  $BIN_DIR/siphon ping"
echo
echo "Then load the extension once:"
echo "  1. open chrome://extensions"
echo "  2. turn on Developer mode"
echo "  3. Load unpacked -> $SHARE_DIR/extension"
echo
echo "Its id must be $EXT_ID; if Chrome shows a different one the key in"
echo "manifest.json did not survive, and the native host will refuse it."
