// Draws a board::DrawCommand list on the TFT the way the Android stand-in's TftScreenView does: shapes without
// anti-aliasing, text centred on its origin, the same turn-arrow shapes. The ESP32 has no PSRAM, so the frame is drawn
// band by band into one small sprite and each band is pushed as it is finished.
#pragma once

#include <LovyanGFX.hpp>
#include <vector>

#include "../board/ESP32Renderer.h"

class TftRasterizer {
public:
    TftRasterizer(lgfx::LGFX_Device &display, int bandHeight);

    // Allocates the band sprite and loads the smooth fonts; false when there is not enough RAM.
    bool allocateBand();
    // Receives one screen row of RGB565 pixels (high byte first) as it is pushed to the panel.
    using RowSink = void (*)(int row, const uint8_t *pixelBytes, size_t length);

    // With `screenshotSink`, also hands every screen row to it, top to bottom.
    void drawFrame(const board::DrawList &commands, RowSink screenshotSink = nullptr);

private:
    struct FloatPoint {
        float x;
        float y;
    };

    lgfx::LGFX_Device &display;
    lgfx::LGFX_Sprite band;
    int bandHeight;
    int bandTop = 0;
    std::vector<float> rowCrossings;
    std::vector<FloatPoint> scratchPoints;
    // Anti-aliased fonts (SmoothFonts.h), smallest first; text uses the largest that fits.
    std::vector<const lgfx::IFont *> textFonts;
    // Large digits for the home screen clock; used only for text it has every character of.
    const lgfx::IFont *clockFont = nullptr;

    bool isInBand(const board::DrawCommand &command) const;
    void executeCommand(const board::DrawCommand &command);
    void fillPolygon(const std::vector<FloatPoint> &points, uint16_t color);
    void drawThickPolyline(const std::vector<FloatPoint> &points, float width, uint16_t color);
    void drawText(const board::DrawCommand &command);
    void drawTurnIcon(board::TurnCode turn, int originX, int originY, int size);
    void drawArrow(const std::vector<FloatPoint> &shaft, FloatPoint tip, float headingDegrees, float originX, float originY,
                   float unit, float strokeWidth);
};
