import Foundation
import Observation
import CoreBluetooth
import CoreLocation

/// BLE central that finds the ESP32 display and writes navigation packets to it.
@MainActor
@Observable
final class BLEManager: NSObject {
    static let serviceUUID = CBUUID(string: "587C9166-9DA8-43DC-8BBD-4DA9A9897193")
    static let characteristicUUID = CBUUID(string: "88D963F5-DDFA-4215-B30B-841BDE64755E")
    /// Map-pack chunks, phone → ESP32 (write without response). Optional: older firmware may not have it.
    static let mapChunkCharacteristicUUID = CBUUID(string: "4A1AB872-568D-4F51-8037-9A97A388D284")
    /// Which map sections the ESP32 holds, ESP32 → phone (notify).
    static let statusCharacteristicUUID = CBUUID(string: "654DF2F3-B17D-411E-8CA5-7956899900CE")
    /// The phone's clock, phone → ESP32 once per connect, for the board's home screen. Optional: older firmware lacks it.
    static let clockCharacteristicUUID = CBUUID(string: "0C31E335-FD3C-4967-BFF6-607214EF532A")
    /// Notification apps, both ways: the phone writes the apps it blocks, the board notifies the apps it has seen
    /// notifications from (newline-separated bundle identifiers). The board pairs with the phone to read iOS's
    /// notifications, and iOS caches a paired board's characteristics: one paired before this existed needs
    /// "Forget This Device" and pairing again.
    static let notificationAppsCharacteristicUUID = CBUUID(string: "08A01A65-E402-4C9A-99AF-EB54F9C89C58")
    /// Board control, both ways (BoardControl): the phone writes its status and firmware-update commands; the board
    /// serves its firmware's MD5 (read) and notifies update progress.
    static let controlCharacteristicUUID = CBUUID(string: "88B0CFF8-F7B5-451D-BC27-BE4816FA94E2")
    /// Firmware-image chunks during an update, phone → board (write without response).
    static let firmwareDataCharacteristicUUID = CBUUID(string: "39DF647A-7EA3-485D-AB93-D318C2E3EFA1")

    enum LinkState: String {
        case idle = "Idle"
        case bluetoothOff = "Bluetooth off"
        case unauthorized = "Bluetooth not allowed"
        case unsupported = "BLE unsupported"
        case scanning = "Scanning for ESP32…"
        case connecting = "Connecting…"
        case discovering = "Discovering service…"
        case ready = "Connected"
        case reconnecting = "Reconnecting…"
    }

