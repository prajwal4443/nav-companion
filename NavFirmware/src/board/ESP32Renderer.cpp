#include "ESP32Renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <set>
#include <unordered_map>
#include <utility>

namespace board {

const DisplayProfile DisplayProfile::ST7735_1_8 = {"1.8\" ST7735 128x160", 128, 160, 1, 8, false};
const DisplayProfile DisplayProfile::ILI9341_2_8 = {"2.8\" ILI9341 240x320", 240, 320, 2, 12, true};

namespace {

std::string describePoint(const PixelPoint &point) {
    return "PixelPoint(x: " + std::to_string(point.x) + ", y: " + std::to_string(point.y) + ")";
}

std::string describeSubpixelBits(uint8_t subpixelBits) {
    return subpixelBits == 0 ? "" : ", subpixelBits: " + std::to_string(subpixelBits);
}

std::string describePoints(const std::vector<PixelPoint> &points) {
    std::string described = "[";
    for (size_t index = 0; index < points.size(); index++) {
        if (index > 0) described += ", ";
        described += describePoint(points[index]);
    }
    return described + "]";
}

}  // namespace

std::string DrawCommand::describe() const {
    switch (kind) {
        case Kind::FILL_RECT:
            return "fillRect(x: " + std::to_string(x) + ", y: " + std::to_string(y) + ", width: " + std::to_string(width) +
                   ", height: " + std::to_string(height) + ", color: " + std::to_string(color) +
                   ", cornerRadius: " + std::to_string(cornerRadius) + ")";
        case Kind::FILL_POLYGON:
            return "fillPolygon(points: " + describePoints(points) + ", color: " + std::to_string(color) +
                   describeSubpixelBits(subpixelBits) + ")";
        case Kind::POLYLINE:
            return "polyline(points: " + describePoints(points) + ", width: " + std::to_string(width) +
                   ", color: " + std::to_string(color) + describeSubpixelBits(subpixelBits) + ")";
        case Kind::FILL_CIRCLE:
            return "fillCircle(center: " + describePoint({x, y}) + ", radius: " + std::to_string(radius) +
                   ", color: " + std::to_string(color) + ")";
        case Kind::TEXT:
            return "text(\"" + text + "\", origin: " + describePoint({x, y}) + ", size: " + std::to_string(size) +
                   ", color: " + std::to_string(color) + ", angleDegrees: " + std::to_string(angleDegrees) + ")";
        case Kind::TURN_ICON:
            return std::string("turnIcon(TurnCode.") + describeTurn(turn) + ", origin: " + describePoint({x, y}) +
                   ", size: " + std::to_string(size) + ")";
    }
    return "";
}

namespace ESP32Renderer {

BuildReport lastBuildReport;
bool (*isMemoryLow)() = nullptr;
void (*markBuildStage)(BuildStage) = nullptr;
bool areBuildingsShown = true;

namespace {

// True (and the frame marked trimmed) when the firmware reports RAM nearly gone; checked once per run of features.
bool checkMemoryRunningLow() {
    if (isMemoryLow == nullptr || !isMemoryLow()) return false;
    lastBuildReport.wasTrimmed = true;
    return true;
}

void enterBuildStage(BuildStage stage) {
    if (markBuildStage != nullptr) markBuildStage(stage);
}

long readSteadyMicros() {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count());
}

// Map scale: this much road ahead fits between the rider and the top of the map (≈ 2 m per pixel on the 1.8").
constexpr double METERS_AHEAD = 150.0;
constexpr int MAX_ROAD_LABELS = 3;
// How many buildings of a run are added between two RAM checks (each check walks the heap).
constexpr int BUILDINGS_PER_MEMORY_CHECK = 8;
constexpr int MAX_POI_LABELS = 2;
constexpr int MAX_AREA_LABELS = 1;
// Place and area names are kept to 14 characters; street names may span the map's width.
constexpr int MAX_POINT_NAME_CHARACTERS = 14;
constexpr int MIN_NAME_CHARACTERS = 5;
constexpr double LABEL_SLIDE_STEP_PIXELS = 3.0;
constexpr int SPEED_BUBBLE_RADIUS = 11;
// Names keep this far from the route line's centre: squares every few pixels along the route.
constexpr double ROUTE_RESERVATION_HALF_SIZE_PIXELS = 5.0;
constexpr double ROUTE_RESERVATION_SPACING_PIXELS = 3.0;
constexpr int POI_DOT_RADIUS = 2;
constexpr int RIDER_PUCK_RADIUS = 8;
constexpr double MIN_BUILDING_PIXELS = 3.0;
constexpr double CULL_RADIUS_METERS = 250.0;
// Map lines and buildings are placed in 1/16 pixel steps (DrawCommand::subpixelBits); int16 still reaches ±2047 px.
constexpr uint8_t MAP_SUBPIXEL_BITS = 4;
// No name anchor beyond this can be placed (the map shows about 45 m behind to 160 m ahead, and a
// placed name reaches at most two map widths, ~650 m, sideways), so name runs beyond it are skipped.
constexpr double LABEL_CULL_RADIUS_METERS = 800.0;
// 3D buildings, as if seen from a camera above the middle of the map: each roof sits this fraction of its distance
// from that point further out, so walls show on the side facing the middle. All buildings get the same height (the
// map sections carry none).
constexpr double BUILDING_LEAN_FRACTION = 0.06;
// A building whose first corner is further than this outside the map is skipped before the rest is read (the map is
// about 260 x 205 m, far smaller than the cull circle; few buildings reach this far from their first corner).
constexpr double BUILDING_VIEW_MARGIN_METERS = 60.0;
// Clear space between two name plates, and between a plate and the map's edge, in pixels at scale 1.
constexpr int LABEL_GAP_PIXELS = 2;
// The home screen's clock digits, at scale 1 (the 2.8" board draws them 52 px tall with its digits-only font).
constexpr int HOME_CLOCK_SIZE = 26;

DrawCommand makeFillRect(int x, int y, int width, int height, int color, int cornerRadius) {
    DrawCommand command;
    command.kind = DrawCommand::Kind::FILL_RECT;
    command.x = x;
    command.y = y;
    command.width = width;
    command.height = height;
    command.color = color;
    command.cornerRadius = cornerRadius;
    return command;
}

DrawCommand makeFillPolygon(std::vector<PixelPoint> points, int color, uint8_t subpixelBits = 0) {
    DrawCommand command;
    command.kind = DrawCommand::Kind::FILL_POLYGON;
    command.points = std::move(points);
    command.color = color;
    command.subpixelBits = subpixelBits;
    return command;
}

DrawCommand makePolyline(std::vector<PixelPoint> points, int width, int color, uint8_t subpixelBits = 0) {
    DrawCommand command;
    command.kind = DrawCommand::Kind::POLYLINE;
    command.points = std::move(points);
    command.width = width;
    command.color = color;
    command.subpixelBits = subpixelBits;
    return command;
}

DrawCommand makeFillCircle(PixelPoint center, int radius, int color) {
    DrawCommand command;
    command.kind = DrawCommand::Kind::FILL_CIRCLE;
    command.x = center.x;
    command.y = center.y;
    command.radius = radius;
    command.color = color;
    return command;
}

DrawCommand makeText(std::string text, PixelPoint origin, int size, int color, int angleDegrees) {
    DrawCommand command;
    command.kind = DrawCommand::Kind::TEXT;
    command.text = std::move(text);
    command.x = origin.x;
    command.y = origin.y;
    command.size = size;
    command.color = color;
    command.angleDegrees = angleDegrees;
    return command;
}

DrawCommand makeLeftAlignedText(std::string text, int left, int centerY, int width, int size, int color) {
    DrawCommand command = makeText(std::move(text), {left, centerY}, size, color, 0);
    command.width = width;
    return command;
}

DrawCommand makeTurnIcon(TurnCode turn, PixelPoint origin, int size) {
    DrawCommand command;
    command.kind = DrawCommand::Kind::TURN_ICON;
    command.turn = turn;
    command.x = origin.x;
    command.y = origin.y;
    command.size = size;
    return command;
}

// Moves `moreCommands` onto the end of `commands`, freeing each of its blocks as it empties, so a frame's layers are
// never all held twice while they are joined.
void appendCommands(DrawList &commands, DrawList &&moreCommands) {
    while (!moreCommands.empty()) {
        commands.push_back(std::move(moreCommands.front()));
        moreCommands.pop_front();
    }
}

struct Viewport {
    const DisplayProfile &profile;
    double headingRadians;
    // Worked out once per frame: the projection runs for every map point, and the ESP32 does double maths in software.
    double headingSine;
    double headingCosine;
    double pixelsPerMeter;
    double riderX;
    double riderY;
    ClipRect mapRect;
    int scale;
    int labelTextSize;

    Viewport(const DisplayProfile &profile, double headingRadians, double pixelsPerMeter)
        : profile(profile),
          headingRadians(headingRadians),
          headingSine(std::sin(headingRadians)),
          headingCosine(std::cos(headingRadians)),
          pixelsPerMeter(pixelsPerMeter),
          riderX(profile.calculateRiderPixel().x),
          riderY(profile.calculateRiderPixel().y),
          mapRect{0.0, static_cast<double>(profile.calculateMapTop()), static_cast<double>(profile.width),
                  static_cast<double>(profile.calculateMapBottom())},
          scale(profile.scale),
          labelTextSize(profile.labelTextSize) {}

    // Camera coordinates of a point given in metres east/north of the rider: x = metres right, y = metres ahead.
    Vector2 convertToCamera(double east, double north) const {
        double forward = east * headingSine + north * headingCosine;
        double right = east * headingCosine - north * headingSine;
        return {right, forward};
    }

    // True when a camera point is on the map or within `marginMeters` of its edges.
    bool isNearMapView(const Vector2 &camera, double marginMeters) const {
        double marginPixels = marginMeters * pixelsPerMeter;
        Vector2 pixel = projectCamera(camera);
        return pixel.x >= mapRect.minX - marginPixels && pixel.x <= mapRect.maxX + marginPixels &&
               pixel.y >= mapRect.minY - marginPixels && pixel.y <= mapRect.maxY + marginPixels;
    }

    // Screen pixel of a camera point: heading-up, the rider at riderX/riderY.
    Vector2 projectCamera(const Vector2 &camera) const {
        return {riderX + camera.x * pixelsPerMeter, riderY - camera.y * pixelsPerMeter};
    }

    Vector2 projectOffset(double east, double north) const { return projectCamera(convertToCamera(east, north)); }
};

// False for a name anchor no placement can put on the map, so it never becomes a candidate (a section holds hundreds
// of names, nearly all off-screen). Text keeps its anchor's row and every character must be on the map; sideways a
// name or its dot gap reaches less than two screen widths from the anchor.
bool isLabelPlaceable(const Vector2 &anchor, const Viewport &viewport) {
    const ClipRect &mapRect = viewport.mapRect;
    double sideMargin = 2.0 * viewport.profile.width;
    return anchor.y >= mapRect.minY && anchor.y <= mapRect.maxY && anchor.x >= mapRect.minX - sideMargin &&
           anchor.x <= mapRect.maxX + sideMargin;
}

// A stored section plus where its origin sits relative to the rider, in metres.
struct VisibleSection {
    std::shared_ptr<EncodedSection> section;
    double riderOffsetEast;
    double riderOffsetNorth;

