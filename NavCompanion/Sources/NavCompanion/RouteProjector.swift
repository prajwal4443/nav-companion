import Foundation

enum GeoMath {
    static let earthRadiusMeters = 6_371_000.0

    static func calculateDistanceMeters(from start: GeoPoint, to end: GeoPoint) -> Double {
        let startLatitude = start.latitude * .pi / 180
        let endLatitude = end.latitude * .pi / 180
        let latitudeDelta = endLatitude - startLatitude
        let longitudeDelta = (end.longitude - start.longitude) * .pi / 180
        let haversine = sin(latitudeDelta / 2) * sin(latitudeDelta / 2)
            + cos(startLatitude) * cos(endLatitude) * sin(longitudeDelta / 2) * sin(longitudeDelta / 2)
        return 2 * earthRadiusMeters * asin(min(1, sqrt(haversine)))
    }

    /// Initial bearing in degrees clockwise from north, 0..<360.
    static func calculateBearingDegrees(from start: GeoPoint, to end: GeoPoint) -> Double {
        let startLatitude = start.latitude * .pi / 180
        let endLatitude = end.latitude * .pi / 180
        let longitudeDelta = (end.longitude - start.longitude) * .pi / 180
        let y = sin(longitudeDelta) * cos(endLatitude)
        let x = cos(startLatitude) * sin(endLatitude) - sin(startLatitude) * cos(endLatitude) * cos(longitudeDelta)
        return normalizeBearing(atan2(y, x) * 180 / .pi)
    }

    /// Wraps any angle into 0..<360.
    static func normalizeBearing(_ degrees: Double) -> Double {
        let wrapped = degrees.truncatingRemainder(dividingBy: 360)
        return wrapped < 0 ? wrapped + 360 : wrapped
    }

    /// Wraps an angle difference into -180...180 (positive = clockwise).
    static func normalizeAngleDelta(_ degrees: Double) -> Double {
        let wrapped = normalizeBearing(degrees)
        return wrapped > 180 ? wrapped - 360 : wrapped
    }

    /// East/north offset in metres of `point` from `origin` (equirectangular; accurate over a few km).
    static func calculateLocalOffset(of point: GeoPoint, from origin: GeoPoint) -> (east: Double, north: Double) {
        let metersPerDegree = .pi * earthRadiusMeters / 180
        let east = (point.longitude - origin.longitude) * metersPerDegree * cos(origin.latitude * .pi / 180)
        let north = (point.latitude - origin.latitude) * metersPerDegree
        return (east, north)
    }

    static func interpolatePoint(from start: GeoPoint, to end: GeoPoint, fraction: Double) -> GeoPoint {
        GeoPoint(
            latitude: start.latitude + (end.latitude - start.latitude) * fraction,
            longitude: start.longitude + (end.longitude - start.longitude) * fraction
        )
    }

    /// Moves `current` toward `target` by `weight` (0...1) along the shorter way round the circle.
    static func blendBearings(from current: Double?, toward target: Double, weight: Double) -> Double {
        guard let current else { return normalizeBearing(target) }
        return normalizeBearing(current + normalizeAngleDelta(target - current) * weight)
    }

    /// The point `distanceMeters` away from `start` in direction `bearingDegrees` (fine for short distances).
    static func offsetPoint(_ start: GeoPoint, bearingDegrees: Double, distanceMeters: Double) -> GeoPoint {
        let metersPerDegree = Double.pi * earthRadiusMeters / 180
        let bearingRadians = bearingDegrees * .pi / 180
        return GeoPoint(
            latitude: start.latitude + cos(bearingRadians) * distanceMeters / metersPerDegree,
            longitude: start.longitude
                + sin(bearingRadians) * distanceMeters / (metersPerDegree * max(cos(start.latitude * .pi / 180), 0.01))
        )
    }

    /// Index of the point nearest to `target`, scanning forward from `startIndex`.
    static func findNearestIndex(of target: GeoPoint, in points: [GeoPoint], startingAt startIndex: Int) -> Int {
        var bestIndex = min(max(startIndex, 0), max(points.count - 1, 0))
        var bestDistance = Double.infinity
        for index in bestIndex..<points.count {
            let distance = calculateDistanceMeters(from: points[index], to: target)
            if distance < bestDistance {
                bestDistance = distance
                bestIndex = index
            }
            if distance < 0.5 { break }
        }
        return bestIndex
    }
}

