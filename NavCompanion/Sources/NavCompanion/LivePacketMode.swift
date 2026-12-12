import Foundation

/// One map section's place along the route: the span of route distance it covers and its local-frame origin.
struct SectionSpan: Sendable, Equatable {
    let index: UInt16
    let startDistance: Double
    let endDistance: Double
    let origin: GeoPoint
}

/// Chooses between the ESP32's on-board map (`map`) and phone-projected pixels (`px`) for the live packet.
enum LivePacketModeSelector {
    /// Beyond this distance from the route the rider has left the map corridor, so fall back to pixels.
    static let maxOffRouteMeters = 250.0

    /// Spans are half-open `[start, end)`, except the last span, which includes its end.
    static func findSection(distanceAlongRoute: Double, spans: [SectionSpan]) -> SectionSpan? {
        guard let lastSpan = spans.last else { return nil }
        if let containingSpan = spans.first(where: { distanceAlongRoute >= $0.startDistance && distanceAlongRoute < $0.endDistance }) {
            return containingSpan
        }
        return distanceAlongRoute >= lastSpan.startDistance && distanceAlongRoute <= lastSpan.endDistance ? lastSpan : nil
    }

    /// `map` only when the ESP32 holds this route's section under the rider and the rider is near the route.
    static func selectMode(
        status: ESP32Status?,
        routeID: UInt32?,
        riderSpan: SectionSpan?,
        offRouteMeters: Double,
        isMapForcedMissing: Bool
    ) -> NavMode {
        guard let status, let routeID, status.routeID == routeID,
              let riderSpan, status.completeSections.contains(riderSpan.index),
              offRouteMeters <= maxOffRouteMeters,
              !isMapForcedMissing else { return .px }
        return .map
    }
}
