// Draws a board::DrawCommand list on the TFT: anti-aliased shapes (SmoothShapes) and fonts, text centred on its
// origin, the stand-in's turn-arrow shapes. The ESP32 has no PSRAM, so the frame is drawn
// band by band into two small sprites in turn, each pushed by DMA while the next is drawn.
#pragma once

#include <LovyanGFX.hpp>
#include <vector>

#include "../board/ESP32Renderer.h"
#include "SmoothShapes.h"

class TftRasterizer {
public:
    TftRasterizer(lgfx::LGFX_Device &display, int bandHeight);

    // Allocates the two band sprites and loads the smooth fonts; false when there is not enough RAM.
    bool allocateBand();
    // Receives one screen row of RGB565 pixels (high byte first) as it is pushed to the panel.
    using RowSink = void (*)(int row, const uint8_t *pixelBytes, size_t length);

    // With `screenshotSink`, also hands every screen row to it, top to bottom.
    void drawFrame(const board::DrawList &commands, RowSink screenshotSink = nullptr);

private:
    lgfx::LGFX_Device &display;
    lgfx::LGFX_Sprite firstBand;
    lgfx::LGFX_Sprite secondBand;
    lgfx::LGFX_Sprite *band = &firstBand;  // the one being drawn
    int bandHeight;
    int bandTop = 0;
    SmoothShapes smoothShapes;
    std::vector<SmoothShapes::Point> scratchPoints;
    // Anti-aliased fonts (SmoothFonts.h), smallest first; text uses the largest that fits.
    std::vector<const lgfx::IFont *> textFonts;
    // Large digits for the home screen clock; used only for text it has every character of.
    const lgfx::IFont *clockFont = nullptr;

    bool isInBand(const board::DrawCommand &command) const;
    void executeCommand(const board::DrawCommand &command);
    void convertToPixelCentres(const std::vector<board::PixelPoint> &points, uint8_t subpixelBits);
    void drawText(const board::DrawCommand &command);
    void drawTurnIcon(board::TurnCode turn, int originX, int originY, int size);
    void drawArrow(const std::vector<SmoothShapes::Point> &shaft, SmoothShapes::Point tip, float headingDegrees,
                   float originX, float originY, float unit, float strokeWidth);
};
