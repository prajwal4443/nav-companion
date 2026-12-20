#pragma once

#include <deque>
#include <string>
#include <vector>

#include "ESP32Core.h"
#include "Geometry.h"
#include "NavFrame.h"

namespace board {

// One primitive the TFT draws. Colours are RGB565.
// Text: `origin` is the centre of the text box; width is 6 px per character at size 8 (the classic 6×8 GLCD font),
// scaling linearly with size. `angleDegrees` rotates clockwise from horizontal.
struct DrawCommand {
    enum class Kind : uint8_t { FILL_RECT, FILL_POLYGON, POLYLINE, FILL_CIRCLE, TEXT, TURN_ICON };
    // 16-bit fields (screen pixels, RGB565 colours): a dense frame holds hundreds of commands in a small heap.
    // TEXT is centred on (x, y), in a font whose line fits the width estimateTextWidth gives; with a `width`, it
    // starts at x instead and the font only has to fit that width.
    Kind kind = Kind::FILL_RECT;
    int16_t x = 0;
    int16_t y = 0;
    int16_t width = 0;
    int16_t height = 0;
    uint16_t color = 0;
    int16_t cornerRadius = 0;
    int16_t radius = 0;
    int16_t size = 0;
    int16_t angleDegrees = 0;
    TurnCode turn = TurnCode::STRAIGHT;
    // FILL_POLYGON and POLYLINE points are in 1/2^subpixelBits pixel steps: the map places its lines and buildings
    // between whole pixels, so their anti-aliased edges glide as the map turns instead of jumping a pixel at a time.
    uint8_t subpixelBits = 0;
    std::vector<PixelPoint> points;
    std::string text;

    // Same text as Swift's "\(command)" (minus the module prefix), so the renderers can be diffed.
    std::string describe() const;
};

// A frame's draw commands. A deque keeps them in small blocks: a dense map gives hundreds of commands, and one
// contiguous array of them (80 bytes each, doubling as it grows) needs a block the ESP32's fragmented heap may not have.
using DrawList = std::deque<DrawCommand>;

namespace ESP32Palette {
// Made to read in sunlight: near-black ground, buildings in dim slate that stay back, roads bright and neutral (major
// near white, minor mid grey) so the street pattern stands out, and the route the only saturated colour.
constexpr int MAP_BACKGROUND = 0x10C3;  // #14181C
// 3D buildings: the walls a shade above the background, the roofs lighter (well below the minor roads).
constexpr int BUILDING_WALL = 0x2166;  // #262D36
constexpr int BUILDING_ROOF = 0x3A2A;  // #3B4552
constexpr int MINOR_ROAD = 0x94B4;     // #9097A0
constexpr int MAJOR_ROAD = 0xEF7E;     // #ECEFF2
constexpr int ROUTE = 0x07FF;
constexpr int ROUTE_CASING = 0x02B2;
// The route already ridden: muted steel blue on a dark edge, apart from the cyan route ahead and the grey roads.
constexpr int PASSED_ROUTE = 0x6C75;         // #6E8FA8
constexpr int PASSED_ROUTE_CASING = 0x29C9;  // #2A3A48
constexpr int BANNER = 0x0B4B;
constexpr int THEN_TAB = 0x0A69;
constexpr int ETA_GREEN = 0x3E68;
constexpr int PUCK = 0x2A5F;
constexpr int WHITE = 0xFFFF;
constexpr int BLACK = 0x0000;
constexpr int GREY = 0x8410;
constexpr int POI_DOT = 0xFC60;
constexpr int NOTIFICATION_CARD = 0x2124;
constexpr int NOTIFICATION_BANNER = 0x2965;
constexpr int DIVIDER = 0x2945;
constexpr int LIGHT_GREY = 0xC618;
// Calls: missed-call text, and the ringing screen's Decline / Answer buttons.
constexpr int MISSED_CALL = 0xFA8A;
constexpr int DECLINE_RED = 0xD8A3;
constexpr int ANSWER_GREEN = 0x2DE7;
constexpr int POI_TEXT = 0xFE8C;
constexpr int AREA_TEXT = 0x9CF3;
// The dark plate behind every map name, so text reads over roads and buildings.
constexpr int LABEL_PLATE = 0x0841;
}  // namespace ESP32Palette

// One physical screen. The layout was designed for the 128×160 ST7735; `scale` multiplies its fixed sizes
// (banner, line widths, icons, UI text) for a bigger panel. Map names use their own `labelTextSize`.
struct DisplayProfile {
    const char *name;
    int width;
    int height;
    int scale;
    int labelTextSize;
    bool hasSmoothText;