    MetersOffset calculateRiderRelative(const LocalPoint &point) const {
        return {point.x - riderOffsetEast, point.y - riderOffsetNorth};
    }
};

PixelPoint convertToPixel(const Vector2 &point) {
    return {roundHalfAwayFromZero(point.x), roundHalfAwayFromZero(point.y)};
}

// The line cut to the map, in 1/2^subpixelBits pixel steps.
std::vector<std::vector<PixelPoint>> clipLine(const std::vector<Vector2> &points, const Viewport &viewport,
                                              uint8_t subpixelBits = 0) {
    std::vector<std::vector<PixelPoint>> pixelPieces;
    if (points.size() < 2) return pixelPieces;
    double stepsPerPixel = 1 << subpixelBits;
    for (const std::vector<Vector2> &piece : Clipping::clipPolyline(points, viewport.mapRect)) {
        std::vector<PixelPoint> pixelPiece;
        pixelPiece.reserve(piece.size());
        for (const Vector2 &point : piece) pixelPiece.push_back(convertToPixel(point * stepsPerPixel));
        pixelPieces.push_back(std::move(pixelPiece));
    }
    return pixelPieces;
}

// Subpixel points back to whole pixels, for laying out names around the route.
std::vector<PixelPoint> convertToWholePixels(const std::vector<PixelPoint> &points, uint8_t subpixelBits) {
    std::vector<PixelPoint> wholePixels;
    wholePixels.reserve(points.size());
    int stepsPerPixel = 1 << subpixelBits;
    for (const PixelPoint &point : points) {
        wholePixels.push_back(convertToPixel({static_cast<double>(point.x) / stepsPerPixel,
                                              static_cast<double>(point.y) / stepsPerPixel}));
    }
    return wholePixels;
}

// Camera coordinates of a polyline/polygon ring, or false when its first vertex is beyond `cullRadius` metres.
bool convertNearbyToCamera(const std::vector<LocalPoint> &points, const VisibleSection &visible, const Viewport &viewport,
                           double cullRadius, std::vector<Vector2> &cameraPoints) {
    cameraPoints.clear();
    if (points.empty()) return false;
    // Kept when its bounding box comes within the radius: a road piece cut to the route corridor often starts at the
    // corridor's far edge while crossing right in front of the rider.
    double minimumEast = HUGE_VAL;
    double maximumEast = -HUGE_VAL;
    double minimumNorth = HUGE_VAL;
    double maximumNorth = -HUGE_VAL;
    cameraPoints.reserve(points.size());
    for (const LocalPoint &point : points) {
        MetersOffset offset = visible.calculateRiderRelative(point);
        minimumEast = std::min(minimumEast, offset.east);
        maximumEast = std::max(maximumEast, offset.east);
        minimumNorth = std::min(minimumNorth, offset.north);
        maximumNorth = std::max(maximumNorth, offset.north);
        cameraPoints.push_back(viewport.convertToCamera(offset.east, offset.north));
    }
    double gapEast = std::max({minimumEast, 0.0, -maximumEast});
    double gapNorth = std::max({minimumNorth, 0.0, -maximumNorth});
    if (gapEast * gapEast + gapNorth * gapNorth > cullRadius * cullRadius) {
        cameraPoints.clear();
        return false;
    }
    return true;
}

std::vector<Vector2> projectCameraPoints(const std::vector<Vector2> &cameraPoints, const Viewport &viewport) {
    std::vector<Vector2> projected;
    projected.reserve(cameraPoints.size());
    for (const Vector2 &camera : cameraPoints) projected.push_back(viewport.projectCamera(camera));
    return projected;
}

// True when the run's box (every point of its features, or their label anchors) is more than `radius` metres from the
// rider, so the run can be skipped. Skipping is held back by a metre so rounding never drops a feature the per-feature test would keep.
bool isBlockBeyond(const FeatureBlock &block, const VisibleSection &visible, double radius) {
    if (!block.hasBox) return true;
    double riderX = visible.riderOffsetEast;
    double riderY = visible.riderOffsetNorth;
    double gapX = std::max({block.minimum.x - riderX, 0.0, riderX - block.maximum.x});
    double gapY = std::max({block.minimum.y - riderY, 0.0, riderY - block.maximum.y});
    return gapX * gapX + gapY * gapY > (radius + 1.0) * (radius + 1.0);
}

// Convex hull (Andrew's monotone chain) of `points` (sorted in place) into `hull`; used as a building's walls, which
// fill the space between its footprint and its raised roof. Whole pixels: integer maths is fast on the ESP32, which
// does double in software, and hull corners are input points, so rounding first changes nothing.
void calculateConvexHull(std::vector<PixelPoint> &points, std::vector<PixelPoint> &hull) {
    std::sort(points.begin(), points.end(), [](const PixelPoint &left, const PixelPoint &right) {
        return left.x < right.x || (left.x == right.x && left.y < right.y);
    });
    hull.clear();
    if (points.size() < 3) {
        hull = points;
        return;
    }
    auto calculateTurn = [](const PixelPoint &origin, const PixelPoint &first, const PixelPoint &second) {
        return (first.x - origin.x) * (second.y - origin.y) - (first.y - origin.y) * (second.x - origin.x);
    };
    for (const PixelPoint &point : points) {
        while (hull.size() >= 2 && calculateTurn(hull[hull.size() - 2], hull.back(), point) <= 0) hull.pop_back();
        hull.push_back(point);
    }
    size_t lowerSize = hull.size() + 1;
    for (size_t index = points.size() - 1; index-- > 0;) {
        while (hull.size() >= lowerSize && calculateTurn(hull[hull.size() - 2], hull.back(), points[index]) <= 0) {
            hull.pop_back();
        }
        hull.push_back(points[index]);
    }
    hull.pop_back();
}

// One 3D building ready to draw: its walls and roof, and how far it is from the camera point (drawn far first).
struct BuildingShape {
    int squaredDistanceFromCamera;
    std::vector<PixelPoint> walls;
    std::vector<PixelPoint> roof;
};

// Working vectors reused from building to building, so each one allocates only its two finished outlines.
struct BuildingScratch {
    std::vector<PixelPoint> footprint;
    std::vector<PixelPoint> roof;
    std::vector<PixelPoint> outline;
    std::vector<PixelPoint> hull;
    std::vector<PixelPoint> clipped;
    std::vector<PixelPoint> clipScratch;
};

// Where an edge from `start` to `end` crosses the line coordinate == `limit` (the coordinate picked by `isVertical`:
// true for a line x = limit, false for y = limit).
PixelPoint calculateEdgeCrossing(const PixelPoint &start, const PixelPoint &end, int limit, bool isVertical) {
    int startAlong = isVertical ? start.x : start.y;
    int endAlong = isVertical ? end.x : end.y;
    int startAcross = isVertical ? start.y : start.x;
    int endAcross = isVertical ? end.y : end.x;
    int across = startAcross + (endAcross - startAcross) * (limit - startAlong) / (endAlong - startAlong);
    return isVertical ? PixelPoint{limit, across} : PixelPoint{across, limit};
}

// `ring` cut to the map rectangle (Sutherland–Hodgman, whole pixels) into `clipped`; `scratch` is reused between
// passes. Integer maths and no allocation per pass: the ESP32 does double in software, and a dense frame clips
// hundreds of building outlines.
void clipPixelRing(const std::vector<PixelPoint> &ring, const ClipRect &rect, std::vector<PixelPoint> &clipped,
                   std::vector<PixelPoint> &scratch) {
    int left = static_cast<int>(rect.minX);
    int top = static_cast<int>(rect.minY);
    int right = static_cast<int>(rect.maxX);
    int bottom = static_cast<int>(rect.maxY);
    bool isInside = std::all_of(ring.begin(), ring.end(), [&](const PixelPoint &point) {
        return point.x >= left && point.x <= right && point.y >= top && point.y <= bottom;
    });
    clipped = ring;
    if (isInside) return;
    struct Edge {
        int limit;
        bool isVertical;
        bool keepsGreater;
    };
    const Edge edges[] = {{left, true, true}, {right, true, false}, {top, false, true}, {bottom, false, false}};
    for (const Edge &edge : edges) {
        if (clipped.empty()) return;
        auto isKept = [&](const PixelPoint &point) {
            int along = edge.isVertical ? point.x : point.y;
            return edge.keepsGreater ? along >= edge.limit : along <= edge.limit;
        };
        scratch.clear();
        PixelPoint previous = clipped.back();
        for (const PixelPoint &current : clipped) {
            bool isCurrentKept = isKept(current);
            if (isCurrentKept != isKept(previous)) {
                scratch.push_back(calculateEdgeCrossing(previous, current, edge.limit, edge.isVertical));
            }
            if (isCurrentKept) scratch.push_back(current);
            previous = current;
        }
        clipped.swap(scratch);
    }
    if (clipped.size() < 3) clipped.clear();
}

// The footprint (screen pixels) raised into walls and a roof, clipped to the map; false when nothing is on the map.
// The outlines come out in MAP_SUBPIXEL_BITS steps.
bool buildBuildingShape(const std::vector<Vector2> &footprint, const Viewport &viewport, BuildingScratch &scratch,
                        BuildingShape &shape) {
    // Integer from here on, in subpixel steps; the lean is in 1/256 steps of that.
    constexpr int STEPS_PER_PIXEL = 1 << MAP_SUBPIXEL_BITS;
    ClipRect stepRect{viewport.mapRect.minX * STEPS_PER_PIXEL, viewport.mapRect.minY * STEPS_PER_PIXEL,
                      viewport.mapRect.maxX * STEPS_PER_PIXEL, viewport.mapRect.maxY * STEPS_PER_PIXEL};
    int cameraX = static_cast<int>((stepRect.minX + stepRect.maxX) / 2);
    int cameraY = static_cast<int>((stepRect.minY + stepRect.maxY) / 2);
    constexpr int LEAN_STEPS = 256;
    int leanSteps = static_cast<int>(BUILDING_LEAN_FRACTION * LEAN_STEPS);
    scratch.footprint.clear();
    scratch.roof.clear();
    int sumX = 0;
    int sumY = 0;
    for (const Vector2 &point : footprint) {
        PixelPoint pixel = convertToPixel(point * static_cast<double>(STEPS_PER_PIXEL));
        scratch.footprint.push_back(pixel);
        scratch.roof.push_back({pixel.x + (pixel.x - cameraX) * leanSteps / LEAN_STEPS,
                                pixel.y + (pixel.y - cameraY) * leanSteps / LEAN_STEPS});
        sumX += pixel.x;
        sumY += pixel.y;
    }
    scratch.outline.assign(scratch.footprint.begin(), scratch.footprint.end());
    scratch.outline.insert(scratch.outline.end(), scratch.roof.begin(), scratch.roof.end());
    calculateConvexHull(scratch.outline, scratch.hull);
    clipPixelRing(scratch.hull, stepRect, scratch.clipped, scratch.clipScratch);
    if (scratch.clipped.empty()) return false;
    shape.walls = scratch.clipped;
    clipPixelRing(scratch.roof, stepRect, scratch.clipped, scratch.clipScratch);
    shape.roof = scratch.clipped;
    int count = static_cast<int>(footprint.size());
    int offsetX = sumX / count - cameraX;
    int offsetY = sumY / count - cameraY;
    shape.squaredDistanceFromCamera = offsetX * offsetX + offsetY * offsetY;
    return true;
}

bool isLargeEnoughToDraw(const std::vector<Vector2> &ring, int scale) {
    if (ring.empty()) return false;
    double minX = ring.front().x, maxX = ring.front().x, minY = ring.front().y, maxY = ring.front().y;
    for (const Vector2 &point : ring) {
        minX = std::min(minX, point.x);
        maxX = std::max(maxX, point.x);
        minY = std::min(minY, point.y);
        maxY = std::max(maxY, point.y);
    }
    double minPixels = MIN_BUILDING_PIXELS * scale;
    return maxX - minX >= minPixels && maxY - minY >= minPixels;
}

// Character cells already taken by placed labels; two cells collide when they are closer than a cell plus `gap`
// (sideways or up/down), so their name plates keep clear space between them. Every reserved square and placed cell is filed in each grid bucket its collision area touches, so a
// footprint cell only needs testing against the bucket it falls in (the same answer as testing against all of them).
class PlacedFootprints {
public:
    PlacedFootprints(double cellSize, double gapX, double gapY) : cellSize(cellSize), gapX(gapX), gapY(gapY) {}

    void reserveSquare(const Vector2 &center, double halfSize) {
        reservedSquares.emplace_back(center, halfSize);
        fileInBuckets(center, halfSize + cellSize / 2, reservedSquares.size() - 1, true);
    }

    // Places the footprint if it collides with nothing placed so far.
    bool tryPlace(const std::vector<Vector2> &footprint) {
        if (footprint.empty()) return false;
        double halfCell = cellSize / 2;
        for (const Vector2 &cell : footprint) {
            auto bucket = buckets.find(calculateBucketKey(cell.x, cell.y));
            if (bucket == buckets.end()) continue;
            for (size_t reservedIndex : bucket->second.reservedIndices) {
                const Vector2 &center = reservedSquares[reservedIndex].first;
                double halfSize = reservedSquares[reservedIndex].second;
                if (std::abs(cell.x - center.x) < halfSize + halfCell && std::abs(cell.y - center.y) < halfSize + halfCell) {
                    return false;
                }
            }
            for (size_t placedIndex : bucket->second.placedIndices) {
                const Vector2 &placedCell = cells[placedIndex];
                if (std::abs(cell.x - placedCell.x) < cellSize + gapX && std::abs(cell.y - placedCell.y) < cellSize + gapY) {
                    return false;
                }
            }
        }
        for (const Vector2 &cell : footprint) {
            cells.push_back(cell);
            fileInBuckets(cell, cellSize + std::max(gapX, gapY), cells.size() - 1, false);
        }
        return true;
    }

private:
    static constexpr double BUCKET_PIXELS = 32.0;

    struct Bucket {
        std::vector<size_t> reservedIndices;
        std::vector<size_t> placedIndices;
    };

    static int64_t calculateBucketKey(double x, double y) {
        int64_t column = static_cast<int64_t>(std::floor(x / BUCKET_PIXELS));
        int64_t row = static_cast<int64_t>(std::floor(y / BUCKET_PIXELS));
        return (row << 32) ^ (column & 0xFFFFFFFF);
    }

    // Files an entry in every bucket overlapping the square of half-size `reach` around `center`.
    void fileInBuckets(const Vector2 &center, double reach, size_t index, bool isReserved) {
        int64_t firstColumn = static_cast<int64_t>(std::floor((center.x - reach) / BUCKET_PIXELS));
        int64_t lastColumn = static_cast<int64_t>(std::floor((center.x + reach) / BUCKET_PIXELS));
        int64_t firstRow = static_cast<int64_t>(std::floor((center.y - reach) / BUCKET_PIXELS));
        int64_t lastRow = static_cast<int64_t>(std::floor((center.y + reach) / BUCKET_PIXELS));
        for (int64_t row = firstRow; row <= lastRow; row++) {
            for (int64_t column = firstColumn; column <= lastColumn; column++) {
                Bucket &bucket = buckets[(row << 32) ^ (column & 0xFFFFFFFF)];
                (isReserved ? bucket.reservedIndices : bucket.placedIndices).push_back(index);
            }
        }
    }

