import Foundation

// Platform-free (Foundation only) like Models.swift: road data, the web-mercator tile grid,
// and a Mapbox Vector Tile decoder for OpenFreeMap (OpenMapTiles schema) tiles.

/// One road line from the map tiles.
struct NearbyRoad: Sendable, Equatable {
    let points: [GeoPoint]
    /// 0 = most important (motorway/trunk) … 4 = minor street. Lower is sent first.
    let importance: Int

    /// OpenMapTiles `transportation.class` values we draw; paths, tracks, service roads, rail etc. are skipped.
    static func lookupImportance(roadClass: String) -> Int? {
        switch roadClass {
        case "motorway", "trunk": 0
        case "primary": 1
        case "secondary": 2
        case "tertiary": 3
        case "minor": 4
        default: nil
        }
    }
}

/// A web-mercator map tile at `MapTileGrid.zoom`.
struct MapTileKey: Hashable, Sendable {
    let x: Int
    let y: Int
}

enum MapTileGrid {
    /// OpenFreeMap's maximum zoom; one tile is ~2.4 km across at the equator.
    static let zoom = 14
    static var tilesPerSide: Int { 1 << zoom }

    static func findTileKey(containing point: GeoPoint) -> MapTileKey {
        let sideCount = Double(tilesPerSide)
        let latitudeRadians = point.latitude * .pi / 180
        let column = Int(((point.longitude + 180) / 360 * sideCount).rounded(.down))
        let row = Int(((1 - asinh(tan(latitudeRadians)) / .pi) / 2 * sideCount).rounded(.down))
        return MapTileKey(x: min(max(column, 0), tilesPerSide - 1), y: min(max(row, 0), tilesPerSide - 1))
    }

    /// Converts a position inside a tile (0...extent on both axes, y down) to latitude/longitude.
    static func convertToGeoPoint(tile: MapTileKey, tileX: Double, tileY: Double, extent: Int) -> GeoPoint {
        let sideCount = Double(tilesPerSide)
        let mercatorX = (Double(tile.x) + tileX / Double(extent)) / sideCount
        let mercatorY = (Double(tile.y) + tileY / Double(extent)) / sideCount
        return GeoPoint(
            latitude: atan(sinh(.pi * (1 - 2 * mercatorY))) * 180 / .pi,
            longitude: mercatorX * 360 - 180
        )
    }

    /// Tiles overlapping the square of half-size `radiusMeters` around `center`, nearest first.
    static func findTilesCovering(center: GeoPoint, radiusMeters: Double) -> [MapTileKey] {
        let metersPerDegree = Double.pi * GeoMath.earthRadiusMeters / 180
        let latitudeRadius = radiusMeters / metersPerDegree
        let longitudeRadius = radiusMeters / (metersPerDegree * max(cos(center.latitude * .pi / 180), 0.01))
        let northWest = findTileKey(containing: GeoPoint(latitude: center.latitude + latitudeRadius,
                                                         longitude: center.longitude - longitudeRadius))
        let southEast = findTileKey(containing: GeoPoint(latitude: center.latitude - latitudeRadius,
                                                         longitude: center.longitude + longitudeRadius))
        let centerTile = findTileKey(containing: center)
        var tiles: [MapTileKey] = []
        for y in northWest.y...southEast.y {
            for x in northWest.x...southEast.x {
                tiles.append(MapTileKey(x: x, y: y))
            }
        }
        return tiles.sorted {
            calculateTileDistance(from: centerTile, to: $0) < calculateTileDistance(from: centerTile, to: $1)
        }
    }

    /// Every tile within `radiusMeters` of the route, in the order the route reaches them.
    static func findTilesAlongRoute(_ route: RoutePath, radiusMeters: Double, sampleSpacingMeters: Double = 100) -> [MapTileKey] {
        var orderedTiles: [MapTileKey] = []
        var seenTiles = Set<MapTileKey>()
        var distance = 0.0
        while true {
            let samplePoint = route.findPosition(atDistance: distance)
            for tile in findTilesCovering(center: samplePoint, radiusMeters: radiusMeters) where seenTiles.insert(tile).inserted {
                orderedTiles.append(tile)
            }
            if distance >= route.totalDistance { break }
            distance = min(distance + sampleSpacingMeters, route.totalDistance)
        }
        return orderedTiles
    }

