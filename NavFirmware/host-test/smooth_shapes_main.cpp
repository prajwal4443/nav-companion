// PC check of SmoothShapes: draws lines at many angles, discs, polygons and rounded rectangles band by band (as the
// board does, 40 rows at a time) and saves the 240 x 320 result as a binary PPM to inspect.
// Build: g++ -std=c++17 -O2 -I../src host-test/smooth_shapes_main.cpp src/firmware/SmoothShapes.cpp -o smooth_shapes
// Usage: smooth_shapes <output.ppm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "../src/firmware/SmoothShapes.h"

namespace {

constexpr int SCREEN_WIDTH = 240;
constexpr int SCREEN_HEIGHT = 320;
constexpr int BAND_HEIGHT = 40;
constexpr uint16_t BACKGROUND = 0x18E3;
constexpr uint16_t ROAD = 0x7BCF;
constexpr uint16_t ROUTE = 0x07FF;
constexpr uint16_t ROUTE_CASING = 0x02B2;
constexpr uint16_t ROOF = 0x4208;
constexpr uint16_t BANNER = 0x0B4B;
constexpr uint16_t WHITE = 0xFFFF;
constexpr uint16_t PUCK = 0x2A5F;

void drawScene(SmoothShapes &shapes) {
    shapes.fillRoundRect(4, 4, 232, 70, 10, BANNER);
    // A fan of thin and wide lines.
    for (int spoke = 0; spoke < 12; spoke++) {
        float angle = spoke * 3.14159265f / 24;
        SmoothShapes::Point line[] = {{20, 90}, {20 + 100 * std::cos(angle), 90 + 100 * std::sin(angle)}};
        shapes.strokePolyline(line, 2, spoke % 2 == 0 ? 6.0f : 10.0f, ROAD);
    }
    // A route with a bend, casing under it.
    SmoothShapes::Point route[] = {{180, 320}, {180, 200}, {170, 175}, {195, 120}, {205, 85}};
    shapes.strokePolyline(route, 5, 18, ROUTE_CASING);
    shapes.strokePolyline(route, 5, 12, ROUTE);
    // Tilted buildings.
    SmoothShapes::Point building[] = {{40, 230}, {85, 215}, {97, 252}, {52, 268}};
    shapes.fillPolygon(building, 4, ROOF);
    SmoothShapes::Point triangle[] = {{110, 300}, {150, 210}, {160, 305}};
    shapes.fillPolygon(triangle, 3, ROOF);
    // Off the left edge.
    SmoothShapes::Point clipped[] = {{-30, 280}, {30, 290}, {-10, 318}};
    shapes.fillPolygon(clipped, 3, WHITE);
    shapes.fillCircle(180.5f, 260.5f, 16.5f, WHITE);
    shapes.fillCircle(180.5f, 260.5f, 14.5f, PUCK);
}

}  // namespace

int main(int argumentCount, char **arguments) {
    if (argumentCount != 2) {
        std::fprintf(stderr, "usage: smooth_shapes <output.ppm>\n");
        return 2;
    }
    std::vector<uint16_t> screen(SCREEN_WIDTH * SCREEN_HEIGHT);
    std::vector<uint16_t> band(SCREEN_WIDTH * BAND_HEIGHT);
    SmoothShapes shapes;
    uint16_t panelBackground = static_cast<uint16_t>((BACKGROUND >> 8) | (BACKGROUND << 8));
    for (int bandTop = 0; bandTop < SCREEN_HEIGHT; bandTop += BAND_HEIGHT) {
        std::fill(band.begin(), band.end(), panelBackground);
        shapes.setTarget(band.data(), SCREEN_WIDTH, bandTop, BAND_HEIGHT);
        drawScene(shapes);
        std::copy(band.begin(), band.end(), screen.begin() + bandTop * SCREEN_WIDTH);
    }
    std::FILE *output = std::fopen(arguments[1], "wb");
    if (output == nullptr) return 1;
    std::fprintf(output, "P6\n%d %d\n255\n", SCREEN_WIDTH, SCREEN_HEIGHT);
    for (uint16_t panelPixel : screen) {
        uint16_t pixel = static_cast<uint16_t>((panelPixel >> 8) | (panelPixel << 8));
        unsigned char rgb[] = {static_cast<unsigned char>(((pixel >> 11) & 0x1F) * 255 / 31),
                               static_cast<unsigned char>(((pixel >> 5) & 0x3F) * 255 / 63),
                               static_cast<unsigned char>((pixel & 0x1F) * 255 / 31)};
        std::fwrite(rgb, 1, 3, output);
    }
    std::fclose(output);
    return 0;
}
