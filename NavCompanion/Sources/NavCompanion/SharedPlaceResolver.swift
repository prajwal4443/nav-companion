import Foundation
@preconcurrency import MapKit

/// Turns shared or pasted text (a Google Maps / Apple Maps link, or coordinates) into a destination.
enum SharedPlaceResolver {
    enum ResolveError: LocalizedError {
        case noPlace
        case notFound(String)
        case linkUnreachable(String)
        case googleLookupFailed(String)

        var errorDescription: String? {
            switch self {
            case .noPlace: "No Google Maps or Apple Maps place in that text"
            case .notFound(let text): "Could not find \"\(text)\""
            case .googleLookupFailed(let text): "Google Maps did not return the place for \"\(text)\". Settings > Last shared link shows each step."
            case .linkUnreachable(let reason): "Could not open the shared link (\(reason)). Try sharing the place again, or paste its name."
            }
        }
    }

    /// The custom link the share extension opens the app with: navcompanion://share?text=<shared text>.
    static let urlScheme = "navcompanion"

    static func buildShareURL(sharedText: String) -> URL? {
        var components = URLComponents()
        components.scheme = urlScheme
        components.host = "share"
        components.queryItems = [URLQueryItem(name: "text", value: sharedText)]
        return components.url
    }

    static func readSharedText(from url: URL) -> String? {
        guard url.scheme == urlScheme else { return nil }
        return URLComponents(url: url, resolvingAgainstBaseURL: false)?.queryItems?.first { $0.name == "text" }?.value
    }

    /// True when the text holds something worth resolving (a link or a coordinate pair).
    static func looksShareable(_ text: String) -> Bool {
        SharedLinkParser.findLink(in: text) != nil || SharedLinkParser.parseCoordinatePair(text) != nil
    }

    static func resolvePlace(from text: String, near biasCoordinate: CLLocationCoordinate2D?) async throws -> ChosenPlace {
        ShareTrace.begin(text)
        var sharedPlace = SharedLinkParser.parseSharedText(text)
        var expandFailure: Error?
        if sharedPlace == nil, let link = SharedLinkParser.findLink(in: text) {
            // A short link (maps.app.goo.gl, maps.apple/p/...): follow its redirects and read the full link.
            do {
                sharedPlace = SharedLinkParser.parseMapsLink(try await ShortLinkExpander.expandLink(link))
            } catch {
                expandFailure = error
            }
        }
        if sharedPlace == nil {
            // Google shares "Name\nAddress\nlink": search for the words around the link.
            // A Google link's words are looked up with Google too (google.com stays reachable when goo.gl is not).
            let words = removeLinks(from: text)
            let isGoogleText = SharedLinkParser.findLink(in: text)?.host?.contains("goo") == true
            if !words.isEmpty { sharedPlace = SharedPlace(searchText: words, isGoogleLink: isGoogleText) }
            ShareTrace.record("searching the shared words: \(words.isEmpty ? "(none)" : words)")
        }
        if sharedPlace == nil, let expandFailure {
            throw ResolveError.linkUnreachable(expandFailure.localizedDescription)
        }
        guard let sharedPlace else { throw ResolveError.noPlace }
        let place = try await buildPlace(from: sharedPlace, near: biasCoordinate)
        ShareTrace.record("destination: \(place.title) at \(place.coordinate.latitude), \(place.coordinate.longitude)")
        return place
    }

    // MARK: - Pieces

