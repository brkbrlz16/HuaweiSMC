#!/bin/bash
# Installs the hwsmc helper (LaunchAgent) for the current user.
# Run from the folder that contains hwsmc and com.local.hwsmc.plist:
#   bash install-helper.sh
set -e
cd "$(dirname "$0")"
[ -f hwsmc ] && [ -f com.local.hwsmc.plist ] || { echo "Run this next to hwsmc and com.local.hwsmc.plist"; exit 1; }

echo "Installing /usr/local/bin/hwsmc (asks for your password)..."
sudo mkdir -p /usr/local/bin
sudo cp hwsmc /usr/local/bin/hwsmc
sudo chmod 755 /usr/local/bin/hwsmc
sudo xattr -dr com.apple.quarantine /usr/local/bin/hwsmc 2>/dev/null || true

echo "Installing the LaunchAgent..."
mkdir -p "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"
sed "s|__HOME__|$HOME|g" com.local.hwsmc.plist > "$HOME/Library/LaunchAgents/com.local.hwsmc.plist"
launchctl bootout "gui/$(id -u)/com.local.hwsmc" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$HOME/Library/LaunchAgents/com.local.hwsmc.plist"

sleep 1
if launchctl print "gui/$(id -u)/com.local.hwsmc" >/dev/null 2>&1; then
    echo "Done. The helper is running. Log: ~/Library/Logs/hwsmc.log"
else
    echo "The LaunchAgent did not start. Check ~/Library/Logs/hwsmc.log"
fi
