import CoreTelephony
import Foundation
import Network
import UIKit

/// Tells the board the phone's battery and network: on connect, when either changes, and once a minute.
/// iOS gives apps no signal strength, so the board shows the network type (5G, LTE, Wi-Fi) or "no data", not bars.
@MainActor
final class PhoneStatusReporter {
    static let repeatSeconds = 60.0

    private let bleManager: BLEManager
    private let pathMonitor = NWPathMonitor()
    private let telephonyInfo = CTTelephonyNetworkInfo()
    /// PHONE_STATUS network byte: 0 unknown, 1 none, 2 Wi-Fi, 3 cellular.
    private var networkCode: UInt8 = 0
    private var repeatTask: Task<Void, Never>?

    init(bleManager: BLEManager) {
        self.bleManager = bleManager
    }

    func start() {
        guard repeatTask == nil else { return }
        UIDevice.current.isBatteryMonitoringEnabled = true
        for name in [UIDevice.batteryLevelDidChangeNotification, UIDevice.batteryStateDidChangeNotification] {
            NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                MainActor.assumeIsolated { self?.sendStatus() }
            }
        }
        pathMonitor.pathUpdateHandler = { [weak self] path in
            let code: UInt8 = path.status != .satisfied ? 1 : path.usesInterfaceType(.cellular) ? 3 : 2
            Task { @MainActor in
                self?.networkCode = code
                self?.sendStatus()
            }
        }
        pathMonitor.start(queue: .global(qos: .utility))
        bleManager.onControlChannelReady = { [weak self] in self?.sendStatus() }
        repeatTask = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(Self.repeatSeconds))
                self?.sendStatus()
            }
        }
    }

    func sendStatus() {
        guard bleManager.isControlChannelReady else { return }
        let device = UIDevice.current
        bleManager.sendControlMessage(Self.encodePhoneStatus(
            batteryLevel: device.batteryLevel, batteryState: device.batteryState,
            networkCode: networkCode, radioCode: lookupRadioCode()))
    }

    /// PHONE_STATUS: kind, battery percent (255 unknown), flags (bit 0 charging), network, radio.
    static func encodePhoneStatus(batteryLevel: Float, batteryState: UIDevice.BatteryState, networkCode: UInt8,
                                  radioCode: UInt8) -> Data {
        let percent: UInt8 = batteryLevel < 0 ? 255 : UInt8((batteryLevel * 100).rounded())
        let isCharging = batteryState == .charging || batteryState == .full
        return Data([BoardControl.phoneStatus, percent, isCharging ? 1 : 0, networkCode, radioCode])
    }

    /// The radio of the SIM in use: 5 for 5G, 4 LTE, 3 3G, 2 2G, 0 unknown or none.
    private func lookupRadioCode() -> UInt8 {
        let technologies = telephonyInfo.serviceCurrentRadioAccessTechnology?.values.map { $0 } ?? []
        let codes: [UInt8] = technologies.map { technology in
            switch technology {
            case CTRadioAccessTechnologyNR, CTRadioAccessTechnologyNRNSA: return 5
            case CTRadioAccessTechnologyLTE: return 4
            case CTRadioAccessTechnologyGPRS, CTRadioAccessTechnologyEdge, CTRadioAccessTechnologyCDMA1x: return 2
            default: return 3
            }
        }
        return codes.max() ?? 0
    }
}