    private(set) var linkState: LinkState = .idle
    private(set) var peripheralName: String?
    private(set) var lastSentByteCount = 0
    private(set) var sentPacketsPerSecond = 0.0
    private(set) var maxWithoutResponseLength: Int?
    private(set) var lastWriteType: String?
    private(set) var droppedPacketCount = 0
    /// The newest navigation packet that found iOS's send buffer full. It goes out first when there is room again,
    /// ahead of map and firmware chunks: dropping it instead starved the board of packets for a whole map transfer
    /// (48 s), and the board fell back to its home screen. A newer packet replaces a waiting one.
    @ObservationIgnored private var waitingPacket: Data?
    private(set) var lastError: String?
    /// Latest map status the board notified (nil until it sends one, and after a disconnect).
    private(set) var latestStatus: ESP32Status?
    /// Apps the board has reported notifications from, kept across launches (bundle identifiers, sorted).
    private(set) var knownNotificationApps: [String] = UserDefaults.standard.stringArray(forKey: "boardNotificationKnownApps") ?? []
    /// The rider's choice per app (true = show on the board); apps without one follow `isUnlistedAppAllowed`.
    private(set) var notificationAppChoices: [String: Bool] =
        UserDefaults.standard.dictionary(forKey: "boardNotificationAppChoices") as? [String: Bool] ?? [:]
    /// Off: the board shows no notifications at all, calls included.
    private(set) var areBoardNotificationsEnabled = UserDefaults.standard.object(forKey: "boardNotificationsEnabled") as? Bool ?? true
    /// Whether apps the rider has not switched either way show on the board.
    private(set) var isUnlistedAppAllowed = UserDefaults.standard.object(forKey: "boardNotificationUnlistedAllowed") as? Bool ?? true
    /// The board's backlight in percent (by day, when night dimming is on), kept across launches and sent on every connect.
    private(set) var boardBrightnessPercent = UserDefaults.standard.object(forKey: "boardBrightnessPercent") as? Int ?? 100
    /// Whether the board dims itself between sunset and sunrise, and to what level.
    private(set) var isNightDimmingEnabled = UserDefaults.standard.bool(forKey: "boardNightDimmingEnabled")
    private(set) var boardNightBrightnessPercent = UserDefaults.standard.object(forKey: "boardNightBrightnessPercent") as? Int ?? 30
    /// Today's sun times sent with the last schedule; nil until the phone has had a location fix.
    private(set) var sentSunTimes: SunTimes?
    /// Only read for its last known location (the app already has permission for navigation).
    private let lastLocationReader = CLLocationManager()
    /// False while connected to a board whose characteristics iOS cached before the notification-apps one existed.
    private(set) var hasNotificationAppsChannel = false
    /// Called when iOS has room again for a write without response (after `isReadyForMapChunk` was false).
    @ObservationIgnored var onReadyForMapChunk: (() -> Void)?
    /// The same, for firmware chunks during an update.
    @ObservationIgnored var onReadyForFirmwareChunk: (() -> Void)?
    /// Called with each FIRMWARE_STATUS the board notifies.
    @ObservationIgnored var onFirmwareStatus: ((BoardFirmwareStatus) -> Void)?
    /// Called once the control channel is usable on a new connection (the phone status goes out then).
    @ObservationIgnored var onControlChannelReady: (() -> Void)?
    /// Called with the place the rider tapped in the board's recent-places list.
    @ObservationIgnored var onRecentPlaceChosen: ((RecentPlace) -> Void)?
    /// The recent places the board shows, in its order; sent on every connect and whenever they change.
    @ObservationIgnored private var boardRecentPlaces: [RecentPlace] = []
    /// MD5 of the firmware the connected board runs (nil before it is read, or on firmware without the control channel).
    private(set) var boardFirmwareMD5: String?
    /// The connected board's build tag, e.g. "0.5 (618b532, 2026-12-20)" (nil before it is read, or on older firmware).
    private(set) var boardBuildTag: String?

    private var centralManager: CBCentralManager?
    private var targetPeripheral: CBPeripheral?
    private var writeCharacteristic: CBCharacteristic?
    private var mapChunkCharacteristic: CBCharacteristic?
    private var notificationAppsCharacteristic: CBCharacteristic?
    private var controlCharacteristic: CBCharacteristic?
    private var firmwareDataCharacteristic: CBCharacteristic?
    private var sendRateMeter = RateMeter()
    /// When iOS first reported a write limit too small for a map chunk (nil while chunks fit). Right after a connection
    /// (a restored one especially) iOS can report 20 bytes until the MTU exchange is done, so only a limit that stays
    /// small is an error.
    private var smallWriteLimitSince: Date?
    static let smallWriteLimitGraceSeconds = 5.0

    /// iOS keeps the board's connection for this app while it is closed, and starts the app in the background
    /// when the board sends something (a tapped recent place). Not after the rider swipes the app away.
    static let restoreIdentifier = "NavCompanionBoard"

    /// Creates the central manager (this is when iOS asks for Bluetooth permission). Called at launch, so a
    /// background launch by iOS gets its connection back.
    func activate() {
        guard centralManager == nil else { return }
        centralManager = CBCentralManager(
            delegate: self, queue: nil, options: [CBCentralManagerOptionRestoreIdentifierKey: Self.restoreIdentifier])
    }

    /// Writes one packet. Without-response when it fits the negotiated MTU, otherwise with-response (long write).
    func sendPacket(_ packet: Data) {
        guard linkState == .ready, let peripheral = targetPeripheral, let characteristic = writeCharacteristic else { return }
        let withoutResponseLimit = peripheral.maximumWriteValueLength(for: .withoutResponse)
        maxWithoutResponseLength = withoutResponseLimit

        let writeType: CBCharacteristicWriteType
        if characteristic.properties.contains(.writeWithoutResponse), packet.count <= withoutResponseLimit {
            guard peripheral.canSendWriteWithoutResponse else {
                if waitingPacket != nil { droppedPacketCount += 1 }
                waitingPacket = packet
                return
            }
            writeType = .withoutResponse
        } else if characteristic.properties.contains(.write) {
            writeType = .withResponse
        } else {
            droppedPacketCount += 1
            lastError = "Packet \(packet.count) B exceeds MTU (\(withoutResponseLimit) B) and characteristic has no write-with-response"
            return
        }

        peripheral.writeValue(packet, for: characteristic, type: writeType)
        lastWriteType = writeType == .withoutResponse ? "without response" : "with response"
        lastSentByteCount = packet.count
        let now = Date()
        sendRateMeter.recordEvent(at: now)
        sentPacketsPerSecond = sendRateMeter.calculateRate(now: now)
    }

