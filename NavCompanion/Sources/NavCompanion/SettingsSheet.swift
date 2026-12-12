import SwiftUI

/// Everything that is not driving UI: ESP32 preview and packet inspector, mock ride, voice, BLE, road tiles.
struct SettingsSheet: View {
    @Bindable var session: NavigationSession
    @Environment(\.dismiss) private var dismiss
    @State private var isInspectorExpanded = false

    var body: some View {
        NavigationStack {
            Form {
                displaySection
                mapPackSection
                rideSection
                voiceSection
                bleSection
                boardNotificationsSection
                nearbyRoadsSection
                shareTraceSection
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

    @AppStorage(ShareTrace.storageKey) private var lastShareTrace = ""

    /// What happened to the last place shared from Google Maps / Apple Maps (each step, for tracing wrong results).
    @ViewBuilder
    private var shareTraceSection: some View {
        if !lastShareTrace.isEmpty {
            Section("Last shared link") {
                Text(lastShareTrace)
                    .font(.caption.monospaced())
                    .textSelection(.enabled)
            }
        }
    }

    private var displaySection: some View {
        Section("Packets to the board (\(session.displayProfile.label))") {
            if let frameError = session.frameError {
                Text(frameError).foregroundStyle(.red).font(.footnote)
            }
            DisclosureGroup("Raw BLE packet inspector", isExpanded: $isInspectorExpanded) {
                if let packet = session.latestPacket {
                    Text(String(decoding: packet, as: UTF8.self))
                        .font(.system(.footnote, design: .monospaced))
                        .textSelection(.enabled)
                    LabeledContent("Size", value: "\(packet.count) / \(NavPacketCodec.maxPacketBytes) bytes")
                    LabeledContent("Emit rate", value: session.emittedPacketsPerSecond.formatted(.number.precision(.fractionLength(2))) + " Hz")
                } else {
                    Text("No packet yet. Start navigation.").foregroundStyle(.secondary)
                }
            }
        }
    }

    private var mapPackSection: some View {
        @Bindable var device = session.simulatedESP32
        return Section("Map on ESP32") {
            if let progress = session.mapPackSectionProgress {
                LabeledContent("Sections on board", value: "\(progress.confirmed) / \(progress.total)")
            } else {
                Text(session.routePath == nil ? "No route." : "Building map pack…").foregroundStyle(.secondary)
            }
            if let summary = session.mapPackSummary {
                LabeledContent("Pack size", value: summary)
            }
            LabeledContent("Live mode", value: session.liveMode == .map ? "Own map" : "Pixel fallback")
            Toggle("Pretend map is missing", isOn: $device.isMapForcedMissing)
            if let mapPackError = session.mapPackError {
                Text(mapPackError).foregroundStyle(.orange).font(.footnote)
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
        return Section("ESP32 over BLE") {
            LabeledContent("Status", value: ble.linkState.rawValue)
            if let peripheralName = ble.peripheralName {
                LabeledContent("Device", value: peripheralName)
            }
            LabeledContent("Last packet", value: "\(ble.lastSentByteCount) bytes")
            LabeledContent("Send rate", value: ble.sentPacketsPerSecond.formatted(.number.precision(.fractionLength(2))) + " Hz")
            if let maxLength = ble.maxWithoutResponseLength {
                LabeledContent("Max write (no response)", value: "\(maxLength) bytes")
            }
            if let writeType = ble.lastWriteType {
                LabeledContent("Write type", value: writeType)
            }
            if ble.droppedPacketCount > 0 {
                LabeledContent("Dropped", value: "\(ble.droppedPacketCount)")
            }
            if let bleError = ble.lastError {
                Text(bleError).foregroundStyle(.red).font(.footnote)
            }
        }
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

    private var nearbyRoadsSection: some View {
        @Bindable var roadFetcher = session.roadFetcher
        return Section {
            Toggle("Send nearby roads to ESP32", isOn: $roadFetcher.isEnabled)
            if roadFetcher.routeTileCount > 0 {
                LabeledContent("Saved for offline", value: "\(roadFetcher.savedRouteTileCount) / \(roadFetcher.routeTileCount) tiles")
            }
            if roadFetcher.isWorking {
                LabeledContent("Status", value: "Loading tiles…")
            }
            if let roadsInPacket = session.latestNearbyRoadCount {
                LabeledContent("Roads in last packet", value: "\(roadsInPacket)")
            }
            if let roadError = roadFetcher.lastError {
                Text(roadError).foregroundStyle(.red).font(.footnote)
            }
        } header: {
            Text("Nearby roads (OpenFreeMap)")
        } footer: {
            Text("Tiles along the route are saved on the phone when it is calculated, so the ride works without signal. © OpenMapTiles © OpenStreetMap contributors, via OpenFreeMap.")
        }
    }

    private func describeGPS() -> String {
        guard let location = session.locationAndSim.latestLocation else { return "Waiting for fix" }
        return "± \(Int(location.horizontalAccuracy)) m, \(Int(max(location.speed, 0) * 3.6)) km/h"
    }
}
