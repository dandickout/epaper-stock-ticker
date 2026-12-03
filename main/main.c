// E-paper stock ticker: fetches candles from Yahoo Finance (including
// pre-market and after-hours sessions) and shows a candlestick chart per
// symbol. Auto-rotates through the symbols until a prev/next button is
// pressed, after which the selection is manual. A third button cycles the
// chart timespan presets instantly: every refresh fetches 5m, 15m and 60m
// candles, and the 30m view is aggregated locally from 15m.
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_sleep.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "epd29b.h"
#include "sdkconfig.h"

static const char *TAG = "stock_ticker";

// bool Kconfig symbols are undefined (not 0) when disabled
#ifndef CONFIG_STOCK_EXTENDED_HOURS
#define CONFIG_STOCK_EXTENDED_HOURS 0
#endif
#ifndef CONFIG_STOCK_USE_RED
#define CONFIG_STOCK_USE_RED 0
#endif

// Red costs ~11s of flashing per update; without it the panel can use
// flicker-free differential refreshes instead.
#if CONFIG_STOCK_USE_RED
#define COLOR_DOWN EPD_RED
#else
#define COLOR_DOWN EPD_BLACK
#endif

#define MAX_SYMBOLS        4
#define MAX_C5             48            // 4h of 5m candles
#define MAX_C15            96            // 24h of 15m candles (also feeds 30m view)
#define MAX_C60            48            // 48h of 60m candles
#define MAX_DISP           48            // every preset displays 48 candles
#define WIFI_MAX_RETRIES   8
#define FULL_REFRESH_EVERY 12            // full-waveform refresh every N fast ones

// Buttons: momentary switches between the GPIO and GND (internal pull-ups)
#define PIN_BTN_PREV  25  // back one ticker (enters manual mode)
#define PIN_BTN_NEXT  26  // forward one ticker (enters manual mode)
#define PIN_BTN_SPAN  27  // cycle chart timespan presets
#define PIN_BTN_POWER 33  // clear screen + deep sleep; same button wakes
                          // (must be an RTC-capable GPIO for ext0 wakeup)

typedef struct {
    float o, h, l, c;
    bool ext;             // candle is outside regular trading hours
} candle_t;

typedef struct {
    char symbol[12];
    double price;
    double change;        // absolute move, in the same session as `percent`
    double percent;
    char tag[4];          // "PRE" / "AH" / "" for the header
    candle_t c5[MAX_C5];
    int n5;
    candle_t c15[MAX_C15];
    int n15;
    candle_t c60[MAX_C60];
    int n60;
    bool valid;
} quote_t;

// Chart timespan presets cycled by the SPAN button. hours count hours of
// trading data including extended sessions (4am-8pm ET on a full weekday).
typedef enum { SRC_5M, SRC_15M, SRC_60M } src_t;

typedef struct {
    int hours;
    int minutes;    // displayed candle interval (for the gutter label)
    src_t src;
    int group;      // source candles per displayed candle
    int count;      // displayed candles
} preset_t;

static const preset_t k_presets[] = {
    {  4,  5, SRC_5M,  1, 48 },
    { 12, 15, SRC_15M, 1, 48 },
    { 24, 30, SRC_15M, 2, 48 },
    { 48, 60, SRC_60M, 1, 48 },
};
#define NUM_PRESETS (sizeof(k_presets) / sizeof(k_presets[0]))

// RTC slow memory survives deep sleep (power button), so the device wakes
// with the same view it was showing; zeroed on a real power-on
RTC_DATA_ATTR static int s_preset;    // index into k_presets
RTC_DATA_ATTR static int s_cur;       // displayed symbol index
RTC_DATA_ATTR static bool s_manual;   // prev/next pressed: stop auto-rotating

/* ---------------- WiFi ---------------- */

static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0
static int s_retry_num;

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        s_retry_num++;
        ESP_LOGI(TAG, "WiFi disconnected, reconnect attempt %d", s_retry_num);
        esp_wifi_connect();   // keep trying forever; the display shows stale data meanwhile
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = { 0 };
    strlcpy((char *)wifi_config.sta.ssid, CONFIG_STOCK_WIFI_SSID, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, CONFIG_STOCK_WIFI_PASSWORD, sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static bool wifi_wait_connected(int timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

/* ---------------- Buttons ---------------- */

typedef enum { BTN_NONE, BTN_PREV, BTN_NEXT, BTN_SPAN, BTN_POWER } button_t;

static void buttons_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_BTN_PREV) | (1ULL << PIN_BTN_NEXT) |
                        (1ULL << PIN_BTN_SPAN) | (1ULL << PIN_BTN_POWER),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
}

