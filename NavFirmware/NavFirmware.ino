// NavCompanion ESP32 board. The iPhone connects over BLE exactly as to the Android stand-in (ESP32StandIn); the board
// keeps map sections in flash, interpolates the rider between 1 Hz packets and draws the 2.8" 240x320 layout: a flat
// heading-up map with 3D buildings. Without navigation it shows a home screen (the phone's clock and date), and it
// mirrors the iPhone's notifications once paired (src/firmware/AncsClient). The board logic in src/board is plain C++
// that started as a line-for-line port of the stand-in; since then this firmware leads (3D buildings, greyed passed
// route, spaced names, home screen) and the stand-in is not updated.
// host-test/ replays a recorded drive through it on the PC (draw lists, no screen).
//
// The two cores work as a pipeline. Core 0 (frameBuilderTask, beside the NimBLE host) owns all board state: it takes
// the phone's writes, sends the status and builds the next frame's draw list. Core 1 (the Arduino loop) only
// rasterizes the latest finished list to the panel. A frame then costs the longer of the two, not their sum.
#include <Arduino.h>

#include <algorithm>
#include <atomic>
#include <new>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_system.h>

#include <NimBLEDevice.h>
#include <Preferences.h>

#include <cstring>

#include "src/board/ESP32Core.h"
#include "src/board/ESP32Renderer.h"
#include "src/firmware/BleLink.h"
#include "src/firmware/FirmwareUpdater.h"
#include "src/firmware/FlashSectionStorage.h"
#include "src/firmware/NavDisplay.h"
#include "src/firmware/TftRasterizer.h"
#include "src/firmware/TouchInput.h"
// The build tag build.sh writes ("0.5 (618b532, 2026-12-20)"); not in git.
#if __has_include("src/firmware/BuildTag.h")
#include "src/firmware/BuildTag.h"
#else
#define BUILD_TAG "unknown build"
#endif

