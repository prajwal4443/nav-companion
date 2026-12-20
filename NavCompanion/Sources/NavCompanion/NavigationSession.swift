import Foundation
import Observation
import UIKit
@preconcurrency import MapKit

/// A route the rider started by tapping a recent place on the board, for the map screen to show.
struct BoardTrip {
    let id = UUID()
    let place: ChosenPlace
    let routes: [MKRoute]
}

/// A route that replaced the one the rider left, for the map screen to draw instead.
struct Reroute {
    let id = UUID()
    let route: MKRoute
}

/// The 1 Hz loop: rider state -> snap to route -> heading-up projection -> packet -> BLE + virtual display.
@MainActor
@Observable
final class NavigationSession {
    static let offRouteThresholdMeters = 40.0
    /// Off route this long (real GPS only) and a new route is asked for, from where the rider is to the same end.
    static let rerouteAfterOffRouteSeconds = 6.0
    /// The least time between two reroute requests (when one fails, e.g. without network, or the rider stays off).
    static let rerouteRetrySeconds = 20.0
    /// How far the displayed heading moves toward the road direction each second (smooths rotation).
    static let headingSmoothingWeight = 0.6
    /// Navigation ends by itself this close to the destination, which also turns background GPS off.
    static let arrivalDistanceMeters = 20.0
    /// Map chunks go out every 100 ms, 600 bytes at a time: about 6 KB/s, what BLE 4.2 sustains from an iPhone.
    static let mapChunkPumpInterval: Duration = .milliseconds(100)
    static let mapChunkBytesPerPump = 600

    let locationAndSim = LocationAndSimManager()
    let bleManager = BLEManager()
    /// Installs the firmware this app carries on the board (Settings > Board firmware).
    let firmwareUpdater: BoardFirmwareUpdater
    /// Sends the phone's battery and network to the board.
    let phoneStatusReporter: PhoneStatusReporter
    let roadFetcher = NearbyRoadFetcher()
    let spokenGuidance = SpokenGuidance()
    /// Receives every byte the real board receives and draws the virtual ESP32 screen.
    let simulatedESP32 = SimulatedESP32()
    /// The last destinations: the search screen lists them, and the board shows the first five.
    let recentPlaces = RecentPlacesStore()
    /// The latest route started from the board (nil until one is).
    private(set) var boardTrip: BoardTrip?

    let displayProfile = DisplayProfile.st7735
    private(set) var routePath: RoutePath?
    /// Apple's drive-time estimate for the whole route, scaled by remaining distance for the ETA.
    private(set) var routeExpectedTravelTime: TimeInterval = 0
    private(set) var progress: NavigationProgress?
    private(set) var isNavigating = false
    private(set) var latestPacket: Data?
    private(set) var riderPosition: GeoPoint?
    private(set) var headingDegrees: Double?
    private(set) var isOffRoute = false
    /// True while a new route is being fetched after the rider left the route.
    private(set) var isRerouting = false
    /// The latest new route after leaving the route (nil until one).
    private(set) var latestReroute: Reroute?
    private var offRouteSince: Date?
    private var lastRerouteRequestAt: Date?
    private(set) var emittedPacketsPerSecond = 0.0
    private(set) var frameError: String?
    /// How many nearby roads fit into the last packet (nil before the first packet).
    private(set) var latestNearbyRoadCount: Int?
    /// The route's map pack on its way to the ESP32 (nil until the route's tiles are saved and it is built).
    /// Not observed: it changes every 100 ms; the UI reads `mapPackSectionProgress` instead.
    @ObservationIgnored private var mapPackTransfer: MapPackTransfer?
    /// Sections the ESP32 confirmed, out of the pack's total (nil until the pack is built).
    private(set) var mapPackSectionProgress: (confirmed: Int, total: Int)?
    private(set) var mapPackError: String?
    /// e.g. "7 sections, 63 KB (10 KB/km)".
    private(set) var mapPackSummary: String?
    /// Whether the last live packet told the ESP32 to draw its own map or the phone's pixel frame.
    private(set) var liveMode: NavMode = .px

    private var emitRateMeter = RateMeter()
    private var lastSnapSegment: Int?
    private var tickTask: Task<Void, Never>?
    private var mapPackTask: Task<Void, Never>?

