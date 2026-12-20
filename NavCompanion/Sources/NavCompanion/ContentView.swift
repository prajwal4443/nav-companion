import SwiftUI
@preconcurrency import MapKit

enum SearchTarget: String, Identifiable {
    case start
    case destination

    var id: String { rawValue }
}

/// One full-screen map with three overlays: browsing ("Search here"), route preview ("Drive" sheet)
/// and turn-by-turn navigation (green banner, ETA bar, ESP32 preview card).
struct ContentView: View {
    @Bindable var session: NavigationSession
    @Environment(\.scenePhase) private var scenePhase

    /// The board trip the map already shows, so it is taken over once.
    @State private var shownBoardTripID: UUID?
    /// nil = "Your location".
    @State private var startPlace: ChosenPlace?
    @State private var destinationPlace: ChosenPlace?
    @State private var routes: [MKRoute] = []
    @State private var selectedRouteIndex = 0
    @State private var routeError: String?
    @State private var isCalculatingRoute = false
    @State private var lookAroundScene: MKLookAroundScene?
    @State private var searchTarget: SearchTarget?
    @State private var isSettingsPresented = false
    @State private var mapPosition: MapCameraPosition = .userLocation(fallback: .automatic)
    @State private var mapCameraHeading = 0.0
    @State private var isFollowingRider = true

    private var selectedRoute: MKRoute? {
        routes.indices.contains(selectedRouteIndex) ? routes[selectedRouteIndex] : nil
    }

    var body: some View {
        ZStack {
            routeMap
                .ignoresSafeArea()
            if session.isNavigating {
                navigationOverlay
            } else if let destinationPlace, selectedRoute != nil {
                previewOverlay(destination: destinationPlace)
            } else {
                browseOverlay
            }
        }
        .sheet(item: $searchTarget) { target in
            DestinationSearchView(
                title: target == .start ? "Choose start" : "Choose destination",
                offersCurrentLocation: target == .start,
                recentPlaces: session.recentPlaces,
                biasCoordinate: session.locationAndSim.latestLocation?.coordinate,
                onSelect: { place in choosePlace(place, for: target) }
            )
        }
        .sheet(isPresented: $isSettingsPresented) {
            SettingsSheet(session: session)
        }
        .onAppear {
            session.locationAndSim.startLocationUpdates()
            showBoardTrip()
        }
        .onChange(of: session.boardTrip?.id) {
            showBoardTrip()
        }
        .onChange(of: session.latestReroute?.id) {
            guard let reroute = session.latestReroute else { return }
            routes = [reroute.route]
            selectedRouteIndex = 0
        }
        .onChange(of: scenePhase) {
            // GPS runs in the background only during navigation; otherwise it stops when the app is not visible.
            switch scenePhase {
            case .active:
                session.locationAndSim.startLocationUpdates()
            case .background:
                if !session.isNavigating {
                    session.locationAndSim.stopLocationUpdates()
                }
            default:
                break
            }
        }
        .onOpenURL { url in
            openSharedLink(url)
        }
        .onChange(of: session.riderPosition) {
            followRider()
        }
        .onChange(of: mapPosition) {
            if mapPosition.positionedByUser, session.isNavigating {
                AppLog.tick.notice("user moved the map: following off")
                isFollowingRider = false
            }
        }
    }

    // MARK: - Map

    private var routeMap: some View {
        Map(position: $mapPosition) {
            if !session.isNavigating {
                UserAnnotation()
            }
            ForEach(routes.indices, id: \.self) { routeIndex in
                if routeIndex != selectedRouteIndex, !session.isNavigating {
                    MapPolyline(routes[routeIndex].polyline)
                        .stroke(Color.gray.opacity(0.8), style: StrokeStyle(lineWidth: 7, lineCap: .round, lineJoin: .round))
                }
            }
            if let selectedRoute {
                MapPolyline(selectedRoute.polyline)
                    .stroke(session.isNavigating ? NavigationColors.routeBlue : NavigationColors.previewRouteBlue,
                            style: StrokeStyle(lineWidth: 9, lineCap: .round, lineJoin: .round))
                if !session.isNavigating {
                    Annotation("", coordinate: selectedRoute.midpointCoordinate) {
                        RouteTimeBubble(seconds: selectedRoute.expectedTravelTime)
                    }
                    .annotationTitles(.hidden)
                }
            }
            if let destinationPlace {
                Marker(destinationPlace.title, systemImage: "mappin", coordinate: destinationPlace.coordinate)
                    .tint(.red)
            }
            if session.isNavigating, let riderPosition = session.riderPosition {
                Annotation("", coordinate: CLLocationCoordinate2D(riderPosition), anchor: .center) {
                    RiderPuck(relativeHeadingDegrees: (session.headingDegrees ?? 0) - mapCameraHeading)
                }
                .annotationTitles(.hidden)
            }
        }
        .mapStyle(.standard(elevation: .realistic, pointsOfInterest: .all, showsTraffic: true))
        .environment(\.colorScheme, session.isNavigating ? .dark : .light)
        .mapControls {
            if !session.isNavigating {
                MapCompass()
                MapPitchToggle()
                MapUserLocationButton()
            }
        }
        .onMapCameraChange(frequency: .continuous) { cameraContext in
            // Only the rider arrow needs this; writing state at frame rate while browsing slows map gestures.
            guard session.isNavigating else { return }
            mapCameraHeading = cameraContext.camera.heading
        }
    }

