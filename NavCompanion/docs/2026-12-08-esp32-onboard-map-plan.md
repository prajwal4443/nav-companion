# ESP32 On-board Map Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** The phone builds a compact map pack (buildings, roads, names, route) for the route corridor and streams it over BLE. An in-app simulated ESP32 stores it, as the real board will later, and draws a phone-like 128×160 navigation screen from it, falling back to pixel frames where it has no map.

**Architecture:**
- **Pure Foundation logic,** testable on Linux with `swiftc`:
  - tile decoding
  - section building
  - the binary codec and chunk protocol
  - the ESP32 store and core state
  - a renderer that outputs a list of draw commands
- **Thin iOS layers on top:**
  - `BLEManager` (transport)
  - `SimulatedESP32` (an `@Observable` wrapper)
  - `VirtualESP32View` (executes the draw commands)
  - `NavigationSession` (wiring and mode choice)
- **The renderer's draw list is the firmware spec.**

**Tech Stack:**
- Swift 6 with strict concurrency
- SwiftUI, MapKit, CoreBluetooth, iOS 17+
- xtool on Linux (`xtool dev build`, `xtool dev`)
- Linux test harness compiled with `swift/usr/bin/swiftc -swift-version 6`

**Spec:** `docs/2026-12-08-esp32-onboard-map-design.md`

## Testing removed (user decision, 2026-12-08)

The user asked to remove tests. This overrides every task below:
- **Skip every test step.** Do not write, edit or run anything in `LinuxTests/`. That means every "Write the failing tests" step and every `LinuxTests/run.sh` run, and Task 1 does not create the harness or the fixture. The test code shown in the tasks is kept only as a precise statement of the required behaviour: implement to satisfy it, but do not create it.
- **The gate for every task is `xtool dev build`,** with `Build complete!` and no `error:`/`warning:` lines.
- **The Review Focus items become checks for the reviewer,** who confirms them by reading the code, not by running tests.
- **Known loss:** no automated check of the 80 KB/km size target. Task 12's device check reports section sizes, through the Settings "Map on ESP32" section, which shows the bytes per section.

## Global Constraints

- **Hardware target:**
  - ESP32-WROOM-32: no PSRAM, 4 MB flash, BLE 4.2.
  - ST7735R display: **128×160**, no microSD.
  - Map budget on the ESP32: **1,500,000 bytes**.
- **Map pack:**
  - Corridor **250 m** either side of the route; sections **1000 m** long.
  - Building simplification **2 m**; buildings under **40 m²** dropped.
  - Label text **≤ 20 characters**; size target **≤ 80,000 bytes per km**.
- **Live packet:** stays compact JSON, sent at 1 Hz. The 400-byte limit still applies to it. The map pack is binary.
- **BLE:**
  - Existing service `12345678-1234-1234-1234-1234567890AB`.
  - Live characteristic `87654321-4321-4321-4321-BA0987654321`.
  - New map-chunk characteristic `87654322-4321-4321-4321-BA0987654321` (write without response, chunks ≤ 180 bytes).
  - New status characteristic `87654323-4321-4321-4321-BA0987654321` (notify).
- **Rendering:** about 10 fps, heading-up, position interpolated between 1 Hz packets.
- **128×160 layout:**
  - Turn banner: y 0–38.
  - "Then" tab: 14 px tall.
  - Map: y 38–138, rider 22 px above the map bottom.
  - Speed bubble: radius 11, bottom-left.
  - ETA bar: y 138–160.
- **Profile:** the 170×320 profile is removed.
- **Code rules:**
  - No `_` prefixes.
  - Function names lead with a verb (`build…`, `decode…`, `find…`, `calculate…`, `lookup…`).
  - No generic variable names (`data`, `result`, `items`, `rows`).
  - Foundation-only files must not import SwiftUI, UIKit, CoreBluetooth or MapKit.
- **No git commits.** The project is not a git repo, and the user's rule is never to commit unless asked. Each task ends with its verification instead.
- **Build gate:** `xtool dev build` must finish with **0 errors and 0 warnings**. Run it from `NavCompanion/` with `PATH="$PWD/../bin:$PWD/../swift/usr/bin:$PATH"`.

## Review Focus

