import Foundation

// Foundation only. Turns the ESP32's state into an ordered list of primitive drawing commands for the
// 128×160 TFT. This list is the firmware's drawing spec: the firmware executes the same commands with its
// TFT library, and the in-app simulator executes them with a SwiftUI Canvas.

/// One primitive the TFT library can draw. Colours are RGB565.
/// Text: `origin` is the centre of the text box; width is estimated as 6 px per character at size 8
/// (the classic 6×8 GLCD font), scaling linearly with size. `angleDegrees` rotates clockwise from horizontal.
enum DrawCommand: Sendable, Equatable {
    case fillRect(x: Int, y: Int, width: Int, height: Int, color: UInt16, cornerRadius: Int)
    case fillPolygon(points: [PixelPoint], color: UInt16)
    case polyline(points: [PixelPoint], width: Int, color: UInt16)
    case fillCircle(center: PixelPoint, radius: Int, color: UInt16)
    case text(String, origin: PixelPoint, size: Int, color: UInt16, angleDegrees: Int)
    case turnIcon(TurnCode, origin: PixelPoint, size: Int)
}

enum ESP32Palette {
    /// The board's sunlight palette (NavFirmware ESP32Renderer.h): near-black ground, dim slate buildings, bright roads.
    static let mapBackground: UInt16 = 0x10C3
    static let building: UInt16 = 0x3A2A
    static let minorRoad: UInt16 = 0x94B4
    static let majorRoad: UInt16 = 0xEF7E
    static let route: UInt16 = 0x07FF
    static let routeCasing: UInt16 = 0x02B2
    static let banner: UInt16 = 0x0B4B
    static let thenTab: UInt16 = 0x0A69
    static let etaGreen: UInt16 = 0x3E68
    static let puck: UInt16 = 0x2A5F
    static let white: UInt16 = 0xFFFF
    static let black: UInt16 = 0x0000
    /// Secondary text (ETA details). Not in the design's list; mid grey.
    static let grey: UInt16 = 0x8410
    /// Place-of-interest dot (orange) and name (light orange); area names (muted blue-grey).
    static let poiDot: UInt16 = 0xFC60
    static let poiText: UInt16 = 0xFE8C
    static let areaText: UInt16 = 0x9CF3
    /// The dark plate behind every map name, so text reads over roads and buildings.
    static let labelPlate: UInt16 = 0x0841
}

enum ESP32Renderer {
    /// Map scale: this much road ahead fits between the rider and the top of the map (≈ 2 m per pixel).
    /// At 300 m (4 m per pixel) most buildings were 1–3 px specks that sparkled as the map moved.
    static let metersAhead = 150.0
    static let maxRoadLabels = 4
    static let maxPoiLabels = 3
    static let maxAreaLabels = 1
    static let labelTextSize = 8
    /// Longest names drawn: a street name can span the whole 128 px map (21 × 6 px); place and area names are
    /// kept to 84 px. Shorter versions drop whole words, never below `minNameCharacters`.
    static let maxRoadNameCharacters = 21
    static let maxPointNameCharacters = 14
    static let minNameCharacters = 5
    /// How far a name may be slid sideways per try, to clear the route or the screen edge.
    static let labelSlideStepPixels = 3.0
    static let speedBubbleRadius = 11
    /// Names keep this far from the route line's centre (the casing is 9 px wide): squares of this half-size,
    /// every few pixels along the route, are reserved before any name is placed.
    static let routeReservationHalfSizePixels = 5.0
    static let routeReservationSpacingPixels = 3.0
    static let poiDotRadius = 2
    static let riderPuckRadius = 8
    /// Buildings whose projected bounds are narrower or shorter than this are skipped: they would only sparkle.
    static let minBuildingPixels = 3.0
    /// Map features farther than this from the rider can't reach the screen (corner of the map ≈ 200 m).
    static let cullRadiusMeters = 250.0

    private typealias Vector = SIMD2<Double>

    /// Pixel geometry shared by every drawing step for one frame.
    private struct Viewport {
        let profile: DisplayProfile
        let headingRadians: Double
        let pixelsPerMeter: Double