    /// Starts the board link at launch rather than when the map appears: when iOS starts the app in the background for
    /// the board, there may be no screen at all.
    init() {
        firmwareUpdater = BoardFirmwareUpdater(bleManager: bleManager)
        phoneStatusReporter = PhoneStatusReporter(bleManager: bleManager)
        bleManager.setBoardRecentPlaces(recentPlaces.places)
        bleManager.onRecentPlaceChosen = { [weak self] place in self?.startTripFromBoard(to: place) }
        RideLog.start()
        bleManager.activate()
        phoneStatusReporter.start()
    }

    /// Adds a destination to the recent places (first) and updates the board's list.
    func rememberDestination(_ place: ChosenPlace) {
        recentPlaces.rememberPlace(place)
        bleManager.setBoardRecentPlaces(recentPlaces.places)
    }

    /// The rider tapped a recent place on the board: plans the fastest route from here and starts navigating, as
    /// pressing Start would. Works with the app in the background; a failure is shown on the board.
    func startTripFromBoard(to recentPlace: RecentPlace) {
        let place = ChosenPlace.makePlace(
            title: recentPlace.title, subtitle: recentPlace.subtitle,
            coordinate: CLLocationCoordinate2D(latitude: recentPlace.latitude, longitude: recentPlace.longitude))
        // iOS gives a background launch only seconds; this asks for enough to get the route (navigation then keeps
        // the app running through background location updates).
        let backgroundTask = UIApplication.shared.beginBackgroundTask(withName: "Route from the board")
        Task {
            defer { UIApplication.shared.endBackgroundTask(backgroundTask) }
            do {
                let routes = try await RoutePlanner.calculateRoutes(from: findRouteStart(), to: place.mapItem)
                stopNavigation()
                loadRoute(RoutePlanner.buildRoutePath(from: routes[0]), expectedTravelTime: routes[0].expectedTravelTime)
                startNavigation()
                rememberDestination(place)
                boardTrip = BoardTrip(place: place, routes: routes)
            } catch {
                bleManager.sendRouteFailure("Route failed: \(error.localizedDescription)")
            }
        }
    }

    /// The last GPS fix when it is recent, otherwise Apple's current location (needed after a background launch).
    private func findRouteStart() -> MKMapItem {
        guard let location = locationAndSim.latestLocation, Date().timeIntervalSince(location.timestamp) < 120 else {
            return MKMapItem.forCurrentLocation()
        }
        return MKMapItem(placemark: MKPlacemark(coordinate: location.coordinate))
    }

    func loadRoute(_ route: RoutePath, expectedTravelTime: TimeInterval) {
        routePath = route
        routeExpectedTravelTime = expectedTravelTime
        progress = nil
        riderPosition = nil
        lastSnapSegment = nil
        headingDegrees = nil
        isOffRoute = false
        offRouteSince = nil
        locationAndSim.resetMockRide()
        roadFetcher.prefetchTiles(along: route)
        startMapPack(for: route)
        RideLog.record("nav", "route loaded: \(Int(route.totalDistance)) m, \(route.maneuvers.count) maneuvers")
    }

    func startNavigation() {
        guard let routePath, tickTask == nil else { return }
        isNavigating = true
        lastRerouteRequestAt = nil
        RideLog.record("nav", "started")
        locationAndSim.setBackgroundUpdatesEnabled(true)
        spokenGuidance.reset()
        // Retries any route tiles whose download failed since the route was calculated (saved ones are skipped).
        roadFetcher.prefetchTiles(along: routePath)
        tickTask = Task { [weak self] in
            let clock = ContinuousClock()
            var nextTick = clock.now
            while !Task.isCancelled {
                guard let self else { return }
                self.emitFrame(now: Date())
                nextTick += .seconds(1)
                try? await Task.sleep(until: nextTick, clock: clock)
            }
        }
    }

    func stopNavigation() {
        if isNavigating { RideLog.record("nav", "stopped") }
        tickTask?.cancel()
        tickTask = nil
        isNavigating = false
        progress = nil
        locationAndSim.setBackgroundUpdatesEnabled(false)
    }

    /// Forgets the route (back to browsing the map).
    func clearRoute() {
        stopNavigation()
        routePath = nil
        riderPosition = nil
        headingDegrees = nil
        latestPacket = nil
        stopMapPack()
    }

    // MARK: - Map pack (ESP32 on-board map)

