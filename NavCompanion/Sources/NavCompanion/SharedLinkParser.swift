import Foundation

/// What a shared Google Maps / Apple Maps link, or pasted text, points at: a coordinate, a name, or text to search for.
struct SharedPlace: Equatable {
    var latitude: Double?
    var longitude: Double?
    /// The place's name, when the link carries one.
    var name: String?
    /// An address or place name to look up, when the link has no coordinate for the place itself.
    var searchText: String?
    /// Where the shared map was looking (Google's "@lat,lng"), to bias a search for `searchText`.
    var nearLatitude: Double?
    var nearLongitude: Double?
    /// The link came from Google Maps: its `searchText` is best looked up with Google (see `parseGoogleSearchResults`).
    var isGoogleLink = false
    /// Google's place id from the link's ftid= ("0x3bae115da6f17d99:0xbbc811f0bae0a4fb"), to pick the exact result.
    var googlePlaceID: String?

    var hasCoordinate: Bool { latitude != nil && longitude != nil }
}

/// Reads Google Maps and Apple Maps links (place, search and directions links: for directions, the destination) and
/// plain "lat, lng" text. Short links (maps.app.goo.gl, maps.apple/p/...) must be expanded first: see
/// `SharedPlaceResolver`.
enum SharedLinkParser {
    /// The first http(s) link in shared or pasted text ("Lalbagh https://maps.app.goo.gl/abc" -> the link).
    static func findLink(in text: String) -> URL? {
        guard let match = text.range(of: #"https?://[^\s<>"]+"#, options: .regularExpression) else { return nil }
        return URL(string: String(text[match]))
    }

    /// "12.9507, 77.5848" anywhere in the text, inside valid latitude/longitude ranges. Both numbers need decimals
    /// and must stand alone, so an address's "No. 155/3, 19th Cross" is not read as (3, 19).
    static func parseCoordinatePair(_ text: String) -> (latitude: Double, longitude: Double)? {
        let pattern = #"(?<![\w./])(-?\d{1,2}\.\d+)\s*,\s*(-?\d{1,3}\.\d+)(?![\w./])"#
        guard let regex = try? NSRegularExpression(pattern: pattern),
              let match = regex.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              let latitudeRange = Range(match.range(at: 1), in: text),
              let longitudeRange = Range(match.range(at: 2), in: text),
              let latitude = Double(text[latitudeRange]), let longitude = Double(text[longitudeRange]),
              abs(latitude) <= 90, abs(longitude) <= 180 else { return nil }
        return (latitude, longitude)
    }

    /// Pasted or shared text: a Maps link inside it, else a "lat, lng" pair. nil if neither is there.
    static func parseSharedText(_ text: String) -> SharedPlace? {
        if let link = findLink(in: text) { return parseMapsLink(link) }
        if let coordinate = parseCoordinatePair(text) {
            return SharedPlace(latitude: coordinate.latitude, longitude: coordinate.longitude)
        }
        return nil
    }

    /// A Maps link, by priority: the directions' destination, the place's own pin, an explicit coordinate, a name or
    /// address to search, and last where the map was looking. nil if the link says nothing usable (a short link).
    static func parseMapsLink(_ url: URL) -> SharedPlace? {
        let link = url.absoluteString
        let query = parseQueryItems(url)
        let pathParts = url.path.split(separator: "/").map { decodeText(String($0)) }
        let mapCenter = findMapCenter(in: link)
        var place = SharedPlace(nearLatitude: mapCenter?.latitude, nearLongitude: mapCenter?.longitude)
        place.isGoogleLink = url.host?.contains("google.") == true
        place.googlePlaceID = query["ftid"]

        // Directions: daddr/destination, else Google's /maps/dir/<stops...>/ path (the last stop).
        if let destination = query["daddr"] ?? query["destination"] {
            return fillPlace(&place, from: lastStop(of: destination))
        }
        if let dirIndex = pathParts.firstIndex(of: "dir") {
            // The route's own data holds each stop's coordinate as "!1d<lng>!2d<lat>"; the last one is the destination.
            let stops = pathParts[(dirIndex + 1)...].filter { !$0.hasPrefix("@") && !$0.hasPrefix("data=") && !$0.isEmpty }
            if let lastPair = findLastPair(in: link, first: "!1d", second: "!2d") {
                place.latitude = lastPair.second
                place.longitude = lastPair.first
                if let lastStop = stops.last, parseCoordinatePair(lastStop) == nil { place.name = lastStop }
                return place
            }
            if let lastStop = stops.last { return fillPlace(&place, from: lastStop) }
        }

        // Google's place pin: the last "!3d<lat>!4d<lng>" (the "@" part is only where the map was looking).
        let placeName = pathParts.firstIndex(of: "place").flatMap { pathParts.indices.contains($0 + 1) ? pathParts[$0 + 1] : nil }
        if let pin = findLastPair(in: link, first: "!3d", second: "!4d") {
            place.latitude = pin.first
            place.longitude = pin.second
            place.name = placeName ?? query["name"] ?? query["q"].flatMap { parseCoordinatePair($0) == nil ? $0 : nil }
            return place
        }

        // Explicit coordinates: Apple's coordinate= / ll=, Google's q= / query= when they hold one.
        for key in ["coordinate", "ll", "q", "query"] {
            if let value = query[key], let coordinate = parseCoordinatePair(value) {
                place.latitude = coordinate.latitude
                place.longitude = coordinate.longitude
                place.name = query["name"] ?? (key == "ll" || key == "coordinate" ? query["q"] : nil) ?? placeName
                return place
            }
        }

        // A name or address to search for.
        let searchIndex = pathParts.firstIndex(of: "search")
        let searchPathText = searchIndex.flatMap { pathParts.indices.contains($0 + 1) ? pathParts[$0 + 1] : nil }
        if let text = query["address"] ?? query["q"] ?? query["query"] ?? query["name"] ?? placeName ?? searchPathText,
           !text.isEmpty {
            if let coordinate = parseCoordinatePair(text) {
                place.latitude = coordinate.latitude
                place.longitude = coordinate.longitude
            } else {
                place.searchText = text
                place.name = query["name"] ?? placeName
            }
            return place
        }

        // Only where the map was looking: Apple's sll=. Never Google's "@lat,lng": Google centres its map near
        // whoever asks, not on the shared place.
        if !place.isGoogleLink, let center = query["sll"].flatMap(parseCoordinatePair) {
            place.latitude = center.latitude
            place.longitude = center.longitude
            return place
        }
        return nil
    }

    /// One place from Google Maps' search response (google.com/search?tbm=map). Results come in two layouts:
    /// a list entry `[null,null,<lat>,<lng>],"<place id>","<name>"`, or a single answer
    /// `"<place id>",[null,null,<lat>,<lng>],"<address>"` (the name is then the address's first part). Picks the
    /// result with `placeID` when given, else the first.
    static func parseGoogleSearchResults(_ response: String, placeID: String?) -> (latitude: Double, longitude: Double, name: String)? {
        let coordinate = #"\[null,null,(-?\d+\.\d+),(-?\d+\.\d+)\]"#
        let id = #""(0x[0-9a-f]+:0x[0-9a-f]+)""#
        let text = #""((?:[^"\\]|\\.)*)""#
        // (pattern, index of latitude, longitude, place id and name groups, whether the name is an address)
        let layouts: [(pattern: String, latitude: Int, longitude: Int, id: Int, name: Int, isAddress: Bool)] = [
            (coordinate + "," + id + "," + text, 1, 2, 3, 4, false),
            (id + "," + coordinate + "," + text, 2, 3, 1, 4, true),
        ]
        var firstResult: (latitude: Double, longitude: Double, name: String)?
        for layout in layouts {
            guard let regex = try? NSRegularExpression(pattern: layout.pattern) else { continue }
            for match in regex.matches(in: response, range: NSRange(response.startIndex..., in: response)) {
                func capture(_ group: Int) -> String? {
                    Range(match.range(at: group), in: response).map { String(response[$0]) }
                }
                guard let latitude = capture(layout.latitude).flatMap(Double.init),
                      let longitude = capture(layout.longitude).flatMap(Double.init),
                      let resultID = capture(layout.id), let rawName = capture(layout.name),
                      abs(latitude) <= 90, abs(longitude) <= 180 else { continue }
                // The name is a JSON string body (\u0026 and the like): decode it as one.
                var name = (try? JSONDecoder().decode(String.self, from: Data("\"\(rawName)\"".utf8))) ?? rawName
                if layout.isAddress, let firstPart = name.split(separator: ",").first {
                    name = firstPart.trimmingCharacters(in: .whitespaces)
                }
                let result = (latitude: latitude, longitude: longitude, name: name)
                if let placeID, resultID == placeID { return result }
                if firstResult == nil { firstResult = result }
            }
        }
        return firstResult
    }

    // MARK: - Pieces

    private static func fillPlace(_ place: inout SharedPlace, from stop: String) -> SharedPlace? {
        guard !stop.isEmpty else { return nil }
        if let coordinate = parseCoordinatePair(stop) {
            place.latitude = coordinate.latitude
            place.longitude = coordinate.longitude
        } else {
            place.searchText = stop
        }
        return place
    }

    /// Google lets daddr chain stops with "+to:"; the destination is the last.
    private static func lastStop(of destination: String) -> String {
        let stops = destination.components(separatedBy: "+to:").flatMap { $0.components(separatedBy: " to:") }
        return stops.last?.trimmingCharacters(in: .whitespaces) ?? destination
    }

    /// Query items, with '+' read as a space (as Maps links write it).
    private static func parseQueryItems(_ url: URL) -> [String: String] {
        guard let components = URLComponents(url: url, resolvingAgainstBaseURL: false) else { return [:] }
        var items: [String: String] = [:]
        for item in components.percentEncodedQueryItems ?? [] {
            guard let value = item.value else { continue }
            items[item.name.lowercased()] = decodeText(value)
        }
        return items
    }

    private static func decodeText(_ text: String) -> String {
        let spaced = text.replacingOccurrences(of: "+", with: " ")
        return (spaced.removingPercentEncoding ?? spaced).trimmingCharacters(in: .whitespaces)
    }

    /// Google's "@12.95,77.58,17z" (where the map was looking).
    private static func findMapCenter(in link: String) -> (latitude: Double, longitude: Double)? {
        guard let atRange = link.range(of: #"@-?\d+(\.\d+)?,-?\d+(\.\d+)?"#, options: .regularExpression) else { return nil }
        return parseCoordinatePair(String(link[atRange].dropFirst()))
    }

    /// The last "<first><number><second><number>" in the link, e.g. "!3d12.95!4d77.58".
    private static func findLastPair(in link: String, first: String, second: String) -> (first: Double, second: Double)? {
        let pattern = NSRegularExpression.escapedPattern(for: first) + #"(-?\d+(?:\.\d+)?)"#
            + NSRegularExpression.escapedPattern(for: second) + #"(-?\d+(?:\.\d+)?)"#
        guard let regex = try? NSRegularExpression(pattern: pattern) else { return nil }
        let matches = regex.matches(in: link, range: NSRange(link.startIndex..., in: link))
        guard let match = matches.last,
              let firstRange = Range(match.range(at: 1), in: link), let secondRange = Range(match.range(at: 2), in: link),
              let firstValue = Double(link[firstRange]), let secondValue = Double(link[secondRange]) else { return nil }
        return (firstValue, secondValue)
    }
}