        var riderX: Double { Double(profile.riderPixel.x) }
        var riderY: Double { Double(profile.riderPixel.y) }
        var mapRect: (minX: Double, minY: Double, maxX: Double, maxY: Double) {
            (0, Double(profile.mapTop), Double(profile.width), Double(profile.mapBottom))
        }

        /// Heading-up projection of a point given in metres east/north of the rider.
        func projectOffset(east: Double, north: Double) -> Vector {
            let forward = east * sin(headingRadians) + north * cos(headingRadians)
            let right = east * cos(headingRadians) - north * sin(headingRadians)
            return Vector(riderX + right * pixelsPerMeter, riderY - forward * pixelsPerMeter)
        }
    }

    /// A stored section plus where its origin sits relative to the rider, in metres.
    private struct VisibleSection {
        let section: MapSection
        let riderOffsetEast: Double
        let riderOffsetNorth: Double

        func calculateRiderRelative(_ point: LocalPoint) -> (east: Double, north: Double) {
            (Double(point.x) - riderOffsetEast, Double(point.y) - riderOffsetNorth)
        }
    }

    static func buildDrawList(core: ESP32Core, now: Date, profile: DisplayProfile) -> [DrawCommand] {
        var commands: [DrawCommand] = [
            .fillRect(x: 0, y: 0, width: profile.width, height: profile.height, color: ESP32Palette.black, cornerRadius: 0),
        ]
        guard let frame = core.latestFrame else {
            commands.append(.text("Waiting for phone...", origin: PixelPoint(x: profile.width / 2, y: profile.height / 2),
                                  size: 8, color: ESP32Palette.grey, angleDegrees: 0))
            return commands
        }
        commands.append(.fillRect(x: 0, y: profile.mapTop, width: profile.width, height: profile.mapBottom - profile.mapTop,
                                  color: ESP32Palette.mapBackground, cornerRadius: 0))
        if frame.mode == .map, let pose = core.calculatePose(at: now) {
            commands += buildMapLayer(store: core.store, pose: pose, profile: profile)
        } else {
            commands += buildPixelLayer(frame, profile: profile)
        }
        commands += buildRiderPuck(profile: profile)
        commands += buildOverlays(frame, profile: profile)
        return commands
    }

    // MARK: - Map mode (on-board map)

    private static func buildMapLayer(store: MapSectionStore, pose: RiderPose, profile: DisplayProfile) -> [DrawCommand] {
        guard let riderSection = store.lookupSection(pose.sectionIndex) else { return [] }
        let viewport = Viewport(
            profile: profile,
            headingRadians: pose.headingDegrees * .pi / 180,
            pixelsPerMeter: Double(profile.riderPixel.y - profile.mapTop - 4) / metersAhead
        )
        let visibleSections = findVisibleSections(store: store, riderSection: riderSection, pose: pose)

        var buildingCommands: [DrawCommand] = []
        var minorRoadCommands: [DrawCommand] = []
        var majorRoadCommands: [DrawCommand] = []
        var routeCasingCommands: [DrawCommand] = []
        var routeCommands: [DrawCommand] = []
        var routePieces: [[PixelPoint]] = []
        for visible in visibleSections {
            for building in visible.section.buildings {
                guard let projected = projectNearbyPolyline(building, in: visible, viewport: viewport),
                      isLargeEnoughToDraw(projected) else { continue }
                let clipped = clipPolygon(projected, toRect: viewport.mapRect)
                guard clipped.count >= 3 else { continue }
                buildingCommands.append(.fillPolygon(points: clipped.map(convertToPixel), color: ESP32Palette.building))
            }
            for road in visible.section.roads {
                guard let projected = projectNearbyPolyline(road.points, in: visible, viewport: viewport) else { continue }
                for piece in clipLine(projected, viewport: viewport) {
                    if road.roadClass == 0 {
                        majorRoadCommands.append(.polyline(points: piece, width: 5, color: ESP32Palette.majorRoad))
                    } else {
                        minorRoadCommands.append(.polyline(points: piece, width: 3, color: ESP32Palette.minorRoad))
                    }
                }
            }
            let routePixels = visible.section.route.map { point in
                let offset = visible.calculateRiderRelative(point)
                return viewport.projectOffset(east: offset.east, north: offset.north)
            }
            for piece in clipLine(routePixels, viewport: viewport) {
                routePieces.append(piece)
                routeCasingCommands.append(.polyline(points: piece, width: 9, color: ESP32Palette.routeCasing))
                routeCommands.append(.polyline(points: piece, width: 6, color: ESP32Palette.route))
            }
        }
        let labelCommands = buildLabels(visibleSections, routePieces: routePieces, viewport: viewport)
        return buildingCommands + minorRoadCommands + majorRoadCommands + routeCasingCommands + routeCommands + labelCommands
    }