    /// Waits for the route's tiles to be saved, builds the map pack, then keeps sending its chunks
    /// (to the simulated board always, and to the real board when one is connected) until the route changes.
    private func startMapPack(for route: RoutePath) {
        stopMapPack()
        let routeID = UInt32.random(in: 1...UInt32.max)
        mapPackTask = Task { [weak self] in
            while self?.roadFetcher.isWorking == true {
                try? await Task.sleep(for: .milliseconds(500))
                if Task.isCancelled { return }
            }
            guard !Task.isCancelled else { return }
            await self?.buildMapPack(route: route, routeID: routeID)
            // A newer route may have replaced this one while the pack was building; its stopMapPack already ran.
            guard !Task.isCancelled else { return }
            self?.bleManager.onReadyForMapChunk = { [weak self] in self?.pumpMapChunks(now: Date()) }
            while !Task.isCancelled, let self {
                self.pumpMapChunks(now: Date())
                try? await Task.sleep(for: Self.mapChunkPumpInterval)
            }
        }
    }

    private func stopMapPack() {
        mapPackTask?.cancel()
        mapPackTask = nil
        bleManager.onReadyForMapChunk = nil
        mapPackTransfer = nil
        mapPackSectionProgress = nil
        mapPackError = nil
        mapPackSummary = nil
        liveMode = .px
    }

    private func buildMapPack(route: RoutePath, routeID: UInt32) async {
        let corridorTiles = MapTileGrid.findTilesAlongRoute(route, radiusMeters: MapPackBuilder.corridorHalfWidthMeters)
        let tileFeatures = await roadFetcher.loadMapFeatures(for: corridorTiles)
        guard !Task.isCancelled else { return }
        let sections = await Self.buildSections(route: route, routeID: routeID, tileFeatures: tileFeatures)
        guard !Task.isCancelled else { return }
        guard !sections.isEmpty else {
            mapPackError = "No map could be built for this route; the ESP32 shows the simple fallback view."
            return
        }
        let missingTileCount = corridorTiles.count - tileFeatures.count
        mapPackError = missingTileCount > 0
            ? "\(missingTileCount) of \(corridorTiles.count) map tiles not downloaded; those areas have no buildings or names."
            : nil
        mapPackTransfer = MapPackTransfer(routeID: routeID, sections: sections)
        mapPackSectionProgress = (confirmed: 0, total: sections.count)
        let totalBytes = sections.reduce(0) { $0 + MapSectionCodec.encodeSection($1).count }
        let routeKilometers = max(route.totalDistance / 1000, 0.001)
        mapPackSummary = "\(sections.count) sections, \(totalBytes / 1024) KB (\(Int(Double(totalBytes) / 1024 / routeKilometers)) KB/km)"
        RideLog.record("map", "pack built: \(mapPackSummary ?? "")\(mapPackError.map { "; \($0)" } ?? "")")
    }

    nonisolated private static func buildSections(
        route: RoutePath, routeID: UInt32, tileFeatures: [MapTileKey: MapTileFeatures]
    ) async -> [MapSection] {
        MapPackBuilder.buildSections(route: route, routeID: routeID, tileFeatures: tileFeatures)
    }

    private func pumpMapChunks(now: Date) {
        guard var transfer = mapPackTransfer else { return }
        transfer.applyStatus(lookupESP32Status(), now: now)
        if bleManager.isMapChannelReady {
            // Real board: take one chunk at a time and only while iOS can accept it. Writing while its buffer is
            // full drops the chunk silently, and the same chunks were dropped on every re-send, so no section
            // ever completed. iOS calls back (onReadyForMapChunk) when there is room again.
            var sentBytes = 0
            while sentBytes < Self.mapChunkBytesPerPump, bleManager.isReadyForMapChunk,
                  let chunk = transfer.takeNextChunks(maxBytes: 1, now: now).first {
                // A refused chunk (only when larger than the MTU) comes back through the transfer's 5 s re-send rule.
                guard bleManager.sendMapChunk(chunk) else { break }
                simulatedESP32.receiveMapChunk(chunk)
                sentBytes += chunk.count
            }
        } else {
            for chunk in transfer.takeNextChunks(maxBytes: Self.mapChunkBytesPerPump, now: now) {
                simulatedESP32.receiveMapChunk(chunk)
            }
        }
        mapPackTransfer = transfer
        let confirmedCount = transfer.confirmedSectionCount
        if mapPackSectionProgress?.confirmed != confirmedCount {
            mapPackSectionProgress = (confirmed: confirmedCount, total: transfer.spans.count)
        }
    }

    /// The real board's status when one is connected with a map channel, else the simulated board's.
    private func lookupESP32Status() -> ESP32Status? {
        bleManager.isMapChannelReady ? bleManager.latestStatus : simulatedESP32.status
    }

