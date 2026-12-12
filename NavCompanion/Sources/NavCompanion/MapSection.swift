import Foundation

/// Metres east / north of the section origin.
struct LocalPoint: Sendable, Equatable {
    var x: Int16
    var y: Int16
}

struct SectionRoad: Sendable, Equatable {
    /// 0 major, 1 minor, 2 service.
    var roadClass: UInt8
    var points: [LocalPoint]
}

/// What a label names; the firmware draws each kind differently.
enum LabelKind: UInt8, Sendable {
    /// A street name, drawn along its road.
    case road = 0
    /// A named place (shop, hospital, school, bus stop…), drawn as a dot plus name.
    case poi = 1
    /// An area or water name (neighbourhood, suburb, lake), drawn as dim text.
    case area = 2
}

struct SectionLabel: Sendable, Equatable {
    var kind: LabelKind
    var anchor: LocalPoint
    /// Road labels: the road's compass bearing at the anchor, folded into -90...90. Points: 0.
    var angleDegrees: Int8
    var name: String
}

/// One 1 km slice of the map pack. `startDistance`/`endDistance` travel as Float32, so a section compares equal
/// after a round trip only when those two values are already Float32-representable (the decoder stores
/// `Double(Float32)`); the origin travels as degrees x 1e7, so it needs at most 7 decimals.
struct MapSection: Sendable, Equatable {
    var routeID: UInt32
    var index: UInt16
    var count: UInt16
    var origin: GeoPoint
    /// Along the route, metres.
    var startDistance: Double
    var endDistance: Double
    var buildings: [[LocalPoint]]
    var roads: [SectionRoad]
    var labels: [SectionLabel]
    var route: [LocalPoint]
}

enum MapSectionError: Error {
    case badMagic
    case unsupportedVersion(UInt8)
    case truncated
    case checksumMismatch
}

/// Binary section format (little-endian; this is the firmware spec).
///
/// Header (35 bytes): "MP", version 2 (u8), routeID (u32), index (u16), count (u16), origin lat and lon
/// (i32 each, degrees x 1e7), startDistance and endDistance (f32 each), payloadLength (u32), payloadCRC32 (u32).
///
/// Payload: four blocks in order (buildings, roads, labels, route), each starting with its element count as an
/// unsigned LEB128 varint. A polyline is a point count (varint), the first point as zigzag varints, then zigzag
/// varint deltas. A road is the class byte then its polyline. A label is its kind (u8: 0 road, 1 poi, 2 area),
/// anchor x and y (zigzag varint), angle (i8), name length (u8), then the UTF-8 name. Labels of a kind the
/// reader does not know are skipped. The route is a single polyline.
enum MapSectionCodec {
    static let formatVersion: UInt8 = 2
    static let headerLength = 35
    static let degreeScale = 1e7

    // MARK: Encode

    static func encodeSection(_ section: MapSection) -> Data {
        var payload = Data()
        appendVarint(UInt64(section.buildings.count), to: &payload)
        for building in section.buildings {
            appendPolyline(building, to: &payload)
        }
        appendVarint(UInt64(section.roads.count), to: &payload)
        for road in section.roads {
            payload.append(road.roadClass)
            appendPolyline(road.points, to: &payload)
        }
        appendVarint(UInt64(section.labels.count), to: &payload)
        for label in section.labels {
            payload.append(label.kind.rawValue)
            appendZigzag(Int(label.anchor.x), to: &payload)
            appendZigzag(Int(label.anchor.y), to: &payload)
            payload.append(UInt8(bitPattern: label.angleDegrees))
            let nameBytes = buildTruncatedNameBytes(label.name)
            payload.append(UInt8(nameBytes.count))
            payload.append(contentsOf: nameBytes)
        }
        appendPolyline(section.route, to: &payload)

        var encoded = Data()
        encoded.append(contentsOf: [0x4D, 0x50, formatVersion])
        appendInteger(section.routeID, to: &encoded)
        appendInteger(section.index, to: &encoded)
        appendInteger(section.count, to: &encoded)
        appendInteger(convertToFixedDegrees(section.origin.latitude), to: &encoded)
        appendInteger(convertToFixedDegrees(section.origin.longitude), to: &encoded)
        appendInteger(Float(section.startDistance).bitPattern, to: &encoded)
        appendInteger(Float(section.endDistance).bitPattern, to: &encoded)
        appendInteger(UInt32(truncatingIfNeeded: payload.count), to: &encoded)
        appendInteger(calculateCRC32(payload), to: &encoded)
        encoded.append(payload)
        return encoded
    }

