// The panel's XPT2046 resistive touch, on its own VSPI pins (see ESP32DisplayTest; LovyanGFX's driver missed most
// presses). T_IRQ is not wired, so a small task polls it and turns each press into a tap or a swipe, queued for the
// frame builder.
#pragma once

#include <cstdint>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "../board/NotificationCenter.h"

class TouchInput {
public:
    bool start(int screenWidth, int screenHeight);
    bool takeGesture(board::TouchGesture &gesture);
    // The least stack the task has had left (for sizing it).
    size_t calculateStackSpareBytes() const { return taskHandle == nullptr ? 0 : uxTaskGetStackHighWaterMark(taskHandle); }
    // Queues a gesture as if it were touched (USB serial "G" command, to try the screens without a finger).
    void enqueueGesture(const board::TouchGesture &gesture);

private:
    static void runTask(void *touchInput);
    void pollTouch();

    QueueHandle_t gestureQueue = nullptr;
    TaskHandle_t taskHandle = nullptr;
    int screenWidth = 0;
    int screenHeight = 0;
    bool isPressed = false;
    int releasedPollCount = 0;
    board::TouchGesture currentGesture;
};