1. **Route shorter than 1 km, or a short last section.** Expected: exactly one section (`count == 1`), or a final section shorter than 1000 m, still encoded and drawn. The test lives in Task 4.
2. **Rider near a section boundary.** The 300 m view spans two sections. Expected: the map shows features from both, with no empty half. The test lives in Task 10.
3. **Reroute or new route mid-ride.** Expected: a new route ID clears the ESP32 store and any partial chunks, and the live packet falls back to `px` until the new current section is complete. Tests live in Tasks 5, 6 and 7.
4. **BLE drop mid-section.** Expected: partial sections are never shown. Chunks that arrive again after a reconnect complete the section, and the phone re-queues sections the status doesn't list as complete. Tests live in Tasks 5 and 8.
5. **Kannada or other non-ASCII street names.** The firmware font is ASCII only. Expected: labels use `name_en`, then `name:latin`. A name that is still non-ASCII is skipped, never drawn as boxes. The test lives in Task 2.

---

### Task 1: Move the Linux test harness into the project; switch to 128×160

**Files:**
- Create: `LinuxTests/main.swift`. Move it from `/tmp/claude-1000/s/035364981384/scratchpad/navtest/main.swift`.
- Create: `LinuxTests/fixtures/bengaluru-14.pbf`. Copy it from `/tmp/claude-1000/s/035364981384/scratchpad/ofm/tile.pbf`.
- Create: `LinuxTests/run.sh`. It compiles every Foundation-only source in `Sources/NavCompanion` that is listed explicitly in the script, plus `LinuxTests/main.swift`, then runs the binary with the fixture path as its argument.
- Modify: `Sources/NavCompanion/Models.swift` (`DisplayProfile`)
- Modify: `Sources/NavCompanion/VirtualESP32View.swift`. Its layout constants are temporary until Task 11.
- Modify: `Sources/NavCompanion/ContentView.swift` and `Sources/NavCompanion/SettingsSheet.swift`, in the `onScreenScale` values. Thumbnail: 0.75. Settings: 1.8.

**Interfaces:**
- Produces: `DisplayProfile.st7735 = DisplayProfile(width: 128, height: 160, bannerHeight: 38, footerHeight: 22, riderOffsetFromMapBottom: 22)`. `st7789` is deleted. `riderPixel == PixelPoint(x: 64, y: 116)`.
- Produces: `LinuxTests/run.sh`, used by every later task. Each later task adds its new Foundation-only file to the script's source list.

- [ ] **Step 1:** Copy the harness and fixture, and write `run.sh`. It uses `set -euo pipefail` and no `rm -rf`, and it writes the binary into the scratchpad.
- [ ] **Step 2:** In `LinuxTests/main.swift`, replace `.st7789` with `.st7735`. Change the layout check to:
  ```swift
  check(DisplayProfile.st7735.width == 128 && DisplayProfile.st7735.riderPixel == PixelPoint(x: 64, y: 116), "ST7735 layout")
  ```
  Then run `LinuxTests/run.sh`. Expected: a compile failure, because `st7735` doesn't exist yet.
- [ ] **Step 3:** Replace the `st7789` constant with `st7735` in `Models.swift`. Update `NavigationSession.displayProfile` and `VirtualESP32View` so they compile: shrink the fonts and offsets proportionally. The final drawing comes in Task 11.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`. Some pixel-exact expectations in older checks will move. Update them only where the new profile explains the change, and say which ones changed in the task report.
- [ ] **Step 5:** Run `xtool dev build`. Expected: `Build complete!` with no `warning:` lines.

### Task 2: Decode buildings and street names from tiles

**Files:**
- Modify: `Sources/NavCompanion/NearbyRoads.swift`. Generalise the layer decoder; `decodeRoads` keeps its behaviour.
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Produces:
  ```swift
  struct NamedRoad: Sendable, Equatable { let points: [GeoPoint]; let name: String; let importance: Int }
  struct MapTileFeatures: Sendable, Equatable { let roads: [NearbyRoad]; let buildings: [[GeoPoint]]; let namedRoads: [NamedRoad] }
  extension VectorTileDecoder { static func decodeMapFeatures(from tileData: Data, tile: MapTileKey) throws -> MapTileFeatures }
  ```
- **Buildings:**
  - Use the outer ring of each `building` polygon (geometry type 3; rings closed by command 7).
  - Keep a building only if its first vertex is inside the tile's 0…extent square, so seams never duplicate it.
- **Named roads:**
  - Come from the `transportation_name` layer, lines only. Importance uses `NearbyRoad.lookupImportance(roadClass:)` on `class`; unknown classes are skipped.
  - Name order: `name_en`, then `name:latin`, then `name`. Use the first value that is non-empty and pure ASCII. With none, skip the feature.
  - Trim names to 20 characters.

- [ ] **Step 1: Write the failing tests**
  ```swift
  let features = try! VectorTileDecoder.decodeMapFeatures(from: tileData, tile: MapTileGrid.findTileKey(containing: mgRoad))
  check(features.roads == (try! VectorTileDecoder.decodeRoads(from: tileData, tile: MapTileGrid.findTileKey(containing: mgRoad))), "roads unchanged")
  check(features.buildings.count > 100 && features.buildings.allSatisfy { $0.count >= 3 }, "buildings decoded", "\(features.buildings.count)")
  check(!features.namedRoads.isEmpty && features.namedRoads.allSatisfy { $0.name.allSatisfy(\.isASCII) && $0.name.count <= 20 }, "ASCII names ≤ 20")
  check(features.namedRoads.contains { $0.name.localizedCaseInsensitiveContains("Mahatma Gandhi") || $0.name.contains("MG Road") }, "MG Road named")
  ```
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure, `decodeMapFeatures` not found.
- [ ] **Step 3:** Implement it. Extend the existing `decodeLines` with a polygon variant that honours `closePath`. Reuse `ProtobufReader`.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`. If the MG Road name check fails, print the first 20 names. Switch the check to a name actually in the tile only if the tile genuinely lacks MG Road, and report it.

