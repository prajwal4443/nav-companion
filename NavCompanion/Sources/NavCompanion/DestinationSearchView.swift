import SwiftUI
import MapKit

/// Full-screen search for a start or destination: recent places first, live suggestions as you type.
struct DestinationSearchView: View {
    let title: String
    /// Offers "Your location" (for choosing the start).
    let offersCurrentLocation: Bool
    let recentPlaces: RecentPlacesStore
    let biasCoordinate: CLLocationCoordinate2D?
    /// nil means "Your location".
    let onSelect: (ChosenPlace?) -> Void

    @Environment(\.dismiss) private var dismiss
    @State private var placeSearch = PlaceSearch()
    @State private var isSearchActive = true
    @State private var resolvingSuggestionID: UUID?
    @State private var resolveError: String?
    @State private var isResolvingSharedText = false

    var body: some View {
        NavigationStack {
            List {
                if offersCurrentLocation {
                    Button {
                        selectPlace(nil)
                    } label: {
                        PlaceRow(systemImage: "location.fill", iconColor: .blue, title: "Your location", subtitle: "")
                    }
                }
                if SharedPlaceResolver.looksShareable(placeSearch.queryText) {
                    Button {
                        Task { await resolveSharedText(placeSearch.queryText) }
                    } label: {
                        HStack {
                            PlaceRow(systemImage: "link.circle.fill", iconColor: .blue,
                                     title: "Go to this place", subtitle: placeSearch.queryText)
                            if isResolvingSharedText { ProgressView() }
                        }
                    }
                }
                if placeSearch.queryText.isEmpty {
                    pasteRow
                    recentSection
                } else {
                    suggestionSection
                }
                if let errorMessage = resolveError ?? placeSearch.errorMessage ?? recentPlaces.loadError {
                    Text(errorMessage).foregroundStyle(.red).font(.footnote)
                }
            }
            .listStyle(.plain)
            .searchable(
                text: Binding(get: { placeSearch.queryText }, set: { placeSearch.updateQuery($0) }),
                isPresented: $isSearchActive,
                placement: .navigationBarDrawer(displayMode: .always),
                prompt: "Search here"
            )
            .navigationTitle(title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
            }
            .onAppear {
                if let biasCoordinate { placeSearch.biasResults(toward: biasCoordinate) }
            }
        }
    }

    /// Paste a Google Maps / Apple Maps link (or coordinates) copied from another app. PasteButton reads the clipboard
    /// without iOS's "allow paste" prompt.
    private var pasteRow: some View {
        HStack(spacing: 14) {
            Image(systemName: "doc.on.clipboard")
                .font(.title2)
                .foregroundStyle(.blue)
                .frame(width: 32)
            Text("Maps link copied?").foregroundStyle(.secondary)
            Spacer()
            PasteButton(payloadType: String.self) { pastedTexts in
                guard let pastedText = pastedTexts.first else { return }
                Task { @MainActor in await resolveSharedText(pastedText) }
            }
            .labelStyle(.titleAndIcon)
            .buttonBorderShape(.capsule)
            if isResolvingSharedText { ProgressView() }
        }
        .padding(.vertical, 4)
    }

    @ViewBuilder
    private var recentSection: some View {
        if !recentPlaces.places.isEmpty {
            Section("Recent") {
                ForEach(recentPlaces.places) { recentPlace in
                    Button {
                        selectPlace(ChosenPlace.makePlace(
                            title: recentPlace.title,
                            subtitle: recentPlace.subtitle,
                            coordinate: CLLocationCoordinate2D(latitude: recentPlace.latitude, longitude: recentPlace.longitude)
                        ))
                    } label: {
                        PlaceRow(systemImage: "clock.arrow.circlepath", iconColor: .gray,
                                 title: recentPlace.title, subtitle: recentPlace.subtitle,
                                 distanceText: formatDistance(toLatitude: recentPlace.latitude, longitude: recentPlace.longitude))
                    }
                }
            }
        }
    }

    private var suggestionSection: some View {
        Section {
            ForEach(placeSearch.suggestions) { suggestion in
                Button {
                    Task { await resolveSuggestion(suggestion) }
                } label: {
                    HStack {
                        PlaceRow(systemImage: "mappin.circle.fill", iconColor: .red,
                                 title: suggestion.title, subtitle: suggestion.subtitle)
                        if resolvingSuggestionID == suggestion.id { ProgressView() }
                    }
                }
            }
        }
    }

    private func formatDistance(toLatitude latitude: Double, longitude: Double) -> String? {
        guard let biasCoordinate else { return nil }
        let meters = GeoMath.calculateDistanceMeters(
            from: GeoPoint(biasCoordinate), to: GeoPoint(latitude: latitude, longitude: longitude)
        )
        return NavigationFormat.formatDistance(meters)
    }

    private func resolveSuggestion(_ suggestion: PlaceSuggestion) async {
        resolvingSuggestionID = suggestion.id
        defer { resolvingSuggestionID = nil }
        do {
            let mapItem = try await placeSearch.resolvePlace(suggestion)
            selectPlace(ChosenPlace(mapItem: mapItem, title: mapItem.name ?? suggestion.title, subtitle: suggestion.subtitle))
        } catch {
            resolveError = error.localizedDescription
        }
    }

    private func resolveSharedText(_ sharedText: String) async {
        isResolvingSharedText = true
        defer { isResolvingSharedText = false }
        do {
            selectPlace(try await SharedPlaceResolver.resolvePlace(from: sharedText, near: biasCoordinate))
        } catch {
            resolveError = error.localizedDescription
        }
    }

    private func selectPlace(_ place: ChosenPlace?) {
        onSelect(place)
        dismiss()
    }
}

struct PlaceRow: View {
    let systemImage: String
    let iconColor: Color
    let title: String
    let subtitle: String
    var distanceText: String?

    var body: some View {
        HStack(spacing: 14) {
            Image(systemName: systemImage)
                .font(.title2)
                .foregroundStyle(iconColor)
                .frame(width: 32)
            VStack(alignment: .leading, spacing: 2) {
                Text(title).foregroundStyle(.primary).lineLimit(1)
                if !subtitle.isEmpty {
                    Text(subtitle).font(.subheadline).foregroundStyle(.secondary).lineLimit(1)
                }
            }
            Spacer()
            if let distanceText {
                Text(distanceText).font(.subheadline).foregroundStyle(.secondary)
            }
        }
        .padding(.vertical, 4)
    }
}
