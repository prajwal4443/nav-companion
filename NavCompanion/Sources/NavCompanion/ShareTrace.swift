import Foundation

/// The steps of the last shared-place lookup, shown under Settings > "Last shared link" (and in the system log), so a
/// wrong or slow result can be traced to the step that failed.
enum ShareTrace {
    static let storageKey = "lastShareTrace"

    static func begin(_ sharedText: String) {
        UserDefaults.standard.set("", forKey: storageKey)
        record("shared: \(sharedText.prefix(300))")
    }

    static func record(_ step: String) {
        let time = Date.now.formatted(date: .omitted, time: .standard)
        let previous = UserDefaults.standard.string(forKey: storageKey) ?? ""
        UserDefaults.standard.set(previous + "\(time)  \(step)\n", forKey: storageKey)
        AppLog.tick.notice("share: \(step, privacy: .public)")
    }
}