// Debounced poll; returns after the button is released so one press = one event
static button_t button_poll(void)
{
    static const struct { int pin; button_t btn; } map[] = {
        { PIN_BTN_PREV, BTN_PREV },
        { PIN_BTN_NEXT, BTN_NEXT },
        { PIN_BTN_SPAN, BTN_SPAN },
        { PIN_BTN_POWER, BTN_POWER },
    };
    for (int i = 0; i < 4; i++) {
        if (gpio_get_level(map[i].pin) == 0) {
            vTaskDelay(pdMS_TO_TICKS(30));
            if (gpio_get_level(map[i].pin) != 0) {
                continue;   // bounce
            }
            int held = 0;
            while (gpio_get_level(map[i].pin) == 0 && held++ < 300) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            return map[i].btn;
        }
    }
    return BTN_NONE;
}

/* ---------------- Yahoo Finance ---------------- */

typedef struct {
    char *buf;
    int cap;
    int len;
} http_body_t;

// the largest response (5m/2d with pre+post sessions) is ~30KB; leave headroom
static char s_http_buf[49152];

static esp_err_t http_event_cb(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        http_body_t *body = (http_body_t *)evt->user_data;
        int space = body->cap - 1 - body->len;
        int copy = evt->data_len < space ? evt->data_len : space;
        if (copy > 0) {
            memcpy(body->buf + body->len, evt->data, copy);
            body->len += copy;
            body->buf[body->len] = '\0';
        }
    }
    return ESP_OK;
}

static double json_num(const cJSON *obj, const char *key, double fallback)
{
    const cJSON *item = cJSON_GetObjectItem(obj, key);
    return cJSON_IsNumber(item) ? item->valuedouble : fallback;
}

static double json_num_at(const cJSON *arr, int idx)
{
    const cJSON *item = cJSON_GetArrayItem(arr, idx);
    return cJSON_IsNumber(item) ? item->valuedouble : 0;
}

