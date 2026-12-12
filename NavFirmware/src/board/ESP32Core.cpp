#include "ESP32Core.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace board {

namespace {

uint32_t parseUInt32(const uint8_t *bytes) {
    uint32_t assembled = 0;
    for (int byteIndex = 0; byteIndex < 4; byteIndex++) assembled |= static_cast<uint32_t>(bytes[byteIndex]) << (8 * byteIndex);
    return assembled;
}

GeoPoint convertToGeo(const LocalPoint &point, const GeoPoint &origin) {
    double metersPerDegree = GeoMath::MATH_PI * GeoMath::EARTH_RADIUS_METERS / 180;
    double longitudeScale = std::max(std::cos(origin.latitude * GeoMath::MATH_PI / 180), 0.01);
    return {origin.latitude + point.y / metersPerDegree, origin.longitude + point.x / (metersPerDegree * longitudeScale)};
}

}  // namespace

SectionAssembler::SectionAssembler(size_t maxSectionBytes, size_t maxPartialSections)
    : maxSectionBytes(maxSectionBytes), maxPartialSections(maxPartialSections) {}

std::shared_ptr<EncodedSection> SectionAssembler::receiveChunk(const uint8_t *chunk, size_t length) {
    if (length <= MapChunkFormat::HEADER_BYTES || length > MapChunkFormat::MAX_CHUNK_BYTES) return nullptr;
    uint32_t chunkRouteID = parseUInt32(chunk);
    int sectionIndex = chunk[4] | (chunk[5] << 8);
    uint32_t offset = parseUInt32(chunk + 6);
    uint32_t totalLength = parseUInt32(chunk + 10);
    const uint8_t *payload = chunk + MapChunkFormat::HEADER_BYTES;
    uint32_t payloadSize = static_cast<uint32_t>(length - MapChunkFormat::HEADER_BYTES);
    if (totalLength == 0 || totalLength > maxSectionBytes || static_cast<uint64_t>(offset) + payloadSize > totalLength) {
        return nullptr;
    }

    if (!routeID || *routeID != chunkRouteID) {
        routeID = chunkRouteID;
        partialSections.clear();
    }
    auto existing = partialSections.find(sectionIndex);
    if (existing != partialSections.end()) {
        if (existing->second.buffer.size() != totalLength) return nullptr;
    } else {
        if (partialSections.size() >= maxPartialSections) evictLeastRecentlyUpdatedPartial();
        PartialSection created;
        created.buffer.assign(totalLength, 0);
        partialSections.emplace(sectionIndex, std::move(created));
    }
    PartialSection &partial = partialSections.at(sectionIndex);
    if (partial.chunkSizesByOffset.count(offset) != 0) return nullptr;
    partial.chunkSizesByOffset[offset] = payloadSize;
    // Overlapping chunks are copied as they come; the contiguity check below rejects such a section.
    std::memcpy(partial.buffer.data() + offset, payload, payloadSize);
    partial.receivedBytes += payloadSize;
    updateCounter++;
    partial.lastUpdate = updateCounter;
    if (partial.receivedBytes < partial.buffer.size()) return nullptr;

    PartialSection finished = std::move(partial);
    partialSections.erase(sectionIndex);
    if (!isContiguous(finished)) return nullptr;
    return MapSectionCodec::validateSection(std::move(finished.buffer));
}

void SectionAssembler::evictLeastRecentlyUpdatedPartial() {
    auto stale = std::min_element(partialSections.begin(), partialSections.end(),
                                  [](const auto &left, const auto &right) { return left.second.lastUpdate < right.second.lastUpdate; });
    if (stale != partialSections.end()) partialSections.erase(stale);
}

// The chunks in offset order must tile the section exactly: no overlap, no gap.
bool SectionAssembler::isContiguous(const PartialSection &partial) {
    uint64_t joinedSize = 0;
    for (const auto &chunkEntry : partial.chunkSizesByOffset) {
        if (chunkEntry.first != joinedSize) return false;
        joinedSize += chunkEntry.second;
    }
    return joinedSize == partial.buffer.size();
}

