// Driver for Waveshare 2.9" e-Paper Module (B) V4 (SSD1680, 296x128,
// black/white/red) over SPI.
// Coordinates are landscape: x 0..295 left-to-right, y 0..127 top-to-bottom.
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "fonts.h"

#define EPD_WIDTH  296
#define EPD_HEIGHT 128

// Wiring (unchanged from the 2.13" panel):
//   ESP32 3V3 -> VCC, GND -> GND
#define EPD_PIN_MOSI 23
#define EPD_PIN_SCK  18
#define EPD_PIN_CS    5
#define EPD_PIN_DC   22
#define EPD_PIN_RST  21
#define EPD_PIN_BUSY  4

typedef enum {
    EPD_WHITE = 0,
    EPD_BLACK,
    EPD_RED,
} epd_color_t;

esp_err_t epd_init(void);

// Framebuffer drawing (nothing is shown until a display call)
void epd_clear(void);
void epd_set_pixel(int x, int y, epd_color_t color);
void epd_fill_rect(int x, int y, int w, int h, epd_color_t color);
void epd_hline(int x, int y, int w, epd_color_t color);
void epd_vline(int x, int y, int h, epd_color_t color);
void epd_rect(int x, int y, int w, int h, epd_color_t color);
// Text is drawn from (x, y) = top-left of the glyph box, using the hinted
// proportional fonts in fonts.h (font_ui, font_small).
void epd_draw_text(int x, int y, const char *s, const epd_font_t *f, epd_color_t color);
int  epd_text_width(const char *s, const epd_font_t *f);

// Colour updates: the panel has to flush red pigment every time, so both of
// these flash heavily for 11-16s no matter how little of the image changed.
esp_err_t epd_display(void);        // full waveform, best quality (~16s)
esp_err_t epd_display_fast(void);   // fast waveform, same colours (~11s)

// Black-and-white differential updates: about a second and barely a flicker,
// but they cannot change red pixels. Call epd_display_base() once to put an
// image on screen and establish the reference, then epd_display_partial()
// for each subsequent screen. Any red in the base image stays put until the
// next base/full refresh, so only use these when nothing is drawn in red.
esp_err_t epd_display_base(void);
esp_err_t epd_display_partial(void);

// Put the panel controller into deep sleep (call before ESP32 deep sleep)
void epd_sleep(void);