// Fetch one candle series (with pre/post-market sessions) into dest,
// chronological, newest last. Also updates the quote's header fields: the
// latest trade price, its session tag, and the change %. Callers should
// order calls coarsest-first so the finest granularity wins the header.
static bool fetch_candles(quote_t *q, int interval_min, const char *range,
                          candle_t *dest, int max, int *count_out)
{
    *count_out = 0;

    char url[176];
    snprintf(url, sizeof(url),
             "https://query1.finance.yahoo.com/v8/finance/chart/%s"
             "?interval=%dm&range=%s&includePrePost=%s",
             q->symbol, interval_min, range,
             CONFIG_STOCK_EXTENDED_HOURS ? "true" : "false");

    http_body_t body = { .buf = s_http_buf, .cap = sizeof(s_http_buf) };
    s_http_buf[0] = '\0';
    esp_http_client_config_t config = {
        .url = url,
        .event_handler = http_event_cb,
        .user_data = &body,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    // Yahoo rejects some non-browser user agents
    esp_http_client_set_header(client, "User-Agent",
                               "Mozilla/5.0 (Windows NT 10.0; Win64; x64)");
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: HTTP request failed: %s", q->symbol, esp_err_to_name(err));
        return false;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "%s: HTTP status %d: %.128s", q->symbol, status, body.buf);
        return false;
    }

    bool ok = false;
    cJSON *root = cJSON_Parse(body.buf);
    if (!root) {
        ESP_LOGE(TAG, "%s: bad JSON (%d bytes, truncated?)", q->symbol, body.len);
        return false;
    }

    do {
        cJSON *chart = cJSON_GetObjectItem(root, "chart");
        cJSON *result = cJSON_GetArrayItem(cJSON_GetObjectItem(chart, "result"), 0);
        if (!result) {
            ESP_LOGE(TAG, "%s: no result (unknown symbol?)", q->symbol);
            break;
        }

        cJSON *meta = cJSON_GetObjectItem(result, "meta");
        double reg_price = json_num(meta, "regularMarketPrice", 0);
        double prev_close = json_num(meta, "previousClose",
                                     json_num(meta, "chartPreviousClose", 0));
        if (reg_price <= 0) {
            ESP_LOGE(TAG, "%s: no market price in response", q->symbol);
            break;
        }

        // regular session bounds as seconds-of-day in exchange local time,
        // for classifying candles as pre-market / regular / after-hours
        long gmtoff = (long)json_num(meta, "gmtoffset", 0);
        cJSON *period = cJSON_GetObjectItem(
            cJSON_GetObjectItem(meta, "currentTradingPeriod"), "regular");
        long reg_start = ((long)json_num(period, "start", 0) + gmtoff) % 86400;
        long reg_end = ((long)json_num(period, "end", 0) + gmtoff) % 86400;

        cJSON *ja_ts = cJSON_GetObjectItem(result, "timestamp");
        cJSON *ohlc = cJSON_GetArrayItem(
            cJSON_GetObjectItem(cJSON_GetObjectItem(result, "indicators"), "quote"), 0);
        cJSON *ja_o = cJSON_GetObjectItem(ohlc, "open");
        cJSON *ja_h = cJSON_GetObjectItem(ohlc, "high");
        cJSON *ja_l = cJSON_GetObjectItem(ohlc, "low");
        cJSON *ja_c = cJSON_GetObjectItem(ohlc, "close");
        int total = cJSON_GetArraySize(ja_c);

        // walk backwards from the newest candle, skipping incomplete (null)
        // ones (static: too big for the main task stack; single-task use)
        static candle_t newest_first[MAX_C15];
        int want = max < MAX_C15 ? max : MAX_C15;
        int got = 0;
        long newest_sec = -1;
        for (int i = total - 1; i >= 0 && got < want; i--) {
            cJSON *o = cJSON_GetArrayItem(ja_o, i);
            cJSON *h = cJSON_GetArrayItem(ja_h, i);
            cJSON *l = cJSON_GetArrayItem(ja_l, i);
            cJSON *c = cJSON_GetArrayItem(ja_c, i);
            if (cJSON_IsNumber(o) && cJSON_IsNumber(h) &&
                cJSON_IsNumber(l) && cJSON_IsNumber(c)) {
                long sec = ((long)json_num_at(ja_ts, i) + gmtoff) % 86400;
                newest_first[got] = (candle_t){
                    .o = (float)o->valuedouble, .h = (float)h->valuedouble,
                    .l = (float)l->valuedouble, .c = (float)c->valuedouble,
                    .ext = CONFIG_STOCK_EXTENDED_HOURS &&
                           (sec < reg_start || sec >= reg_end),
                };
                if (got == 0) {
                    newest_sec = sec;
                }
                got++;
            }
        }
        for (int k = 0; k < got; k++) {
            dest[k] = newest_first[got - 1 - k];   // back to chronological order
        }
        *count_out = got;

        // header: during extended sessions show the last trade and the move
        // vs the regular close (like trading platforms); otherwise the live
        // regular price and the daily change vs the previous close
        if (CONFIG_STOCK_EXTENDED_HOURS && got > 0 && newest_sec >= 0 &&
            (newest_sec < reg_start || newest_sec >= reg_end)) {
            q->price = dest[got - 1].c;
            q->change = q->price - reg_price;
            q->percent = reg_price > 0 ? q->change / reg_price * 100.0 : 0;
            strlcpy(q->tag, newest_sec < reg_start ? "PRE" : "AH", sizeof(q->tag));
        } else {
            q->price = reg_price;
            q->change = reg_price - prev_close;
            q->percent = prev_close > 0 ? q->change / prev_close * 100.0 : 0;
            q->tag[0] = '\0';
        }

        ok = true;
        ESP_LOGI(TAG, "%s: %.2f%s%s (%+.2f%%), %d candles @ %dm", q->symbol, q->price,
                 q->tag[0] ? " " : "", q->tag, q->percent, got, interval_min);
    } while (0);

    cJSON_Delete(root);
    return ok;
}

// All series a symbol needs, coarsest first so the 5m call sets the header.
// 15m feeds both the 12H view and (merged in pairs) the 24H view.
static bool fetch_symbol(quote_t *q)
{
    bool ok60 = fetch_candles(q, 60, "1mo", q->c60, MAX_C60, &q->n60);
    bool ok15 = fetch_candles(q, 15, "5d", q->c15, MAX_C15, &q->n15);
    bool ok5 = fetch_candles(q, 5, "2d", q->c5, MAX_C5, &q->n5);
    q->valid = ok5 || ok15 || ok60;
    return q->valid;
}

