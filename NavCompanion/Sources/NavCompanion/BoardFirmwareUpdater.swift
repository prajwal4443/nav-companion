import CryptoKit
import Foundation
import Observation
import UIKit

/// Message kinds on the board-control characteristic (the first byte); the same values as the firmware's
/// board::BoardControl.
enum BoardControl {
    static let phoneStatus: UInt8 = 0x01
    /// Day percent u8, night percent u8 (0 = no night dimming), sunrise and sunset as local minutes u16 little-endian.
    /// The board raises levels below 10%.
    static let brightness: UInt8 = 0x02
    /// One recent destination for the board's list: index, count, title, 0, subtitle (UTF-8).
    static let recentPlace: UInt8 = 0x03
    /// Why the route to a place tapped on the board did not start (UTF-8).
    static let routeFailed: UInt8 = 0x04
    /// Image size u32 little-endian, then its MD5 as 32 lowercase hex characters.
    static let firmwareBegin: UInt8 = 0x10
    static let firmwareAbort: UInt8 = 0x12
    /// The running firmware's MD5 as 32 lowercase hex characters, then its build tag ("0.5 (618b532, 2026-12-20)";
    /// absent on firmware before 0.5).
    static let boardInfo: UInt8 = 0x81
    /// state u8, error u8, next offset the board needs u32.
    static let firmwareStatus: UInt8 = 0x82
    /// The rider tapped a recent place on the board: its index in the list sent last.
    static let recentPlaceChosen: UInt8 = 0x83
    /// The board's state once a second, as space-separated key=value text, for the ride log.
    static let boardLog: UInt8 = 0x84
    /// The board takes control messages up to this long, and lists this many recent places.
    static let maxMessageBytes = 100
    static let maxRecentPlaces = 5
}

/// Where the board's update stands, as it notified it.
struct BoardFirmwareStatus {
    enum State: UInt8 { case idle = 0, receiving = 1, finished = 2, failed = 3 }
    let state: State
    let errorCode: UInt8
    let nextOffset: Int

    static func decodeStatus(_ bytes: [UInt8]) -> BoardFirmwareStatus? {
        guard bytes.count >= 7, bytes[0] == BoardControl.firmwareStatus, let state = State(rawValue: bytes[1]) else { return nil }
        let nextOffset = Int(bytes[3]) | Int(bytes[4]) << 8 | Int(bytes[5]) << 16 | Int(bytes[6]) << 24
        return BoardFirmwareStatus(state: state, errorCode: bytes[2], nextOffset: nextOffset)
    }

    /// The firmware's FirmwareUpdater::Error, in words.
    var errorText: String {
        switch errorCode {
        case 1: return "The board is navigating; end the ride first"
        case 2: return "The image is too large for the board"
        case 3: return "The board could not start the update"
        case 4: return "Writing to the board's flash failed"
        case 5: return "The image failed the board's check (nothing was changed)"
        case 6: return "The update was cancelled"
        default: return "Error \(errorCode)"
        }
    }
}

/// Installs the firmware image this app carries (Firmware/NavFirmware.bin, copied in by NavFirmware/build.sh) on the
/// board over BLE. Chunks carry their offset; the board writes them in order and says every 2 KB where it is, or where
/// to resume when one was lost. It checks the image's MD5 before switching to it, and goes back to the old firmware on
/// its next restart if the new one never reaches a phone.
@MainActor
@Observable
final class BoardFirmwareUpdater {
    enum Phase: Equatable {
        case idle
        case sending
        case restarting
        case finished
        case failed(String)
    }

    /// Image bytes per chunk: with the 4-byte offset, the board's 180-byte chunk.
    static let chunkDataBytes = 176
    /// How far past the board's last report to send: the board's chunk queue holds 48 chunks.
    static let windowBytes = 6 * 1024
    /// No report for this long while sending: send again from the last reported offset.
    static let stallSeconds = 3.0
    /// After the last byte, how long the board may take to restart and reconnect.
    static let restartTimeoutSeconds = 40.0

    private(set) var phase: Phase = .idle
    private(set) var sentFraction = 0.0
    /// The image in the app and its MD5 (nil when the app was built without one).
    let bundledImage: Data?
    let bundledMD5: String?

    @ObservationIgnored private let bleManager: BLEManager
    @ObservationIgnored private var acknowledgedOffset = 0
    @ObservationIgnored private var sendOffset = 0
    @ObservationIgnored private var lastNewsAt = Date()
    @ObservationIgnored private var restartingSince = Date()
    @ObservationIgnored private var watchTask: Task<Void, Never>?