namespace {

constexpr const char *DEVICE_NAME = "NavCompanion ESP32";
constexpr uint32_t STATUS_REPEAT_MILLIS = 1000;
constexpr uint32_t SERIAL_REPORT_MILLIS = 1000;
// Two band buffers of this many rows (9.6 KB each): one is drawn while the other goes out to the panel.
constexpr int BAND_HEIGHT = 20;
// A section bigger than this cannot be assembled in RAM (the ~80 KB/km target with headroom; real ones are 6–16 KB).
constexpr size_t MAX_SECTION_BYTES = 96 * 1024;
// The phone sends one section at a time; two partials cover a resend overlapping the next section.
constexpr size_t MAX_PARTIAL_SECTIONS = 2;
// Measured: a dense frame leaves ~12 KB of 16 KB unused ("stack spare" in the serial report).
constexpr uint32_t FRAME_BUILDER_STACK_BYTES = 10 * 1024;
constexpr BaseType_t FRAME_BUILDER_CORE = 0;
// Below either, the frame being built stops adding map features (ESP32Renderer::isMemoryLow). The rest is left for
// the route, the names already placed, BLE and the next chunk: a failed allocation can abort before it is caught.
constexpr size_t LOW_MEMORY_FREE_BYTES = 32 * 1024;
constexpr size_t LOW_MEMORY_LARGEST_BLOCK_BYTES = 12 * 1024;
// A frame that still ran out raises the free-RAM threshold by a step (up to the cap), so the next frames stop adding
// features earlier and the screen shows a lighter map instead of nothing; each built frame eases it back a little.
constexpr size_t LOW_MEMORY_RAISE_STEP_BYTES = 4 * 1024;
constexpr size_t LOW_MEMORY_FREE_BYTES_CAP = 48 * 1024;
constexpr size_t LOW_MEMORY_EASE_STEP_BYTES = 64;
// A trimmed frame turns the 3D buildings off, so the map does not flicker between full and partial: for this long at
// first, twice as long each time they are trimmed again soon after coming back, up to the cap.
constexpr uint32_t BUILDINGS_OFF_FIRST_MILLIS = 30000;
constexpr uint32_t BUILDINGS_OFF_CAP_MILLIS = 300000;
// After a finished update, long enough for the phone to get the last status before the board restarts.
constexpr uint32_t RESTART_AFTER_UPDATE_MILLIS = 1500;
// A new firmware that restarts this often before any phone connects is given up for the previous one.
constexpr int MAX_UNCONFIRMED_BOOTS = 3;

NavDisplay display;
TftRasterizer rasterizer(display, BAND_HEIGHT);
FlashSectionStorage sectionStorage;
BleLink bleLink;
TouchInput touchInput;
FirmwareUpdater firmwareUpdater;
// Settings kept across restarts: the rider's 12/24-hour clock ("clock24"), for the time the board reads itself, the
// backlight schedule set in the app ("backlight", a BRIGHTNESS message), and
// how often a new firmware has started without a phone connecting ("pendingBoots", -1 once confirmed).
Preferences savedSettings;
uint32_t updateFinishedAtMillis = 0;
board::ESP32Core *core = nullptr;  // touched only by frameBuilderTask once it runs
// False until display, storage, BLE and the band buffer are all up; the loop does nothing until then.
bool isReady = false;

// The hand-off between the cores: the builder swaps a finished list in, the loop swaps it out to draw.
SemaphoreHandle_t handoffMutex = nullptr;
board::DrawList readyCommands;
bool hasReadyCommands = false;

// Set by an "S" line on USB serial (tools/capture_screenshot.py): the next frame drawn is also sent as a screenshot.
bool isScreenshotRequested = false;
// Frames the loop drew, and the time it spent drawing them; the builder reads and resets these once a second.
std::atomic<int> drawnFrameCount{0};
std::atomic<uint32_t> drawMillisTotal{0};

double readClockSeconds() { return millis() / 1000.0; }

void showStartupError(const char *message) {
    Serial.printf("ERROR: %s\n", message);
    display.fillScreen(TFT_BLACK);
    display.setTextColor(TFT_RED);
    display.setTextDatum(lgfx::middle_center);
    display.drawString(message, display.width() / 2, display.height() / 2);
}

// ---- core 0: board state and frame building ----

struct BuilderStats {
    uint32_t lastStatusAtMillis = 0;
    uint32_t lastReportAtMillis = 0;
    int rejectedPacketCount = 0;
    int builtFrameCount = 0;
    uint32_t buildMillisTotal = 0;
    size_t lastCommandCount = 0;
    int trimmedFrameCount = 0;  // frames that left features out because RAM ran low
};

BuilderStats builderStats;
IncomingWrite incomingWrite;
IncomingChunk incomingChunk;
// Frames or writes dropped because RAM ran out; the board carries on with the next one.
// Largest allocation the heap has refused since boot (from ESP-IDF's failed-allocation hook), to tell what ran out.
volatile size_t largestFailedAllocationBytes = 0;
int receiveOutOfMemoryCount = 0;  // map chunks or packets lost to a failed allocation
int buildOutOfMemoryCount = 0;    // frames skipped for the same reason

void sendStatus(bool isForced) {
    std::optional<board::ESP32Status> status = core->buildStatus();
    if (!status) return;
    builderStats.lastStatusAtMillis = millis();
    bleLink.publishStatus(status->encodeStatus(), isForced);
}

// Tells the phone (and USB serial) where the update is, and puts its progress on the screen.
void reportFirmwareStatus() {
    FirmwareUpdater::State state = firmwareUpdater.state();
    bleLink.notifyControl(firmwareUpdater.encodeStatus());
    Serial.printf("firmware: state %d, error %d, next %u\n", static_cast<int>(state),
                  static_cast<int>(firmwareUpdater.error()), static_cast<unsigned>(firmwareUpdater.nextOffset()));
    bool isFinished = state == FirmwareUpdater::State::FINISHED;
    core->firmwareUpdate.isActive = state == FirmwareUpdater::State::RECEIVING || isFinished;
    core->firmwareUpdate.isRestarting = isFinished;
    core->firmwareUpdate.percent = firmwareUpdater.calculatePercent();
    if (isFinished) {
        updateFinishedAtMillis = millis();
        // The new firmware must reach a phone to stay; it was written to the slot the board will now start.
        savedSettings.putString("pendingSlot", esp_ota_get_boot_partition()->label);
        savedSettings.putInt("pendingBoots", 0);
    }
}

board::BacklightSchedule backlightSchedule;

// Sets the backlight to the schedule's level for now; cheap when nothing changed, so called every loop.
void updateBacklight() {
    static int shownPercent = -1;
    int percent = backlightSchedule.calculatePercent(core->calculateLocalTime(readClockSeconds()));
    if (percent == shownPercent) return;
    shownPercent = percent;
    display.setBrightness(static_cast<uint8_t>(percent * 255 / 100));
}

// The schedule saved by the last BRIGHTNESS message, or full brightness all the time.
void loadBacklightSchedule() {
    uint8_t savedMessage[board::BacklightSchedule::ENCODED_BYTES];
    size_t savedLength = savedSettings.getBytes("backlight", savedMessage, sizeof(savedMessage));
    if (auto schedule = board::BacklightSchedule::decodeSchedule(savedMessage, savedLength)) backlightSchedule = *schedule;
}

void receiveControlMessages() {
    IncomingControl controlMessage;
    while (bleLink.takeControlMessage(controlMessage)) {
        uint8_t kind = controlMessage.length > 0 ? controlMessage.bytes[0] : 0;
        if (kind == board::BoardControl::PHONE_STATUS) {
            if (auto status = board::PhoneStatus::decodePhoneStatus(controlMessage.bytes, controlMessage.length)) {
                core->phoneStatus = status;
            }
        } else if (kind == board::BoardControl::BRIGHTNESS) {
            auto schedule = board::BacklightSchedule::decodeSchedule(controlMessage.bytes, controlMessage.length);
            if (schedule) {
                backlightSchedule = *schedule;
                savedSettings.putBytes("backlight", controlMessage.bytes, controlMessage.length);
            }
        } else if (kind == board::BoardControl::RECENT_PLACE) {
            core->recentPlaces.receivePlace(controlMessage.bytes, controlMessage.length);
        } else if (kind == board::BoardControl::ROUTE_FAILED) {
            core->recentPlaces.receiveRouteFailure(controlMessage.bytes, controlMessage.length, readClockSeconds());
        } else if (kind == board::BoardControl::FIRMWARE_BEGIN) {
            firmwareUpdater.beginUpdate(controlMessage.bytes, controlMessage.length, core->isNavigating(readClockSeconds()));
            reportFirmwareStatus();
        } else if (kind == board::BoardControl::FIRMWARE_ABORT) {
            if (firmwareUpdater.abortUpdate(FirmwareUpdater::Error::ABORTED)) reportFirmwareStatus();
        }
    }
}

// A firmware installed by an update is kept once a phone has connected to it (so it can at least take the next
// update); until then each start counts against it (rollBackUnconfirmedFirmware).
void confirmRunningFirmware() {
    static bool isConfirmed = false;
    if (isConfirmed) return;
    isConfirmed = true;
    if (savedSettings.getInt("pendingBoots", -1) < 0) return;
    savedSettings.putInt("pendingBoots", -1);
    Serial.println("firmware: the new firmware is confirmed (a phone connected)");
}

// The Arduino core's bootloader does not roll back a bad update by itself, so the firmware does: a new one that keeps
// restarting (a crash, or the rider power-cycling a board that cannot reach the phone) before any phone connected is
// given up, and the board starts the previous firmware, still in the other slot.
void rollBackUnconfirmedFirmware() {
    int pendingBoots = savedSettings.getInt("pendingBoots", -1);
    if (pendingBoots < 0) return;
    // Another firmware runs (flashed over USB since): the pending update no longer matters.
    if (savedSettings.getString("pendingSlot", "") != esp_ota_get_running_partition()->label) {
        savedSettings.putInt("pendingBoots", -1);
        return;
    }
    if (pendingBoots < MAX_UNCONFIRMED_BOOTS) {
        savedSettings.putInt("pendingBoots", pendingBoots + 1);
        return;
    }
    savedSettings.putInt("pendingBoots", -1);
    const esp_partition_t *previousSlot = esp_ota_get_next_update_partition(nullptr);
    Serial.printf("firmware: started %d times without a phone; going back to the firmware in %s\n", pendingBoots,
                  previousSlot->label);
    Serial.flush();
    if (esp_ota_set_boot_partition(previousSlot) == ESP_OK) ESP.restart();
}

void receiveQueuedWrites() {
    while (bleLink.takeLivePacket(incomingWrite)) {
        if (core->receiveLivePacket(incomingWrite.bytes, incomingWrite.length, readClockSeconds())) {
            core->recentPlaces.finishStarting();
        } else {
            builderStats.rejectedPacketCount++;
        }
    }
    // Control first: an update's begin must be seen before its first chunks, which share the chunk queue.
    receiveControlMessages();
    while (bleLink.takeMapChunk(incomingChunk)) {
        if (incomingChunk.isFirmware) {
            if (firmwareUpdater.writeChunk(incomingChunk.bytes, incomingChunk.length, millis())) reportFirmwareStatus();
            core->firmwareUpdate.percent = firmwareUpdater.calculatePercent();
        } else if (core->receiveMapChunk(incomingChunk.bytes, incomingChunk.length)) {
            sendStatus(false);
        }
    }
    if (bleLink.consumeSubscription()) sendStatus(true);
    board::PhoneClock phoneClock;
    if (bleLink.phoneNotifications.takeClock(phoneClock)) {
        Serial.printf("clock: from the phone's Current Time Service, UTC offset %d s\n",
                      static_cast<int>(phoneClock.utcOffsetSeconds));
        core->receiveClock(phoneClock, readClockSeconds());
    }
    if (bleLink.takeClock(phoneClock)) {
        core->receiveClock(phoneClock, readClockSeconds());
        if (phoneClock.uses24HourClock != bleLink.phoneNotifications.uses24HourClock) {
            bleLink.phoneNotifications.uses24HourClock = phoneClock.uses24HourClock;
            savedSettings.putBool("clock24", phoneClock.uses24HourClock);
        }
    }
    bool isConnectedNow = bleLink.connectedCount > 0;
    if (core->isPhoneConnected && !isConnectedNow) {
        // The phone left: its battery and music are no longer known, and an update cannot go on.
        core->phoneStatus.reset();
        core->mediaPlayer.clearPlayer();
        if (firmwareUpdater.abortUpdate(FirmwareUpdater::Error::ABORTED)) reportFirmwareStatus();
    }
    core->isPhoneConnected = isConnectedNow;
    if (isConnectedNow) confirmRunningFirmware();
    core->hasPairingFailed = bleLink.wasPairingDeclined;
    board::NotificationCenter &notificationCenter = core->notificationCenter;
    NotificationEvent notificationEvent;
    while (bleLink.phoneNotifications.takeEvent(notificationEvent)) {
        if (notificationEvent.isRemoval) {
            Serial.printf("notification %u removed\n", static_cast<unsigned>(notificationEvent.uid));
            notificationCenter.removeNotification(notificationEvent.uid);
            core->callLog.removeCall(notificationEvent.uid);
            continue;
        }
        // Lengths only, never the text: enough to tell what iOS hides (an app locked with Face ID, say).
        Serial.printf("notification %u (category %u) from %s: title %u, subtitle %u, message %u bytes%s\n",
                      static_cast<unsigned>(notificationEvent.uid), static_cast<unsigned>(notificationEvent.category),
                      notificationEvent.bundleIdentifier, static_cast<unsigned>(strlen(notificationEvent.title)),
                      static_cast<unsigned>(strlen(notificationEvent.subtitle)),
                      static_cast<unsigned>(strlen(notificationEvent.message)),
                      notificationEvent.isPreExisting ? " (already on the phone)" : "");
        board::PhoneNotification notification = board::PhoneNotification::buildNotification(
            notificationEvent.uid, notificationEvent.isCall, notificationEvent.bundleIdentifier, notificationEvent.title,
            notificationEvent.subtitle, notificationEvent.message, notificationEvent.date);
        bool isMissedCall = notificationEvent.category == NotificationEvent::CATEGORY_MISSED_CALL;
        bool isActiveCall = notificationEvent.category == NotificationEvent::CATEGORY_ACTIVE_CALL;
        if ((notificationEvent.isCall || isMissedCall || isActiveCall) && !notificationCenter.isHidingEverything()) {
            board::CallRecord::Kind kind = isMissedCall   ? board::CallRecord::Kind::MISSED
                                           : isActiveCall ? board::CallRecord::Kind::ACTIVE
                                                          : board::CallRecord::Kind::RINGING;
            // Which buttons iOS offers (and their names) decides what the board can do with each kind of call.
            Serial.printf("call: %s, buttons \"%s\" / \"%s\"\n", isMissedCall ? "missed" : isActiveCall ? "active" : "ringing",
                          notificationEvent.hasPositiveAction ? notificationEvent.positiveLabel : "-",
                          notificationEvent.hasNegativeAction ? notificationEvent.negativeLabel : "-");
            core->callLog.receiveCall(notification, kind,
                                      notificationEvent.hasPositiveAction ? notificationEvent.positiveLabel : "",
                                      notificationEvent.hasNegativeAction ? notificationEvent.negativeLabel : "",
                                      readClockSeconds());
        }
        // Ringing and active calls have their own screen and bar; missed calls go in the list as well, as on the phone.
        if (notificationEvent.isCall || isActiveCall) continue;
        notificationCenter.receiveNotification(notification, notificationEvent.bundleIdentifier,
                                               notificationEvent.isPreExisting, readClockSeconds());
    }
    static std::string appRules;
    if (bleLink.takeAppRules(appRules)) notificationCenter.receiveAppRules(appRules);
    static int publishedSeenAppsVersion = 0;
    if (notificationCenter.seenAppsVersion() != publishedSeenAppsVersion) {
        publishedSeenAppsVersion = notificationCenter.seenAppsVersion();
        bleLink.publishSeenApps(notificationCenter.listSeenApps());
    }
    board::TouchGesture gesture;
    while (touchInput.takeGesture(gesture)) {
        static const char *const GESTURE_NAMES[] = {"tap", "swipe down", "swipe up", "swipe sideways"};
        Serial.printf("touch: %s from %d,%d to %d,%d\n", GESTURE_NAMES[static_cast<int>(gesture.kind)], gesture.startX,
                      gesture.startY, gesture.endX, gesture.endY);
        board::ESP32Renderer::handleGesture(*core, gesture, readClockSeconds(), board::DisplayProfile::ILI9341_2_8);
    }
    uint8_t chosenPlace = 0;
    while (core->recentPlaces.takeChoice(chosenPlace)) {
        Serial.printf("recent places: starting the route to place %u\n", static_cast<unsigned>(chosenPlace));
        bleLink.notifyControl({board::BoardControl::RECENT_PLACE_CHOSEN, chosenPlace});
    }
    board::CallAction callAction;
    while (core->callLog.takeAction(callAction)) {
        Serial.printf("call: pressing the %s button\n", callAction.isPositive ? "positive" : "negative");
        bleLink.phoneNotifications.requestAction(callAction.uid, callAction.isPositive);
    }
    MediaEvent mediaEvent;
    while (bleLink.phoneMedia.takeEvent(mediaEvent)) {
        if (mediaEvent.isCommandList) {
            core->mediaPlayer.receiveAvailableCommands(mediaEvent.value, mediaEvent.length);
        } else {
            core->mediaPlayer.receiveAttribute(mediaEvent.entity, mediaEvent.attribute,
                                               std::string(reinterpret_cast<const char *>(mediaEvent.value), mediaEvent.length),
                                               readClockSeconds());
        }
    }
    uint8_t mediaCommand = 0;
    while (core->mediaPlayer.takeCommand(mediaCommand)) {
        Serial.printf("music: sending command %u\n", static_cast<unsigned>(mediaCommand));
        bleLink.phoneNotifications.requestMediaCommand(mediaCommand);
    }
}

void recordFailedAllocation(size_t requestedBytes, uint32_t, const char *) {
    if (requestedBytes > largestFailedAllocationBytes) largestFailedAllocationBytes = requestedBytes;
}

// Touched only by the frame builder (core 0).
size_t lowMemoryFreeBytes = LOW_MEMORY_FREE_BYTES;
uint32_t buildingsOffUntilMillis = 0;
uint32_t buildingsOffMillis = BUILDINGS_OFF_FIRST_MILLIS;

// What the guard saw since the last report: the lowest free RAM and largest block mid-frame, and how many of its
// checks found each limit crossed (free RAM first). Tells a frame that needs too much RAM from a fragmented heap.
struct GuardReport {
    size_t lowestFreeBytes = SIZE_MAX;
    size_t lowestLargestBlockBytes = SIZE_MAX;
    int lowFreeChecks = 0;
    int lowBlockChecks = 0;
};
GuardReport guardReport;

// Lowest free RAM (all tasks) inside each stage of a map frame since the last report (BuildStage order), from the
// heap's own low-water mark, so it also catches allocations between the guard's checks.
size_t stageLowestFreeBytes[board::ESP32Renderer::BUILD_STAGE_COUNT] = {SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX};
int activeBuildStage = -1;

void finishBuildStage() {
    if (activeBuildStage < 0) return;
    size_t lowestFreeBytes = heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT);
    heap_caps_monitor_local_minimum_free_size_stop();
    stageLowestFreeBytes[activeBuildStage] = std::min(stageLowestFreeBytes[activeBuildStage], lowestFreeBytes);
    activeBuildStage = -1;
}