    double cellSize;
    double gapX;
    double gapY;
    std::vector<Vector2> cells;
    std::vector<std::pair<Vector2, double>> reservedSquares;
    std::unordered_map<int64_t, Bucket> buckets;
};

struct LabelCandidate {
    SectionLabel label;
    Vector2 center;
    double squaredDistanceToRider;
};

// Places the text (plus `extraCells`) only when every character lies on the map and nothing collides.
// The text is one character cell (6 × 8 px at size 8) per character along its baseline. The cells sit evenly on one
// row, so the whole name is on the map exactly when its row and its first and last cells are, which rejects most
// tries before any cell is built.
bool tryPlaceText(const std::string &text, const Vector2 &center, const std::vector<Vector2> &extraCells,
                  const Viewport &viewport, PlacedFootprints &placed) {
    const ClipRect &mapRect = viewport.mapRect;
    double characterWidth = estimateTextWidth("W", viewport.labelTextSize);
    // The whole name plate (appendPlatedText) must sit inside the map with clear space to its edges: a cut-off or
    // edge-hugging name on a small screen is hard to read.
    double plateMargin = viewport.scale;
    double edgeGap = LABEL_GAP_PIXELS * viewport.scale;
    double halfPlateHeight = viewport.labelTextSize / 2.0 + plateMargin;
    if (center.y - halfPlateHeight < mapRect.minY + edgeGap || center.y + halfPlateHeight > mapRect.maxY - edgeGap) {
        return false;
    }
    int characterCount = countCharacters(text);
    if (characterCount == 0) return false;
    double firstOffset = -(characterCount - 1) * characterWidth / 2;
    double firstX = (center + Vector2{firstOffset, 0.0}).x;
    double lastX = (center + Vector2{firstOffset + (characterCount - 1) * characterWidth, 0.0}).x;
    double plateBeyondCell = characterWidth / 2 + plateMargin;
    if (firstX - plateBeyondCell < mapRect.minX + edgeGap || lastX + plateBeyondCell > mapRect.maxX - edgeGap) return false;
    static std::vector<Vector2> footprint;
    footprint.clear();
    for (int index = 0; index < characterCount; index++) {
        footprint.push_back(center + Vector2{firstOffset + index * characterWidth, 0.0});
    }
    footprint.insert(footprint.end(), extraCells.begin(), extraCells.end());
    return placed.tryPlace(footprint);
}

// Places a name over its anchor: the full name first, then shorter whole-word versions; each centred on the anchor,
// then slid sideways (LABEL_SLIDE_STEP_PIXELS at a time) as long as the text still covers the anchor.
bool placeName(const std::string &name, int maxCharacters, const Vector2 &anchor, const Viewport &viewport,
               PlacedFootprints &placed, std::string &placedText, Vector2 &placedCenter) {
    for (const std::string &text : listNameVariants(name, maxCharacters)) {
        double reach = estimateTextWidth(text, viewport.labelTextSize) / 2 - estimateTextWidth("W", viewport.labelTextSize) / 2;
        for (double slide = 0.0; slide <= reach; slide += LABEL_SLIDE_STEP_PIXELS * viewport.scale) {
            for (const Vector2 &center : {anchor + Vector2{-slide, 0.0}, anchor + Vector2{slide, 0.0}}) {
                if (tryPlaceText(text, center, {}, viewport, placed)) {
                    placedText = text;
                    placedCenter = center;
                    return true;
                }
            }
        }
    }
    return false;
}

// A place's name beside its dot: right side first, then left; full name first, then shorter whole-word versions.
bool placeNameBesideDot(const std::string &name, const Vector2 &dot, const Viewport &viewport, PlacedFootprints &placed,
                        std::string &placedText, Vector2 &placedCenter) {
    double gap = (POI_DOT_RADIUS + 2.0) * viewport.scale;
    for (const std::string &text : listNameVariants(name, MAX_POINT_NAME_CHARACTERS)) {
        double halfWidth = estimateTextWidth(text, viewport.labelTextSize) / 2;
        for (const Vector2 &center : {Vector2{dot.x + gap + halfWidth, dot.y}, Vector2{dot.x - gap - halfWidth, dot.y}}) {
            if (tryPlaceText(text, center, {dot}, viewport, placed)) {
                placedText = text;
                placedCenter = center;
                return true;
            }
        }
    }
    return false;
}

// A dark plate one pixel (per scale) larger than the text on every side, then the text on it.
void appendPlatedText(DrawList &commands, const std::string &text, const Vector2 &center, int color,
                      const Viewport &viewport) {
    PixelPoint origin = convertToPixel(center);
    int textSize = viewport.labelTextSize;
    int margin = viewport.scale;
    int textWidth = roundHalfAwayFromZero(estimateTextWidth(text, textSize));
    commands.push_back(makeFillRect(origin.x - textWidth / 2 - margin, origin.y - textSize / 2 - margin,
                                    textWidth + 2 * margin, textSize + 2 * margin, ESP32Palette::LABEL_PLATE, 2 * margin));
    commands.push_back(makeText(text, origin, textSize, color, 0));
}

PixelPoint calculateSpeedBubbleCenter(const DisplayProfile &profile) {
    int inset = (4 + SPEED_BUBBLE_RADIUS) * profile.scale;
    return {inset, profile.calculateMapBottom() - inset};
}

// Marks the route line as taken, so no name covers it: squares along every route piece.
void reserveRoute(const std::vector<std::vector<PixelPoint>> &routePieces, int scale, PlacedFootprints &placed) {
    for (const std::vector<PixelPoint> &piece : routePieces) {
        for (size_t index = 0; index + 1 < piece.size(); index++) {
            const PixelPoint &start = piece[index];
            const PixelPoint &end = piece[index + 1];
            Vector2 startVector{static_cast<double>(start.x), static_cast<double>(start.y)};
            Vector2 delta{static_cast<double>(end.x - start.x), static_cast<double>(end.y - start.y)};
            double length = std::sqrt(delta.calculateSquaredLength());
            int stepCount = std::max(1, static_cast<int>(std::ceil(length / (ROUTE_RESERVATION_SPACING_PIXELS * scale))));
            for (int step = 0; step <= stepCount; step++) {
                placed.reserveSquare(startVector + delta * (static_cast<double>(step) / stepCount),
                                     ROUTE_RESERVATION_HALF_SIZE_PIXELS * scale);
            }
        }
    }
}

// Marks the speed bubble and the "Then" tab as taken: they are drawn over the map, so a name under them would be
// cut off. The tab's area is kept free even on frames without a following turn, so names don't jump.
void reserveOverlays(const DisplayProfile &profile, PlacedFootprints &placed) {
    double scale = profile.scale;
    PixelPoint speedCenter = calculateSpeedBubbleCenter(profile);
    placed.reserveSquare({static_cast<double>(speedCenter.x), static_cast<double>(speedCenter.y)}, SPEED_BUBBLE_RADIUS * scale);
    double tabCenterY = profile.calculateBannerHeight() + 6 * profile.scale;
    for (double tabCenterX = 14.0; tabCenterX <= 46.0; tabCenterX += 8.0) {
        placed.reserveSquare({tabCenterX * scale, tabCenterY}, 8.0 * scale);
    }
}

// Street names nearest the rider first (each name once), then places of interest in the pack's rank order, then area
// names, each kind up to its own budget. Names are flat, sit on a dark plate so they read over roads and buildings,
// and never cover the rider or the route line.
DrawList buildLabels(const std::vector<LabelCandidate> &candidates,
                                     const std::vector<std::vector<PixelPoint>> &routePieces, const Viewport &viewport) {
    std::vector<const LabelCandidate *> roadCandidates;
    std::vector<const LabelCandidate *> poiCandidates;
    std::vector<const LabelCandidate *> areaCandidates;
    for (const LabelCandidate &candidate : candidates) {
        if (candidate.label.kind == LabelKind::ROAD) roadCandidates.push_back(&candidate);
        if (candidate.label.kind == LabelKind::POI) poiCandidates.push_back(&candidate);
        if (candidate.label.kind == LabelKind::AREA) areaCandidates.push_back(&candidate);
    }
    std::stable_sort(roadCandidates.begin(), roadCandidates.end(), [](const LabelCandidate *left, const LabelCandidate *right) {
        return left->squaredDistanceToRider < right->squaredDistanceToRider;
    });

    // Gaps that keep LABEL_GAP_PIXELS between neighbouring plates (each plate reaches half a character plus its margin
    // beyond its outer cells sideways, and its margin above and below).
    double cellSize = viewport.labelTextSize;
    double gapPixels = LABEL_GAP_PIXELS * viewport.scale;
    double plateGapX = estimateTextWidth("W", viewport.labelTextSize) + 2 * viewport.scale + gapPixels - cellSize;
    double plateGapY = 2 * viewport.scale + gapPixels;
    PlacedFootprints placed(cellSize, std::max(0.0, plateGapX), plateGapY);
    placed.reserveSquare({viewport.riderX, viewport.riderY}, static_cast<double>((RIDER_PUCK_RADIUS + 1) * viewport.scale));
    reserveRoute(routePieces, viewport.scale, placed);
    reserveOverlays(viewport.profile, placed);
    // A street name may span the map's width.
    int maxRoadNameCharacters = static_cast<int>(viewport.profile.width / estimateTextWidth("W", viewport.labelTextSize));
    DrawList commands;
    std::string placedText;
    Vector2 placedCenter;

    std::set<std::string> placedRoadNames;
    for (const LabelCandidate *candidate : roadCandidates) {
        if (checkMemoryRunningLow()) break;
        if (static_cast<int>(placedRoadNames.size()) >= MAX_ROAD_LABELS || placedRoadNames.count(candidate->label.name) != 0) {
            continue;
        }
        if (!placeName(candidate->label.name, maxRoadNameCharacters, candidate->center, viewport, placed, placedText,
                       placedCenter)) {
            continue;
        }
        placedRoadNames.insert(candidate->label.name);
        appendPlatedText(commands, placedText, placedCenter, ESP32Palette::WHITE, viewport);
    }

    int placedPoiCount = 0;
    for (const LabelCandidate *candidate : poiCandidates) {
        if (checkMemoryRunningLow()) break;
        if (placedPoiCount >= MAX_POI_LABELS) continue;
        if (!placeNameBesideDot(candidate->label.name, candidate->center, viewport, placed, placedText, placedCenter)) continue;
        placedPoiCount++;
        commands.push_back(makeFillCircle(convertToPixel(candidate->center), POI_DOT_RADIUS * viewport.scale, ESP32Palette::POI_DOT));
        appendPlatedText(commands, placedText, placedCenter, ESP32Palette::POI_TEXT, viewport);
    }

    int placedAreaCount = 0;
    for (const LabelCandidate *candidate : areaCandidates) {
        if (checkMemoryRunningLow()) break;
        if (placedAreaCount >= MAX_AREA_LABELS) continue;
        if (!placeName(candidate->label.name, MAX_POINT_NAME_CHARACTERS, candidate->center, viewport, placed, placedText,
                       placedCenter)) {
            continue;
        }
        placedAreaCount++;
        appendPlatedText(commands, placedText, placedCenter, ESP32Palette::AREA_TEXT, viewport);
    }
    return commands;
}

// The rider's section and its neighbours (the view can span a section boundary).
std::vector<VisibleSection> findVisibleSections(MapSectionStore &store, const SectionHeader &riderSection, const RiderPose &pose) {
    std::vector<VisibleSection> visibleSections;
    for (int neighbourIndex : {pose.sectionIndex - 1, pose.sectionIndex, pose.sectionIndex + 1}) {
        if (neighbourIndex < 0 || neighbourIndex > 0xFFFF) continue;
        std::shared_ptr<EncodedSection> section = store.loadSection(neighbourIndex);
        if (!section) continue;
        // Origin of this section measured from the rider's section origin, then shifted to the rider.
        MetersOffset originOffset = GeoMath::calculateLocalOffset(section->header.origin, riderSection.origin);
        visibleSections.push_back({section, pose.x - originOffset.east, pose.y - originOffset.north});
    }
    return visibleSections;
}

// Splits a section's route (camera coordinates, in route order) into the part the rider has passed and the part
// ahead. A section before the rider's (`sectionsAhead` < 0) is all passed, one after it all ahead. In the rider's own
// section the split is at the route point closest to the rider (the camera origin).
void splitRouteAtRider(const std::vector<Vector2> &routeCamera, int sectionsAhead, std::vector<Vector2> &passedCamera,
                       std::vector<Vector2> &aheadCamera) {
    passedCamera.clear();
    aheadCamera.clear();
    if (sectionsAhead < 0) {
        passedCamera = routeCamera;
        return;
    }
    if (sectionsAhead > 0 || routeCamera.size() < 2) {
        aheadCamera = routeCamera;
        return;
    }
    size_t closestSegment = 0;
    Vector2 closestPoint = routeCamera.front();
    double closestSquaredDistance = closestPoint.calculateSquaredLength();
    for (size_t index = 0; index + 1 < routeCamera.size(); index++) {
        Vector2 start = routeCamera[index];
        Vector2 delta = routeCamera[index + 1] - start;
        double squaredLength = delta.calculateSquaredLength();
        double fraction = 0.0;
        if (squaredLength > 0) fraction = std::clamp(-(start.x * delta.x + start.y * delta.y) / squaredLength, 0.0, 1.0);
        Vector2 candidate = start + delta * fraction;
        double squaredDistance = candidate.calculateSquaredLength();
        if (squaredDistance < closestSquaredDistance) {
            closestSquaredDistance = squaredDistance;
            closestSegment = index;
            closestPoint = candidate;
        }
    }
    passedCamera.assign(routeCamera.begin(), routeCamera.begin() + closestSegment + 1);
    passedCamera.push_back(closestPoint);
    aheadCamera.push_back(closestPoint);
    aheadCamera.insert(aheadCamera.end(), routeCamera.begin() + closestSegment + 1, routeCamera.end());
}

DrawList buildMapLayer(MapSectionStore &store, const RiderPose &pose, const DisplayProfile &profile) {
    const SectionHeader *riderHeader = store.lookupHeader(pose.sectionIndex);
    if (riderHeader == nullptr) return {};
    SectionHeader riderSection = *riderHeader;
    enterBuildStage(BuildStage::READING);
    int scale = profile.scale;
    Viewport viewport(profile, pose.headingDegrees * GeoMath::MATH_PI / 180,
                      (profile.calculateRiderPixel().y - profile.calculateMapTop() - 4 * scale) / METERS_AHEAD);
    long startedAtMicros = readSteadyMicros();
    lastBuildReport.buildingMicros = 0;
    lastBuildReport.roadMicros = 0;
    lastBuildReport.wasTrimmed = false;
    std::vector<VisibleSection> visibleSections = findVisibleSections(store, riderSection, pose);

    // A deque: hundreds of shapes in one block would need more contiguous RAM than the ESP32 has free.
    std::deque<BuildingShape> buildingShapes;
    BuildingScratch buildingScratch;
    DrawList minorRoadCommands;
    DrawList majorRoadCommands;
    DrawList passedRouteCasingCommands;
    DrawList passedRouteCommands;
    DrawList routeCasingCommands;
    DrawList routeCommands;
    std::vector<std::vector<PixelPoint>> routePieces;
    std::vector<LabelCandidate> labelCandidates;
    std::vector<LocalPoint> localPoints;
    std::vector<Vector2> cameraPoints;

    for (const VisibleSection &visible : visibleSections) {
        SectionReader reader(*visible.section);
        const SectionIndex &index = visible.section->index;
        long buildingsStartedAtMicros = readSteadyMicros();
        // Runs of features whose first points are all out of range are skipped undecoded (the per-feature range
        // test below would drop each of them anyway).
        for (const FeatureBlock &block : index.buildings.blocks) {
            if (!areBuildingsShown) break;
            if (isBlockBeyond(block, visible, CULL_RADIUS_METERS)) continue;
            if (checkMemoryRunningLow()) break;
            reader.seek(block.startPosition);
            for (int featureIndex = 0; featureIndex < block.featureCount; featureIndex++) {
                // Checked within the run too: a dense run of 32 buildings overshot the limit by over 10 KB.
                if (featureIndex % BUILDINGS_PER_MEMORY_CHECK == BUILDINGS_PER_MEMORY_CHECK - 1 && checkMemoryRunningLow()) break;
                reader.readBuilding(localPoints);
                if (localPoints.empty()) continue;
                MetersOffset firstOffset = visible.calculateRiderRelative(localPoints.front());
                Vector2 firstCamera = viewport.convertToCamera(firstOffset.east, firstOffset.north);
                if (!viewport.isNearMapView(firstCamera, BUILDING_VIEW_MARGIN_METERS)) continue;
                if (!convertNearbyToCamera(localPoints, visible, viewport, CULL_RADIUS_METERS, cameraPoints)) continue;
                std::vector<Vector2> projected = projectCameraPoints(cameraPoints, viewport);
                if (!isLargeEnoughToDraw(projected, scale)) continue;
                BuildingShape shape;
                if (buildBuildingShape(projected, viewport, buildingScratch, shape)) buildingShapes.push_back(std::move(shape));
            }
        }
        reader.seek(index.buildings.endPosition);
        long roadsStartedAtMicros = readSteadyMicros();
        lastBuildReport.buildingMicros += roadsStartedAtMicros - buildingsStartedAtMicros;
        for (const FeatureBlock &block : index.roads.blocks) {
            if (isBlockBeyond(block, visible, CULL_RADIUS_METERS)) continue;
            if (checkMemoryRunningLow()) break;
            reader.seek(block.startPosition);
            for (int featureIndex = 0; featureIndex < block.featureCount; featureIndex++) {
                int roadClass = 0;
                reader.readRoad(roadClass, localPoints);
                if (!convertNearbyToCamera(localPoints, visible, viewport, CULL_RADIUS_METERS, cameraPoints)) continue;
                bool isMajor = roadClass == 0;
                int width = (isMajor ? 5 : 3) * scale;
                for (std::vector<PixelPoint> &piece :
                     clipLine(projectCameraPoints(cameraPoints, viewport), viewport, MAP_SUBPIXEL_BITS)) {
                    if (isMajor) {
                        majorRoadCommands.push_back(
                            makePolyline(std::move(piece), width, ESP32Palette::MAJOR_ROAD, MAP_SUBPIXEL_BITS));
                    } else {
                        minorRoadCommands.push_back(
                            makePolyline(std::move(piece), width, ESP32Palette::MINOR_ROAD, MAP_SUBPIXEL_BITS));
                    }
                }
            }
        }
        reader.seek(index.roads.endPosition);
        lastBuildReport.roadMicros += readSteadyMicros() - roadsStartedAtMicros;
        SectionLabel label;
        for (const FeatureBlock &block : index.labels.blocks) {
            if (isBlockBeyond(block, visible, LABEL_CULL_RADIUS_METERS)) continue;
            if (checkMemoryRunningLow()) break;
            reader.seek(block.startPosition);
            for (int featureIndex = 0; featureIndex < block.featureCount; featureIndex++) {
                if (!reader.readLabel(label)) continue;
                MetersOffset offset = visible.calculateRiderRelative(label.anchor);
                Vector2 center = viewport.projectOffset(offset.east, offset.north);
                if (!isLabelPlaceable(center, viewport)) continue;
                double squaredDistance = (center - Vector2{viewport.riderX, viewport.riderY}).calculateSquaredLength();
                labelCandidates.push_back({label, center, squaredDistance});
            }
        }
        reader.seek(index.labels.endPosition);
        reader.readRoute(localPoints);
        std::vector<Vector2> routeCamera;
        routeCamera.reserve(localPoints.size());
        for (const LocalPoint &point : localPoints) {
            MetersOffset offset = visible.calculateRiderRelative(point);
            routeCamera.push_back(viewport.convertToCamera(offset.east, offset.north));
        }
        std::vector<Vector2> passedCamera;
        std::vector<Vector2> aheadCamera;
        splitRouteAtRider(routeCamera, visible.section->header.index - pose.sectionIndex, passedCamera, aheadCamera);
        for (std::vector<PixelPoint> &piece :
             clipLine(projectCameraPoints(passedCamera, viewport), viewport, MAP_SUBPIXEL_BITS)) {
            routePieces.push_back(convertToWholePixels(piece, MAP_SUBPIXEL_BITS));
            passedRouteCasingCommands.push_back(
                makePolyline(piece, 9 * scale, ESP32Palette::PASSED_ROUTE_CASING, MAP_SUBPIXEL_BITS));
            passedRouteCommands.push_back(
                makePolyline(std::move(piece), 6 * scale, ESP32Palette::PASSED_ROUTE, MAP_SUBPIXEL_BITS));
        }
        for (std::vector<PixelPoint> &piece :
             clipLine(projectCameraPoints(aheadCamera, viewport), viewport, MAP_SUBPIXEL_BITS)) {
            routePieces.push_back(convertToWholePixels(piece, MAP_SUBPIXEL_BITS));
            routeCasingCommands.push_back(makePolyline(piece, 9 * scale, ESP32Palette::ROUTE_CASING, MAP_SUBPIXEL_BITS));
            routeCommands.push_back(makePolyline(std::move(piece), 6 * scale, ESP32Palette::ROUTE, MAP_SUBPIXEL_BITS));
        }
    }
    long labelsStartedAtMicros = readSteadyMicros();
    enterBuildStage(BuildStage::LABELS);
    DrawList labelCommands = buildLabels(labelCandidates, routePieces, viewport);
    lastBuildReport.sectionMicros = labelsStartedAtMicros - startedAtMicros;
    lastBuildReport.labelMicros = readSteadyMicros() - labelsStartedAtMicros;
    enterBuildStage(BuildStage::ASSEMBLING);
    // Far buildings first, so a nearer building's roof covers what it hides behind it.
    std::sort(buildingShapes.begin(), buildingShapes.end(), [](const BuildingShape &left, const BuildingShape &right) {
        return left.squaredDistanceFromCamera > right.squaredDistanceFromCamera;
    });
    DrawList commands;
    while (!buildingShapes.empty()) {
        BuildingShape &shape = buildingShapes.front();
        commands.push_back(makeFillPolygon(std::move(shape.walls), ESP32Palette::BUILDING_WALL, MAP_SUBPIXEL_BITS));
        if (!shape.roof.empty()) {
            commands.push_back(makeFillPolygon(std::move(shape.roof), ESP32Palette::BUILDING_ROOF, MAP_SUBPIXEL_BITS));
        }
        buildingShapes.pop_front();
    }
    appendCommands(commands, std::move(minorRoadCommands));
    appendCommands(commands, std::move(majorRoadCommands));
    // The passed part first, so where the two meet the route ahead is drawn over it.
    appendCommands(commands, std::move(passedRouteCasingCommands));
    appendCommands(commands, std::move(passedRouteCommands));
    appendCommands(commands, std::move(routeCasingCommands));
    appendCommands(commands, std::move(routeCommands));
    appendCommands(commands, std::move(labelCommands));
    enterBuildStage(BuildStage::FINISHING);
    return commands;
}

// Packet points are in the 128×160 layout's pixels; stretched to this screen (unchanged on the 1.8").
std::vector<Vector2> convertToVectors(const PointList &pixelPairs, const DisplayProfile &profile) {
    double scaleX = static_cast<double>(profile.width) / DisplayProfile::PACKET_WIDTH;
    double scaleY = static_cast<double>(profile.height) / DisplayProfile::PACKET_HEIGHT;
    std::vector<Vector2> vectors;
    for (const std::vector<int> &pair : pixelPairs) {
        if (pair.size() == 2) vectors.push_back({pair[0] * scaleX, pair[1] * scaleY});
    }
    return vectors;
}

DrawList buildPixelLayer(const NavFrame &frame, const DisplayProfile &profile) {
    Viewport viewport(profile, 0.0, 1.0);
    int scale = profile.scale;
    DrawList commands;
    if (frame.nearbyRoads) {
        for (const PointList &road : *frame.nearbyRoads) {
            for (std::vector<PixelPoint> &piece : clipLine(convertToVectors(road, profile), viewport)) {
                commands.push_back(makePolyline(std::move(piece), 3 * scale, ESP32Palette::MINOR_ROAD));
            }
        }
    }
    std::vector<std::vector<PixelPoint>> routePieces =
        clipLine(convertToVectors(frame.points ? *frame.points : PointList(), profile), viewport);
    for (const std::vector<PixelPoint> &piece : routePieces) commands.push_back(makePolyline(piece, 9 * scale, ESP32Palette::ROUTE_CASING));
    for (const std::vector<PixelPoint> &piece : routePieces) commands.push_back(makePolyline(piece, 6 * scale, ESP32Palette::ROUTE));
    return commands;
}

DrawList buildRiderPuck(const DisplayProfile &profile) {
    PixelPoint rider = profile.calculateRiderPixel();
    int scale = profile.scale;
    DrawList commands;
    commands.push_back(makeFillCircle(rider, RIDER_PUCK_RADIUS * scale, ESP32Palette::WHITE));
    commands.push_back(makeFillCircle(rider, 7 * scale, ESP32Palette::PUCK));
    commands.push_back(makeFillPolygon({{rider.x, rider.y - 5 * scale},
                                        {rider.x - 4 * scale, rider.y + 4 * scale},
                                        {rider.x, rider.y + 2 * scale},
                                        {rider.x + 4 * scale, rider.y + 4 * scale}},
                                       ESP32Palette::WHITE));
    return commands;
}

DrawList buildSpeedBubble(const NavFrame &frame, const DisplayProfile &profile) {
    PixelPoint center = calculateSpeedBubbleCenter(profile);
    DrawList commands;
    commands.push_back(makeFillCircle(center, SPEED_BUBBLE_RADIUS * profile.scale, ESP32Palette::BLACK));
    commands.push_back(makeText(std::to_string(frame.speedKmh), center, 8 * profile.scale, ESP32Palette::WHITE, 0));
    return commands;
}

DrawCommand buildLeftAlignedText(const std::string &text, double left, int centerY, int size, int color) {
    double centerX = left + estimateTextWidth(text, size) / 2;
    return makeText(text, {roundHalfAwayFromZero(centerX), centerY}, size, color, 0);
}

DrawList buildBanner(const NavFrame &frame, const DisplayProfile &profile) {
    int scale = profile.scale;
    int bannerHeight = profile.calculateBannerHeight();
    DrawList commands;
    if (frame.followingTurn) {
        // "Then ↰" tab hanging 14 px (at scale 1) below the banner.
        int tabTop = bannerHeight - 2 * scale;
        commands.push_back(makeFillRect(6 * scale, tabTop, 46 * scale, 16 * scale, ESP32Palette::THEN_TAB, 4 * scale));
        commands.push_back(makeText("Then", {22 * scale, tabTop + 9 * scale}, 8 * scale, ESP32Palette::WHITE, 0));
        commands.push_back(makeTurnIcon(*frame.followingTurn, {38 * scale, tabTop + 3 * scale}, 11 * scale));
    }
    commands.push_back(makeFillRect(2 * scale, 2 * scale, profile.width - 4 * scale, bannerHeight - 2 * scale,
                                    ESP32Palette::BANNER, 6 * scale));
    // Arrow and distance stacked in a column left of the street text, each with clear space around it: the arrow
    // (18 px at scale 1) above, the distance centred under it, both inside the banner's rounded edge.
    int turnColumnCenter = 20 * scale;
    int turnIconSize = 18 * scale;
    commands.push_back(makeTurnIcon(frame.turn, {turnColumnCenter - turnIconSize / 2, 4 * scale}, turnIconSize));
    commands.push_back(makeText(formatTurnDistance(frame.distanceToTurnMeters, frame.turn),
                                {turnColumnCenter, bannerHeight - 8 * scale}, 8 * scale, ESP32Palette::WHITE, 0));

    bool isArriving = frame.turn == TurnCode::FINISH;
    std::string caption = isArriving ? "Arrive at" : (frame.turn == TurnCode::STRAIGHT ? "continue on" : "towards");
    std::string headline = isArriving ? "destination" : (frame.street.empty() ? "the route" : frame.street);
    double textLeft = 36.0 * scale;
    double textWidth = (profile.width - 4 * scale) - textLeft;
    commands.push_back(buildLeftAlignedText(caption, textLeft, 11 * scale, 8 * scale, ESP32Palette::WHITE));
    int headlineSize = estimateTextWidth(headline, 12 * scale) <= textWidth ? 12 * scale : 8 * scale;
    int maxCharacters = static_cast<int>(textWidth / (6 * static_cast<double>(headlineSize) / 8));
    commands.push_back(buildLeftAlignedText(takeCharacters(headline, maxCharacters), textLeft, 26 * scale, headlineSize,
                                            ESP32Palette::WHITE));
    return commands;
}

// "82%"; empty when the phone has not said.
std::string formatBatteryText(const PhoneStatus &status) {
    if (status.batteryPercent < 0) return std::string();
    return std::to_string(status.batteryPercent) + "%";
}

// Green while charging, red at 20% and below, grey otherwise.
int pickBatteryColor(const PhoneStatus &status) {
    if (status.isCharging) return ESP32Palette::ETA_GREEN;
    return status.batteryPercent <= 20 ? ESP32Palette::DECLINE_RED : ESP32Palette::LIGHT_GREY;
}

// Text whose right end is `right`.
DrawCommand makeRightAlignedText(const std::string &text, int right, int centerY, int size, int color) {
    int width = static_cast<int>(estimateTextWidth(text, size)) + 2;
    return makeLeftAlignedText(text, right - width, centerY, width, size, color);
}

// The mobile-signal icon, four rising bars with their bottom left at (left, bottom). iOS gives apps no signal strength,
// so all four are drawn: white while the phone has mobile data, grey when it is offline (data off, or no signal).
void appendSignalBars(DrawList &commands, int left, int bottom, int scale, int color) {
    for (int bar = 0; bar < 4; bar++) {
        int barHeight = (2 + 2 * bar) * scale;
        commands.push_back(makeFillRect(left + bar * 3 * scale, bottom - barHeight, 2 * scale, barHeight, color, 0));
    }
}

// The phone's battery at the ETA strip's right end; at its left end the signal bars, grey when the phone is offline
// (no reroutes or new map sections then).
void appendEtaPhoneStatus(DrawList &commands, const PhoneStatus &status, const DisplayProfile &profile) {
    int scale = profile.scale;
    int rowY = profile.calculateMapBottom() + 6 * scale;
    std::string battery = formatBatteryText(status);
    if (!battery.empty()) {
        commands.push_back(makeRightAlignedText(battery, profile.width - 3 * scale, rowY, 6 * scale, pickBatteryColor(status)));
    }
    if (status.network == PhoneStatus::Network::CELLULAR || status.network == PhoneStatus::Network::NONE) {
        int color = status.network == PhoneStatus::Network::CELLULAR ? ESP32Palette::WHITE : ESP32Palette::GREY;
        appendSignalBars(commands, 3 * scale, rowY + 4 * scale, scale, color);
    }
}

DrawList buildEtaBar(const NavFrame &frame, bool uses24HourClock, const DisplayProfile &profile) {
    int scale = profile.scale;
    int barTop = profile.calculateMapBottom();
    int barHeight = profile.height - barTop;
    DrawList commands;
    commands.push_back(makeFillRect(0, barTop, profile.width, barHeight, ESP32Palette::BLACK, 0));
    int centerX = profile.width / 2;
    if (!frame.remainingSeconds) {
        // The packet's "HH:mm" clock, in the phone's 12/24-hour style (no time left = arriving now).
        std::string clockText = calculateArrivalTime(frame.time, 0, uses24HourClock);
        commands.push_back(makeText(clockText.empty() ? frame.time : clockText, {centerX, barTop + barHeight / 2},
                                    12 * scale, ESP32Palette::WHITE, 0));
        return commands;
    }
    int remainingSeconds = *frame.remainingSeconds;
    commands.push_back(makeText(formatDuration(remainingSeconds), {centerX, barTop + 6 * scale}, 10 * scale,
                                ESP32Palette::ETA_GREEN, 0));
    std::string details;
    if (frame.remainingMeters) details = formatDistance(*frame.remainingMeters);
    std::string arrival = calculateArrivalTime(frame.time, remainingSeconds, uses24HourClock);
    if (!arrival.empty()) details = details.empty() ? arrival : details + " - " + arrival;
    commands.push_back(makeText(details, {centerX, barTop + 16 * scale}, 8 * scale, ESP32Palette::GREY, 0));
    return commands;
}

// Kotlin's String.toIntOrNull: optional sign, then decimal digits only, within Int32 range.
bool parseIntStrictly(const std::string &text, int &number) {
    size_t position = 0;
    bool isNegative = false;
    if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
        isNegative = text[0] == '-';
        position = 1;
    }
    if (position >= text.size()) return false;
    int64_t magnitude = 0;
    for (; position < text.size(); position++) {
        if (text[position] < '0' || text[position] > '9') return false;
        magnitude = magnitude * 10 + (text[position] - '0');
        if (magnitude > 2147483648LL) return false;
    }
    int64_t value = isNegative ? -magnitude : magnitude;
    if (value > 2147483647LL) return false;
    number = static_cast<int>(value);
    return true;
}

}  // namespace