    /// The rider's section and its neighbours (the 300 m view can span a section boundary).
    private static func findVisibleSections(store: MapSectionStore, riderSection: MapSection, pose: RiderPose) -> [VisibleSection] {
        let neighbourIndices = [Int(pose.sectionIndex) - 1, Int(pose.sectionIndex), Int(pose.sectionIndex) + 1]
        return neighbourIndices.compactMap { neighbourIndex in
            guard let index = UInt16(exactly: neighbourIndex), let section = store.lookupSection(index) else { return nil }
            // Origin of this section measured from the rider's section origin, then shifted to the rider.
            let originOffset = GeoMath.calculateLocalOffset(of: section.origin, from: riderSection.origin)
            return VisibleSection(
                section: section,
                riderOffsetEast: pose.x - originOffset.east,
                riderOffsetNorth: pose.y - originOffset.north
            )
        }
    }

    /// Projects a polyline/polygon ring, or returns nil when its bounding box is too far away to matter. (Not its
    /// first vertex: a road piece cut to the route corridor often starts at the corridor's far edge while crossing
    /// right in front of the rider.)
    private static func projectNearbyPolyline(_ points: [LocalPoint], in visible: VisibleSection, viewport: Viewport) -> [Vector]? {
        guard !points.isEmpty else { return nil }
        let offsets = points.map { visible.calculateRiderRelative($0) }
        let easts = offsets.map { $0.east }
        let norths = offsets.map { $0.north }
        let gapEast = max(easts.min()!, 0, -easts.max()!)
        let gapNorth = max(norths.min()!, 0, -norths.max()!)
        guard gapEast * gapEast + gapNorth * gapNorth <= cullRadiusMeters * cullRadiusMeters else { return nil }
        return offsets.map { viewport.projectOffset(east: $0.east, north: $0.north) }
    }

    private static func isLargeEnoughToDraw(_ ring: [Vector]) -> Bool {
        let xs = ring.map(\.x)
        let ys = ring.map(\.y)
        guard let minX = xs.min(), let maxX = xs.max(), let minY = ys.min(), let maxY = ys.max() else { return false }
        return maxX - minX >= minBuildingPixels && maxY - minY >= minBuildingPixels
    }

    // MARK: - Labels

    private struct LabelCandidate {
        let label: SectionLabel
        let center: Vector
        let squaredDistanceToRider: Double
    }

