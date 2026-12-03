#include <string.h>
#include "epd29b.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

static const char *TAG = "epd29b";

// Panel RAM is portrait: 128 wide (exactly 16 bytes/row) by 296 tall.
#define PORTRAIT_W  128
#define PORTRAIT_H  296
#define LINE_BYTES  (PORTRAIT_W / 8)
#define FB_SIZE     (LINE_BYTES * PORTRAIT_H)

// Stored in the panel's own bit polarity so both buffers ship as-is:
//   fb_black: 0 = black ink, 1 = white
//   fb_red:   1 = red ink,   0 = none  (SSD1680 wants red RAM inverted
//                                       relative to the black RAM)
static uint8_t fb_black[FB_SIZE];
static uint8_t fb_red[FB_SIZE];
static spi_device_handle_t spi;

static esp_err_t epd_cmd(uint8_t cmd)
{
    gpio_set_level(EPD_PIN_DC, 0);
    spi_transaction_t t = {
        .length = 8,
        .flags = SPI_TRANS_USE_TXDATA,
        .tx_data = { cmd },
    };
    return spi_device_polling_transmit(spi, &t);
}

static esp_err_t epd_data(const uint8_t *data, int len)
{
    gpio_set_level(EPD_PIN_DC, 1);
    spi_transaction_t t = {
        .length = (size_t)len * 8,
        .tx_buffer = data,
    };
    return spi_device_polling_transmit(spi, &t);
}

static esp_err_t epd_cmd_data(uint8_t cmd, const uint8_t *data, int len)
{
    esp_err_t err = epd_cmd(cmd);
    if (err == ESP_OK && len > 0) {
        err = epd_data(data, len);
    }
    return err;
}

// SSD1680 BUSY is high while the controller is working. A three-colour full
// refresh takes ~15s, so allow generous time before giving up.
static void epd_wait_busy(void)
{
    int waited = 0;
    while (gpio_get_level(EPD_PIN_BUSY) == 1) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (++waited > 4000) {   // 40s guard so a wiring fault can't hang forever
            ESP_LOGW(TAG, "BUSY pin stuck high - check wiring (GPIO %d)", EPD_PIN_BUSY);
            return;
        }
    }
}

static void epd_reset(void)
{
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
}

// Geometry shared by the normal and fast init sequences
static void epd_setup_ram_window(void)
{
    const uint8_t last_lo = (PORTRAIT_H - 1) % 256;   // 295 -> 0x27
    const uint8_t last_hi = (PORTRAIT_H - 1) / 256;   //        0x01

    ESP_ERROR_CHECK(epd_cmd_data(0x01, (const uint8_t[]){ last_lo, last_hi, 0x00 }, 3));
    ESP_ERROR_CHECK(epd_cmd_data(0x11, (const uint8_t[]){ 0x03 }, 1));   // data entry: x+, y+
    ESP_ERROR_CHECK(epd_cmd_data(0x44, (const uint8_t[]){ 0x00, LINE_BYTES - 1 }, 2));
    ESP_ERROR_CHECK(epd_cmd_data(0x45, (const uint8_t[]){ 0x00, 0x00, last_lo, last_hi }, 4));
    ESP_ERROR_CHECK(epd_cmd_data(0x4E, (const uint8_t[]){ 0x00 }, 1));
    ESP_ERROR_CHECK(epd_cmd_data(0x4F, (const uint8_t[]){ 0x00, 0x00 }, 2));
}

// Standard init: full three-colour waveform
static void epd_panel_init(void)
{
    epd_reset();
    epd_wait_busy();
    ESP_ERROR_CHECK(epd_cmd(0x12));   // SWRESET
    epd_wait_busy();

    epd_setup_ram_window();
    ESP_ERROR_CHECK(epd_cmd_data(0x3C, (const uint8_t[]){ 0x05 }, 1));         // border
    ESP_ERROR_CHECK(epd_cmd_data(0x21, (const uint8_t[]){ 0x00, 0x80 }, 2));   // update control
    ESP_ERROR_CHECK(epd_cmd_data(0x18, (const uint8_t[]){ 0x80 }, 1));         // internal temp sensor
    epd_wait_busy();
}