void markBuildStage(board::ESP32Renderer::BuildStage stage) {
    finishBuildStage();
    heap_caps_monitor_local_minimum_free_size_start();
    activeBuildStage = static_cast<int>(stage);
}

bool isHeapNearlyExhausted() {
    size_t freeBytes = ESP.getFreeHeap();
    size_t largestBlockBytes = ESP.getMaxAllocHeap();
    guardReport.lowestFreeBytes = std::min(guardReport.lowestFreeBytes, freeBytes);
    guardReport.lowestLargestBlockBytes = std::min(guardReport.lowestLargestBlockBytes, largestBlockBytes);
    bool isFreeLow = freeBytes < lowMemoryFreeBytes;
    bool isBlockLow = largestBlockBytes < LOW_MEMORY_LARGEST_BLOCK_BYTES;
    if (isFreeLow) {
        guardReport.lowFreeChecks++;
    } else if (isBlockLow) {
        guardReport.lowBlockChecks++;
    }
    return isFreeLow || isBlockLow;
}

bool isPreviousFrameTaken() {
    xSemaphoreTake(handoffMutex, portMAX_DELAY);
    bool isTaken = !hasReadyCommands;
    xSemaphoreGive(handoffMutex);
    return isTaken;
}

void handOffFrame(board::DrawList &commands) {
    xSemaphoreTake(handoffMutex, portMAX_DELAY);
    readyCommands = std::move(commands);
    commands = {};
    hasReadyCommands = true;
    xSemaphoreGive(handoffMutex);
}