/// The rider's position matched onto the route polyline.
struct RouteSnap: Sendable {
    let distanceAlongRoute: Double
    let offRouteMeters: Double
    let segmentIndex: Int
}

extension RoutePath {
    init(points: [GeoPoint], markers: [ManeuverMarker]) {
        var cumulativeDistances: [Double] = []
        cumulativeDistances.reserveCapacity(points.count)
        var runningDistance = 0.0
        for (index, point) in points.enumerated() {
            if index > 0 {
                runningDistance += GeoMath.calculateDistanceMeters(from: points[index - 1], to: point)
            }
            cumulativeDistances.append(runningDistance)
        }
        let geometryOnly = RoutePath(points: points, cumulativeDistances: cumulativeDistances, maneuvers: [])
        self.init(
            points: points,
            cumulativeDistances: cumulativeDistances,
            maneuvers: geometryOnly.buildManeuvers(from: markers)
        )
    }

    /// Takes the text after "onto"/"on"/"toward" ("Turn left onto MG Road" -> "MG Road"), max 24 chars.
    static func shortenInstruction(_ instruction: String) -> String {
        let trimmedInstruction = instruction.trimmingCharacters(in: .whitespacesAndNewlines)
        for keyword in [" onto ", " toward ", " towards ", " on "] {
            if let keywordRange = trimmedInstruction.range(of: keyword, options: .caseInsensitive) {
                let streetName = trimmedInstruction[keywordRange.upperBound...].trimmingCharacters(in: .whitespaces)
                if !streetName.isEmpty {
                    return String(streetName.prefix(NavPacketCodec.maxStreetLength))
                }
            }
        }
        return String(trimmedInstruction.prefix(NavPacketCodec.maxStreetLength))
    }

    func buildManeuvers(from markers: [ManeuverMarker]) -> [RouteManeuver] {
        guard points.count > 1 else { return [] }
        let lastIndex = points.count - 1
        var maneuvers: [RouteManeuver] = []
        for marker in markers where marker.vertexIndex > 0 {
            let vertexIndex = min(marker.vertexIndex, lastIndex)
            let distance = cumulativeDistances[vertexIndex]
            let turn: TurnCode = vertexIndex >= lastIndex
                ? .finish
                : classifyTurn(atDistance: distance, instruction: marker.instruction)
            maneuvers.append(RouteManeuver(
                distanceAlongRoute: distance,
                turn: turn,
                label: Self.shortenInstruction(marker.instruction)
            ))
        }
        if maneuvers.last?.turn != .finish {
            maneuvers.append(RouteManeuver(distanceAlongRoute: totalDistance, turn: .finish, label: "Destination"))
        }
        return maneuvers.sorted { $0.distanceAlongRoute < $1.distanceAlongRoute }
    }

    /// Compares the heading 25 m before the maneuver with the heading 25 m after it.
    func classifyTurn(atDistance distance: Double, instruction: String) -> TurnCode {
        if instruction.range(of: "u-turn", options: .caseInsensitive) != nil { return .uTurn }
        let approachMeters = 25.0
        let before = findPosition(atDistance: distance - approachMeters)
        let at = findPosition(atDistance: distance)
        let after = findPosition(atDistance: distance + approachMeters)
        guard GeoMath.calculateDistanceMeters(from: before, to: at) > 1,
              GeoMath.calculateDistanceMeters(from: at, to: after) > 1 else { return .straight }
        let incomingBearing = GeoMath.calculateBearingDegrees(from: before, to: at)
        let outgoingBearing = GeoMath.calculateBearingDegrees(from: at, to: after)
        return TurnCode.classify(angleDelta: GeoMath.normalizeAngleDelta(outgoingBearing - incomingBearing))
    }

    /// Index of the segment (points[i] -> points[i+1]) that contains `distance`.
    func findSegmentIndex(containing distance: Double) -> Int {
        var low = 0
        var high = points.count - 1
        while low < high {
            let middle = (low + high + 1) / 2
            if cumulativeDistances[middle] <= distance {
                low = middle
            } else {
                high = middle - 1
            }
        }
        return min(low, max(points.count - 2, 0))
    }

