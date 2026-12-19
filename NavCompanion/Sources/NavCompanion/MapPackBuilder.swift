import Foundation

/// Cuts the route's corridor (250 m either side) into 1 km map sections for the ESP32:
/// buildings, roads, labels (street names, places, areas) and the route line, in metres east / north of each
/// section's origin.
enum MapPackBuilder {
    static let corridorHalfWidthMeters = 250.0
    static let sectionLengthMeters = 1000.0
    static let buildingSimplifyMeters = 2.0
    static let minBuildingAreaSquareMeters = 40.0
    static let sizeTargetBytesPerKm = 80_000
    /// Tried in order while a section encodes above its size limit.
    static let simplifyTolerancesMeters = [buildingSimplifyMeters, 4.0, 8.0]
    /// The route line keeps its shape; detail under a metre is lost to the Int16 metre grid anyway.
    static let routeSimplifyMeters = 1.0
    /// A street name repeats this often along its road, so one is on screen wherever the rider is.
    static let roadLabelSpacingMeters = 120.0
    /// Road pieces shorter than this get no name (it would not fit along them).
    static let minRoadLabelPieceMeters = 40.0
    /// Places and areas this close to the route are kept (the screen shows about ±130 m to the sides).
    static let pointCorridorMeters = 150.0
    /// The most prominent (lowest rank) places of interest kept per section; the full list is ~3000 per tile.
    static let maxPoisPerSection = 40
    static let maxAreasPerSection = 8
    /// Slack on the bounding-box pre-filter: candidates are measured from the route start, sections from
    /// their own origin, and the two frames differ slightly in scale.
    private static let prefilterMarginMeters = 20.0

    static func buildSections(route: RoutePath, routeID: UInt32, tileFeatures: [MapTileKey: MapTileFeatures]) -> [MapSection] {
        guard route.points.count >= 2, route.totalDistance > 0, route.totalDistance.isFinite,
              route.points.allSatisfy({ $0.latitude.isFinite && $0.longitude.isFinite }) else { return [] }
        let frameOrigin = route.points[0]
        let orderedFeatures = tileFeatures.keys
            .sorted { ($0.y, $0.x) < ($1.y, $1.x) }
            .compactMap { tileFeatures[$0] }
        let candidates = CorridorCandidates(
            buildings: orderedFeatures.flatMap(\.buildings).compactMap { prepareBuilding($0, frameOrigin: frameOrigin) },
            roads: orderedFeatures.flatMap(\.roads).compactMap {
                prepareLine($0.points, importance: $0.importance, name: "", frameOrigin: frameOrigin)
            },
            namedRoads: orderedFeatures.flatMap(\.namedRoads).compactMap {
                prepareLine($0.points, importance: $0.importance, name: trimName($0.name), frameOrigin: frameOrigin)
            },
            namedPoints: orderedFeatures.flatMap(\.namedPoints).compactMap { named in
                let framePosition = convertToMeters(named.point, origin: frameOrigin)
                guard isFinite(framePosition), !trimName(named.name).isEmpty else { return nil }
                return PointCandidate(named: named, framePosition: framePosition)
            }
        )
        let sectionCount = max(1, Int((route.totalDistance / sectionLengthMeters).rounded(.up)))
        return (0..<sectionCount).map { sectionIndex in
            buildSection(
                route: route,
                routeID: routeID,
                index: sectionIndex,
                count: sectionCount,
                candidates: candidates,
                frameOrigin: frameOrigin
            )
        }
    }

    // MARK: Candidates (all features, measured once from the route start)

    private struct BuildingCandidate {
        let ring: [GeoPoint]
        let centroid: SIMD2<Double>
        let areaSquareMeters: Double
    }

    private struct LineCandidate {
        let points: [GeoPoint]
        let bounds: BoundingBox
        let importance: Int
        let name: String
    }

    private struct CorridorCandidates {
        let buildings: [BuildingCandidate]
        let roads: [LineCandidate]
        let namedRoads: [LineCandidate]
        let namedPoints: [PointCandidate]
    }

