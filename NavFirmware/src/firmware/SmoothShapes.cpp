#include "SmoothShapes.h"

#include <algorithm>
#include <cmath>

namespace {

uint16_t swapBytes(uint16_t value) { return static_cast<uint16_t>((value >> 8) | (value << 8)); }

// RGB565 with its three channels spread apart in 32 bits (green on top), so one multiply blends all three.
uint32_t spreadChannels(uint16_t color) { return (color | (static_cast<uint32_t>(color) << 16)) & 0x07E0F81Fu; }

}  // namespace

void SmoothShapes::setTarget(uint16_t *targetPixels, int targetWidth, int targetBandTop, int targetRowCount) {
    pixels = targetPixels;
    width = targetWidth;
    bandTop = targetBandTop;
    rowCount = targetRowCount;
    if (static_cast<int>(rowAreas.size()) < width + 2) {
        rowAreas.assign(width + 2, 0.0f);
        rowSquaredDistances.assign(width + 2, 0.0f);
    }
}

void SmoothShapes::blendPixel(int column, int bandRow, uint16_t color, float coverage) {
    uint32_t alpha = static_cast<uint32_t>(coverage * 32.0f + 0.5f);
    if (alpha == 0) return;
    uint16_t &pixel = pixels[bandRow * width + column];
    if (alpha >= 32) {
        pixel = swapBytes(color);
        return;
    }
    uint32_t foreground = spreadChannels(color);
    uint32_t background = spreadChannels(swapBytes(pixel));
    background = (background + (((foreground - background) * alpha) >> 5)) & 0x07E0F81Fu;
    pixel = swapBytes(static_cast<uint16_t>(background | (background >> 16)));
}

// Exact area coverage, after font-rs (Raph Levien): every edge adds its signed area to the row's columns, and the
// running sum along the row is the coverage of each pixel.
void SmoothShapes::fillPolygon(const Point *points, size_t count, uint16_t color) {
    if (count < 3) return;
    float minimumX = points[0].x;
    float maximumX = points[0].x;
    float minimumY = points[0].y;
    float maximumY = points[0].y;
    for (size_t index = 1; index < count; index++) {
        minimumX = std::min(minimumX, points[index].x);
        maximumX = std::max(maximumX, points[index].x);
        minimumY = std::min(minimumY, points[index].y);
        maximumY = std::max(maximumY, points[index].y);
    }
    int firstRow = std::max(bandTop, static_cast<int>(std::floor(minimumY)));
    int endRow = std::min(bandTop + rowCount, static_cast<int>(std::ceil(maximumY)));
    int firstColumn = std::clamp(static_cast<int>(std::floor(minimumX)), 0, width);
    int endColumn = std::clamp(static_cast<int>(std::ceil(maximumX)), 0, width);
    if (firstRow >= endRow || firstColumn >= endColumn) return;
    for (int row = firstRow; row < endRow; row++) {
        std::fill(rowAreas.begin() + firstColumn, rowAreas.begin() + endColumn + 2, 0.0f);
        float rowTop = static_cast<float>(row);
        float rowBottom = rowTop + 1.0f;
        for (size_t index = 0; index < count; index++) {
            Point start = points[index];
            Point end = points[(index + 1) % count];
            if (start.y == end.y) continue;
            float direction = 1.0f;
            if (start.y > end.y) {
                std::swap(start, end);
                direction = -1.0f;
            }
            if (end.y <= rowTop || start.y >= rowBottom) continue;
            float slope = (end.x - start.x) / (end.y - start.y);
            float pieceTop = std::max(start.y, rowTop);
            float pieceBottom = std::min(end.y, rowBottom);
            float pieceStartX = start.x + (pieceTop - start.y) * slope;
            float pieceEndX = start.x + (pieceBottom - start.y) * slope;
            accumulateClippedPiece(pieceStartX, pieceEndX, (pieceBottom - pieceTop) * direction);
        }
        float coverage = 0.0f;
        for (int column = firstColumn; column < endColumn; column++) {
            coverage += rowAreas[column];
            blendPixel(column, row - bandTop, color, std::min(1.0f, std::fabs(coverage)));
        }
    }
}

// Splits a piece of one row's edge where it leaves the screen: the part left of it becomes a vertical edge on the
// left border (it still covers what is to its right); the part right of it covers nothing on screen.
void SmoothShapes::accumulateClippedPiece(float startX, float endX, float signedHeight) {
    const float borders[] = {0.0f, static_cast<float>(width)};
    for (float border : borders) {
        if ((startX < border && endX > border) || (startX > border && endX < border)) {
            float fraction = (border - startX) / (endX - startX);
            accumulateClippedPiece(startX, border, signedHeight * fraction);
            accumulateClippedPiece(border, endX, signedHeight * (1.0f - fraction));
            return;
        }
    }
    if (startX >= width && endX >= width) return;
    accumulatePiece(std::max(startX, 0.0f), std::max(endX, 0.0f), signedHeight);
}

