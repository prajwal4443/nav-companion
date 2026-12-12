# ESP32 on-board map — design

Date: 2026-12-08 · Status: draft for approval

## Intent

The rider plans the route on the iPhone and then looks only at the ESP32 screen on the handlebar. The ESP32 screen should look like the phone's Google-Maps-style navigation: buildings, all nearby roads, street names, the route, a turn banner, speed and ETA. It should not be today's minimal "route plus a few grey lines".

The firmware does not exist yet. This project builds everything on the phone side, plus a **simulated ESP32 inside the app** that receives exactly the bytes the real board will receive and draws from them. The simulator is the firmware's spec: whatever it does, the firmware will copy.

## Hardware (confirmed)

| Part | Spec | Consequence |
|---|---|---|
| ESP32-WROOM-32 | 520 KB SRAM, no PSRAM, 4 MB flash, BLE 4.2 | One 40 KB frame buffer fits. Map storage is about 1.5 MB of flash (LittleFS). BLE is roughly 5–8 KB/s from an iPhone. |
| 1.8" TFT, ST7735R | 128×160, SPI, 3.3/5 V, **no microSD** | Small screen: compact layout, few labels. |

## Goals

1. The ESP32 draws the map itself from map data stored in its flash. The data covers buildings, roads by type, street names and the route line.
2. The phone builds that data (a **map pack**) from the OpenFreeMap tiles it already downloads, and sends it over BLE.
3. Every second, the phone sends a small **live packet**: position, heading, speed, turn, distances and ETA. The ESP32 draws at about 10 fps and smooths movement between packets.
4. **Fallback (option 2):** where the ESP32 has no map for the current spot, the phone streams ready-made pixel frames instead. That happens off the route corridor, before a section arrives, or after a reroute. The screen is never blank during a ride.
5. The in-app virtual ESP32 becomes a simulated device. It has the same flash budget, the same protocol and the same renderer logic, and a switch to force fallback for testing.
6. The 128×160 ST7735 layout returns, and 170×320 is removed.

## Non-goals

- Writing the ESP32 firmware. That is a later project, done from this spec.
- 3D buildings, POI icons, traffic.
- Rerouting on the ESP32. Routing stays on the phone.
- Storing a whole city on the ESP32.

## Anti-goals (failure even if it "works")

- Navigation can't start until a long map transfer finishes.
- The ESP32 screen goes blank, or shows a stale map, when the map data is missing.
- Labels so numerous or so small that the 1.8" screen becomes unreadable.

## Approaches considered

