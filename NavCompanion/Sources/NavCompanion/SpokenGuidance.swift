import Foundation
import Observation
import AVFoundation

/// Speaks turn instructions: once ~400 m before a maneuver and once just before it.
@MainActor
@Observable
final class SpokenGuidance: NSObject {
    static let earlyAnnouncementMeters = 400.0
    static let finalAnnouncementMeters = 50.0

    static let mutedKey = "spokenGuidanceMuted"

    /// Kept across rides and launches, like a setting.
    var isMuted = UserDefaults.standard.bool(forKey: SpokenGuidance.mutedKey) {
        didSet { UserDefaults.standard.set(isMuted, forKey: Self.mutedKey) }
    }
    private(set) var audioError: String?

    private let synthesizer = AVSpeechSynthesizer()
    private var announcedKeys: Set<String> = []

    override init() {
        super.init()
        synthesizer.delegate = self
    }

    func reset() {
        announcedKeys = []
        synthesizer.stopSpeaking(at: .immediate)
    }

    /// Said when a new route replaces the one the rider left.
    func announceRerouting() {
        guard !isMuted else { return }
        reset()
        speak("Rerouting")
    }

    func announceIfNeeded(maneuver: RouteManeuver?, distanceMeters: Double) {
        guard !isMuted, let maneuver else { return }
        let stage: String
        let phrase: String
        if distanceMeters <= Self.finalAnnouncementMeters {
            stage = "final"
            phrase = Self.describeManeuver(maneuver)
        } else if distanceMeters <= Self.earlyAnnouncementMeters {
            stage = "early"
            let roundedMeters = Int((distanceMeters / 50).rounded()) * 50
            phrase = "In \(roundedMeters) meters, \(Self.describeManeuver(maneuver).lowercasedFirstLetter())"
        } else {
            return
        }
        let announcementKey = "\(Int(maneuver.distanceAlongRoute))-\(stage)"
        guard announcedKeys.insert(announcementKey).inserted else { return }
        speak(phrase)
    }

    static func describeManeuver(_ maneuver: RouteManeuver) -> String {
        let street = maneuver.label
        switch maneuver.turn {
        case .left: return "Turn left onto \(street)"
        case .right: return "Turn right onto \(street)"
        case .slightLeft: return "Keep left towards \(street)"
        case .slightRight: return "Keep right towards \(street)"
        case .uTurn: return "Make a U-turn"
        case .straight: return "Continue onto \(street)"
        case .finish: return "You have arrived at your destination"
        }
    }

    private func speak(_ phrase: String) {
        do {
            // Ducks music while speaking; deactivated again when the utterance finishes.
            try AVAudioSession.sharedInstance().setCategory(.playback, mode: .voicePrompt, options: [.duckOthers])
            try AVAudioSession.sharedInstance().setActive(true)
            audioError = nil
        } catch {
            audioError = "Voice guidance audio error: \(error.localizedDescription)"
        }
        synthesizer.speak(AVSpeechUtterance(string: phrase))
    }
}

extension SpokenGuidance: AVSpeechSynthesizerDelegate {
    nonisolated func speechSynthesizer(_ synthesizer: AVSpeechSynthesizer, didFinish utterance: AVSpeechUtterance) {
        // Lets other audio return to full volume. Failure only means music stays ducked until the next prompt.
        try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
    }
}

private extension String {
    func lowercasedFirstLetter() -> String {
        prefix(1).lowercased() + dropFirst()
    }
}