    /// Street names nearest the rider first (each name once), then places of interest in the pack's rank order,
    /// then area names, each kind up to its own budget. Names are flat (tilted 8 px text breaks apart on the TFT),
    /// sit on a dark plate so they read over roads and buildings, and never cover the rider or the route line.
    private static func buildLabels(
        _ visibleSections: [VisibleSection], routePieces: [[PixelPoint]], viewport: Viewport
    ) -> [DrawCommand] {
        var candidates: [LabelCandidate] = []
        for visible in visibleSections {
            for label in visible.section.labels {
                let offset = visible.calculateRiderRelative(label.anchor)
                let center = viewport.projectOffset(east: offset.east, north: offset.north)
                candidates.append(LabelCandidate(
                    label: label, center: center,
                    squaredDistanceToRider: (center - Vector(viewport.riderX, viewport.riderY)).squaredLength()
                ))
            }
        }
        let roadCandidates = candidates.filter { $0.label.kind == .road }.sorted { $0.squaredDistanceToRider < $1.squaredDistanceToRider }
        let poiCandidates = candidates.filter { $0.label.kind == .poi }
        let areaCandidates = candidates.filter { $0.label.kind == .area }

        var placed = PlacedFootprints()
        placed.reserveSquare(center: Vector(viewport.riderX, viewport.riderY), halfSize: Double(riderPuckRadius + 1))
        reserveRoute(routePieces, in: &placed)
        reserveOverlays(viewport.profile, in: &placed)
        var commands: [DrawCommand] = []

        var placedRoadNames: Set<String> = []
        for candidate in roadCandidates where placedRoadNames.count < maxRoadLabels && !placedRoadNames.contains(candidate.label.name) {
            guard let placement = placeName(candidate.label.name, maxCharacters: maxRoadNameCharacters, near: candidate.center,
                                            viewport: viewport, placed: &placed) else { continue }
            placedRoadNames.insert(candidate.label.name)
            commands += buildPlatedText(placement.text, center: placement.center, color: ESP32Palette.white)
        }

        var placedPoiCount = 0
        for candidate in poiCandidates where placedPoiCount < maxPoiLabels {
            guard let placement = placeNameBesideDot(candidate.label.name, dot: candidate.center, viewport: viewport,
                                                     placed: &placed) else { continue }
            placedPoiCount += 1
            commands.append(.fillCircle(center: convertToPixel(candidate.center), radius: poiDotRadius, color: ESP32Palette.poiDot))
            commands += buildPlatedText(placement.text, center: placement.center, color: ESP32Palette.poiText)
        }

        var placedAreaCount = 0
        for candidate in areaCandidates where placedAreaCount < maxAreaLabels {
            guard let placement = placeName(candidate.label.name, maxCharacters: maxPointNameCharacters, near: candidate.center,
                                            viewport: viewport, placed: &placed) else { continue }
            placedAreaCount += 1
            commands += buildPlatedText(placement.text, center: placement.center, color: ESP32Palette.areaText)
        }
        return commands
    }

    /// Marks the route line as taken, so no name covers it: squares along every route piece.
    private static func reserveRoute(_ routePieces: [[PixelPoint]], in placed: inout PlacedFootprints) {
        for piece in routePieces {
            for (start, end) in zip(piece, piece.dropFirst()) {
                let startVector = Vector(Double(start.x), Double(start.y))
                let delta = Vector(Double(end.x - start.x), Double(end.y - start.y))
                let length = delta.squaredLength().squareRoot()
                let stepCount = max(1, Int((length / routeReservationSpacingPixels).rounded(.up)))
                for step in 0...stepCount {
                    placed.reserveSquare(center: startVector + delta * (Double(step) / Double(stepCount)),
                                         halfSize: routeReservationHalfSizePixels)
                }
            }
        }
    }

    /// Marks the speed bubble and the "Then" tab as taken: they are drawn over the map, so a name under them
    /// would be cut off. The tab's area is kept free even on frames without a following turn, so names don't jump.
    private static func reserveOverlays(_ profile: DisplayProfile, in placed: inout PlacedFootprints) {
        let speedCenter = calculateSpeedBubbleCenter(profile)
        placed.reserveSquare(center: Vector(Double(speedCenter.x), Double(speedCenter.y)), halfSize: Double(speedBubbleRadius))
        let tabCenterY = Double(profile.bannerHeight - 2 + 8)
        for tabCenterX in stride(from: 14.0, through: 46.0, by: 8.0) {
            placed.reserveSquare(center: Vector(tabCenterX, tabCenterY), halfSize: 8)
        }
    }

    /// A dark plate one pixel larger than the text on every side, then the text on it.
    private static func buildPlatedText(_ text: String, center: Vector, color: UInt16) -> [DrawCommand] {
        let origin = convertToPixel(center)
        let textWidth = Int(estimateTextWidth(text, size: labelTextSize).rounded())
        return [
            .fillRect(x: origin.x - textWidth / 2 - 1, y: origin.y - labelTextSize / 2 - 1,
                      width: textWidth + 2, height: labelTextSize + 2, color: ESP32Palette.labelPlate, cornerRadius: 2),
            .text(text, origin: origin, size: labelTextSize, color: color, angleDegrees: 0),
        ]
    }