    init(bleManager: BLEManager) {
        self.bleManager = bleManager
        let imageURL = Bundle.module.url(forResource: "NavFirmware", withExtension: "bin", subdirectory: "Firmware")
        let image = imageURL.flatMap { try? Data(contentsOf: $0) }
        bundledImage = image
        bundledMD5 = image.map { Insecure.MD5.hash(data: $0).map { String(format: "%02x", $0) }.joined() }
    }

    /// True when the connected board runs a different firmware from the one in the app.
    var isUpdateAvailable: Bool {
        guard let bundledMD5, let boardMD5 = bleManager.boardFirmwareMD5 else { return false }
        return bundledMD5 != boardMD5
    }

    var isBusy: Bool { phase == .sending || phase == .restarting }

    func startUpdate() {
        guard let bundledImage, let bundledMD5, bleManager.isControlChannelReady, !isBusy else { return }
        acknowledgedOffset = 0
        sendOffset = 0
        sentFraction = 0
        lastNewsAt = Date()
        phase = .sending
        bleManager.onFirmwareStatus = { [weak self] status in self?.receiveStatus(status) }
        bleManager.onReadyForFirmwareChunk = { [weak self] in self?.sendChunks() }
        // A sleeping phone would stop the transfer halfway.
        UIApplication.shared.isIdleTimerDisabled = true
        var begin = Data([BoardControl.firmwareBegin])
        withUnsafeBytes(of: UInt32(bundledImage.count).littleEndian) { begin.append(contentsOf: $0) }
        begin.append(Data(bundledMD5.utf8))
        bleManager.sendControlMessage(begin)
        watchTask = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .milliseconds(500))
                self?.checkProgress()
            }
        }
    }

    func cancelUpdate() {
        guard phase == .sending else { return }
        bleManager.sendControlMessage(Data([BoardControl.firmwareAbort]))
        finishUpdate(.failed("Cancelled"))
    }

    private func receiveStatus(_ status: BoardFirmwareStatus) {
        guard phase == .sending else { return }
        switch status.state {
        case .failed:
            finishUpdate(.failed(status.errorText))
        case .finished:
            sentFraction = 1
            phase = .restarting
            restartingSince = Date()
        case .receiving, .idle:
            // A report with no progress means the board saw a chunk past a lost one: resend from there.
            if status.nextOffset == acknowledgedOffset, status.nextOffset < sendOffset {
                sendOffset = status.nextOffset
            }
            acknowledgedOffset = max(acknowledgedOffset, status.nextOffset)
            lastNewsAt = Date()
            sendChunks()
        }
    }

    private func sendChunks() {
        guard phase == .sending, let bundledImage else { return }
        while sendOffset < bundledImage.count, sendOffset < acknowledgedOffset + Self.windowBytes {
            let end = min(sendOffset + Self.chunkDataBytes, bundledImage.count)
            var chunk = Data()
            withUnsafeBytes(of: UInt32(sendOffset).littleEndian) { chunk.append(contentsOf: $0) }
            chunk.append(bundledImage[sendOffset..<end])
            guard bleManager.sendFirmwareChunk(chunk) else { return }  // iOS calls back when it has room
            sendOffset = end
        }
        sentFraction = Double(acknowledgedOffset) / Double(bundledImage.count)
    }

    /// Twice a second: resend after a stall, notice a lost link, and after the restart wait for the new firmware.
    private func checkProgress() {
        switch phase {
        case .sending:
            guard bleManager.linkState == .ready else {
                finishUpdate(.failed("The connection to the board was lost; try again"))
                return
            }
            if Date().timeIntervalSince(lastNewsAt) > Self.stallSeconds {
                sendOffset = acknowledgedOffset
                lastNewsAt = Date()
                sendChunks()
            }
        case .restarting:
            if let boardMD5 = bleManager.boardFirmwareMD5, boardMD5 == bundledMD5, bleManager.linkState == .ready {
                finishUpdate(.finished)
            } else if Date().timeIntervalSince(restartingSince) > Self.restartTimeoutSeconds {
                finishUpdate(.failed("The board did not come back with the new firmware"))
            }
        default:
            watchTask?.cancel()
        }
    }

    private func finishUpdate(_ finalPhase: Phase) {
        phase = finalPhase
        watchTask?.cancel()
        watchTask = nil
        bleManager.onFirmwareStatus = nil
        bleManager.onReadyForFirmwareChunk = nil
        UIApplication.shared.isIdleTimerDisabled = false
    }
}