// One edge piece inside a single row, from x `startX` to `endX`, `signedHeight` tall (negative going up).
void SmoothShapes::accumulatePiece(float startX, float endX, float signedHeight) {
    float leftX = std::min(startX, endX);
    float rightX = std::max(startX, endX);
    float leftFloor = std::floor(leftX);
    int leftColumn = static_cast<int>(leftFloor);
    float rightCeiling = std::ceil(rightX);
    int rightColumn = static_cast<int>(rightCeiling);
    if (rightColumn <= leftColumn + 1) {
        float middleFraction = 0.5f * (startX + endX) - leftFloor;
        rowAreas[leftColumn] += signedHeight - signedHeight * middleFraction;
        rowAreas[leftColumn + 1] += signedHeight * middleFraction;
        return;
    }
    float inverseWidth = 1.0f / (rightX - leftX);
    float leftFraction = leftX - leftFloor;
    float leftArea = 0.5f * inverseWidth * (1.0f - leftFraction) * (1.0f - leftFraction);
    float rightFraction = rightX - rightCeiling + 1.0f;
    float rightArea = 0.5f * inverseWidth * rightFraction * rightFraction;
    rowAreas[leftColumn] += signedHeight * leftArea;
    if (rightColumn == leftColumn + 2) {
        rowAreas[leftColumn + 1] += signedHeight * (1.0f - leftArea - rightArea);
    } else {
        float secondArea = inverseWidth * (1.5f - leftFraction);
        rowAreas[leftColumn + 1] += signedHeight * (secondArea - leftArea);
        for (int column = leftColumn + 2; column < rightColumn - 1; column++) rowAreas[column] += signedHeight * inverseWidth;
        float beforeLastArea = secondArea + (rightColumn - leftColumn - 3) * inverseWidth;
        rowAreas[rightColumn - 1] += signedHeight * (1.0f - beforeLastArea - rightArea);
    }
    rowAreas[rightColumn] += signedHeight * rightArea;
}

