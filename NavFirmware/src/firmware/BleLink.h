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

class NimBLECharacteristic;

// A live packet as written by the phone (up to the ATT maximum).
struct IncomingWrite {
    static constexpr size_t MAX_BYTES = 512;
    uint16_t length;
    uint8_t bytes[MAX_BYTES];
};

// A map chunk; sized to the chunk format so the burst queue stays small in RAM.
struct IncomingChunk {
    static constexpr size_t MAX_BYTES = board::MapChunkFormat::MAX_CHUNK_BYTES;
    uint16_t length;
    uint8_t bytes[MAX_BYTES];
};

class BleLink {
public:
    static constexpr const char *SERVICE_UUID = "12345678-1234-1234-1234-1234567890AB";
    // Live packets, phone → board (write, or long write when larger than the MTU).
    static constexpr const char *LIVE_PACKET_UUID = "87654321-4321-4321-4321-BA0987654321";
    // Map-pack chunks, phone → board (write without response).
    static constexpr const char *MAP_CHUNK_UUID = "87654322-4321-4321-4321-BA0987654321";
    // Which map sections the board holds, board → phone (notify, read).
    static constexpr const char *STATUS_UUID = "87654323-4321-4321-4321-BA0987654321";
    // The phone's clock, phone → board on every connect (write; board::PhoneClock layout).
    static constexpr const char *CLOCK_UUID = "87654324-4321-4321-4321-BA0987654321";
    // Notification apps, both ways: the phone writes its app rules, the board serves (read, notify) the apps it
    // has seen notifications from; both are newline-separated bundle identifiers.
    static constexpr const char *NOTIFICATION_APPS_UUID = "87654325-4321-4321-4321-BA0987654321";
    static constexpr size_t MAX_APP_LIST_BYTES = 512;

    bool start(const char *deviceName);

    // The next queued write, or false when there is none.
    bool takeLivePacket(IncomingWrite &write);
    bool takeMapChunk(IncomingChunk &chunk);
    bool takeClock(board::PhoneClock &clock);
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
    void storeClock(const uint8_t *bytes, size_t length);
    void storeAppRules(const uint8_t *bytes, size_t length);
    QueueHandle_t livePacketQueue = nullptr;
    QueueHandle_t mapChunkQueue = nullptr;
    // The iPhone's notifications, once the board is paired with it.
    AncsClient phoneNotifications;
    // Holds only the newest clock write.
    QueueHandle_t clockQueue = nullptr;

private:
    NimBLECharacteristic *statusCharacteristic = nullptr;
    NimBLECharacteristic *notificationAppsCharacteristic = nullptr;
    // Written by the NimBLE host task, taken by the frame builder.
    SemaphoreHandle_t appRulesMutex = nullptr;
    std::string pendingAppRules;
    bool hasPendingAppRules = false;
    std::vector<uint8_t> latestStatusBytes;
};
