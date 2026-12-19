#include "TftRasterizer.h"

#include <algorithm>
#include <cmath>

#include "SmoothFonts.h"

using board::DrawCommand;
using board::TurnCode;

namespace {

constexpr float DEGREES_TO_RADIANS = 3.14159265f / 180.0f;

}  // namespace

TftRasterizer::TftRasterizer(lgfx::LGFX_Device &display, int bandHeight)
    : display(display), firstBand(&display), secondBand(&display), bandHeight(bandHeight) {}

bool TftRasterizer::allocateBand() {
    for (lgfx::LGFX_Sprite *sprite : {&firstBand, &secondBand}) {
        sprite->setColorDepth(16);
        if (sprite->createSprite(display.width(), bandHeight) == nullptr) return false;
    }
    band = &firstBand;
    // The fonts read their glyph bitmaps straight from flash; only their small glyph tables go in RAM, for good.
    textFonts.push_back(&fonts::Font0);
    for (const SmoothFontData &fontData : SMOOTH_FONTS) {
        auto *font = new lgfx::VLWfont();
        if (!font->loadFont(new lgfx::PointerWrapper(fontData.bytes, fontData.length))) return false;
        textFonts.push_back(font);
    }
    auto *loadedClockFont = new lgfx::VLWfont();
    if (!loadedClockFont->loadFont(new lgfx::PointerWrapper(CLOCK_FONT.bytes, CLOCK_FONT.length))) return false;
    clockFont = loadedClockFont;
    return true;
}

void TftRasterizer::drawFrame(const board::DrawList &commands, RowSink screenshotSink) {
    display.startWrite();
    display.waitDMA();
    for (bandTop = 0; bandTop < display.height(); bandTop += bandHeight) {
        // Two buffers, taken in turn: this band is drawn while the previous one goes out by DMA from the other. This
        // one's own last push finished before the previous band's push started.
        band = band == &firstBand ? &secondBand : &firstBand;
        band->fillScreen(TFT_BLACK);
        smoothShapes.setTarget(static_cast<uint16_t *>(band->getBuffer()), display.width(), bandTop,
                               std::min(bandHeight, static_cast<int>(display.height()) - bandTop));
        for (const DrawCommand &command : commands) {
            if (isInBand(command)) executeCommand(command);
        }
        display.waitDMA();
        band->pushSprite(0, bandTop);
        if (screenshotSink != nullptr) {
            // The sprite keeps pixels in the panel's byte order (high byte first), so its memory is the screenshot.
            const uint8_t *bandBytes = static_cast<const uint8_t *>(band->getBuffer());
            size_t rowBytes = display.width() * 2;
            int visibleRows = std::min(bandHeight, static_cast<int>(display.height()) - bandTop);
            for (int bandRow = 0; bandRow < visibleRows; bandRow++) {
                screenshotSink(bandTop + bandRow, bandBytes + bandRow * rowBytes, rowBytes);
            }
        }
    }
    display.endWrite();
}

// A generous vertical extent per command, to skip the ones that cannot touch this band.
bool TftRasterizer::isInBand(const DrawCommand &command) const {
    int top = 0;
    int bottom = 0;
    switch (command.kind) {
        case DrawCommand::Kind::FILL_RECT:
            top = command.y;
            bottom = command.y + command.height;
            break;
        case DrawCommand::Kind::FILL_POLYGON:
        case DrawCommand::Kind::POLYLINE: {
            if (command.points.empty()) return false;
            top = bottom = command.points.front().y;
            for (const board::PixelPoint &point : command.points) {
                top = std::min(top, static_cast<int>(point.y));
                bottom = std::max(bottom, static_cast<int>(point.y));
            }
            // Subpixel steps to whole pixels, rounded outwards.
            top = top >> command.subpixelBits;
            bottom = (bottom >> command.subpixelBits) + 1;
            int halfWidth = command.kind == DrawCommand::Kind::POLYLINE ? command.width / 2 + 1 : 1;
            top -= halfWidth;
            bottom += halfWidth;
            break;
        }
        case DrawCommand::Kind::FILL_CIRCLE:
            top = command.y - command.radius;
            bottom = command.y + command.radius;
            break;
        case DrawCommand::Kind::TEXT:
            top = command.y - command.size;
            bottom = command.y + command.size;
            break;
        case DrawCommand::Kind::TURN_ICON:
            top = command.y - command.size / 2;
            bottom = command.y + command.size + command.size / 2;
            break;
    }
    return bottom >= bandTop && top < bandTop + bandHeight;
}