std::vector<uint8_t> ESP32Status::encodeStatus() const {
    int highestSection = completeSections.empty() ? -1 : *completeSections.rbegin();
    size_t bitmapByteCount = std::min<size_t>(255, (highestSection + 1 + 7) / 8);
    std::vector<uint8_t> encoded(10 + bitmapByteCount, 0);
    for (int byteIndex = 0; byteIndex < 4; byteIndex++) {
        encoded[byteIndex] = static_cast<uint8_t>(routeID >> (8 * byteIndex));
        encoded[4 + byteIndex] = static_cast<uint8_t>(freeBytes >> (8 * byteIndex));
    }
    encoded[8] = static_cast<uint8_t>(framesPerSecond);
    encoded[9] = static_cast<uint8_t>(bitmapByteCount);
    for (int section : completeSections) {
        if (static_cast<size_t>(section / 8) < bitmapByteCount) encoded[10 + section / 8] |= static_cast<uint8_t>(1 << (section % 8));
    }
    return encoded;
}

std::optional<PhoneStatus> PhoneStatus::decodePhoneStatus(const uint8_t *bytes, size_t length) {
    if (length < ENCODED_BYTES || bytes[0] != BoardControl::PHONE_STATUS || bytes[3] > 3) return std::nullopt;
    PhoneStatus status;
    status.batteryPercent = bytes[1] <= 100 ? bytes[1] : -1;
    status.isCharging = (bytes[2] & 1) != 0;
    status.network = static_cast<Network>(bytes[3]);
    status.radio = bytes[4];
    return status;
}

std::optional<BacklightSchedule> BacklightSchedule::decodeSchedule(const uint8_t *bytes, size_t length) {
    if (length != ENCODED_BYTES || bytes[0] != BoardControl::BRIGHTNESS) return std::nullopt;
    BacklightSchedule schedule;
    schedule.dayPercent = std::max(MIN_PERCENT, std::min<int>(bytes[1], 100));
    schedule.nightPercent = bytes[2] == 0 ? 0 : std::max(MIN_PERCENT, std::min<int>(bytes[2], 100));
    schedule.sunriseMinute = bytes[3] | bytes[4] << 8;
    schedule.sunsetMinute = bytes[5] | bytes[6] << 8;
    if (schedule.sunriseMinute >= 1440 || schedule.sunsetMinute >= 1440) return std::nullopt;
    return schedule;
}

int BacklightSchedule::calculatePercent(const std::optional<LocalTime> &localTime) const {
    if (nightPercent == 0 || !localTime) return dayPercent;
    int minuteOfDay = localTime->hour * 60 + localTime->minute;
    bool isDay = minuteOfDay >= sunriseMinute && minuteOfDay < sunsetMinute;
    return isDay ? dayPercent : nightPercent;
}

std::string PhoneStatus::formatRadio() const {
    static const char *const RADIO_NAMES[] = {"", "", "2G", "3G", "LTE", "5G"};
    return radio < 6 ? RADIO_NAMES[radio] : "";
}

std::optional<PhoneClock> PhoneClock::decodeCurrentTime(const uint8_t *currentTime, size_t length,
                                                      std::optional<int32_t> utcOffsetSeconds, bool uses24HourClock) {
    if (length < 7) return std::nullopt;
    int64_t year = currentTime[0] | currentTime[1] << 8;
    int month = currentTime[2];
    int day = currentTime[3];
    int hours = currentTime[4];
    int minutes = currentTime[5];
    int seconds = currentTime[6];
    if (year < 2020 || month < 1 || month > 12 || day < 1 || day > 31 || hours > 23 || minutes > 59 || seconds > 59) {
        return std::nullopt;
    }
    // Days since 1970 from the civil date (Howard Hinnant's days_from_civil).
    int64_t shiftedYear = month <= 2 ? year - 1 : year;
    int64_t era = shiftedYear / 400;
    int64_t yearOfEra = shiftedYear - era * 400;
    int64_t dayOfYear = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    int64_t dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    int64_t days = era * 146097 + dayOfEra - 719468;
    int64_t localSeconds = days * 86400 + hours * 3600 + minutes * 60 + seconds;
    PhoneClock clock;
    clock.utcOffsetSeconds = utcOffsetSeconds.value_or(0);
    clock.unixSeconds = localSeconds - clock.utcOffsetSeconds;
    clock.uses24HourClock = uses24HourClock;
    return clock;
}

