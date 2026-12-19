// Anti-aliased shapes drawn into one band of RGB565 pixels, as TftRasterizer's sprite holds them (high byte first,
// the panel's order). No LovyanGFX here, so the PC can render the same pixels (host-test/smooth_shapes_main.cpp).
// Coordinates are continuous screen pixels: pixel (column, row) covers [column, column + 1] x [row, row + 1].
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

class SmoothShapes {
public:
    struct Point {
        float x;
        float y;
    };

    // The band the next shapes go into: `rowCount` rows of `width` pixels, the first one being screen row `bandTop`.
    void setTarget(uint16_t *pixels, int width, int bandTop, int rowCount);

    // Nonzero fill; each pixel gets the colour in proportion to the area of it the polygon covers.
    void fillPolygon(const Point *points, size_t count, uint16_t color);
    // A line `width` wide through the points with round caps and joins, its edges blended by distance. One point
    // draws a disc.
    void strokePolyline(const Point *points, size_t count, float width, uint16_t color);
    void fillCircle(float centerX, float centerY, float radius, uint16_t color);
    // Straight edges are expected on whole pixels (they are drawn solid); only the rounded corners are blended.
    void fillRoundRect(int left, int top, int width, int height, int radius, uint16_t color);

private:
    uint16_t *pixels = nullptr;
    int width = 0;
    int bandTop = 0;
    int rowCount = 0;
    // One row's signed area per column (fillPolygon), or squared distance to the line per column (strokePolyline).
    std::vector<float> rowAreas;
    std::vector<float> rowSquaredDistances;

    void accumulateClippedPiece(float startX, float endX, float signedHeight);
    void accumulatePiece(float startX, float endX, float signedHeight);
    void blendPixel(int column, int bandRow, uint16_t color, float coverage);
};
