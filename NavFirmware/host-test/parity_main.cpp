// PC replay: feeds recorded drive inputs (CHUNK / PACKET / FRAME lines) into the C++ board and prints every frame's
// draw list. It began as a parity check against the Kotlin stand-in; the firmware has since moved on (tilted map,
// passed route, label spacing), so now diff it against an earlier run of itself to see what a change altered.
// Usage: parity <inputs> <output> <1.8|2.8>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/board/ESP32Core.h"
#include "../src/board/ESP32Renderer.h"

namespace {

std::vector<uint8_t> decodeHex(const std::string &hex) {
    std::vector<uint8_t> bytes;
    for (size_t index = 0; index + 1 < hex.size(); index += 2) {
        bytes.push_back(static_cast<uint8_t>(std::stoi(hex.substr(index, 2), nullptr, 16)));
    }
    return bytes;
}

}  // namespace

int main(int argumentCount, char **arguments) {
    if (argumentCount != 4) {
        std::fprintf(stderr, "usage: parity <inputs> <output> <1.8|2.8>\n");
        return 2;
    }
    const board::DisplayProfile &profile =
        std::string(arguments[3]) == "2.8" ? board::DisplayProfile::ILI9341_2_8 : board::DisplayProfile::ST7735_1_8;
    // Same clock base as the Kotlin harness (Swift's reference-date rounding).
    const double clockBase = 1000000.0 - 978307200.0;
    board::MemorySectionStorage storage;
    board::ESP32Core core(storage, 1500000, 200000, 16);
    std::ifstream inputs(arguments[1]);
    std::ofstream output(arguments[2]);
    std::string line;
    while (std::getline(inputs, line)) {
        std::istringstream fields(line);
        std::string kind;
        fields >> kind;
        if (kind == "CHUNK") {
            std::string hex;
            fields >> hex;
            std::vector<uint8_t> chunk = decodeHex(hex);
            core.receiveMapChunk(chunk.data(), chunk.size());
        } else if (kind == "PACKET") {
            std::string seconds;
            std::string hex;
            fields >> seconds >> hex;
            std::vector<uint8_t> packet = decodeHex(hex);
            core.receiveLivePacket(packet.data(), packet.size(), clockBase + std::stod(seconds));
        } else if (kind == "FRAME") {
            int second = 0;
            int tenth = 0;
            fields >> second >> tenth;
            output << "FRAME " << second << "." << tenth << "\n";
            double nowSeconds = clockBase + static_cast<double>(second) + static_cast<double>(tenth) / 10;
            for (const board::DrawCommand &command : board::ESP32Renderer::buildDrawList(core, nowSeconds, profile)) {
                output << command.describe() << "\n";
            }
        }
    }
    return 0;
}