double estimateTextWidth(const std::string &text, int size) {
    return static_cast<double>(countCharacters(text) * 6 * size) / 8;
}

// The name, then shorter versions made by dropping whole trailing words, longest first, within `maxCharacters` and at
// least MIN_NAME_CHARACTERS long. A name whose first word is already too long is cut to `maxCharacters` as the only
// option. Empty words are skipped, as Swift's split does.
std::vector<std::string> listNameVariants(const std::string &name, int maxCharacters) {
    std::vector<std::string> words;
    size_t wordStart = 0;
    while (wordStart <= name.size()) {
        size_t wordEnd = name.find(' ', wordStart);
        if (wordEnd == std::string::npos) wordEnd = name.size();
        if (wordEnd > wordStart) words.push_back(name.substr(wordStart, wordEnd - wordStart));
        wordStart = wordEnd + 1;
    }
    int minimumLength = std::min(MIN_NAME_CHARACTERS, countCharacters(name));
    std::vector<std::string> variants;
    for (int wordCount = std::max<int>(1, static_cast<int>(words.size())); wordCount >= 1; wordCount--) {
        std::string variant;
        for (int wordIndex = 0; wordIndex < wordCount && wordIndex < static_cast<int>(words.size()); wordIndex++) {
            if (wordIndex > 0) variant += ' ';
            variant += words[wordIndex];
        }
        int variantLength = countCharacters(variant);
        if (variantLength <= maxCharacters && variantLength >= minimumLength) variants.push_back(variant);
    }
    if (!variants.empty()) return variants;
    std::string cut = takeCharacters(name, maxCharacters);
    if (countCharacters(cut) >= minimumLength) return {cut};
    return {};
}