    // MARK: Decode

    static func decodeSection(_ encoded: Data) throws -> MapSection {
        var header = ByteReader(bytes: encoded)
        guard try header.readByte() == 0x4D, try header.readByte() == 0x50 else { throw MapSectionError.badMagic }
        let version = try header.readByte()
        guard version == formatVersion else { throw MapSectionError.unsupportedVersion(version) }

        let routeID: UInt32 = try header.readInteger()
        let index: UInt16 = try header.readInteger()
        let count: UInt16 = try header.readInteger()
        let latitudeFixed: Int32 = try header.readInteger()
        let longitudeFixed: Int32 = try header.readInteger()
        let startBits: UInt32 = try header.readInteger()
        let endBits: UInt32 = try header.readInteger()
        let payloadLength: UInt32 = try header.readInteger()
        let payloadChecksum: UInt32 = try header.readInteger()

        let payload = try header.readBytes(Int(payloadLength))
        guard calculateCRC32(payload) == payloadChecksum else { throw MapSectionError.checksumMismatch }

        var reader = ByteReader(bytes: payload)
        var buildings: [[LocalPoint]] = []
        for _ in 0..<(try reader.readVarint()) {
            buildings.append(try reader.readPolyline())
        }
        var roads: [SectionRoad] = []
        for _ in 0..<(try reader.readVarint()) {
            let roadClass = try reader.readByte()
            roads.append(SectionRoad(roadClass: roadClass, points: try reader.readPolyline()))
        }
        var labels: [SectionLabel] = []
        for _ in 0..<(try reader.readVarint()) {
            let kindByte = try reader.readByte()
            let anchor = LocalPoint(x: Int16(clamping: try reader.readZigzag()), y: Int16(clamping: try reader.readZigzag()))
            let angleDegrees = Int8(bitPattern: try reader.readByte())
            let nameLength = Int(try reader.readByte())
            let name = String(decoding: try reader.readBytes(nameLength), as: UTF8.self)
            guard let kind = LabelKind(rawValue: kindByte) else { continue }
            labels.append(SectionLabel(kind: kind, anchor: anchor, angleDegrees: angleDegrees, name: name))
        }
        let route = try reader.readPolyline()

        return MapSection(
            routeID: routeID,
            index: index,
            count: count,
            origin: GeoPoint(
                latitude: Double(latitudeFixed) / degreeScale,
                longitude: Double(longitudeFixed) / degreeScale
            ),
            startDistance: Double(Float(bitPattern: startBits)),
            endDistance: Double(Float(bitPattern: endBits)),
            buildings: buildings,
            roads: roads,
            labels: labels,
            route: route
        )
    }

    // MARK: CRC32

    /// IEEE 802.3 CRC-32 (reflected, polynomial 0xEDB88320, init and final xor 0xFFFFFFFF).
    static func calculateCRC32(_ bytes: Data) -> UInt32 {
        var checksum: UInt32 = 0xFFFF_FFFF
        for byte in bytes {
            checksum ^= UInt32(byte)
            for _ in 0..<8 {
                checksum = (checksum & 1) != 0 ? (checksum >> 1) ^ 0xEDB8_8320 : checksum >> 1
            }
        }
        return ~checksum
    }

    // MARK: Local coordinates

    /// Metres east / north of `origin`, rounded and clamped to Int16 (sections are 1 km, so clamping only guards bad input).
    static func convertToLocal(_ point: GeoPoint, origin: GeoPoint) -> LocalPoint {
        let offset = GeoMath.calculateLocalOffset(of: point, from: origin)
        return LocalPoint(x: Int16(clamping: Int(offset.east.rounded())), y: Int16(clamping: Int(offset.north.rounded())))
    }

    static func convertToGeo(_ point: LocalPoint, origin: GeoPoint) -> GeoPoint {
        let metersPerDegree = Double.pi * GeoMath.earthRadiusMeters / 180
        let longitudeScale = max(cos(origin.latitude * .pi / 180), 0.01)
        return GeoPoint(
            latitude: origin.latitude + Double(point.y) / metersPerDegree,
            longitude: origin.longitude + Double(point.x) / (metersPerDegree * longitudeScale)
        )
    }

