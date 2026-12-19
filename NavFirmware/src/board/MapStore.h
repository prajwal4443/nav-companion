#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "MapSection.h"

namespace board {

// Where encoded sections live: memory-mapped flash on the ESP32 (read in place, no RAM copy), memory in the PC
// parity test.
class SectionStorage {
public:
    virtual ~SectionStorage() = default;
    // `encoded` must be in RAM (flash cannot be read while it is being written).
    virtual bool writeSection(int index, const SectionBytes &encoded) = 0;
    // Empty (null data) when the section is not stored.
    virtual SectionBytes readSection(int index) = 0;
    virtual void removeSection(int index) = 0;
    virtual void removeAllSections() = 0;
    // Bytes of the budget a section of `encodedSize` takes up (flash rounds up to whole sectors).
    virtual int calculateStoredBytes(int encodedSize) const { return encodedSize; }
};

class MemorySectionStorage : public SectionStorage {
public:
    bool writeSection(int index, const SectionBytes &encoded) override;
    SectionBytes readSection(int index) override;
    void removeSection(int index) override;
    void removeAllSections() override;

private:
    std::map<int, SectionBytes> encodedSections;
};

// The ESP32's rolling window of map sections inside a fixed storage budget.
// One route at a time; sections behind the rider are dropped first, then the farthest-ahead ones.
// Headers stay in RAM; the few sections being drawn keep their feature index (a few hundred bytes) cached in RAM.
class MapSectionStore {
public:
    static constexpr int SECTIONS_KEPT_BEHIND = 1;
    static constexpr size_t CACHED_SECTIONS = 3;

    MapSectionStore(SectionStorage &storage, int budget);

    std::optional<uint32_t> routeID;
    std::set<int> listCompleteSectionIndices() const;
    int calculateFreeBytes() const { return budget - usedBytes; }
    int countStoredSections() const { return static_cast<int>(storedSections.size()); }

    // Header only (origin, index, distances); null when the section is not stored.
    const SectionHeader *lookupHeader(int index) const;
    // The section with its encoded geometry (read in place from storage) and index; null when not stored or
    // unreadable.
    std::shared_ptr<EncodedSection> loadSection(int index);

    void updateRiderSection(int index);
    // Stores `section`, replacing any stored section with the same index. A section of a different route always
    // clears the store and resets the rider to 0 first. When the section can't fit even after evicting everything
    // allowed, it is not stored and the current route's sections are left unchanged.
    void insertSection(const std::shared_ptr<EncodedSection> &section);

private:
    struct StoredSection {
        SectionHeader header;
        int storedSize = 0;
    };

    SectionStorage &storage;
    int budget;
    std::map<int, StoredSection> storedSections;
    int riderSection = 0;
    int usedBytes = 0;
    // Most recently used last.
    std::vector<std::shared_ptr<EncodedSection>> sectionCache;

    void removeSection(int index);
    void removeAllSections();
    bool planEvictions(int bytesToFree, int insertedIndex, std::vector<int> &plan) const;
    void cacheSection(const std::shared_ptr<EncodedSection> &section);
    bool writeSectionEvictingMore(const std::shared_ptr<EncodedSection> &section);
};

}  // namespace board