// Fast init: overrides the temperature register to pick a quicker waveform
static void epd_panel_init_fast(void)
{
    epd_reset();
    epd_wait_busy();
    ESP_ERROR_CHECK(epd_cmd(0x12));   // SWRESET
    epd_wait_busy();

    ESP_ERROR_CHECK(epd_cmd_data(0x18, (const uint8_t[]){ 0x80 }, 1));
    ESP_ERROR_CHECK(epd_cmd_data(0x22, (const uint8_t[]){ 0xB1 }, 1));   // load temperature
    ESP_ERROR_CHECK(epd_cmd(0x20));
    epd_wait_busy();

    ESP_ERROR_CHECK(epd_cmd_data(0x1A, (const uint8_t[]){ 0x5A, 0x00 }, 2)); // write temp register
    ESP_ERROR_CHECK(epd_cmd_data(0x22, (const uint8_t[]){ 0x91 }, 1));
    ESP_ERROR_CHECK(epd_cmd(0x20));
    epd_wait_busy();

    epd_setup_ram_window();
    epd_wait_busy();
}

esp_err_t epd_init(void)
{
    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << EPD_PIN_DC) | (1ULL << EPD_PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&out_cfg));
    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << EPD_PIN_BUSY),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&in_cfg));

    spi_bus_config_t buscfg = {
        .mosi_io_num = EPD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = EPD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = FB_SIZE,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 10 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = EPD_PIN_CS,
        .queue_size = 4,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI3_HOST, &devcfg, &spi));

    epd_panel_init();
    epd_clear();
    return ESP_OK;
}

void epd_clear(void)
{
    memset(fb_black, 0xFF, sizeof(fb_black));   // all white
    memset(fb_red, 0x00, sizeof(fb_red));       // no red
}

void epd_set_pixel(int x, int y, epd_color_t color)
{
    if (x < 0 || x >= EPD_WIDTH || y < 0 || y >= EPD_HEIGHT) {
        return;
    }
#if CONFIG_STOCK_ROTATE_180
    x = EPD_WIDTH - 1 - x;
    y = EPD_HEIGHT - 1 - y;
#endif
    // landscape -> portrait RAM
    int px = PORTRAIT_W - 1 - y;
    int py = x;
    int idx = py * LINE_BYTES + px / 8;
    uint8_t mask = 0x80 >> (px & 7);

    // every pixel writes both planes so a colour change fully replaces the old
    if (color == EPD_BLACK) {
        fb_black[idx] &= ~mask;
        fb_red[idx] &= ~mask;
    } else if (color == EPD_RED) {
        fb_black[idx] |= mask;
        fb_red[idx] |= mask;
    } else {
        fb_black[idx] |= mask;
        fb_red[idx] &= ~mask;
    }
}

void epd_fill_rect(int x, int y, int w, int h, epd_color_t color)
{
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            epd_set_pixel(x + i, y + j, color);
        }
    }
}

void epd_hline(int x, int y, int w, epd_color_t color)
{
    epd_fill_rect(x, y, w, 1, color);
}

void epd_vline(int x, int y, int h, epd_color_t color)
{
    epd_fill_rect(x, y, 1, h, color);
}

void epd_rect(int x, int y, int w, int h, epd_color_t color)
{
    epd_hline(x, y, w, color);
    epd_hline(x, y + h - 1, w, color);
    epd_vline(x, y, h, color);
    epd_vline(x + w - 1, y, h, color);
}

#define GLYPH_BYTES_PER_ROW 3
#define GLYPH_COLS          (GLYPH_BYTES_PER_ROW * 8)

static void epd_draw_glyph(int x, int y, char c, const epd_font_t *f, epd_color_t color)
{
    if (c < 32 || c > 126) {
        c = '?';
    }
    const uint8_t *rows = f->bitmaps + ((c - 32) * f->height * GLYPH_BYTES_PER_ROW);
    for (int row = 0; row < f->height; row++) {
        const uint8_t *r = rows + row * GLYPH_BYTES_PER_ROW;
        for (int col = 0; col < GLYPH_COLS; col++) {
            if (r[col / 8] & (0x80 >> (col & 7))) {
                epd_set_pixel(x + col, y + row, color);
            }
        }
    }
}