### Task 3: Map section model and binary codec

**Files:**
- Create: `Sources/NavCompanion/MapSection.swift` (Foundation only)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Produces:
  ```swift
  struct LocalPoint: Sendable, Equatable { var x: Int16; var y: Int16 }   // metres east / north of the section origin
  struct SectionRoad: Sendable, Equatable { var roadClass: UInt8; var points: [LocalPoint] }  // 0 major, 1 minor, 2 service
  struct SectionLabel: Sendable, Equatable { var anchor: LocalPoint; var angleDegrees: Int8; var name: String }  // angle in -90...90
  struct MapSection: Sendable, Equatable {
      var routeID: UInt32; var index: UInt16; var count: UInt16; var origin: GeoPoint
      var startDistance: Double; var endDistance: Double   // along the route, metres; not encoded beyond Float32
      var buildings: [[LocalPoint]]; var roads: [SectionRoad]; var labels: [SectionLabel]; var route: [LocalPoint]
  }
  enum MapSectionError: Error { case badMagic, unsupportedVersion(UInt8), truncated, checksumMismatch }
  enum MapSectionCodec {
      static func encodeSection(_ section: MapSection) -> Data
      static func decodeSection(_ encoded: Data) throws -> MapSection
      static func calculateCRC32(_ bytes: Data) -> UInt32   // IEEE 802.3, poly 0xEDB88320
      static func convertToLocal(_ point: GeoPoint, origin: GeoPoint) -> LocalPoint
      static func convertToGeo(_ point: LocalPoint, origin: GeoPoint) -> GeoPoint
  }
  ```
- **Wire layout** (all little-endian; this is the firmware spec):
  - **Header:**
    - `"MP"` (2 bytes), version `1` (u8)
    - routeID (u32), index (u16), count (u16)
    - origin lat and lon (i32 each, degrees × 1e7)
    - startDistance and endDistance (f32 each)
    - payloadLength (u32), payloadCRC32 (u32)
  - **Payload:** four blocks in order: buildings, roads, labels, route.
    - Each block starts with its element count as an unsigned LEB128 varint.
    - A polyline is a point count (varint), then the first point as zigzag varints, then zigzag varint deltas.
    - A road is the class byte followed by its polyline.
    - A label is anchor x and y (zigzag varint), angle (i8), name length (u8), then the UTF-8 name.
    - The route is a single polyline.

