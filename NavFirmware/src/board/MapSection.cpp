#include "MapSection.h"

#include <algorithm>
#include <cstring>

namespace board {

namespace {

constexpr double DEGREE_SCALE = 1e7;

// Bounds-checked little-endian reader. After the first out-of-range read every read returns 0 and `isTruncated`
// stays true, so loops over garbage counts end instead of running on.
class ByteCursor {
public:
    ByteCursor(const uint8_t *bytes, size_t length) : bytes(bytes), length(length) {}

    bool isTruncated = false;

    size_t readPosition() const { return position; }

    int readByte() {
        if (isTruncated || position >= length) {
            isTruncated = true;
            return 0;
        }
        return bytes[position++];
    }

    bool skipBytes(size_t count) {
        if (isTruncated || count > length - position) {
            isTruncated = true;
            return false;
        }
        position += count;
        return true;
    }

    uint32_t readUInt16() {
        uint32_t low = readByte();
        return low | (static_cast<uint32_t>(readByte()) << 8);
    }

    uint32_t readUInt32() {
        uint32_t assembled = 0;
        for (int byteIndex = 0; byteIndex < 4; byteIndex++) assembled |= static_cast<uint32_t>(readByte()) << (8 * byteIndex);
        return assembled;
    }

    // Unsigned LEB128, at most 10 bytes; the result is the 64-bit pattern.
    uint64_t readVarint() {
        uint64_t assembled = 0;
        for (int shift = 0; shift < 70; shift += 7) {
            int byte = readByte();
            if (isTruncated) return 0;
            if (shift < 64) assembled |= static_cast<uint64_t>(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0) return assembled;
        }
        isTruncated = true;
        return 0;
    }

    int64_t readZigzag() {
        uint64_t encoded = readVarint();
        return static_cast<int64_t>((encoded >> 1) ^ (~(encoded & 1) + 1));
    }

    static int64_t clampValue(int64_t value, int64_t low, int64_t high) { return std::min(std::max(value, low), high); }

    // Delta-decoded points, every step clamped like the Swift decoder so garbage cannot overflow.
    void readPolyline(std::vector<LocalPoint> &points) {
        points.clear();
        int64_t x = 0;
        int64_t y = 0;
        for (uint64_t remaining = readVarint(); remaining != 0 && !isTruncated; remaining--) {
            x = clampValue(x + clampValue(readZigzag(), -65535, 65535), -32768, 32767);
            y = clampValue(y + clampValue(readZigzag(), -65535, 65535), -32768, 32767);
            if (isTruncated) return;
            points.push_back({static_cast<int>(x), static_cast<int>(y)});
        }
    }