    // MARK: - Browsing

    private var browseOverlay: some View {
        VStack(spacing: 10) {
            HStack(spacing: 10) {
                Button {
                    searchTarget = .destination
                } label: {
                    HStack(spacing: 12) {
                        Image(systemName: "magnifyingglass").font(.title3)
                        Text("Search here").font(.title3)
                        Spacer()
                        if isCalculatingRoute { ProgressView() }
                    }
                    .foregroundStyle(.secondary)
                    .padding(.horizontal, 18)
                    .padding(.vertical, 14)
                    .background(.background, in: Capsule())
                    .shadow(color: .black.opacity(0.2), radius: 6, y: 2)
                }
                .buttonStyle(.plain)
                Button {
                    isSettingsPresented = true
                } label: {
                    Image(systemName: "slider.horizontal.3")
                        .font(.title3)
                        .frame(width: 52, height: 52)
                        .background(.background, in: Circle())
                        .shadow(color: .black.opacity(0.2), radius: 6, y: 2)
                }
                .buttonStyle(.plain)
            }
            if let routeError {
                Text(routeError)
                    .font(.footnote)
                    .foregroundStyle(.white)
                    .padding(10)
                    .background(Color.red.opacity(0.9), in: RoundedRectangle(cornerRadius: 10))
            }
            Spacer()
        }
        .padding(.horizontal, 16)
    }

    // MARK: - Route preview

    private func previewOverlay(destination: ChosenPlace) -> some View {
        @Bindable var locationAndSim = session.locationAndSim
        return VStack(spacing: 0) {
            PlacesCard(
                startTitle: startPlace?.title,
                destinationTitle: destination.title,
                onEditStart: { searchTarget = .start },
                onEditDestination: { searchTarget = .destination },
                onSwap: swapPlaces,
                onClose: clearRoute
            )
            .padding(.horizontal, 16)
            Spacer()
            if let lookAroundScene {
                HStack {
                    LookAroundPreview(initialScene: lookAroundScene)
                        .frame(width: 150, height: 96)
                        .clipShape(RoundedRectangle(cornerRadius: 14))
                        .overlay(RoundedRectangle(cornerRadius: 14).stroke(.white, lineWidth: 3))
                        .shadow(radius: 4)
                    Spacer()
                }
                .padding(.horizontal, 16)
                .padding(.bottom, 10)
            }
            DriveSheet(
                routes: routes,
                selectedRouteIndex: selectedRouteIndex,
                destination: destination,
                isMockRideEnabled: $locationAndSim.isMockRideEnabled,
                onSelectRoute: selectRoute,
                onStart: startNavigation,
                onOpenSettings: { isSettingsPresented = true }
            )
        }
        .ignoresSafeArea(edges: .bottom)
    }

    // MARK: - Navigation

