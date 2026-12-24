#!/bin/bash
set -euo pipefail

DEST=/usr/local/bin/clean-menubar
PLIST_DEST=/Library/LaunchDaemons/com.lowtechguys.clean-menubar.plist
LABEL=com.lowtechguys.clean-menubar
SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$SRC_DIR/clean-menubar.c"
PLIST_SRC="$SRC_DIR/com.lowtechguys.clean-menubar.plist"

if [ ! -f "$SRC" ]; then
    SRC="$(mktemp /tmp/clean-menubar-XXXXXX.c)"
    PLIST_SRC="$(mktemp /tmp/clean-menubar-XXXXXX.plist)"
    REPO_RAW="https://raw.githubusercontent.com/FuzzyIdeas/YellowDot/sip-off"
    echo "Downloading source..."
    curl -fsSL "$REPO_RAW/clean-menubar.c" -o "$SRC"
    curl -fsSL "$REPO_RAW/com.lowtechguys.clean-menubar.plist" -o "$PLIST_SRC"
    trap 'rm -f "$SRC" "$PLIST_SRC"' EXIT
fi

sudo mkdir -p "$(dirname "$DEST")"

echo "Compiling..."
clang -O2 -o /tmp/clean-menubar "$SRC" \
    -framework CoreGraphics
codesign -fs - /tmp/clean-menubar 2>/dev/null

echo "Installing to $DEST (needs sudo)..."
sudo mv /tmp/clean-menubar "$DEST"
sudo chmod 755 "$DEST"

echo "Installing LaunchDaemon..."
sudo cp "$PLIST_SRC" "$PLIST_DEST"
sudo chown root:wheel "$PLIST_DEST"
sudo chmod 644 "$PLIST_DEST"

sudo launchctl bootout system/"$LABEL" 2>/dev/null || true
sudo launchctl bootstrap system "$PLIST_DEST"

echo "Applying now..."
sudo "$DEST"

echo ""
echo "Installed. The daemon re-applies on login and every 5 minutes."
echo ""
echo "  sudo clean-menubar          # apply now"
echo "  sudo clean-menubar --revert # revert"
echo "  sudo clean-menubar --status # check"
echo ""
echo "Uninstall:"
echo "  sudo launchctl bootout system/$LABEL"
echo "  sudo rm $DEST $PLIST_DEST"
