#include "AncsClient.h"

#include <Arduino.h>
#include <NimBLEDevice.h>

#include <algorithm>
#include <cstring>

#include "MediaClient.h"

namespace {

constexpr const char *ANCS_SERVICE_UUID = "7905F431-B5CE-4E99-A40F-4B1E122D00D0";
constexpr const char *NOTIFICATION_SOURCE_UUID = "9FBF120D-6301-42D9-8C58-25E699A21DBD";
constexpr const char *CONTROL_POINT_UUID = "69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9";
constexpr const char *DATA_SOURCE_UUID = "22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB";
// Notification Source: eventID u8, eventFlags u8, categoryID u8, categoryCount u8, notificationUID u32.
constexpr size_t NOTIFICATION_SOURCE_BYTES = 8;
constexpr uint8_t EVENT_ADDED = 0;
constexpr uint8_t EVENT_MODIFIED = 1;
constexpr uint8_t EVENT_REMOVED = 2;
constexpr uint8_t FLAG_PRE_EXISTING = 1 << 2;
constexpr uint8_t FLAG_POSITIVE_ACTION = 1 << 3;
constexpr uint8_t FLAG_NEGATIVE_ACTION = 1 << 4;
constexpr uint8_t COMMAND_GET_NOTIFICATION_ATTRIBUTES = 0;
// Perform Notification Action: commandID u8, notificationUID u32, actionID u8 (0 positive, 1 negative).
constexpr uint8_t COMMAND_PERFORM_NOTIFICATION_ACTION = 2;
constexpr uint8_t ACTION_POSITIVE = 0;
constexpr uint8_t ACTION_NEGATIVE = 1;
constexpr uint8_t ATTRIBUTE_APP_IDENTIFIER = 0;
constexpr uint8_t ATTRIBUTE_TITLE = 1;
constexpr uint8_t ATTRIBUTE_SUBTITLE = 2;
constexpr uint8_t ATTRIBUTE_MESSAGE = 3;
constexpr uint8_t ATTRIBUTE_DATE = 5;
constexpr uint8_t ATTRIBUTE_POSITIVE_ACTION_LABEL = 6;
constexpr uint8_t ATTRIBUTE_NEGATIVE_ACTION_LABEL = 7;
constexpr int REQUESTED_ATTRIBUTE_COUNT = 7;
constexpr uint16_t TITLE_MAX_BYTES = sizeof(NotificationEvent::title) - 1;
constexpr uint16_t MESSAGE_MAX_BYTES = sizeof(NotificationEvent::message) - 1;
constexpr TickType_t RESPONSE_TIMEOUT_TICKS = pdMS_TO_TICKS(2000);
// While sharing is off, ANCS is looked up again this often, so turning it on in Settings works without reconnecting.
constexpr TickType_t NOT_SHARED_RETRY_TICKS = pdMS_TO_TICKS(10000);
// Measured: ANCS and AMS discovery leave ~1.6 KB of 3.5 KB unused; reading the phone's clock needs a little more.
constexpr uint32_t TASK_STACK_BYTES = 4096;
// Bluetooth SIG Current Time Service: Current Time and Local Time Information.
constexpr uint16_t CURRENT_TIME_SERVICE_UUID = 0x1805;
constexpr uint16_t CURRENT_TIME_UUID = 0x2A2B;
constexpr uint16_t LOCAL_TIME_INFORMATION_UUID = 0x2A0F;
constexpr BaseType_t TASK_CORE = 0;
// After subscribing (every board start and reconnect), events this soon are part of iOS's replay of what is already on
// the phone, even when not flagged pre-existing (such as a grouped thread re-sent as modified): the board starts empty.
constexpr uint32_t REPLAY_SETTLE_MILLIS = 10000;
// On subscribe iOS replays everything already in Notification Centre at once; each is fetched in turn.
constexpr UBaseType_t COMMAND_QUEUE_LENGTH = 32;
constexpr UBaseType_t EVENT_QUEUE_LENGTH = 4;

uint32_t readUint32(const uint8_t *bytes) {
    return bytes[0] | bytes[1] << 8 | bytes[2] << 16 | static_cast<uint32_t>(bytes[3]) << 24;
}

// Copies an attribute value into a fixed text field, cut to fit and always terminated.
void copyAttribute(char *field, size_t fieldSize, const uint8_t *value, size_t length) {
    size_t copiedLength = std::min(length, fieldSize - 1);
    std::memcpy(field, value, copiedLength);
    field[copiedLength] = '\0';
}

}  // namespace

