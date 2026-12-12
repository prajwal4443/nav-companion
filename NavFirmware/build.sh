#!/usr/bin/env bash
# Build (and with "upload", flash) the NavCompanion ESP32 firmware with the Arduino IDE's arduino-cli and ESP32 core.
# Usage: ./build.sh            compile only
#        ./build.sh upload     compile and flash /dev/ttyUSB0
set -euo pipefail

SKETCH_DIR="$(cd "$(dirname "$0")" && pwd)"
ARDUINO_CLI="${ARDUINO_CLI:-$SKETCH_DIR/../bin/arduino-cli}"
SERIAL_PORT="${SERIAL_PORT:-/dev/ttyUSB0}"
export ARDUINO_DIRECTORIES_USER="$SKETCH_DIR/arduino-user"

UPLOAD_ARGS=()
if [[ "${1:-}" == "upload" ]]; then
    UPLOAD_ARGS=(--upload --port "$SERIAL_PORT")
fi

# Default 4 MB layout: two 1.25 MB app slots and a 1.375 MB data partition, used by LittleFS for map sections.
"$ARDUINO_CLI" compile --fqbn esp32:esp32:esp32:PartitionScheme=default \
    --warnings default "${UPLOAD_ARGS[@]}" "$SKETCH_DIR"