void epd_draw_text(int x, int y, const char *s, const epd_font_t *f, epd_color_t color)
{
    for (; *s; s++) {
        char c = (*s < 32 || *s > 126) ? '?' : *s;
        epd_draw_glyph(x, y, c, f, color);
        x += f->advance[c - 32];
    }
}

int epd_text_width(const char *s, const epd_font_t *f)
{
    int w = 0;
    for (; *s; s++) {
        char c = (*s < 32 || *s > 126) ? '?' : *s;
        w += f->advance[c - 32];
    }
    return w;
}

static esp_err_t epd_send_buffers(void)
{
    esp_err_t err = epd_cmd_data(0x24, fb_black, sizeof(fb_black));
    if (err != ESP_OK) {
        return err;
    }
    return epd_cmd_data(0x26, fb_red, sizeof(fb_red));
}

static esp_err_t epd_refresh(uint8_t mode, const char *what)
{
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = epd_send_buffers();
    if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(epd_cmd_data(0x22, &mode, 1));
    ESP_ERROR_CHECK(epd_cmd(0x20));
    epd_wait_busy();
    ESP_LOGI(TAG, "%s refresh took %lld ms", what, (esp_timer_get_time() - t0) / 1000);
    return ESP_OK;
}

esp_err_t epd_display(void)
{
    epd_panel_init();
    return epd_refresh(0xF7, "full");
}

esp_err_t epd_display_fast(void)
{
    epd_panel_init_fast();
    return epd_refresh(0xC7, "fast");
}

// Show the image and leave both RAM planes holding it, so the controller can
// diff against it during subsequent partial updates.
esp_err_t epd_display_base(void)
{
    int64_t t0 = esp_timer_get_time();
    epd_panel_init();

    esp_err_t err = epd_send_buffers();
    if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(epd_cmd_data(0x22, (const uint8_t[]){ 0xF4 }, 1));
    ESP_ERROR_CHECK(epd_cmd(0x20));
    epd_wait_busy();

    // reference image = every pixel currently carrying ink, in both planes
    static uint8_t combined[FB_SIZE];
    for (int i = 0; i < FB_SIZE; i++) {
        combined[i] = fb_black[i] & ~fb_red[i];
    }
    ESP_ERROR_CHECK(epd_cmd_data(0x24, combined, sizeof(combined)));
    ESP_ERROR_CHECK(epd_cmd_data(0x26, combined, sizeof(combined)));

    ESP_LOGI(TAG, "base refresh took %lld ms", (esp_timer_get_time() - t0) / 1000);
    return ESP_OK;
}

// Differential black/white update - no reset, no red, minimal flicker
esp_err_t epd_display_partial(void)
{
    int64_t t0 = esp_timer_get_time();

    ESP_ERROR_CHECK(epd_cmd_data(0x3C, (const uint8_t[]){ 0x80 }, 1));   // border: no change
    epd_setup_ram_window();

    esp_err_t err = epd_cmd_data(0x24, fb_black, sizeof(fb_black));
    if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(epd_cmd_data(0x22, (const uint8_t[]){ 0x1C }, 1));
    ESP_ERROR_CHECK(epd_cmd(0x20));
    epd_wait_busy();

    // The controller diffs 0x24 against the reference in 0x26. Bring the
    // reference up to what is now on screen, otherwise the next partial
    // diffs against a stale frame and leaves its pixels behind.
    epd_setup_ram_window();
    ESP_ERROR_CHECK(epd_cmd_data(0x26, fb_black, sizeof(fb_black)));

    ESP_LOGI(TAG, "partial refresh took %lld ms", (esp_timer_get_time() - t0) / 1000);
    return ESP_OK;
}

void epd_sleep(void)
{
    epd_cmd_data(0x10, (const uint8_t[]){ 0x01 }, 1);
}
