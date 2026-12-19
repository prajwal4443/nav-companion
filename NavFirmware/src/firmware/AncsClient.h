// Reads the iPhone's notifications over the link the app already opened, from Apple's Notification Center Service
// (ANCS): iOS shows it only on an encrypted (paired) link, and only when "Share System Notifications" is on for the
// board. NimBLE calls back on its host task, where a blocking GATT call would deadlock, so discovery and the
// attribute requests run on this class's own task and the callbacks only queue. The same task sets up and drives the
// phone's media service (MediaClient), so music costs no second task.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "../board/ESP32Core.h"

class NimBLEClient;
class NimBLERemoteCharacteristic;
class MediaClient;

// A notification added or removed on the phone; text fields are UTF-8 as iOS sent them, cut to fit.
struct NotificationEvent {
    static constexpr uint8_t CATEGORY_INCOMING_CALL = 1;
    static constexpr uint8_t CATEGORY_MISSED_CALL = 2;
    // Not in Apple's published list (0-11): seen on iOS 18 for a call just answered, removed when it ends.
    static constexpr uint8_t CATEGORY_ACTIVE_CALL = 12;

    bool isRemoval = false;
    bool isCall = false;  // a ringing call (category INCOMING_CALL)
    uint8_t category = 0;  // ANCS CategoryID: 1 incoming call, 2 missed call, ...
    // The buttons iOS offers for it (Answer / Decline on a ringing call), pressed with AncsClient::requestAction.
    bool hasPositiveAction = false;
    bool hasNegativeAction = false;
    char positiveLabel[16] = {};
    char negativeLabel[16] = {};
    bool isPreExisting = false;  // already on the phone when the board connected
    uint32_t uid = 0;
    char bundleIdentifier[48] = {};
    char title[48] = {};
    char subtitle[48] = {};  // some apps put the sender or subject here
    char message[161] = {};
    char date[16] = {};  // "yyyyMMdd'T'HHmmSS"
};

class AncsClient {
public:
    enum class State : uint8_t { NOT_PAIRED, DISCOVERING, NOT_SHARED, READY };

    // `mediaClient` is set up on every encrypted link, beside ANCS.
    bool start(MediaClient &mediaClient);
    // From the NimBLE host task: the link to the phone is now encrypted, so ANCS and AMS can be looked up.
    void requestSession(uint16_t connectionHandle);
    // From the NimBLE host task: the phone disconnected.
    void endSession();
    bool takeEvent(NotificationEvent &event);
    // The least stack the task has had left (for sizing it).
    size_t calculateStackSpareBytes() const { return taskHandle == nullptr ? 0 : uxTaskGetStackHighWaterMark(taskHandle); }
    // From the frame builder: presses one of the notification's buttons on the phone (positive: Answer, Call back;
    // negative: Decline, Clear). Does nothing unless ANCS is ready.
    void requestAction(uint32_t uid, bool isPositive);
    // The phone's time, read from its Current Time Service once per paired link (before, or without, the app).
    bool takeClock(board::PhoneClock &clock);
    // The rider's 12/24-hour choice as the app last sent it; CTS does not say, so its clock uses this.
    std::atomic<bool> uses24HourClock{true};
    // From the frame builder: sends one AMS remote command (board::AmsId) to the phone's player.
    void requestMediaCommand(uint8_t commandId);
    // Queues an event as if the phone had sent it (USB serial "N" command, to try the layout without a phone).
    void enqueueEvent(const NotificationEvent &event);

    std::atomic<State> state{State::NOT_PAIRED};
    std::atomic<int> eventCount{0};  // every add/modify/remove iOS reported, pre-existing ones included
    std::atomic<int> requestedCount{0};
    std::atomic<int> receivedCount{0};
    std::atomic<int> droppedCount{0};

private:
    struct Command {
        enum class Kind : uint8_t { START_SESSION, FETCH_ATTRIBUTES, PERFORM_ACTION, MEDIA_COMMAND } kind;
        uint16_t connectionHandle;
        uint32_t uid;  // MEDIA_COMMAND: the AMS command ID
        uint8_t category;
        uint8_t eventFlags;
        bool isPreExisting;
        bool isPositive;  // PERFORM_ACTION only
    };

    // Header, seven attribute headers and the longest values asked for, with room to spare.
    static constexpr size_t RESPONSE_BYTES = 400;

    static void runTask(void *client);
    void startSession(uint16_t connectionHandle);
    void fetchAttributes(const Command &command);
    void performAction(const Command &command);
    void readPhoneClock(NimBLEClient *client);
    void receiveNotificationSource(const uint8_t *bytes, size_t length);
    void receiveDataSource(const uint8_t *bytes, size_t length);
    // True when `response` holds the whole answer to the pending request; fills `pendingEvent`.
    bool parseResponse();

    QueueHandle_t commandQueue = nullptr;
    QueueHandle_t eventQueue = nullptr;
    QueueHandle_t clockQueue = nullptr;
    // Cleared on disconnect: the time is read once per link (startSession runs again while sharing is off).
    std::atomic<bool> isClockRead{false};
    // Given by the host task when a response is complete. Its own semaphore: NimBLE's blocking calls wait on the
    // task's notification value, so a task notification here would collide with them.
    SemaphoreHandle_t responseReady = nullptr;
    TaskHandle_t taskHandle = nullptr;
    MediaClient *media = nullptr;
    // The link the last session ran on, to look again when sharing was off (the user may turn it on later).
    uint16_t sessionConnectionHandle = 0;
    NimBLERemoteCharacteristic *controlPoint = nullptr;
    std::atomic<uint32_t> sessionNumber{0};
    // millis() when the Notification Source was last subscribed; events soon after are iOS's replay (dropped).
    std::atomic<uint32_t> subscribedAtMillis{0};
    std::atomic<bool> isAwaitingResponse{false};
    // The response being reassembled; written by the host task, read and reset by this class's task only while no
    // request is outstanding.
    uint8_t response[RESPONSE_BYTES] = {};
    size_t responseLength = 0;
    NotificationEvent pendingEvent;
};