    private func emitFrame(now: Date) {
        guard let route = routePath,
              let rider = locationAndSim.calculateRiderState(on: route, now: now) else { return }

        let distanceAlongRoute: Double
        let displayedPosition: GeoPoint
        let offRouteMeters: Double
        if let simulatedDistance = rider.simulatedDistanceAlongRoute {
            distanceAlongRoute = simulatedDistance
            displayedPosition = rider.position
            offRouteMeters = 0
            isOffRoute = false
        } else {
            guard let snap = route.snapPosition(rider.position, nearSegment: lastSnapSegment) else { return }
            lastSnapSegment = snap.segmentIndex
            offRouteMeters = snap.offRouteMeters
            isOffRoute = snap.offRouteMeters > Self.offRouteThresholdMeters
            distanceAlongRoute = snap.distanceAlongRoute
            // On route, draw from the snapped point so the road starts exactly at the rider arrow.
            displayedPosition = isOffRoute ? rider.position : route.findPosition(atDistance: distanceAlongRoute)
        }

        // On route, the road direction is steadier than GPS course; off route, use GPS course when moving,
        // else the direction of the nearest bit of road (never a hard-coded north).
        let routeBearing = route.calculateBearing(atDistance: distanceAlongRoute)
        let targetHeading = isOffRoute ? (rider.courseDegrees ?? routeBearing) : routeBearing
        let smoothedHeading = GeoMath.blendBearings(
            from: headingDegrees, toward: targetHeading, weight: Self.headingSmoothingWeight
        )
        headingDegrees = smoothedHeading
        riderPosition = displayedPosition
        let isMock = rider.simulatedDistanceAlongRoute != nil
        AppLog.tick.notice("tick mock=\(isMock, privacy: .public) along=\(Int(distanceAlongRoute), privacy: .public)/\(Int(route.totalDistance), privacy: .public)m offRoute=\(self.isOffRoute, privacy: .public) target=\(Int(targetHeading), privacy: .public) heading=\(Int(smoothedHeading), privacy: .public) speed=\(Int(rider.speedMetersPerSecond * 3.6), privacy: .public)")
        RideLog.record("nav", String(
            format: "lat=%.6f lon=%.6f acc=%.0f kmh=%.0f along=%.0f/%.0f off=%.0f mode=%@ heading=%.0f%@",
            rider.position.latitude, rider.position.longitude, locationAndSim.latestLocation?.horizontalAccuracy ?? -1,
            rider.speedMetersPerSecond * 3.6, distanceAlongRoute, route.totalDistance, offRouteMeters,
            liveMode == .map ? "map" : "pixels", smoothedHeading, isMock ? " mock" : ""))
        if !isMock { rerouteIfStillOffRoute(from: rider.position, now: now) }
        roadFetcher.requestMissingTiles(around: displayedPosition)
        updateProgress(route: route, distanceAlongRoute: distanceAlongRoute, speedKmh: rider.speedMetersPerSecond * 3.6)

        let frame = RouteProjector(profile: displayProfile).buildFrame(
            route: route,
            distanceAlongRoute: distanceAlongRoute,
            riderPosition: displayedPosition,
            headingDegrees: smoothedHeading,
            speedKmh: rider.speedMetersPerSecond * 3.6,
            now: now,
            nearbyRoads: roadFetcher.collectRoads(around: displayedPosition),
            remainingSeconds: progress?.remainingSeconds
        )
        let packetFrame = buildPacketFrame(
            frame, distanceAlongRoute: distanceAlongRoute, position: displayedPosition,
            headingDegrees: smoothedHeading, offRouteMeters: offRouteMeters
        )
        do {
            let packet = try NavPacketCodec.encodePacket(packetFrame)
            latestPacket = packet
            latestNearbyRoadCount = try NavPacketCodec.decodePacket(packet).nearbyRoads?.count ?? 0
            frameError = nil
            emitRateMeter.recordEvent(at: now)
            emittedPacketsPerSecond = emitRateMeter.calculateRate(now: now)
            bleManager.sendPacket(packet)
            simulatedESP32.receiveLivePacket(packet)
        } catch {
            frameError = "Packet encoding failed: \(error)"
        }
    }

    // MARK: - Rerouting

