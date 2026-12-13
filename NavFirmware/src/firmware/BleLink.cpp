#include "BleLink.h"

#include <NimBLEDevice.h>

#include <algorithm>
#include <cstring>

namespace {

// The phone sends a section as a burst of 180-byte chunks; the main loop may be busy drawing or writing flash for
// ~100 ms, so the queue holds a few hundred milliseconds of chunks. Overflow is counted, never silent.
constexpr UBaseType_t MAP_CHUNK_QUEUE_LENGTH = 48;
constexpr UBaseType_t LIVE_PACKET_QUEUE_LENGTH = 4;
// On connect the app sends its status, the backlight and five recent places in a row.
constexpr UBaseType_t CONTROL_QUEUE_LENGTH = 10;
// Large enough for 180-byte chunks (+3 ATT header) and for most live packets in one write.
constexpr uint16_t PREFERRED_MTU = 512;

class ServerCallbacks : public NimBLEServerCallbacks {
public:
    explicit ServerCallbacks(BleLink &link) : link(link) {}

    // Asks to pair (just works, no PIN) once per connection. A bonded phone just resumes encryption; a phone that
    // declines still navigates, since none of the board's own characteristics needs it.
    void onConnect(NimBLEServer *server, NimBLEConnInfo &connInfo) override {
        link.connectedCount++;
        if (link.wasPairingDeclined) return;
        int securityResult = 0;
        NimBLEDevice::startSecurity(connInfo.getConnHandle(), &securityResult);
        link.securityRequestResult = securityResult;
    }

    void onAuthenticationComplete(NimBLEConnInfo &connInfo) override {
        link.pairingCompleteCount++;
        link.isLastPairingEncrypted = connInfo.isEncrypted();
        link.isLastPairingBonded = connInfo.isBonded();
        if (!connInfo.isEncrypted()) {
            link.wasPairingDeclined = true;
            return;
        }
        link.phoneNotifications.requestSession(connInfo.getConnHandle());
    }

    void onDisconnect(NimBLEServer *server, NimBLEConnInfo &connInfo, int reason) override {
        link.phoneNotifications.endSession();
        link.phoneMedia.endSession();
        // A fresh connect (often after the rider re-paired on the phone) may ask again.
        link.wasPairingDeclined = false;
        link.connectedCount--;
        if (link.connectedCount <= 0) {
            link.connectedCount = 0;
            link.negotiatedMtu = 23;
        }
    }

    void onMTUChange(uint16_t mtu, NimBLEConnInfo &connInfo) override { link.negotiatedMtu = mtu; }

private:
    BleLink &link;
};

class WriteCallbacks : public NimBLECharacteristicCallbacks {
public:
    WriteCallbacks(BleLink &link, bool isMapChunk) : link(link), isMapChunk(isMapChunk) {}

    void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &connInfo) override {
        NimBLEAttValue value = characteristic->getValue();
        if (link.isPhoneInputPaused) {
            link.ignoredPhoneWriteCount++;
            return;
        }
        if (isMapChunk) {
            link.mapChunkCount++;
            link.enqueueMapChunk(value.data(), value.size());
        } else {
            link.livePacketCount++;
            link.enqueueLivePacket(value.data(), value.size());
        }
    }

private:
    BleLink &link;
    bool isMapChunk;
};

class ClockCallbacks : public NimBLECharacteristicCallbacks {
public:
    explicit ClockCallbacks(BleLink &link) : link(link) {}

    // Not paused during a replay: the time is right whichever route is shown.
    void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &connInfo) override {
        NimBLEAttValue value = characteristic->getValue();
        link.storeClock(value.data(), value.size());
    }

private:
    BleLink &link;
};

class NotificationAppsCallbacks : public NimBLECharacteristicCallbacks {
public:
    explicit NotificationAppsCallbacks(BleLink &link) : link(link) {}

    void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &connInfo) override {
        NimBLEAttValue value = characteristic->getValue();
        link.storeAppRules(value.data(), value.size());
    }

private:
    BleLink &link;
};

class FirmwareDataCallbacks : public NimBLECharacteristicCallbacks {
public:
    explicit FirmwareDataCallbacks(BleLink &link) : link(link) {}

    void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &connInfo) override {
        NimBLEAttValue value = characteristic->getValue();
        link.enqueueFirmwareChunk(value.data(), value.size());
    }

private:
    BleLink &link;
};