static int parse_symbols(quote_t *quotes)
{
    char list[128];
    strlcpy(list, CONFIG_STOCK_SYMBOLS, sizeof(list));

    int n = 0;
    char *save = NULL;
    for (char *tok = strtok_r(list, ",", &save);
         tok && n < MAX_SYMBOLS;
         tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') tok++;
        char *end = tok + strlen(tok);
        while (end > tok && end[-1] == ' ') *--end = '\0';
        if (*tok == '\0') continue;
        for (char *p = tok; *p; p++) *p = (char)toupper((unsigned char)*p);
        strlcpy(quotes[n].symbol, tok, sizeof(quotes[n].symbol));
        n++;
    }
    return n;
}

/* ---------------- Rendering ---------------- */

// Build the displayed candles for the current preset by merging `group`
// source candles into each one, working back from the newest.
static int build_display_candles(const quote_t *q, candle_t *out)
{
    const preset_t *p = &k_presets[s_preset];
    const candle_t *src = (p->src == SRC_5M) ? q->c5 : (p->src == SRC_15M) ? q->c15 : q->c60;
    int nsrc = (p->src == SRC_5M) ? q->n5 : (p->src == SRC_15M) ? q->n15 : q->n60;

    int ngroups = nsrc / p->group;
    if (ngroups > p->count) {
        ngroups = p->count;
    }
    int start = nsrc - ngroups * p->group;
    for (int g = 0; g < ngroups; g++) {
        const candle_t *first = &src[start + g * p->group];
        candle_t merged = *first;
        for (int j = 1; j < p->group; j++) {
            const candle_t *cd = &first[j];
            merged.c = cd->c;
            if (cd->h > merged.h) merged.h = cd->h;
            if (cd->l < merged.l) merged.l = cd->l;
            merged.ext = merged.ext || cd->ext;
        }
        out[g] = merged;
    }
    return ngroups;
}

// chart on the left with the timespan selector beneath it, info column on
// the right - no rules or frames anywhere
#define PLOT_X   2
#define PLOT_W   206
#define PLOT_Y   4
#define PLOT_H   100
#define SPAN_Y   (PLOT_Y + PLOT_H + 6)     // timespan selector row
#define INFO_R   (EPD_WIDTH - 3)           // info column is right-aligned here

static void draw_right(int y, const char *s, const epd_font_t *f, epd_color_t color)
{
    epd_draw_text(INFO_R - epd_text_width(s, f), y, s, f, color);
}

static void draw_centered(int y, const char *s, const epd_font_t *f, epd_color_t color)
{
    int x = (EPD_WIDTH - epd_text_width(s, f)) / 2;
    epd_draw_text(x < 0 ? 0 : x, y, s, f, color);
}

static void draw_message(const char *line1, const char *line2)
{
    epd_clear();
    draw_centered(48, line1, &font_ui, EPD_BLACK);
    if (line2) {
        draw_centered(70, line2, &font_small, EPD_BLACK);
    }
    epd_display();
}

static void fmt_price(char *out, size_t out_sz, double v)
{
    if (v >= 10000) {
        snprintf(out, out_sz, "%.0f", v);
    } else if (v >= 1000) {
        snprintf(out, out_sz, "%.1f", v);
    } else {
        snprintf(out, out_sz, "%.2f", v);
    }
}

static int price_to_y(double v, double lo, double hi)
{
    return PLOT_Y + (int)((hi - v) * (PLOT_H - 1) / (hi - lo) + 0.5);
}