    /// Places a name over its anchor: the full name first, then shorter whole-word versions; each centred on the
    /// anchor, then slid sideways (in `labelSlideStepPixels` steps) as long as the text still covers the anchor.
    /// The first that lies fully on the map and collides with nothing is placed. Nil when none fits.
    private static func placeName(
        _ name: String, maxCharacters: Int, near anchor: Vector, viewport: Viewport, placed: inout PlacedFootprints
    ) -> (text: String, center: Vector)? {
        for text in listNameVariants(name, maxCharacters: maxCharacters) {
            let reach = estimateTextWidth(text, size: labelTextSize) / 2 - estimateTextWidth("W", size: labelTextSize) / 2
            var slide = 0.0
            while slide <= reach {
                for center in [anchor + Vector(-slide, 0), anchor + Vector(slide, 0)] where tryPlaceText(text, center: center, extraCells: [],
                                                                                                         viewport: viewport, placed: &placed) {
                    return (text, center)
                }
                slide += labelSlideStepPixels
            }
        }
        return nil
    }

    /// A place's name beside its dot: right side first, then left; full name first, then shorter whole-word versions.
    private static func placeNameBesideDot(
        _ name: String, dot: Vector, viewport: Viewport, placed: inout PlacedFootprints
    ) -> (text: String, center: Vector)? {
        let gap = Double(poiDotRadius) + 2
        for text in listNameVariants(name, maxCharacters: maxPointNameCharacters) {
            let halfWidth = estimateTextWidth(text, size: labelTextSize) / 2
            for center in [Vector(dot.x + gap + halfWidth, dot.y), Vector(dot.x - gap - halfWidth, dot.y)]
            where tryPlaceText(text, center: center, extraCells: [dot], viewport: viewport, placed: &placed) {
                return (text, center)
            }
        }
        return nil
    }

    /// Places the text (plus `extraCells`) only when every character lies on the map and nothing collides.
    private static func tryPlaceText(
        _ text: String, center: Vector, extraCells: [Vector], viewport: Viewport, placed: inout PlacedFootprints
    ) -> Bool {
        let footprint = buildTextFootprint(text, center: center, viewport: viewport)
        // A cut-off name on a 128 px screen is unreadable: every character must be on the map.
        guard footprint.count == text.count else { return false }
        return placed.tryPlace(footprint + extraCells)
    }

    /// The name, then shorter versions made by dropping whole trailing words ("Sadashiva MDR Rd" → "Sadashiva MDR"
    /// → "Sadashiva"), longest first, within `maxCharacters` and at least `minNameCharacters` long. A name whose
    /// first word is already too long is cut to `maxCharacters` as the only option.
    static func listNameVariants(_ name: String, maxCharacters: Int) -> [String] {
        let words = name.split(separator: " ").map(String.init)
        let minimumLength = min(minNameCharacters, name.count)
        let variants = (1...max(1, words.count)).reversed().compactMap { wordCount -> String? in
            let variant = words.prefix(wordCount).joined(separator: " ")
            return variant.count <= maxCharacters && variant.count >= minimumLength ? variant : nil
        }
        if !variants.isEmpty { return variants }
        let cut = String(name.prefix(maxCharacters))
        return cut.count >= minimumLength ? [cut] : []
    }

    /// Text approximated by one character cell (6 × 8 px at size 8) per character along its baseline, limited to
    /// the map (cells the TFT clips away can't collide).
    private static func buildTextFootprint(_ text: String, center: Vector, viewport: Viewport) -> [Vector] {
        let characterWidth = estimateTextWidth("W", size: labelTextSize)
        let mapRect = viewport.mapRect
        let firstOffset = -Double(text.count - 1) * characterWidth / 2
        return (0..<text.count).map { index in center + Vector(firstOffset + Double(index) * characterWidth, 0) }
            .filter { $0.x >= mapRect.minX && $0.x <= mapRect.maxX && $0.y >= mapRect.minY && $0.y <= mapRect.maxY }
    }