    private static func buildPlace(from sharedPlace: SharedPlace, near biasCoordinate: CLLocationCoordinate2D?) async throws -> ChosenPlace {
        if let latitude = sharedPlace.latitude, let longitude = sharedPlace.longitude {
            let coordinate = CLLocationCoordinate2D(latitude: latitude, longitude: longitude)
            let coordinateText = "\(latitude.formatted(.number.precision(.fractionLength(5)))), "
                + "\(longitude.formatted(.number.precision(.fractionLength(5))))"
            if let name = sharedPlace.name, !name.isEmpty {
                return ChosenPlace.makePlace(title: name, subtitle: coordinateText, coordinate: coordinate)
            }
            let address = await lookupAddress(at: coordinate)
            return ChosenPlace.makePlace(title: address ?? "Shared location", subtitle: coordinateText, coordinate: coordinate)
        }
        guard let searchText = sharedPlace.searchText else { throw ResolveError.noPlace }
        // A Google link holding only an address (maps.google.com/?q=<address>&ftid=<place id>): Google's own search
        // knows that exact place; Apple's search often picks another one.
        if sharedPlace.isGoogleLink {
            // A Google link holding only an address (maps.google.com/?q=<address>&ftid=<place id>): only Google's own
            // search knows that exact place, so there is no guessing with Apple's search.
            guard let googlePlace = await lookupWithGoogle(searchText, placeID: sharedPlace.googlePlaceID) else {
                throw ResolveError.googleLookupFailed(searchText)
            }
            let coordinate = CLLocationCoordinate2D(latitude: googlePlace.latitude, longitude: googlePlace.longitude)
            return ChosenPlace.makePlace(title: googlePlace.name, subtitle: searchText, coordinate: coordinate)
        }
        let request = MKLocalSearch.Request()
        request.naturalLanguageQuery = searchText
        let near = sharedPlace.nearLatitude.flatMap { latitude in
            sharedPlace.nearLongitude.map { CLLocationCoordinate2D(latitude: latitude, longitude: $0) }
        } ?? biasCoordinate
        if let near {
            request.region = MKCoordinateRegion(center: near, latitudinalMeters: 50_000, longitudinalMeters: 50_000)
        }
        // A full address ("ground floor, <shop>, No. 155/3, <road>, ..., Bengaluru 560075") can find nothing; drop its
        // leading parts one at a time until something matches.
        var mapItem: MKMapItem?
        var parts = searchText.split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces) }
        while mapItem == nil, !parts.isEmpty {
            request.naturalLanguageQuery = parts.joined(separator: ", ")
            mapItem = try? await MKLocalSearch(request: request).start().mapItems.first
            parts.removeFirst()
            if parts.count < 2 { break }  // a lone "Karnataka 560075" is too vague to navigate to
        }
        ShareTrace.record("Apple search: " + (mapItem.map { "\($0.name ?? "?") for \"\(request.naturalLanguageQuery ?? "")\"" } ?? "no result"))
        guard let mapItem else { throw ResolveError.notFound(searchText) }
        let subtitle = mapItem.placemark.title ?? searchText
        return ChosenPlace(mapItem: mapItem, title: sharedPlace.name ?? mapItem.name ?? searchText, subtitle: subtitle)
    }

    /// Google Maps' search response for `searchText` (the place `placeID` if it is among the results). nil on any
    /// failure, so the caller falls back to Apple's search.
    private static func lookupWithGoogle(_ searchText: String, placeID: String?) async -> (latitude: Double, longitude: Double, name: String)? {
        var components = URLComponents(string: "https://www.google.com/search")!
        components.queryItems = [URLQueryItem(name: "tbm", value: "map"), URLQueryItem(name: "hl", value: "en"),
                                 URLQueryItem(name: "q", value: searchText)]
        var request = URLRequest(url: components.url!, timeoutInterval: 8)
        request.setValue("Mozilla/5.0", forHTTPHeaderField: "User-Agent")
        do {
            let (body, response) = try await URLSession.shared.data(for: request)
            let place = SharedLinkParser.parseGoogleSearchResults(String(decoding: body, as: UTF8.self), placeID: placeID)
            ShareTrace.record("Google search \((response as? HTTPURLResponse)?.statusCode ?? 0), \(body.count) bytes: "
                              + (place.map { "\($0.name) at \($0.latitude), \($0.longitude)" } ?? "no result"))
            return place
        } catch {
            ShareTrace.record("Google search failed: \(error.localizedDescription)")
            return nil
        }
    }

    private static func lookupAddress(at coordinate: CLLocationCoordinate2D) async -> String? {
        let location = CLLocation(latitude: coordinate.latitude, longitude: coordinate.longitude)
        let placemark = try? await CLGeocoder().reverseGeocodeLocation(location).first
        return placemark?.name ?? placemark?.thoroughfare
    }

    /// The shared text without its links: the first two non-empty lines (Google's place name and address).
    private static func removeLinks(from text: String) -> String {
        text.replacingOccurrences(of: #"https?://[^\s<>"]+"#, with: " ", options: .regularExpression)
            .split(whereSeparator: \.isNewline)
            .map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty }
            .prefix(2)
            .joined(separator: ", ")
    }
}
