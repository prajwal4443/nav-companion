import SwiftUI
@preconcurrency import MapKit

/// White card at the top: "Your location" → destination, with swap and close.
struct PlacesCard: View {
    let startTitle: String?
    let destinationTitle: String
    let onEditStart: () -> Void
    let onEditDestination: () -> Void
    let onSwap: () -> Void
    let onClose: () -> Void

    var body: some View {
        HStack(alignment: .center, spacing: 12) {
            VStack(spacing: 4) {
                Image(systemName: "circle.inset.filled").foregroundStyle(.blue)
                Image(systemName: "ellipsis").rotationEffect(.degrees(90)).foregroundStyle(.secondary).font(.caption)
                Image(systemName: "mappin.and.ellipse").foregroundStyle(.red)
            }
            .font(.title3)
            VStack(alignment: .leading, spacing: 0) {
                Button(action: onEditStart) {
                    Text(startTitle ?? "Your location")
                        .font(.title3)
                        .foregroundStyle(startTitle == nil ? Color.blue : Color.primary)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.vertical, 10)
                }
                Divider()
                Button(action: onEditDestination) {
                    Text(destinationTitle)
                        .font(.title3)
                        .foregroundStyle(.primary)
                        .lineLimit(1)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.vertical, 10)
                }
            }
            .buttonStyle(.plain)
            VStack(spacing: 18) {
                Button(action: onClose) { Image(systemName: "xmark") }
                Button(action: onSwap) { Image(systemName: "arrow.up.arrow.down") }
            }
            .font(.title3.weight(.semibold))
            .foregroundStyle(.primary)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 8)
        .background(.background, in: RoundedRectangle(cornerRadius: 22))
        .shadow(color: .black.opacity(0.2), radius: 8, y: 2)
    }
}

/// Bottom sheet on the route preview: route choices, Start, mock ride, settings.
struct DriveSheet: View {
    let routes: [MKRoute]
    let selectedRouteIndex: Int
    let destination: ChosenPlace
    @Binding var isMockRideEnabled: Bool
    let onSelectRoute: (Int) -> Void
    let onStart: () -> Void
    let onOpenSettings: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Capsule().fill(Color.secondary.opacity(0.4)).frame(width: 40, height: 5).frame(maxWidth: .infinity)
            HStack(alignment: .firstTextBaseline) {
                Text("Drive").font(.largeTitle.weight(.semibold))
                Spacer()
                Button(action: onOpenSettings) {
                    Image(systemName: "slider.horizontal.3")
                        .font(.title3)
                        .frame(width: 44, height: 44)
                        .background(Color.secondary.opacity(0.15), in: Circle())
                }
                .buttonStyle(.plain)
            }
            Text(destination.subtitle.isEmpty ? destination.title : "\(destination.title), \(destination.subtitle)")
                .font(.subheadline)
                .foregroundStyle(.secondary)
                .lineLimit(1)
            if routes.count > 1 {
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 10) {
                        ForEach(routes.indices, id: \.self) { routeIndex in
                            routeChip(routes[routeIndex], index: routeIndex)
                        }
                    }
                }
            } else if let onlyRoute = routes.first {
                routeSummary(onlyRoute)
            }
            HStack(spacing: 12) {
                Button(action: onStart) {
                    Label("Start", systemImage: "location.north.fill")
                        .font(.title3.weight(.semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 28)
                        .padding(.vertical, 14)
                        .background(NavigationColors.bannerGreen, in: Capsule())
                }
                Toggle(isOn: $isMockRideEnabled) {
                    Label("Mock ride", systemImage: "figure.outdoor.cycle")
                }
                .toggleStyle(.button)
                .buttonBorderShape(.capsule)
                .font(.headline)
            }
        }
        .padding(.horizontal, 20)
        .padding(.top, 10)
        .padding(.bottom, 24)
        .background(.background, in: UnevenRoundedRectangle(topLeadingRadius: 24, topTrailingRadius: 24))
        .shadow(color: .black.opacity(0.15), radius: 10, y: -2)
    }

    private func routeSummary(_ route: MKRoute) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 8) {
            Text(NavigationFormat.formatDuration(route.expectedTravelTime))
                .font(.title.weight(.semibold))
                .foregroundStyle(NavigationColors.etaGreen)
            Text("(\(NavigationFormat.formatDistance(route.distance)))").font(.title3).foregroundStyle(.secondary)
        }
    }

    private func routeChip(_ route: MKRoute, index: Int) -> some View {
        let isSelected = index == selectedRouteIndex
        return Button {
            onSelectRoute(index)
        } label: {
            VStack(alignment: .leading, spacing: 2) {
                Text(NavigationFormat.formatDuration(route.expectedTravelTime))
                    .font(.headline)
                    .foregroundStyle(isSelected ? NavigationColors.etaGreen : .primary)
                Text(NavigationFormat.formatDistance(route.distance)).font(.caption).foregroundStyle(.secondary)
                if !route.name.isEmpty {
                    Text("via \(route.name)").font(.caption).foregroundStyle(.secondary).lineLimit(1)
                }
            }
            .padding(.horizontal, 14)
            .padding(.vertical, 10)
            .frame(minWidth: 110, alignment: .leading)
            .background(isSelected ? NavigationColors.previewRouteBlue.opacity(0.12) : Color.secondary.opacity(0.08),
                        in: RoundedRectangle(cornerRadius: 14))
            .overlay(RoundedRectangle(cornerRadius: 14)
                .stroke(isSelected ? NavigationColors.previewRouteBlue : .clear, lineWidth: 2))
        }
        .buttonStyle(.plain)
    }
}

/// "23 min" bubble placed on the route line.
struct RouteTimeBubble: View {
    let seconds: TimeInterval

    var body: some View {
        Text(NavigationFormat.formatDuration(seconds))
            .font(.headline)
            .foregroundStyle(.white)
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
            .background(NavigationColors.previewRouteBlue, in: RoundedRectangle(cornerRadius: 8))
    }
}

enum LookAroundLoader {
    /// Apple's street-level imagery near `coordinate`, or nil where Apple has none. A failed request is
    /// treated the same as "no imagery here": the preview card is simply not shown.
    @MainActor
    static func fetchScene(near coordinate: CLLocationCoordinate2D) async -> MKLookAroundScene? {
        try? await MKLookAroundSceneRequest(coordinate: coordinate).scene
    }
}

extension MKRoute {
    /// A point halfway along the route polyline, for the time bubble.
    var midpointCoordinate: CLLocationCoordinate2D {
        polyline.points()[polyline.pointCount / 2].coordinate
    }
}