- [ ] **Step 1: Write the failing tests:**
  - A round trip of a hand-built section with 2 buildings, 2 roads, 1 label and the route gives an `==` section. Distances are compared to 0.01.
  - Flipping one payload byte throws `checksumMismatch`.
  - A buffer cut to 10 bytes throws `truncated`.
  - `convertToLocal`/`convertToGeo` round-trips within 1 m for a point 900 m north-east.
  - `calculateCRC32(Data("123456789".utf8)) == 0xCBF43926`.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement `MapSection.swift`. Coordinates beyond ±32,767 m are clamped. Sections are 1 km, so this only guards against bad input.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`.

### Task 4: Build route-corridor sections

**Files:**
- Create: `Sources/NavCompanion/MapPackBuilder.swift` (Foundation only)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Consumes: `MapTileFeatures` (Task 2); `MapSection` and `MapSectionCodec` (Task 3); `RoutePath.findPosition(atDistance:)`, `RoutePath.samplePoints(from:length:)` and `RouteProjector.simplifyPolyline` (existing).
- Produces:
  ```swift
  enum MapPackBuilder {
      static let corridorHalfWidthMeters = 250.0
      static let sectionLengthMeters = 1000.0
      static let buildingSimplifyMeters = 2.0
      static let minBuildingAreaSquareMeters = 40.0
      static let sizeTargetBytesPerKm = 80_000
      static func buildSections(route: RoutePath, routeID: UInt32, tileFeatures: [MapTileKey: MapTileFeatures]) -> [MapSection]
  }
  ```
- **Section `i`** covers route distance `[i*1000, min((i+1)*1000, total)]`. Its origin is the route position at the section's start.
- **A feature belongs to section `i`** if it lies within 250 m of that section's route slice:
  - **Building:** judged by its centroid.
  - **Road:** clipped to the slice's bounding box grown by 250 m. Keep the pieces with at least one vertex within 250 m.
- **Road class:** importance 0–2 gives class 0, 3–4 gives class 1. There is no service class in today's importance table, so class 2 stays unused for now.
- **Labels:**
  - One per distinct name per section, from named roads with importance ≤ 2, or whose name equals a maneuver label in that section.
  - Anchor: the midpoint of the longest in-corridor piece.
  - Angle: the piece's bearing, folded into -90…90.
- **Size limit:** if a section encodes above `80_000 × sectionLength / 1000` bytes, retry with simplify tolerance 4 m, then 8 m. If it is still too big, drop buildings smallest-area first until it fits.

- [ ] **Step 1: Write the failing tests** (using fixture features keyed by their tile, and a 1.6 km route through `mgRoad`):
  ```swift
  let sections = MapPackBuilder.buildSections(route: mgRoute, routeID: 7, tileFeatures: [mgTile: features])
  check(sections.count == 2 && sections.map(\.index) == [0, 1] && sections.allSatisfy { $0.count == 2 && $0.routeID == 7 }, "two sections for 1.6 km")
  check(abs(sections[1].endDistance - mgRoute.totalDistance) < 1, "last section is the short remainder")
  let firstSize = MapSectionCodec.encodeSection(sections[0]).count
  check(firstSize <= 80_000 && !sections[0].buildings.isEmpty && !sections[0].route.isEmpty, "section within 80 KB/km and has buildings", "\(firstSize) B")
  check(sections.allSatisfy { $0.labels.count == Set($0.labels.map(\.name)).count }, "no duplicate label per section")
  let shortRoute = RoutePath(points: [mgRoad, offsetPoint(mgRoad, east: 300, north: 0)], markers: [])
  check(MapPackBuilder.buildSections(route: shortRoute, routeID: 8, tileFeatures: [mgTile: features]).count == 1, "route under 1 km → one section")
  ```
  Add a check that a building 600 m beside the route (east of an east–west route's corridor) is absent from every section. Use a synthetic `MapTileFeatures` with one far building and one near building.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement `MapPackBuilder.swift`.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`. Print and report the encoded bytes per section. This is the spec's size measurement.

### Task 5: Chunk protocol, reassembly and ESP32 status

**Files:**
- Create: `Sources/NavCompanion/MapProtocol.swift` (Foundation only)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Produces:
  ```swift
  enum MapChunker {
      static let maxChunkBytes = 180
      static let headerBytes = 14   // routeID u32, sectionIndex u16, offset u32, totalLength u32
      static func splitSection(_ encodedSection: Data, routeID: UInt32, sectionIndex: UInt16) -> [Data]
  }
  struct SectionAssembler {
      enum Event: Equatable { case completed(MapSection, encodedSize: Int); case rejected(sectionIndex: UInt16) }
      mutating func receiveChunk(_ chunk: Data) -> Event?   // nil while incomplete or for malformed chunks
      private(set) var routeID: UInt32?
  }
  struct ESP32Status: Sendable, Equatable {
      var routeID: UInt32; var completeSections: Set<UInt16>; var freeBytes: UInt32; var framesPerSecond: UInt8
      func encodeStatus() -> Data      // routeID u32, freeBytes u32, fps u8, bitmapByteCount u8, bitmap (bit i = section i)
      static func decodeStatus(_ encoded: Data) -> ESP32Status?
  }
  ```
- `SectionAssembler` keeps the partial buffers for the current `routeID` only. A chunk with a different routeID discards all partials and switches route.
- Duplicate chunks (same offset) are ignored.
- On completion, the section is decoded. A decode error gives `.rejected`, and that section's partial is dropped.