std::optional<int32_t> PhoneClock::decodeUtcOffset(const uint8_t *bytes, size_t length) {
    if (length < 2) return std::nullopt;
    int timeZoneSteps = static_cast<int8_t>(bytes[0]);
    if (timeZoneSteps == -128 || timeZoneSteps < -48 || timeZoneSteps > 56) return std::nullopt;
    int daylightSteps = bytes[1] == 255 ? 0 : bytes[1];
    return static_cast<int32_t>((timeZoneSteps + daylightSteps) * 15 * 60);
}

std::optional<PhoneClock> PhoneClock::decodeClock(const uint8_t *bytes, size_t length) {
    if (length != ENCODED_BYTES) return std::nullopt;
    PhoneClock clock;
    uint64_t unixBits = 0;
    for (int index = 7; index >= 0; index--) unixBits = (unixBits << 8) | bytes[index];
    uint32_t offsetBits = 0;
    for (int index = 11; index >= 8; index--) offsetBits = (offsetBits << 8) | bytes[index];
    clock.unixSeconds = static_cast<int64_t>(unixBits);
    clock.utcOffsetSeconds = static_cast<int32_t>(offsetBits);
    clock.uses24HourClock = bytes[12] != 0;
    // Before 2020 or beyond ±14 h is a broken write, not a real clock.
    if (clock.unixSeconds < 1577836800LL || clock.utcOffsetSeconds < -14 * 3600 || clock.utcOffsetSeconds > 14 * 3600) {
        return std::nullopt;
    }
    return clock;
}

void ESP32Core::receiveClock(const PhoneClock &clock, double nowSeconds) {
    phoneClock = clock;
    phoneClockSetAtSeconds = nowSeconds;
}

std::optional<LocalTime> ESP32Core::calculateLocalTime(double nowSeconds) const {
    if (!phoneClock) return std::nullopt;
    int64_t localSeconds = phoneClock->unixSeconds + phoneClock->utcOffsetSeconds +
                           static_cast<int64_t>(std::floor(nowSeconds - phoneClockSetAtSeconds));
    int64_t days = localSeconds >= 0 ? localSeconds / 86400 : (localSeconds - 86399) / 86400;
    int64_t secondOfDay = localSeconds - days * 86400;
    LocalTime time;
    time.hour = static_cast<int>(secondOfDay / 3600);
    time.minute = static_cast<int>(secondOfDay % 3600 / 60);
    time.weekday = static_cast<int>(((days % 7) + 11) % 7);  // 1970-01-01 was a Thursday
    // Civil date from days since 1970 (Howard Hinnant's days_from_civil, inverted).
    int64_t shifted = days + 719468;
    int64_t era = (shifted >= 0 ? shifted : shifted - 146096) / 146097;
    int64_t dayOfEra = shifted - era * 146097;
    int64_t yearOfEra = (dayOfEra - dayOfEra / 1460 + dayOfEra / 36524 - dayOfEra / 146096) / 365;
    int64_t dayOfYear = dayOfEra - (365 * yearOfEra + yearOfEra / 4 - yearOfEra / 100);
    int64_t monthIndex = (5 * dayOfYear + 2) / 153;  // 0 = March
    time.day = static_cast<int>(dayOfYear - (153 * monthIndex + 2) / 5 + 1);
    time.month = static_cast<int>(monthIndex < 10 ? monthIndex + 2 : monthIndex - 10);
    return time;
}

bool ESP32Core::uses24HourClock() const { return !phoneClock || phoneClock->uses24HourClock; }

