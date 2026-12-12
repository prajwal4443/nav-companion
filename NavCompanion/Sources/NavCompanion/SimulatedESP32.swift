import Foundation
import Observation

/// The in-app stand-in for the ESP32 board: it receives exactly the bytes the real board receives
/// (live packets and map chunks) and keeps the same state the firmware will keep.
@MainActor
@Observable
final class SimulatedESP32 {
    /// Test switch: pretend the board has no map, so the phone must fall back to pixel frames.
    var isMapForcedMissing = false
    private(set) var core = ESP32Core()

    func receiveLivePacket(_ packet: Data) {
        core.receiveLivePacket(packet, now: Date())
    }

    func receiveMapChunk(_ chunk: Data) {
        core.receiveMapChunk(chunk)
    }

    /// What the board would notify the phone; nil (no map at all) while the map is forced missing.
    var status: ESP32Status? {
        isMapForcedMissing ? nil : core.buildStatus()
    }
}