    /// Character cells already taken by placed labels; two cells collide when their 8 × 8 squares overlap.
    private struct PlacedFootprints {
        private var cells: [Vector] = []
        private var reservedSquares: [(center: Vector, halfSize: Double)] = []
        static let cellSize = Double(ESP32Renderer.labelTextSize)

        mutating func reserveSquare(center: Vector, halfSize: Double) {
            reservedSquares.append((center, halfSize))
        }

        /// Places the footprint if it collides with nothing placed so far.
        mutating func tryPlace(_ footprint: [Vector]) -> Bool {
            guard !footprint.isEmpty else { return false }
            let halfCell = Self.cellSize / 2
            for cell in footprint {
                for reserved in reservedSquares
                where abs(cell.x - reserved.center.x) < reserved.halfSize + halfCell
                    && abs(cell.y - reserved.center.y) < reserved.halfSize + halfCell {
                    return false
                }
                for placedCell in cells where abs(cell.x - placedCell.x) < Self.cellSize && abs(cell.y - placedCell.y) < Self.cellSize {
                    return false
                }
            }
            cells += footprint
            return true
        }
    }

    static func estimateTextWidth(_ text: String, size: Int) -> Double {
        Double(text.count * 6 * size) / 8
    }

    // MARK: - Pixel mode (fallback)

    private static func buildPixelLayer(_ frame: NavFrame, profile: DisplayProfile) -> [DrawCommand] {
        let viewport = Viewport(profile: profile, headingRadians: 0, pixelsPerMeter: 1)
        var commands: [DrawCommand] = []
        for road in frame.nearbyRoads ?? [] {
            for piece in clipLine(convertToVectors(road), viewport: viewport) {
                commands.append(.polyline(points: piece, width: 3, color: ESP32Palette.minorRoad))
            }
        }
        let routePieces = clipLine(convertToVectors(frame.points ?? []), viewport: viewport)
        commands += routePieces.map { .polyline(points: $0, width: 9, color: ESP32Palette.routeCasing) }
        commands += routePieces.map { .polyline(points: $0, width: 6, color: ESP32Palette.route) }
        return commands
    }

    private static func convertToVectors(_ pixelPairs: [[Int]]) -> [Vector] {
        pixelPairs.compactMap { pair in pair.count == 2 ? Vector(Double(pair[0]), Double(pair[1])) : nil }
    }

    // MARK: - Rider and overlays

    private static func buildRiderPuck(profile: DisplayProfile) -> [DrawCommand] {
        let rider = profile.riderPixel
        return [
            .fillCircle(center: rider, radius: riderPuckRadius, color: ESP32Palette.white),
            .fillCircle(center: rider, radius: 7, color: ESP32Palette.puck),
            .fillPolygon(points: [
                PixelPoint(x: rider.x, y: rider.y - 5),
                PixelPoint(x: rider.x - 4, y: rider.y + 4),
                PixelPoint(x: rider.x, y: rider.y + 2),
                PixelPoint(x: rider.x + 4, y: rider.y + 4),
            ], color: ESP32Palette.white),
        ]
    }

    private static func buildOverlays(_ frame: NavFrame, profile: DisplayProfile) -> [DrawCommand] {
        buildSpeedBubble(frame, profile: profile) + buildBanner(frame, profile: profile) + buildETABar(frame, profile: profile)
    }

    private static func buildSpeedBubble(_ frame: NavFrame, profile: DisplayProfile) -> [DrawCommand] {
        let center = calculateSpeedBubbleCenter(profile)
        return [
            .fillCircle(center: center, radius: speedBubbleRadius, color: ESP32Palette.black),
            .text("\(frame.speedKmh)", origin: center, size: 8, color: ESP32Palette.white, angleDegrees: 0),
        ]
    }

    private static func calculateSpeedBubbleCenter(_ profile: DisplayProfile) -> PixelPoint {
        PixelPoint(x: 4 + speedBubbleRadius, y: profile.mapBottom - 4 - speedBubbleRadius)
    }

