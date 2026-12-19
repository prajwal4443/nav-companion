// Encoded map sections in the 4 MB board's data partition, without a filesystem. The partition is mapped into the
// address space once, so the map is drawn straight from flash: a section costs no RAM however large it is. Each
// section takes one run of 4 KB sectors; which run holds which section is kept in RAM (sections from an earlier run
// are forgotten at start, the phone resends what the board reports missing).
#pragma once

#include <esp_partition.h>

#include <map>
#include <vector>

#include "../board/MapStore.h"

class FlashSectionStorage : public board::SectionStorage {
public:
    // Finds the data partition and maps it. False when it is missing or cannot be mapped.
    bool mapPartition();
    // Bytes the store may use: the partition minus room for free sectors scattered between kept sections.
    int calculateBudgetBytes() const;

    bool writeSection(int index, const board::SectionBytes &encoded) override;
    board::SectionBytes readSection(int index) override;
    void removeSection(int index) override;
    void removeAllSections() override;
    int calculateStoredBytes(int encodedSize) const override;

    int countFailedWrites() const { return failedWriteCount; }

private:
    struct SectorRun {
        int firstSector = 0;
        int sectorCount = 0;
        size_t byteCount = 0;
    };

    const esp_partition_t *partition = nullptr;
    const uint8_t *mappedBytes = nullptr;
    esp_partition_mmap_handle_t mappingHandle = 0;
    std::vector<bool> usedSectors;
    std::map<int, SectorRun> sectionRuns;
    int failedWriteCount = 0;

    int findFreeRun(int sectorCount) const;
    void markSectors(const SectorRun &run, bool isUsed);
};
