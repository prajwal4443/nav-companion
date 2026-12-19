#include "MapStore.h"

#include <algorithm>
#include <cstdlib>

namespace board {

bool MemorySectionStorage::writeSection(int index, const SectionBytes &encoded) {
    encodedSections[index] = encoded;
    return true;
}

SectionBytes MemorySectionStorage::readSection(int index) {
    auto found = encodedSections.find(index);
    return found == encodedSections.end() ? SectionBytes() : found->second;
}

void MemorySectionStorage::removeSection(int index) { encodedSections.erase(index); }

void MemorySectionStorage::removeAllSections() { encodedSections.clear(); }

MapSectionStore::MapSectionStore(SectionStorage &storage, int budget) : storage(storage), budget(budget) {}

std::set<int> MapSectionStore::listCompleteSectionIndices() const {
    std::set<int> indices;
    for (const auto &entry : storedSections) indices.insert(entry.first);
    return indices;
}

const SectionHeader *MapSectionStore::lookupHeader(int index) const {
    auto found = storedSections.find(index);
    return found == storedSections.end() ? nullptr : &found->second.header;
}

std::shared_ptr<EncodedSection> MapSectionStore::loadSection(int index) {
    if (storedSections.find(index) == storedSections.end()) return nullptr;
    for (size_t cacheIndex = 0; cacheIndex < sectionCache.size(); cacheIndex++) {
        if (sectionCache[cacheIndex]->header.index != index) continue;
        std::shared_ptr<EncodedSection> section = sectionCache[cacheIndex];
        sectionCache.erase(sectionCache.begin() + cacheIndex);
        sectionCache.push_back(section);
        return section;
    }
    SectionBytes encoded = storage.readSection(index);
    SectionHeader header;
    size_t payloadLength = 0;
    // Storage was written from validated bytes and checked after writing; only the header is re-read.
    if (encoded.data == nullptr || encoded.size < MapSectionCodec::HEADER_BYTES ||
        !MapSectionCodec::readHeader(encoded.data, encoded.size, header, payloadLength)) {
        return nullptr;
    }
    auto section = std::make_shared<EncodedSection>();
    section->header = header;
    section->payloadOffset = MapSectionCodec::HEADER_BYTES;
    section->payloadLength = payloadLength;
    section->encoded = std::move(encoded);
    cacheSection(section);
    return section;
}

void MapSectionStore::cacheSection(const std::shared_ptr<EncodedSection> &section) {
    if (!section->index.isBuilt) section->index = MapSectionCodec::buildSectionIndex(*section);
    sectionCache.erase(std::remove_if(sectionCache.begin(), sectionCache.end(),
                                      [&](const std::shared_ptr<EncodedSection> &cached) {
                                          return cached->header.index == section->header.index;
                                      }),
                       sectionCache.end());
    sectionCache.push_back(section);
    if (sectionCache.size() > CACHED_SECTIONS) sectionCache.erase(sectionCache.begin());
}

void MapSectionStore::updateRiderSection(int index) {
    riderSection = index;
    int oldestKept = index - SECTIONS_KEPT_BEHIND;
    std::vector<int> passedIndices;
    for (const auto &entry : storedSections) {
        if (entry.first < oldestKept) passedIndices.push_back(entry.first);
    }
    for (int passedIndex : passedIndices) removeSection(passedIndex);
}

void MapSectionStore::insertSection(const std::shared_ptr<EncodedSection> &section) {
    const SectionHeader &header = section->header;
    int storedSize = storage.calculateStoredBytes(static_cast<int>(section->encoded.size));
    if (!routeID || *routeID != header.routeID) {
        removeAllSections();
        riderSection = 0;
        routeID = header.routeID;
    }
    auto replaced = storedSections.find(header.index);
    int replacedSize = replaced == storedSections.end() ? 0 : replaced->second.storedSize;
    int bytesToFree = storedSize - replacedSize - calculateFreeBytes();
    std::vector<int> evictionPlan;
    if (bytesToFree > 0 && !planEvictions(bytesToFree, header.index, evictionPlan)) return;
    for (int evictedIndex : evictionPlan) removeSection(evictedIndex);
    removeSection(header.index);
    if (!writeSectionEvictingMore(section)) return;
    storedSections[header.index] = {header, storedSize};
    usedBytes += storedSize;
    // From here on the section is read in place from storage; the received RAM copy goes once its holders let go.
    section->encoded = storage.readSection(header.index);
    // Only the sections drawn now (the rider's and its neighbours) keep their index cached: caching every arrival
    // would push them out while a route streams in. Others load when reached.
    if (std::abs(header.index - riderSection) <= 1) cacheSection(section);
}

// Flash places a section in one run of free sectors; with enough free in total the run can still be missing (free
// sectors scattered between kept sections). Then more sections are let go, in eviction order, and the write retried.
bool MapSectionStore::writeSectionEvictingMore(const std::shared_ptr<EncodedSection> &section) {
    int index = section->header.index;
    for (;;) {
        if (storage.writeSection(index, section->encoded)) return true;
        // Asking for one byte plans exactly the next section in eviction order.
        std::vector<int> evictionPlan;
        if (!planEvictions(1, index, evictionPlan)) return false;
        removeSection(evictionPlan.front());
    }
}

void MapSectionStore::removeSection(int index) {
    auto found = storedSections.find(index);
    if (found == storedSections.end()) return;
    usedBytes -= found->second.storedSize;
    storedSections.erase(found);
    storage.removeSection(index);
    sectionCache.erase(std::remove_if(sectionCache.begin(), sectionCache.end(),
                                      [&](const std::shared_ptr<EncodedSection> &cached) {
                                          return cached->header.index == index;
                                      }),
                       sectionCache.end());
}

void MapSectionStore::removeAllSections() {
    storedSections.clear();
    sectionCache.clear();
    usedBytes = 0;
    storage.removeAllSections();
}

// Behind-the-rider first (oldest first), then farthest-ahead first; never the rider's or the inserted section,
// nor ahead sections nearer than the inserted one. False when not enough can be freed.
bool MapSectionStore::planEvictions(int bytesToFree, int insertedIndex, std::vector<int> &plan) const {
    std::vector<int> behindRider;
    std::vector<int> aheadFarthestFirst;
    for (const auto &entry : storedSections) {
        int index = entry.first;
        if (index == insertedIndex || index == riderSection) continue;
        if (index < riderSection) behindRider.push_back(index);
        if (index > riderSection && index > insertedIndex) aheadFarthestFirst.push_back(index);
    }
    std::sort(behindRider.begin(), behindRider.end());
    std::sort(aheadFarthestFirst.rbegin(), aheadFarthestFirst.rend());
    std::vector<int> candidates = behindRider;
    candidates.insert(candidates.end(), aheadFarthestFirst.begin(), aheadFarthestFirst.end());
    int freedBytes = 0;
    for (int index : candidates) {
        if (freedBytes >= bytesToFree) break;
        plan.push_back(index);
        freedBytes += storedSections.at(index).storedSize;
    }
    return freedBytes >= bytesToFree;
}

}  // namespace board
