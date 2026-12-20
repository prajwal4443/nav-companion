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

# The build tag: the version in VERSION (raised by hand for a release), the commit, "+" when built with uncommitted
# changes, and the date, e.g. "0.5 (618b532, 2026-12-20)". The board reports it in BOARD_INFO; the app shows both tags
# in Settings and writes them into each ride log. Rewritten only when it changes, so the firmware is not rebuilt.
REPO_DIR="$SKETCH_DIR/.."
VERSION_NUMBER="$(tr -d '[:space:]' < "$REPO_DIR/VERSION")"
COMMIT="$(git -C "$REPO_DIR" rev-parse --short HEAD 2>/dev/null || echo unknown)"
if ! git -C "$REPO_DIR" diff --quiet HEAD -- NavFirmware NavCompanion VERSION 2>/dev/null; then
    COMMIT="$COMMIT+"
fi
BUILD_TAG="$VERSION_NUMBER ($COMMIT, $(date +%Y-%m-%d))"
BUILD_TAG_HEADER="$SKETCH_DIR/src/firmware/BuildTag.h"
BUILD_TAG_CONTENT="$(printf '// Written by build.sh; not in git.\n#pragma once\n#define BUILD_TAG "%s"\n' "$BUILD_TAG")"
if [[ ! -f "$BUILD_TAG_HEADER" || "$(cat "$BUILD_TAG_HEADER")" != "$BUILD_TAG_CONTENT" ]]; then
    printf '%s\n' "$BUILD_TAG_CONTENT" > "$BUILD_TAG_HEADER"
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
    # The app is built from the same tree right after (bin/install-ios-wifi.sh, groot's nav-autoinstall), so this is
    # its tag too.
    printf '%s\n' "$BUILD_TAG" > "$APP_FIRMWARE_DIR/BuildTag.txt"
fi
