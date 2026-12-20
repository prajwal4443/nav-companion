// The 2.8" ILI9341 240x320 module as wired on the bench (see ~/obsidian-vault/brain/learnings.md):
// display on HSPI (CS 15, DC 2, RST 4, MOSI 23, SCK 18, MISO 19), backlight PWM on GPIO 32.
// LovyanGFX, because TFT_eSPI 2.5.43 cannot draw text on ESP32 Arduino core 3.x.
#pragma once

#include <LovyanGFX.hpp>

// SPI write clock: 80 MHz / 3. At the panel's rated 40 MHz the bench's long jumper wires corrupt pixels, which
// sparkles on every redraw; the slower push still finishes inside the frame build, so the frame rate is unchanged.
constexpr uint32_t DISPLAY_SPI_WRITE_HZ = 26666667;

// The ILI9341 driver, able to send its setup list again without the reset pin. Waits in the list are cut to
// `maxWaitMillis`: the full ones (220 ms) are for a cold start, 5 ms is what the panel needs after leaving sleep
// before the next command.
class ResendablePanel : public lgfx::Panel_ILI9341 {
public:
    void resendSetup(uint32_t maxWaitMillis) {
        const uint8_t *commands = getInitCommands(0);
        for (;;) {
            uint8_t command = *commands++;
            uint8_t argumentCount = *commands++;
            if (command == 0xFF && argumentCount == 0xFF) break;
            writeCommand(command, 1);
            bool hasWait = (argumentCount & CMD_INIT_DELAY) != 0;
            argumentCount &= ~CMD_INIT_DELAY;
            for (; argumentCount > 0; argumentCount--) writeData(*commands++, 1);
            if (hasWait) delay(std::min<uint32_t>(*commands++, maxWaitMillis));
        }
    }
};

class NavDisplay : public lgfx::LGFX_Device {
    ResendablePanel panel;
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

    // Sends the panel its setup again (init's list, then colour format and orientation). A working panel shows no
    // change; one that reset itself (a power dip or a glitch on the long wires) shows plain white and ignores pixels
    // until it gets this. The panel cannot be read back on this wiring (its data-out reads 0), so the firmware calls
    // this every few seconds rather than on a detected fault. Not during a DMA push.
    void resendPanelSetup() {
        constexpr uint32_t MAX_WAIT_MILLIS = 5;
        startWrite();
        panel.resendSetup(MAX_WAIT_MILLIS);
        endWrite();
        // A reset panel is back in 18-bit colour and default orientation; this sends both again.
        setRotation(getRotation());
    }
};