    func findPosition(atDistance distance: Double) -> GeoPoint {
        guard let firstPoint = points.first else { return GeoPoint(latitude: 0, longitude: 0) }
        guard points.count > 1 else { return firstPoint }
        let clampedDistance = min(max(distance, 0), totalDistance)
        let segmentIndex = findSegmentIndex(containing: clampedDistance)
        let segmentStart = cumulativeDistances[segmentIndex]
        let segmentLength = cumulativeDistances[segmentIndex + 1] - segmentStart
        let fraction = segmentLength > 0 ? (clampedDistance - segmentStart) / segmentLength : 0
        return GeoMath.interpolatePoint(from: points[segmentIndex], to: points[segmentIndex + 1], fraction: fraction)
    }

    /// Direction of the road at `distance`, measured over the next `lookaheadMeters`.
    func calculateBearing(atDistance distance: Double, lookaheadMeters: Double = 20) -> Double {
        guard totalDistance > 0 else { return 0 }
        var startDistance = max(distance, 0)
        var endDistance = startDistance + lookaheadMeters
        if endDistance > totalDistance {
            endDistance = totalDistance
            startDistance = max(0, totalDistance - lookaheadMeters)
        }
        return GeoMath.calculateBearingDegrees(
            from: findPosition(atDistance: startDistance),
            to: findPosition(atDistance: endDistance)
        )
    }

    /// Matches `position` to the nearest point on the route. Searches near `hintSegment` first
    /// (so overlapping roads don't make the rider jump), then the whole route if that fails.
    func snapPosition(_ position: GeoPoint, nearSegment hintSegment: Int?, offRouteThresholdMeters: Double = 40) -> RouteSnap? {
        guard points.count > 1 else { return nil }
        let lastSegment = points.count - 2
        if let hintSegment {
            let windowStart = max(0, hintSegment - 20)
            let windowEnd = min(lastSegment, hintSegment + 400)
            if windowStart <= windowEnd {
                let windowSnap = snapPosition(position, segments: windowStart...windowEnd)
                if windowSnap.offRouteMeters <= offRouteThresholdMeters { return windowSnap }
            }
        }
        return snapPosition(position, segments: 0...lastSegment)
    }

    private func snapPosition(_ position: GeoPoint, segments: ClosedRange<Int>) -> RouteSnap {
        var bestSnap = RouteSnap(distanceAlongRoute: 0, offRouteMeters: .infinity, segmentIndex: segments.lowerBound)
        for segmentIndex in segments {
            let start = GeoMath.calculateLocalOffset(of: points[segmentIndex], from: position)
            let end = GeoMath.calculateLocalOffset(of: points[segmentIndex + 1], from: position)
            let deltaEast = end.east - start.east
            let deltaNorth = end.north - start.north
            let lengthSquared = deltaEast * deltaEast + deltaNorth * deltaNorth
            let fraction = lengthSquared > 0
                ? min(max(-(start.east * deltaEast + start.north * deltaNorth) / lengthSquared, 0), 1)
                : 0
            let closestEast = start.east + deltaEast * fraction
            let closestNorth = start.north + deltaNorth * fraction
            let offRouteMeters = (closestEast * closestEast + closestNorth * closestNorth).squareRoot()
            if offRouteMeters < bestSnap.offRouteMeters {
                let segmentLength = cumulativeDistances[segmentIndex + 1] - cumulativeDistances[segmentIndex]
                bestSnap = RouteSnap(
                    distanceAlongRoute: cumulativeDistances[segmentIndex] + segmentLength * fraction,
                    offRouteMeters: offRouteMeters,
                    segmentIndex: segmentIndex
                )
            }
        }
        return bestSnap
    }

    /// Route geometry from `startDistance` to `startDistance + length`: interpolated ends plus every vertex between.
    func samplePoints(from startDistance: Double, length: Double) -> [GeoPoint] {
        guard points.count > 1 else { return points }
        let clampedStart = min(max(startDistance, 0), totalDistance)
        let endDistance = min(clampedStart + length, totalDistance)
        var samples = [findPosition(atDistance: clampedStart)]
        var vertexIndex = findSegmentIndex(containing: clampedStart) + 1
        while vertexIndex < points.count, cumulativeDistances[vertexIndex] < endDistance {
            if cumulativeDistances[vertexIndex] > clampedStart {
                samples.append(points[vertexIndex])
            }
            vertexIndex += 1
        }
        if endDistance > clampedStart {
            samples.append(findPosition(atDistance: endDistance))
        }
        return samples
    }

