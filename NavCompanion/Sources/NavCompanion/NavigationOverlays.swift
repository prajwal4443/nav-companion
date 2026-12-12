import SwiftUI

/// Formatting shared by the navigation UI.
enum NavigationFormat {
    static func formatDistance(_ meters: Double) -> String {
        if meters < 1000 {
            let roundedMeters = meters < 100 ? Int((meters / 10).rounded()) * 10 : Int((meters / 50).rounded()) * 50
            return "\(roundedMeters) m"
        }
        return (meters / 1000).formatted(.number.precision(.fractionLength(1))) + " km"
    }

    static func formatDuration(_ seconds: TimeInterval) -> String {
        let totalMinutes = max(1, Int((seconds / 60).rounded()))
        if totalMinutes < 60 { return "\(totalMinutes) min" }
        let hours = totalMinutes / 60
        let minutes = totalMinutes % 60
        return minutes == 0 ? "\(hours) hr" : "\(hours) hr \(minutes) min"
    }

    static func formatArrivalTime(afterSeconds seconds: TimeInterval, now: Date = Date()) -> String {
        now.addingTimeInterval(seconds).formatted(date: .omitted, time: .shortened)
    }
}

enum NavigationColors {
    static let bannerGreen = Color(red: 0.05, green: 0.42, blue: 0.36)
    static let bannerGreenDark = Color(red: 0.03, green: 0.33, blue: 0.28)
    static let routeBlue = Color(red: 0.0, green: 0.85, blue: 1.0)
    static let previewRouteBlue = Color(red: 0.25, green: 0.2, blue: 0.95)
    static let etaGreen = Color(red: 0.2, green: 0.8, blue: 0.4)
}

/// Big green turn instruction at the top, with a smaller "Then …" tab underneath.
struct TurnBanner: View {
    let progress: NavigationProgress

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            mainInstruction
            if let followingManeuver = progress.followingManeuver, progress.nextManeuver?.turn != .finish {
                HStack(spacing: 8) {
                    Text("Then").font(.title3.weight(.medium))
                    Image(systemName: followingManeuver.turn.symbolName).font(.title3.weight(.bold))
                }
                .foregroundStyle(.white)
                .padding(.horizontal, 18)
                .padding(.vertical, 10)
                .background(NavigationColors.bannerGreenDark,
                            in: UnevenRoundedRectangle(bottomLeadingRadius: 18, bottomTrailingRadius: 18))
                .padding(.leading, 0)
            }
        }
    }

    private var mainInstruction: some View {
        let nextManeuver = progress.nextManeuver
        return HStack(alignment: .center, spacing: 16) {
            VStack(spacing: 4) {
                Image(systemName: (nextManeuver?.turn ?? .straight).symbolName)
                    .font(.system(size: 40, weight: .bold))
                Text(NavigationFormat.formatDistance(progress.distanceToNextManeuver))
                    .font(.headline)
            }
            .frame(minWidth: 70)
            VStack(alignment: .leading, spacing: 2) {
                if nextManeuver?.turn == .finish {
                    Text("Arrive at").font(.title3)
                    Text("destination").font(.title.weight(.bold))
                } else {
                    Text(nextManeuver?.turn == .straight ? "continue on" : "towards").font(.title3)
                    Text(nextManeuver?.label ?? "the route")
                        .font(.title.weight(.bold))
                        .lineLimit(2)
                        .minimumScaleFactor(0.6)
                }
            }
            Spacer(minLength: 0)
        }
        .foregroundStyle(.white)
        .padding(.horizontal, 18)
        .padding(.vertical, 16)
        .background(NavigationColors.bannerGreen, in: RoundedRectangle(cornerRadius: 22))
    }
}

/// Black bar at the bottom: exit button, time left, distance left and arrival time.
struct ETABar: View {
    let progress: NavigationProgress?
    let onExit: () -> Void
    let onOpenSettings: () -> Void

    var body: some View {
        HStack {
            RoundIconButton(systemName: "xmark", action: onExit, isOutlined: true)
            Spacer()
            VStack(spacing: 4) {
                if let progress {
                    Text(NavigationFormat.formatDuration(progress.remainingSeconds))
                        .font(.system(size: 32, weight: .semibold))
                        .foregroundStyle(NavigationColors.etaGreen)
                    Text("\(NavigationFormat.formatDistance(progress.remainingDistance)) • \(NavigationFormat.formatArrivalTime(afterSeconds: progress.remainingSeconds))")
                        .font(.title3)
                        .foregroundStyle(.gray)
                } else {
                    Text("Starting…").font(.title2).foregroundStyle(.gray)
                }
            }
            Spacer()
            RoundIconButton(systemName: "slider.horizontal.3", action: onOpenSettings, isOutlined: true)
        }
        .padding(.horizontal, 20)
        .padding(.top, 18)
        .padding(.bottom, 8)
        .background(Color.black, in: UnevenRoundedRectangle(topLeadingRadius: 24, topTrailingRadius: 24))
    }
}

/// Round dark button used on the navigation screen.
struct RoundIconButton: View {
    let systemName: String
    let action: () -> Void
    var isOutlined = false
    var tint: Color = .white

    var body: some View {
        Button(action: action) {
            Image(systemName: systemName)
                .font(.title2.weight(.semibold))
                .foregroundStyle(tint)
                .frame(width: 58, height: 58)
                .background(Color.black.opacity(isOutlined ? 1 : 0.85), in: Circle())
                .overlay(Circle().stroke(Color.gray.opacity(isOutlined ? 0.6 : 0), lineWidth: 1.5))
        }
        .buttonStyle(.plain)
    }
}

/// Current speed in a dark circle (bottom-left, like car navigation apps).
struct SpeedBubble: View {
    let speedKmh: Double?

    var body: some View {
        VStack(spacing: 0) {
            Text(speedKmh.map { "\(Int($0.rounded()))" } ?? "--")
                .font(.title2.weight(.bold))
            Text("km/h").font(.caption.weight(.semibold))
        }
        .foregroundStyle(.white)
        .frame(width: 70, height: 70)
        .background(Color.black.opacity(0.9), in: Circle())
    }
}

/// The rider's arrow on the map while navigating.
struct RiderPuck: View {
    /// Rider heading minus map camera heading, so the arrow points the right way on screen.
    let relativeHeadingDegrees: Double

    var body: some View {
        Image(systemName: "location.north.fill")
            .font(.system(size: 30, weight: .bold))
            .foregroundStyle(.white)
            .padding(10)
            .background(Circle().fill(Color.blue))
            .overlay(Circle().stroke(.white, lineWidth: 3))
            .shadow(radius: 4)
            .rotationEffect(.degrees(relativeHeadingDegrees))
    }
}
