// Reads what the iPhone is playing and sends it music commands, over Apple's Media Service (AMS) on the paired link.
// It has no task of its own: AncsClient's task, which already talks to the phone's services, runs its discovery and
// its writes (blocking GATT calls would deadlock in NimBLE's callbacks). The callbacks only queue events.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

class NimBLEClient;
class NimBLERemoteCharacteristic;

// One AMS notification: an attribute's new value (UTF-8, cut to fit; iOS also cuts long ones to the link's packet
// size), or the list of commands the playing app supports now.
struct MediaEvent {
    static constexpr size_t MAX_VALUE_BYTES = 63;
    bool isCommandList = false;
    uint8_t entity = 0;
    uint8_t attribute = 0;
    uint8_t length = 0;
    uint8_t value[MAX_VALUE_BYTES + 1] = {};
};

class MediaClient {
public:
    bool start();
    // On AncsClient's task, once the link is encrypted: finds AMS and asks for the player and track attributes the
    // board shows. False when the phone does not offer AMS on this link.
    bool startSession(NimBLEClient *client);
    // From the NimBLE host task: the phone disconnected.
    void endSession();
    // On AncsClient's task: one AMS remote command (board::AmsId).
    void sendCommand(uint8_t commandId);
    bool takeEvent(MediaEvent &event);
    // Queues an event as if the phone had sent it (USB serial "M" command, to try the layout without a phone).
    void enqueueEvent(const MediaEvent &event);

    std::atomic<bool> isReady{false};
    std::atomic<int> droppedCount{0};

private:
    void receiveEntityUpdate(const uint8_t *bytes, size_t length);
    void receiveCommandList(const uint8_t *bytes, size_t length);

    QueueHandle_t eventQueue = nullptr;
    NimBLERemoteCharacteristic *remoteCommand = nullptr;
};