// Per row, the squared distance from each pixel centre to the nearest segment, then coverage = half width + 0.5 -
// distance (clamped), which is close to the exact area a straight edge covers. One pass over the union, so joins
// and overlaps never blend twice.
void SmoothShapes::strokePolyline(const Point *points, size_t count, float lineWidth, uint16_t color) {
    if (count == 0 || lineWidth <= 0) return;
    float halfWidth = lineWidth / 2;
    float reach = halfWidth + 0.5f;
    float squaredReach = reach * reach;
    float solidDistance = std::max(0.0f, halfWidth - 0.5f);
    float squaredSolidDistance = solidDistance * solidDistance;
    float minimumX = points[0].x;
    float maximumX = points[0].x;
    float minimumY = points[0].y;
    float maximumY = points[0].y;
    for (size_t index = 1; index < count; index++) {
        minimumX = std::min(minimumX, points[index].x);
        maximumX = std::max(maximumX, points[index].x);
        minimumY = std::min(minimumY, points[index].y);
        maximumY = std::max(maximumY, points[index].y);
    }
    int firstRow = std::max(bandTop, static_cast<int>(std::floor(minimumY - reach)));
    int endRow = std::min(bandTop + rowCount, static_cast<int>(std::ceil(maximumY + reach)));
    int firstColumn = std::clamp(static_cast<int>(std::floor(minimumX - reach)), 0, width);
    int endColumn = std::clamp(static_cast<int>(std::ceil(maximumX + reach)), 0, width);
    if (firstRow >= endRow || firstColumn >= endColumn) return;
    size_t segmentCount = count == 1 ? 1 : count - 1;
    for (int row = firstRow; row < endRow; row++) {
        float centerY = row + 0.5f;
        std::fill(rowSquaredDistances.begin() + firstColumn, rowSquaredDistances.begin() + endColumn, squaredReach);
        int touchedFirst = endColumn;
        int touchedEnd = firstColumn;
        for (size_t index = 0; index < segmentCount; index++) {
            Point start = points[index];
            Point end = count == 1 ? start : points[index + 1];
            if (centerY < std::min(start.y, end.y) - reach || centerY > std::max(start.y, end.y) + reach) continue;
            float deltaX = end.x - start.x;
            float deltaY = end.y - start.y;
            float squaredLength = deltaX * deltaX + deltaY * deltaY;
            float spanLeft = std::min(start.x, end.x) - reach;
            float spanRight = std::max(start.x, end.x) + reach;
            if (std::fabs(deltaY) > 1e-4f) {
                // Where the row crosses the band within `reach` of the segment's infinite line.
                float crossingX = start.x + deltaX * (centerY - start.y) / deltaY;
                float halfSpan = reach * std::sqrt(squaredLength) / std::fabs(deltaY);
                spanLeft = std::max(spanLeft, crossingX - halfSpan);
                spanRight = std::min(spanRight, crossingX + halfSpan);
            }
            int spanFirst = std::max(firstColumn, static_cast<int>(std::ceil(spanLeft - 0.5f)));
            int spanLast = std::min(endColumn - 1, static_cast<int>(std::floor(spanRight - 0.5f)));
            // Pixel centres certainly inside the line need no distance: within `solidDistance` of the infinite line
            // and beside the segment (its projection between the ends). Most of a wide line's pixels are these.
            float solidLeft = spanLeft;
            float solidRight = spanRight;
            float offsetRowY = centerY - start.y;
            bool hasSolid = solidDistance > 0 && squaredLength > 0;
            if (hasSolid && std::fabs(deltaY) > 1e-4f) {
                float crossingX = start.x + deltaX * offsetRowY / deltaY;
                float halfSolid = solidDistance * std::sqrt(squaredLength) / std::fabs(deltaY);
                solidLeft = std::max(solidLeft, crossingX - halfSolid);
                solidRight = std::min(solidRight, crossingX + halfSolid);
            } else if (hasSolid) {
                hasSolid = std::fabs(offsetRowY) <= solidDistance;
            }
            if (hasSolid && std::fabs(deltaX) > 1e-4f) {
                // Where the projection's fraction along the segment, linear in x, is 0 and 1.
                float fractionZeroX = start.x - offsetRowY * deltaY / deltaX;
                float fractionOneX = fractionZeroX + squaredLength / deltaX;
                solidLeft = std::max(solidLeft, std::min(fractionZeroX, fractionOneX));
                solidRight = std::min(solidRight, std::max(fractionZeroX, fractionOneX));
            } else if (hasSolid) {
                float fraction = offsetRowY * deltaY / squaredLength;
                hasSolid = fraction >= 0 && fraction <= 1;
            }
            int solidFirst = spanLast + 1;
            int solidLast = spanLast;
            if (hasSolid) {
                solidFirst = std::max(spanFirst, static_cast<int>(std::ceil(solidLeft - 0.5f)));
                solidLast = std::min(spanLast, static_cast<int>(std::floor(solidRight - 0.5f)));
                for (int column = solidFirst; column <= solidLast; column++) rowSquaredDistances[column] = 0.0f;
            }
            for (int column = spanFirst; column <= spanLast; column++) {
                if (column == solidFirst && solidFirst <= solidLast) {
                    column = solidLast;
                    continue;
                }
                float offsetX = column + 0.5f - start.x;
                float offsetY = centerY - start.y;
                float along = squaredLength > 0 ? std::clamp((offsetX * deltaX + offsetY * deltaY) / squaredLength, 0.0f, 1.0f) : 0.0f;
                float awayX = offsetX - along * deltaX;
                float awayY = offsetY - along * deltaY;
                float squaredDistance = awayX * awayX + awayY * awayY;
                if (squaredDistance < rowSquaredDistances[column]) rowSquaredDistances[column] = squaredDistance;
            }
            touchedFirst = std::min(touchedFirst, spanFirst);
            touchedEnd = std::max(touchedEnd, spanLast + 1);
        }
        for (int column = touchedFirst; column < touchedEnd; column++) {
            float squaredDistance = rowSquaredDistances[column];
            if (squaredDistance >= squaredReach) continue;
            float coverage = squaredDistance <= squaredSolidDistance ? 1.0f : std::min(1.0f, reach - std::sqrt(squaredDistance));
            blendPixel(column, row - bandTop, color, coverage);
        }
    }
}

void SmoothShapes::fillCircle(float centerX, float centerY, float radius, uint16_t color) {
    Point center = {centerX, centerY};
    strokePolyline(&center, 1, 2 * radius, color);
}

void SmoothShapes::fillRoundRect(int left, int top, int rectWidth, int rectHeight, int radius, uint16_t color) {
    radius = std::max(0, std::min(radius, std::min(rectWidth, rectHeight) / 2));
    int firstRow = std::max(bandTop, top);
    int endRow = std::min(bandTop + rowCount, top + rectHeight);
    int firstColumn = std::max(0, left);
    int endColumn = std::min(width, left + rectWidth);
    if (firstRow >= endRow || firstColumn >= endColumn) return;
    uint16_t panelColor = swapBytes(color);
    // Centres of the corner arcs.
    float innerLeft = left + radius;
    float innerRight = left + rectWidth - radius;
    float innerTop = top + radius;
    float innerBottom = top + rectHeight - radius;
    for (int row = firstRow; row < endRow; row++) {
        uint16_t *rowPixels = pixels + (row - bandTop) * width;
        float centerY = row + 0.5f;
        if (centerY >= innerTop && centerY <= innerBottom) {
            std::fill(rowPixels + firstColumn, rowPixels + endColumn, panelColor);
            continue;
        }
        float arcY = centerY < innerTop ? innerTop - centerY : centerY - innerBottom;
        for (int column = firstColumn; column < endColumn; column++) {
            float centerX = column + 0.5f;
            float arcX = centerX < innerLeft ? innerLeft - centerX : (centerX > innerRight ? centerX - innerRight : 0.0f);
            float coverage = std::clamp(radius + 0.5f - std::sqrt(arcX * arcX + arcY * arcY), 0.0f, 1.0f);
            blendPixel(column, row - bandTop, color, coverage);
        }
    }
}
