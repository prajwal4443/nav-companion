#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "MapSection.h"
#include "MapStore.h"
#include "NavFrame.h"
#include "CallLog.h"
#include "NotificationCenter.h"

namespace board {

// Chunk layout, little-endian: routeID u32, sectionIndex u16, offset u32, totalLength u32, then payload bytes.
namespace MapChunkFormat {
constexpr size_t MAX_CHUNK_BYTES = 180;
constexpr size_t HEADER_BYTES = 14;
}  // namespace MapChunkFormat

// Reassembles chunks into sections for the current route. Malformed chunks are ignored, never crashed on.
// Each partial section is one buffer of its total length, so the limits below bound RAM.
class SectionAssembler {
public:
    SectionAssembler(size_t maxSectionBytes, size_t maxPartialSections);

    // A completed, valid section, or null (chunk stored, ignored, or the finished section was malformed).
    std::shared_ptr<EncodedSection> receiveChunk(const uint8_t *chunk, size_t length);

private:
    struct PartialSection {
        std::vector<uint8_t> buffer;
        std::map<uint32_t, uint32_t> chunkSizesByOffset;
        size_t receivedBytes = 0;
        int lastUpdate = 0;
    };

    size_t maxSectionBytes;
    size_t maxPartialSections;
    std::optional<uint32_t> routeID;
    std::map<int, PartialSection> partialSections;
    int updateCounter = 0;

    void evictLeastRecentlyUpdatedPartial();
    static bool isContiguous(const PartialSection &partial);
};

// ESP32 -> phone status notification, little-endian:
// routeID u32, freeBytes u32, framesPerSecond u8, bitmapByteCount u8, bitmap (bit i of the bitmap = section i).
struct ESP32Status {
    uint32_t routeID = 0;
    std::set<int> completeSections;
    uint32_t freeBytes = 0;
    int framesPerSecond = 0;

    std::vector<uint8_t> encodeStatus() const;
};

// The phone's clock, written when it connects (clock characteristic), little-endian:
// unixSeconds i64, utcOffsetSeconds i32, uses24HourClock u8.
struct PhoneClock {
    static constexpr size_t ENCODED_BYTES = 13;
    int64_t unixSeconds = 0;
    int32_t utcOffsetSeconds = 0;
    bool uses24HourClock = true;

    static std::optional<PhoneClock> decodeClock(const uint8_t *bytes, size_t length);
};

// Wall-clock time in the phone's time zone, broken down for the home screen.
struct LocalTime {
    int hour = 0;     // 0...23
    int minute = 0;
    int weekday = 0;  // 0 = Sunday
    int day = 1;      // 1...31
    int month = 0;    // 0 = January
};

// Rider position in the local frame (metres east / north) of one map section, as drawn by the ESP32.
struct RiderPose {
    int sectionIndex = 0;
    double x = 0;
    double y = 0;
    double headingDegrees = 0;
};

// The board's own state: receives live packets and map chunks, keeps sections in its store, reports status,
// and interpolates the rider pose between 1 Hz packets for smooth drawing. Times are seconds on any
// monotonic clock. Not thread-safe: use it from one task.
class ESP32Core {
public:
    // A pose glides from the previous packet's pose to the latest one over this long, from the latest packet's arrival.
    static constexpr double INTERPOLATION_SECONDS = 1.0;

    ESP32Core(SectionStorage &storage, int storeBudget, size_t maxSectionBytes, size_t maxPartialSections);

    std::optional<NavFrame> latestFrame;
    MapSectionStore store;
    // Reported to the phone in the status; the firmware sets the measured rate.
    int framesPerSecond = 10;
    // When the latest live packet arrived (seconds on the core's clock); navigation counts as over once it is old.
    double latestFrameAtSeconds = 0;
    // Set by the firmware; shown on the home screen.
    bool isPhoneConnected = false;
    // Set by the firmware when pairing with the phone failed (declined, or the phone holds keys the board lost).
    bool hasPairingFailed = false;
    NotificationCenter notificationCenter;
    CallLog callLog;

    // Returns false (and changes nothing) when the packet does not decode.
    bool receiveLivePacket(const uint8_t *packet, size_t length, double nowSeconds);
    void receiveClock(const PhoneClock &clock, double nowSeconds);
    // The phone's local time at `nowSeconds`; empty until the phone has sent its clock.
    std::optional<LocalTime> calculateLocalTime(double nowSeconds) const;
    // The phone's 12/24-hour preference (24-hour until it has sent its clock).
    bool uses24HourClock() const;
    // Returns true when the chunk completed a section (the status changed).
    bool receiveMapChunk(const uint8_t *chunk, size_t length);
    // Empty until any section of a route has arrived.
    std::optional<ESP32Status> buildStatus() const;
    // The rider pose at `nowSeconds`, in the local frame of the latest packet's section. Without a second map packet,
    // or when a section origin needed to bridge a section change is unknown, it is the latest pose unchanged.
    std::optional<RiderPose> calculatePose(double nowSeconds) const;

private:
    struct TimedPose {
        RiderPose pose;
        double receivedAtSeconds = 0;
    };

    SectionAssembler assembler;
    std::optional<PhoneClock> phoneClock;
    double phoneClockSetAtSeconds = 0;
    std::optional<TimedPose> previousMapPose;
    std::optional<TimedPose> latestMapPose;

    std::optional<RiderPose> convertPoseToSection(const RiderPose &pose, int targetIndex) const;
};

}  // namespace board