std::string formatTurnDistance(int meters, TurnCode turn) {
    if (turn == TurnCode::FINISH && meters <= 10) return "Arrived";
    return formatDistance(meters);
}

std::string formatDistance(int meters) {
    if (meters < 1000) {
        int roundedMeters = meters < 100 ? (meters + 5) / 10 * 10 : (meters + 25) / 50 * 50;
        return std::to_string(roundedMeters) + " m";
    }
    int tenthsOfKm = (meters + 50) / 100;
    return std::to_string(tenthsOfKm / 10) + "." + std::to_string(tenthsOfKm % 10) + " km";
}

std::string formatDuration(int seconds) {
    int totalMinutes = std::max(1, (seconds + 30) / 60);
    if (totalMinutes < 60) return std::to_string(totalMinutes) + " min";
    int minutes = totalMinutes % 60;
    if (minutes == 0) return std::to_string(totalMinutes / 60) + " hr";
    return std::to_string(totalMinutes / 60) + " hr " + std::to_string(minutes) + " min";
}

// "13:05" (24-hour) or "1:05" (12-hour, no AM/PM); empty when there is no time (hour -1).
std::string formatClock(int hour, int minute, bool uses24HourClock) {
    if (hour < 0) return std::string();
    char clockText[24];
    if (uses24HourClock) {
        std::snprintf(clockText, sizeof(clockText), "%02d:%02d", hour, minute);
    } else {
        std::snprintf(clockText, sizeof(clockText), "%d:%02d", hour % 12 == 0 ? 12 : hour % 12, minute);
    }
    return clockText;
}

std::string calculateArrivalTime(const std::string &clock, int remainingSeconds, bool uses24HourClock) {
    // Swift's split drops empty pieces; compactMap drops non-numbers.
    std::vector<int> clockParts;
    size_t partStart = 0;
    while (partStart <= clock.size()) {
        size_t partEnd = clock.find(':', partStart);
        if (partEnd == std::string::npos) partEnd = clock.size();
        if (partEnd > partStart) {
            int number = 0;
            if (parseIntStrictly(clock.substr(partStart, partEnd - partStart), number)) clockParts.push_back(number);
        }
        partStart = partEnd + 1;
    }
    if (clockParts.size() != 2) return "";
    int arrivalMinutes = (clockParts[0] * 60 + clockParts[1] + (remainingSeconds + 30) / 60) % (24 * 60);
    return formatClock(arrivalMinutes / 60, arrivalMinutes % 60, uses24HourClock);
}

// Greedy word wrap into at most `maxLines` lines of `maxCharacters`; a word longer than a line is cut, and text that
// does not fit ends in "...".
std::vector<std::string> wrapText(const std::string &text, size_t maxCharacters, size_t maxLines) {
    std::vector<std::string> lines;
    std::string line;
    bool isCut = false;
    size_t position = 0;
    while (position < text.size()) {
        size_t wordEnd = std::min(text.find(' ', position), text.size());
        std::string word = text.substr(position, wordEnd - position).substr(0, maxCharacters);
        position = wordEnd + 1;
        if (word.empty()) continue;
        std::string candidate = line.empty() ? word : line + " " + word;
        if (candidate.size() <= maxCharacters) {
            line = candidate;
            continue;
        }
        lines.push_back(line);
        if (lines.size() == maxLines) {
            isCut = true;
            break;
        }
        line = word;
    }
    if (!isCut && !line.empty()) lines.push_back(line);
    if (isCut) {
        std::string &lastLine = lines.back();
        lastLine = lastLine.substr(0, maxCharacters > 3 ? maxCharacters - 3 : 0) + "...";
    }
    return lines;
}

// The notification screens, in scale-1 pixels: the banner covers the turn banner; the list has a header, rows and a
// bottom strip with a handle (swipe up there to close).
constexpr int LIST_HEADER_HEIGHT = 20;
constexpr int LIST_ROW_HEIGHT = 24;
constexpr int LIST_FOOTER_HEIGHT = 10;
// A swipe down that starts this close to the top opens the list.
constexpr int PULL_DOWN_EDGE = 24;
// The list header's tabs and close mark (scale-1 x): taps left of CALLS_TAB_LEFT pick Notifications, up to
// CLOSE_ZONE_LEFT pick Calls, beyond that close.
constexpr int CALLS_TAB_LEFT = 70;
constexpr int CLOSE_ZONE_LEFT = 100;
// The ringing screen's buttons (scale-1 y range) and the call detail's Call back button.
constexpr int RINGING_BUTTONS_TOP = 110;
constexpr int RINGING_BUTTONS_HEIGHT = 34;
constexpr int CALL_BACK_TOP = 80;
constexpr int CALL_BACK_HEIGHT = 26;

int calculateVisibleListRows(const DisplayProfile &profile) {
    return (profile.height / profile.scale - LIST_HEADER_HEIGHT - LIST_FOOTER_HEIGHT) / LIST_ROW_HEIGHT;
}


// "App - 12:05" (or "App - 12:05 PM"; just the app when iOS sent no date).
std::string formatNotificationSource(const PhoneNotification &notification, bool uses24HourClock) {
    std::string clockText = formatClock(notification.hour, notification.minute, uses24HourClock);
    return clockText.empty() ? std::string(notification.appName) : std::string(notification.appName) + " - " + clockText;
}

// "WhatsApp call" for another app's call, else "Incoming call".
std::string formatCallTitle(const CallRecord &call) {
    return call.appName[0] != '\0' ? std::string(call.appName) + " call" : std::string("Incoming call");
}

// "Missed call - 12:05 PM", "Missed WhatsApp call - 12:05 PM", "Incoming call", "Ringing".
std::string formatCallSummary(const CallRecord &call, bool uses24HourClock) {
    std::string appText = call.appName[0] != '\0' ? std::string(call.appName) + " " : std::string();
    std::string kindText = call.kind == CallRecord::Kind::MISSED   ? "Missed " + appText + "call"
                           : call.kind == CallRecord::Kind::RINGING ? "Ringing"
                           : call.kind == CallRecord::Kind::ACTIVE  ? "On " + appText + "call"
                                                                    : appText.empty() ? std::string("Incoming call")
                                                                                      : appText + "call";
    std::string clockText = formatClock(call.hour, call.minute, uses24HourClock);
    return clockText.empty() ? kindText : kindText + " - " + clockText;
}

// The pull-down screen's header: the two tabs (the open one white and underlined) and the close mark.
DrawList buildListHeader(NotificationCenter::ListTab openTab, const DisplayProfile &profile) {
    int scale = profile.scale;
    bool isCallsOpen = openTab == NotificationCenter::ListTab::CALLS;
    DrawList commands;
    commands.push_back(makeFillRect(0, 0, profile.width, LIST_HEADER_HEIGHT * scale, ESP32Palette::NOTIFICATION_CARD, 0));
    int notificationsLeft = 8 * scale;
    int callsLeft = CALLS_TAB_LEFT * scale;
    commands.push_back(makeLeftAlignedText("Notifications", notificationsLeft, 10 * scale, callsLeft - notificationsLeft - 4 * scale,
                                           7 * scale, isCallsOpen ? ESP32Palette::GREY : ESP32Palette::WHITE));
    commands.push_back(makeLeftAlignedText("Calls", callsLeft, 10 * scale, (CLOSE_ZONE_LEFT - CALLS_TAB_LEFT - 4) * scale,
                                           7 * scale, isCallsOpen ? ESP32Palette::WHITE : ESP32Palette::GREY));
    int underlineLeft = isCallsOpen ? callsLeft : notificationsLeft;
    int underlineWidth = isCallsOpen ? 22 * scale : 56 * scale;
    commands.push_back(makeFillRect(underlineLeft, (LIST_HEADER_HEIGHT - 2) * scale, underlineWidth, scale,
                                    ESP32Palette::WHITE, 0));
    commands.push_back(makeText("X", {profile.width - 10 * scale, 10 * scale}, 7 * scale, ESP32Palette::GREY, 0));
    return commands;
}

// Text lines are counted at 5 px per character at size 8 (about the real average; the font shrinks if a line is
// wider than the room it is given).
size_t calculateLineCharacters(int width, int size) { return static_cast<size_t>(width / (5.0 * size / 8)); }

std::string fitOneLine(const std::string &text, int width, int size) {
    std::vector<std::string> lines = wrapText(text, calculateLineCharacters(width, size), 1);
    return lines.empty() ? std::string() : lines.front();
}

DrawList buildNotificationBanner(const PhoneNotification &notification, bool uses24HourClock, const DisplayProfile &profile) {
    int scale = profile.scale;
    int left = 2 * scale;
    int width = profile.width - 2 * left;
    int textLeft = left + 6 * scale;
    int textWidth = width - 12 * scale;
    DrawList commands;
    commands.push_back(makeFillRect(left, left, width, profile.calculateBannerHeight() - left,
                                    ESP32Palette::NOTIFICATION_BANNER, 6 * scale));
    commands.push_back(makeLeftAlignedText(fitOneLine(formatNotificationSource(notification, uses24HourClock), textWidth,
                                                      6 * scale),
                                           textLeft, 10 * scale, textWidth, 6 * scale, ESP32Palette::LIGHT_GREY));
    std::string title = notification.title[0] != '\0' ? notification.title : notification.message;
    commands.push_back(makeLeftAlignedText(fitOneLine(title, textWidth, 8 * scale), textLeft, 21 * scale, textWidth,
                                           8 * scale, ESP32Palette::WHITE));
    if (notification.title[0] != '\0') {
        commands.push_back(makeLeftAlignedText(fitOneLine(notification.message, textWidth, 6 * scale), textLeft,
                                               31 * scale, textWidth, 6 * scale, ESP32Palette::LIGHT_GREY));
    }
    return commands;
}

DrawList buildNotificationList(const NotificationCenter &center, bool uses24HourClock, const DisplayProfile &profile) {
    int scale = profile.scale;
    int textLeft = 8 * scale;
    int textWidth = profile.width - 16 * scale;
    DrawList commands = buildListHeader(NotificationCenter::ListTab::NOTIFICATIONS, profile);
    if (center.countNotifications() == 0) {
        commands.push_back(makeText("No notifications", {profile.width / 2, profile.height / 2}, 7 * scale,
                                    ESP32Palette::GREY, 0));
    }
    int visibleRows = calculateVisibleListRows(profile);
    for (int row = 0; row < visibleRows; row++) {
        size_t index = static_cast<size_t>(center.firstListRow() + row);
        if (index >= center.countNotifications()) break;
        const PhoneNotification &notification = center.lookupNotification(index);
        int rowTop = (LIST_HEADER_HEIGHT + row * LIST_ROW_HEIGHT) * scale;
        commands.push_back(makeLeftAlignedText(
            fitOneLine(formatNotificationSource(notification, uses24HourClock), textWidth, 6 * scale), textLeft,
            rowTop + 7 * scale, textWidth, 6 * scale, ESP32Palette::GREY));
        std::string summary = notification.title;
        if (notification.message[0] != '\0') summary = summary.empty() ? notification.message : summary + ": " + notification.message;
        commands.push_back(makeLeftAlignedText(fitOneLine(summary, textWidth, 7 * scale), textLeft, rowTop + 16 * scale,
                                               textWidth, 7 * scale, ESP32Palette::WHITE));
        commands.push_back(makeFillRect(textLeft, rowTop + LIST_ROW_HEIGHT * scale - 1, textWidth, 1, ESP32Palette::DIVIDER, 0));
    }
    int footerTop = profile.height - LIST_FOOTER_HEIGHT * scale;
    std::string more;
    size_t shownThrough = static_cast<size_t>(center.firstListRow() + visibleRows);
    if (center.countNotifications() > shownThrough) more = "+" + std::to_string(center.countNotifications() - shownThrough) + " more";
    if (!more.empty()) {
        commands.push_back(makeText(more, {profile.width - 24 * scale, footerTop + 5 * scale}, 6 * scale, ESP32Palette::GREY, 0));
    }
    commands.push_back(makeFillRect(profile.width / 2 - 16 * scale, footerTop + 4 * scale, 32 * scale, 2 * scale,
                                    ESP32Palette::GREY, scale));
    if (center.countNotifications() > 0) {
        commands.push_back(makeText("Clear all", {24 * scale, footerTop + 5 * scale}, 6 * scale, ESP32Palette::WHITE, 0));
    }
    return commands;
}