- [ ] **Step 1: Write the failing tests:**
  - Split a Task 4 section. Every chunk is ≤ 180 bytes.
  - Feeding the chunks reversed, with chunk 0 duplicated, gives exactly one `.completed` that is `==` the original.
  - Feeding all chunks except one gives no event.
  - Corrupting one data byte in one chunk gives `.rejected(sectionIndex: 0)`.
  - Feeding one chunk of route 7, then a full section of route 8, gives `.completed` for route 8. Afterwards the remaining chunks of route 7 return nil, the assembler having switched (Review Focus 3).
  - The status round trip with sections {0, 1, 9} is equal, and `decodeStatus` of 3 bytes is nil.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement `MapProtocol.swift`.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`.

### Task 6: ESP32 section store (rolling window)

**Files:**
- Create: `Sources/NavCompanion/MapSectionStore.swift` (Foundation only)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Produces:
  ```swift
  struct MapSectionStore {
      static let budgetBytes = 1_500_000
      static let sectionsKeptBehind = 1
      init(budgetBytes: Int = MapSectionStore.budgetBytes)
      mutating func insertSection(_ section: MapSection, encodedSize: Int)
      mutating func updateRiderSection(_ index: UInt16)
      func lookupSection(_ index: UInt16) -> MapSection?
      var routeID: UInt32? { get }
      var completeSectionIndices: Set<UInt16> { get }
      var freeBytes: Int { get }
  }
  ```
- Inserting a section of a different route clears the store first.
- Updating the rider section evicts sections with index below `rider - 1`.
- If an insert goes over budget:
  1. Evict sections behind the rider first.
  2. Then evict the farthest-ahead sections.
  3. Never evict the rider's section or the one being inserted.
  4. If the insert still doesn't fit, it is not stored.

- [ ] **Step 1: Write the failing tests** (use small budgets):
  - With budget 300, sections of 100 bytes at indices 0, 1 and 2 all fit, and `freeBytes == 0`.
  - After `updateRiderSection(2)`, section 0 is gone and sections 1 and 2 remain.
  - With the rider at 1, inserting sections 3 and 4 at budget 300 keeps {1, 2, 3}, evicting farthest-ahead first and keeping the rider's section.
  - Inserting a route-9 section clears the route-7 sections.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement `MapSectionStore.swift`.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`.

### Task 7: Live packet map mode and mode selection

**Files:**
- Modify: `Sources/NavCompanion/Models.swift` (`NavFrame`)
- Create: `Sources/NavCompanion/LivePacketMode.swift` (Foundation only)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Consumes: `ESP32Status` (Task 5); `MapSection.startDistance`/`endDistance`/`origin` and `MapSectionCodec.convertToLocal` (Task 3).
- Produces:
  - Additions to `NavFrame`, all optional and omitted when nil, keeping existing keys:
    - `mode: NavMode?`, key `"m"`
    - `sectionIndex: Int?`, key `"sec"`
    - `localX: Int?`, key `"x"`
    - `localY: Int?`, key `"y"`
    - `headingDegrees: Int?`, key `"hd"`
  - `points` becomes `[[Int]]?`, key `"pts"`, omitted in map mode. Callers that read `points` treat nil as empty.
  - `enum NavMode: String, Codable, Sendable { case map, px }`
  - `struct SectionSpan: Sendable, Equatable { let index: UInt16; let startDistance: Double; let endDistance: Double; let origin: GeoPoint }`
  - `enum LivePacketModeSelector`:
    - `static func findSection(distanceAlongRoute: Double, spans: [SectionSpan]) -> SectionSpan?`
    - `static func selectMode(status: ESP32Status?, routeID: UInt32?, riderSpan: SectionSpan?, offRouteMeters: Double, isMapForcedMissing: Bool) -> NavMode`
  - `map` requires all of the following, otherwise `px`:
    - The status is present and its routeID matches.
    - The rider's span index is in `completeSections`.
    - `offRouteMeters <= 250`.
    - `isMapForcedMissing` is false.
  - `findSection` uses half-open spans `[start, end)`, except that the last span includes its end.

- [ ] **Step 1: Write the failing tests:**
  - At distance 1000 with spans [0, 1000) and [1000, 1600], `findSection` returns index 1. At 1600 it returns index 1. At 1700 it returns nil.
  - `selectMode` returns `.map` when everything holds. It returns `.px` for each single failing condition: status nil, wrong routeID, section missing, 260 m off the route, forced missing.
  - A map-mode `NavFrame` encodes without `"pts"` and decodes back equal.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement the `NavFrame` changes and `LivePacketMode.swift`. Fix the compile errors caused by `points` becoming optional in `RouteProjector`, `VirtualESP32View` and older tests.
