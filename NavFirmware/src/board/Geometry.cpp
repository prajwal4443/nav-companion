#include "Geometry.h"

#include <algorithm>
#include <cmath>

namespace board {

int roundHalfAwayFromZero(double value) {
    return static_cast<int>(value >= 0 ? std::floor(value + 0.5) : std::ceil(value - 0.5));
}

static bool isContinuationByte(unsigned char byte) { return (byte & 0xC0) == 0x80; }

int countCharacters(const std::string &text) {
    int characterCount = 0;
    for (unsigned char byte : text) {
        if (!isContinuationByte(byte)) characterCount++;
    }
    return characterCount;
}

std::string takeCharacters(const std::string &text, int count) {
    if (count <= 0) return "";
    int characterCount = 0;
    for (size_t byteIndex = 0; byteIndex < text.size(); byteIndex++) {
        if (isContinuationByte(static_cast<unsigned char>(text[byteIndex]))) continue;
        if (characterCount == count) return text.substr(0, byteIndex);
        characterCount++;
    }
    return text;
}

namespace GeoMath {

double normalizeBearing(double degrees) {
    double wrapped = std::fmod(degrees, 360.0);
    return wrapped < 0 ? wrapped + 360 : wrapped;
}

double normalizeAngleDelta(double degrees) {
    double wrapped = normalizeBearing(degrees);
    return wrapped > 180 ? wrapped - 360 : wrapped;
}

MetersOffset calculateLocalOffset(const GeoPoint &point, const GeoPoint &origin) {
    double metersPerDegree = MATH_PI * EARTH_RADIUS_METERS / 180;
    double east = (point.longitude - origin.longitude) * metersPerDegree * std::cos(origin.latitude * MATH_PI / 180);
    double north = (point.latitude - origin.latitude) * metersPerDegree;
    return {east, north};
}

}  // namespace GeoMath

namespace Clipping {

// The entry and exit fractions of the segment inside `rect`; false when it misses the rectangle.
static bool clipSegment(const Vector2 &start, const Vector2 &end, const ClipRect &rect, double &enterFraction,
                        double &exitFraction) {
    Vector2 delta = end - start;
    enterFraction = 0.0;
    exitFraction = 1.0;
    const double edgeTests[4][2] = {
        {-delta.x, start.x - rect.minX},
        {delta.x, rect.maxX - start.x},
        {-delta.y, start.y - rect.minY},
        {delta.y, rect.maxY - start.y},
    };
    for (const auto &edgeTest : edgeTests) {
        double direction = edgeTest[0];
        double distanceInside = edgeTest[1];
        if (direction == 0.0) {
            if (distanceInside < 0) return false;
            continue;
        }
        double fraction = distanceInside / direction;
        if (direction < 0) {
            enterFraction = std::max(enterFraction, fraction);
        } else {
            exitFraction = std::min(exitFraction, fraction);
        }
        if (enterFraction > exitFraction) return false;
    }
    return true;
}

std::vector<std::vector<Vector2>> clipPolyline(const std::vector<Vector2> &points, const ClipRect &rect) {
    std::vector<std::vector<Vector2>> pieces;
    std::vector<Vector2> currentPiece;
    for (size_t index = 0; index + 1 < points.size(); index++) {
        const Vector2 &start = points[index];
        const Vector2 &end = points[index + 1];
        double enterFraction = 0;
        double exitFraction = 1;
        if (!clipSegment(start, end, rect, enterFraction, exitFraction)) {
            if (currentPiece.size() >= 2) pieces.push_back(currentPiece);
            currentPiece.clear();
            continue;
        }
        Vector2 delta = end - start;
        if (currentPiece.empty()) currentPiece.push_back(start + delta * enterFraction);
        currentPiece.push_back(start + delta * exitFraction);
        if (exitFraction < 1) {
            pieces.push_back(currentPiece);
            currentPiece.clear();
        }
    }
    if (currentPiece.size() >= 2) pieces.push_back(currentPiece);
    return pieces;
}

static Vector2 intersectVertical(const Vector2 &start, const Vector2 &end, double x) {
    double fraction = (x - start.x) / (end.x - start.x);
    return {x, start.y + (end.y - start.y) * fraction};
}

static Vector2 intersectHorizontal(const Vector2 &start, const Vector2 &end, double y) {
    double fraction = (y - start.y) / (end.y - start.y);
    return {start.x + (end.x - start.x) * fraction, y};
}

std::vector<Vector2> clipPolygon(const std::vector<Vector2> &ring, const ClipRect &rect) {
    if (ring.empty()) return {};
    // Shortcuts with the same result as the full clip: a ring wholly beyond one edge clips to nothing, and a ring
    // wholly inside is returned as it is. Most buildings near the rider are one or the other.
    double minX = ring.front().x, maxX = ring.front().x, minY = ring.front().y, maxY = ring.front().y;
    for (const Vector2 &point : ring) {
        minX = std::min(minX, point.x);
        maxX = std::max(maxX, point.x);
        minY = std::min(minY, point.y);
        maxY = std::max(maxY, point.y);
    }
    if (maxX < rect.minX || minX > rect.maxX || maxY < rect.minY || minY > rect.maxY) return {};
    if (minX >= rect.minX && maxX <= rect.maxX && minY >= rect.minY && maxY <= rect.maxY) return ring;
    std::vector<Vector2> clippedRing = ring;
    for (int edgeIndex = 0; edgeIndex < 4; edgeIndex++) {
        if (clippedRing.empty()) return {};
        auto isInside = [&](const Vector2 &point) {
            switch (edgeIndex) {
                case 0: return point.x >= rect.minX;
                case 1: return point.x <= rect.maxX;
                case 2: return point.y >= rect.minY;
                default: return point.y <= rect.maxY;
            }
        };
        auto intersect = [&](const Vector2 &start, const Vector2 &end) {
            switch (edgeIndex) {
                case 0: return intersectVertical(start, end, rect.minX);
                case 1: return intersectVertical(start, end, rect.maxX);
                case 2: return intersectHorizontal(start, end, rect.minY);
                default: return intersectHorizontal(start, end, rect.maxY);
            }
        };
        std::vector<Vector2> nextRing;
        Vector2 previous = clippedRing.back();
        for (const Vector2 &current : clippedRing) {
            bool isCurrentInside = isInside(current);
            if (isCurrentInside != isInside(previous)) nextRing.push_back(intersect(previous, current));
            if (isCurrentInside) nextRing.push_back(current);
            previous = current;
        }
        clippedRing = nextRing;
    }
    return clippedRing;
}

}  // namespace Clipping

}  // namespace board