// Why the board last started: a restart mid-ride (brownout, crash, watchdog) shows up in every ride-log line.
const char *describeResetReason() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "poweron";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "crash";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_DEEPSLEEP: return "deepsleep";
        case ESP_RST_EXT: return "external";
        default: return "other";
    }
}

// A guard reading for the logs; 0 when no frame asked since the last report.
unsigned describeGuardBytes(size_t bytes) { return bytes == SIZE_MAX ? 0 : static_cast<unsigned>(bytes); }

// The BOARD_LOG line (see BoardControl::BOARD_LOG), from the same numbers as the serial report.
void sendBoardLog(int framesPerSecond, unsigned long buildMillis, unsigned long drawMillis) {
    if (bleLink.connectedCount == 0) return;
    char line[448];
    int length = std::snprintf(
        line, sizeof line,
        "up=%lu reset=%s nav=%d mode=%s fps=%d build=%lu draw=%lu cmds=%u heap=%lu minheap=%lu block=%lu trimmed=%d bldg=%d "
        "gfree=%u gblock=%u glowfree=%d glowblock=%d "
        "oomr=%d oomb=%d sections=%d freekb=%d flashfail=%d pkts=%d bad=%d chunks=%d dropped=%d mtu=%d adv=%d "
        "ancs=%d nev=%d nshown=%d ndrop=%d music=%d mdrop=%d",
        static_cast<unsigned long>(millis() / 1000), describeResetReason(), core->isNavigating(readClockSeconds()) ? 1 : 0,
        !core->latestFrame ? "none" : core->latestFrame->mode == board::NavMode::MAP ? "map" : "pixels", framesPerSecond,
        buildMillis, drawMillis, static_cast<unsigned>(builderStats.lastCommandCount),
        static_cast<unsigned long>(ESP.getFreeHeap()), static_cast<unsigned long>(ESP.getMinFreeHeap()),
        static_cast<unsigned long>(ESP.getMaxAllocHeap()), builderStats.trimmedFrameCount,
        board::ESP32Renderer::areBuildingsShown ? 1 : 0, describeGuardBytes(guardReport.lowestFreeBytes),
        describeGuardBytes(guardReport.lowestLargestBlockBytes), guardReport.lowFreeChecks, guardReport.lowBlockChecks,
        receiveOutOfMemoryCount, buildOutOfMemoryCount,
        core->store.countStoredSections(), core->store.calculateFreeBytes() / 1024, sectionStorage.countFailedWrites(),
        bleLink.livePacketCount.load(), builderStats.rejectedPacketCount, bleLink.mapChunkCount.load(),
        bleLink.droppedWriteCount.load(), bleLink.negotiatedMtu.load(), bleLink.advertisingRestartCount.load(),
        static_cast<int>(bleLink.phoneNotifications.state.load()), bleLink.phoneNotifications.eventCount.load(),
        bleLink.phoneNotifications.receivedCount.load(), bleLink.phoneNotifications.droppedCount.load(),
        bleLink.phoneMedia.isReady ? 1 : 0, bleLink.phoneMedia.droppedCount.load());
    // A notification carries at most MTU - 3 bytes; the type byte takes one. The most telling fields come first.
    size_t maxTextBytes = static_cast<size_t>(std::max(bleLink.negotiatedMtu.load() - 4, 0));
    size_t textBytes = std::min({static_cast<size_t>(std::max(length, 0)), sizeof line - 1, maxTextBytes});
    std::vector<uint8_t> message{board::BoardControl::BOARD_LOG};
    message.insert(message.end(), line, line + textBytes);
    bleLink.notifyControl(message);
}