    /// True when the connected board can receive map chunks.
    var isMapChannelReady: Bool {
        linkState == .ready && mapChunkCharacteristic != nil
    }

    /// True when a map chunk written now would be accepted by iOS rather than dropped, and no navigation packet is
    /// waiting to go first.
    var isReadyForMapChunk: Bool {
        isMapChannelReady && waitingPacket == nil && targetPeripheral?.canSendWriteWithoutResponse == true
    }

    /// Writes one map chunk without response. Returns false when it could not be sent right now
    /// (not connected, no map channel, or the radio's send buffer is full); the transfer re-sends later.
    func sendMapChunk(_ chunk: Data) -> Bool {
        guard isMapChannelReady, let peripheral = targetPeripheral, let characteristic = mapChunkCharacteristic,
              waitingPacket == nil, peripheral.canSendWriteWithoutResponse else { return false }
        let withoutResponseLimit = peripheral.maximumWriteValueLength(for: .withoutResponse)
        guard chunk.count <= withoutResponseLimit else {
            let since = smallWriteLimitSince ?? Date()
            smallWriteLimitSince = since
            if Date().timeIntervalSince(since) >= Self.smallWriteLimitGraceSeconds {
                // Still small: connect again, which makes iOS read the board's MTU (512) afresh.
                lastError = "Map chunk \(chunk.count) B exceeds MTU (\(withoutResponseLimit) B); reconnecting"
                smallWriteLimitSince = nil
                centralManager?.cancelPeripheralConnection(peripheral)
            }
            return false
        }
        smallWriteLimitSince = nil
        peripheral.writeValue(chunk, for: characteristic, type: .withoutResponse)
        return true
    }

    var isControlChannelReady: Bool {
        linkState == .ready && controlCharacteristic != nil
    }

    /// Writes one board-control message (with response, so they arrive in order).
    func sendControlMessage(_ message: Data) {
        guard isControlChannelReady, let peripheral = targetPeripheral, let controlCharacteristic else { return }
        peripheral.writeValue(message, for: controlCharacteristic, type: .withResponse)
    }

    /// True when a firmware chunk written now would be accepted by iOS rather than dropped.
    var isReadyForFirmwareChunk: Bool {
        isControlChannelReady && firmwareDataCharacteristic != nil && waitingPacket == nil
            && targetPeripheral?.canSendWriteWithoutResponse == true
    }

    /// Writes one firmware chunk without response; false when iOS has no room right now (sent again later).
    func sendFirmwareChunk(_ chunk: Data) -> Bool {
        guard isReadyForFirmwareChunk, let peripheral = targetPeripheral, let firmwareDataCharacteristic else { return false }
        peripheral.writeValue(chunk, for: firmwareDataCharacteristic, type: .withoutResponse)
        return true
    }

    func isNotificationAppAllowed(_ bundleIdentifier: String) -> Bool {
        notificationAppChoices[bundleIdentifier] ?? isUnlistedAppAllowed
    }

    /// Shows or hides an app's notifications on the board, and tells a connected board at once.
    func setNotificationApp(_ bundleIdentifier: String, isAllowed: Bool) {
        notificationAppChoices[bundleIdentifier] = isAllowed
        UserDefaults.standard.set(notificationAppChoices, forKey: "boardNotificationAppChoices")
        sendNotificationAppRules()
    }

    func setBoardNotificationsEnabled(_ isEnabled: Bool) {
        areBoardNotificationsEnabled = isEnabled
        UserDefaults.standard.set(isEnabled, forKey: "boardNotificationsEnabled")
        sendNotificationAppRules()
    }