bool AncsClient::start(MediaClient &mediaClient) {
    media = &mediaClient;
    commandQueue = xQueueCreate(COMMAND_QUEUE_LENGTH, sizeof(Command));
    eventQueue = xQueueCreate(EVENT_QUEUE_LENGTH, sizeof(NotificationEvent));
    responseReady = xSemaphoreCreateBinary();
    clockQueue = xQueueCreate(1, sizeof(board::PhoneClock));
    if (commandQueue == nullptr || eventQueue == nullptr || responseReady == nullptr || clockQueue == nullptr) return false;
    return xTaskCreatePinnedToCore(runTask, "ancs", TASK_STACK_BYTES, this, 1, &taskHandle, TASK_CORE) == pdPASS;
}

void AncsClient::requestSession(uint16_t connectionHandle) {
    Command command{Command::Kind::START_SESSION, connectionHandle, 0, 0, 0, false, false};
    if (xQueueSend(commandQueue, &command, 0) != pdTRUE) droppedCount++;
}

void AncsClient::endSession() {
    sessionNumber++;
    isClockRead = false;
    isAwaitingResponse = false;
    state = State::NOT_PAIRED;
}

void AncsClient::enqueueEvent(const NotificationEvent &event) {
    if (xQueueSend(eventQueue, &event, 0) != pdTRUE) droppedCount++;
}

bool AncsClient::takeEvent(NotificationEvent &event) { return xQueueReceive(eventQueue, &event, 0) == pdTRUE; }

void AncsClient::runTask(void *client) {
    auto *ancsClient = static_cast<AncsClient *>(client);
    Command command;
    for (;;) {
        if (xQueueReceive(ancsClient->commandQueue, &command, NOT_SHARED_RETRY_TICKS) != pdTRUE) {
            if (ancsClient->state == State::NOT_SHARED) ancsClient->startSession(ancsClient->sessionConnectionHandle);
            continue;
        }
        if (command.kind == Command::Kind::START_SESSION) {
            ancsClient->startSession(command.connectionHandle);
        } else if (command.kind == Command::Kind::PERFORM_ACTION) {
            ancsClient->performAction(command);
        } else if (command.kind == Command::Kind::MEDIA_COMMAND) {
            ancsClient->media->sendCommand(static_cast<uint8_t>(command.uid));
        } else {
            ancsClient->fetchAttributes(command);
        }
    }
}

void AncsClient::startSession(uint16_t connectionHandle) {
    uint32_t startedSession = sessionNumber;
    sessionConnectionHandle = connectionHandle;
    state = State::DISCOVERING;
    controlPoint = nullptr;
    NimBLEClient *client = NimBLEDevice::getServer()->getClient(connectionHandle);
    NimBLERemoteService *service = client == nullptr ? nullptr : client->getService(ANCS_SERVICE_UUID);
    NimBLERemoteCharacteristic *notificationSource =
        service == nullptr ? nullptr : service->getCharacteristic(NOTIFICATION_SOURCE_UUID);
    NimBLERemoteCharacteristic *dataSource = service == nullptr ? nullptr : service->getCharacteristic(DATA_SOURCE_UUID);
    NimBLERemoteCharacteristic *foundControlPoint =
        service == nullptr ? nullptr : service->getCharacteristic(CONTROL_POINT_UUID);
    // Data Source first: once the Notification Source is subscribed, iOS starts sending events.
    bool isSubscribed =
        notificationSource != nullptr && dataSource != nullptr && foundControlPoint != nullptr &&
        dataSource->subscribe(true, [this](NimBLERemoteCharacteristic *, uint8_t *bytes, size_t length, bool) {
            receiveDataSource(bytes, length);
        });
    if (isSubscribed) {
        subscribedAtMillis = millis();
        isSubscribed = notificationSource->subscribe(
            true, [this](NimBLERemoteCharacteristic *, uint8_t *bytes, size_t length, bool) {
                receiveNotificationSource(bytes, length);
            });
    }
    // Music needs no "Share System Notifications", so it is set up even when ANCS is not shared (once per link: this
    // runs again every few seconds while sharing is off).
    if (!media->isReady) media->startSession(client);
    if (!isClockRead) readPhoneClock(client);
    if (sessionNumber != startedSession) {  // the phone left meanwhile
        media->endSession();
        return;
    }
    controlPoint = isSubscribed ? foundControlPoint : nullptr;
    state = isSubscribed ? State::READY : State::NOT_SHARED;
}