    /// The maneuver after `maneuver`, or nil when `maneuver` is the finish.
    func findManeuver(after maneuver: RouteManeuver) -> RouteManeuver? {
        maneuvers.first { $0.distanceAlongRoute > maneuver.distanceAlongRoute + 1 }
    }

    /// The next maneuver ahead of `distance`; the finish once all turns are passed.
    func findNextManeuver(after distance: Double) -> RouteManeuver? {
        maneuvers.first { $0.distanceAlongRoute > distance + 1 } ?? maneuvers.last
    }
}

/// Projects the road ahead into heading-up screen pixels for the ESP32.
struct RouteProjector {
    let profile: DisplayProfile
    var lookaheadMeters = 300.0
    var maxPoints = 20
    var simplifyTolerancePixels = 1.0
    /// Keeps coordinates (and so packet size) bounded when the rider is far off-route.
    var coordinateLimit = 999

    /// Pixels per metre such that the full look-ahead fits between the rider arrow and the top of the map area.
    var pixelsPerMeter: Double {
        Double(profile.riderPixel.y - profile.mapTop - 4) / lookaheadMeters
    }

    func buildFrame(
        route: RoutePath,
        distanceAlongRoute: Double,
        riderPosition: GeoPoint,
        headingDegrees: Double,
        speedKmh: Double,
        now: Date,
        nearbyRoads: [NearbyRoad] = [],
        remainingSeconds: TimeInterval? = nil,
        calendar: Calendar = .current
    ) -> NavFrame {
        let nextManeuver = route.findNextManeuver(after: distanceAlongRoute)
        let distanceToTurn = nextManeuver.map { max(0, $0.distanceAlongRoute - distanceAlongRoute) } ?? 0
        let roadPixels = projectRoad(
            on: route,
            fromDistance: distanceAlongRoute,
            riderPosition: riderPosition,
            headingDegrees: headingDegrees
        )
        let nearbyRoadPixels = projectNearbyRoads(
            nearbyRoads,
            riderPosition: riderPosition,
            headingDegrees: headingDegrees,
            routePixels: roadPixels
        )
        let timeParts = calendar.dateComponents([.hour, .minute], from: now)
        return NavFrame(
            time: String(format: "%02d:%02d", timeParts.hour ?? 0, timeParts.minute ?? 0),
            speedKmh: Int(max(speedKmh, 0).rounded()),
            distanceToTurnMeters: Int(distanceToTurn.rounded()),
            turn: nextManeuver?.turn ?? .finish,
            street: String((nextManeuver?.label ?? "").prefix(NavPacketCodec.maxStreetLength)),
            points: roadPixels.map { [$0.x, $0.y] },
            nearbyRoads: nearbyRoadPixels.isEmpty ? nil : nearbyRoadPixels.map { road in road.map { [$0.x, $0.y] } },
            remainingSeconds: remainingSeconds.map { Int(max($0, 0).rounded()) },
            remainingMeters: Int(max(route.totalDistance - distanceAlongRoute, 0).rounded()),
            followingTurn: nextManeuver?.turn == .finish ? nil : nextManeuver.flatMap { route.findManeuver(after: $0) }?.turn,
            mode: .px
        )
    }

    func projectRoad(
        on route: RoutePath,
        fromDistance distanceAlongRoute: Double,
        riderPosition: GeoPoint,
        headingDegrees: Double
    ) -> [PixelPoint] {
        let roadAhead = route.samplePoints(from: distanceAlongRoute, length: lookaheadMeters)
        let screenPoints = roadAhead.map {
            projectPoint($0, riderPosition: riderPosition, headingDegrees: headingDegrees)
        }
        let simplifiedPoints = Self.simplifyPolyline(screenPoints, tolerance: simplifyTolerancePixels)
        var pixels: [PixelPoint] = []
        for point in simplifiedPoints {
            let pixel = PixelPoint(
                x: min(max(Int(point.x.rounded()), -coordinateLimit), coordinateLimit),
                y: min(max(Int(point.y.rounded()), -coordinateLimit), coordinateLimit)
            )
            if pixels.last != pixel {
                pixels.append(pixel)
            }
        }
        return Self.downsample(pixels, toAtMost: maxPoints)
    }

