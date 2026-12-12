// Plain C++ (no Arduino headers): the board logic is compiled for the ESP32 and, for parity tests, on the PC.
// A port of the Android stand-in's board package (itself a port of the iPhone app's Swift board simulator), so names
// and steps mirror it and the draw lists come out identical.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace board {

struct GeoPoint {
    double latitude = 0;
    double longitude = 0;
};

// A screen pixel. 16-bit, because a dense frame holds thousands of polygon points in the ESP32's small heap; every
// point stored is already cut to the screen, so it always fits.
struct PixelPoint {
    int16_t x = 0;
    int16_t y = 0;

    PixelPoint() = default;
    PixelPoint(int x, int y) : x(static_cast<int16_t>(x)), y(static_cast<int16_t>(y)) {}
};

struct Vector2 {
    double x = 0;
    double y = 0;

    Vector2 operator+(const Vector2 &other) const { return {x + other.x, y + other.y}; }
    Vector2 operator-(const Vector2 &other) const { return {x - other.x, y - other.y}; }
    Vector2 operator*(double scale) const { return {x * scale, y * scale}; }
    double calculateSquaredLength() const { return x * x + y * y; }
};

struct MetersOffset {
    double east = 0;
    double north = 0;
};

struct ClipRect {
    double minX = 0;
    double minY = 0;
    double maxX = 0;
    double maxY = 0;
};

// Swift's Double.rounded(): halves round away from zero.
int roundHalfAwayFromZero(double value);

// Characters as Swift counts them closely enough for map names: UTF-8 code points.
int countCharacters(const std::string &text);

// The first `count` characters (code points), like Swift's String.prefix.
std::string takeCharacters(const std::string &text, int count);

namespace GeoMath {
constexpr double EARTH_RADIUS_METERS = 6371000.0;
constexpr double MATH_PI = 3.14159265358979323846;

double normalizeBearing(double degrees);
// Wraps an angle difference into -180...180 (positive = clockwise).
double normalizeAngleDelta(double degrees);
// East/north offset in metres of `point` from `origin` (equirectangular; accurate over a few km).
MetersOffset calculateLocalOffset(const GeoPoint &point, const GeoPoint &origin);
}  // namespace GeoMath

namespace Clipping {
// Liang–Barsky clipping of each segment; consecutive inside parts are joined into pieces.
std::vector<std::vector<Vector2>> clipPolyline(const std::vector<Vector2> &points, const ClipRect &rect);
// Sutherland–Hodgman clipping of a polygon ring against an axis-aligned rectangle.
std::vector<Vector2> clipPolygon(const std::vector<Vector2> &ring, const ClipRect &rect);
}  // namespace Clipping

}  // namespace board
