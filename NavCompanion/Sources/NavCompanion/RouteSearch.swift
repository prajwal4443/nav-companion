import Foundation
import Observation
import CoreLocation
@preconcurrency import MapKit

extension GeoPoint {
    init(_ coordinate: CLLocationCoordinate2D) {
        self.init(latitude: coordinate.latitude, longitude: coordinate.longitude)
    }
}

extension CLLocationCoordinate2D {
    init(_ point: GeoPoint) {
        self.init(latitude: point.latitude, longitude: point.longitude)
    }
}

enum RoutePlanningError: LocalizedError {
    case placeNotFound(String)
    case noRouteFound
    case missingStart

    var errorDescription: String? {
        switch self {
        case .placeNotFound(let title): "Could not find \"\(title)\""
        case .noRouteFound: "No driving route found"
        case .missingStart: "Choose a start point"
        }
    }
}

struct PlaceSuggestion: Identifiable {
    let id = UUID()
    let title: String
    let subtitle: String
    let completion: MKLocalSearchCompletion
}

/// Autocomplete for one search field, backed by MKLocalSearchCompleter.
@MainActor
@Observable
final class PlaceSearch: NSObject {
    private(set) var queryText = ""
    private(set) var suggestions: [PlaceSuggestion] = []
    private(set) var errorMessage: String?

    private let completer = MKLocalSearchCompleter()

    override init() {
        super.init()
        completer.delegate = self
        completer.resultTypes = [.address, .pointOfInterest]
    }

    /// Called as the user types.
    func updateQuery(_ text: String) {
        queryText = text
        if text.isEmpty {
            completer.cancel()
            suggestions = []
        } else {
            completer.queryFragment = text
        }
    }

    /// Shows the chosen place's name without triggering a new search.
    func showSelection(named name: String) {
        completer.cancel()
        queryText = name
        suggestions = []
    }

    func biasResults(toward coordinate: CLLocationCoordinate2D) {
        completer.region = MKCoordinateRegion(center: coordinate, latitudinalMeters: 50_000, longitudinalMeters: 50_000)
    }

    func resolvePlace(_ suggestion: PlaceSuggestion) async throws -> MKMapItem {
        let request = MKLocalSearch.Request(completion: suggestion.completion)
        let response = try await MKLocalSearch(request: request).start()
        guard let mapItem = response.mapItems.first else {
            throw RoutePlanningError.placeNotFound(suggestion.title)
        }
        return mapItem
    }
}

// The completer delivers results on the main thread it was created on.
extension PlaceSearch: MKLocalSearchCompleterDelegate {
    nonisolated func completerDidUpdateResults(_ completer: MKLocalSearchCompleter) {
        MainActor.assumeIsolated {
            suggestions = completer.results.prefix(6).map {
                PlaceSuggestion(title: $0.title, subtitle: $0.subtitle, completion: $0)
            }
            errorMessage = nil
        }
    }

    nonisolated func completer(_ completer: MKLocalSearchCompleter, didFailWithError error: Error) {
        let message = error.localizedDescription
        MainActor.assumeIsolated {
            errorMessage = message
        }
    }
}

/// Calculates driving routes and converts MKRoute into the platform-free RoutePath.
enum RoutePlanner {
    /// The fastest driving route first, followed by Apple's alternatives.
    @MainActor
    static func calculateRoutes(from source: MKMapItem, to destination: MKMapItem) async throws -> [MKRoute] {
        let request = MKDirections.Request()
        request.source = source
        request.destination = destination
        request.transportType = .automobile
        request.requestsAlternateRoutes = true
        let response = try await MKDirections(request: request).calculate()
        guard !response.routes.isEmpty else { throw RoutePlanningError.noRouteFound }
        return response.routes.sorted { $0.expectedTravelTime < $1.expectedTravelTime }
    }

    static func buildRoutePath(from route: MKRoute) -> RoutePath {
        let routePoints = readCoordinates(of: route.polyline).map(GeoPoint.init)
        var markers: [ManeuverMarker] = []
        var searchStartIndex = 0
        // The route polyline is the concatenation of the step polylines, so each step begins at a route vertex.
        for step in route.steps.dropFirst() where step.polyline.pointCount > 0 && !step.instructions.isEmpty {
            let stepStart = GeoPoint(step.polyline.points()[0].coordinate)
            let vertexIndex = GeoMath.findNearestIndex(of: stepStart, in: routePoints, startingAt: searchStartIndex)
            searchStartIndex = vertexIndex
            markers.append(ManeuverMarker(vertexIndex: vertexIndex, instruction: step.instructions))
        }
        return RoutePath(points: routePoints, markers: markers)
    }

    private static func readCoordinates(of polyline: MKPolyline) -> [CLLocationCoordinate2D] {
        var coordinates = [CLLocationCoordinate2D](repeating: kCLLocationCoordinate2DInvalid, count: polyline.pointCount)
        polyline.getCoordinates(&coordinates, range: NSRange(location: 0, length: polyline.pointCount))
        return coordinates
    }
}

/// A start or destination the user picked (search result, recent place or dropped pin).
struct ChosenPlace {
    let mapItem: MKMapItem
    let title: String
    let subtitle: String

    var coordinate: CLLocationCoordinate2D { mapItem.placemark.coordinate }

    static func makePlace(title: String, subtitle: String, coordinate: CLLocationCoordinate2D) -> ChosenPlace {
        let mapItem = MKMapItem(placemark: MKPlacemark(coordinate: coordinate))
        mapItem.name = title
        return ChosenPlace(mapItem: mapItem, title: title, subtitle: subtitle)
    }
}

struct RecentPlace: Codable, Identifiable, Equatable {
    var id: String { "\(title)|\(latitude)|\(longitude)" }
    let title: String
    let subtitle: String
    let latitude: Double
    let longitude: Double
}

/// The last few destinations, kept in UserDefaults.
@MainActor
@Observable
final class RecentPlacesStore {
    static let storageKey = "recentDestinations"
    static let maxPlaces = 8

    private(set) var places: [RecentPlace] = []
    private(set) var loadError: String?

    init() {
        guard let storedData = UserDefaults.standard.data(forKey: Self.storageKey) else { return }
        do {
            places = try JSONDecoder().decode([RecentPlace].self, from: storedData)
        } catch {
            loadError = "Could not read recent places: \(error.localizedDescription)"
        }
    }

    func rememberPlace(_ place: ChosenPlace) {
        let recentPlace = RecentPlace(
            title: place.title, subtitle: place.subtitle,
            latitude: place.coordinate.latitude, longitude: place.coordinate.longitude
        )
        places.removeAll { $0.title == recentPlace.title && $0.subtitle == recentPlace.subtitle }
        places.insert(recentPlace, at: 0)
        places = Array(places.prefix(Self.maxPlaces))
        do {
            UserDefaults.standard.set(try JSONEncoder().encode(places), forKey: Self.storageKey)
        } catch {
            loadError = "Could not save recent places: \(error.localizedDescription)"
        }
    }
}