// One line a second on USB serial: the same facts the stand-in shows under its screen, plus timing and RAM.
void reportOnSerial() {
    uint32_t nowMillis = millis();
    uint32_t elapsedMillis = nowMillis - builderStats.lastReportAtMillis;
    int drawnFrames = drawnFrameCount.exchange(0);
    uint32_t drawMillis = drawMillisTotal.exchange(0);
    int framesPerSecond = elapsedMillis > 0 ? static_cast<int>(drawnFrames * 1000 / elapsedMillis) : 0;
    core->framesPerSecond = framesPerSecond;
    int builtFrames = builderStats.builtFrameCount;
    const char *mode = "no packet yet";
    if (core->latestFrame) mode = core->latestFrame->mode == board::NavMode::MAP ? "own map" : "pixel fallback";
    Serial.printf(
        "%s mtu %d | packets %d (bad %d) chunks %d (dropped %d) | sections %d free %d KB | %s | %d fps, build %lu ms "
        "(map %ld: buildings %ld roads %ld; names %ld), draw %lu ms, %u commands | heap %lu max block %lu | flash write failures %d, trimmed frames %d (below %u KB), out of memory: receiving %d, building %d (largest refused %u bytes)%s\n",
        bleLink.connectedCount > 0 ? "connected" : "advertising", bleLink.negotiatedMtu.load(), bleLink.livePacketCount.load(),
        builderStats.rejectedPacketCount, bleLink.mapChunkCount.load(), bleLink.droppedWriteCount.load(),
        core->store.countStoredSections(), core->store.calculateFreeBytes() / 1024, mode, framesPerSecond,
        static_cast<unsigned long>(builtFrames > 0 ? builderStats.buildMillisTotal / builtFrames : 0),
        board::ESP32Renderer::lastBuildReport.sectionMicros / 1000, board::ESP32Renderer::lastBuildReport.buildingMicros / 1000,
        board::ESP32Renderer::lastBuildReport.roadMicros / 1000, board::ESP32Renderer::lastBuildReport.labelMicros / 1000,
        static_cast<unsigned long>(drawnFrames > 0 ? drawMillis / drawnFrames : 0),
        static_cast<unsigned>(builderStats.lastCommandCount), static_cast<unsigned long>(ESP.getFreeHeap()),
        static_cast<unsigned long>(ESP.getMaxAllocHeap()), sectionStorage.countFailedWrites(), builderStats.trimmedFrameCount,
        static_cast<unsigned>(lowMemoryFreeBytes / 1024), receiveOutOfMemoryCount, buildOutOfMemoryCount,
        static_cast<unsigned>(largestFailedAllocationBytes),
        bleLink.isPhoneInputPaused ? " | REPLAY (phone ignored)" : "");
    static const char *const NOTIFICATION_STATES[] = {"not paired", "discovering", "not shared", "ready"};
    Serial.printf("frame lowest free: reading %u, labels %u, assembling %u, finishing %u | ",
                  describeGuardBytes(stageLowestFreeBytes[0]), describeGuardBytes(stageLowestFreeBytes[1]),
                  describeGuardBytes(stageLowestFreeBytes[2]), describeGuardBytes(stageLowestFreeBytes[3]));
    std::fill(std::begin(stageLowestFreeBytes), std::end(stageLowestFreeBytes), SIZE_MAX);
    Serial.printf("buildings %s | mid-frame lowest: free %u, block %u; low checks: free %d, block %d | "
                  "stack spare: builder %u, notifications %u, touch %u | ",
                  board::ESP32Renderer::areBuildingsShown ? "on" : "off (RAM)",
                  describeGuardBytes(guardReport.lowestFreeBytes), describeGuardBytes(guardReport.lowestLargestBlockBytes),
                  guardReport.lowFreeChecks, guardReport.lowBlockChecks,
                  static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
                  static_cast<unsigned>(bleLink.phoneNotifications.calculateStackSpareBytes()),
                  static_cast<unsigned>(touchInput.calculateStackSpareBytes()));
    Serial.printf("pairing: request rc %d, finished %d (encrypted %d, bonded %d), declined %d, bonds %d | ",
                  bleLink.securityRequestResult.load(), bleLink.pairingCompleteCount.load(),
                  bleLink.isLastPairingEncrypted.load(), bleLink.isLastPairingBonded.load(),
                  bleLink.wasPairingDeclined.load(), NimBLEDevice::getNumBonds());
    Serial.printf("music %s (%d dropped) | ", bleLink.phoneMedia.isReady ? "ready" : "off", bleLink.phoneMedia.droppedCount.load());
    Serial.printf("advertising restarts %d | notifications: %s, %d events, %d requested, %d shown, %d dropped\n",
                  bleLink.advertisingRestartCount.load(),
                  NOTIFICATION_STATES[static_cast<int>(bleLink.phoneNotifications.state.load())],
                  bleLink.phoneNotifications.eventCount.load(), bleLink.phoneNotifications.requestedCount.load(), bleLink.phoneNotifications.receivedCount.load(),
                  bleLink.phoneNotifications.droppedCount.load());
    sendBoardLog(framesPerSecond, static_cast<unsigned long>(builtFrames > 0 ? builderStats.buildMillisTotal / builtFrames : 0),
                 static_cast<unsigned long>(drawnFrames > 0 ? drawMillis / drawnFrames : 0));
    builderStats.builtFrameCount = 0;
    builderStats.buildMillisTotal = 0;
    builderStats.lastReportAtMillis = nowMillis;
    guardReport = GuardReport{};
}