    static func calculateTileDistance(from start: MapTileKey, to end: MapTileKey) -> Int {
        max(abs(start.x - end.x), abs(start.y - end.y))
    }

    static func mergeRoads(fromTiles tiles: [MapTileKey], cache: [MapTileKey: [NearbyRoad]]) -> [NearbyRoad] {
        tiles.flatMap { cache[$0] ?? [] }
    }

    /// Fills `{z}/{x}/{y}` in a TileJSON URL template.
    static func buildTileURL(template: String, tile: MapTileKey) -> URL? {
        URL(string: template
            .replacingOccurrences(of: "{z}", with: "\(zoom)")
            .replacingOccurrences(of: "{x}", with: "\(tile.x)")
            .replacingOccurrences(of: "{y}", with: "\(tile.y)"))
    }

    static func parseTileURLTemplate(fromTileJSON tileJSONData: Data) throws -> String {
        struct TileJSON: Decodable { let tiles: [String] }
        guard let template = try JSONDecoder().decode(TileJSON.self, from: tileJSONData).tiles.first else {
            throw VectorTileError.missingTileURL
        }
        return template
    }
}

enum VectorTileError: Error, CustomStringConvertible {
    case truncated
    case malformedVarint
    case unsupportedWireType(Int)
    case malformedGeometry
    case missingTileURL

    var description: String {
        switch self {
        case .truncated: "vector tile is truncated"
        case .malformedVarint: "vector tile has a malformed varint"
        case .unsupportedWireType(let wireType): "vector tile has unsupported protobuf wire type \(wireType)"
        case .malformedGeometry: "vector tile has malformed geometry"
        case .missingTileURL: "TileJSON lists no tile URL"
        }
    }
}

/// Minimal protobuf reader: just what the vector tile format needs.
struct ProtobufReader {
    let bytes: [UInt8]
    private(set) var position: Int
    let end: Int

    init(bytes: [UInt8], range: Range<Int>) {
        self.bytes = bytes
        position = range.lowerBound
        end = range.upperBound
    }

    var isAtEnd: Bool { position >= end }

    mutating func readVarint() throws -> UInt64 {
        var value: UInt64 = 0
        var shift: UInt64 = 0
        while true {
            guard position < end else { throw VectorTileError.truncated }
            let byte = bytes[position]
            position += 1
            value |= UInt64(byte & 0x7F) << shift
            if byte & 0x80 == 0 { return value }
            shift += 7
            guard shift < 64 else { throw VectorTileError.malformedVarint }
        }
    }

    mutating func readFieldHeader() throws -> (field: Int, wireType: Int) {
        let key = try readVarint()
        return (Int(key >> 3), Int(key & 0x7))
    }

    mutating func readLengthDelimitedRange() throws -> Range<Int> {
        let length = Int(try readVarint())
        guard length >= 0, position + length <= end else { throw VectorTileError.truncated }
        let range = position..<(position + length)
        position += length
        return range
    }

    mutating func readString() throws -> String {
        String(decoding: bytes[try readLengthDelimitedRange()], as: UTF8.self)
    }

    /// Reads a repeated uint32 field in packed (wire type 2) or unpacked (wire type 0) form.
    mutating func readUInt32s(wireType: Int) throws -> [UInt32] {
        if wireType == 0 { return [UInt32(truncatingIfNeeded: try readVarint())] }
        guard wireType == 2 else { throw VectorTileError.unsupportedWireType(wireType) }
        var packedReader = ProtobufReader(bytes: bytes, range: try readLengthDelimitedRange())
        var values: [UInt32] = []
        while !packedReader.isAtEnd {
            values.append(UInt32(truncatingIfNeeded: try packedReader.readVarint()))
        }
        return values
    }

    mutating func skipField(wireType: Int) throws {
        switch wireType {
        case 0: _ = try readVarint()
        case 1: try advance(by: 8)
        case 2: _ = try readLengthDelimitedRange()
        case 5: try advance(by: 4)
        default: throw VectorTileError.unsupportedWireType(wireType)
        }
    }

    private mutating func advance(by byteCount: Int) throws {
        guard position + byteCount <= end else { throw VectorTileError.truncated }
        position += byteCount
    }
}

/// One named road line from the `transportation_name` layer.
struct NamedRoad: Sendable, Equatable {
    let points: [GeoPoint]
    let name: String
    let importance: Int
}

