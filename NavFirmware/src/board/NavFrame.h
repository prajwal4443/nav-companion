#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace board {

enum class TurnCode : uint8_t { STRAIGHT, LEFT, RIGHT, SLIGHT_LEFT, SLIGHT_RIGHT, U_TURN, FINISH };

// The Swift case name, as the parity text prints it ("TurnCode.slightLeft").
const char *describeTurn(TurnCode turn);

enum class NavMode { MAP, PX };

using PointList = std::vector<std::vector<int>>;

// One 1 Hz live packet (compact JSON; keys as in the iPhone app's NavFrame CodingKeys).
struct NavFrame {
    std::string time;
    int speedKmh = 0;
    int distanceToTurnMeters = 0;
    TurnCode turn = TurnCode::STRAIGHT;
    std::string street;
    std::optional<PointList> points;
    std::optional<std::vector<PointList>> nearbyRoads;
    std::optional<int> remainingSeconds;
    std::optional<int> remainingMeters;
    std::optional<TurnCode> followingTurn;
    std::optional<NavMode> mode;
    std::optional<int> sectionIndex;
    std::optional<int> localX;
    std::optional<int> localY;
    std::optional<int> headingDegrees;
};

namespace NavPacketCodec {
// Decodes a live packet as strictly as Swift's JSONDecoder: a missing required key, a wrong type or an unknown enum
// value rejects the whole packet (returns false); a key that is absent or null leaves an optional field empty.
bool decodePacket(const uint8_t *packet, size_t length, NavFrame &frame);
}  // namespace NavPacketCodec

}  // namespace board
