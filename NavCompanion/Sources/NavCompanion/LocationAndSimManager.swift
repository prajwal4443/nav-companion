import Foundation
import Observation
import CoreLocation

/// Supplies the rider's state from real GPS, or from a mock ride that moves along the route.
@MainActor
@Observable
final class LocationAndSimManager: NSObject {
    private(set) var authorizationStatus: CLAuthorizationStatus = .notDetermined
    private(set) var latestLocation: CLLocation?
    private(set) var errorMessage: String?

    var isMockRideEnabled = false {
        didSet { resetMockRide() }
    }
    var mockSpeedKmh = 40.0
    private(set) var mockDistanceAlongRoute = 0.0
    private var lastMockTick: Date?

    private let locationManager = CLLocationManager()

    override init() {
        super.init()
        locationManager.delegate = self
        locationManager.desiredAccuracy = kCLLocationAccuracyBestForNavigation
        locationManager.activityType = .automotiveNavigation
        locationManager.distanceFilter = kCLDistanceFilterNone
        locationManager.pausesLocationUpdatesAutomatically = false
        authorizationStatus = locationManager.authorizationStatus
    }

    /// Starts GPS for the app while it is on screen. Background updates stay off unless navigating.
    /// "Always" is asked for (iOS asks the rider once) so a tap on the board can start a ride while the app is closed.
    func startLocationUpdates() {
        if authorizationStatus == .notDetermined {
            locationManager.requestWhenInUseAuthorization()
        } else if authorizationStatus == .authorizedWhenInUse {
            locationManager.requestAlwaysAuthorization()
        }
        locationManager.startUpdatingLocation()
    }

    /// Stops GPS completely (app went to the background while not navigating).
    func stopLocationUpdates() {
        locationManager.stopUpdatingLocation()
        setBackgroundUpdatesEnabled(false)
    }

    /// While navigating, keeps GPS (and so the app, BLE streaming and the mock ride) running when locked.
    func setBackgroundUpdatesEnabled(_ isEnabled: Bool) {
        locationManager.allowsBackgroundLocationUpdates = isEnabled
        locationManager.showsBackgroundLocationIndicator = isEnabled
        if isEnabled {
            locationManager.startUpdatingLocation()
        }
    }

    func resetMockRide() {
        mockDistanceAlongRoute = 0
        lastMockTick = nil
    }

    func calculateRiderState(on route: RoutePath, now: Date) -> RiderState? {
        if isMockRideEnabled {
            return advanceMockRide(on: route, now: now)
        }
        guard let location = latestLocation else { return nil }
        let hasReliableCourse = location.course >= 0 && location.speed > 1
        return RiderState(
            position: GeoPoint(latitude: location.coordinate.latitude, longitude: location.coordinate.longitude),
            courseDegrees: hasReliableCourse ? location.course : nil,
            speedMetersPerSecond: max(location.speed, 0),
            timestamp: location.timestamp,
            simulatedDistanceAlongRoute: nil
        )
    }

    private func advanceMockRide(on route: RoutePath, now: Date) -> RiderState {
        // Cap the step so a stalled tick doesn't teleport the rider.
        let elapsedSeconds = lastMockTick.map { min(max(now.timeIntervalSince($0), 0), 2) } ?? 0
        lastMockTick = now
        let speedMetersPerSecond = mockSpeedKmh / 3.6
        mockDistanceAlongRoute = min(route.totalDistance, mockDistanceAlongRoute + speedMetersPerSecond * elapsedSeconds)
        let hasFinished = mockDistanceAlongRoute >= route.totalDistance
        return RiderState(
            position: route.findPosition(atDistance: mockDistanceAlongRoute),
            courseDegrees: route.calculateBearing(atDistance: mockDistanceAlongRoute),
            speedMetersPerSecond: hasFinished ? 0 : speedMetersPerSecond,
            timestamp: now,
            simulatedDistanceAlongRoute: mockDistanceAlongRoute
        )
    }
}

// CLLocationManager calls its delegate on the thread it was created on (main).
extension LocationAndSimManager: CLLocationManagerDelegate {
    nonisolated func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
        let status = manager.authorizationStatus
        MainActor.assumeIsolated {
            authorizationStatus = status
        }
    }

    nonisolated func locationManager(_ manager: CLLocationManager, didUpdateLocations locations: [CLLocation]) {
        guard let newest = locations.last else { return }
        MainActor.assumeIsolated {
            latestLocation = newest
            errorMessage = nil
        }
    }

    nonisolated func locationManager(_ manager: CLLocationManager, didFailWithError error: Error) {
        let message = error.localizedDescription
        MainActor.assumeIsolated {
            errorMessage = "Location error: \(message)"
        }
    }
}