1. **Map layer in metres, sent every few seconds:** the phone sends the surroundings and the ESP32 rotates them. Rejected as the main path because nothing is stored, so every BLE gap loses the map.
2. **Pixel frames every second (today's method, bigger).** Simple, but the map jumps once a second and BLE runs near its limit all the time. **Kept as the fallback.**
3. **Map stored on the ESP32 (chosen).** This is how real bike GPS units work. It survives BLE drops, and movement can be smooth. It costs the most protocol and firmware work.

Chosen by the user: **3, with 2 as backup.**

## Design

### Map pack (phone → ESP32 flash)

- **Corridor:** 250 m either side of the route, cut into **sections of 1 km** along the route. Each section is self-contained.
- **Contents of a section,** decoded on the phone from the OpenFreeMap tile layers `building`, `transportation` and `transportation_name`:
  - **Buildings:** simplified outlines (Douglas–Peucker about 2 m). Buildings under about 40 m² are dropped.
  - **Roads:** polylines with a class byte (major / minor / service).
  - **Labels:** anchor point, angle, and name of at most 20 characters. Only major roads and the roads the route uses.
  - **The route polyline** inside the section.
- **Encoding:** binary. Coordinates are int16 metres from the section's origin. Each polyline is delta-encoded with zigzag varints. A header carries route ID, section index and count, origin lat/lon (int32 × 1e-7), byte length and CRC32.
- **Size target:** ≤ 80 KB per km. It must be measured on the real Bengaluru tile in tests. If a section is over target, simplify buildings more, then drop the smallest ones.
  - **Measured (2026-12-08, OpenFreeMap tile, central Bengaluru):** about 6.3 KB/km on dense streets and at most about 11 KB/km on a 6 km route, far under the target. Renderer: about 785 draw commands, about 1 ms per frame on the phone.
- **Storage on the ESP32: a rolling window.** The ESP32 keeps the sections just behind and the next ones ahead, up to the 1.5 MB budget, and deletes sections already passed. So route length is not limited by flash.
- **Transfer:**
  - Before Start, only the first 2 sections are sent, about 10–30 s at BLE 4.2.
  - The rest stream in the background during the ride, always prioritising the section the rider is about to enter.
  - Navigation can start immediately: the fallback covers any gap.

### BLE protocol

The existing service UUID stays. Characteristics:

| Characteristic | Direction | Purpose |
|---|---|---|
| `87654321-…` (existing) | phone → ESP32, write | Live packet, 1 Hz |
| new "map chunk" UUID | phone → ESP32, write without response | Map pack chunks of ≤ 180 B: route ID, section, offset, data |
| new "status" UUID | ESP32 → phone, notify | Route ID, bitmap of complete sections, free flash, frame rate |

- The phone keeps track of missing chunks from the status bitmap and CRC failures, and resends them.
- A section counts only once its CRC passes.

### Live packet (1 Hz)

- Stays compact JSON and gains a mode field.
- **`"m":"map"` (on-board map):**
  - Position as the section index plus x/y metres within the section, heading, speed.
  - Turn, street, distance to the turn, `eta`, `rem`, `nx`.
  - No pixels.
- **`"m":"px"` (fallback):** today's packet format: route pixels, nearby-road pixels, and the same navigation fields.
- **The phone picks the mode:** `map` only if the status says the ESP32 has the current section and the rider is within the corridor. Otherwise `px`.

### Rendering (the simulator now, the firmware later)

- About 10 fps, heading-up. Position and heading are interpolated between 1 Hz packets.
- Draw order: background → buildings (filled) → roads by class → route (cyan, with an outline) → labels → rider puck → overlays.
- **Layout at 128×160:**
  - Turn banner: y 0–38, with an icon of about 26 px, the distance, and the street name on one line.
  - "Then" tab: 14 px, only when there is a turn after the next one.
  - Map: y 38–138, with the rider about 22 px above the map bottom.
  - Speed bubble: radius 11, bottom-left of the map.
  - ETA bar: y 138–160, showing time left in green and "km • arrival time".
- The fallback mode draws the same overlays over the pixel map, without buildings or labels.

### Phone-side pieces

- **Tile decoder:** extend the existing vector tile decoder to read the `building` and `transportation_name` layers.
- **`MapPackBuilder`** (new): turns the route plus cached tiles into encoded sections. It is Foundation-only, so it can be tested on Linux.
- **`MapPackTransfer`** (new): holds the section queue, splits sections into chunks, reads the status and resends missing chunks.
- **`BLEManager`:** gains the new characteristics and status notifications.
- **`NavigationSession`:** chooses the mode and builds either live packet.
- **`SimulatedESP32`** (new):
  - Implements the ESP32 side of the protocol in memory, with the same 1.5 MB budget.
  - Receives every byte the phone sends to the real board.
  - Publishes its status back.
  - Has a "pretend map is missing" switch.
- **`VirtualESP32View`:** redrawn at 128×160 from `SimulatedESP32` state, using a timeline for 10 fps.

### Testing

- **Linux tests:**
  - Section encode/decode round trip.
  - Section size on the real tile (pass/fail against 80 KB/km).
  - Chunk reassembly with dropped and duplicated chunks.
  - CRC rejection.
  - Rolling-window eviction.
  - Mode selection.
- **On the phone:** a mock ride with the simulator. Check both modes and the switch between them.
- **Limits of these tests:** they won't verify real BLE throughput or ESP32 drawing speed. That waits for hardware.

## Left to the builder

- Exact varint layout and field order.
- Colours, fonts and the label collision rule.
- Chunk size tuning.
- How many sections behind the rider to keep.

## Calls I made (please check)

- Corridor of 250 m per side, 1 km sections, a size target of ≤ 80 KB/km, and a 1.5 MB flash budget.
- Labels only for major roads and roads on the route.
- The live packet stays JSON. Only the map pack is binary.
- The 170×320 profile is removed again.

## Revision 2026-12-08 (after first device test)

Feedback: the map was "glittery", with no side-road names, no building names and no nearby names.

- **Zoom 300 m → 150 m ahead (about 2 m per pixel).** At 4 m per pixel most buildings were 1–3 px specks that sparkled as the map moved. The renderer also skips buildings whose projected bounds are under 3 px.
- **Street names:** every named road (down to minor streets), repeated every 120 m along the road, each tilted to the road's local direction. Common words are shortened (Road → Rd, Street → St, Cross → Cr…).
- **Building names:** the map data has no names on buildings. Named places come from the `poi` layer instead (shops, hospitals, schools, temples, bus stops): the 40 most prominent (lowest `rank`) within 150 m of the route, per section. Area names come from `place` (suburb, quarter, neighbourhood) and `water_name` (lakes).
- **Section format version 2:** every label starts with a kind byte (0 road, 1 place, 2 area). Readers skip unknown kinds.
- **Renderer label budget:** up to 4 street names (each name once, nearest first, ≥ 80% of the name on screen), 3 places (orange dot plus name on the roomier side, cut to fit, at least 5 characters), and 1 area name. Overlap is tested per character cell, not per rotated bounding box. The rider arrow is kept clear.
- **Measured (OpenFreeMap tile, central Bengaluru, 1.3 km route):** 16 KB/km (was 13), 3–6 names on screen per frame (was 1–2), draw list 0.5 ms per frame on the Mac.
