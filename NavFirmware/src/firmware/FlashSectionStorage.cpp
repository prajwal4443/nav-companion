#include "FlashSectionStorage.h"

#include <cstring>

namespace {

constexpr int SECTOR_BYTES = 4096;
// Kept out of the budget so a section's run of sectors can usually be found among the gaps kept sections leave
// (sections are 6–20 KB, 2–5 sectors); the store evicts more when it still cannot.
constexpr int SCATTER_RESERVE_BYTES = 96 * 1024;

int calculateSectorCount(size_t byteCount) { return static_cast<int>((byteCount + SECTOR_BYTES - 1) / SECTOR_BYTES); }

}  // namespace

bool FlashSectionStorage::mapPartition() {
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
    if (partition == nullptr) return false;
    const void *mappedAddress = nullptr;
    if (esp_partition_mmap(partition, 0, partition->size, ESP_PARTITION_MMAP_DATA, &mappedAddress, &mappingHandle) != ESP_OK) {
        return false;
    }
    mappedBytes = static_cast<const uint8_t *>(mappedAddress);
    usedSectors.assign(partition->size / SECTOR_BYTES, false);
    return true;
}

int FlashSectionStorage::calculateBudgetBytes() const {
    return static_cast<int>(usedSectors.size()) * SECTOR_BYTES - SCATTER_RESERVE_BYTES;
}

int FlashSectionStorage::calculateStoredBytes(int encodedSize) const {
    return calculateSectorCount(static_cast<size_t>(encodedSize)) * SECTOR_BYTES;
}

// The write is read back through the mapping and compared, so a failed write (or a stale cached read) is caught here
// rather than drawn.
bool FlashSectionStorage::writeSection(int index, const board::SectionBytes &encoded) {
    removeSection(index);
    SectorRun run{findFreeRun(calculateSectorCount(encoded.size)), calculateSectorCount(encoded.size), encoded.size};
    if (run.firstSector < 0 || encoded.size == 0) {
        failedWriteCount++;
        return false;
    }
    size_t offset = static_cast<size_t>(run.firstSector) * SECTOR_BYTES;
    bool isWritten = esp_partition_erase_range(partition, offset, static_cast<size_t>(run.sectorCount) * SECTOR_BYTES) == ESP_OK &&
                     esp_partition_write(partition, offset, encoded.data, encoded.size) == ESP_OK &&
                     std::memcmp(mappedBytes + offset, encoded.data, encoded.size) == 0;
    if (!isWritten) {
        failedWriteCount++;
        return false;
    }
    markSectors(run, true);
    sectionRuns[index] = run;
    return true;
}

board::SectionBytes FlashSectionStorage::readSection(int index) {
    auto found = sectionRuns.find(index);
    if (found == sectionRuns.end()) return {};
    return {nullptr, mappedBytes + static_cast<size_t>(found->second.firstSector) * SECTOR_BYTES, found->second.byteCount};
}

void FlashSectionStorage::removeSection(int index) {
    auto found = sectionRuns.find(index);
    if (found == sectionRuns.end()) return;
    markSectors(found->second, false);
    sectionRuns.erase(found);
}

void FlashSectionStorage::removeAllSections() {
    sectionRuns.clear();
    std::fill(usedSectors.begin(), usedSectors.end(), false);
}

// Best fit: the start of the shortest gap of free sectors that holds `sectorCount`, leaving long gaps for large
// sections; -1 when none does.
int FlashSectionStorage::findFreeRun(int sectorCount) const {
    int bestStart = -1;
    int bestLength = 0;
    int sectorTotal = static_cast<int>(usedSectors.size());
    for (int gapStart = 0; gapStart < sectorTotal;) {
        if (usedSectors[gapStart]) {
            gapStart++;
            continue;
        }
        int gapEnd = gapStart;
        while (gapEnd < sectorTotal && !usedSectors[gapEnd]) gapEnd++;
        int gapLength = gapEnd - gapStart;
        if (gapLength >= sectorCount && (bestStart < 0 || gapLength < bestLength)) {
            bestStart = gapStart;
            bestLength = gapLength;
        }
        gapStart = gapEnd;
    }
    return bestStart;
}

void FlashSectionStorage::markSectors(const SectorRun &run, bool isUsed) {
    std::fill(usedSectors.begin() + run.firstSector, usedSectors.begin() + run.firstSector + run.sectorCount, isUsed);
}
