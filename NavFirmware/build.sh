#!/usr/bin/env bash
# Build (and with "upload", flash) the NavCompanion ESP32 firmware with the Arduino IDE's arduino-cli and ESP32 core.
# Usage: ./build.sh            compile only (and copy the image into the iPhone app)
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

# Default 4 MB layout: two 1.25 MB app slots (an update writes the spare one) and a 1.375 MB data partition, used by
# map sections (FlashSectionStorage, read in place).
OUTPUT_DIR="$SKETCH_DIR/build"
"$ARDUINO_CLI" compile --fqbn esp32:esp32:esp32:PartitionScheme=default \
    --warnings default --output-dir "$OUTPUT_DIR" "${UPLOAD_ARGS[@]}" "$SKETCH_DIR"

# The app carries the image it can install over Bluetooth (Settings > Board firmware); not kept in git.
APP_FIRMWARE_DIR="$SKETCH_DIR/../NavCompanion/Sources/NavCompanion/Firmware"
if [[ -d "$APP_FIRMWARE_DIR" ]]; then
    cp "$OUTPUT_DIR/NavFirmware.ino.bin" "$APP_FIRMWARE_DIR/NavFirmware.bin"
fi