    /// Rotates the world by -heading so the direction of travel points straight up from the rider arrow.
    func projectPoint(_ point: GeoPoint, riderPosition: GeoPoint, headingDegrees: Double) -> SIMD2<Double> {
        let offset = GeoMath.calculateLocalOffset(of: point, from: riderPosition)
        let headingRadians = headingDegrees * .pi / 180
        let forwardMeters = offset.east * sin(headingRadians) + offset.north * cos(headingRadians)
        let rightMeters = offset.east * cos(headingRadians) - offset.north * sin(headingRadians)
        let rider = profile.riderPixel
        return SIMD2(
            Double(rider.x) + rightMeters * pixelsPerMeter,
            Double(rider.y) - forwardMeters * pixelsPerMeter
        )
    }

    /// Douglas–Peucker simplification in screen space.
    static func simplifyPolyline(_ points: [SIMD2<Double>], tolerance: Double) -> [SIMD2<Double>] {
        guard points.count > 2 else { return points }
        var keepFlags = [Bool](repeating: false, count: points.count)
        keepFlags[0] = true
        keepFlags[points.count - 1] = true
        var pendingRanges = [(start: 0, end: points.count - 1)]
        while let range = pendingRanges.popLast() {
            guard range.end > range.start + 1 else { continue }
            var farthestIndex = range.start
            var farthestDistance = 0.0
            for index in (range.start + 1)..<range.end {
                let distance = calculateDistanceToSegment(
                    points[index], segmentStart: points[range.start], segmentEnd: points[range.end]
                )
                if distance > farthestDistance {
                    farthestDistance = distance
                    farthestIndex = index
                }
            }
            if farthestDistance > tolerance {
                keepFlags[farthestIndex] = true
                pendingRanges.append((range.start, farthestIndex))
                pendingRanges.append((farthestIndex, range.end))
            }
        }
        return points.indices.filter { keepFlags[$0] }.map { points[$0] }
    }

    static func calculateDistanceToSegment(
        _ point: SIMD2<Double>, segmentStart: SIMD2<Double>, segmentEnd: SIMD2<Double>
    ) -> Double {
        let segment = segmentEnd - segmentStart
        let lengthSquared = (segment * segment).sum()
        guard lengthSquared > 0 else { return ((point - segmentStart) * (point - segmentStart)).sum().squareRoot() }
        let fraction = min(max(((point - segmentStart) * segment).sum() / lengthSquared, 0), 1)
        let closest = segmentStart + segment * fraction
        return ((point - closest) * (point - closest)).sum().squareRoot()
    }

    /// Evenly picks at most `limit` points, always keeping the first and last.
    static func downsample(_ pixels: [PixelPoint], toAtMost limit: Int) -> [PixelPoint] {
        guard pixels.count > limit, limit >= 2 else { return pixels }
        let lastIndex = pixels.count - 1
        return (0..<limit).map { slot in
            pixels[Int((Double(slot) * Double(lastIndex) / Double(limit - 1)).rounded())]
        }
    }
}

// MARK: - Nearby roads

extension RouteProjector {
    /// Most roads offered to the packet encoder per frame (it keeps as many as fit in the byte budget).
    static let maxNearbyRoadCandidates = 40
    /// Road pieces shorter than this on screen are not worth their bytes.
    static let minimumRoadPieceLengthPixels = 8.0
    /// A road piece whose points all lie this close to the route is the route itself; skip it.
    static let routeOverlapTolerancePixels = 4.0
    /// Overlaps shorter than this are crossings (kept); longer ones are the road running along the route (cut).
    static let minimumOverlapToRemovePixels = 12.0