    func setBoardBrightness(_ percent: Int) {
        guard percent != boardBrightnessPercent else { return }
        boardBrightnessPercent = percent
        UserDefaults.standard.set(percent, forKey: "boardBrightnessPercent")
        sendBacklightSchedule()
    }

    func setNightDimmingEnabled(_ isEnabled: Bool) {
        isNightDimmingEnabled = isEnabled
        UserDefaults.standard.set(isEnabled, forKey: "boardNightDimmingEnabled")
        sendBacklightSchedule()
    }

    func setBoardNightBrightness(_ percent: Int) {
        guard percent != boardNightBrightnessPercent else { return }
        boardNightBrightnessPercent = percent
        UserDefaults.standard.set(percent, forKey: "boardNightBrightnessPercent")
        sendBacklightSchedule()
    }

    /// The board switches between the day and night levels by itself at today's sunrise and sunset here. Without a
    /// location yet it gets 06:00 and 18:30; the next connect after a fix corrects them.
    private func sendBacklightSchedule() {
        if let coordinate = lastLocationReader.location?.coordinate {
            sentSunTimes = SunTimes.calculateSunTimes(on: Date(), latitude: coordinate.latitude, longitude: coordinate.longitude)
        }
        let sunTimes = sentSunTimes ?? SunTimes(sunriseMinute: 6 * 60, sunsetMinute: 18 * 60 + 30)
        var message = Data([BoardControl.brightness, UInt8(boardBrightnessPercent),
                            UInt8(isNightDimmingEnabled ? boardNightBrightnessPercent : 0)])
        for minute in [sunTimes.sunriseMinute, sunTimes.sunsetMinute] {
            message.append(contentsOf: [UInt8(minute & 0xFF), UInt8(minute >> 8)])
        }
        sendControlMessage(message)
    }

    /// Switches every app in `bundleIdentifiers`, and apps not listed yet, the same way.
    func setAllNotificationApps(_ bundleIdentifiers: [String], isAllowed: Bool) {
        for bundleIdentifier in bundleIdentifiers {
            notificationAppChoices[bundleIdentifier] = isAllowed
        }
        UserDefaults.standard.set(notificationAppChoices, forKey: "boardNotificationAppChoices")
        setUnlistedAppsAllowed(isAllowed)
    }

    func setUnlistedAppsAllowed(_ isAllowed: Bool) {
        isUnlistedAppAllowed = isAllowed
        UserDefaults.standard.set(isAllowed, forKey: "boardNotificationUnlistedAllowed")
        sendNotificationAppRules()
    }

    /// Board rules, newline-separated: "OFF" for no notifications at all; else the apps switched off; or, when
    /// unlisted apps are hidden, "ALLOW" and then the apps switched on (calls show in both).
    private func sendNotificationAppRules() {
        guard let peripheral = targetPeripheral, let characteristic = notificationAppsCharacteristic else { return }
        let ruleLines: [String]
        if !areBoardNotificationsEnabled {
            ruleLines = ["OFF"]
        } else if isUnlistedAppAllowed {
            ruleLines = notificationAppChoices.filter { !$0.value }.keys.sorted()
        } else {
            ruleLines = ["ALLOW"] + notificationAppChoices.filter { $0.value }.keys.sorted()
        }
        let rules = Data(ruleLines.joined(separator: "\n").utf8)
        if rules.count > 512 {
            lastError = "Too many app choices for the board (\(rules.count) of 512 bytes); some are left out"
        }
        peripheral.writeValue(rules.prefix(512), for: characteristic, type: .withResponse)
    }

    /// The board's recent-places list; sent now when connected, otherwise on the next connect.
    func setBoardRecentPlaces(_ places: [RecentPlace]) {
        let shownPlaces = Array(places.prefix(BoardControl.maxRecentPlaces))
        guard shownPlaces != boardRecentPlaces else { return }
        boardRecentPlaces = shownPlaces
        sendRecentPlaces()
    }

    /// Tells the board why the route to a tapped place did not start.
    func sendRouteFailure(_ reason: String) {
        var message = Data([BoardControl.routeFailed])
        message.append(contentsOf: Self.convertToBoardText(reason, maxBytes: BoardControl.maxMessageBytes - 1))
        sendControlMessage(message)
    }

