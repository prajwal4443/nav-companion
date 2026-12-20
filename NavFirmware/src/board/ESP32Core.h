#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "MapSection.h"
#include "MapStore.h"
#include "NavFrame.h"
#include "CallLog.h"
#include "MediaPlayer.h"
#include "NotificationCenter.h"
#include "RecentPlaces.h"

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
    // The iPhone's own Current Time Service, read by the board as soon as the link is paired (no app needed).
    // `currentTime`: the Current Time characteristic (year u16, month, day, hours, minutes, seconds, weekday,
    // fractions, adjust reason), the phone's local wall-clock time. `utcOffsetSeconds` comes from Local Time
    // Information when the phone offers it (decodeUtcOffset); without it the local time is kept with offset 0, which
    // shows the same on the board. CTS says nothing of 12/24-hour, so the caller passes the last known preference.
    static std::optional<PhoneClock> decodeCurrentTime(const uint8_t *currentTime, size_t length,
                                                       std::optional<int32_t> utcOffsetSeconds, bool uses24HourClock);
    // Local Time Information: time zone i8 (15-minute steps, -128 unknown), DST offset u8 (15-minute steps, 255 unknown).
    static std::optional<int32_t> decodeUtcOffset(const uint8_t *bytes, size_t length);
};

// Messages on the board-control characteristic; the first byte says which. Phone -> board: PHONE_STATUS, BRIGHTNESS,
// RECENT_PLACE, ROUTE_FAILED, FIRMWARE_BEGIN and FIRMWARE_ABORT (the image itself goes on the firmware-data
// characteristic, and the board finishes on its own at the last byte). Board -> phone (read, notify): BOARD_INFO,
// FIRMWARE_STATUS, RECENT_PLACE_CHOSEN and BOARD_LOG.
namespace BoardControl {
constexpr uint8_t PHONE_STATUS = 0x01;
// The backlight (board::BacklightSchedule): day percent u8, night percent u8 (0 = no night dimming), sunrise and
// sunset as local minutes of the day, u16 little-endian each.
constexpr uint8_t BRIGHTNESS = 0x02;
// One of the app's recent destinations (board::RecentPlaces::receivePlace): index u8, count u8, title, 0, subtitle.
constexpr uint8_t RECENT_PLACE = 0x03;
// The route to a place the rider tapped could not start: the reason, UTF-8.
constexpr uint8_t ROUTE_FAILED = 0x04;
// size u32, then the image's MD5 as 32 lowercase hex characters.
constexpr uint8_t FIRMWARE_BEGIN = 0x10;
constexpr uint8_t FIRMWARE_ABORT = 0x12;
// The running firmware's MD5 as 32 lowercase hex characters (the app compares it with the image it carries), then
// its build tag, e.g. "0.5 (618b532, 2026-12-20)" (see build.sh).
constexpr uint8_t BOARD_INFO = 0x81;
// state u8, error u8, next offset the board needs u32.
constexpr uint8_t FIRMWARE_STATUS = 0x82;
// The rider tapped a recent place: its index u8 in the list the app sent last.
constexpr uint8_t RECENT_PLACE_CHOSEN = 0x83;
// The board's state, once a second while a phone is connected, for the app's ride log: space-separated key=value
// pairs, UTF-8, cut to the link's MTU. Notify only (longer than MAX_MESSAGE_BYTES, which bounds the phone's writes).
constexpr uint8_t BOARD_LOG = 0x84;
constexpr size_t MAX_MESSAGE_BYTES = 100;
}  // namespace BoardControl

// The phone's battery and network, sent by the app now and then, little-endian after the PHONE_STATUS byte:
// battery percent u8 (255 unknown), flags u8 (bit 0 charging), network u8 (0 unknown, 1 none, 2 Wi-Fi, 3 cellular),
// radio u8 (0 unknown, 2 2G, 3 3G, 4 LTE, 5 5G). iOS gives apps no signal strength, so there are no bars.
struct PhoneStatus {
    enum class Network : uint8_t { UNKNOWN = 0, NONE = 1, WIFI = 2, CELLULAR = 3 };
    static constexpr size_t ENCODED_BYTES = 5;
    int batteryPercent = -1;
    bool isCharging = false;
    Network network = Network::UNKNOWN;
    uint8_t radio = 0;

    static std::optional<PhoneStatus> decodePhoneStatus(const uint8_t *bytes, size_t length);
    // The mobile network's generation: "5G", "LTE", "3G", "2G"; empty when unknown. iOS still reports it with mobile
    // data off.
    std::string formatRadio() const;
};

// An update being written to the board's spare firmware slot, as the screen shows it.
struct FirmwareUpdateView {
    bool isActive = false;
    int percent = 0;
    bool isRestarting = false;
};

// Wall-clock time in the phone's time zone, broken down for the home screen.
struct LocalTime {
    int hour = 0;     // 0...23
    int minute = 0;
    int weekday = 0;  // 0 = Sunday
    int day = 1;      // 1...31
    int month = 0;    // 0 = January
};

// The backlight levels the rider set in the app. With night dimming on, the board switches between the two by itself
// at the sunrise and sunset the app worked out from the phone's location (a few minutes off after weeks without the
// app is fine).
struct BacklightSchedule {
    // Lower levels are raised: the panel flickers near off.
    static constexpr int MIN_PERCENT = 10;
    static constexpr size_t ENCODED_BYTES = 7;
    int dayPercent = 100;
    int nightPercent = 0;  // 0: the day level all the time
    int sunriseMinute = 6 * 60;
    int sunsetMinute = 18 * 60 + 30;

    // From a BRIGHTNESS message; nullopt when its length or values are wrong.
    static std::optional<BacklightSchedule> decodeSchedule(const uint8_t *bytes, size_t length);
    // The level for `localTime`; the day level while the board has no time yet.
    int calculatePercent(const std::optional<LocalTime> &localTime) const;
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
    // Without a live packet for this long, navigation is over (or the phone gone) and the home screen comes back.
    static constexpr double NAVIGATION_TIMEOUT_SECONDS = 10.0;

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
    MediaPlayer mediaPlayer;
    RecentPlaces recentPlaces;
    // Set by the firmware from the app's PHONE_STATUS messages; empty when not connected.
    std::optional<PhoneStatus> phoneStatus;
    // Set by the firmware while an update is written: the screen then shows only its progress.
    FirmwareUpdateView firmwareUpdate;

    // Returns false (and changes nothing) when the packet does not decode.
    bool receiveLivePacket(const uint8_t *packet, size_t length, double nowSeconds);
    // True while live packets keep coming (a route is shown).
    bool isNavigating(double nowSeconds) const {
        return latestFrame && nowSeconds - latestFrameAtSeconds <= NAVIGATION_TIMEOUT_SECONDS;
    }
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
