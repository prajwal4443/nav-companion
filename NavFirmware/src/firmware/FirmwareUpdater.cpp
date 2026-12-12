#include "FirmwareUpdater.h"

#include <Update.h>

#include <cstring>

#include "../board/ESP32Core.h"

namespace {

// FIRMWARE_BEGIN: kind u8, image size u32, MD5 as 32 hex characters.
constexpr size_t BEGIN_MESSAGE_BYTES = 1 + 4 + 32;
constexpr size_t CHUNK_HEADER_BYTES = 4;
// While chunks keep arriving past a gap, the phone is reminded where to resume at most this often.
constexpr uint32_t GAP_REPORT_MILLIS = 300;

uint32_t readUint32(const uint8_t *bytes) {
    return bytes[0] | bytes[1] << 8 | bytes[2] << 16 | static_cast<uint32_t>(bytes[3]) << 24;
}

}  // namespace

bool FirmwareUpdater::beginUpdate(const uint8_t *message, size_t length, bool isNavigating) {
    if (currentState == State::RECEIVING) Update.abort();  // the phone started over
    currentState = State::IDLE;
    lastError = Error::NONE;
    writtenBytes = 0;
    acknowledgedBytes = 0;
    if (length < BEGIN_MESSAGE_BYTES) return failUpdate(Error::BEGIN_FAILED);
    if (isNavigating) return failUpdate(Error::NAVIGATING);
    imageBytes = readUint32(message + 1);
    char md5Hex[33];
    std::memcpy(md5Hex, message + 5, 32);
    md5Hex[32] = '\0';
    if (imageBytes == 0) return failUpdate(Error::BEGIN_FAILED);
    if (!Update.begin(imageBytes, U_FLASH)) {
        return failUpdate(Update.getError() == UPDATE_ERROR_SIZE ? Error::TOO_LARGE : Error::BEGIN_FAILED);
    }
    if (!Update.setMD5(md5Hex)) {
        Update.abort();
        return failUpdate(Error::BEGIN_FAILED);
    }
    currentState = State::RECEIVING;
    return true;
}

bool FirmwareUpdater::writeChunk(const uint8_t *chunk, size_t length, uint32_t nowMillis) {
    if (currentState != State::RECEIVING || length <= CHUNK_HEADER_BYTES) return false;
    uint32_t offset = readUint32(chunk);
    if (offset < writtenBytes) return false;  // sent again after a gap report; already written
    if (offset > writtenBytes) {
        // A chunk before this one was lost: tell the phone where to resume (not for every later chunk).
        if (nowMillis - lastGapReportMillis < GAP_REPORT_MILLIS) return false;
        lastGapReportMillis = nowMillis;
        return true;
    }
    size_t dataBytes = length - CHUNK_HEADER_BYTES;
    if (writtenBytes + dataBytes > imageBytes) return failUpdate(Error::WRITE_FAILED);
    if (Update.write(const_cast<uint8_t *>(chunk + CHUNK_HEADER_BYTES), dataBytes) != dataBytes) {
        Update.abort();
        return failUpdate(Error::WRITE_FAILED);
    }
    writtenBytes += dataBytes;
    if (writtenBytes == imageBytes) {
        // Checks the MD5 and the image, then makes the slot the one to boot.
        if (!Update.end()) return failUpdate(Error::VERIFY_FAILED);
        currentState = State::FINISHED;
        return true;
    }
    if (writtenBytes - acknowledgedBytes < ACKNOWLEDGE_EVERY_BYTES) return false;
    acknowledgedBytes = writtenBytes;
    return true;
}

bool FirmwareUpdater::abortUpdate(Error reason) {
    if (currentState != State::RECEIVING) return false;
    Update.abort();
    return failUpdate(reason);
}

bool FirmwareUpdater::failUpdate(Error reason) {
    currentState = State::FAILED;
    lastError = reason;
    return true;
}

std::vector<uint8_t> FirmwareUpdater::encodeStatus() const {
    return {board::BoardControl::FIRMWARE_STATUS,
            static_cast<uint8_t>(currentState),
            static_cast<uint8_t>(lastError),
            static_cast<uint8_t>(writtenBytes),
            static_cast<uint8_t>(writtenBytes >> 8),
            static_cast<uint8_t>(writtenBytes >> 16),
            static_cast<uint8_t>(writtenBytes >> 24)};
}

int FirmwareUpdater::calculatePercent() const {
    return imageBytes == 0 ? 0 : static_cast<int>(static_cast<uint64_t>(writtenBytes) * 100 / imageBytes);
}