void frameBuilderTask(void *) {
    board::DrawList commands;
    for (;;) {
        // Running out of RAM (a dense map, fragmented heap) costs that one write or frame, not a reboot mid-ride.
        try {
            receiveQueuedWrites();
        } catch (const std::bad_alloc &) {
            receiveOutOfMemoryCount++;
        }
        // Build only once the loop has taken the previous list, so every frame shows the newest rider position.
        if (isPreviousFrameTaken()) {
            uint32_t startedAtMillis = millis();
            board::ESP32Renderer::areBuildingsShown = static_cast<int32_t>(startedAtMillis - buildingsOffUntilMillis) >= 0;
            try {
                commands = board::ESP32Renderer::buildDrawList(*core, readClockSeconds(), board::DisplayProfile::ILI9341_2_8);
                finishBuildStage();
                builderStats.buildMillisTotal += millis() - startedAtMillis;
                builderStats.builtFrameCount++;
                builderStats.lastCommandCount = commands.size();
                if (board::ESP32Renderer::lastBuildReport.wasTrimmed) {
                    builderStats.trimmedFrameCount++;
                    // Trimmed again within one off-period of the buildings coming back: keep them off longer.
                    bool isSoonAfterReturn = buildingsOffUntilMillis != 0 &&
                                             static_cast<int32_t>(millis() - buildingsOffUntilMillis) < static_cast<int32_t>(buildingsOffMillis);
                    buildingsOffMillis = isSoonAfterReturn && board::ESP32Renderer::areBuildingsShown
                                             ? std::min(buildingsOffMillis * 2, BUILDINGS_OFF_CAP_MILLIS)
                                             : BUILDINGS_OFF_FIRST_MILLIS;
                    buildingsOffUntilMillis = millis() + buildingsOffMillis;
                }
                handOffFrame(commands);
                if (lowMemoryFreeBytes > LOW_MEMORY_FREE_BYTES) lowMemoryFreeBytes -= LOW_MEMORY_EASE_STEP_BYTES;
            } catch (const std::bad_alloc &) {
                finishBuildStage();
                commands = {};
                buildOutOfMemoryCount++;
                lowMemoryFreeBytes = std::min(lowMemoryFreeBytes + LOW_MEMORY_RAISE_STEP_BYTES, LOW_MEMORY_FREE_BYTES_CAP);
            }
        }
        if (firmwareUpdater.state() == FirmwareUpdater::State::FINISHED && millis() - updateFinishedAtMillis > RESTART_AFTER_UPDATE_MILLIS) {
            Serial.println("firmware: restarting into the new firmware");
            Serial.flush();
            ESP.restart();
        }
        // The status also goes out once a second, so the iPhone sees sections the store dropped behind the rider.
        if (millis() - builderStats.lastStatusAtMillis >= STATUS_REPEAT_MILLIS) sendStatus(false);
        if (millis() - builderStats.lastReportAtMillis >= SERIAL_REPORT_MILLIS) {
            bleLink.keepAdvertising();
            reportOnSerial();
        }
        // Lets core 0's idle task run, which feeds the task watchdog.
        vTaskDelay(1);
    }
}

// ---- core 1 (Arduino loop): drawing ----

// One screenshot row as a text line, "R<row> <hex pixels>", so a line damaged on the way is dropped, not shifted.
void sendScreenshotRow(int row, const uint8_t *pixelBytes, size_t length) {
    static const char HEX_DIGITS[] = "0123456789abcdef";
    static char rowLine[8 + 2 * 480 + 2];
    int used = snprintf(rowLine, sizeof(rowLine), "R%d ", row);
    for (size_t index = 0; index < length && used + 3 < static_cast<int>(sizeof(rowLine)); index++) {
        rowLine[used++] = HEX_DIGITS[pixelBytes[index] >> 4];
        rowLine[used++] = HEX_DIGITS[pixelBytes[index] & 0x0F];
    }
    rowLine[used++] = '\n';
    Serial.write(reinterpret_cast<const uint8_t *>(rowLine), used);
}

bool takeReadyFrame(board::DrawList &commands) {
    xSemaphoreTake(handoffMutex, portMAX_DELAY);
    bool isTaken = hasReadyCommands;
    if (isTaken) {
        // Moving frees the list drawn last, so at most the drawn list and the one being built are in RAM.
        commands = std::move(readyCommands);
        readyCommands = {};
        hasReadyCommands = false;
    }
    xSemaphoreGive(handoffMutex);
    return isTaken;
}