    // False for an unknown label kind (skipped). The name bytes are kept as sent (UTF-8).
    bool readLabel(SectionLabel &label) {
        int kindCode = readByte();
        label.anchor.x = static_cast<int>(clampValue(readZigzag(), -32768, 32767));
        label.anchor.y = static_cast<int>(clampValue(readZigzag(), -32768, 32767));
        label.angleDegrees = static_cast<int8_t>(readByte());
        int nameLength = readByte();
        size_t nameStart = position;
        if (!skipBytes(nameLength)) return false;
        label.name.assign(reinterpret_cast<const char *>(bytes + nameStart), nameLength);
        if (kindCode > 2) return false;
        label.kind = static_cast<LabelKind>(kindCode);
        return true;
    }

private:
    const uint8_t *bytes;
    size_t length;
    size_t position = 0;
};

float convertBitsToFloat(uint32_t bits) {
    float value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

}  // namespace

namespace MapSectionCodec {

uint32_t calculateCRC32(const uint8_t *bytes, size_t length) {
    uint32_t checksum = 0xFFFFFFFFu;
    for (size_t index = 0; index < length; index++) {
        checksum ^= bytes[index];
        for (int bit = 0; bit < 8; bit++) checksum = (checksum & 1u) ? (checksum >> 1) ^ 0xEDB88320u : checksum >> 1;
    }
    return ~checksum;
}

bool readHeader(const uint8_t *encoded, size_t length, SectionHeader &header, size_t &payloadLength) {
    ByteCursor cursor(encoded, length);
    if (cursor.readByte() != 0x4D || cursor.readByte() != 0x50) return false;
    if (cursor.readByte() != FORMAT_VERSION) return false;
    header.routeID = cursor.readUInt32();
    header.index = static_cast<int>(cursor.readUInt16());
    header.count = static_cast<int>(cursor.readUInt16());
    int32_t latitudeFixed = static_cast<int32_t>(cursor.readUInt32());
    int32_t longitudeFixed = static_cast<int32_t>(cursor.readUInt32());
    header.origin = {latitudeFixed / DEGREE_SCALE, longitudeFixed / DEGREE_SCALE};
    header.startDistance = convertBitsToFloat(cursor.readUInt32());
    header.endDistance = convertBitsToFloat(cursor.readUInt32());
    payloadLength = cursor.readUInt32();
    cursor.readUInt32();  // CRC, checked by validateSection
    return !cursor.isTruncated && payloadLength <= length - HEADER_BYTES;
}

namespace {

// Adds the next feature (starting at `startPosition`, with `points` as all its points, or its label anchor) to `runs`.
// The run's box holds every point, not just first points: a road piece cut to the route corridor often starts at the
// corridor's far edge while passing right by the rider.
void addFeatureToRuns(FeatureRuns &runs, size_t startPosition, const LocalPoint *points, size_t pointCount) {
    if (runs.blocks.empty() || runs.blocks.back().featureCount == FeatureBlock::MAX_FEATURES) {
        FeatureBlock block;
        block.startPosition = startPosition;
        runs.blocks.push_back(block);
    }
    FeatureBlock &block = runs.blocks.back();
    block.featureCount++;
    for (size_t index = 0; index < pointCount; index++) {
        const LocalPoint &point = points[index];
        if (!block.hasBox) {
            block.minimum = point;
            block.maximum = point;
            block.hasBox = true;
            continue;
        }
        block.minimum = {std::min(block.minimum.x, point.x), std::min(block.minimum.y, point.y)};
        block.maximum = {std::max(block.maximum.x, point.x), std::max(block.maximum.y, point.y)};
    }
}

// Decodes every polyline and label of a payload once, filling `index`; false when the payload is malformed.
bool walkPayload(const uint8_t *payload, size_t payloadLength, SectionIndex &index) {
    ByteCursor cursor(payload, payloadLength);
    std::vector<LocalPoint> points;
    for (uint64_t remaining = cursor.readVarint(); remaining != 0 && !cursor.isTruncated; remaining--) {
        size_t startPosition = cursor.readPosition();
        cursor.readPolyline(points);
        addFeatureToRuns(index.buildings, startPosition, points.data(), points.size());
    }
    index.buildings.endPosition = cursor.readPosition();
    for (uint64_t remaining = cursor.readVarint(); remaining != 0 && !cursor.isTruncated; remaining--) {
        size_t startPosition = cursor.readPosition();
        cursor.readByte();
        cursor.readPolyline(points);
        addFeatureToRuns(index.roads, startPosition, points.data(), points.size());
    }
    index.roads.endPosition = cursor.readPosition();
    SectionLabel label;
    for (uint64_t remaining = cursor.readVarint(); remaining != 0 && !cursor.isTruncated; remaining--) {
        size_t startPosition = cursor.readPosition();
        cursor.readLabel(label);
        addFeatureToRuns(index.labels, startPosition, &label.anchor, 1);
    }
    index.labels.endPosition = cursor.readPosition();
    cursor.readPolyline(points);
    index.isBuilt = !cursor.isTruncated;
    return index.isBuilt;
}

}  // namespace

std::shared_ptr<EncodedSection> validateSection(std::vector<uint8_t> encoded) {
    SectionHeader header;
    size_t payloadLength = 0;
    if (encoded.size() < HEADER_BYTES || !readHeader(encoded.data(), encoded.size(), header, payloadLength)) return nullptr;
    uint32_t payloadChecksum = 0;
    for (int byteIndex = 0; byteIndex < 4; byteIndex++) {
        payloadChecksum |= static_cast<uint32_t>(encoded[HEADER_BYTES - 4 + byteIndex]) << (8 * byteIndex);
    }
    const uint8_t *payload = encoded.data() + HEADER_BYTES;
    if (calculateCRC32(payload, payloadLength) != payloadChecksum) return nullptr;

    SectionIndex index;
    if (!walkPayload(payload, payloadLength, index)) return nullptr;

    auto section = std::make_shared<EncodedSection>();
    section->header = header;
    section->payloadOffset = HEADER_BYTES;
    section->payloadLength = payloadLength;
    section->encoded = SectionBytes::takeOwnership(std::move(encoded));
    section->index = std::move(index);
    return section;
}

SectionIndex buildSectionIndex(const EncodedSection &section) {
    SectionIndex index;
    walkPayload(section.encoded.data + section.payloadOffset, section.payloadLength, index);
    return index;
}

}  // namespace MapSectionCodec

SectionBytes SectionBytes::takeOwnership(std::vector<uint8_t> bytes) {
    auto owned = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
    return {owned, owned->data(), owned->size()};
}

// SectionReader reuses ByteCursor's rules through a private cursor kept in the same position.
SectionReader::SectionReader(const EncodedSection &section)
    : bytes(section.encoded.data + section.payloadOffset), length(section.payloadLength) {}

int SectionReader::readByte() {
    ByteCursor cursor(bytes, length);
    cursor.skipBytes(position);
    int byte = cursor.readByte();
    position = cursor.readPosition();
    return byte;
}

uint64_t SectionReader::readVarint() {
    ByteCursor cursor(bytes, length);
    cursor.skipBytes(position);
    uint64_t value = cursor.readVarint();
    position = cursor.isTruncated ? length : cursor.readPosition();
    return value;
}

int64_t SectionReader::readZigzag() {
    ByteCursor cursor(bytes, length);
    cursor.skipBytes(position);
    int64_t value = cursor.readZigzag();
    position = cursor.isTruncated ? length : cursor.readPosition();
    return value;
}

void SectionReader::readPolyline(std::vector<LocalPoint> &points) {
    ByteCursor cursor(bytes, length);
    cursor.skipBytes(position);
    cursor.readPolyline(points);
    position = cursor.isTruncated ? length : cursor.readPosition();
}

uint64_t SectionReader::readCount() { return readVarint(); }

void SectionReader::readBuilding(std::vector<LocalPoint> &points) { readPolyline(points); }

void SectionReader::readRoad(int &roadClass, std::vector<LocalPoint> &points) {
    roadClass = readByte();
    readPolyline(points);
}

bool SectionReader::readLabel(SectionLabel &label) {
    ByteCursor cursor(bytes, length);
    cursor.skipBytes(position);
    bool isKnownKind = cursor.readLabel(label);
    position = cursor.isTruncated ? length : cursor.readPosition();
    return isKnownKind && !cursor.isTruncated;
}

void SectionReader::readRoute(std::vector<LocalPoint> &points) { readPolyline(points); }

}  // namespace board