- [ ] **Step 4:** Run `LinuxTests/run.sh` and `xtool dev build`. Expected: `ALL PASSED`, and a build with 0 warnings.

### Task 8: Phone-side transfer queue

**Files:**
- Create: `Sources/NavCompanion/MapPackTransfer.swift` (Foundation only, a plain struct)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Consumes: `MapChunker`, `ESP32Status` (Task 5); `MapSection`, `MapSectionCodec` (Task 3); `MapSectionStore.budgetBytes` (Task 6).
- Produces:
  ```swift
  struct MapPackTransfer {
      static let resendAfterSeconds: TimeInterval = 5
      init(routeID: UInt32, sections: [MapSection])
      var routeID: UInt32 { get }
      var spans: [SectionSpan] { get }
      mutating func updateRiderSection(_ index: UInt16)
      mutating func applyStatus(_ status: ESP32Status, now: Date)
      mutating func takeNextChunks(maxBytes: Int, now: Date) -> [Data]
      var confirmedSectionCount: Int { get }
  }
  ```
- **Window:** sections from the rider's index onward, as many as fit in `MapSectionStore.budgetBytes` by encoded size. Before navigation starts, the rider index is 0.
- **Order:** within the window, ascending index. A section is chunked once and then sent chunk by chunk.
- **Resending:** a section counts as sent when its last chunk is taken. If it isn't listed in a status within 5 s of being sent, it is queued again from scratch. That also covers the BLE drop in Review Focus 4.
- **Status for another routeID:** ignored.

- [ ] **Step 1: Write the failing tests** (sections from Task 4):
  - `takeNextChunks(maxBytes: 400)` returns chunks totalling ≤ 400 bytes, all for section 0 first.
  - Once every chunk of sections 0 and 1 has been taken, more calls return [].
  - With a status listing only {0}, taking again 6 s later returns section 1's chunks again.
  - `updateRiderSection(1)` moves the window so section 0 is never re-sent.
  - Feeding every chunk taken into a `SectionAssembler` yields both sections, which closes the protocol loop.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement `MapPackTransfer.swift`.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`.

### Task 9: ESP32 core state and interpolation

**Files:**
- Create: `Sources/NavCompanion/ESP32Core.swift` (Foundation only)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Consumes: `SectionAssembler`, `ESP32Status` (Task 5); `MapSectionStore` (Task 6); `NavFrame`, `NavMode` (Task 7).
- Produces:
  ```swift
  struct RiderPose: Sendable, Equatable { var sectionIndex: UInt16; var x: Double; var y: Double; var headingDegrees: Double }
  struct ESP32Core {
      static let framesPerSecond: UInt8 = 10
      mutating func receiveLivePacket(_ packet: Data, now: Date)
      mutating func receiveMapChunk(_ chunk: Data)
      func buildStatus() -> ESP32Status?          // nil until any section of a route arrived
      func calculatePose(at date: Date) -> RiderPose?
      var latestFrame: NavFrame? { get }
      var store: MapSectionStore { get }
  }
  ```
- **Live packet handling:** a map-mode packet updates the store's rider section.
- **Interpolation:** `calculatePose` interpolates linearly from the previous to the latest map-mode pose over 1 s. Heading uses the shortest angle.
- **Section change:** if the section index changed between those two poses, convert the previous pose into the new section's local frame using both origins.
- **Live packet decoding:** goes through `NavPacketCodec.decodePacket`. Bad packets leave the state unchanged.

- [ ] **Step 1: Write the failing tests:**
  - Two map packets 1 s apart at (0, 0, hd 350) and (10, 0, hd 10) give, at +0.5 s, x ≈ 5 and heading ≈ 0 (not 180).
  - Chunks fed for a section make `buildStatus()?.completeSections == [0]`.
  - A packet in px mode leaves `calculatePose` returning the last map pose and `latestFrame?.mode == .px`.
  - A packet with garbage bytes leaves `latestFrame` unchanged.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement `ESP32Core.swift`.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`.

### Task 10: Renderer as a draw list (firmware spec)

**Files:**
- Create: `Sources/NavCompanion/ESP32Renderer.swift` (Foundation only)
- Test: `LinuxTests/main.swift`

