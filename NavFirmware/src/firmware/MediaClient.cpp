#include "MediaClient.h"

#include <NimBLEDevice.h>

#include <algorithm>
#include <cstring>

#include "../board/MediaPlayer.h"

namespace {

// Apple Media Service specification.
constexpr const char *AMS_SERVICE_UUID = "89D3502B-0F36-433A-8EF4-C502AD55F8DC";
constexpr const char *REMOTE_COMMAND_UUID = "9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2";
constexpr const char *ENTITY_UPDATE_UUID = "2F7CABCE-808D-411F-9A0C-BB92BA96C102";
// Entity Update notification: EntityID u8, AttributeID u8, EntityUpdateFlags u8, then the value.
constexpr size_t ENTITY_UPDATE_HEADER_BYTES = 3;
// A track change sends title, artist and duration together, plus the player's playback info.
constexpr UBaseType_t EVENT_QUEUE_LENGTH = 8;

}  // namespace

bool MediaClient::start() {
    eventQueue = xQueueCreate(EVENT_QUEUE_LENGTH, sizeof(MediaEvent));
    return eventQueue != nullptr;
}

bool MediaClient::startSession(NimBLEClient *client) {
    isReady = false;
    remoteCommand = nullptr;
    NimBLERemoteService *service = client == nullptr ? nullptr : client->getService(AMS_SERVICE_UUID);
    NimBLERemoteCharacteristic *foundRemoteCommand =
        service == nullptr ? nullptr : service->getCharacteristic(REMOTE_COMMAND_UUID);
    NimBLERemoteCharacteristic *entityUpdate = service == nullptr ? nullptr : service->getCharacteristic(ENTITY_UPDATE_UUID);
    if (foundRemoteCommand == nullptr || entityUpdate == nullptr) return false;
    // Subscribe first, then name the attributes: iOS starts sending them as soon as the write succeeds.
    const uint8_t playerAttributes[] = {board::AmsId::ENTITY_PLAYER, board::AmsId::PLAYER_NAME,
                                        board::AmsId::PLAYER_PLAYBACK_INFO};
    const uint8_t trackAttributes[] = {board::AmsId::ENTITY_TRACK, board::AmsId::TRACK_ARTIST, board::AmsId::TRACK_TITLE,
                                       board::AmsId::TRACK_DURATION};
    bool isSubscribed =
        foundRemoteCommand->subscribe(true, [this](NimBLERemoteCharacteristic *, uint8_t *bytes, size_t length, bool) {
            receiveCommandList(bytes, length);
        }) &&
        entityUpdate->subscribe(true, [this](NimBLERemoteCharacteristic *, uint8_t *bytes, size_t length, bool) {
            receiveEntityUpdate(bytes, length);
        }) &&
        entityUpdate->writeValue(playerAttributes, sizeof(playerAttributes), true) &&
        entityUpdate->writeValue(trackAttributes, sizeof(trackAttributes), true);
    if (!isSubscribed) return false;
    remoteCommand = foundRemoteCommand;
    isReady = true;
    return true;
}

void MediaClient::endSession() {
    isReady = false;
    remoteCommand = nullptr;
}

void MediaClient::sendCommand(uint8_t commandId) {
    NimBLERemoteCharacteristic *characteristic = remoteCommand;
    if (!isReady || characteristic == nullptr) return;
    characteristic->writeValue(&commandId, 1, true);
}

bool MediaClient::takeEvent(MediaEvent &event) { return xQueueReceive(eventQueue, &event, 0) == pdTRUE; }

void MediaClient::enqueueEvent(const MediaEvent &event) {
    if (xQueueSend(eventQueue, &event, 0) != pdTRUE) droppedCount++;
}

// On the NimBLE host task: only queue.
void MediaClient::receiveEntityUpdate(const uint8_t *bytes, size_t length) {
    if (length < ENTITY_UPDATE_HEADER_BYTES) return;
    MediaEvent event;
    event.entity = bytes[0];
    event.attribute = bytes[1];
    event.length = static_cast<uint8_t>(std::min(length - ENTITY_UPDATE_HEADER_BYTES, MediaEvent::MAX_VALUE_BYTES));
    std::memcpy(event.value, bytes + ENTITY_UPDATE_HEADER_BYTES, event.length);
    if (xQueueSend(eventQueue, &event, 0) != pdTRUE) droppedCount++;
}

void MediaClient::receiveCommandList(const uint8_t *bytes, size_t length) {
    MediaEvent event;
    event.isCommandList = true;
    event.length = static_cast<uint8_t>(std::min(length, MediaEvent::MAX_VALUE_BYTES));
    std::memcpy(event.value, bytes, event.length);
    if (xQueueSend(eventQueue, &event, 0) != pdTRUE) droppedCount++;
}
