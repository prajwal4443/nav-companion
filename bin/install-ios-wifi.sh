#!/usr/bin/env bash
# Build, re-sign (fresh 7-day free-account certificate) and install an xtool app to the iPhone over Wi-Fi.
# Usage: bin/install-ios-wifi.sh [project-dir]   (default: NavCompanion)
# Needs: iPhone on the same Wi-Fi, unlocked; EnableWifiConnections already on (bin/enable_wifi_lockdown.py, once, over USB).
set -euo pipefail

XTOOL_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PROJECT_DIR="${1:-$XTOOL_ROOT/NavCompanion}"
# The iPhone's UDID: $IPHONE_UDID, else bin/iphone-udid (one line, kept out of git).
IPHONE_UDID="${IPHONE_UDID:-$(cat "$XTOOL_ROOT/bin/iphone-udid" 2>/dev/null || true)}"
if [ -z "$IPHONE_UDID" ]; then
    echo "Set IPHONE_UDID or write it to bin/iphone-udid (idevice_id -l shows it over USB)" >&2
    exit 1
fi
NETMUXD_ADDRESS="127.0.0.1:27015"

# The app carries the board's firmware (Settings > Board firmware): build it first so the two match.
if [[ "$(basename "$PROJECT_DIR")" == "NavCompanion" && -x "$XTOOL_ROOT/NavFirmware/build.sh" ]]; then
    "$XTOOL_ROOT/NavFirmware/build.sh" >/dev/null
fi

"$XTOOL_ROOT/bin/netmuxd" --disable-unix --host 127.0.0.1 -p 27015 --disable-usb \
    --plist-storage /var/lib/lockdown >/dev/null 2>&1 &
NETMUXD_PID=$!
trap 'kill "$NETMUXD_PID" 2>/dev/null; wait "$NETMUXD_PID" 2>/dev/null' EXIT

# give mDNS discovery time to find the iPhone
sleep 6

cd "$PROJECT_DIR"
USBMUXD_SOCKET_ADDRESS="$NETMUXD_ADDRESS" PATH="$XTOOL_ROOT/bin:$XTOOL_ROOT/swift/usr/bin:$PATH" \
    xtool dev run --network --udid "$IPHONE_UDID"