    /// Asks for a new route once the rider has been off route for `rerouteAfterOffRouteSeconds`, at most every
    /// `rerouteRetrySeconds`. The new route goes from the rider to the old route's end and replaces it without
    /// stopping navigation; the board gets the new route's map as it would for a new trip.
    private func rerouteIfStillOffRoute(from position: GeoPoint, now: Date) {
        guard isOffRoute else {
            offRouteSince = nil
            return
        }
        let since = offRouteSince ?? now
        offRouteSince = since
        guard !isRerouting, now.timeIntervalSince(since) >= Self.rerouteAfterOffRouteSeconds,
              lastRerouteRequestAt.map({ now.timeIntervalSince($0) >= Self.rerouteRetrySeconds }) ?? true,
              let route = routePath, let destination = route.points.last else { return }
        isRerouting = true
        lastRerouteRequestAt = now
        RideLog.record("nav", "off route \(Int(now.timeIntervalSince(since))) s: rerouting")
        let start = MKMapItem(placemark: MKPlacemark(coordinate: CLLocationCoordinate2D(latitude: position.latitude, longitude: position.longitude)))
        let end = MKMapItem(placemark: MKPlacemark(coordinate: CLLocationCoordinate2D(latitude: destination.latitude, longitude: destination.longitude)))
        Task {
            defer { isRerouting = false }
            do {
                let routes = try await RoutePlanner.calculateRoutes(from: start, to: end)
                // Stopped, or another route started, while this one was being fetched.
                guard isNavigating, routePath?.points.last == destination else {
                    RideLog.record("nav", "reroute dropped: navigation changed meanwhile")
                    return
                }
                let newRoute = RoutePlanner.buildRoutePath(from: routes[0])
                loadRoute(newRoute, expectedTravelTime: routes[0].expectedTravelTime)
                latestReroute = Reroute(route: routes[0])
                spokenGuidance.announceRerouting()
                RideLog.record("nav", "rerouted: \(Int(newRoute.totalDistance)) m")
            } catch {
                RideLog.record("nav", "reroute failed: \(error.localizedDescription)")
            }
        }
    }

    /// Map mode when the ESP32 holds the rider's section: just the rider's place in it. Otherwise the pixel frame.
    private func buildPacketFrame(
        _ pixelFrame: NavFrame, distanceAlongRoute: Double, position: GeoPoint, headingDegrees: Double, offRouteMeters: Double
    ) -> NavFrame {
        let riderSpan = mapPackTransfer.flatMap {
            LivePacketModeSelector.findSection(distanceAlongRoute: distanceAlongRoute, spans: $0.spans)
        }
        if let riderSpan {
            mapPackTransfer?.updateRiderSection(riderSpan.index)
        }
        liveMode = LivePacketModeSelector.selectMode(
            status: lookupESP32Status(), routeID: mapPackTransfer?.routeID, riderSpan: riderSpan,
            offRouteMeters: offRouteMeters, isMapForcedMissing: simulatedESP32.isMapForcedMissing
        )
        guard liveMode == .map, let riderSpan else { return pixelFrame }
        let localPosition = MapSectionCodec.convertToLocal(position, origin: riderSpan.origin)
        var mapFrame = pixelFrame
        mapFrame.mode = .map
        mapFrame.points = nil
        mapFrame.nearbyRoads = nil
        mapFrame.sectionIndex = Int(riderSpan.index)
        mapFrame.localX = Int(localPosition.x)
        mapFrame.localY = Int(localPosition.y)
        mapFrame.headingDegrees = (Int(headingDegrees.rounded()) % 360 + 360) % 360
        return mapFrame
    }

    private func updateProgress(route: RoutePath, distanceAlongRoute: Double, speedKmh: Double) {
        let nextManeuver = route.findNextManeuver(after: distanceAlongRoute)
        let distanceToNextManeuver = nextManeuver.map { max(0, $0.distanceAlongRoute - distanceAlongRoute) } ?? 0
        let remainingDistance = max(0, route.totalDistance - distanceAlongRoute)
        let remainingFraction = route.totalDistance > 0 ? remainingDistance / route.totalDistance : 0
        progress = NavigationProgress(
            nextManeuver: nextManeuver,
            followingManeuver: nextManeuver.flatMap { route.findManeuver(after: $0) },
            distanceToNextManeuver: distanceToNextManeuver,
            remainingDistance: remainingDistance,
            remainingSeconds: routeExpectedTravelTime * remainingFraction,
            speedKmh: speedKmh
        )
        spokenGuidance.announceIfNeeded(maneuver: nextManeuver, distanceMeters: distanceToNextManeuver)
        if remainingDistance <= Self.arrivalDistanceMeters, !isOffRoute {
            stopNavigation()
        }
    }
}
