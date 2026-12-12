#include "FlashSectionStorage.h"

#include <FS.h>
#include <LittleFS.h>

namespace {

constexpr const char *SECTION_DIRECTORY = "/sections";
// Kept free for LittleFS metadata and block rounding (sections are 6–16 KB, blocks are 4 KB).
constexpr int FILESYSTEM_RESERVE_BYTES = 96 * 1024;

String buildSectionPath(int index) { return String(SECTION_DIRECTORY) + "/" + String(index) + ".bin"; }

}  // namespace

bool FlashSectionStorage::mountAndClear() {
    if (!LittleFS.begin(true)) return false;
    if (!LittleFS.exists(SECTION_DIRECTORY)) LittleFS.mkdir(SECTION_DIRECTORY);
    removeAllSections();
    return true;
}

int FlashSectionStorage::calculateBudgetBytes() const {
    return static_cast<int>(LittleFS.totalBytes()) - FILESYSTEM_RESERVE_BYTES;
}

bool FlashSectionStorage::writeSection(int index, const std::vector<uint8_t> &encoded) {
    File sectionFile = LittleFS.open(buildSectionPath(index), FILE_WRITE);
    if (!sectionFile) {
        failedWriteCount++;
        return false;
    }
    size_t writtenBytes = sectionFile.write(encoded.data(), encoded.size());
    sectionFile.close();
    if (writtenBytes != encoded.size()) {
        LittleFS.remove(buildSectionPath(index));
        failedWriteCount++;
        return false;
    }
    return true;
}

std::vector<uint8_t> FlashSectionStorage::readSection(int index) {
    File sectionFile = LittleFS.open(buildSectionPath(index), FILE_READ);
    if (!sectionFile) return {};
    std::vector<uint8_t> encoded(sectionFile.size());
    size_t readBytes = sectionFile.read(encoded.data(), encoded.size());
    sectionFile.close();
    if (readBytes != encoded.size()) return {};
    return encoded;
}

void FlashSectionStorage::removeSection(int index) {
    String sectionPath = buildSectionPath(index);
    if (LittleFS.exists(sectionPath)) LittleFS.remove(sectionPath);
}

void FlashSectionStorage::removeAllSections() {
    File directory = LittleFS.open(SECTION_DIRECTORY);
    if (!directory) return;
    std::vector<String> sectionPaths;
    for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
        sectionPaths.push_back(String(SECTION_DIRECTORY) + "/" + entry.name());
        entry.close();
    }
    directory.close();
    for (const String &sectionPath : sectionPaths) LittleFS.remove(sectionPath);
}
