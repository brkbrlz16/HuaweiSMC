#!/bin/bash
# Removes the hwsmc helper.
launchctl bootout "gui/$(id -u)/com.local.hwsmc" 2>/dev/null || true
rm -f "$HOME/Library/LaunchAgents/com.local.hwsmc.plist"
sudo rm -f /usr/local/bin/hwsmc
echo "hwsmc helper removed."