    private struct PointCandidate {
        let named: NamedPoint
        /// Metres from the route start, for the bounding-box pre-filter.
        let framePosition: SIMD2<Double>
    }

    private struct BoundingBox {
        var minX: Double
        var minY: Double
        var maxX: Double
        var maxY: Double

        init?(enclosing points: [SIMD2<Double>]) {
            guard let firstPoint = points.first else { return nil }
            minX = firstPoint.x
            minY = firstPoint.y
            maxX = firstPoint.x
            maxY = firstPoint.y
            for point in points.dropFirst() {
                minX = min(minX, point.x)
                minY = min(minY, point.y)
                maxX = max(maxX, point.x)
                maxY = max(maxY, point.y)
            }
        }

        func expand(by margin: Double) -> BoundingBox {
            var grown = self
            grown.minX -= margin
            grown.minY -= margin
            grown.maxX += margin
            grown.maxY += margin
            return grown
        }

        func contains(_ point: SIMD2<Double>) -> Bool {
            point.x >= minX && point.x <= maxX && point.y >= minY && point.y <= maxY
        }

        func intersects(_ other: BoundingBox) -> Bool {
            minX <= other.maxX && other.minX <= maxX && minY <= other.maxY && other.minY <= maxY
        }

        var rect: (minX: Double, minY: Double, maxX: Double, maxY: Double) { (minX, minY, maxX, maxY) }
    }

    /// Skips buildings under the minimum area and any ring with non-finite coordinates.
    private static func prepareBuilding(_ ring: [GeoPoint], frameOrigin: GeoPoint) -> BuildingCandidate? {
        guard ring.count >= 3 else { return nil }
        let ringMeters = ring.map { convertToMeters($0, origin: frameOrigin) }
        guard ringMeters.allSatisfy(isFinite) else { return nil }
        let areaSquareMeters = calculateRingArea(ringMeters)
        guard areaSquareMeters >= minBuildingAreaSquareMeters else { return nil }
        let centroid = ringMeters.reduce(SIMD2<Double>(0, 0), +) / Double(ringMeters.count)
        return BuildingCandidate(ring: ring, centroid: centroid, areaSquareMeters: areaSquareMeters)
    }

    private static func prepareLine(_ points: [GeoPoint], importance: Int, name: String, frameOrigin: GeoPoint) -> LineCandidate? {
        guard points.count >= 2 else { return nil }
        let pointsMeters = points.map { convertToMeters($0, origin: frameOrigin) }
        guard pointsMeters.allSatisfy(isFinite), let bounds = BoundingBox(enclosing: pointsMeters) else { return nil }
        return LineCandidate(points: points, bounds: bounds, importance: importance, name: name)
    }

    // MARK: One section

    /// A section's features in section-local metres, before simplification and rounding.
    private struct SectionGeometry {
        var buildings: [(ring: [SIMD2<Double>], areaSquareMeters: Double)] = []
        var roads: [(roadClass: UInt8, points: [SIMD2<Double>])] = []
        var labels: [SectionLabel] = []
        var route: [LocalPoint] = []
    }