/// One named point: a place of interest from `poi`, or an area / water name from `place` / `water_name`.
struct NamedPoint: Sendable, Equatable {
    let point: GeoPoint
    let name: String
    let kind: LabelKind
    /// Lower is more prominent: the tile's `rank` for places of interest, the area class for areas.
    let rank: Int
}

/// Everything the map pack needs from one tile.
struct MapTileFeatures: Sendable, Equatable {
    let roads: [NearbyRoad]
    let buildings: [[GeoPoint]]
    let namedRoads: [NamedRoad]
    let namedPoints: [NamedPoint]
}

/// Decodes roads, buildings and street names from a Mapbox Vector Tile (spec v2).
enum VectorTileDecoder {
    static let roadLayerName = "transportation"
    static let buildingLayerName = "building"
    static let roadNameLayerName = "transportation_name"
    static let poiLayerName = "poi"
    static let placeLayerName = "place"
    static let waterNameLayerName = "water_name"
    static let maxNameLength = 20
    /// Area classes worth naming on a street-level map, most prominent first (cities and states are too big).
    static let areaClassRanks = ["suburb": 0, "quarter": 1, "neighbourhood": 2]
    /// Unranked places of interest sort after every ranked one.
    static let unrankedPoiRank = 999
    /// Whole words shortened in street names so more fits on a 128 px screen.
    static let streetWordAbbreviations = [
        "Road": "Rd", "Street": "St", "Cross": "Cr", "Avenue": "Ave", "Layout": "Lyt",
        "Lane": "Ln", "Nagar": "Ngr", "Circle": "Cir", "Extension": "Extn", "Highway": "Hwy",
    ]

    private enum GeometryCommand {
        static let moveTo: UInt32 = 1
        static let lineTo: UInt32 = 2
        static let closePath: UInt32 = 7
    }

    private static let pointType: UInt64 = 1
    private static let lineStringType: UInt64 = 2
    private static let polygonType: UInt64 = 3
    private static let roadNameKeys = ["name_en", "name:latin", "name"]

    /// A layer's header and the byte ranges of its features; features are decoded only when wanted.
    private struct TileLayer {
        var name = ""
        var keys: [String] = []
        var tagValues: [String?] = []
        var extent = 4096
        var featureRanges: [Range<Int>] = []
    }

    private struct TileFeature {
        var tags: [UInt32] = []
        var geometryType: UInt64 = 0
        var geometryCommands: [UInt32] = []
    }

    static func decodeRoads(from tileData: Data, tile: MapTileKey) throws -> [NearbyRoad] {
        try decodeMapFeatures(from: tileData, tile: tile).roads
    }

    static func decodeMapFeatures(from tileData: Data, tile: MapTileKey) throws -> MapTileFeatures {
        let bytes = [UInt8](tileData)
        var tileReader = ProtobufReader(bytes: bytes, range: 0..<bytes.count)
        var roads: [NearbyRoad] = []
        var buildings: [[GeoPoint]] = []
        var namedRoads: [NamedRoad] = []
        var namedPoints: [NamedPoint] = []
        while !tileReader.isAtEnd {
            let header = try tileReader.readFieldHeader()
            guard header.field == 3, header.wireType == 2 else {
                try tileReader.skipField(wireType: header.wireType)
                continue
            }
            let layer = try readLayer(bytes: bytes, range: try tileReader.readLengthDelimitedRange())
            guard layer.extent > 0 else { continue }
            switch layer.name {
            case roadLayerName: roads += try decodeRoadLayer(layer, bytes: bytes, tile: tile)
            case buildingLayerName: buildings += try decodeBuildingLayer(layer, bytes: bytes, tile: tile)
            case roadNameLayerName: namedRoads += try decodeRoadNameLayer(layer, bytes: bytes, tile: tile)
            case poiLayerName, placeLayerName, waterNameLayerName:
                namedPoints += try decodePointLayer(layer, bytes: bytes, tile: tile)
            default: continue
            }
        }
        return MapTileFeatures(roads: roads, buildings: buildings, namedRoads: namedRoads, namedPoints: namedPoints)
    }