DrawList buildNotificationDetail(const PhoneNotification &notification, bool uses24HourClock, const DisplayProfile &profile) {
    int scale = profile.scale;
    int textLeft = 8 * scale;
    int textWidth = profile.width - 16 * scale;
    DrawList commands;
    commands.push_back(makeFillRect(0, 0, profile.width, LIST_HEADER_HEIGHT * scale, ESP32Palette::NOTIFICATION_CARD, 0));
    commands.push_back(makeLeftAlignedText(fitOneLine(formatNotificationSource(notification, uses24HourClock), textWidth,
                                                      7 * scale),
                                           textLeft, 10 * scale, textWidth, 7 * scale, ESP32Palette::LIGHT_GREY));
    int y = (LIST_HEADER_HEIGHT + 10) * scale;
    for (const std::string &line : wrapText(notification.title, calculateLineCharacters(textWidth, 8 * scale), 2)) {
        commands.push_back(makeLeftAlignedText(line, textLeft, y, textWidth, 8 * scale, ESP32Palette::WHITE));
        y += 12 * scale;
    }
    y += 3 * scale;
    int footerTop = profile.height - 14 * scale;
    int lineStep = 10 * scale;
    size_t maxLines = static_cast<size_t>(std::max(1, (footerTop - y) / lineStep));
    for (const std::string &line : wrapText(notification.message, calculateLineCharacters(textWidth, 7 * scale), maxLines)) {
        commands.push_back(makeLeftAlignedText(line, textLeft, y, textWidth, 7 * scale, ESP32Palette::LIGHT_GREY));
        y += lineStep;
    }
    commands.push_back(makeText("Tap to close - swipe sideways to clear", {profile.width / 2, profile.height - 7 * scale},
                                6 * scale, ESP32Palette::GREY, 0));
    return commands;
}

// The Calls tab: the last few calls the board saw, newest first (iOS gives accessories no call history).
DrawList buildCallList(const CallLog &callLog, bool uses24HourClock, const DisplayProfile &profile) {
    int scale = profile.scale;
    int textLeft = 8 * scale;
    int textWidth = profile.width - 16 * scale;
    DrawList commands = buildListHeader(NotificationCenter::ListTab::CALLS, profile);
    if (callLog.countCalls() == 0) {
        commands.push_back(makeText("No calls yet", {profile.width / 2, profile.height / 2 - 6 * scale}, 7 * scale,
                                    ESP32Palette::GREY, 0));
        commands.push_back(makeText("Calls show here while the phone is connected",
                                    {profile.width / 2, profile.height / 2 + 6 * scale}, 5 * scale, ESP32Palette::GREY, 0));
    }
    int visibleRows = calculateVisibleListRows(profile);
    for (size_t index = 0; index < callLog.countCalls() && static_cast<int>(index) < visibleRows; index++) {
        const CallRecord &call = callLog.lookupCall(index);
        int rowTop = (LIST_HEADER_HEIGHT + static_cast<int>(index) * LIST_ROW_HEIGHT) * scale;
        bool isMissed = call.kind == CallRecord::Kind::MISSED;
        commands.push_back(makeLeftAlignedText(fitOneLine(formatCallSummary(call, uses24HourClock), textWidth, 6 * scale),
                                               textLeft, rowTop + 7 * scale, textWidth, 6 * scale,
                                               isMissed ? ESP32Palette::MISSED_CALL : ESP32Palette::GREY));
        commands.push_back(makeLeftAlignedText(fitOneLine(call.caller, textWidth, 7 * scale), textLeft, rowTop + 16 * scale,
                                               textWidth, 7 * scale, ESP32Palette::WHITE));
        commands.push_back(makeFillRect(textLeft, rowTop + LIST_ROW_HEIGHT * scale - 1, textWidth, 1, ESP32Palette::DIVIDER, 0));
    }
    int footerTop = profile.height - LIST_FOOTER_HEIGHT * scale;
    commands.push_back(makeFillRect(profile.width / 2 - 16 * scale, footerTop + 4 * scale, 32 * scale, 2 * scale,
                                    ESP32Palette::GREY, scale));
    if (callLog.countCalls() > 0) {
        commands.push_back(makeText("Clear all", {24 * scale, footerTop + 5 * scale}, 6 * scale, ESP32Palette::WHITE, 0));
    }
    return commands;
}

// One call from the Calls tab, with iOS's call-back button when the phone offers one.
DrawList buildCallDetail(const CallRecord &call, bool uses24HourClock, const DisplayProfile &profile) {
    int scale = profile.scale;
    int textLeft = 8 * scale;
    int textWidth = profile.width - 16 * scale;
    DrawList commands;
    commands.push_back(makeFillRect(0, 0, profile.width, LIST_HEADER_HEIGHT * scale, ESP32Palette::NOTIFICATION_CARD, 0));
    commands.push_back(makeLeftAlignedText(formatCallSummary(call, uses24HourClock), textLeft, 10 * scale, textWidth, 7 * scale,
                                           call.kind == CallRecord::Kind::MISSED ? ESP32Palette::MISSED_CALL
                                                                                : ESP32Palette::LIGHT_GREY));
    int y = (LIST_HEADER_HEIGHT + 14) * scale;
    for (const std::string &line : wrapText(call.caller, calculateLineCharacters(textWidth, 9 * scale), 2)) {
        commands.push_back(makeLeftAlignedText(line, textLeft, y, textWidth, 9 * scale, ESP32Palette::WHITE));
        y += 14 * scale;
    }
    if (call.hasPositiveAction()) {
        commands.push_back(makeFillRect(textLeft, CALL_BACK_TOP * scale, textWidth, CALL_BACK_HEIGHT * scale,
                                        ESP32Palette::ANSWER_GREEN, 6 * scale));
        commands.push_back(makeText(call.positiveLabel, {profile.width / 2, (CALL_BACK_TOP + CALL_BACK_HEIGHT / 2) * scale},
                                    8 * scale, ESP32Palette::WHITE, 0));
    } else {
        // iOS offers buttons only while the notification is on the phone, and not every call gets a call-back one.
        commands.push_back(makeText("No call back from the board", {profile.width / 2, (CALL_BACK_TOP + 6) * scale},
                                    6 * scale, ESP32Palette::GREY, 0));
        commands.push_back(makeText("for this call: iOS does not offer it", {profile.width / 2, (CALL_BACK_TOP + 16) * scale},
                                    6 * scale, ESP32Palette::GREY, 0));
    }
    commands.push_back(makeText("Tap to go back", {profile.width / 2, profile.height - 7 * scale}, 6 * scale,
                                ESP32Palette::GREY, 0));
    return commands;
}

// A call ringing on the phone: who, and iOS's own buttons (Decline left, Answer right; one fills the row).
DrawList buildRingingScreen(const CallRecord &call, const DisplayProfile &profile) {
    int scale = profile.scale;
    int centerX = profile.width / 2;
    int textWidth = profile.width - 16 * scale;
    DrawList commands;
    commands.push_back(makeFillRect(0, 0, profile.width, profile.height, ESP32Palette::NOTIFICATION_CARD, 0));
    commands.push_back(makeText(formatCallTitle(call), {centerX, 30 * scale}, 7 * scale, ESP32Palette::LIGHT_GREY, 0));
    int y = 52 * scale;
    for (const std::string &line : wrapText(call.caller, calculateLineCharacters(textWidth, 10 * scale), 2)) {
        commands.push_back(makeText(line, {centerX, y}, 10 * scale, ESP32Palette::WHITE, 0));
        y += 16 * scale;
    }
    int buttonsTop = RINGING_BUTTONS_TOP * scale;
    int buttonsHeight = RINGING_BUTTONS_HEIGHT * scale;
    int gap = 8 * scale;
    bool hasBoth = call.hasPositiveAction() && call.hasNegativeAction();
    int buttonWidth = hasBoth ? (profile.width - 3 * gap) / 2 : profile.width - 2 * gap;
    int nextLeft = gap;
    if (call.hasNegativeAction()) {
        commands.push_back(makeFillRect(nextLeft, buttonsTop, buttonWidth, buttonsHeight, ESP32Palette::DECLINE_RED, 8 * scale));
        commands.push_back(makeText(call.negativeLabel, {nextLeft + buttonWidth / 2, buttonsTop + buttonsHeight / 2},
                                    8 * scale, ESP32Palette::WHITE, 0));
        nextLeft += buttonWidth + gap;
    }
    if (call.hasPositiveAction()) {
        commands.push_back(makeFillRect(nextLeft, buttonsTop, buttonWidth, buttonsHeight, ESP32Palette::ANSWER_GREEN, 8 * scale));
        commands.push_back(makeText(call.positiveLabel, {nextLeft + buttonWidth / 2, buttonsTop + buttonsHeight / 2},
                                    8 * scale, ESP32Palette::WHITE, 0));
    }
    commands.push_back(makeText("Swipe sideways to hide", {centerX, profile.height - 7 * scale}, 5 * scale,
                                ESP32Palette::GREY, 0));
    return commands;
}

// The active-call bar (scale-1): taller than the ETA strip it covers, so its button is easy to hit on a bike; the
// button sits at its right end.
constexpr int ACTIVE_CALL_BAR_HEIGHT = 32;
constexpr int ACTIVE_CALL_BUTTON_WIDTH = 46;

// A call going on: a bar along the bottom (the map and turn banner stay visible) with the caller, the call's time
// and iOS's button (End), or where to end it when iOS offers none.
DrawList buildActiveCallBar(const CallRecord &call, double nowSeconds, const DisplayProfile &profile) {
    int scale = profile.scale;
    int barHeight = ACTIVE_CALL_BAR_HEIGHT * scale;
    int barTop = profile.height - barHeight;
    int textLeft = 6 * scale;
    bool hasButton = call.hasNegativeAction() || call.hasPositiveAction();
    int buttonWidth = ACTIVE_CALL_BUTTON_WIDTH * scale;
    int textWidth = profile.width - textLeft - (hasButton ? buttonWidth + 8 * scale : 6 * scale);
    DrawList commands;
    commands.push_back(makeFillRect(0, barTop, profile.width, barHeight, ESP32Palette::NOTIFICATION_CARD, 0));
    int elapsedSeconds = std::max(0, static_cast<int>(nowSeconds - call.activeSinceSeconds));
    char timerText[16];
    std::snprintf(timerText, sizeof(timerText), "%d:%02d", elapsedSeconds / 60, elapsedSeconds % 60);
    commands.push_back(makeLeftAlignedText(fitOneLine(call.caller, textWidth, 8 * scale), textLeft, barTop + 10 * scale,
                                           textWidth, 8 * scale, ESP32Palette::WHITE));
    // The timer first: a long app name is what gets cut ("0:42 WhatsApp Busi...").
    std::string appText = call.appName[0] != '\0' ? std::string(" ") + call.appName : std::string(" on call");
    std::string detail = timerText + appText + (hasButton ? "" : " - end it on the phone");
    commands.push_back(makeLeftAlignedText(fitOneLine(detail, textWidth, 7 * scale), textLeft, barTop + 22 * scale, textWidth,
                                           7 * scale, ESP32Palette::ANSWER_GREEN));
    if (hasButton) {
        const char *label = call.hasNegativeAction() ? call.negativeLabel : call.positiveLabel;
        int buttonLeft = profile.width - buttonWidth - 4 * scale;
        commands.push_back(makeFillRect(buttonLeft, barTop + 4 * scale, buttonWidth, barHeight - 8 * scale,
                                        ESP32Palette::DECLINE_RED, 8 * scale));
        commands.push_back(makeText(label, {buttonLeft + buttonWidth / 2, barTop + barHeight / 2}, 8 * scale,
                                    ESP32Palette::WHITE, 0));
    }
    return commands;
}

// Music buttons: previous, play/pause, next. Their drawn half-size and, in the navigation bar, their width (scale-1).
constexpr uint8_t MEDIA_BUTTON_COMMANDS[] = {AmsId::COMMAND_PREVIOUS_TRACK, AmsId::COMMAND_TOGGLE_PLAY_PAUSE,
                                             AmsId::COMMAND_NEXT_TRACK};
constexpr int MEDIA_BAR_BUTTONS_LEFT = 54;
constexpr int MEDIA_BAR_BUTTON_WIDTH = 22;
// The home screen's music card (scale-1): its top, height and the centre line of its buttons.
constexpr int MEDIA_CARD_TOP = 84;
constexpr int MEDIA_CARD_HEIGHT = 58;
constexpr int MEDIA_CARD_BUTTONS_Y = 125;

// One music button's icon, drawn from triangles and bars; grey when the playing app does not offer it.
void appendMediaIcon(DrawList &commands, uint8_t commandId, bool isPlaying, PixelPoint center, int halfSize, bool isEnabled) {
    int color = isEnabled ? ESP32Palette::WHITE : ESP32Palette::DIVIDER;
    int x = center.x;
    int y = center.y;
    int half = halfSize;
    if (commandId == AmsId::COMMAND_TOGGLE_PLAY_PAUSE && isPlaying) {
        int barWidth = std::max(2, half * 2 / 3);
        commands.push_back(makeFillRect(x - half + 1, y - half, barWidth, 2 * half, color, 0));
        commands.push_back(makeFillRect(x + half - barWidth - 1, y - half, barWidth, 2 * half, color, 0));
        return;
    }
    if (commandId == AmsId::COMMAND_TOGGLE_PLAY_PAUSE) {
        commands.push_back(makeFillPolygon({{static_cast<int16_t>(x - half * 3 / 4), static_cast<int16_t>(y - half)},
                                            {static_cast<int16_t>(x + half), static_cast<int16_t>(y)},
                                            {static_cast<int16_t>(x - half * 3 / 4), static_cast<int16_t>(y + half)}},
                                           color));
        return;
    }
    // Next: a triangle pointing right and a bar after it; previous is its mirror image.
    int direction = commandId == AmsId::COMMAND_NEXT_TRACK ? 1 : -1;
    int barWidth = std::max(2, half / 3);
    int tipX = x + direction * (half - barWidth);
    commands.push_back(makeFillPolygon({{static_cast<int16_t>(x - direction * half), static_cast<int16_t>(y - half)},
                                        {static_cast<int16_t>(tipX), static_cast<int16_t>(y)},
                                        {static_cast<int16_t>(x - direction * half), static_cast<int16_t>(y + half)}},
                                       color));
    int barLeft = direction > 0 ? tipX : x - half;
    commands.push_back(makeFillRect(barLeft, y - half, barWidth, 2 * half, color, 0));
}

