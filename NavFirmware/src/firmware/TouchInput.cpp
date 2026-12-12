#include "TouchInput.h"

#include <Arduino.h>
#include <SPI.h>
#include <XPT2046_Touchscreen.h>

#include <cstdlib>

namespace {

constexpr int TOUCH_CLK_PIN = 14;
constexpr int TOUCH_DIN_PIN = 13;
constexpr int TOUCH_DO_PIN = 27;
constexpr int TOUCH_CS_PIN = 21;
// The axes are swapped relative to the screen: raw y runs across (high = left), raw x runs down (low = top).
constexpr int TOUCH_RAW_Y_AT_LEFT = 3700;
constexpr int TOUCH_RAW_Y_AT_RIGHT = 400;
constexpr int TOUCH_RAW_X_AT_TOP = 400;
constexpr int TOUCH_RAW_X_AT_BOTTOM = 3850;
constexpr TickType_t POLL_TICKS = pdMS_TO_TICKS(15);
// A press ends after this many polls without contact, so a resistive panel's brief dropouts mid-swipe do not split it.
constexpr int RELEASE_POLLS = 4;
// Movement below this is a tap; a vertical move beyond it is a swipe.
constexpr int SWIPE_PIXELS = 30;
constexpr UBaseType_t GESTURE_QUEUE_LENGTH = 4;
// Measured: ~0.8 KB used.
constexpr uint32_t TASK_STACK_BYTES = 2 * 1024;
// Above the Arduino loop (priority 1, drawing), so polls keep their pace while a frame is drawn.
constexpr UBaseType_t TASK_PRIORITY = 2;
constexpr BaseType_t TASK_CORE = 1;

SPIClass touchBus(VSPI);
XPT2046_Touchscreen touchScreen(TOUCH_CS_PIN);

}  // namespace

bool TouchInput::start(int width, int height) {
    screenWidth = width;
    screenHeight = height;
    gestureQueue = xQueueCreate(GESTURE_QUEUE_LENGTH, sizeof(board::TouchGesture));
    if (gestureQueue == nullptr) return false;
    touchBus.begin(TOUCH_CLK_PIN, TOUCH_DO_PIN, TOUCH_DIN_PIN, TOUCH_CS_PIN);
    if (!touchScreen.begin(touchBus)) return false;
    return xTaskCreatePinnedToCore(runTask, "touch", TASK_STACK_BYTES, this, TASK_PRIORITY, &taskHandle, TASK_CORE) == pdPASS;
}

bool TouchInput::takeGesture(board::TouchGesture &gesture) { return xQueueReceive(gestureQueue, &gesture, 0) == pdTRUE; }

void TouchInput::enqueueGesture(const board::TouchGesture &gesture) { xQueueSend(gestureQueue, &gesture, 0); }

void TouchInput::runTask(void *touchInput) {
    auto *input = static_cast<TouchInput *>(touchInput);
    for (;;) {
        input->pollTouch();
        vTaskDelay(POLL_TICKS);
    }
}

void TouchInput::pollTouch() {
    if (touchScreen.touched()) {
        TS_Point rawPoint = touchScreen.getPoint();
        int16_t screenX = static_cast<int16_t>(constrain(
            map(rawPoint.y, TOUCH_RAW_Y_AT_LEFT, TOUCH_RAW_Y_AT_RIGHT, 0, screenWidth - 1), 0, screenWidth - 1));
        int16_t screenY = static_cast<int16_t>(constrain(
            map(rawPoint.x, TOUCH_RAW_X_AT_TOP, TOUCH_RAW_X_AT_BOTTOM, 0, screenHeight - 1), 0, screenHeight - 1));
        if (!isPressed) {
            isPressed = true;
            currentGesture.startX = screenX;
            currentGesture.startY = screenY;
        }
        currentGesture.endX = screenX;
        currentGesture.endY = screenY;
        releasedPollCount = 0;
        return;
    }
    if (!isPressed || ++releasedPollCount < RELEASE_POLLS) return;
    isPressed = false;
    int moveX = currentGesture.endX - currentGesture.startX;
    int moveY = currentGesture.endY - currentGesture.startY;
    if (std::abs(moveY) >= SWIPE_PIXELS && std::abs(moveY) > std::abs(moveX)) {
        currentGesture.kind = moveY > 0 ? board::TouchGesture::Kind::SWIPE_DOWN : board::TouchGesture::Kind::SWIPE_UP;
    } else if (std::abs(moveX) < SWIPE_PIXELS) {
        currentGesture.kind = board::TouchGesture::Kind::TAP;
    } else {
        currentGesture.kind = board::TouchGesture::Kind::SWIPE_SIDEWAYS;
    }
    xQueueSend(gestureQueue, &currentGesture, 0);
}
