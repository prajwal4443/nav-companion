// Encoded map sections as files in LittleFS (the 4 MB board's data partition), one file per section index.
#pragma once

#include "../board/MapStore.h"

class FlashSectionStorage : public board::SectionStorage {
public:
    // Mounts LittleFS (formatting it if it will not mount) and deletes any sections from an earlier run: the phone
    // resends what the board reports missing. False when the filesystem cannot be used.
    bool mountAndClear();
    // Bytes the store may use: the partition size minus room LittleFS needs for its own blocks.
    int calculateBudgetBytes() const;

    bool writeSection(int index, const std::vector<uint8_t> &encoded) override;
    std::vector<uint8_t> readSection(int index) override;
    void removeSection(int index) override;
    void removeAllSections() override;

    int countFailedWrites() const { return failedWriteCount; }

private:
    int failedWriteCount = 0;
};