static void draw_chart(const quote_t *q)
{
    char buf[24];
    static candle_t disp[MAX_DISP];
    int count = build_display_candles(q, disp);

    epd_clear();

    // info column, vertically centred: symbol, price, then the change in
    // smaller text below it
    epd_color_t move = q->percent < 0 ? COLOR_DOWN : EPD_BLACK;
    int block_h = font_ui.height * 2 + 2 + 4 + font_small.height * 2 + 1;
    int iy = (EPD_HEIGHT - block_h) / 2;
    int y_price = iy + font_ui.height + 2;
    int y_delta = y_price + font_ui.height + 4;
    int y_pct = y_delta + font_small.height + 1;

    draw_right(iy, q->symbol, &font_ui, EPD_BLACK);
    fmt_price(buf, sizeof(buf), q->price);
    draw_right(y_price, buf, &font_ui, EPD_BLACK);
    snprintf(buf, sizeof(buf), "%+.2f", q->change);
    draw_right(y_delta, buf, &font_small, move);
    snprintf(buf, sizeof(buf), "%+.2f%%", q->percent);
    draw_right(y_pct, buf, &font_small, move);
    if (q->tag[0]) {
        draw_right(iy - font_small.height - 2, q->tag, &font_small, EPD_BLACK);
    }

    // timespan selector: all spans as one centred group, active one underlined
    const int span_gap = 18;
    int group_w = span_gap * (NUM_PRESETS - 1);
    for (int i = 0; i < (int)NUM_PRESETS; i++) {
        snprintf(buf, sizeof(buf), "%dH", k_presets[i].hours);
        group_w += epd_text_width(buf, &font_span);
    }
    int sx = PLOT_X + (PLOT_W - group_w) / 2;
    for (int i = 0; i < (int)NUM_PRESETS; i++) {
        snprintf(buf, sizeof(buf), "%dH", k_presets[i].hours);
        int w = epd_text_width(buf, &font_span);
        epd_draw_text(sx, SPAN_Y, buf, &font_span, EPD_BLACK);
        if (i == s_preset) {
            epd_hline(sx, SPAN_Y + font_span.height + 1, w, EPD_BLACK);
        }
        sx += w + span_gap;
    }

    if (count == 0) {
        epd_draw_text(PLOT_X + 20, 50, "NO CHART DATA", &font_ui, EPD_BLACK);
        return;
    }

    double lo = disp[0].l, hi = disp[0].h;
    for (int i = 1; i < count; i++) {
        if (disp[i].l < lo) lo = disp[i].l;
        if (disp[i].h > hi) hi = disp[i].h;
    }
    if (hi - lo < 0.01) {   // flat data: avoid dividing by ~zero
        hi += 0.5;
        lo -= 0.5;
    }

    int slot = PLOT_W / count;
    if (slot < 1) slot = 1;
    int body_w = slot > 2 ? slot - 1 : slot;
    int x0 = PLOT_X + (PLOT_W - slot * count) / 2;

    for (int i = 0; i < count; i++) {
        const candle_t *cd = &disp[i];
        int bx = x0 + i * slot;
        int cx = bx + body_w / 2;
        int y_top = price_to_y(cd->o > cd->c ? cd->o : cd->c, lo, hi);
        int y_bot = price_to_y(cd->o > cd->c ? cd->c : cd->o, lo, hi);
        bool down = cd->c < cd->o;
        epd_color_t ink = down ? COLOR_DOWN : EPD_BLACK;

        epd_vline(cx, price_to_y(cd->h, lo, hi),
                  price_to_y(cd->l, lo, hi) - price_to_y(cd->h, lo, hi) + 1, ink);
        if (down) {
            // down candle: solid body
            epd_fill_rect(bx, y_top, body_w, y_bot - y_top + 1, COLOR_DOWN);
        } else {
            // up candle: hollow black body
            epd_fill_rect(bx, y_top, body_w, y_bot - y_top + 1, EPD_WHITE);
            epd_rect(bx, y_top, body_w, y_bot - y_top + 1, EPD_BLACK);
        }
        if (cd->ext) {
            // band along the bottom marks pre-market / after-hours candles
            epd_fill_rect(bx, PLOT_Y + PLOT_H - 2, slot, 2, EPD_BLACK);
        }
    }

    // tick at the chart's right edge marking the latest price level
    int y_now = price_to_y(disp[count - 1].c, lo, hi);
    epd_fill_rect(PLOT_X + PLOT_W, y_now - 1, 6, 3, move);
}

/* ---------------- Main ---------------- */

// ~16KB with three candle series per symbol: far too big for the task stack
static quote_t s_quotes[MAX_SYMBOLS];

// Power button: blank the panel and deep-sleep; the same button wakes us
// (ext0 fires when the pin reads low, i.e. the button is pressed again)
static void power_off(void)
{
    ESP_LOGI(TAG, "power button: clearing display, entering deep sleep");
    esp_wifi_stop();
    epd_clear();
    epd_display();
    epd_sleep();

    // if the button is still held, entering sleep now would wake instantly
    while (gpio_get_level(PIN_BTN_POWER) == 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    // the normal GPIO pull-up is off in deep sleep; use the RTC domain's
    rtc_gpio_pullup_en(PIN_BTN_POWER);
    rtc_gpio_pulldown_dis(PIN_BTN_POWER);
    ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(PIN_BTN_POWER, 0));
    esp_deep_sleep_start();
}

