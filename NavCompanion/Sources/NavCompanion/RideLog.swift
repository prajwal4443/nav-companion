import AVFoundation
import Foundation
import UIKit

/// The app's and board's build tags: "0.5 (618b532, 2026-12-20)", written by NavFirmware/build.sh into
/// Firmware/BuildTag.txt when the app is built.
enum BuildTag {
    static let app: String = {
        let tagURL = Bundle.module.url(forResource: "BuildTag", withExtension: "txt", subdirectory: "Firmware")
        let tag = tagURL.flatMap { try? String(contentsOf: $0, encoding: .utf8) }?
            .trimmingCharacters(in: .whitespacesAndNewlines)
        return tag?.isEmpty == false ? tag! : "unknown build"
    }()
}

/// A text log of every ride, to trace what went wrong afterwards: the board's state once a second (BOARD_LOG), the
/// app's position and route state once a second while navigating, and events (Bluetooth link, rerouting, audio route
/// changes such as AirPods disconnecting, the app going to the background). One file a day in Documents/RideLogs,
/// visible in the Files app and shared from Settings > Ride logs. Lines: "HH:mm:ss.SSS source text".
enum RideLog {
    /// Older files are deleted at launch: the newest are kept up to this total.
    static let maxTotalBytes = 200 * 1024 * 1024
    static let directory = URL.documentsDirectory.appending(path: "RideLogs", directoryHint: .isDirectory)

    private static let queue = DispatchQueue(label: "RideLog")
    // Touched only on `queue`.
    nonisolated(unsafe) private static var openFile: (day: String, handle: FileHandle)?
    nonisolated(unsafe) private static var systemObservers: [NSObjectProtocol] = []

    private static let dayFormat = Date.VerbatimFormatStyle(
        format: "\(year: .defaultDigits)-\(month: .twoDigits)-\(day: .twoDigits)", timeZone: .current, calendar: .current)
    private static let timeFormat = Date.VerbatimFormatStyle(
        format: "\(hour: .twoDigits(clock: .twentyFourHour, hourCycle: .zeroBased)):\(minute: .twoDigits):\(second: .twoDigits).\(secondFraction: .fractional(3))",
        timeZone: .current, calendar: .current)

    /// Appends one line. Safe from any thread; the write happens on a background queue.
    static func record(_ source: String, _ text: String) {
        let now = Date()
        queue.async {
            let day = now.formatted(dayFormat)
            guard let handle = openHandle(day: day) else { return }
            let line = "\(now.formatted(timeFormat)) \(source) \(text)\n"
            try? handle.write(contentsOf: Data(line.utf8))
        }
    }

    /// Call once at launch: deletes the oldest files past the size limit, notes the launch, and starts recording
    /// audio route changes and interruptions, and the app's foreground/background changes.
    @MainActor
    static func start() {
        queue.async { deleteOldestFiles() }
        record("app", "launch \(BuildTag.app), iOS \(UIDevice.current.systemVersion)")
        guard systemObservers.isEmpty else { return }
        let center = NotificationCenter.default
        systemObservers = [
            center.addObserver(forName: AVAudioSession.routeChangeNotification, object: nil, queue: nil) { notification in
                record("audio", describeRouteChange(notification))
            },
            center.addObserver(forName: AVAudioSession.interruptionNotification, object: nil, queue: nil) { notification in
                record("audio", describeInterruption(notification))
            },
            center.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: nil) { _ in
                record("app", "background")
            },
            center.addObserver(forName: UIApplication.willEnterForegroundNotification, object: nil, queue: nil) { _ in
                record("app", "foreground")
            },
            center.addObserver(forName: UIApplication.didReceiveMemoryWarningNotification, object: nil, queue: nil) { _ in
                record("app", "memory warning")
            },
            center.addObserver(forName: UIApplication.willTerminateNotification, object: nil, queue: nil) { _ in
                record("app", "terminating")
            },
        ]
    }

    /// The log files, newest first.
    static func listFiles() -> [(url: URL, bytes: Int)] {
        let urls = (try? FileManager.default.contentsOfDirectory(
            at: directory, includingPropertiesForKeys: [.fileSizeKey])) ?? []
        return urls.filter { $0.pathExtension == "log" }
            .sorted { $0.lastPathComponent > $1.lastPathComponent }
            .map { ($0, (try? $0.resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0) }
    }

    static func deleteAllFiles() {
        queue.sync {
            try? openFile?.handle.close()
            openFile = nil
            for file in listFiles() { try? FileManager.default.removeItem(at: file.url) }
        }
    }

    // MARK: - On `queue`

    private static func openHandle(day: String) -> FileHandle? {
        if let openFile, openFile.day == day { return openFile.handle }
        try? openFile?.handle.close()
        openFile = nil
        let url = directory.appending(path: "ride-\(day).log")
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        if !FileManager.default.fileExists(atPath: url.path) {
            FileManager.default.createFile(atPath: url.path, contents: Data("app \(BuildTag.app)\n".utf8))
        }
        guard let handle = try? FileHandle(forWritingTo: url) else { return nil }
        _ = try? handle.seekToEnd()
        openFile = (day, handle)
        return handle
    }

    private static func deleteOldestFiles() {
        var keptBytes = 0
        for file in listFiles() {
            keptBytes += file.bytes
            if keptBytes > maxTotalBytes { try? FileManager.default.removeItem(at: file.url) }
        }
    }

    // MARK: - Describing system events

    private static func describeRouteChange(_ notification: Notification) -> String {
        let reasonValue = notification.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt ?? 0
        let reason = AVAudioSession.RouteChangeReason(rawValue: reasonValue)
        let reasonName: String = switch reason {
        case .newDeviceAvailable: "new device"
        case .oldDeviceUnavailable: "device gone"
        case .categoryChange: "category change"
        case .override: "override"
        case .wakeFromSleep: "wake"
        case .noSuitableRouteForCategory: "no route"
        case .routeConfigurationChange: "configuration change"
        default: "other (\(reasonValue))"
        }
        let previous = (notification.userInfo?[AVAudioSessionRouteChangePreviousRouteKey] as? AVAudioSessionRouteDescription)
            .map(describeOutputs) ?? "?"
        let current = describeOutputs(AVAudioSession.sharedInstance().currentRoute)
        return "route change: \(reasonName); from \(previous) to \(current)"
    }

    private static func describeOutputs(_ route: AVAudioSessionRouteDescription) -> String {
        let outputs = route.outputs.map { "\($0.portName) (\($0.portType.rawValue))" }
        return outputs.isEmpty ? "nothing" : outputs.joined(separator: " + ")
    }

    private static func describeInterruption(_ notification: Notification) -> String {
        let typeValue = notification.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt ?? 0
        let isBegan = AVAudioSession.InterruptionType(rawValue: typeValue) == .began
        return isBegan ? "interruption began" : "interruption ended"
    }
}