    private static func readLayer(bytes: [UInt8], range: Range<Int>) throws -> TileLayer {
        var layerReader = ProtobufReader(bytes: bytes, range: range)
        var layer = TileLayer()
        while !layerReader.isAtEnd {
            let header = try layerReader.readFieldHeader()
            switch (header.field, header.wireType) {
            case (1, 2): layer.name = try layerReader.readString()
            case (2, 2): layer.featureRanges.append(try layerReader.readLengthDelimitedRange())
            case (3, 2): layer.keys.append(try layerReader.readString())
            case (4, 2): layer.tagValues.append(try decodeTagValue(bytes: bytes, range: try layerReader.readLengthDelimitedRange()))
            case (5, 0): layer.extent = Int(try layerReader.readVarint())
            default: try layerReader.skipField(wireType: header.wireType)
            }
        }
        return layer
    }

    private static func readFeature(bytes: [UInt8], range: Range<Int>) throws -> TileFeature {
        var featureReader = ProtobufReader(bytes: bytes, range: range)
        var feature = TileFeature()
        while !featureReader.isAtEnd {
            let header = try featureReader.readFieldHeader()
            switch header.field {
            case 2: feature.tags += try featureReader.readUInt32s(wireType: header.wireType)
            case 3: feature.geometryType = try featureReader.readVarint()
            case 4: feature.geometryCommands += try featureReader.readUInt32s(wireType: header.wireType)
            default: try featureReader.skipField(wireType: header.wireType)
            }
        }
        return feature
    }

    private static func decodeRoadLayer(_ layer: TileLayer, bytes: [UInt8], tile: MapTileKey) throws -> [NearbyRoad] {
        guard let classKeyIndex = layer.keys.firstIndex(of: "class") else { return [] }
        var roads: [NearbyRoad] = []
        for featureRange in layer.featureRanges {
            let feature = try readFeature(bytes: bytes, range: featureRange)
            guard feature.geometryType == lineStringType,
                  let roadClass = lookupTagValue(key: classKeyIndex, tags: feature.tags, values: layer.tagValues),
                  let importance = NearbyRoad.lookupImportance(roadClass: roadClass) else { continue }
            for points in try decodeClippedLines(feature.geometryCommands, extent: layer.extent, tile: tile) {
                roads.append(NearbyRoad(points: points, importance: importance))
            }
        }
        return roads
    }

    private static func decodeRoadNameLayer(_ layer: TileLayer, bytes: [UInt8], tile: MapTileKey) throws -> [NamedRoad] {
        guard let classKeyIndex = layer.keys.firstIndex(of: "class") else { return [] }
        let nameKeyIndexes = roadNameKeys.compactMap { layer.keys.firstIndex(of: $0) }
        var namedRoads: [NamedRoad] = []
        for featureRange in layer.featureRanges {
            let feature = try readFeature(bytes: bytes, range: featureRange)
            guard feature.geometryType == lineStringType,
                  let roadClass = lookupTagValue(key: classKeyIndex, tags: feature.tags, values: layer.tagValues),
                  let importance = NearbyRoad.lookupImportance(roadClass: roadClass),
                  let name = nameKeyIndexes.lazy
                      .compactMap({ lookupTagValue(key: $0, tags: feature.tags, values: layer.tagValues) })
                      .first(where: { !$0.isEmpty && $0.allSatisfy(\.isASCII) }) else { continue }
            let trimmedName = String(abbreviateStreetName(name).prefix(maxNameLength))
            for points in try decodeClippedLines(feature.geometryCommands, extent: layer.extent, tile: tile) {
                namedRoads.append(NamedRoad(points: points, name: trimmedName, importance: importance))
            }
        }
        return namedRoads
    }