    int calculateBannerHeight() const { return 38 * scale; }
    int calculateMapTop() const { return calculateBannerHeight(); }
    int calculateMapBottom() const { return height - 22 * scale; }
    PixelPoint calculateRiderPixel() const { return {width / 2, calculateMapBottom() - 22 * scale}; }

    static const DisplayProfile ST7735_1_8;
    static const DisplayProfile ILI9341_2_8;
    // Pixel-mode packets carry points for the 128×160 layout; other screens scale them.
    static constexpr int PACKET_WIDTH = 128;
    static constexpr int PACKET_HEIGHT = 160;
};

namespace ESP32Renderer {
// Where the last map frame's build time went, in microseconds, and whether it ran short of RAM (for the board's
// serial report).
struct BuildReport {
    long sectionMicros = 0;   // reading and projecting buildings, roads, names and the route; of which:
    long buildingMicros = 0;  //   buildings
    long roadMicros = 0;      //   roads
    long labelMicros = 0;     // placing names
    bool wasTrimmed = false;  // RAM ran low, so some buildings, roads or names were left out
};
extern BuildReport lastBuildReport;

// Set by the firmware: true when RAM is nearly gone. The frame being built then stops adding map features, so a
// dense map costs some buildings instead of a failed allocation, which on the ESP32 can abort before it is caught.
// Null (the default, and on the PC) means never low.
extern bool (*isMemoryLow)();

// The parts of building a map frame, in order: reading the visible sections (buildings, roads, name candidates),
// placing names, assembling the draw list, and the rest of the frame (banner, ETA bar, overlays).
enum class BuildStage : uint8_t { READING, LABELS, ASSEMBLING, FINISHING };
constexpr int BUILD_STAGE_COUNT = 4;
// Set by the firmware: called as a map frame enters each stage, for its RAM readings. Null on the PC.
extern void (*markBuildStage)(BuildStage);
// Set by the firmware: false leaves the 3D buildings out of every frame. When RAM keeps running short, a map without
// buildings every frame is steadier than one whose buildings and roads come and go from frame to frame.
extern bool areBuildingsShown;

// Turns the board's state into the ordered draw list for one frame. A port of ESP32Renderer.swift / .kt.
DrawList buildDrawList(ESP32Core &core, double nowSeconds, const DisplayProfile &profile);
// Acts on a touch, against the layout buildDrawList draws. A ringing call's screen takes every touch (tap Decline
// / Answer, swipe sideways to hide it). Otherwise: tap the banner to open it, swipe it sideways to put it away; swipe
// down from the top edge for the list, whose header switches between Notifications and Calls (X closes); tap a row to
// open it, swipe it sideways to remove it, "Clear all" at the bottom left; swipe up from the bottom to close. On the
// home screen a tap above the music card opens the recent places; a tap on one starts the route to it.
void handleGesture(ESP32Core &core, const TouchGesture &gesture, double nowSeconds, const DisplayProfile &profile);

double estimateTextWidth(const std::string &text, int size);
std::vector<std::string> listNameVariants(const std::string &name, int maxCharacters);
std::string formatTurnDistance(int meters, TurnCode turn);
std::string formatDistance(int meters);
std::string formatDuration(int seconds);
// "HH:mm" packet clock plus the remaining seconds, as an arrival time in the phone's 12/24-hour style ("1:05" or
// "13:05", no AM/PM); empty when unparsable.
std::string calculateArrivalTime(const std::string &clock, int remainingSeconds, bool uses24HourClock);
}  // namespace ESP32Renderer

}  // namespace board
