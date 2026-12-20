import SwiftUI

/// Everything that is not driving UI: ESP32 preview and packet inspector, mock ride, voice, BLE, road tiles.
struct SettingsSheet: View {
    @Bindable var session: NavigationSession
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            Form {
                rideSection
                voiceSection
                bleSection
                Section {
                    NavigationLink("Notifications") { notificationSettings }
                }
                boardFirmwareSection
                mapDataSection
                Section {
                    NavigationLink("Ride logs") { RideLogList() }
                } footer: {
                    Text("App \(BuildTag.app)")
                }
            }
            .navigationTitle("Settings")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                }
            }
        }
    }

    private var rideSection: some View {
        @Bindable var locationAndSim = session.locationAndSim
        return Section("Ride") {
            Toggle("Mock ride (ignore real GPS)", isOn: $locationAndSim.isMockRideEnabled)
            if locationAndSim.isMockRideEnabled {
                LabeledContent("Mock speed", value: "\(Int(locationAndSim.mockSpeedKmh)) km/h")
                Slider(value: $locationAndSim.mockSpeedKmh, in: 10...120, step: 5)
            }
            LabeledContent("GPS", value: describeGPS())
            if let locationError = locationAndSim.errorMessage {
                Text(locationError).foregroundStyle(.red).font(.footnote)
            }
            if session.isOffRoute {
                Text("Off route (> \(Int(NavigationSession.offRouteThresholdMeters)) m from the line)")
                    .foregroundStyle(.orange).font(.footnote)
            }
        }
    }

    private var voiceSection: some View {
        @Bindable var spokenGuidance = session.spokenGuidance
        return Section("Voice guidance") {
            Toggle("Mute", isOn: $spokenGuidance.isMuted)
            if let audioError = spokenGuidance.audioError {
                Text(audioError).foregroundStyle(.red).font(.footnote)
            }
        }
    }

    private var bleSection: some View {
        let ble = session.bleManager
        return Section("Board") {
            LabeledContent("Status", value: ble.linkState.rawValue)
            if let peripheralName = ble.peripheralName {
                LabeledContent("Device", value: peripheralName)
            }
            LabeledContent(ble.isNightDimmingEnabled ? "Day brightness" : "Brightness", value: "\(ble.boardBrightnessPercent)%")
            brightnessSlider(get: { ble.boardBrightnessPercent }, set: ble.setBoardBrightness)
            Toggle("Dim at night", isOn: Binding(get: { ble.isNightDimmingEnabled }, set: ble.setNightDimmingEnabled))
            if ble.isNightDimmingEnabled {
                LabeledContent("Night brightness", value: "\(ble.boardNightBrightnessPercent)%")
                brightnessSlider(get: { ble.boardNightBrightnessPercent }, set: ble.setBoardNightBrightness)
                if let sunTimes = ble.sentSunTimes {
                    Text("Night from \(SunTimes.formatMinute(sunTimes.sunsetMinute)) to \(SunTimes.formatMinute(sunTimes.sunriseMinute)) (sunset and sunrise here). The board switches by itself.")
                        .font(.footnote).foregroundStyle(.secondary)
                } else {
                    Text("Night from 18:30 to 06:00 until the phone has a location.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
            }
            if let bleError = ble.lastError {
                Text(bleError).foregroundStyle(.red).font(.footnote)
            }
            if let frameError = session.frameError {
                Text(frameError).foregroundStyle(.red).font(.footnote)
            }
        }
    }

    private func brightnessSlider(get: @escaping () -> Int, set: @escaping (Int) -> Void) -> some View {
        Slider(value: Binding(get: { Double(get()) }, set: { set(Int($0)) }), in: 10...100, step: 5) {
            Text("Brightness")
        } minimumValueLabel: {
            Image(systemName: "sun.min")
        } maximumValueLabel: {
            Image(systemName: "sun.max.fill")
        }
    }

    private var boardFirmwareSection: some View {
        let updater = session.firmwareUpdater
        let boardMD5 = session.bleManager.boardFirmwareMD5
        return Section {
            LabeledContent("On the board", value: session.bleManager.boardBuildTag
                ?? boardMD5.map { "before 0.5 (\($0.prefix(8)))" } ?? "Unknown")
            LabeledContent("In this app", value: updater.bundledMD5 == nil ? "None" : BuildTag.app)
            switch updater.phase {
            case .sending:
                ProgressView(value: updater.sentFraction) {
                    Text("Sending \(Int(updater.sentFraction * 100))%")
                }
                Button("Cancel", role: .destructive) { updater.cancelUpdate() }
            case .restarting:
                LabeledContent("Status", value: "Board restarting…")
            case .finished:
                LabeledContent("Status", value: "Updated")
            case .failed(let reason):
                Text(reason).foregroundStyle(.red).font(.footnote)
            case .idle:
                EmptyView()
            }
            if !updater.isBusy {
                if updater.isUpdateAvailable {
                    Button("Update board") { updater.startUpdate() }
                        .disabled(session.isNavigating)
                } else if boardMD5 != nil, updater.bundledMD5 != nil {
                    LabeledContent("Status", value: "Up to date")
                }
            }
        } header: {
            Text("Board firmware")
        } footer: {
            Text("Takes about a minute; keep the app open and the phone near the board. Not during a ride. If the new "
                 + "firmware cannot start or reach the phone, the board goes back to the old one when restarted. "
                 + "\"Unknown\" on the board: pair it again (Bluetooth > Forget This Device).")
        }
    }

    /// Everything about the board's notifications: on/off, unlisted apps, and each app.
    private var notificationSettings: some View {
        Form {
            boardNotificationsSection
        }
        .navigationTitle("Notifications")
        .navigationBarTitleDisplayMode(.inline)
    }

    private var boardNotificationsSection: some View {
        let ble = session.bleManager
        let seenApps = ble.knownNotificationApps.sorted { NotificationAppCatalog.lookupAppName($0) < NotificationAppCatalog.lookupAppName($1) }
        let otherApps = NotificationAppCatalog.commonApps.map(\.bundleIdentifier).filter { !ble.knownNotificationApps.contains($0) }
        return Group {
            Section {
                if ble.linkState == .ready && !ble.hasNotificationAppsChannel {
                    Text("This board was paired before it could take an app list. In Settings > Bluetooth, tap (i) next to it, Forget This Device, then reconnect and pair again.")
                        .foregroundStyle(.orange).font(.footnote)
                }
                Toggle("Show notifications on the board", isOn: Binding(
                    get: { ble.areBoardNotificationsEnabled },
                    set: { ble.setBoardNotificationsEnabled($0) }
                ))
                if ble.areBoardNotificationsEnabled {
                    Toggle("Show apps not in this list", isOn: Binding(
                        get: { ble.isUnlistedAppAllowed },
                        set: { ble.setUnlistedAppsAllowed($0) }
                    ))
                    HStack {
                        Button("Turn all on") { ble.setAllNotificationApps(seenApps + otherApps, isAllowed: true) }
                        Spacer()
                        Button("Turn all off") { ble.setAllNotificationApps(seenApps + otherApps, isAllowed: false) }
                    }
                    .buttonStyle(.borderless)
                }
            } header: {
                Text("Notifications on the board")
            } footer: {
                Text("Allowed apps show a 10-second banner on the board, riding or not; tap it to open, swipe it sideways to put it away. Swipe down from the board's top edge for all of them. Calls show unless notifications are off. iOS does not let apps list your installed apps, so the board adds each app here when it first gets a notification from it.")
            }
            if ble.areBoardNotificationsEnabled {
            Section("Seen on this phone") {
                if seenApps.isEmpty {
                    Text("None yet.").foregroundStyle(.secondary)
                }
                ForEach(seenApps, id: \.self) { bundleIdentifier in
                    notificationAppToggle(bundleIdentifier)
                }
            }
            Section("Common apps") {
                ForEach(otherApps, id: \.self) { bundleIdentifier in
                    notificationAppToggle(bundleIdentifier)
                }
            }
            }
        }
    }

    private func notificationAppToggle(_ bundleIdentifier: String) -> some View {
        let ble = session.bleManager
        return Toggle(isOn: Binding(
            get: { ble.isNotificationAppAllowed(bundleIdentifier) },
            set: { ble.setNotificationApp(bundleIdentifier, isAllowed: $0) }
        )) {
            VStack(alignment: .leading) {
                Text(NotificationAppCatalog.lookupAppName(bundleIdentifier))
                Text(bundleIdentifier).font(.caption2).foregroundStyle(.secondary)
            }
        }
    }

    private var mapDataSection: some View {
        let roadFetcher = session.roadFetcher
        return Section {
            if roadFetcher.routeTileCount > 0 {
                LabeledContent("Saved for offline", value: "\(roadFetcher.savedRouteTileCount) / \(roadFetcher.routeTileCount) tiles")
            }
            if roadFetcher.isWorking {
                LabeledContent("Status", value: "Loading tiles…")
            }
            if let roadError = roadFetcher.lastError {
                Text(roadError).foregroundStyle(.red).font(.footnote)
            }
        } header: {
            Text("Map data")
        } footer: {
            Text("Roads along the route are saved on the phone when it is calculated, so the ride works without signal. © OpenMapTiles © OpenStreetMap contributors, via OpenFreeMap.")
        }
    }

    private func describeGPS() -> String {
        guard let location = session.locationAndSim.latestLocation else { return "Waiting for fix" }
        return "± \(Int(location.horizontalAccuracy)) m, \(Int(max(location.speed, 0) * 3.6)) km/h"
    }
}

/// The ride logs (RideLog), newest first, each shared as a file; also in the Files app under On My iPhone.
struct RideLogList: View {
    @State private var files = RideLog.listFiles()
    @State private var isConfirmingDelete = false

    var body: some View {
        Form {
            Section {
                if files.isEmpty {
                    Text("No logs yet").foregroundStyle(.secondary)
                }
                ForEach(files, id: \.url) { file in
                    ShareLink(item: file.url) {
                        LabeledContent(file.url.deletingPathExtension().lastPathComponent,
                                       value: ByteCountFormatter.string(fromByteCount: Int64(file.bytes), countStyle: .file))
                    }
                }
            } footer: {
                Text("One file a day: the board's state and the phone's position every second while connected or "
                     + "navigating, plus link, reroute and audio events. Older files are deleted past "
                     + "\(RideLog.maxTotalBytes / 1024 / 1024) MB.")
            }
            if !files.isEmpty {
                Button("Delete all logs", role: .destructive) { isConfirmingDelete = true }
            }
        }
        .navigationTitle("Ride logs")
        .refreshable { files = RideLog.listFiles() }
        .confirmationDialog("Delete all ride logs?", isPresented: $isConfirmingDelete, titleVisibility: .visible) {
            Button("Delete", role: .destructive) {
                RideLog.deleteAllFiles()
                files = RideLog.listFiles()
            }
        }
    }
}