    // MARK: Writing helpers

    private static func convertToFixedDegrees(_ degrees: Double) -> UInt32 {
        let fixed = (degrees * degreeScale).rounded()
        return UInt32(bitPattern: Int32(clamping: Int(max(min(fixed, 2_147_483_647), -2_147_483_648))))
    }

    /// At most 255 UTF-8 bytes, cut on a character boundary.
    private static func buildTruncatedNameBytes(_ name: String) -> [UInt8] {
        var nameBytes: [UInt8] = []
        for character in name {
            let characterBytes = Array(String(character).utf8)
            if nameBytes.count + characterBytes.count > 255 { break }
            nameBytes.append(contentsOf: characterBytes)
        }
        return nameBytes
    }

    private static func appendInteger<Integer: FixedWidthInteger>(_ integer: Integer, to destination: inout Data) {
        var littleEndian = integer.littleEndian
        withUnsafeBytes(of: &littleEndian) { destination.append(contentsOf: $0) }
    }

    private static func appendVarint(_ number: UInt64, to destination: inout Data) {
        var remaining = number
        while remaining >= 0x80 {
            destination.append(UInt8(remaining & 0x7F) | 0x80)
            remaining >>= 7
        }
        destination.append(UInt8(remaining))
    }

    private static func appendZigzag(_ number: Int, to destination: inout Data) {
        appendVarint(UInt64(bitPattern: Int64((number << 1) ^ (number >> 63))), to: &destination)
    }

    private static func appendPolyline(_ points: [LocalPoint], to destination: inout Data) {
        appendVarint(UInt64(points.count), to: &destination)
        var previous = LocalPoint(x: 0, y: 0)
        for point in points {
            appendZigzag(Int(point.x) - Int(previous.x), to: &destination)
            appendZigzag(Int(point.y) - Int(previous.y), to: &destination)
            previous = point
        }
    }
}

/// Bounds-checked sequential reader; every shortfall throws `MapSectionError.truncated`.
private struct ByteReader {
    let bytes: Data
    var position = 0

    init(bytes: Data) {
        self.bytes = Data(bytes)
    }

    mutating func readByte() throws -> UInt8 {
        guard position < bytes.count else { throw MapSectionError.truncated }
        defer { position += 1 }
        return bytes[bytes.startIndex + position]
    }

    mutating func readBytes(_ length: Int) throws -> Data {
        guard length >= 0, length <= bytes.count - position else { throw MapSectionError.truncated }
        defer { position += length }
        return bytes.subdata(in: (bytes.startIndex + position)..<(bytes.startIndex + position + length))
    }

    mutating func readInteger<Integer: FixedWidthInteger>() throws -> Integer {
        var assembled: Integer = 0
        for byteIndex in 0..<MemoryLayout<Integer>.size {
            assembled |= Integer(truncatingIfNeeded: try readByte()) << (8 * byteIndex)
        }
        return assembled
    }

    mutating func readVarint() throws -> UInt64 {
        var assembled: UInt64 = 0
        for shift in stride(from: 0, to: 70, by: 7) {
            let byte = try readByte()
            assembled |= UInt64(byte & 0x7F) << UInt64(shift)
            if byte & 0x80 == 0 { return assembled }
        }
        throw MapSectionError.truncated
    }

    mutating func readZigzag() throws -> Int {
        let encoded = try readVarint()
        return Int(Int64(bitPattern: (encoded >> 1) ^ (0 &- (encoded & 1))))
    }

    /// Bounds a decoded delta so adding it to an Int16-range value cannot overflow.
    private func clampDelta(_ delta: Int) -> Int {
        min(max(delta, -65_535), 65_535)
    }

    private func clampToInt16Range(_ coordinate: Int) -> Int {
        min(max(coordinate, Int(Int16.min)), Int(Int16.max))
    }

    mutating func readPolyline() throws -> [LocalPoint] {
        var points: [LocalPoint] = []
        var x = 0
        var y = 0
        for _ in 0..<(try readVarint()) {
            x = clampToInt16Range(x + clampDelta(try readZigzag()))
            y = clampToInt16Range(y + clampDelta(try readZigzag()))
            points.append(LocalPoint(x: Int16(x), y: Int16(y)))
        }
        return points
    }
}