// "Artist - Spotify", or whichever of the two is known.
std::string formatMediaSource(const MediaPlayer &player) {
    if (player.trackArtist().empty()) return player.appName();
    if (player.appName().empty()) return player.trackArtist();
    return player.trackArtist() + " - " + player.appName();
}

// During navigation: the playing track and its buttons, over the ETA strip, for a few seconds after a new track, or
// shown and hidden by a tap in the middle of the map.
DrawList buildMediaBar(const MediaPlayer &player, const DisplayProfile &profile) {
    int scale = profile.scale;
    int barHeight = ACTIVE_CALL_BAR_HEIGHT * scale;
    int barTop = profile.height - barHeight;
    int textLeft = 6 * scale;
    int textWidth = (MEDIA_BAR_BUTTONS_LEFT - 8) * scale;
    DrawList commands;
    commands.push_back(makeFillRect(0, barTop, profile.width, barHeight, ESP32Palette::NOTIFICATION_CARD, 0));
    commands.push_back(makeLeftAlignedText(fitOneLine(player.trackTitle(), textWidth, 7 * scale), textLeft,
                                           barTop + 10 * scale, textWidth, 7 * scale, ESP32Palette::WHITE));
    commands.push_back(makeLeftAlignedText(fitOneLine(formatMediaSource(player), textWidth, 6 * scale), textLeft,
                                           barTop + 22 * scale, textWidth, 6 * scale, ESP32Palette::LIGHT_GREY));
    for (int index = 0; index < 3; index++) {
        int centerX = (MEDIA_BAR_BUTTONS_LEFT + MEDIA_BAR_BUTTON_WIDTH * index + MEDIA_BAR_BUTTON_WIDTH / 2) * scale;
        uint8_t commandId = MEDIA_BUTTON_COMMANDS[index];
        appendMediaIcon(commands, commandId, player.isPlaying(), {static_cast<int16_t>(centerX),
                        static_cast<int16_t>(barTop + barHeight / 2)}, 6 * scale, player.isCommandAvailable(commandId));
    }
    return commands;
}

// The home screen's music card: track, artist and app, progress, and big buttons.
DrawList buildMediaCard(const MediaPlayer &player, double nowSeconds, const DisplayProfile &profile) {
    int scale = profile.scale;
    int left = 4 * scale;
    int width = profile.width - 2 * left;
    int top = MEDIA_CARD_TOP * scale;
    int textLeft = left + 6 * scale;
    int textWidth = width - 12 * scale;
    DrawList commands;
    commands.push_back(makeFillRect(left, top, width, MEDIA_CARD_HEIGHT * scale, ESP32Palette::NOTIFICATION_CARD, 6 * scale));
    commands.push_back(makeLeftAlignedText(fitOneLine(player.trackTitle(), textWidth, 8 * scale), textLeft, top + 9 * scale,
                                           textWidth, 8 * scale, ESP32Palette::WHITE));
    commands.push_back(makeLeftAlignedText(fitOneLine(formatMediaSource(player), textWidth, 6 * scale), textLeft,
                                           top + 19 * scale, textWidth, 6 * scale, ESP32Palette::LIGHT_GREY));
    if (player.durationSeconds() > 0) {
        int progressTop = top + 26 * scale;
        int progressWidth = static_cast<int>(textWidth * player.calculateElapsedSeconds(nowSeconds) / player.durationSeconds());
        commands.push_back(makeFillRect(textLeft, progressTop, textWidth, scale * 2, ESP32Palette::DIVIDER, 0));
        commands.push_back(makeFillRect(textLeft, progressTop, progressWidth, scale * 2, ESP32Palette::ETA_GREEN, 0));
    }
    for (int index = 0; index < 3; index++) {
        int centerX = profile.width * (2 * index + 1) / 6;
        uint8_t commandId = MEDIA_BUTTON_COMMANDS[index];
        appendMediaIcon(commands, commandId, player.isPlaying(),
                        {static_cast<int16_t>(centerX), static_cast<int16_t>(MEDIA_CARD_BUTTONS_Y * scale)}, 9 * scale,
                        player.isCommandAvailable(commandId));
    }
    return commands;
}

// The home screen's top line: the phone's network on the left, its battery on the right.
DrawList buildPhoneStatusRow(const PhoneStatus &status, const DisplayProfile &profile) {
    int scale = profile.scale;
    int rowY = 8 * scale;
    DrawList commands;
    if (status.network == PhoneStatus::Network::WIFI) {
        commands.push_back(makeLeftAlignedText("Wi-Fi", 6 * scale, rowY, profile.width / 2, 7 * scale, ESP32Palette::LIGHT_GREY));
    } else if (status.network != PhoneStatus::Network::UNKNOWN) {
        // White bars and the network's generation with mobile data; only grey bars without it (calls still work).
        bool hasData = status.network == PhoneStatus::Network::CELLULAR;
        appendSignalBars(commands, 6 * scale, rowY + 4 * scale, scale, hasData ? ESP32Palette::WHITE : ESP32Palette::GREY);
        if (hasData) {
            commands.push_back(makeLeftAlignedText(status.formatRadio(), 19 * scale, rowY, profile.width / 3, 7 * scale,
                                                   ESP32Palette::WHITE));
        }
    }
    std::string battery = formatBatteryText(status);
    if (battery.empty()) return commands;
    // A battery outline filled to the level, and the percentage before it.
    int iconWidth = 13 * scale;
    int iconHeight = 6 * scale;
    int iconLeft = profile.width - 6 * scale - iconWidth - scale;
    int iconTop = rowY - iconHeight / 2;
    int color = pickBatteryColor(status);
    commands.push_back(makeFillRect(iconLeft, iconTop, iconWidth, iconHeight, ESP32Palette::LIGHT_GREY, scale));
    commands.push_back(makeFillRect(iconLeft + iconWidth, iconTop + iconHeight / 4, scale, iconHeight / 2,
                                    ESP32Palette::LIGHT_GREY, 0));
    commands.push_back(makeFillRect(iconLeft + scale, iconTop + scale, iconWidth - 2 * scale, iconHeight - 2 * scale,
                                    ESP32Palette::BLACK, 0));
    int levelWidth = std::max(scale, (iconWidth - 2 * scale) * status.batteryPercent / 100);
    commands.push_back(makeFillRect(iconLeft + scale, iconTop + scale, levelWidth, iconHeight - 2 * scale, color, 0));
    std::string batteryText = status.isCharging ? battery + " +" : battery;
    commands.push_back(makeRightAlignedText(batteryText, iconLeft - 3 * scale, rowY, 7 * scale, color));
    return commands;
}

// The recent destinations, opened by a tap on the home screen: a tap on a row starts the route to it.
DrawList buildRecentPlacesList(const RecentPlaces &recentPlaces, bool isPhoneConnected, const DisplayProfile &profile) {
    int scale = profile.scale;
    int textLeft = 8 * scale;
    int textWidth = profile.width - 16 * scale;
    DrawList commands;
    commands.push_back(makeFillRect(0, 0, profile.width, LIST_HEADER_HEIGHT * scale, ESP32Palette::NOTIFICATION_CARD, 0));
    commands.push_back(makeLeftAlignedText("Recent places", textLeft, 10 * scale, textWidth, 7 * scale, ESP32Palette::WHITE));
    commands.push_back(makeText("X", {profile.width - 10 * scale, 10 * scale}, 7 * scale, ESP32Palette::GREY, 0));
    const std::vector<RecentPlaces::Place> &places = recentPlaces.listPlaces();
    if (!isPhoneConnected || places.empty()) {
        int centerY = profile.height / 2;
        commands.push_back(makeText(isPhoneConnected ? "No recent places" : "Phone not connected",
                                    {profile.width / 2, centerY}, 7 * scale, ESP32Palette::GREY, 0));
        commands.push_back(makeText(isPhoneConnected ? "Search one in the app" : "Open NavCompanion on the phone",
                                    {profile.width / 2, centerY + 12 * scale}, 6 * scale, ESP32Palette::GREY, 0));
        return commands;
    }
    for (size_t row = 0; row < places.size(); row++) {
        int rowTop = (LIST_HEADER_HEIGHT + static_cast<int>(row) * LIST_ROW_HEIGHT) * scale;
        commands.push_back(makeLeftAlignedText(fitOneLine(places[row].title, textWidth, 8 * scale), textLeft,
                                               rowTop + 8 * scale, textWidth, 8 * scale, ESP32Palette::WHITE));
        commands.push_back(makeLeftAlignedText(fitOneLine(places[row].subtitle, textWidth, 6 * scale), textLeft,
                                               rowTop + 17 * scale, textWidth, 6 * scale, ESP32Palette::GREY));
        commands.push_back(makeFillRect(textLeft, rowTop + LIST_ROW_HEIGHT * scale - 1, textWidth, 1, ESP32Palette::DIVIDER, 0));
    }
    return commands;
}

// While an update is written: only its progress (the map and notifications wait).
DrawList buildFirmwareUpdateScreen(const FirmwareUpdateView &update, const DisplayProfile &profile) {
    int scale = profile.scale;
    int centerX = profile.width / 2;
    int barWidth = profile.width - 40 * scale;
    int barTop = 92 * scale;
    DrawList commands;
    commands.push_back(makeText(update.isRestarting ? "Update done" : "Updating firmware", {centerX, 52 * scale}, 9 * scale,
                                ESP32Palette::WHITE, 0));
    commands.push_back(makeText(update.isRestarting ? "Restarting..." : std::to_string(update.percent) + "%",
                                {centerX, 74 * scale}, 12 * scale, ESP32Palette::ETA_GREEN, 0));
    commands.push_back(makeFillRect(20 * scale, barTop, barWidth, 4 * scale, ESP32Palette::DIVIDER, 2 * scale));
    commands.push_back(makeFillRect(20 * scale, barTop, barWidth * update.percent / 100, 4 * scale, ESP32Palette::ETA_GREEN,
                                    2 * scale));
    commands.push_back(makeText("Keep the phone close", {centerX, 110 * scale}, 7 * scale, ESP32Palette::GREY, 0));
    commands.push_back(makeText("and the app open", {centerX, 120 * scale}, 7 * scale, ESP32Palette::GREY, 0));
    return commands;
}

