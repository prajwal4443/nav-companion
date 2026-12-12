import Foundation

// This file and RouteProjector.swift depend only on Foundation (no MapKit/CoreLocation),
// so the navigation math compiles and can be tested on any platform.

/// A WGS84 coordinate.
struct GeoPoint: Sendable, Equatable {
    var latitude: Double
    var longitude: Double
}

/// A pixel on the ESP32 TFT screen (origin top-left, y grows downward).
struct PixelPoint: Sendable, Equatable {
    var x: Int
    var y: Int
}

/// The ESP32 TFT panel (ST7735, 128x160). The layout constants here are the contract shared with the
/// ESP32 firmware: the phone projects `pts`/`rd` into this pixel space, the firmware draws banner/map/footer
/// in the same regions.
struct DisplayProfile: Sendable, Equatable {
    let width: Int
    let height: Int
    /// Height of the turn banner at the top of the screen.
    let bannerHeight: Int
    /// Height of the time/speed bar at the bottom of the screen.
    let footerHeight: Int
    /// How far above the bottom of the map area the rider arrow sits.
    let riderOffsetFromMapBottom: Int

    static let st7735 = DisplayProfile(width: 128, height: 160, bannerHeight: 38, footerHeight: 22, riderOffsetFromMapBottom: 22)

    var label: String { "ST7735 \(width)×\(height)" }
    var mapTop: Int { bannerHeight }
    var mapBottom: Int { height - footerHeight }

    /// The rider arrow is fixed at the bottom-centre of the map area, pointing up.
    var riderPixel: PixelPoint { PixelPoint(x: width / 2, y: mapBottom - riderOffsetFromMapBottom) }
}

/// Live progress along the route, for the navigation UI.
struct NavigationProgress: Sendable, Equatable {
    var nextManeuver: RouteManeuver?
    /// The maneuver after the next one, for the "Then …" hint.
    var followingManeuver: RouteManeuver?
    var distanceToNextManeuver: Double
    var remainingDistance: Double
    var remainingSeconds: TimeInterval
    var speedKmh: Double
}

/// Maneuver code sent in the `turn` field.
enum TurnCode: String, Codable, Sendable {
    case straight = "S"
    case left = "L"
    case right = "R"
    case slightLeft = "SL"
    case slightRight = "SR"
    case uTurn = "U"
    case finish = "F"

    /// Classifies a heading change in degrees (positive = clockwise = right).
    static func classify(angleDelta: Double) -> TurnCode {
        let magnitude = abs(angleDelta)
        if magnitude < 20 { return .straight }
        if magnitude <= 45 { return angleDelta > 0 ? .slightRight : .slightLeft }
        if magnitude <= 150 { return angleDelta > 0 ? .right : .left }
        return .uTurn
    }
}

/// How the ESP32 draws the live frame.
enum NavMode: String, Codable, Sendable {
    case map
    case px
}

/// One 1 Hz navigation frame. Coding keys are the on-air JSON field names.
struct NavFrame: Codable, Equatable, Sendable {
    var time: String
    var speedKmh: Int
    var distanceToTurnMeters: Int
    var turn: TurnCode
    var street: String
    /// Route polyline in screen pixels (px mode). Omitted in map mode.
    var points: [[Int]]?
    /// Nearby (non-route) roads as polylines of [x, y] pixels, most important first. Omitted when empty.
    var nearbyRoads: [[[Int]]]?
    /// Time left to the destination in seconds (ETA bar; the display adds it to `time` for the arrival clock).
    var remainingSeconds: Int?
    /// Distance left to the destination in meters (ETA bar).
    var remainingMeters: Int?
    /// The turn after the next one ("Then" tab). Omitted when the next maneuver is the finish.
    var followingTurn: TurnCode?
    /// Which rendering the ESP32 should use: its on-board map section (`map`) or phone-projected pixels (`px`).
    var mode: NavMode?
    /// Map mode: index of the on-board map section the rider is in.
    var sectionIndex: Int?
    /// Map mode: rider position in metres east of the section origin.
    var localX: Int?
    /// Map mode: rider position in metres north of the section origin.
    var localY: Int?
    /// Map mode: rider heading in degrees clockwise from north.
    var headingDegrees: Int?

