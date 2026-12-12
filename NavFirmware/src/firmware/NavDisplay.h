// The 2.8" ILI9341 240x320 module as wired on the bench (see ~/obsidian-vault/brain/learnings.md):
// display on HSPI (CS 15, DC 2, RST 4, MOSI 23, SCK 18, MISO 19), backlight PWM on GPIO 32.
// LovyanGFX, because TFT_eSPI 2.5.43 cannot draw text on ESP32 Arduino core 3.x.
#pragma once

#include <LovyanGFX.hpp>

// SPI write clock: 80 MHz / 3. At the panel's rated 40 MHz the bench's long jumper wires corrupt pixels, which
// sparkles on every redraw; the slower push still finishes inside the frame build, so the frame rate is unchanged.
constexpr uint32_t DISPLAY_SPI_WRITE_HZ = 26666667;

class NavDisplay : public lgfx::LGFX_Device {
    lgfx::Panel_ILI9341 panel;
    lgfx::Bus_SPI displayBus;
    lgfx::Light_PWM backlight;

public:
    NavDisplay() {
        auto busConfig = displayBus.config();
        busConfig.spi_host = HSPI_HOST;
        busConfig.spi_mode = 0;
        busConfig.freq_write = DISPLAY_SPI_WRITE_HZ;
        busConfig.freq_read = 6000000;
        busConfig.pin_sclk = 18;
        busConfig.pin_mosi = 23;
        busConfig.pin_miso = 19;
        busConfig.pin_dc = 2;
        busConfig.dma_channel = SPI_DMA_CH_AUTO;
        displayBus.config(busConfig);
        panel.setBus(&displayBus);

        auto panelConfig = panel.config();
        panelConfig.pin_cs = 15;
        panelConfig.pin_rst = 4;
        panelConfig.pin_busy = -1;
        panelConfig.panel_width = 240;
        panelConfig.panel_height = 320;
        panelConfig.readable = true;
        panelConfig.bus_shared = false;
        panel.config(panelConfig);

        auto backlightConfig = backlight.config();
        backlightConfig.pin_bl = 32;
        backlightConfig.invert = false;
        backlightConfig.freq = 44100;
        backlightConfig.pwm_channel = 7;
        backlight.config(backlightConfig);
        panel.setLight(&backlight);

        setPanel(&panel);
    }
};