    private static func buildSection(
        route: RoutePath,
        routeID: UInt32,
        index sectionIndex: Int,
        count sectionCount: Int,
        candidates: CorridorCandidates,
        frameOrigin: GeoPoint
    ) -> MapSection {
        // Float32-representable, so a section round-trips exactly through MapSectionCodec.
        let startDistance = Double(Float(Double(sectionIndex) * sectionLengthMeters))
        let endDistance = Double(Float(min(Double(sectionIndex + 1) * sectionLengthMeters, route.totalDistance)))
        let origin = roundToFixedDegrees(route.findPosition(atDistance: startDistance))
        let sliceGeo = route.samplePoints(from: startDistance, length: endDistance - startDistance)
        let sliceLocal = sliceGeo.map { convertToMeters($0, origin: origin) }
        let geometry = collectGeometry(
            sliceLocal: sliceLocal,
            sliceFrame: sliceGeo.map { convertToMeters($0, origin: frameOrigin) },
            origin: origin,
            candidates: candidates
        )

        var section = MapSection(
            routeID: routeID,
            index: UInt16(clamping: sectionIndex),
            count: UInt16(clamping: sectionCount),
            origin: origin,
            startDistance: startDistance,
            endDistance: endDistance,
            buildings: [],
            roads: [],
            labels: geometry.labels,
            route: geometry.route
        )
        let sizeLimitBytes = Int(Double(sizeTargetBytesPerKm) * (endDistance - startDistance) / sectionLengthMeters)
        var simplifiedBuildings: [(points: [LocalPoint], areaSquareMeters: Double)] = []
        for tolerance in simplifyTolerancesMeters {
            simplifiedBuildings = geometry.buildings.compactMap { building in
                simplifyRing(building.ring, tolerance: tolerance).map { (points: $0, areaSquareMeters: building.areaSquareMeters) }
            }
            section.buildings = simplifiedBuildings.map(\.points)
            section.roads = geometry.roads.compactMap { road in
                let points = convertToLocalPoints(RouteProjector.simplifyPolyline(road.points, tolerance: tolerance))
                return points.count >= 2 ? SectionRoad(roadClass: road.roadClass, points: points) : nil
            }
            if MapSectionCodec.encodeSection(section).count <= sizeLimitBytes { return section }
        }
        section.buildings = dropSmallestBuildings(simplifiedBuildings, toFit: sizeLimitBytes, in: section)
        return section
    }

    private static func collectGeometry(
        sliceLocal: [SIMD2<Double>],
        sliceFrame: [SIMD2<Double>],
        origin: GeoPoint,
        candidates: CorridorCandidates
    ) -> SectionGeometry {
        var geometry = SectionGeometry()
        geometry.route = convertToLocalPoints(RouteProjector.simplifyPolyline(sliceLocal, tolerance: routeSimplifyMeters))
        guard sliceLocal.count >= 2, sliceLocal.allSatisfy(isFinite),
              let sliceFrameBounds = BoundingBox(enclosing: sliceFrame),
              let sliceLocalBounds = BoundingBox(enclosing: sliceLocal) else { return geometry }
        let prefilterBounds = sliceFrameBounds.expand(by: corridorHalfWidthMeters + prefilterMarginMeters)
        let corridorBounds = sliceLocalBounds.expand(by: corridorHalfWidthMeters)

        for building in candidates.buildings where prefilterBounds.contains(building.centroid) {
            let ringLocal = building.ring.map { convertToMeters($0, origin: origin) }
            let centroidLocal = ringLocal.reduce(SIMD2<Double>(0, 0), +) / Double(ringLocal.count)
            guard RouteProjector.calculateDistanceToPolyline(centroidLocal, polyline: sliceLocal) <= corridorHalfWidthMeters else { continue }
            geometry.buildings.append((ring: ringLocal, areaSquareMeters: building.areaSquareMeters))
        }

        for road in candidates.roads where prefilterBounds.intersects(road.bounds) {
            let roadClass: UInt8 = road.importance <= 2 ? 0 : 1
            for piece in findCorridorPieces(road, origin: origin, corridorBounds: corridorBounds, sliceLocal: sliceLocal) {
                geometry.roads.append((roadClass: roadClass, points: piece))
            }
        }

        for namedRoad in candidates.namedRoads where prefilterBounds.intersects(namedRoad.bounds) && !namedRoad.name.isEmpty {
            for piece in findCorridorPieces(namedRoad, origin: origin, corridorBounds: corridorBounds, sliceLocal: sliceLocal) {
                geometry.labels += buildRoadLabels(name: namedRoad.name, piece: piece, sliceLocal: sliceLocal)
            }
        }
        geometry.labels += collectPointLabels(candidates.namedPoints, origin: origin, prefilterBounds: prefilterBounds,
                                              sliceLocal: sliceLocal)
        return geometry
    }