    enum CodingKeys: String, CodingKey {
        case time = "t"
        case speedKmh = "spd"
        case distanceToTurnMeters = "dist"
        case turn
        case street = "st"
        case points = "pts"
        case nearbyRoads = "rd"
        case remainingSeconds = "eta"
        case remainingMeters = "rem"
        case followingTurn = "nx"
        case mode = "m"
        case sectionIndex = "sec"
        case localX = "x"
        case localY = "y"
        case headingDegrees = "hd"
    }
}

enum NavPacketError: Error, CustomStringConvertible {
    case packetTooLarge(byteCount: Int)

    var description: String {
        switch self {
        case .packetTooLarge(let byteCount):
            "Packet is \(byteCount) bytes even with no points (limit \(NavPacketCodec.maxPacketBytes))"
        }
    }
}

/// Encodes/decodes the BLE payload. The Virtual ESP32 display only ever sees the output of `encodePacket`.
enum NavPacketCodec {
    static let maxPacketBytes = 400
    static let maxStreetLength = 24

    /// Compact UTF-8 JSON within `maxPacketBytes`. The route always goes in first (farthest points are
    /// dropped if it alone is too big); nearby roads then fill the remaining space in priority order,
    /// skipping any road that would not fit.
    static func encodePacket(_ frame: NavFrame) throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.withoutEscapingSlashes]
        var packetFrame = frame
        packetFrame.street = String(frame.street.prefix(maxStreetLength))
        packetFrame.nearbyRoads = nil
        var packet = try encoder.encode(packetFrame)
        while packet.count > maxPacketBytes, !(packetFrame.points ?? []).isEmpty {
            packetFrame.points?.removeLast()
            packet = try encoder.encode(packetFrame)
        }
        guard packet.count <= maxPacketBytes else {
            throw NavPacketError.packetTooLarge(byteCount: packet.count)
        }

        var acceptedRoads: [[[Int]]] = []
        for road in frame.nearbyRoads ?? [] {
            packetFrame.nearbyRoads = acceptedRoads + [road]
            let candidatePacket = try encoder.encode(packetFrame)
            if candidatePacket.count <= maxPacketBytes {
                acceptedRoads.append(road)
                packet = candidatePacket
            }
        }
        return packet
    }

    static func decodePacket(_ packet: Data) throws -> NavFrame {
        try JSONDecoder().decode(NavFrame.self, from: packet)
    }
}

/// Where the rider is, from real GPS or the mock ride.
struct RiderState: Sendable {
    var position: GeoPoint
    /// Direction of travel in degrees clockwise from north, if known.
    var courseDegrees: Double?
    var speedMetersPerSecond: Double
    var timestamp: Date
    /// Set by the mock ride, which already knows its exact distance along the route (no snapping needed).
    var simulatedDistanceAlongRoute: Double?
}

/// A turn on the route, located by its distance from the route start.
struct RouteManeuver: Sendable, Equatable {
    var distanceAlongRoute: Double
    var turn: TurnCode
    /// Short street name or instruction, at most 24 characters.
    var label: String
}

/// Where a step of the route begins: a vertex index into the route polyline plus its instruction text.
struct ManeuverMarker: Sendable {
    var vertexIndex: Int
    var instruction: String
}

/// The route polyline with precomputed cumulative distances and classified maneuvers.
struct RoutePath: Sendable {
    let points: [GeoPoint]
    /// `cumulativeDistances[i]` is the distance in metres from the route start to `points[i]`.
    let cumulativeDistances: [Double]
    let maneuvers: [RouteManeuver]

    var totalDistance: Double { cumulativeDistances.last ?? 0 }
}

/// Measures events per second over a sliding window.
struct RateMeter: Sendable {
    var windowSeconds: TimeInterval = 5
    private var eventTimes: [Date] = []

    mutating func recordEvent(at time: Date) {
        eventTimes.append(time)
        eventTimes.removeAll { time.timeIntervalSince($0) > windowSeconds }
    }

    func calculateRate(now: Date) -> Double {
        let recentTimes = eventTimes.filter { now.timeIntervalSince($0) <= windowSeconds }
        guard let first = recentTimes.first, let last = recentTimes.last, recentTimes.count > 1 else { return 0 }
        let span = last.timeIntervalSince(first)
        return span > 0 ? Double(recentTimes.count - 1) / span : 0
    }
}