    /// RECENT_PLACE per place: kind, index, count, title, 0, subtitle; a lone message with count 0 for none.
    private func sendRecentPlaces() {
        guard isControlChannelReady else { return }
        let count = UInt8(boardRecentPlaces.count)
        guard count > 0 else {
            sendControlMessage(Data([BoardControl.recentPlace, 0, 0]))
            return
        }
        for (index, place) in boardRecentPlaces.enumerated() {
            var message = Data([BoardControl.recentPlace, UInt8(index), count])
            let title = Self.convertToBoardText(place.title, maxBytes: 60)
            message.append(contentsOf: title)
            message.append(0)
            let subtitleRoom = BoardControl.maxMessageBytes - message.count
            message.append(contentsOf: Self.convertToBoardText(place.subtitle, maxBytes: subtitleRoom))
            sendControlMessage(message)
        }
    }

    /// The board's fonts are ASCII only: other scripts are spelled in Latin letters ("ಬೆಂಗಳೂರು" -> "bengaluru"),
    /// cut to `maxBytes` of UTF-8 (the board replaces anything still outside ASCII).
    static func convertToBoardText(_ text: String, maxBytes: Int) -> [UInt8] {
        let latinText = text.applyingTransform(.toLatin, reverse: false) ?? text
        var boardText = latinText.applyingTransform(.stripDiacritics, reverse: false) ?? latinText
        while boardText.utf8.count > maxBytes { boardText.removeLast() }
        return Array(boardText.utf8)
    }

    /// BOARD_INFO (its firmware's MD5 and build tag), BOARD_LOG, RECENT_PLACE_CHOSEN or FIRMWARE_STATUS, told apart
    /// by the first byte.
    private func receiveControlMessage(_ message: Data) {
        let bytes = [UInt8](message)
        if bytes.first == BoardControl.boardLog {
            RideLog.record("board", String(decoding: bytes.dropFirst(), as: UTF8.self))
        } else if bytes.first == BoardControl.boardInfo {
            let md5Length = 32
            boardFirmwareMD5 = String(decoding: bytes.dropFirst().prefix(md5Length), as: UTF8.self)
            let tag = String(decoding: bytes.dropFirst(1 + md5Length), as: UTF8.self)
            boardBuildTag = tag.isEmpty ? nil : tag
            RideLog.record("link", "board firmware \(boardBuildTag ?? "before 0.5"), md5 \(boardFirmwareMD5 ?? "?")")
        } else if bytes.first == BoardControl.recentPlaceChosen {
            // The index is into the list the board was sent last, which is this one (the board gets every change).
            guard bytes.count == 2, boardRecentPlaces.indices.contains(Int(bytes[1])) else {
                sendRouteFailure("That place is no longer in the list")
                return
            }
            onRecentPlaceChosen?(boardRecentPlaces[Int(bytes[1])])
        } else if let status = BoardFirmwareStatus.decodeStatus(bytes) {
            onFirmwareStatus?(status)
        }
    }

    private func recordNotificationApps(_ listBytes: Data) {
        let reportedApps = String(decoding: listBytes, as: UTF8.self).split(separator: "\n").map(String.init)
        let mergedApps = Set(knownNotificationApps).union(reportedApps).sorted()
        guard mergedApps != knownNotificationApps else { return }
        knownNotificationApps = mergedApps
        UserDefaults.standard.set(mergedApps, forKey: "boardNotificationKnownApps")
    }

    private func forgetCharacteristics() {
        smallWriteLimitSince = nil
        waitingPacket = nil
        writeCharacteristic = nil
        mapChunkCharacteristic = nil
        notificationAppsCharacteristic = nil
        controlCharacteristic = nil
        firmwareDataCharacteristic = nil
        boardFirmwareMD5 = nil
        boardBuildTag = nil
        hasNotificationAppsChannel = false
        latestStatus = nil
    }

    private func startScanning() {
        guard let centralManager, centralManager.state == .poweredOn else { return }
        linkState = .scanning
        centralManager.scanForPeripherals(withServices: [Self.serviceUUID])
    }

    private func connectPeripheral(_ peripheral: CBPeripheral) {
        centralManager?.stopScan()
        targetPeripheral = peripheral
        peripheralName = peripheral.name
        peripheral.delegate = self
        linkState = .connecting
        centralManager?.connect(peripheral)
    }