    private static func buildBanner(_ frame: NavFrame, profile: DisplayProfile) -> [DrawCommand] {
        let bannerHeight = profile.bannerHeight
        var commands: [DrawCommand] = []
        if let followingTurn = frame.followingTurn {
            // "Then ↰" tab hanging 14 px below the banner.
            let tabTop = bannerHeight - 2
            commands.append(.fillRect(x: 6, y: tabTop, width: 46, height: 14 + 2, color: ESP32Palette.thenTab, cornerRadius: 4))
            commands.append(.text("Then", origin: PixelPoint(x: 6 + 4 + 12, y: tabTop + 2 + 7), size: 8,
                                  color: ESP32Palette.white, angleDegrees: 0))
            commands.append(.turnIcon(followingTurn, origin: PixelPoint(x: 38, y: tabTop + 3), size: 11))
        }
        commands.append(.fillRect(x: 2, y: 2, width: profile.width - 4, height: bannerHeight - 2,
                                  color: ESP32Palette.banner, cornerRadius: 6))
        commands.append(.turnIcon(frame.turn, origin: PixelPoint(x: 6, y: 4), size: 22))
        commands.append(.text(formatTurnDistance(frame.distanceToTurnMeters, turn: frame.turn),
                              origin: PixelPoint(x: 17, y: bannerHeight - 7), size: 8, color: ESP32Palette.white, angleDegrees: 0))

        let isArriving = frame.turn == .finish
        let caption = isArriving ? "Arrive at" : (frame.turn == .straight ? "continue on" : "towards")
        let headline = isArriving ? "destination" : (frame.street.isEmpty ? "the route" : frame.street)
        let textLeft = 36.0
        let textWidth = Double(profile.width - 4) - textLeft
        commands.append(buildLeftAlignedText(caption, left: textLeft, centerY: 11, size: 8, color: ESP32Palette.white))
        let headlineSize = estimateTextWidth(headline, size: 12) <= textWidth ? 12 : 8
        let maxCharacters = Int(textWidth / (6 * Double(headlineSize) / 8))
        commands.append(buildLeftAlignedText(String(headline.prefix(maxCharacters)), left: textLeft, centerY: 26,
                                             size: headlineSize, color: ESP32Palette.white))
        return commands
    }

    private static func buildETABar(_ frame: NavFrame, profile: DisplayProfile) -> [DrawCommand] {
        let barTop = profile.mapBottom
        let barHeight = profile.height - barTop
        var commands: [DrawCommand] = [
            .fillRect(x: 0, y: barTop, width: profile.width, height: barHeight, color: ESP32Palette.black, cornerRadius: 0),
        ]
        let centerX = profile.width / 2
        guard let remainingSeconds = frame.remainingSeconds else {
            commands.append(.text(frame.time, origin: PixelPoint(x: centerX, y: barTop + barHeight / 2), size: 12,
                                  color: ESP32Palette.white, angleDegrees: 0))
            return commands
        }
        commands.append(.text(formatDuration(remainingSeconds), origin: PixelPoint(x: centerX, y: barTop + 6), size: 10,
                              color: ESP32Palette.etaGreen, angleDegrees: 0))
        var details: [String] = []
        if let remainingMeters = frame.remainingMeters { details.append(formatDistance(remainingMeters)) }
        if let arrivalTime = calculateArrivalTime(clock: frame.time, remainingSeconds: remainingSeconds) {
            details.append(arrivalTime)
        }
        commands.append(.text(details.joined(separator: " - "), origin: PixelPoint(x: centerX, y: barTop + 16), size: 8,
                              color: ESP32Palette.grey, angleDegrees: 0))
        return commands
    }

    private static func buildLeftAlignedText(_ text: String, left: Double, centerY: Int, size: Int, color: UInt16) -> DrawCommand {
        let centerX = left + estimateTextWidth(text, size: size) / 2
        return .text(text, origin: PixelPoint(x: Int(centerX.rounded()), y: centerY), size: size, color: color, angleDegrees: 0)
    }