**Interfaces:**
- Consumes: `ESP32Core`, `RiderPose` (Task 9); `DisplayProfile.st7735` (Task 1); `TurnCode`.
- Produces:
  ```swift
  enum DrawCommand: Sendable, Equatable {
      case fillRect(x: Int, y: Int, width: Int, height: Int, color: UInt16, cornerRadius: Int)
      case fillPolygon(points: [PixelPoint], color: UInt16)
      case polyline(points: [PixelPoint], width: Int, color: UInt16)
      case fillCircle(center: PixelPoint, radius: Int, color: UInt16)
      case text(String, origin: PixelPoint, size: Int, color: UInt16, angleDegrees: Int)
      case turnIcon(TurnCode, origin: PixelPoint, size: Int)
  }
  enum ESP32Renderer {
      static let metersAhead = 300.0
      static let maxLabels = 4
      static func buildDrawList(core: ESP32Core, now: Date, profile: DisplayProfile) -> [DrawCommand]
  }
  ```
- **Colours** are RGB565: map background `0x18E3`, building `0x31A6`, minor road `0x52AA`, major road `0x7BCF`, route `0x07FF`, route casing `0x02B2`, banner `0x0B4B`, Then tab `0x0A69`, ETA green `0x3E68`, puck `0x2A5F`, white `0xFFFF`, black `0x0000`.
- **Map mode, draw order:**
  1. Background.
  2. Buildings: filled.
  3. Roads: class 1 width 3, then class 0 width 5.
  4. Route: casing width 9, then fill width 6.
  5. Labels: at most 4. Skip any whose text box overlaps an earlier one or leaves the map area.
  6. Puck: circle radius 7 with a white arrow polygon.
  7. Overlays: speed bubble, banner, Then tab, ETA bar.
- **Features drawn:** those of every stored section that intersects the view, i.e. the rider's section ±1, each translated by its origin.
- **Px mode:** draws `points` and `nearbyRoads` from the frame, then the same overlays. No buildings or labels.
- **No frame yet:** returns background plus `text("Waiting for phone…")`.
- **Projection:** same scale as `RouteProjector` for `st7735`, i.e. `(riderY − mapTop − 4) / 300` px per metre, heading-up.

- [ ] **Step 1: Write the failing tests:**
  - With a core fed a Task 4 section and a map packet at its route start, the list contains at least 1 `fillPolygon` with the building colour.
  - The route polyline comes after every `fillPolygon`.
  - `text` commands inside the map area number ≤ 4, and their boxes, estimated as 6 px per character × size, don't overlap.
  - The last commands are the overlays, and the ETA bar rect is at y 138, height 22.
  - **Review Focus 2:** with the rider at section 0, 950 m along, and section 1 stored, the list includes buildings from section 1, located more than 50 m ahead, i.e. y smaller than the rider's.
  - A px-mode frame produces no `fillPolygon` in the building colour, and does produce a `polyline` in the route colour.
- [ ] **Step 2:** Run `LinuxTests/run.sh`. Expected: compile failure.
- [ ] **Step 3:** Implement `ESP32Renderer.swift`. Clip polygons and polylines to the map rect, using a Sutherland–Hodgman variant for polygons and the existing `RouteProjector.clipPolyline` for lines.
- [ ] **Step 4:** Run `LinuxTests/run.sh`. Expected: `ALL PASSED`.

### Task 11: SimulatedESP32 and the view

**Files:**
- Create: `Sources/NavCompanion/SimulatedESP32.swift` (iOS)
- Modify: `Sources/NavCompanion/VirtualESP32View.swift`. It is rewritten to execute the draw list.

**Interfaces:**
- Consumes: `ESP32Core` (Task 9); `ESP32Renderer.buildDrawList` (Task 10).
- Produces:
  ```swift
  @MainActor @Observable final class SimulatedESP32 {
      var isMapForcedMissing = false
      private(set) var core = ESP32Core()
      func receiveLivePacket(_ packet: Data)
      func receiveMapChunk(_ chunk: Data)
      var status: ESP32Status? { get }   // nil when isMapForcedMissing
  }
  struct VirtualESP32View: View { let device: SimulatedESP32; let profile: DisplayProfile; var onScreenScale: CGFloat }
  ```
- **Drawing:** the view uses `TimelineView(.periodic(from: .now, by: 0.1))` and a `Canvas` that executes each `DrawCommand`.
  - RGB565 is converted to `Color`.
  - `turnIcon` uses `TurnCode.symbolName`.
  - `text` uses system font size `size`, rotated by `angleDegrees`.