    /// Drops a peripheral that turned out not to be our display and goes back to scanning.
    private func abandonPeripheral(_ peripheral: CBPeripheral, reason: String) {
        lastError = reason
        targetPeripheral = nil
        forgetCharacteristics()
        centralManager?.cancelPeripheralConnection(peripheral)
        startScanning()
    }

    private func handleStateChange(_ state: CBManagerState) {
        switch state {
        case .poweredOn:
            if let restoredPeripheral = targetPeripheral {
                // Restored by iOS after it closed the app: carry on with the board it kept.
                if restoredPeripheral.state == .connected {
                    linkState = .discovering
                    restoredPeripheral.discoverServices([Self.serviceUUID])
                } else {
                    linkState = .reconnecting
                    centralManager?.connect(restoredPeripheral)
                }
                return
            }
            let alreadyConnected = centralManager?.retrieveConnectedPeripherals(withServices: [Self.serviceUUID]) ?? []
            if let peripheral = alreadyConnected.first {
                connectPeripheral(peripheral)
            } else {
                startScanning()
            }
        case .poweredOff:
            forgetCharacteristics()
            linkState = .bluetoothOff
        case .unauthorized:
            linkState = .unauthorized
        case .unsupported:
            linkState = .unsupported
        default:
            linkState = .idle
        }
    }

    private func handleDisconnect(_ peripheral: CBPeripheral, error: Error?) {
        forgetCharacteristics()
        RideLog.record("link", "disconnected: \(error?.localizedDescription ?? "no error")")
        guard peripheral.identifier == targetPeripheral?.identifier else { return }
        if let error {
            lastError = "Disconnected: \(error.localizedDescription)"
        }
        // A pending connect never times out, so the ESP32 reconnects automatically when it is back in range.
        linkState = .reconnecting
        centralManager?.connect(peripheral)
    }

    private func handleServicesDiscovered(_ peripheral: CBPeripheral, error: Error?) {
        if let error {
            abandonPeripheral(peripheral, reason: "Service discovery failed: \(error.localizedDescription)")
            return
        }
        guard let service = peripheral.services?.first(where: { $0.uuid == Self.serviceUUID }) else {
            abandonPeripheral(peripheral, reason: "Navigation service not found on \(peripheral.name ?? "device")")
            return
        }
        peripheral.discoverCharacteristics(
            [Self.characteristicUUID, Self.mapChunkCharacteristicUUID, Self.statusCharacteristicUUID,
             Self.clockCharacteristicUUID, Self.notificationAppsCharacteristicUUID, Self.controlCharacteristicUUID,
             Self.firmwareDataCharacteristicUUID],
            for: service
        )
    }

    private func handleCharacteristicsDiscovered(_ peripheral: CBPeripheral, service: CBService, error: Error?) {
        if let error {
            abandonPeripheral(peripheral, reason: "Characteristic discovery failed: \(error.localizedDescription)")
            return
        }
        guard let characteristic = service.characteristics?.first(where: { $0.uuid == Self.characteristicUUID }) else {
            abandonPeripheral(peripheral, reason: "Navigation characteristic not found")
            return
        }
        writeCharacteristic = characteristic
        mapChunkCharacteristic = service.characteristics?.first { $0.uuid == Self.mapChunkCharacteristicUUID }
        if let statusCharacteristic = service.characteristics?.first(where: { $0.uuid == Self.statusCharacteristicUUID }) {
            peripheral.setNotifyValue(true, for: statusCharacteristic)
        }
        if let clockCharacteristic = service.characteristics?.first(where: { $0.uuid == Self.clockCharacteristicUUID }) {
            peripheral.writeValue(Self.encodeClock(now: Date()), for: clockCharacteristic, type: .withResponse)
        }
        notificationAppsCharacteristic = service.characteristics?.first { $0.uuid == Self.notificationAppsCharacteristicUUID }
        hasNotificationAppsChannel = notificationAppsCharacteristic != nil
        if let notificationAppsCharacteristic {
            peripheral.setNotifyValue(true, for: notificationAppsCharacteristic)
            peripheral.readValue(for: notificationAppsCharacteristic)
            sendNotificationAppRules()
        }
        controlCharacteristic = service.characteristics?.first { $0.uuid == Self.controlCharacteristicUUID }
        firmwareDataCharacteristic = service.characteristics?.first { $0.uuid == Self.firmwareDataCharacteristicUUID }
        if let controlCharacteristic {
            peripheral.setNotifyValue(true, for: controlCharacteristic)
            peripheral.readValue(for: controlCharacteristic)
        }
        maxWithoutResponseLength = peripheral.maximumWriteValueLength(for: .withoutResponse)
        lastError = nil
        linkState = .ready
        if controlCharacteristic != nil {
            sendBacklightSchedule()
            sendRecentPlaces()
            onControlChannelReady?()
        }
    }