class ControlCallbacks : public NimBLECharacteristicCallbacks {
public:
    explicit ControlCallbacks(BleLink &link) : link(link) {}

    void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &connInfo) override {
        NimBLEAttValue value = characteristic->getValue();
        link.enqueueControlMessage(value.data(), value.size());
        // A write replaced the value; reads must keep returning the board's firmware MD5.
        link.restoreBoardInfo();
    }

private:
    BleLink &link;
};

class StatusCallbacks : public NimBLECharacteristicCallbacks {
public:
    explicit StatusCallbacks(BleLink &link) : link(link) {}

    void onSubscribe(NimBLECharacteristic *characteristic, NimBLEConnInfo &connInfo, uint16_t subValue) override {
        if (subValue & 0x0001) link.hasNewSubscription = true;
    }

private:
    BleLink &link;
};

// Copies a write into `item` and queues it; false when it is empty, too long or the queue is full.
template <typename Item>
bool enqueueCopy(QueueHandle_t queue, Item &item, const uint8_t *bytes, size_t length) {
    if (queue == nullptr || length == 0 || length > Item::MAX_BYTES) return false;
    item.length = static_cast<uint16_t>(length);
    std::memcpy(item.bytes, bytes, length);
    return xQueueSend(queue, &item, 0) == pdTRUE;
}

}  // namespace

// Called from the NimBLE host task and from the USB replay (the Arduino loop), so the staging item is per call.
void BleLink::enqueueLivePacket(const uint8_t *bytes, size_t length) {
    IncomingWrite pendingWrite;
    if (!enqueueCopy(livePacketQueue, pendingWrite, bytes, length)) droppedWriteCount++;
}

void BleLink::enqueueMapChunk(const uint8_t *bytes, size_t length) {
    IncomingChunk pendingChunk;
    pendingChunk.isFirmware = false;
    if (!enqueueCopy(mapChunkQueue, pendingChunk, bytes, length)) droppedWriteCount++;
}

// A chunk lost here is not counted as a dropped write: the updater notices the gap and the phone sends it again.
void BleLink::enqueueFirmwareChunk(const uint8_t *bytes, size_t length) {
    IncomingChunk pendingChunk;
    pendingChunk.isFirmware = true;
    enqueueCopy(mapChunkQueue, pendingChunk, bytes, length);
}

void BleLink::enqueueControlMessage(const uint8_t *bytes, size_t length) {
    IncomingControl pendingMessage;
    if (!enqueueCopy(controlQueue, pendingMessage, bytes, length)) droppedWriteCount++;
}

bool BleLink::takeControlMessage(IncomingControl &message) { return xQueueReceive(controlQueue, &message, 0) == pdTRUE; }

void BleLink::publishBoardInfo(const std::vector<uint8_t> &message) {
    boardInfoBytes = message;
    restoreBoardInfo();
}

void BleLink::restoreBoardInfo() { controlCharacteristic->setValue(boardInfoBytes.data(), boardInfoBytes.size()); }

void BleLink::notifyControl(const std::vector<uint8_t> &message) { controlCharacteristic->notify(message.data(), message.size()); }

void BleLink::storeClock(const uint8_t *bytes, size_t length) {
    std::optional<board::PhoneClock> clock = board::PhoneClock::decodeClock(bytes, length);
    if (!clock) {
        droppedWriteCount++;
        return;
    }
    xQueueOverwrite(clockQueue, &*clock);
}

void BleLink::storeAppRules(const uint8_t *bytes, size_t length) {
    xSemaphoreTake(appRulesMutex, portMAX_DELAY);
    pendingAppRules.assign(reinterpret_cast<const char *>(bytes), length);
    hasPendingAppRules = true;
    xSemaphoreGive(appRulesMutex);
}

bool BleLink::takeAppRules(std::string &newlineSeparatedApps) {
    xSemaphoreTake(appRulesMutex, portMAX_DELAY);
    bool hasNew = hasPendingAppRules;
    if (hasNew) newlineSeparatedApps.swap(pendingAppRules);
    hasPendingAppRules = false;
    xSemaphoreGive(appRulesMutex);
    return hasNew;
}

void BleLink::publishSeenApps(const std::string &newlineSeparatedApps) {
    size_t length = std::min(newlineSeparatedApps.size(), MAX_APP_LIST_BYTES);
    notificationAppsCharacteristic->setValue(reinterpret_cast<const uint8_t *>(newlineSeparatedApps.data()), length);
    notificationAppsCharacteristic->notify();
}