void AncsClient::fetchAttributes(const Command &command) {
    if (state != State::READY || controlPoint == nullptr) return;
    uint32_t uid = command.uid;
    responseLength = 0;
    pendingEvent = NotificationEvent{};
    pendingEvent.uid = uid;
    pendingEvent.category = command.category;
    pendingEvent.isCall = command.category == NotificationEvent::CATEGORY_INCOMING_CALL;
    pendingEvent.hasPositiveAction = (command.eventFlags & FLAG_POSITIVE_ACTION) != 0;
    pendingEvent.hasNegativeAction = (command.eventFlags & FLAG_NEGATIVE_ACTION) != 0;
    pendingEvent.isPreExisting = command.isPreExisting;
    xSemaphoreTake(responseReady, 0);  // forget a completion given after an earlier request timed out
    const uint8_t request[] = {COMMAND_GET_NOTIFICATION_ATTRIBUTES,
                               static_cast<uint8_t>(uid), static_cast<uint8_t>(uid >> 8),
                               static_cast<uint8_t>(uid >> 16), static_cast<uint8_t>(uid >> 24),
                               ATTRIBUTE_APP_IDENTIFIER,
                               ATTRIBUTE_TITLE, static_cast<uint8_t>(TITLE_MAX_BYTES), static_cast<uint8_t>(TITLE_MAX_BYTES >> 8),
                               ATTRIBUTE_SUBTITLE, static_cast<uint8_t>(TITLE_MAX_BYTES), static_cast<uint8_t>(TITLE_MAX_BYTES >> 8),
                               ATTRIBUTE_MESSAGE, static_cast<uint8_t>(MESSAGE_MAX_BYTES), static_cast<uint8_t>(MESSAGE_MAX_BYTES >> 8),
                               ATTRIBUTE_DATE, ATTRIBUTE_POSITIVE_ACTION_LABEL, ATTRIBUTE_NEGATIVE_ACTION_LABEL};
    isAwaitingResponse = true;
    requestedCount++;
    if (!controlPoint->writeValue(request, sizeof(request), true) ||
        xSemaphoreTake(responseReady, RESPONSE_TIMEOUT_TICKS) != pdTRUE) {
        isAwaitingResponse = false;
        droppedCount++;
        return;
    }
    receivedCount++;
    if (xQueueSend(eventQueue, &pendingEvent, 0) != pdTRUE) droppedCount++;
}

void AncsClient::requestAction(uint32_t uid, bool isPositive) {
    if (commandQueue == nullptr) return;
    Command command{Command::Kind::PERFORM_ACTION, 0, uid, 0, 0, false, isPositive};
    xQueueSend(commandQueue, &command, 0);
}

void AncsClient::readPhoneClock(NimBLEClient *client) {
    isClockRead = true;
    NimBLERemoteService *service = client == nullptr ? nullptr : client->getService(NimBLEUUID(CURRENT_TIME_SERVICE_UUID));
    NimBLERemoteCharacteristic *currentTime =
        service == nullptr ? nullptr : service->getCharacteristic(NimBLEUUID(CURRENT_TIME_UUID));
    if (currentTime == nullptr) return;
    NimBLEAttValue timeValue = currentTime->readValue();
    std::optional<int32_t> utcOffsetSeconds;
    if (NimBLERemoteCharacteristic *localTime = service->getCharacteristic(NimBLEUUID(LOCAL_TIME_INFORMATION_UUID))) {
        NimBLEAttValue localTimeValue = localTime->readValue();
        utcOffsetSeconds = board::PhoneClock::decodeUtcOffset(localTimeValue.data(), localTimeValue.size());
    }
    std::optional<board::PhoneClock> clock =
        board::PhoneClock::decodeCurrentTime(timeValue.data(), timeValue.size(), utcOffsetSeconds, uses24HourClock);
    if (clock) xQueueOverwrite(clockQueue, &*clock);
}

bool AncsClient::takeClock(board::PhoneClock &clock) { return xQueueReceive(clockQueue, &clock, 0) == pdTRUE; }

void AncsClient::requestMediaCommand(uint8_t commandId) {
    if (commandQueue == nullptr) return;
    Command command{Command::Kind::MEDIA_COMMAND, 0, commandId, 0, 0, false, false};
    xQueueSend(commandQueue, &command, 0);
}

void AncsClient::performAction(const Command &command) {
    if (state != State::READY || controlPoint == nullptr) return;
    uint32_t uid = command.uid;
    const uint8_t request[] = {COMMAND_PERFORM_NOTIFICATION_ACTION,
                               static_cast<uint8_t>(uid), static_cast<uint8_t>(uid >> 8),
                               static_cast<uint8_t>(uid >> 16), static_cast<uint8_t>(uid >> 24),
                               command.isPositive ? ACTION_POSITIVE : ACTION_NEGATIVE};
    controlPoint->writeValue(request, sizeof(request), true);
}