    /// Named points inside this tile's own square (the buffer belongs to the neighbour tile).
    private static func decodePointLayer(_ layer: TileLayer, bytes: [UInt8], tile: MapTileKey) throws -> [NamedPoint] {
        let nameKeyIndexes = roadNameKeys.compactMap { layer.keys.firstIndex(of: $0) }
        let classKeyIndex = layer.keys.firstIndex(of: "class")
        let rankKeyIndex = layer.keys.firstIndex(of: "rank")
        var namedPoints: [NamedPoint] = []
        for featureRange in layer.featureRanges {
            let feature = try readFeature(bytes: bytes, range: featureRange)
            guard feature.geometryType == pointType,
                  let tilePoint = decodeFirstPoint(feature.geometryCommands),
                  (0...layer.extent).contains(tilePoint.x), (0...layer.extent).contains(tilePoint.y),
                  let name = nameKeyIndexes.lazy
                      .compactMap({ lookupTagValue(key: $0, tags: feature.tags, values: layer.tagValues) })
                      .first(where: { !$0.isEmpty && $0.allSatisfy(\.isASCII) }) else { continue }
            let pointClass = classKeyIndex.flatMap { lookupTagValue(key: $0, tags: feature.tags, values: layer.tagValues) }
            let kind: LabelKind
            let rank: Int
            switch layer.name {
            case poiLayerName:
                kind = .poi
                rank = rankKeyIndex.flatMap { lookupTagValue(key: $0, tags: feature.tags, values: layer.tagValues) }
                    .flatMap { Int($0) } ?? unrankedPoiRank
            case placeLayerName:
                guard let areaRank = pointClass.flatMap({ areaClassRanks[$0] }) else { continue }
                kind = .area
                rank = areaRank
            default:
                kind = .area
                rank = 0
            }
            namedPoints.append(NamedPoint(
                point: MapTileGrid.convertToGeoPoint(tile: tile, tileX: Double(tilePoint.x), tileY: Double(tilePoint.y),
                                                     extent: layer.extent),
                name: String(name.prefix(maxNameLength)),
                kind: kind,
                rank: rank
            ))
        }
        return namedPoints
    }

    /// First point of a point geometry (MoveTo with count ≥ 1); nil for anything else.
    static func decodeFirstPoint(_ commands: [UInt32]) -> PixelPoint? {
        guard commands.count >= 3, commands[0] & 0x7 == GeometryCommand.moveTo, commands[0] >> 3 >= 1 else { return nil }
        return PixelPoint(x: decodeZigZag(commands[1]), y: decodeZigZag(commands[2]))
    }

    /// "Old Airport Road" -> "Old Airport Rd": whole words only, so "Roadside" stays.
    static func abbreviateStreetName(_ name: String) -> String {
        name.split(separator: " ").map { word in streetWordAbbreviations[String(word)] ?? String(word) }.joined(separator: " ")
    }

    /// Keeps the outer ring of each polygon, and only if its first vertex is inside this tile's own square,
    /// so a building straddling a tile seam is kept by exactly one tile.
    private static func decodeBuildingLayer(_ layer: TileLayer, bytes: [UInt8], tile: MapTileKey) throws -> [[GeoPoint]] {
        var buildings: [[GeoPoint]] = []
        for featureRange in layer.featureRanges {
            let feature = try readFeature(bytes: bytes, range: featureRange)
            guard feature.geometryType == polygonType else { continue }
            for ring in try decodeOuterRings(feature.geometryCommands) {
                guard let firstVertex = ring.first,
                      (0...layer.extent).contains(firstVertex.x), (0...layer.extent).contains(firstVertex.y) else { continue }
                buildings.append(ring.map {
                    MapTileGrid.convertToGeoPoint(tile: tile, tileX: Double($0.x), tileY: Double($0.y), extent: layer.extent)
                })
            }
        }
        return buildings
    }

    /// Tiles include a buffer beyond their edges; clipping to the tile's own square keeps a road
    /// near a tile seam from being sent twice (once from each tile).
    private static func decodeClippedLines(_ commands: [UInt32], extent: Int, tile: MapTileKey) throws -> [[GeoPoint]] {
        let tileSquare = (minX: 0.0, minY: 0.0, maxX: Double(extent), maxY: Double(extent))
        var clippedLines: [[GeoPoint]] = []
        for line in try decodeLines(commands) {
            let tilePoints = line.map { SIMD2(Double($0.x), Double($0.y)) }
            for clippedLine in RouteProjector.clipPolyline(tilePoints, toRect: tileSquare) {
                clippedLines.append(clippedLine.map {
                    MapTileGrid.convertToGeoPoint(tile: tile, tileX: $0.x, tileY: $0.y, extent: extent)
                })
            }
        }
        return clippedLines
    }

    /// A tag value as text: strings as they are, integers in decimal (e.g. a POI's `rank`); nil for floats/bools.
    private static func decodeTagValue(bytes: [UInt8], range: Range<Int>) throws -> String? {
        var valueReader = ProtobufReader(bytes: bytes, range: range)
        var tagValue: String?
        while !valueReader.isAtEnd {
            let header = try valueReader.readFieldHeader()
            switch (header.field, header.wireType) {
            case (1, 2): tagValue = try valueReader.readString()
            case (4, 0): tagValue = String(Int64(bitPattern: try valueReader.readVarint()))
            case (5, 0): tagValue = String(try valueReader.readVarint())
            case (6, 0):
                let encoded = try valueReader.readVarint()
                tagValue = String(Int64(bitPattern: encoded >> 1) ^ -Int64(bitPattern: encoded & 1))
            default: try valueReader.skipField(wireType: header.wireType)
            }
        }
        return tagValue
    }

