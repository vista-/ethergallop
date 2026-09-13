#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================
// CONFIRMED pins for the LCD wiki 2.8" ESP32-S3 Display
// (ES3C28P/ES3N28P, https://www.lcdwiki.com/2.8inch_ESP32-S3_Display)
// -- sourced from that board's own published pin table, not
// placeholders. DISPLAY_UI_SPI_HOST / DISPLAY_UI_I2C_PORT are still
// just logical port choices (either can route to any of these GPIOs
// via the S3's GPIO matrix), update those only if they'd collide
// with another peripheral's port assignment.
// ============================================================

// --- ILI9341, 4-wire SPI ---
#define DISPLAY_UI_SPI_HOST      SPI2_HOST
#define DISPLAY_UI_PIN_MOSI      11
#define DISPLAY_UI_PIN_MISO      13 // this board wires a read-back line even though most ILI9341 use is write-only
#define DISPLAY_UI_PIN_SCLK      12
#define DISPLAY_UI_PIN_CS        10
#define DISPLAY_UI_PIN_DC        46
#define DISPLAY_UI_PIN_RST       -1 // shared with the ESP32-S3's own EN/reset line on this board, not a separate GPIO
#define DISPLAY_UI_PIN_BACKLIGHT 45

// --- FT6336G touch, I2C. This is the SAME physical bus this board
// exposes on its external 4-pin "IIC interface" connector (GND/3V3/
// SDA/SCL) -- any other I2C device you add on that connector shares
// this bus, at its own address, rather than needing a separate one.
// See the heads-up on sfp_dom's placeholder pins below. ---
#define DISPLAY_UI_I2C_PORT      I2C_NUM_1
#define DISPLAY_UI_PIN_TOUCH_SDA 16
#define DISPLAY_UI_PIN_TOUCH_SCL 15
#define DISPLAY_UI_PIN_TOUCH_RST 18
#define DISPLAY_UI_PIN_TOUCH_INT 17

#define DISPLAY_UI_H_RES 240
#define DISPLAY_UI_V_RES 320

/**
 * Brings up the ILI9341 panel over SPI, the FT6336G touch controller
 * over I2C (via esp_lcd_touch_ft5x06 -- FT6336 is part of that
 * register-compatible family, see components.espressif.com/esp_lcd_touch_ft5x06),
 * wires both into LVGL through esp_lvgl_port, and builds the base
 * screen: a top bar (back button top-left, hidden until detail views
 * exist; a retrigger button top-right) and a bottom lv_tabview with
 * one tab per diag_cmd-registered test (rfc2544/ptp/netdiag/sfp).
 * The retrigger button calls diag_cmd_run() for whichever tab is
 * active -- same mechanism the UART console in diag_console uses.
 *
 * Styling is intentionally instrument-like rather than app-like:
 * dark background, a single amber accent color, sharp (unrounded)
 * corners, and a blocky monospace font for numeric text -- see
 * apply_instrument_styles() in display_ui.c to retune the palette.
 */
esp_err_t display_ui_start(void);

#ifdef __cplusplus
}
#endif