    // MARK: - Strings (the firmware formats exactly the same way)

    static func formatTurnDistance(_ meters: Int, turn: TurnCode) -> String {
        if turn == .finish, meters <= 10 { return "Arrived" }
        return formatDistance(meters)
    }

    static func formatDistance(_ meters: Int) -> String {
        if meters < 1000 {
            let roundedMeters = meters < 100 ? (meters + 5) / 10 * 10 : (meters + 25) / 50 * 50
            return "\(roundedMeters) m"
        }
        let tenthsOfKm = (meters + 50) / 100
        return "\(tenthsOfKm / 10).\(tenthsOfKm % 10) km"
    }

    static func formatDuration(_ seconds: Int) -> String {
        let totalMinutes = max(1, (seconds + 30) / 60)
        if totalMinutes < 60 { return "\(totalMinutes) min" }
        let minutes = totalMinutes % 60
        return minutes == 0 ? "\(totalMinutes / 60) hr" : "\(totalMinutes / 60) hr \(minutes) min"
    }

    /// "HH:mm" packet clock plus the remaining seconds, as a 24-hour "HH:mm" arrival time.
    static func calculateArrivalTime(clock: String, remainingSeconds: Int) -> String? {
        let clockParts = clock.split(separator: ":").compactMap { Int($0) }
        guard clockParts.count == 2 else { return nil }
        let arrivalMinutes = (clockParts[0] * 60 + clockParts[1] + (remainingSeconds + 30) / 60) % (24 * 60)
        return String(format: "%02d:%02d", arrivalMinutes / 60, arrivalMinutes % 60)
    }

    // MARK: - Geometry

    private static func convertToPixel(_ point: Vector) -> PixelPoint {
        PixelPoint(x: Int(point.x.rounded()), y: Int(point.y.rounded()))
    }

    private static func clipLine(_ points: [Vector], viewport: Viewport) -> [[PixelPoint]] {
        guard points.count >= 2 else { return [] }
        return RouteProjector.clipPolyline(points, toRect: viewport.mapRect).map { piece in piece.map(convertToPixel) }
    }

    /// Sutherland–Hodgman clipping of a polygon ring against an axis-aligned rectangle.
    static func clipPolygon(_ ring: [SIMD2<Double>], toRect rect: (minX: Double, minY: Double, maxX: Double, maxY: Double)) -> [SIMD2<Double>] {
        typealias Edge = (isInside: (Vector) -> Bool, intersect: (Vector, Vector) -> Vector)
        func intersectVertical(_ start: Vector, _ end: Vector, x: Double) -> Vector {
            let fraction = (x - start.x) / (end.x - start.x)
            return Vector(x, start.y + (end.y - start.y) * fraction)
        }
        func intersectHorizontal(_ start: Vector, _ end: Vector, y: Double) -> Vector {
            let fraction = (y - start.y) / (end.y - start.y)
            return Vector(start.x + (end.x - start.x) * fraction, y)
        }
        let edges: [Edge] = [
            ({ $0.x >= rect.minX }, { intersectVertical($0, $1, x: rect.minX) }),
            ({ $0.x <= rect.maxX }, { intersectVertical($0, $1, x: rect.maxX) }),
            ({ $0.y >= rect.minY }, { intersectHorizontal($0, $1, y: rect.minY) }),
            ({ $0.y <= rect.maxY }, { intersectHorizontal($0, $1, y: rect.maxY) }),
        ]
        var clippedRing = ring
        for edge in edges {
            guard let lastPoint = clippedRing.last else { return [] }
            var nextRing: [Vector] = []
            var previous = lastPoint
            for current in clippedRing {
                let isCurrentInside = edge.isInside(current)
                if isCurrentInside != edge.isInside(previous) {
                    nextRing.append(edge.intersect(previous, current))
                }
                if isCurrentInside { nextRing.append(current) }
                previous = current
            }
            clippedRing = nextRing
        }
        return clippedRing
    }
}

private extension SIMD2 where Scalar == Double {
    func squaredLength() -> Double { x * x + y * y }
}
