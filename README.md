# NavCompanion

Turn-by-turn navigation for a motorcycle, shown on an ESP32 with a 2.8" touch display, driven by an iPhone app.
Built on Linux with [xtool](https://github.com/xtool-org/xtool) (no Mac) and the Arduino ESP32 core.

- **NavCompanion/** — the iPhone app (SwiftUI, MapKit). Plans routes, streams live navigation packets and offline map
  sections to the board over BLE, and speaks turn instructions. Takes destinations from search, or shared/pasted
  Google Maps and Apple Maps links (share extension `NavShare`).
- **NavFirmware/** — the ESP32 firmware. Draws the route, roads, buildings and turn banner itself from map sections
  the phone sends; home screen with the phone's clock; iPhone notifications and calls over Apple's ANCS (banner,
  pull-down list, ringing screen with Answer / Decline, in-call bar with End Call, recent calls).
- **bin/** — `install-ios-wifi.sh` (build, sign and install the app over Wi-Fi via netmuxd) and
  `enable_wifi_lockdown.py` (one-time, over USB: lets the iPhone be reached over Wi-Fi).

## Hardware

ESP32-WROOM-32 (no PSRAM) + 2.8" ILI9341 240x320 SPI display with XPT2046 resistive touch.
Display on HSPI (CS 15, RST 4, DC 2, MOSI 23, SCK 18, MISO 19, backlight 32), touch on VSPI (CLK 14, CS 21, DIN 13, DO 27).

## Build

Firmware: Arduino ESP32 core 3.3.x with LovyanGFX 1.3.0, NimBLE-Arduino 2.5.2 and XPT2046_Touchscreen 1.4 installed
in `NavFirmware/arduino-user/libraries/`, then `NavFirmware/build.sh upload` (set `ARDUINO_CLI` if arduino-cli is not
at `bin/arduino-cli`).

App: `cd NavCompanion && xtool dev build`; install with `bin/install-ios-wifi.sh` (put the iPhone's UDID in
`bin/iphone-udid` or `IPHONE_UDID`; `netmuxd` goes in `bin/`).

Notifications need the board paired with the iPhone and "Share System Notifications" turned on for it in
iPhone Settings > Bluetooth.

## Licence

[PolyForm Noncommercial 1.0.0](LICENSE.md): free to use, change and share for personal, hobby, research and
educational use; not for commercial use. For a commercial licence, contact the author. The firmware's font glyphs
keep their own licence ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).