DrawList buildHomeScreen(const ESP32Core &core, double nowSeconds, const DisplayProfile &profile) {
    static const char *const WEEKDAY_NAMES[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const MONTH_NAMES[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int scale = profile.scale;
    int centerX = profile.width / 2;
    int clockY = 50 * scale;
    int clockSize = HOME_CLOCK_SIZE * scale;
    DrawList commands;
    std::optional<LocalTime> localTime = core.calculateLocalTime(nowSeconds);
    if (!localTime) {
        commands.push_back(makeText("--:--", {centerX, clockY}, clockSize, ESP32Palette::GREY, 0));
        commands.push_back(makeText(core.isPhoneConnected ? "Getting the time from the phone" : "Connect the phone for the time",
                                    {centerX, clockY + 24 * scale}, 6 * scale,
                                    ESP32Palette::GREY, 0));
    } else {
        std::string clockText = formatClock(localTime->hour, localTime->minute, core.uses24HourClock());
        commands.push_back(makeText(clockText, {centerX, clockY}, clockSize, ESP32Palette::WHITE, 0));
        char dateText[24];
        std::snprintf(dateText, sizeof(dateText), "%s, %d %s", WEEKDAY_NAMES[localTime->weekday], localTime->day,
                      MONTH_NAMES[localTime->month]);
        commands.push_back(makeText(dateText, {centerX, clockY + 24 * scale}, 8 * scale, ESP32Palette::WHITE, 0));
    }
    if (core.phoneStatus) appendCommands(commands, buildPhoneStatusRow(*core.phoneStatus, profile));
    if (core.mediaPlayer.hasTrack()) appendCommands(commands, buildMediaCard(core.mediaPlayer, nowSeconds, profile));
    bool isConnected = core.isPhoneConnected;
    std::string routeProgress = core.recentPlaces.describeProgress(nowSeconds);
    if (!routeProgress.empty()) {
        int textWidth = profile.width - 8 * scale;
        commands.push_back(makeText(fitOneLine(routeProgress, textWidth, 7 * scale), {centerX, profile.height - 10 * scale},
                                    7 * scale,
                                    core.recentPlaces.hasFailed(nowSeconds) ? ESP32Palette::POI_DOT : ESP32Palette::ETA_GREEN,
                                    0));
    } else if (isConnected && core.hasPairingFailed) {
        // Notifications need pairing; the usual cure is a fresh pairing from the phone's side.
        commands.push_back(makeText("Not paired: no notifications", {centerX, profile.height - 20 * scale}, 6 * scale,
                                    ESP32Palette::POI_DOT, 0));
        commands.push_back(makeText("iPhone: Bluetooth > Forget, pair again", {centerX, profile.height - 10 * scale},
                                    6 * scale, ESP32Palette::GREY, 0));
    } else {
        commands.push_back(makeText(isConnected ? "Phone connected" : "Waiting for phone",
                                    {centerX, profile.height - 10 * scale}, 6 * scale,
                                    isConnected ? ESP32Palette::ETA_GREEN : ESP32Palette::GREY, 0));
    }
    return commands;
}

// The notification banner at the top and, at the bottom, the call bar during a call or else the music bar.
void appendNotificationBanner(DrawList &commands, const ESP32Core &core, double nowSeconds, const DisplayProfile &profile) {
    if (const PhoneNotification *banner = core.notificationCenter.findBanner(nowSeconds)) {
        appendCommands(commands, buildNotificationBanner(*banner, core.uses24HourClock(), profile));
    }
    if (const CallRecord *active = core.callLog.findActive()) {
        appendCommands(commands, buildActiveCallBar(*active, nowSeconds, profile));
    } else if (core.isNavigating(nowSeconds) && core.mediaPlayer.isBarShown(nowSeconds)) {
        appendCommands(commands, buildMediaBar(core.mediaPlayer, profile));
    }
}

DrawList buildDrawList(ESP32Core &core, double nowSeconds, const DisplayProfile &profile) {
    DrawList commands;
    commands.push_back(makeFillRect(0, 0, profile.width, profile.height, ESP32Palette::BLACK, 0));
    const NotificationCenter &notificationCenter = core.notificationCenter;
    // A ringing call covers everything: answering is the one thing that cannot wait.
    if (const CallRecord *ringing = core.callLog.findRinging()) {
        appendCommands(commands, buildRingingScreen(*ringing, profile));
        return commands;
    }
    if (core.firmwareUpdate.isActive) {
        appendCommands(commands, buildFirmwareUpdateScreen(core.firmwareUpdate, profile));
        return commands;
    }
    NotificationCenter::View notificationView = notificationCenter.findView(nowSeconds);
    if (notificationView == NotificationCenter::View::LIST) {
        if (notificationCenter.findListTab() == NotificationCenter::ListTab::CALLS) {
            appendCommands(commands, buildCallList(core.callLog, core.uses24HourClock(), profile));
        } else {
            appendCommands(commands, buildNotificationList(notificationCenter, core.uses24HourClock(), profile));
        }
        return commands;
    }
    if (notificationView == NotificationCenter::View::CALL_DETAIL) {
        if (const CallRecord *call = core.callLog.findRecord(notificationCenter.findCallDetailId())) {
            appendCommands(commands, buildCallDetail(*call, core.uses24HourClock(), profile));
            return commands;
        }
    }
    const PhoneNotification *detail = notificationCenter.findDetail();
    if (notificationView == NotificationCenter::View::DETAIL && detail != nullptr) {
        appendCommands(commands, buildNotificationDetail(*detail, core.uses24HourClock(), profile));
        return commands;
    }
    if (!core.isNavigating(nowSeconds) && core.recentPlaces.isListShown(nowSeconds)) {
        appendCommands(commands, buildRecentPlacesList(core.recentPlaces, core.isPhoneConnected, profile));
        appendNotificationBanner(commands, core, nowSeconds, profile);
        return commands;
    }
    if (!core.isNavigating(nowSeconds)) {
        appendCommands(commands, buildHomeScreen(core, nowSeconds, profile));
        appendNotificationBanner(commands, core, nowSeconds, profile);
        return commands;
    }
    const NavFrame &frame = *core.latestFrame;
    commands.push_back(makeFillRect(0, profile.calculateMapTop(), profile.width,
                                    profile.calculateMapBottom() - profile.calculateMapTop(), ESP32Palette::MAP_BACKGROUND, 0));
    std::optional<RiderPose> pose;
    if (frame.mode == NavMode::MAP) pose = core.calculatePose(nowSeconds);
    if (pose) {
        appendCommands(commands, buildMapLayer(core.store, *pose, profile));
    } else {
        appendCommands(commands, buildPixelLayer(frame, profile));
    }
    appendCommands(commands, buildRiderPuck(profile));
    appendCommands(commands, buildSpeedBubble(frame, profile));
    appendCommands(commands, buildBanner(frame, profile));
    appendCommands(commands, buildEtaBar(frame, core.uses24HourClock(), profile));
    if (core.phoneStatus) appendEtaPhoneStatus(commands, *core.phoneStatus, profile);
    appendNotificationBanner(commands, core, nowSeconds, profile);
    return commands;
}

namespace {

// The ringing screen: a tap on a button presses it on the phone; a sideways swipe hides the screen (the call rings on).
void handleRingingGesture(CallLog &callLog, const CallRecord &ringing, const TouchGesture &gesture,
                          const DisplayProfile &profile) {
    if (gesture.kind == TouchGesture::Kind::SWIPE_SIDEWAYS) {
        callLog.dismissRinging();
        return;
    }
    int buttonsTop = RINGING_BUTTONS_TOP * profile.scale;
    bool isOnButtons = gesture.startY >= buttonsTop && gesture.startY < buttonsTop + RINGING_BUTTONS_HEIGHT * profile.scale;
    if (gesture.kind != TouchGesture::Kind::TAP || !isOnButtons) return;
    bool hasBoth = ringing.hasPositiveAction() && ringing.hasNegativeAction();
    // With both buttons Decline is on the left half; a lone button fills the row.
    bool isPositive = hasBoth ? gesture.startX >= profile.width / 2 : ringing.hasPositiveAction();
    callLog.requestAction(ringing.uid, isPositive);
}

// The list's rows, footer and swipes, for whichever tab is open.
void handleListGesture(ESP32Core &core, const TouchGesture &gesture, double nowSeconds, const DisplayProfile &profile) {
    NotificationCenter &center = core.notificationCenter;
    CallLog &callLog = core.callLog;
    int scale = profile.scale;
    bool isTap = gesture.kind == TouchGesture::Kind::TAP;
    bool isCallsTab = center.findListTab() == NotificationCenter::ListTab::CALLS;
    int headerBottom = LIST_HEADER_HEIGHT * scale;
    int footerTop = profile.height - LIST_FOOTER_HEIGHT * scale;
    int rowHeight = LIST_ROW_HEIGHT * scale;
    int visibleRows = calculateVisibleListRows(profile);
    int row = (gesture.startY - headerBottom) / rowHeight;
    size_t rowCount = isCallsTab ? callLog.countCalls() : center.countNotifications();
    size_t index = static_cast<size_t>((isCallsTab ? 0 : center.firstListRow()) + row);
    bool isOnRow = gesture.startY >= headerBottom && gesture.startY < footerTop && row < visibleRows && index < rowCount;
    if (isTap) {
        if (gesture.startY < headerBottom) {
            if (gesture.startX < CALLS_TAB_LEFT * scale) {
                center.showListTab(NotificationCenter::ListTab::NOTIFICATIONS, nowSeconds);
            } else if (gesture.startX < CLOSE_ZONE_LEFT * scale) {
                center.showListTab(NotificationCenter::ListTab::CALLS, nowSeconds);
            } else {
                center.closeView();
            }
        } else if (gesture.startY >= footerTop && gesture.startX < profile.width / 3) {
            if (isCallsTab) {
                callLog.clearAll();  // "Clear all", bottom left
            } else {
                center.clearAll();
            }
        } else if (isOnRow && isCallsTab) {
            center.openCallDetail(callLog.lookupCall(index).id, nowSeconds);
        } else if (isOnRow) {
            center.openDetail(center.lookupNotification(index).uid, nowSeconds);
        }
        return;
    }
    if (gesture.kind == TouchGesture::Kind::SWIPE_SIDEWAYS) {
        if (isOnRow && isCallsTab) callLog.removeRecord(callLog.lookupCall(index).id);
        if (isOnRow && !isCallsTab) center.clearNotification(center.lookupNotification(index).uid);
        return;
    }
    // Swiping up closes when it starts in the bottom quarter (a resistive panel registers a swipe from the very edge
    // only once the finger is well inside it) or when the list has nothing further to scroll; any other swipe scrolls
    // by whole rows (the Calls tab never needs to).
    bool canScrollFurther = !isCallsTab && center.firstListRow() + visibleRows < static_cast<int>(rowCount);
    bool isFromBottom = gesture.startY >= profile.height * 3 / 4;
    if (gesture.kind == TouchGesture::Kind::SWIPE_UP && (isFromBottom || !canScrollFurther)) {
        center.closeView();
        return;
    }
    if (isCallsTab) return;
    int rows = std::max(1, std::abs(gesture.endY - gesture.startY) / rowHeight);
    center.scrollList(gesture.kind == TouchGesture::Kind::SWIPE_UP ? rows : -rows, visibleRows, nowSeconds);
}

// Music: the bar's buttons during navigation (a tap in the middle of the map shows or hides the bar, a sideways swipe
// on it puts it away), the card's buttons on the home screen. True when the touch was for the music.
bool handleMediaGesture(ESP32Core &core, const TouchGesture &gesture, double nowSeconds, const DisplayProfile &profile) {
    MediaPlayer &player = core.mediaPlayer;
    if (!player.hasTrack()) return false;
    int scale = profile.scale;
    bool isTap = gesture.kind == TouchGesture::Kind::TAP;
    if (!core.isNavigating(nowSeconds)) {
        bool isOnButtons = std::abs(gesture.startY - MEDIA_CARD_BUTTONS_Y * scale) <= 18 * scale;
        if (!isTap || !isOnButtons) return false;
        int buttonIndex = std::min(2, std::max(0, gesture.startX * 3 / profile.width));
        player.requestCommand(MEDIA_BUTTON_COMMANDS[buttonIndex], nowSeconds);
        return true;
    }
    if (player.isBarShown(nowSeconds) && gesture.startY >= profile.height - ACTIVE_CALL_BAR_HEIGHT * scale) {
        if (gesture.kind == TouchGesture::Kind::SWIPE_SIDEWAYS) {
            player.hideBar();
            return true;
        }
        player.showBar(nowSeconds);
        int buttonsLeft = MEDIA_BAR_BUTTONS_LEFT * scale;
        if (isTap && gesture.startX >= buttonsLeft) {
            int buttonIndex = std::min(2, (gesture.startX - buttonsLeft) / (MEDIA_BAR_BUTTON_WIDTH * scale));
            player.requestCommand(MEDIA_BUTTON_COMMANDS[buttonIndex], nowSeconds);
        }
        return true;
    }
    // The middle third of the map, both ways: big enough to hit on a bike, clear of the turn banner and ETA strip.
    int mapTop = profile.calculateMapTop();
    int mapHeight = profile.calculateMapBottom() - mapTop;
    bool isInMiddle = gesture.startX >= profile.width / 3 && gesture.startX < profile.width * 2 / 3 &&
                      gesture.startY >= mapTop + mapHeight / 3 && gesture.startY < mapTop + mapHeight * 2 / 3;
    if (!isTap || !isInMiddle) return false;
    if (player.isBarShown(nowSeconds)) {
        player.hideBar();
    } else {
        player.showBar(nowSeconds);
    }
    return true;
}

// The recent-places list: a tap on a row starts the route to it, on the header closes the list; a swipe up closes it.
void handleRecentPlacesGesture(ESP32Core &core, const TouchGesture &gesture, double nowSeconds, const DisplayProfile &profile) {
    RecentPlaces &recentPlaces = core.recentPlaces;
    if (gesture.kind == TouchGesture::Kind::SWIPE_UP) {
        recentPlaces.closeList();
        return;
    }
    if (gesture.kind != TouchGesture::Kind::TAP) return;
    int scale = profile.scale;
    int headerBottom = LIST_HEADER_HEIGHT * scale;
    if (gesture.startY < headerBottom) {
        recentPlaces.closeList();
        return;
    }
    size_t row = static_cast<size_t>((gesture.startY - headerBottom) / (LIST_ROW_HEIGHT * scale));
    if (core.isPhoneConnected && row < recentPlaces.listPlaces().size()) {
        recentPlaces.choosePlace(row, nowSeconds);
    } else {
        recentPlaces.openList(nowSeconds);  // a tap below the rows keeps the list open a while longer
    }
}

// One call: its Call back button presses iOS's action; a tap elsewhere or a swipe up goes back; sideways removes it.
void handleCallDetailGesture(ESP32Core &core, const TouchGesture &gesture, double nowSeconds, const DisplayProfile &profile) {
    NotificationCenter &center = core.notificationCenter;
    const CallRecord *call = core.callLog.findRecord(center.findCallDetailId());
    if (call == nullptr) {
        center.closeDetail(nowSeconds);
        return;
    }
    if (gesture.kind == TouchGesture::Kind::SWIPE_SIDEWAYS) {
        core.callLog.removeRecord(call->id);
        center.closeDetail(nowSeconds);
        return;
    }
    int buttonTop = CALL_BACK_TOP * profile.scale;
    bool isOnButton = gesture.startY >= buttonTop && gesture.startY < buttonTop + CALL_BACK_HEIGHT * profile.scale;
    if (gesture.kind == TouchGesture::Kind::TAP && isOnButton && call->hasPositiveAction()) {
        core.callLog.requestAction(call->uid, true);
    }
    if (gesture.kind == TouchGesture::Kind::TAP || gesture.kind == TouchGesture::Kind::SWIPE_UP) center.closeDetail(nowSeconds);
}

}  // namespace

void handleGesture(ESP32Core &core, const TouchGesture &gesture, double nowSeconds, const DisplayProfile &profile) {
    NotificationCenter &center = core.notificationCenter;
    if (const CallRecord *ringing = core.callLog.findRinging()) {
        handleRingingGesture(core.callLog, *ringing, gesture, profile);
        return;
    }
    if (core.firmwareUpdate.isActive) return;
    bool isTap = gesture.kind == TouchGesture::Kind::TAP;
    switch (center.findView(nowSeconds)) {
        case NotificationCenter::View::DETAIL:
            if (gesture.kind == TouchGesture::Kind::SWIPE_SIDEWAYS) {
                if (const PhoneNotification *detail = center.findDetail()) center.clearNotification(detail->uid);
                center.closeDetail(nowSeconds);
                return;
            }
            if (isTap || gesture.kind == TouchGesture::Kind::SWIPE_UP) center.closeDetail(nowSeconds);
            return;
        case NotificationCenter::View::CALL_DETAIL:
            handleCallDetailGesture(core, gesture, nowSeconds, profile);
            return;
        case NotificationCenter::View::LIST:
            handleListGesture(core, gesture, nowSeconds, profile);
            return;
        case NotificationCenter::View::NONE:
            if (const CallRecord *active = core.callLog.findActive();
                active != nullptr && gesture.startY >= profile.height - ACTIVE_CALL_BAR_HEIGHT * profile.scale) {
                // The call bar: its button ends the call (iOS's own action); a sideways swipe puts the bar away.
                bool isOnButton = gesture.startX >= profile.width - (ACTIVE_CALL_BUTTON_WIDTH + 8) * profile.scale;
                if (isTap && isOnButton && active->hasNegativeAction()) core.callLog.requestAction(active->uid, false);
                if (isTap && isOnButton && !active->hasNegativeAction() && active->hasPositiveAction()) {
                    core.callLog.requestAction(active->uid, true);
                }
                if (gesture.kind == TouchGesture::Kind::SWIPE_SIDEWAYS) core.callLog.dismissActive();
                return;
            }
            if (gesture.kind == TouchGesture::Kind::SWIPE_DOWN && gesture.startY < PULL_DOWN_EDGE * profile.scale) {
                core.recentPlaces.closeList();
                center.openList(nowSeconds);
                return;
            }
            const PhoneNotification *banner = center.findBanner(nowSeconds);
            bool isOnBanner = banner != nullptr && gesture.startY < profile.calculateBannerHeight();
            bool isOnHomeScreen = !core.isNavigating(nowSeconds);
            if (isOnHomeScreen && !isOnBanner && core.recentPlaces.isListShown(nowSeconds)) {
                handleRecentPlacesGesture(core, gesture, nowSeconds, profile);
                return;
            }
            if (handleMediaGesture(core, gesture, nowSeconds, profile)) return;
            if (isOnBanner) {
                if (isTap) center.openDetail(banner->uid, nowSeconds);
                // Swiping it left or right puts it away; it stays in the list.
                if (gesture.kind == TouchGesture::Kind::SWIPE_SIDEWAYS) center.dismissBanner();
                return;
            }
            // The home screen above the music card (all of it without music) opens the recent places.
            int recentPlacesBottom = core.mediaPlayer.hasTrack() ? MEDIA_CARD_TOP * profile.scale : profile.height;
            if (isOnHomeScreen && isTap && gesture.startY < recentPlacesBottom) core.recentPlaces.openList(nowSeconds);
            return;
    }
}

}  // namespace ESP32Renderer

}  // namespace board