    /// The line clipped to the corridor's bounding box, keeping pieces that pass within the corridor anywhere along
    /// them (clipping puts their ends on the box edge, outside the corridor).
    private static func findCorridorPieces(
        _ line: LineCandidate,
        origin: GeoPoint,
        corridorBounds: BoundingBox,
        sliceLocal: [SIMD2<Double>]
    ) -> [[SIMD2<Double>]] {
        let lineLocal = line.points.map { convertToMeters($0, origin: origin) }
        return RouteProjector.clipPolyline(lineLocal, toRect: corridorBounds.rect).filter { piece in
            RouteProjector.isPolyline(piece, within: corridorHalfWidthMeters, of: sliceLocal)
        }
    }

    /// The street name every `roadLabelSpacingMeters` along the piece (once, at its middle, if it is shorter),
    /// each tilted to the road's own direction there, folded into -90...90. Anchors outside the corridor are dropped.
    private static func buildRoadLabels(name: String, piece: [SIMD2<Double>], sliceLocal: [SIMD2<Double>]) -> [SectionLabel] {
        let length = RouteProjector.calculatePolylineLength(piece)
        guard length >= minRoadLabelPieceMeters else { return [] }
        let anchorDistances = length < roadLabelSpacingMeters
            ? [length / 2]
            : Array(stride(from: roadLabelSpacingMeters / 2, to: length, by: roadLabelSpacingMeters))
        return anchorDistances.compactMap { distance in
            guard let place = findPlaceAlong(piece, distance: distance),
                  RouteProjector.calculateDistanceToPolyline(place.point, polyline: sliceLocal) <= corridorHalfWidthMeters,
                  let anchor = convertToLocalPoints([place.point]).first else { return nil }
            var bearingDegrees = atan2(place.direction.x, place.direction.y) * 180 / .pi
            if bearingDegrees > 90 { bearingDegrees -= 180 }
            if bearingDegrees < -90 { bearingDegrees += 180 }
            guard bearingDegrees.isFinite else { return nil }
            return SectionLabel(kind: .road, anchor: anchor, angleDegrees: Int8(clamping: Int(bearingDegrees.rounded())), name: name)
        }
    }

    /// The point `distance` metres along the polyline and the direction of the segment it lies on.
    private static func findPlaceAlong(
        _ polyline: [SIMD2<Double>], distance: Double
    ) -> (point: SIMD2<Double>, direction: SIMD2<Double>)? {
        var remaining = distance
        for (start, end) in zip(polyline, polyline.dropFirst()) {
            let segmentLength = (((end - start) * (end - start)).sum()).squareRoot()
            if segmentLength > 0, remaining <= segmentLength {
                return (start + (end - start) * (remaining / segmentLength), end - start)
            }
            remaining -= segmentLength
        }
        return nil
    }

    /// Places of interest and areas near the route: the most prominent ones (lowest rank) per kind, capped.
    private static func collectPointLabels(
        _ namedPoints: [PointCandidate], origin: GeoPoint, prefilterBounds: BoundingBox, sliceLocal: [SIMD2<Double>]
    ) -> [SectionLabel] {
        var nearbyPoints: [(named: NamedPoint, anchor: LocalPoint)] = []
        for candidate in namedPoints where prefilterBounds.contains(candidate.framePosition) {
            let local = convertToMeters(candidate.named.point, origin: origin)
            guard RouteProjector.calculateDistanceToPolyline(local, polyline: sliceLocal) <= pointCorridorMeters,
                  let anchor = convertToLocalPoints([local]).first else { continue }
            nearbyPoints.append((named: candidate.named, anchor: anchor))
        }
        nearbyPoints.sort { ($0.named.rank, $0.named.name) < ($1.named.rank, $1.named.name) }
        let pois = nearbyPoints.filter { $0.named.kind == .poi }.prefix(maxPoisPerSection)
        let areas = nearbyPoints.filter { $0.named.kind == .area }.prefix(maxAreasPerSection)
        return (pois + areas).map { nearby in
            SectionLabel(kind: nearby.named.kind, anchor: nearby.anchor, angleDegrees: 0, name: trimName(nearby.named.name))
        }
    }