    /// Heading-up pixel polylines for nearby roads, clipped to the map area, most important and closest first.
    func projectNearbyRoads(
        _ roads: [NearbyRoad],
        riderPosition: GeoPoint,
        headingDegrees: Double,
        routePixels: [PixelPoint]
    ) -> [[PixelPoint]] {
        let clipRect = (
            minX: -1.0, minY: Double(profile.mapTop) - 1,
            maxX: Double(profile.width), maxY: Double(profile.mapBottom)
        )
        // Anything farther than the screen diagonal (in metres) cannot be visible.
        let visibleRadiusMeters = Double(max(profile.width, profile.height)) / pixelsPerMeter
        let routeLine = routePixels.map { SIMD2(Double($0.x), Double($0.y)) }
        let rider = SIMD2(Double(profile.riderPixel.x), Double(profile.riderPixel.y))

        var rankedPieces: [(importance: Int, distanceToRider: Double, pixels: [PixelPoint])] = []
        for road in roads {
            let isNearby = road.points.contains { point in
                let offset = GeoMath.calculateLocalOffset(of: point, from: riderPosition)
                return abs(offset.east) < visibleRadiusMeters && abs(offset.north) < visibleRadiusMeters
            }
            guard isNearby else { continue }
            let screenPoints = road.points.map {
                projectPoint($0, riderPosition: riderPosition, headingDegrees: headingDegrees)
            }
            let visiblePieces = Self.clipPolyline(screenPoints, toRect: clipRect).flatMap {
                Self.removeOverlap($0, with: routeLine, tolerance: Self.routeOverlapTolerancePixels)
            }
            for piece in visiblePieces {
                guard Self.calculatePolylineLength(piece) >= Self.minimumRoadPieceLengthPixels else { continue }
                var pixels: [PixelPoint] = []
                for point in Self.simplifyPolyline(piece, tolerance: 1.5) {
                    let pixel = PixelPoint(x: Int(point.x.rounded()), y: Int(point.y.rounded()))
                    if pixels.last != pixel { pixels.append(pixel) }
                }
                guard pixels.count >= 2 else { continue }
                let distanceToRider = piece.map { ((($0 - rider) * ($0 - rider)).sum()).squareRoot() }.min() ?? .infinity
                rankedPieces.append((road.importance, distanceToRider, pixels))
            }
        }
        rankedPieces.sort {
            $0.importance != $1.importance ? $0.importance < $1.importance : $0.distanceToRider < $1.distanceToRider
        }
        return rankedPieces.prefix(Self.maxNearbyRoadCandidates).map(\.pixels)
    }

    /// Liang–Barsky clipping of each segment; returns the visible runs of the polyline.
    static func clipPolyline(
        _ points: [SIMD2<Double>],
        toRect rect: (minX: Double, minY: Double, maxX: Double, maxY: Double)
    ) -> [[SIMD2<Double>]] {
        var pieces: [[SIMD2<Double>]] = []
        var currentPiece: [SIMD2<Double>] = []
        for index in points.indices.dropLast() {
            let start = points[index]
            let end = points[index + 1]
            guard let (enterFraction, exitFraction) = clipSegment(from: start, to: end, toRect: rect) else {
                if currentPiece.count >= 2 { pieces.append(currentPiece) }
                currentPiece = []
                continue
            }
            let delta = end - start
            if currentPiece.isEmpty {
                currentPiece = [start + delta * enterFraction]
            }
            currentPiece.append(start + delta * exitFraction)
            if exitFraction < 1 {
                pieces.append(currentPiece)
                currentPiece = []
            }
        }
        if currentPiece.count >= 2 { pieces.append(currentPiece) }
        return pieces
    }

    static func clipSegment(
        from start: SIMD2<Double>,
        to end: SIMD2<Double>,
        toRect rect: (minX: Double, minY: Double, maxX: Double, maxY: Double)
    ) -> (Double, Double)? {
        let delta = end - start
        var enterFraction = 0.0
        var exitFraction = 1.0
        let edgeTests = [
            (-delta.x, start.x - rect.minX),
            (delta.x, rect.maxX - start.x),
            (-delta.y, start.y - rect.minY),
            (delta.y, rect.maxY - start.y),
        ]
        for (direction, distanceInside) in edgeTests {
            if direction == 0 {
                if distanceInside < 0 { return nil }
                continue
            }
            let fraction = distanceInside / direction
            if direction < 0 {
                enterFraction = max(enterFraction, fraction)
            } else {
                exitFraction = min(exitFraction, fraction)
            }
            if enterFraction > exitFraction { return nil }
        }
        return (enterFraction, exitFraction)
    }