    private static func lookupTagValue(key keyIndex: Int, tags: [UInt32], values: [String?]) -> String? {
        var tagIndex = 0
        while tagIndex + 1 < tags.count {
            if Int(tags[tagIndex]) == keyIndex {
                let valueIndex = Int(tags[tagIndex + 1])
                return valueIndex < values.count ? values[valueIndex] : nil
            }
            tagIndex += 2
        }
        return nil
    }

    /// Decodes MoveTo/LineTo command streams into lines of tile coordinates.
    static func decodeLines(_ commands: [UInt32]) throws -> [[PixelPoint]] {
        var lines: [[PixelPoint]] = []
        var currentLine: [PixelPoint] = []
        var cursorX = 0
        var cursorY = 0
        var index = 0
        while index < commands.count {
            let commandID = commands[index] & 0x7
            let repeatCount = Int(commands[index] >> 3)
            index += 1
            switch commandID {
            case GeometryCommand.moveTo, GeometryCommand.lineTo:
                if commandID == GeometryCommand.moveTo {
                    if currentLine.count >= 2 { lines.append(currentLine) }
                    currentLine = []
                }
                guard index + repeatCount * 2 <= commands.count else { throw VectorTileError.malformedGeometry }
                for _ in 0..<repeatCount {
                    cursorX += decodeZigZag(commands[index])
                    cursorY += decodeZigZag(commands[index + 1])
                    index += 2
                    currentLine.append(PixelPoint(x: cursorX, y: cursorY))
                }
            case GeometryCommand.closePath:
                continue
            default:
                throw VectorTileError.malformedGeometry
            }
        }
        if currentLine.count >= 2 { lines.append(currentLine) }
        return lines
    }

    /// Decodes MoveTo/LineTo/ClosePath streams into closed rings (closing vertex not repeated).
    static func decodePolygonRings(_ commands: [UInt32]) throws -> [[PixelPoint]] {
        var rings: [[PixelPoint]] = []
        var currentRing: [PixelPoint] = []
        var cursorX = 0
        var cursorY = 0
        var index = 0
        while index < commands.count {
            let commandID = commands[index] & 0x7
            let repeatCount = Int(commands[index] >> 3)
            index += 1
            switch commandID {
            case GeometryCommand.moveTo, GeometryCommand.lineTo:
                if commandID == GeometryCommand.moveTo {
                    if currentRing.count >= 3 { rings.append(currentRing) }
                    currentRing = []
                }
                guard index + repeatCount * 2 <= commands.count else { throw VectorTileError.malformedGeometry }
                for _ in 0..<repeatCount {
                    cursorX += decodeZigZag(commands[index])
                    cursorY += decodeZigZag(commands[index + 1])
                    index += 2
                    currentRing.append(PixelPoint(x: cursorX, y: cursorY))
                }
            case GeometryCommand.closePath:
                if currentRing.count >= 3 { rings.append(currentRing) }
                currentRing = []
            default:
                throw VectorTileError.malformedGeometry
            }
        }
        if currentRing.count >= 3 { rings.append(currentRing) }
        return rings
    }

    /// Outer rings only: rings wound the same way as the first ring. Opposite winding marks a hole.
    static func decodeOuterRings(_ commands: [UInt32]) throws -> [[PixelPoint]] {
        let rings = try decodePolygonRings(commands)
        guard let firstRing = rings.first else { return [] }
        let outerSign = calculateSignedArea(of: firstRing).signum()
        return rings.filter { calculateSignedArea(of: $0).signum() == outerSign }
    }

    private static func calculateSignedArea(of ring: [PixelPoint]) -> Int {
        var doubledArea = 0
        for index in ring.indices {
            let next = ring[(index + 1) % ring.count]
            doubledArea += ring[index].x * next.y - next.x * ring[index].y
        }
        return doubledArea
    }

    static func decodeZigZag(_ encoded: UInt32) -> Int {
        Int(Int32(bitPattern: (encoded >> 1) ^ (0 &- (encoded & 1))))
    }
}