ESP32Core::ESP32Core(SectionStorage &storage, int storeBudget, size_t maxSectionBytes, size_t maxPartialSections)
    : store(storage, storeBudget), assembler(maxSectionBytes, maxPartialSections) {}

bool ESP32Core::receiveLivePacket(const uint8_t *packet, size_t length, double nowSeconds) {
    NavFrame frame;
    if (!NavPacketCodec::decodePacket(packet, length, frame)) return false;
    latestFrame = frame;
    latestFrameAtSeconds = nowSeconds;
    if (frame.mode != NavMode::MAP || !frame.sectionIndex || *frame.sectionIndex < 0 || *frame.sectionIndex > 0xFFFF ||
        !frame.localX || !frame.localY || !frame.headingDegrees) {
        return true;
    }
    int sectionIndex = *frame.sectionIndex;
    store.updateRiderSection(sectionIndex);
    previousMapPose = latestMapPose;
    latestMapPose = TimedPose{
        {sectionIndex, static_cast<double>(*frame.localX), static_cast<double>(*frame.localY),
         static_cast<double>(*frame.headingDegrees)},
        nowSeconds};
    return true;
}

bool ESP32Core::receiveMapChunk(const uint8_t *chunk, size_t length) {
    std::shared_ptr<EncodedSection> section = assembler.receiveChunk(chunk, length);
    if (!section) return false;
    store.insertSection(section);
    return true;
}

std::optional<ESP32Status> ESP32Core::buildStatus() const {
    if (!store.routeID) return std::nullopt;
    ESP32Status status;
    status.routeID = *store.routeID;
    status.completeSections = store.listCompleteSectionIndices();
    status.freeBytes = static_cast<uint32_t>(std::max(0, store.calculateFreeBytes()));
    status.framesPerSecond = framesPerSecond;
    return status;
}

std::optional<RiderPose> ESP32Core::calculatePose(double nowSeconds) const {
    if (!latestMapPose) return std::nullopt;
    const TimedPose &latest = *latestMapPose;
    if (!previousMapPose) return latest.pose;
    std::optional<RiderPose> previousInLatestFrame = convertPoseToSection(previousMapPose->pose, latest.pose.sectionIndex);
    if (!previousInLatestFrame) return latest.pose;
    double elapsedSeconds = nowSeconds - latest.receivedAtSeconds;
    double fraction = std::min(std::max(elapsedSeconds / INTERPOLATION_SECONDS, 0.0), 1.0);
    double headingDelta = GeoMath::normalizeAngleDelta(latest.pose.headingDegrees - previousInLatestFrame->headingDegrees);
    return RiderPose{
        latest.pose.sectionIndex,
        previousInLatestFrame->x + (latest.pose.x - previousInLatestFrame->x) * fraction,
        previousInLatestFrame->y + (latest.pose.y - previousInLatestFrame->y) * fraction,
        GeoMath::normalizeBearing(previousInLatestFrame->headingDegrees + headingDelta * fraction),
    };
}

// Re-expresses `pose` in the local frame of section `targetIndex` through both section origins; empty when either
// section is not in the store.
std::optional<RiderPose> ESP32Core::convertPoseToSection(const RiderPose &pose, int targetIndex) const {
    if (pose.sectionIndex == targetIndex) return pose;
    const SectionHeader *sourceSection = store.lookupHeader(pose.sectionIndex);
    const SectionHeader *targetSection = store.lookupHeader(targetIndex);
    if (sourceSection == nullptr || targetSection == nullptr) return std::nullopt;
    LocalPoint sourceLocal{std::min(std::max(roundHalfAwayFromZero(pose.x), -32768), 32767),
                           std::min(std::max(roundHalfAwayFromZero(pose.y), -32768), 32767)};
    GeoPoint geoPosition = convertToGeo(sourceLocal, sourceSection->origin);
    MetersOffset offset = GeoMath::calculateLocalOffset(geoPosition, targetSection->origin);
    return RiderPose{targetIndex, offset.east, offset.north, pose.headingDegrees};
}

}  // namespace board