    /// Board clock layout, little-endian: unix seconds i64, UTC offset seconds i32, uses 24-hour clock u8.
    static func encodeClock(now: Date) -> Data {
        var encoded = Data()
        withUnsafeBytes(of: Int64(now.timeIntervalSince1970.rounded()).littleEndian) { encoded.append(contentsOf: $0) }
        withUnsafeBytes(of: Int32(TimeZone.current.secondsFromGMT(for: now)).littleEndian) { encoded.append(contentsOf: $0) }
        let hourFormat = DateFormatter.dateFormat(fromTemplate: "j", options: 0, locale: .current) ?? "HH"
        encoded.append(hourFormat.contains("a") ? 0 : 1)
        return encoded
    }
}

// Created with queue: nil, so all central and peripheral callbacks arrive on the main queue.
extension BLEManager: @preconcurrency CBCentralManagerDelegate {
    /// iOS started the app in the background for the board: the board it was connected to (or connecting to) comes back
    /// here, before centralManagerDidUpdateState.
    func centralManager(_ central: CBCentralManager, willRestoreState dict: [String: Any]) {
        let restoredPeripherals = dict[CBCentralManagerRestoredStatePeripheralsKey] as? [CBPeripheral] ?? []
        guard let peripheral = restoredPeripherals.first else { return }
        targetPeripheral = peripheral
        peripheralName = peripheral.name
        peripheral.delegate = self
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        let state = central.state
        let stateNames: [CBManagerState: String] = [.poweredOn: "on", .poweredOff: "off", .unauthorized: "not allowed", .resetting: "resetting"]
        RideLog.record("link", "Bluetooth \(stateNames[state] ?? "state \(state.rawValue)")")
        handleStateChange(state)
    }

    func centralManager(
        _ central: CBCentralManager,
        didDiscover peripheral: CBPeripheral,
        advertisementData: [String: Any],
        rssi RSSI: NSNumber
    ) {
        guard targetPeripheral == nil else { return }
        connectPeripheral(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        RideLog.record("link", "connected to \(peripheral.name ?? "board")")
        peripheralName = peripheral.name
        linkState = .discovering
        peripheral.discoverServices([Self.serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        let message = error?.localizedDescription ?? "unknown error"
        RideLog.record("link", "connect failed: \(message)")
        lastError = "Connect failed: \(message)"
        targetPeripheral = nil
        startScanning()
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        handleDisconnect(peripheral, error: error)
    }
}

extension BLEManager: @preconcurrency CBPeripheralDelegate {
    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        handleServicesDiscovered(peripheral, error: error)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        handleCharacteristicsDiscovered(peripheral, service: service, error: error)
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        if characteristic.uuid == Self.controlCharacteristicUUID, error == nil, let message = characteristic.value {
            receiveControlMessage(message)
            return
        }
        if characteristic.uuid == Self.notificationAppsCharacteristicUUID, error == nil, let listBytes = characteristic.value {
            recordNotificationApps(listBytes)
            return
        }
        guard characteristic.uuid == Self.statusCharacteristicUUID, error == nil, let statusBytes = characteristic.value else { return }
        // A malformed status is ignored; the previous one stays until a valid one arrives.
        if let status = ESP32Status.decodeStatus(statusBytes) {
            latestStatus = status
        }
    }

    func peripheralIsReady(toSendWriteWithoutResponse peripheral: CBPeripheral) {
        if let packet = waitingPacket {
            waitingPacket = nil
            sendPacket(packet)
        }
        onReadyForMapChunk?()
        onReadyForFirmwareChunk?()
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        guard let error else { return }
        let message = error.localizedDescription
        lastError = "Write failed: \(message)"
    }
}