    // MARK: Size limit

    /// Drops the fewest smallest-area buildings that bring the section under `sizeLimitBytes`
    /// (all of them if even an empty building list does not fit). Kept buildings stay in their original order.
    private static func dropSmallestBuildings(
        _ buildings: [(points: [LocalPoint], areaSquareMeters: Double)],
        toFit sizeLimitBytes: Int,
        in section: MapSection
    ) -> [[LocalPoint]] {
        let indexesBySize = buildings.indices.sorted { buildings[$0].areaSquareMeters < buildings[$1].areaSquareMeters }
        func buildKeptBuildings(droppingCount dropCount: Int) -> [[LocalPoint]] {
            let droppedIndexes = Set(indexesBySize.prefix(dropCount))
            return buildings.indices.filter { !droppedIndexes.contains($0) }.map { buildings[$0].points }
        }
        // Encoded size shrinks monotonically as more buildings are dropped, so binary-search the drop count.
        var low = 0
        var high = buildings.count
        while low < high {
            let middle = (low + high) / 2
            var trial = section
            trial.buildings = buildKeptBuildings(droppingCount: middle)
            if MapSectionCodec.encodeSection(trial).count <= sizeLimitBytes {
                high = middle
            } else {
                low = middle + 1
            }
        }
        return buildKeptBuildings(droppingCount: low)
    }

    // MARK: Geometry helpers

    private static func convertToMeters(_ point: GeoPoint, origin: GeoPoint) -> SIMD2<Double> {
        let offset = GeoMath.calculateLocalOffset(of: point, from: origin)
        return SIMD2(offset.east, offset.north)
    }

    private static func isFinite(_ point: SIMD2<Double>) -> Bool {
        point.x.isFinite && point.y.isFinite
    }

    /// Shoelace area of an open ring (closing vertex not repeated), in square metres.
    private static func calculateRingArea(_ ring: [SIMD2<Double>]) -> Double {
        var doubledArea = 0.0
        for index in ring.indices {
            let next = ring[(index + 1) % ring.count]
            doubledArea += ring[index].x * next.y - next.x * ring[index].y
        }
        return abs(doubledArea) / 2
    }

    /// Douglas–Peucker on the closed ring; nil when fewer than three distinct points survive.
    private static func simplifyRing(_ ring: [SIMD2<Double>], tolerance: Double) -> [LocalPoint]? {
        guard let firstPoint = ring.first else { return nil }
        var ringPoints = convertToLocalPoints(RouteProjector.simplifyPolyline(ring + [firstPoint], tolerance: tolerance))
        if ringPoints.count > 1, ringPoints.first == ringPoints.last { ringPoints.removeLast() }
        return ringPoints.count >= 3 ? ringPoints : nil
    }

    /// Rounds to the metre grid, skipping non-finite points and consecutive duplicates.
    private static func convertToLocalPoints(_ points: [SIMD2<Double>]) -> [LocalPoint] {
        var localPoints: [LocalPoint] = []
        localPoints.reserveCapacity(points.count)
        for point in points where isFinite(point) {
            let localPoint = LocalPoint(
                x: Int16(clamping: Int(max(min(point.x.rounded(), 32_767), -32_768))),
                y: Int16(clamping: Int(max(min(point.y.rounded(), 32_767), -32_768)))
            )
            if localPoint != localPoints.last { localPoints.append(localPoint) }
        }
        return localPoints
    }

    /// The origin travels as degrees x 1e7; rounding it here keeps local coordinates consistent after decoding.
    private static func roundToFixedDegrees(_ point: GeoPoint) -> GeoPoint {
        GeoPoint(
            latitude: (point.latitude * MapSectionCodec.degreeScale).rounded() / MapSectionCodec.degreeScale,
            longitude: (point.longitude * MapSectionCodec.degreeScale).rounded() / MapSectionCodec.degreeScale
        )
    }

    private static func trimName(_ name: String) -> String {
        name.trimmingCharacters(in: .whitespacesAndNewlines)
    }
}