void TftRasterizer::executeCommand(const DrawCommand &command) {
    uint16_t color = static_cast<uint16_t>(command.color);
    switch (command.kind) {
        case DrawCommand::Kind::FILL_RECT:
            if (command.cornerRadius > 0) {
                smoothShapes.fillRoundRect(command.x, command.y, command.width, command.height, command.cornerRadius, color);
            } else {
                band->fillRect(command.x, command.y - bandTop, command.width, command.height, color);
            }
            break;
        case DrawCommand::Kind::FILL_POLYGON:
            convertToPixelCentres(command.points, command.subpixelBits);
            smoothShapes.fillPolygon(scratchPoints.data(), scratchPoints.size(), color);
            break;
        case DrawCommand::Kind::POLYLINE:
            convertToPixelCentres(command.points, command.subpixelBits);
            smoothShapes.strokePolyline(scratchPoints.data(), scratchPoints.size(), static_cast<float>(command.width), color);
            break;
        case DrawCommand::Kind::FILL_CIRCLE:
            // The size LovyanGFX's fillCircle gives: every pixel within `radius` of the centre pixel.
            smoothShapes.fillCircle(command.x + 0.5f, command.y + 0.5f, command.radius + 0.5f, color);
            break;
        case DrawCommand::Kind::TEXT:
            drawText(command);
            break;
        case DrawCommand::Kind::TURN_ICON:
            drawTurnIcon(command.turn, command.x, command.y, command.size);
            break;
    }
}

// Command points are pixels (in 1/2^subpixelBits steps) naming pixel centres; the shapes take continuous
// coordinates, where a pixel's centre is +0.5.
void TftRasterizer::convertToPixelCentres(const std::vector<board::PixelPoint> &points, uint8_t subpixelBits) {
    float pixelsPerStep = 1.0f / static_cast<float>(1 << subpixelBits);
    scratchPoints.clear();
    for (const board::PixelPoint &point : points) {
        scratchPoints.push_back({point.x * pixelsPerStep + 0.5f, point.y * pixelsPerStep + 0.5f});
    }
}

void TftRasterizer::drawText(const DrawCommand &command) {
    bool isLeftAligned = command.width > 0;
    float reservedWidth = isLeftAligned ? static_cast<float>(command.width)
                                        : static_cast<float>(board::ESP32Renderer::estimateTextWidth(command.text, command.size));
    // The largest font whose line fits the command's size and whose width fits the width the layout reserved
    // (6 px per character at size 8), so placed names never overlap. Font0 is the fallback for tiny text.
    const lgfx::IFont *chosenFont = &fonts::Font0;
    for (const lgfx::IFont *font : textFonts) {
        band->setFont(font);
        band->setTextSize(1);
        bool fitsHeight = band->fontHeight() <= command.size * 1.25f;
        bool fitsWidth = band->textWidth(command.text.c_str()) <= reservedWidth + 1;
        if (fitsHeight && fitsWidth) chosenFont = font;
    }
    if (command.text.find_first_not_of(CLOCK_FONT_CHARACTERS) == std::string::npos) {
        band->setFont(clockFont);
        band->setTextSize(1);
        if (band->fontHeight() <= command.size * 1.25f && band->textWidth(command.text.c_str()) <= reservedWidth + 1) {
            chosenFont = clockFont;
        }
    }
    band->setFont(chosenFont);
    band->setTextSize(1);
    band->setTextColor(static_cast<uint16_t>(command.color));
    band->setTextDatum(isLeftAligned ? lgfx::middle_left : lgfx::middle_center);
    band->drawString(command.text.c_str(), command.x, command.y - bandTop);
}