    private var navigationOverlay: some View {
        VStack(spacing: 0) {
            if let progress = session.progress {
                TurnBanner(progress: progress)
                    .padding(.horizontal, 12)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            Spacer()
            HStack(alignment: .bottom) {
                VStack(alignment: .leading, spacing: 12) {
                    SpeedBubble(speedKmh: session.progress?.speedKmh)
                }
                Spacer()
                VStack(alignment: .trailing, spacing: 12) {
                    if !isFollowingRider {
                        RoundIconButton(systemName: "location.north.line.fill", action: recenterOnRider, tint: .blue)
                    }
                    RoundIconButton(
                        systemName: session.spokenGuidance.isMuted ? "speaker.slash.fill" : "speaker.wave.2.fill",
                        action: { session.spokenGuidance.isMuted.toggle() }
                    )
                }
            }
            .padding(.horizontal, 14)
            .padding(.bottom, 12)
            ETABar(
                progress: session.progress,
                onExit: exitNavigation,
                onOpenSettings: { isSettingsPresented = true }
            )
        }
        .ignoresSafeArea(edges: .bottom)
    }

    // MARK: - Actions

    private func choosePlace(_ place: ChosenPlace?, for target: SearchTarget) {
        switch target {
        case .start:
            startPlace = place
        case .destination:
            guard let place else { return }
            destinationPlace = place
            session.rememberDestination(place)
            loadLookAroundScene(near: place.coordinate)
        }
        Task { await calculateRoutes() }
    }

    /// A place shared from Google Maps / Apple Maps (through the share extension's navcompanion:// link). During a
    /// ride it ends navigation and shows the new route, ready to start.
    private func openSharedLink(_ url: URL) {
        guard let sharedText = SharedPlaceResolver.readSharedText(from: url) else { return }
        searchTarget = nil
        if session.isNavigating { exitNavigation() }
        isCalculatingRoute = true
        Task {
            do {
                let place = try await SharedPlaceResolver.resolvePlace(
                    from: sharedText, near: session.locationAndSim.latestLocation?.coordinate)
                choosePlace(place, for: .destination)
            } catch {
                isCalculatingRoute = false
                routeError = error.localizedDescription
            }
        }
    }

    private func calculateRoutes() async {
        guard let destinationPlace else { return }
        let sourceItem = startPlace?.mapItem ?? MKMapItem.forCurrentLocation()
        isCalculatingRoute = true
        defer { isCalculatingRoute = false }
        do {
            routes = try await RoutePlanner.calculateRoutes(from: sourceItem, to: destinationPlace.mapItem)
            routeError = nil
            selectRoute(0)
        } catch {
            routes = []
            session.clearRoute()
            routeError = "Route failed: \(error.localizedDescription)"
        }
    }

    private func selectRoute(_ routeIndex: Int) {
        guard routes.indices.contains(routeIndex) else { return }
        selectedRouteIndex = routeIndex
        let route = routes[routeIndex]
        session.loadRoute(RoutePlanner.buildRoutePath(from: route), expectedTravelTime: route.expectedTravelTime)
        showWholeRoute(route)
    }

    private func showWholeRoute(_ route: MKRoute) {
        let routeRect = route.polyline.boundingMapRect
        // Extra room at the bottom for the Drive sheet and at the top for the places card.
        let paddedRect = routeRect.insetBy(dx: -routeRect.width * 0.25, dy: -routeRect.height * 0.6)
            .offsetBy(dx: 0, dy: routeRect.height * 0.35)
        withAnimation { mapPosition = .rect(paddedRect) }
    }

    private func swapPlaces() {
        guard let destinationPlace else { return }
        guard let previousStart = startPlace else {
            // Start was "Your location": it cannot become the destination, so keep it as start.
            routeError = "Choose a start point first to swap"
            return
        }
        startPlace = destinationPlace
        self.destinationPlace = previousStart
        loadLookAroundScene(near: previousStart.coordinate)
        Task { await calculateRoutes() }
    }

    private func clearRoute() {
        routes = []
        destinationPlace = nil
        lookAroundScene = nil
        routeError = nil
        session.clearRoute()
        withAnimation { mapPosition = .userLocation(fallback: .automatic) }
    }

    private func loadLookAroundScene(near coordinate: CLLocationCoordinate2D) {
        lookAroundScene = nil
        Task {
            lookAroundScene = await LookAroundLoader.fetchScene(near: coordinate)
        }
    }

    /// A route started from the board: the map shows it as if it was chosen here (the session already navigates it).
    private func showBoardTrip() {
        guard let boardTrip = session.boardTrip, boardTrip.id != shownBoardTripID else { return }
        shownBoardTripID = boardTrip.id
        searchTarget = nil
        startPlace = nil
        destinationPlace = boardTrip.place
        routes = boardTrip.routes
        selectedRouteIndex = 0
        routeError = nil
        isFollowingRider = true
        loadLookAroundScene(near: boardTrip.place.coordinate)
    }

    private func startNavigation() {
        isFollowingRider = true
        session.startNavigation()
    }

    private func exitNavigation() {
        session.stopNavigation()
        if let selectedRoute { showWholeRoute(selectedRoute) }
    }

    private func recenterOnRider() {
        isFollowingRider = true
        followRider()
    }

    /// Heading-up, tilted camera that keeps the rider in the lower part of the screen.
    private func followRider() {
        AppLog.tick.notice("follow navigating=\(session.isNavigating, privacy: .public) following=\(isFollowingRider, privacy: .public) cameraHeading=\(Int(mapCameraHeading), privacy: .public)")
        guard session.isNavigating, isFollowingRider, let riderPosition = session.riderPosition else { return }
        let headingDegrees = session.headingDegrees ?? 0
        let lookAheadCenter = GeoMath.offsetPoint(riderPosition, bearingDegrees: headingDegrees, distanceMeters: 120)
        withAnimation(.linear(duration: 1)) {
            mapPosition = .camera(MapCamera(
                centerCoordinate: CLLocationCoordinate2D(lookAheadCenter),
                distance: 650,
                heading: headingDegrees,
                pitch: 60
            ))
        }
    }
}