static int next_valid(const quote_t *quotes, int n, int cur, int dir)
{
    do {
        cur = (cur + dir + n) % n;
    } while (!quotes[cur].valid);
    return cur;
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_ERROR_CHECK(epd_init());
    buttons_init();

    // immediate feedback: WiFi connect + first fetch take ~15s and the
    // panel would otherwise sit blank looking dead
    draw_message("STOCK TICKER", "STARTING UP...");

    if (strlen(CONFIG_STOCK_WIFI_SSID) == 0) {
        ESP_LOGE(TAG, "WiFi SSID not set - run menuconfig");
        draw_message("SETUP NEEDED", "RUN MENUCONFIG");
        vTaskDelay(portMAX_DELAY);
    }

    wifi_init();

    quote_t *quotes = s_quotes;
    int n = parse_symbols(quotes);
    if (n == 0) {
        strlcpy(quotes[0].symbol, "AAPL", sizeof(quotes[0].symbol));
        n = 1;
    }

    // s_cur / s_manual / s_preset live in RTC memory: validate after wake
    if (s_cur < 0 || s_cur >= n) {
        s_cur = 0;
    }
    if (s_preset < 0 || s_preset >= (int)NUM_PRESETS) {
        s_preset = 0;
    }
    int fast_since_full = 0;
    bool ever_displayed = false;

    while (true) {
        if (!wifi_wait_connected(30000)) {
            ESP_LOGE(TAG, "WiFi not connected");
            draw_message("WIFI FAILED", CONFIG_STOCK_WIFI_SSID);
            fast_since_full = 0;
            vTaskDelay(pdMS_TO_TICKS(60000));
            continue;
        }

        // fetch into a scratch quote so a failed fetch keeps the old data
        static quote_t tmp;
        int ok = 0;
        for (int i = 0; i < n; i++) {
            memset(&tmp, 0, sizeof(tmp));
            strlcpy(tmp.symbol, quotes[i].symbol, sizeof(tmp.symbol));
            if (fetch_symbol(&tmp)) {
                quotes[i] = tmp;
            }
            if (quotes[i].valid) {
                ok++;
            }
        }
        if (ok == 0) {
            draw_message("FETCH FAILED", "RETRYING...");
            fast_since_full = 0;
            vTaskDelay(pdMS_TO_TICKS(60000));
            continue;
        }
        if (!quotes[s_cur].valid) {
            s_cur = next_valid(quotes, n, s_cur, +1);
        }

        // show the current selection until it's time to refresh the data,
        // handling buttons; auto-rotate only while nobody has picked a ticker
        int64_t deadline = esp_timer_get_time() +
                           (int64_t)CONFIG_STOCK_REFRESH_MINUTES * 60 * 1000000;
        int64_t next_rotate = esp_timer_get_time() +
                              (int64_t)CONFIG_STOCK_ROTATE_SECONDS * 1000000;
        bool redraw = true;

        while (esp_timer_get_time() < deadline) {
            if (redraw) {
                draw_chart(&quotes[s_cur]);
                bool need_full = !ever_displayed || fast_since_full >= FULL_REFRESH_EVERY;
#if CONFIG_STOCK_USE_RED
                // red on screen forces a colour refresh every time
                if (need_full) {
                    epd_display();
                    fast_since_full = 0;
                } else {
                    epd_display_fast();
                    fast_since_full++;
                }
#else
                // mono: one base image, then flicker-free differential updates
                if (need_full) {
                    epd_display_base();
                    fast_since_full = 0;
                } else {
                    epd_display_partial();
                    fast_since_full++;
                }
#endif
                ever_displayed = true;
                redraw = false;
            }

            button_t btn = button_poll();
            if (btn == BTN_POWER) {
                power_off();   // does not return
            } else if (btn == BTN_PREV || btn == BTN_NEXT) {
                s_manual = true;
                int nxt = next_valid(quotes, n, s_cur, btn == BTN_NEXT ? +1 : -1);
                if (nxt != s_cur) {
                    s_cur = nxt;
                    redraw = true;
                }
            } else if (btn == BTN_SPAN) {
                s_preset = (s_preset + 1) % NUM_PRESETS;
                ESP_LOGI(TAG, "timespan preset: %dH @ %dm candles",
                         k_presets[s_preset].hours, k_presets[s_preset].minutes);
                redraw = true;   // data is already local: just redraw
            } else if (!s_manual && esp_timer_get_time() >= next_rotate) {
                int nxt = next_valid(quotes, n, s_cur, +1);
                if (nxt != s_cur) {
                    s_cur = nxt;
                    redraw = true;
                }
                next_rotate = esp_timer_get_time() +
                              (int64_t)CONFIG_STOCK_ROTATE_SECONDS * 1000000;
            }

            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}