bool BleLink::start(const char *deviceName) {
    appRulesMutex = xSemaphoreCreateMutex();
    if (appRulesMutex == nullptr) return false;
    livePacketQueue = xQueueCreate(LIVE_PACKET_QUEUE_LENGTH, sizeof(IncomingWrite));
    mapChunkQueue = xQueueCreate(MAP_CHUNK_QUEUE_LENGTH, sizeof(IncomingChunk));
    clockQueue = xQueueCreate(1, sizeof(board::PhoneClock));
    controlQueue = xQueueCreate(CONTROL_QUEUE_LENGTH, sizeof(IncomingControl));
    if (livePacketQueue == nullptr || mapChunkQueue == nullptr || clockQueue == nullptr || controlQueue == nullptr) {
        return false;
    }

    if (!NimBLEDevice::init(deviceName)) return false;
    NimBLEDevice::setMTU(PREFERRED_MTU);
    // Bonded (kept in NVS across restarts), no MITM since the board has no keypad, LE Secure Connections.
    NimBLEDevice::setSecurityAuth(true, false, true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
    if (!phoneMedia.start() || !phoneNotifications.start(phoneMedia)) return false;
    NimBLEServer *server = NimBLEDevice::createServer();
    server->setCallbacks(new ServerCallbacks(*this));
    server->advertiseOnDisconnect(true);

    NimBLEService *service = server->createService(SERVICE_UUID);
    NimBLECharacteristic *livePacket = service->createCharacteristic(
        LIVE_PACKET_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR, IncomingWrite::MAX_BYTES);
    livePacket->setCallbacks(new WriteCallbacks(*this, false));
    NimBLECharacteristic *mapChunk = service->createCharacteristic(
        MAP_CHUNK_UUID, NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE, IncomingWrite::MAX_BYTES);
    mapChunk->setCallbacks(new WriteCallbacks(*this, true));
    NimBLECharacteristic *clock = service->createCharacteristic(
        CLOCK_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR, board::PhoneClock::ENCODED_BYTES);
    clock->setCallbacks(new ClockCallbacks(*this));
    notificationAppsCharacteristic = service->createCharacteristic(
        NOTIFICATION_APPS_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY,
        MAX_APP_LIST_BYTES);
    notificationAppsCharacteristic->setCallbacks(new NotificationAppsCallbacks(*this));
    statusCharacteristic = service->createCharacteristic(STATUS_UUID, NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ, 255 + 10);
    statusCharacteristic->setCallbacks(new StatusCallbacks(*this));
    controlCharacteristic = service->createCharacteristic(
        CONTROL_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY,
        board::BoardControl::MAX_MESSAGE_BYTES);
    controlCharacteristic->setCallbacks(new ControlCallbacks(*this));
    NimBLECharacteristic *firmwareData = service->createCharacteristic(
        FIRMWARE_DATA_UUID, NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE, IncomingChunk::MAX_BYTES);
    firmwareData->setCallbacks(new FirmwareDataCallbacks(*this));

    // The iPhone scans with a service filter, so the 128-bit UUID goes in the advertisement itself;
    // the name only fits in the scan response.
    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    advertising->enableScanResponse(true);
    advertising->addServiceUUID(SERVICE_UUID);
    advertising->setName(deviceName);
    return advertising->start();
}

void BleLink::keepAdvertising() {
    if (connectedCount > 0) return;
    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    if (advertising->isAdvertising()) return;
    if (advertising->start()) advertisingRestartCount++;
}

bool BleLink::takeLivePacket(IncomingWrite &write) { return xQueueReceive(livePacketQueue, &write, 0) == pdTRUE; }

bool BleLink::takeMapChunk(IncomingChunk &chunk) { return xQueueReceive(mapChunkQueue, &chunk, 0) == pdTRUE; }

bool BleLink::takeClock(board::PhoneClock &clock) { return xQueueReceive(clockQueue, &clock, 0) == pdTRUE; }

bool BleLink::consumeSubscription() { return hasNewSubscription.exchange(false); }

void BleLink::publishStatus(const std::vector<uint8_t> &statusBytes, bool isForced) {
    if (!isForced && statusBytes == latestStatusBytes) return;
    latestStatusBytes = statusBytes;
    statusCharacteristic->setValue(statusBytes.data(), statusBytes.size());
    statusCharacteristic->notify();
}