void drawFrame(const board::DrawList &commands) {
    uint32_t startedAtMillis = millis();
    if (isScreenshotRequested) {
        isScreenshotRequested = false;
        Serial.printf("SCREENSHOT %d %d\n", display.width(), display.height());
        rasterizer.drawFrame(commands, sendScreenshotRow);
        Serial.printf("\nEND\n");
    } else {
        rasterizer.drawFrame(commands);
    }
    drawMillisTotal += millis() - startedAtMillis;
    drawnFrameCount++;
}

// USB serial commands, one per line: "S" asks for a screenshot; "R" starts a replay (the phone's writes are ignored
// until restart); "C <hex>", "P <hex>" and "T <hex>" are a map chunk, a live packet and a clock, queued exactly as if
// the phone had written them over BLE (tools/replay_drive.py plays a recorded drive). "N <app>|<title>|<message>"
// shows a made-up phone notification; "G <t|d|u|s> <x0> <y0> <x1> <y1>" is a tap, swipe down, swipe up or swipe sideways.
// "K r|a|m <uid> <caller>" fakes a ringing, answered or missed call (upper case: a WhatsApp one), "K e <uid>" ends it.
// "M <entity> <attribute> <value>" fakes an AMS attribute update; "U <hex>" and "F <hex>" are a board-control message
// and a firmware chunk, queued as if the phone had written them (tools/update_firmware_serial.py). "W" resets the display
// panel by software, as a power dip does (it turns white), to check that it comes back on its own.
void receiveSerialCommands() {
    static String commandLine;
    while (Serial.available() > 0) {
        char received = static_cast<char>(Serial.read());
        if (received != '\n') {
            if (commandLine.length() < 2 * IncomingWrite::MAX_BYTES + 4) commandLine += received;
            continue;
        }
        commandLine.trim();
        if (commandLine == "W") {
            display.waitDMA();
            display.startWrite();
            display.writeCommand(0x01);
            display.endWrite();
        } else if (commandLine == "S") {
            isScreenshotRequested = true;
        } else if (commandLine == "R") {
            bleLink.isPhoneInputPaused = true;
        } else if (commandLine.startsWith("G ") && commandLine.length() > 3) {
            board::TouchGesture gesture;
            char kind = commandLine[2];
            gesture.kind = kind == 'd'   ? board::TouchGesture::Kind::SWIPE_DOWN
                           : kind == 'u' ? board::TouchGesture::Kind::SWIPE_UP
                           : kind == 's' ? board::TouchGesture::Kind::SWIPE_SIDEWAYS
                                         : board::TouchGesture::Kind::TAP;
            int startX = 0, startY = 0, endX = 0, endY = 0;
            sscanf(commandLine.c_str() + 3, "%d %d %d %d", &startX, &startY, &endX, &endY);
            gesture.startX = startX;
            gesture.startY = startY;
            gesture.endX = endX;
            gesture.endY = endY;
            touchInput.enqueueGesture(gesture);
        } else if (commandLine.startsWith("K ")) {
            // "K r <uid> <caller>" rings, "K a <uid> <caller>" answered (active), "K m <uid> <caller>" a missed call,
            // "K e <uid>" ends one (removal).
            char kind = commandLine.length() > 2 ? commandLine[2] : ' ';
            bool isWhatsApp = isupper(static_cast<unsigned char>(kind));
            kind = static_cast<char>(tolower(static_cast<unsigned char>(kind)));
            int callerStart = commandLine.indexOf(' ', 4);
            NotificationEvent event;
            event.uid = static_cast<uint32_t>(commandLine.substring(4, callerStart < 0 ? commandLine.length() : callerStart).toInt());
            event.isRemoval = kind == 'e';
            event.category = kind == 'm'   ? NotificationEvent::CATEGORY_MISSED_CALL
                             : kind == 'a' ? NotificationEvent::CATEGORY_ACTIVE_CALL
                                           : NotificationEvent::CATEGORY_INCOMING_CALL;
            event.isCall = kind == 'r';
            std::strcpy(event.bundleIdentifier, isWhatsApp ? "net.whatsapp.WhatsApp" : "com.apple.mobilephone");
            if (callerStart > 0) commandLine.substring(callerStart + 1).toCharArray(event.title, sizeof(event.title));
            std::strcpy(event.message, kind == 'm' ? "Missed Call" : "Incoming Call");
            event.hasPositiveAction = kind == 'r';
            event.hasNegativeAction = true;
            std::strcpy(event.positiveLabel, kind == 'r' ? "Answer" : "");
            std::strcpy(event.negativeLabel, kind == 'r' ? "Decline" : kind == 'a' ? "End" : "Clear");
            if (event.uid != 0) bleLink.phoneNotifications.enqueueEvent(event);
        } else if (commandLine.startsWith("M ")) {
            MediaEvent event;
            int entity = 0, attribute = 0, valueStart = 0;
            if (sscanf(commandLine.c_str() + 2, "%d %d %n", &entity, &attribute, &valueStart) >= 2) {
                event.entity = static_cast<uint8_t>(entity);
                event.attribute = static_cast<uint8_t>(attribute);
                String value = commandLine.substring(2 + valueStart);
                event.length = static_cast<uint8_t>(std::min<size_t>(value.length(), MediaEvent::MAX_VALUE_BYTES));
                std::memcpy(event.value, value.c_str(), event.length);
                bleLink.phoneMedia.enqueueEvent(event);
            }
        } else if (commandLine.startsWith("N ")) {
            NotificationEvent event;
            event.uid = millis();
            int titleStart = commandLine.indexOf('|') + 1;
            int messageStart = commandLine.indexOf('|', titleStart) + 1;
            if (titleStart > 0 && messageStart > 0) {
                commandLine.substring(2, titleStart - 1).toCharArray(event.bundleIdentifier, sizeof(event.bundleIdentifier));
                commandLine.substring(titleStart, messageStart - 1).toCharArray(event.title, sizeof(event.title));
                commandLine.substring(messageStart).toCharArray(event.message, sizeof(event.message));
                bleLink.phoneNotifications.enqueueEvent(event);
            }
        } else if (commandLine.length() > 2 && strchr("CPTUF", commandLine[0]) != nullptr && commandLine[1] == ' ') {
            static uint8_t decoded[IncomingWrite::MAX_BYTES];
            size_t decodedLength = 0;
            // An optional " <sum>" after the hex: the bytes' sum mod 65536 (firmware chunks; a damaged line is dropped,
            // and the updater asks for it again).
            int checksumStart = commandLine.indexOf(' ', 2);
            size_t hexEnd = checksumStart < 0 ? commandLine.length() : static_cast<size_t>(checksumStart);
            for (size_t index = 2; index + 1 < hexEnd && decodedLength < sizeof(decoded); index += 2) {
                char pair[3] = {commandLine[index], commandLine[index + 1], 0};
                decoded[decodedLength++] = static_cast<uint8_t>(strtoul(pair, nullptr, 16));
            }
            uint32_t byteSum = 0;
            for (size_t index = 0; index < decodedLength; index++) byteSum += decoded[index];
            if (checksumStart > 0 && strtoul(commandLine.c_str() + checksumStart + 1, nullptr, 16) != (byteSum & 0xFFFF)) {
                commandLine = "";
                continue;
            }
            if (commandLine[0] == 'C') {
                bleLink.enqueueMapChunk(decoded, decodedLength);
            } else if (commandLine[0] == 'U') {
                bleLink.enqueueControlMessage(decoded, decodedLength);
            } else if (commandLine[0] == 'F') {
                bleLink.enqueueFirmwareChunk(decoded, decodedLength);
            } else if (commandLine[0] == 'T') {
                bleLink.storeClock(decoded, decodedLength);
            } else {
                bleLink.enqueueLivePacket(decoded, decodedLength);
            }
        }
        commandLine = "";
    }
}

}  // namespace