- [ ] **Step 1:** Implement both files. Delete the old packet-decoding drawing code; the draw list replaces it.
- [ ] **Step 2:** Run `xtool dev build`. Expected: `Build complete!`, 0 warnings. These are UI-only files, so the Linux harness doesn't compile them; their logic was tested in Tasks 9–10.

### Task 12: Wire it into the app

**Files:**
- Modify: `Sources/NavCompanion/BLEManager.swift`
  - Discover the map-chunk and status characteristics.
  - Subscribe to the status with `setNotifyValue`.
  - Add `sendMapChunk(_ chunk: Data) -> Bool`. It returns false when `!peripheral.canSendWriteWithoutResponse` or the map-chunk characteristic is absent.
  - Add `private(set) var latestStatus: ESP32Status?`.
- Modify: `Sources/NavCompanion/NearbyRoadFetcher.swift`. Add `func loadMapFeatures(for tiles: [MapTileKey]) async -> [MapTileKey: MapTileFeatures]`. It reads the disk cache only; tiles not saved yet are absent.
- Modify: `Sources/NavCompanion/NavigationSession.swift`
- Modify: `Sources/NavCompanion/SettingsSheet.swift` and `Sources/NavCompanion/ContentView.swift`. Pass `session.simulatedESP32` to `VirtualESP32View`.

**Interfaces:**
- Consumes: everything above.
- Produces, on `NavigationSession`:
  - `let simulatedESP32 = SimulatedESP32()`
  - `private(set) var mapPackTransfer: MapPackTransfer?`
  - `private(set) var mapPackError: String?`
  - `private(set) var liveMode: NavMode = .px`
- **Behaviour:**
  1. **Building:** once every route tile is saved (`roadFetcher.savedRouteTileCount == roadFetcher.routeTileCount`), build sections off the main actor with a new random `routeID`. A failed build sets `mapPackError`.
  2. **Pump task, every 100 ms while a transfer exists:**
     - Take chunks with `maxBytes: 600`, i.e. about 6 KB/s, matching BLE 4.2.
     - Each chunk always goes to `simulatedESP32.receiveMapChunk`, and to `bleManager.sendMapChunk` when connected.
     - A chunk the real board refused stays queued for the board. The simulator still gets it, so the mock never stalls on a missing board.
     - Status: `bleManager.latestStatus` when a board is connected, else `simulatedESP32.status`.
  3. **Each tick:**
     - Find the rider span and call `updateRiderSection`.
     - Pick the mode with `selectMode`. Use `snap.offRouteMeters`; mock rides use 0.
     - **Map mode:** build a `NavFrame` with `m: map`, `sec`, `x`, `y`, `hd` and no `pts`/`rd`.
     - **Px mode:** today's frame plus `m: px`.
     - Send it to both the simulator and BLE.
  4. **Settings:**
     - A "Map on ESP32" section shows sections on the ESP32 (x of n) and the current mode, map or fallback.
     - A "Pretend map is missing" toggle sets `simulatedESP32.isMapForcedMissing`.
  5. **New route:** a new route or `clearRoute()` replaces or drops the transfer. The next route ID makes the simulator clear its store (Task 6).

- [ ] **Step 1:** Implement the changes above.
- [ ] **Step 2:** Run `LinuxTests/run.sh` and `xtool dev build`. Expected: `ALL PASSED`, and `Build complete!` with 0 warnings.
- [ ] **Step 3: Device check.**
  - Close the app on the phone, then run `timeout 240 xtool dev`. Expected: `[Verifying] 100%`.
  - Start a log capture with `idevicesyslog -p NavCompanion` to a scratchpad file. Stop it by PID, never with `pkill -f`.
  - Ask the user to do a mock ride. Confirm from the tick log, or from the Settings section, that the mode turns `map` within about 30 s of route selection.
  - Ask the user to toggle "Pretend map is missing" and confirm the screen switches to the fallback with no blank frame.

### Task 13: Tidy up

**Files:**
- Modify: `Sources/NavCompanion/NavigationSession.swift` and `ContentView.swift`. Remove the per-tick `AppLog` lines, unless the user asks to keep them.
- Modify: `docs/2026-12-08-esp32-onboard-map-design.md`. Record the measured bytes per km from Task 4 under "Calls I made".

- [ ] **Step 1:** Ask the user whether to keep the tick logging. Apply the answer.
- [ ] **Step 2:** Run `LinuxTests/run.sh` and `xtool dev build`. Expected: `ALL PASSED`, 0 warnings.
- [ ] **Step 3:** Install with `timeout 240 xtool dev`. Expected: `[Verifying] 100%`.