    /// Cuts out the parts of `piece` lying within `tolerance` of `line` (e.g. the route itself) and
    /// returns the remaining runs. The piece is resampled every ~2 px so partial overlaps are cut precisely.
    static func removeOverlap(
        _ piece: [SIMD2<Double>],
        with line: [SIMD2<Double>],
        tolerance: Double
    ) -> [[SIMD2<Double>]] {
        guard line.count >= 2 else { return [piece] }
        var densePoints: [SIMD2<Double>] = piece.isEmpty ? [] : [piece[0]]
        for (start, end) in zip(piece, piece.dropFirst()) {
            let length = (((end - start) * (end - start)).sum()).squareRoot()
            let stepCount = max(1, Int((length / 2).rounded(.up)))
            for step in 1...stepCount {
                densePoints.append(start + (end - start) * (Double(step) / Double(stepCount)))
            }
        }
        var keepFlags = densePoints.map { calculateDistanceToPolyline($0, polyline: line) > tolerance }
        // A short overlap is a road crossing the line, not running along it: keep crossings intact.
        var index = 0
        while index < keepFlags.count {
            guard !keepFlags[index] else {
                index += 1
                continue
            }
            let overlapStart = index
            while index < keepFlags.count, !keepFlags[index] { index += 1 }
            let overlapLengthPixels = Double(index - overlapStart) * 2
            if overlapLengthPixels < minimumOverlapToRemovePixels {
                for crossingIndex in overlapStart..<index { keepFlags[crossingIndex] = true }
            }
        }
        var runs: [[SIMD2<Double>]] = []
        var currentRun: [SIMD2<Double>] = []
        for (point, isKept) in zip(densePoints, keepFlags) {
            if isKept {
                currentRun.append(point)
            } else {
                if currentRun.count >= 2 { runs.append(currentRun) }
                currentRun = []
            }
        }
        if currentRun.count >= 2 { runs.append(currentRun) }
        return runs
    }

    static func calculatePolylineLength(_ points: [SIMD2<Double>]) -> Double {
        zip(points, points.dropFirst()).reduce(0) { total, pair in
            total + (((pair.1 - pair.0) * (pair.1 - pair.0)).sum()).squareRoot()
        }
    }

    static func calculateDistanceToPolyline(_ point: SIMD2<Double>, polyline: [SIMD2<Double>]) -> Double {
        guard polyline.count >= 2 else { return .infinity }
        return zip(polyline, polyline.dropFirst()).map {
            calculateDistanceToSegment(point, segmentStart: $0.0, segmentEnd: $0.1)
        }.min() ?? .infinity
    }

    /// True when some part of `line` (any segment, not only its vertices) comes within `distance` of `polyline`.
    /// A straight street often has no vertex between its ends, so vertices alone miss one crossing the route.
    static func isPolyline(_ line: [SIMD2<Double>], within distance: Double, of polyline: [SIMD2<Double>]) -> Bool {
        guard line.count >= 2, polyline.count >= 2 else { return false }
        for (lineStart, lineEnd) in zip(line, line.dropFirst()) {
            for (start, end) in zip(polyline, polyline.dropFirst())
            where calculateDistanceBetweenSegments(lineStart, lineEnd, start, end) <= distance {
                return true
            }
        }
        return false
    }

    /// Shortest distance between two segments: 0 when they cross, else the nearest end to the other segment.
    static func calculateDistanceBetweenSegments(
        _ firstStart: SIMD2<Double>, _ firstEnd: SIMD2<Double>, _ secondStart: SIMD2<Double>, _ secondEnd: SIMD2<Double>
    ) -> Double {
        func calculateTurn(_ origin: SIMD2<Double>, _ first: SIMD2<Double>, _ second: SIMD2<Double>) -> Double {
            (first.x - origin.x) * (second.y - origin.y) - (first.y - origin.y) * (second.x - origin.x)
        }
        let firstSides = (calculateTurn(firstStart, firstEnd, secondStart), calculateTurn(firstStart, firstEnd, secondEnd))
        let secondSides = (calculateTurn(secondStart, secondEnd, firstStart), calculateTurn(secondStart, secondEnd, firstEnd))
        if firstSides.0 * firstSides.1 < 0 && secondSides.0 * secondSides.1 < 0 { return 0 }
        return min(
            calculateDistanceToSegment(firstStart, segmentStart: secondStart, segmentEnd: secondEnd),
            calculateDistanceToSegment(firstEnd, segmentStart: secondStart, segmentEnd: secondEnd),
            calculateDistanceToSegment(secondStart, segmentStart: firstStart, segmentEnd: firstEnd),
            calculateDistanceToSegment(secondEnd, segmentStart: firstStart, segmentEnd: firstEnd)
        )
    }
}