void setup() {
    // Room for replayed chunk lines that arrive while the loop is busy drawing (~40 ms is ~3.6 KB at this speed).
    Serial.setRxBufferSize(16 * 1024);
    Serial.begin(921600);
    savedSettings.begin("navboard", false);
    rollBackUnconfirmedFirmware();
    display.init();
    display.setRotation(0);
    loadBacklightSchedule();
    display.setBrightness(static_cast<uint8_t>(backlightSchedule.dayPercent * 255 / 100));
    display.fillScreen(TFT_BLACK);

    if (!sectionStorage.mapPartition()) {
        showStartupError("Flash storage failed");
        return;
    }
    core = new board::ESP32Core(sectionStorage, sectionStorage.calculateBudgetBytes(), MAX_SECTION_BYTES, MAX_PARTIAL_SECTIONS);
    if (!bleLink.start(DEVICE_NAME)) {
        showStartupError("Bluetooth failed to start");
        return;
    }
    bleLink.phoneNotifications.uses24HourClock = savedSettings.getBool("clock24", true);
    if (!touchInput.start(display.width(), display.height())) {
        showStartupError("Touch failed to start");
        return;
    }
    if (!rasterizer.allocateBand()) {
        showStartupError("Not enough RAM to draw");
        return;
    }
    board::ESP32Renderer::isMemoryLow = isHeapNearlyExhausted;
    board::ESP32Renderer::markBuildStage = markBuildStage;
    heap_caps_register_failed_alloc_callback(recordFailedAllocation);
    handoffMutex = xSemaphoreCreateMutex();
    if (handoffMutex == nullptr ||
        xTaskCreatePinnedToCore(frameBuilderTask, "frameBuilder", FRAME_BUILDER_STACK_BYTES, nullptr, 1, nullptr,
                                FRAME_BUILDER_CORE) != pdPASS) {
        showStartupError("Frame builder failed to start");
        return;
    }
    // The app compares this with the image it carries to offer an update (reading the whole image takes a moment,
    // so once, here).
    String firmwareMd5 = ESP.getSketchMD5();
    std::vector<uint8_t> boardInfo{board::BoardControl::BOARD_INFO};
    boardInfo.insert(boardInfo.end(), firmwareMd5.c_str(), firmwareMd5.c_str() + firmwareMd5.length());
    boardInfo.insert(boardInfo.end(), BUILD_TAG, BUILD_TAG + std::strlen(BUILD_TAG));
    bleLink.publishBoardInfo(boardInfo);
    const esp_partition_t *runningPartition = esp_ota_get_running_partition();
    esp_ota_img_states_t imageState = ESP_OTA_IMG_UNDEFINED;
    esp_ota_get_state_partition(runningPartition, &imageState);
    Serial.printf("firmware %s: running from %s (state %d), md5 %s, %u bytes, last reset: %s\n", BUILD_TAG,
                  runningPartition->label, static_cast<int>(imageState), firmwareMd5.c_str(),
                  static_cast<unsigned>(ESP.getSketchSize()), describeResetReason());
    isReady = true;
    Serial.printf("NavFirmware ready: store budget %d KB, heap %lu, max block %lu\n",
                  sectionStorage.calculateBudgetBytes() / 1024, static_cast<unsigned long>(ESP.getFreeHeap()),
                  static_cast<unsigned long>(ESP.getMaxAllocHeap()));
}

// See NavDisplay::resendPanelSetup: brings back a panel that went white, within this long, without a power cycle.
constexpr uint32_t PANEL_SETUP_RESEND_MILLIS = 2000;

void resendPanelSetupWhenDue() {
    static uint32_t lastResentAtMillis = 0;
    if (millis() - lastResentAtMillis < PANEL_SETUP_RESEND_MILLIS) return;
    lastResentAtMillis = millis();
    display.waitDMA();
    display.resendPanelSetup();
}

void loop() {
    if (!isReady) {
        delay(1000);
        return;
    }
    receiveSerialCommands();
    updateBacklight();
    resendPanelSetupWhenDue();
    static board::DrawList drawingCommands;
    if (takeReadyFrame(drawingCommands)) {
        drawFrame(drawingCommands);
        // Freed now, not at the next frame: the frame being built needs most RAM at its end (names, assembling),
        // after this draw is done, and a dense list held here (~90 bytes a command, 34 KB at 369) took a frame down to
        // 3.5 KB free.
        drawingCommands = board::DrawList();
    } else {
        delay(1);
    }
}