// Simple white arrows inside a size × size box at the origin, designed on a 22 × 22 grid (as the stand-in draws them).
void TftRasterizer::drawTurnIcon(TurnCode turn, int originX, int originY, int size) {
    float unit = size / 22.0f;
    // The stand-in sets the stroke in grid units and then scales the canvas, so the pixel width is scaled twice.
    float strokeWidth = std::max(2.0f, 3.0f * unit) * unit;
    float left = static_cast<float>(originX);
    float top = static_cast<float>(originY);
    switch (turn) {
        case TurnCode::STRAIGHT: drawArrow({{11, 20}, {11, 5}}, {11, 1}, 0, left, top, unit, strokeWidth); break;
        case TurnCode::LEFT: drawArrow({{14, 20}, {14, 10}, {6, 10}}, {2, 10}, 270, left, top, unit, strokeWidth); break;
        case TurnCode::RIGHT: drawArrow({{8, 20}, {8, 10}, {16, 10}}, {20, 10}, 90, left, top, unit, strokeWidth); break;
        case TurnCode::SLIGHT_LEFT: drawArrow({{14, 20}, {14, 12}, {7, 5}}, {4, 2}, 315, left, top, unit, strokeWidth); break;
        case TurnCode::SLIGHT_RIGHT: drawArrow({{8, 20}, {8, 12}, {15, 5}}, {18, 2}, 45, left, top, unit, strokeWidth); break;
        case TurnCode::U_TURN:
            drawArrow({{15, 20}, {15, 7}, {13, 4}, {9, 4}, {7, 7}, {7, 14}}, {7, 18}, 180, left, top, unit, strokeWidth);
            break;
        case TurnCode::FINISH: {
            const SmoothShapes::Point pole[] = {{left + 4 * unit, top + 2 * unit}, {left + 4 * unit, top + 21 * unit}};
            smoothShapes.strokePolyline(pole, 2, strokeWidth, TFT_WHITE);
            for (int row = 0; row < 2; row++) {
                for (int column = 0; column < 4; column++) {
                    if ((row + column) % 2 != 0) continue;
                    int squareLeft = static_cast<int>(std::lround(left + (5 + column * 4) * unit));
                    int squareTop = static_cast<int>(std::lround(top + (2 + row * 4) * unit));
                    int squareSize = static_cast<int>(std::lround(4 * unit));
                    band->fillRect(squareLeft, squareTop - bandTop, squareSize, squareSize, TFT_WHITE);
                }
            }
            break;
        }
    }
}

// A shaft through `shaft` grid points and a filled triangular head at `tip`, pointing `headingDegrees` (0 = up).
void TftRasterizer::drawArrow(const std::vector<SmoothShapes::Point> &shaft, SmoothShapes::Point tip, float headingDegrees,
                              float originX, float originY, float unit, float strokeWidth) {
    std::vector<SmoothShapes::Point> shaftPixels;
    for (const SmoothShapes::Point &point : shaft) shaftPixels.push_back({originX + point.x * unit, originY + point.y * unit});
    smoothShapes.strokePolyline(shaftPixels.data(), shaftPixels.size(), strokeWidth, TFT_WHITE);

    float headingRadians = headingDegrees * DEGREES_TO_RADIANS;
    float cosine = std::cos(headingRadians);
    float sine = std::sin(headingRadians);
    float headCenterX = tip.x;
    float headCenterY = tip.y + 3.0f * cosine;
    const SmoothShapes::Point headShape[] = {{0, -4}, {-5, 3}, {5, 3}};
    std::vector<SmoothShapes::Point> headPixels;
    for (const SmoothShapes::Point &corner : headShape) {
        float rotatedX = corner.x * cosine - corner.y * sine;
        float rotatedY = corner.x * sine + corner.y * cosine;
        headPixels.push_back({originX + (headCenterX + rotatedX) * unit, originY + (headCenterY + rotatedY) * unit});
    }
    smoothShapes.fillPolygon(headPixels.data(), headPixels.size(), TFT_WHITE);
}
