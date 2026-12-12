// Writes a new firmware image, sent by the app over BLE, into the spare app slot (the default partition table has two),
// then restarts into it. Chunks carry their offset: the board writes only the next one it needs and tells the phone
// where it is, so a chunk lost on the radio is sent again instead of corrupting the image. The image is checked
// against its MD5 before the slot is made bootable; the new firmware confirms itself only once a phone has connected
// (NavFirmware.ino), so one that cannot start or cannot reach the phone is rolled back by the bootloader on the next
// restart.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

class FirmwareUpdater {
public:
    enum class State : uint8_t { IDLE = 0, RECEIVING = 1, FINISHED = 2, FAILED = 3 };
    enum class Error : uint8_t {
        NONE = 0,
        NAVIGATING = 1,     // refused: the board is showing a route
        TOO_LARGE = 2,      // the image does not fit the slot
        BEGIN_FAILED = 3,   // the slot could not be prepared (or the MD5 was malformed)
        WRITE_FAILED = 4,
        VERIFY_FAILED = 5,  // MD5 mismatch or not a valid image
        ABORTED = 6,        // the phone cancelled or disconnected
    };
    // The phone may run this far past the last offset it was told (BLE writes without response are not acknowledged).
    static constexpr uint32_t ACKNOWLEDGE_EVERY_BYTES = 2048;

    // Phone -> board messages (board::BoardControl). Each returns true when the phone should be told the new status.
    bool beginUpdate(const uint8_t *message, size_t length, bool isNavigating);
    // `chunk`: offset u32 little-endian, then image bytes.
    bool writeChunk(const uint8_t *chunk, size_t length, uint32_t nowMillis);
    bool abortUpdate(Error reason);

    // FIRMWARE_STATUS for the phone: state, error, the next offset the board needs.
    std::vector<uint8_t> encodeStatus() const;
    int calculatePercent() const;
    State state() const { return currentState; }
    Error error() const { return lastError; }
    uint32_t nextOffset() const { return writtenBytes; }

private:
    bool failUpdate(Error reason);

    State currentState = State::IDLE;
    Error lastError = Error::NONE;
    uint32_t imageBytes = 0;
    uint32_t writtenBytes = 0;
    uint32_t acknowledgedBytes = 0;
    uint32_t lastGapReportMillis = 0;
};