// On the NimBLE host task: only queue.
void AncsClient::receiveNotificationSource(const uint8_t *bytes, size_t length) {
    if (length < NOTIFICATION_SOURCE_BYTES) return;
    uint8_t eventId = bytes[0];
    uint8_t eventFlags = bytes[1];
    uint32_t uid = readUint32(bytes + 4);
    eventCount++;
    if (eventId == EVENT_REMOVED) {
        NotificationEvent removal;
        removal.isRemoval = true;
        removal.uid = uid;
        if (xQueueSend(eventQueue, &removal, 0) != pdTRUE) droppedCount++;
        return;
    }
    // Added, or modified (iOS re-sends a changed one, such as a grouped thread). Silent ones are kept: under a Focus
    // mode every one is silent.
    if (eventId != EVENT_ADDED && eventId != EVENT_MODIFIED) return;
    // iOS replays what is already on the phone on every connect (and so after every board restart): the board shows
    // only fresh ones, apart from a call still ringing or in progress.
    uint8_t category = bytes[2];
    bool isCallNow = category == NotificationEvent::CATEGORY_INCOMING_CALL || category == NotificationEvent::CATEGORY_ACTIVE_CALL;
    bool isReplaying = millis() - subscribedAtMillis < REPLAY_SETTLE_MILLIS;
    if (((eventFlags & FLAG_PRE_EXISTING) != 0 || isReplaying) && !isCallNow) return;
    Command command{Command::Kind::FETCH_ATTRIBUTES, 0, uid, bytes[2], eventFlags,
                    eventId == EVENT_MODIFIED || (eventFlags & FLAG_PRE_EXISTING) != 0, false};
    if (xQueueSend(commandQueue, &command, 0) != pdTRUE) droppedCount++;
}

// On the NimBLE host task: a response may come in several notifications, so it is gathered until complete.
void AncsClient::receiveDataSource(const uint8_t *bytes, size_t length) {
    if (!isAwaitingResponse) return;
    if (responseLength + length > RESPONSE_BYTES) {
        isAwaitingResponse = false;  // the request times out and is counted as dropped
        return;
    }
    std::memcpy(response + responseLength, bytes, length);
    responseLength += length;
    if (!parseResponse()) return;
    isAwaitingResponse = false;
    xSemaphoreGive(responseReady);
}

// Response: commandID u8, notificationUID u32, then per attribute: attributeID u8, length u16, value.
bool AncsClient::parseResponse() {
    if (responseLength < 5 || response[0] != COMMAND_GET_NOTIFICATION_ATTRIBUTES ||
        readUint32(response + 1) != pendingEvent.uid) {
        return false;
    }
    size_t position = 5;
    for (int attributeIndex = 0; attributeIndex < REQUESTED_ATTRIBUTE_COUNT; attributeIndex++) {
        if (position + 3 > responseLength) return false;
        uint8_t attributeId = response[position];
        size_t valueLength = response[position + 1] | response[position + 2] << 8;
        const uint8_t *value = response + position + 3;
        if (position + 3 + valueLength > responseLength) return false;
        if (attributeId == ATTRIBUTE_APP_IDENTIFIER) {
            copyAttribute(pendingEvent.bundleIdentifier, sizeof(pendingEvent.bundleIdentifier), value, valueLength);
        } else if (attributeId == ATTRIBUTE_TITLE) {
            copyAttribute(pendingEvent.title, sizeof(pendingEvent.title), value, valueLength);
        } else if (attributeId == ATTRIBUTE_SUBTITLE) {
            copyAttribute(pendingEvent.subtitle, sizeof(pendingEvent.subtitle), value, valueLength);
        } else if (attributeId == ATTRIBUTE_MESSAGE) {
            copyAttribute(pendingEvent.message, sizeof(pendingEvent.message), value, valueLength);
        } else if (attributeId == ATTRIBUTE_DATE) {
            copyAttribute(pendingEvent.date, sizeof(pendingEvent.date), value, valueLength);
        } else if (attributeId == ATTRIBUTE_POSITIVE_ACTION_LABEL) {
            copyAttribute(pendingEvent.positiveLabel, sizeof(pendingEvent.positiveLabel), value, valueLength);
        } else if (attributeId == ATTRIBUTE_NEGATIVE_ACTION_LABEL) {
            copyAttribute(pendingEvent.negativeLabel, sizeof(pendingEvent.negativeLabel), value, valueLength);
        }
        position += 3 + valueLength;
    }
    return true;
}
