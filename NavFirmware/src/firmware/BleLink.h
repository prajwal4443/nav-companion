// The board's BLE side: advertises the navigation service and offers exactly the GATT layout the iPhone app's
// BLEManager looks for (the same as the Android stand-in's BlePeripheral). NimBLE calls back on its own task, so
// writes are copied into queues here and taken by the main loop, which alone touches the board state.
#pragma once

#include <atomic>
#include <string>
#include <cstdint>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

#include "../board/ESP32Core.h"
#include "AncsClient.h"
#include "MediaClient.h"

class NimBLECharacteristic;

// A live packet as written by the phone (up to the ATT maximum).
struct IncomingWrite {
    static constexpr size_t MAX_BYTES = 512;
    uint16_t length;
    uint8_t bytes[MAX_BYTES];
};

// A map chunk, or a firmware-image chunk (offset u32, then image bytes) during an update; sized to the map chunk
// format so the burst queue stays small in RAM. Both share the one queue: no map is sent while the board updates.
struct IncomingChunk {
    static constexpr size_t MAX_BYTES = board::MapChunkFormat::MAX_CHUNK_BYTES;
    bool isFirmware;
    uint16_t length;
    uint8_t bytes[MAX_BYTES];
};

// A board-control message (board::BoardControl), phone -> board.
struct IncomingControl {
    static constexpr size_t MAX_BYTES = board::BoardControl::MAX_MESSAGE_BYTES;
    uint16_t length;
    uint8_t bytes[MAX_BYTES];
};

class BleLink {
public:
    static constexpr const char *SERVICE_UUID = "587C9166-9DA8-43DC-8BBD-4DA9A9897193";
    // Live packets, phone → board (write, or long write when larger than the MTU).
    static constexpr const char *LIVE_PACKET_UUID = "88D963F5-DDFA-4215-B30B-841BDE64755E";
    // Map-pack chunks, phone → board (write without response).
    static constexpr const char *MAP_CHUNK_UUID = "4A1AB872-568D-4F51-8037-9A97A388D284";
    // Which map sections the board holds, board → phone (notify, read).
    static constexpr const char *STATUS_UUID = "654DF2F3-B17D-411E-8CA5-7956899900CE";
    // The phone's clock, phone → board on every connect (write; board::PhoneClock layout).
    static constexpr const char *CLOCK_UUID = "0C31E335-FD3C-4967-BFF6-607214EF532A";
    // Notification apps, both ways: the phone writes its app rules, the board serves (read, notify) the apps it
    // has seen notifications from; both are newline-separated bundle identifiers.
    static constexpr const char *NOTIFICATION_APPS_UUID = "08A01A65-E402-4C9A-99AF-EB54F9C89C58";
    static constexpr size_t MAX_APP_LIST_BYTES = 512;
    // Board control, both ways (board::BoardControl): the phone writes its status and update commands; the board
    // serves its firmware's MD5 (read) and notifies update progress.
    static constexpr const char *CONTROL_UUID = "88B0CFF8-F7B5-451D-BC27-BE4816FA94E2";
    // Firmware-image chunks during an update, phone -> board (write without response).
    static constexpr const char *FIRMWARE_DATA_UUID = "39DF647A-7EA3-485D-AB93-D318C2E3EFA1";

    bool start(const char *deviceName);

    // The next queued write, or false when there is none.
    bool takeLivePacket(IncomingWrite &write);
    bool takeMapChunk(IncomingChunk &chunk);
    bool takeClock(board::PhoneClock &clock);
    bool takeControlMessage(IncomingControl &message);
    // What a read of the control characteristic always returns (BOARD_INFO); set once at startup.
    void publishBoardInfo(const std::vector<uint8_t> &message);
    // Notifies the phone of a control message (FIRMWARE_STATUS) without changing what reads return.
    void notifyControl(const std::vector<uint8_t> &message);
    // Puts BOARD_INFO back as the value: the phone's writes and NimBLE share the characteristic's one value.
    void restoreBoardInfo();
    // The phone's newest app rules (board::NotificationCenter::receiveAppRules), or false when none came since.
    bool takeAppRules(std::string &newlineSeparatedRules);
    // Serves the apps seen so far and notifies the phone.
    void publishSeenApps(const std::string &newlineSeparatedApps);
    // True once after the phone subscribes to status, so the board sends its current status right away.
    bool consumeSubscription();
    // Restarts advertising when no phone is connected and it has stopped (NimBLE restarts it once on a disconnect
    // and gives up silently if that fails, leaving the board invisible). Call about once a second.
    void keepAdvertising();
    std::atomic<int> advertisingRestartCount{0};
    // Stores the status for reads and notifies a subscribed phone (skipped when nothing changed unless forced).
    void publishStatus(const std::vector<uint8_t> &statusBytes, bool isForced);

    std::atomic<int> connectedCount{0};
    std::atomic<int> negotiatedMtu{23};
    std::atomic<int> livePacketCount{0};
    std::atomic<int> mapChunkCount{0};
    std::atomic<int> droppedWriteCount{0};
    std::atomic<bool> hasNewSubscription{false};
    // Set when pairing on this connection failed (declined, or keys the board no longer has); cleared on disconnect.
    std::atomic<bool> wasPairingDeclined{false};
    // For the serial report: the last security request's NimBLE return code, and the pairings that finished.
    std::atomic<int> securityRequestResult{0};
    std::atomic<int> pairingCompleteCount{0};
    std::atomic<bool> isLastPairingEncrypted{false};
    std::atomic<bool> isLastPairingBonded{false};
    // While a recorded drive is replayed over USB, writes from a connected phone are counted but not queued, so the
    // phone's own route cannot replace the replayed one.
    std::atomic<bool> isPhoneInputPaused{false};
    std::atomic<int> ignoredPhoneWriteCount{0};

    void enqueueLivePacket(const uint8_t *bytes, size_t length);
    void enqueueMapChunk(const uint8_t *bytes, size_t length);
    void enqueueFirmwareChunk(const uint8_t *bytes, size_t length);
    void enqueueControlMessage(const uint8_t *bytes, size_t length);
    void storeClock(const uint8_t *bytes, size_t length);
    void storeAppRules(const uint8_t *bytes, size_t length);
    QueueHandle_t livePacketQueue = nullptr;
    QueueHandle_t mapChunkQueue = nullptr;
    // The iPhone's notifications, once the board is paired with it.
    AncsClient phoneNotifications;
    // What the iPhone is playing; driven by phoneNotifications' task.
    MediaClient phoneMedia;
    // Holds only the newest clock write.
    QueueHandle_t clockQueue = nullptr;
    QueueHandle_t controlQueue = nullptr;

private:
    NimBLECharacteristic *statusCharacteristic = nullptr;
    NimBLECharacteristic *notificationAppsCharacteristic = nullptr;
    NimBLECharacteristic *controlCharacteristic = nullptr;
    std::vector<uint8_t> boardInfoBytes;
    // Written by the NimBLE host task, taken by the frame builder.
    SemaphoreHandle_t appRulesMutex = nullptr;
    std::string pendingAppRules;
    bool hasPendingAppRules = false;
    std::vector<uint8_t> latestStatusBytes;
};
