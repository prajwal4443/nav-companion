#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Geometry.h"

namespace board {

// Metres east / north of the section origin (Int16 range).
struct LocalPoint {
    int x = 0;
    int y = 0;
};

enum class LabelKind { ROAD = 0, POI = 1, AREA = 2 };

struct SectionLabel {
    LabelKind kind = LabelKind::ROAD;
    LocalPoint anchor;
    int angleDegrees = 0;
    std::string name;
};

// Everything in a section except its geometry, which stays encoded (see SectionReader).
struct SectionHeader {
    uint32_t routeID = 0;
    int index = 0;
    int count = 0;
    GeoPoint origin;
    double startDistance = 0;
    double endDistance = 0;
};

// One complete, already validated section: its header plus the encoded bytes it came from.
// A run of up to MAX_FEATURES consecutive buildings, roads or labels, with where it starts in the payload and the
// box around the run's first points (buildings, roads) or anchors (labels) in local metres. A renderer skips a run
// whose box is out of range without decoding it.
struct FeatureBlock {
    static constexpr int MAX_FEATURES = 32;
    size_t startPosition = 0;
    int featureCount = 0;
    bool hasBox = false;  // false when no feature in the run has a point
    LocalPoint minimum;
    LocalPoint maximum;
};

// One of a section's feature lists: its runs, and the payload position just after its last feature.
struct FeatureRuns {
    std::vector<FeatureBlock> blocks;
    size_t endPosition = 0;
};

// Built once per section: by validateSection for received bytes, by the store for bytes read back from flash. A
// few hundred bytes.
struct SectionIndex {
    bool isBuilt = false;
    FeatureRuns buildings;
    FeatureRuns roads;
    FeatureRuns labels;
};

// The bytes of one encoded section, wherever they are: a RAM copy (just received, or the PC test's storage) or flash
// read in place. Holding `keeper` keeps `data` valid; flash bytes need no keeper and stay valid until the store
// removes the section.
struct SectionBytes {
    std::shared_ptr<const void> keeper;
    const uint8_t *data = nullptr;
    size_t size = 0;

    static SectionBytes takeOwnership(std::vector<uint8_t> bytes);
};

struct EncodedSection {
    SectionHeader header;
    SectionBytes encoded;
    size_t payloadOffset = 0;
    size_t payloadLength = 0;
    SectionIndex index;
};

// Decoder for the binary section format v2 (little-endian), see the iPhone app's MapSection.swift:
// header "MP", version, routeID u32, index u16, count u16, origin lat/lon i32 ×1e7, start/end f32,
// payloadLength u32, payloadCRC32 u32; then buildings, roads, labels (kind, anchor, angle, name), route.
namespace MapSectionCodec {
constexpr int FORMAT_VERSION = 2;
constexpr size_t HEADER_BYTES = 35;

// Fully decodes `encoded` once (magic, version, CRC, every polyline and label) and keeps it for drawing.
// Returns null when anything is malformed, exactly where the Kotlin / Swift decoders throw.
std::shared_ptr<EncodedSection> validateSection(std::vector<uint8_t> encoded);

// Reads only the header fields of bytes `validateSection` accepted earlier.
bool readHeader(const uint8_t *encoded, size_t length, SectionHeader &header, size_t &payloadLength);

// IEEE 802.3 CRC-32 (reflected, polynomial 0xEDB88320, init and final xor 0xFFFFFFFF).
uint32_t calculateCRC32(const uint8_t *bytes, size_t length);

// Groups a section's buildings, roads and labels into runs (FeatureBlock) for skipping far ones. validateSection
// fills the index as it checks the payload; this is for sections read back from flash, which are not re-validated.
SectionIndex buildSectionIndex(const EncodedSection &section);
}  // namespace MapSectionCodec

// Walks a validated payload in its stored order: buildings, roads, labels, route. Each read* call fills the caller's
// reusable vector, so drawing a section allocates almost nothing.
class SectionReader {
public:
    explicit SectionReader(const EncodedSection &section);

    // Reads the next count field (buildings, roads, labels).
    uint64_t readCount();
    void readBuilding(std::vector<LocalPoint> &points);
    void readRoad(int &roadClass, std::vector<LocalPoint> &points);
    // False for a label of a kind this reader does not know (it is skipped, as in Kotlin).
    bool readLabel(SectionLabel &label);
    void readRoute(std::vector<LocalPoint> &points);

    // Payload position, and a jump to one (from a SectionIndex) to skip features without decoding them.
    size_t readPosition() const { return position; }
    void seek(size_t newPosition) { position = std::min(newPosition, length); }

private:
    const uint8_t *bytes;
    size_t length;
    size_t position = 0;

    int readByte();
    uint64_t readVarint();
    int64_t readZigzag();
    void readPolyline(std::vector<LocalPoint> &points);
};

}  // namespace board
