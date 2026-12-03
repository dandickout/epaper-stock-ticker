# E-Paper Stock Ticker (ESP-IDF)

Wi-Fi stock ticker on an ESP32 with a Waveshare 2.9" e-Paper Module (B) V4
— 296×128, black/white/**red**, SSD1680 controller. Draws a candlestick chart
for each configured symbol and rotates through them, refreshing data from
Yahoo Finance's free chart API every few minutes. Down candles and negative
changes render in red.

Based on the project described at
[electronparade.com](https://electronparade.com/projects/project_31_epaper_stock_ticker)
— same hardware and wiring, but ESP-IDF native (`esp_http_client` + cJSON + a
custom SPI driver) instead of the Arduino GxEPD2 stack, and candlestick charts
instead of a static quote. Data comes from Yahoo Finance rather than Finnhub
because Finnhub's free tier no longer includes the candle endpoint; Yahoo's
chart API needs no API key at all.

## Wiring

| e-Paper pin | ESP32 pin |
|-------------|-----------|
| VCC         | 3V3       |
| GND         | GND       |
| DIN (MOSI)  | GPIO 23   |
| CLK (SCK)   | GPIO 18   |
| CS          | GPIO 5    |
| DC          | GPIO 22   |
| RST         | GPIO 21   |
| BUSY        | GPIO 4    |

Buttons (momentary, between the GPIO and GND; internal pull-ups, no
resistors needed):

| Button                  | ESP32 pin |
|-------------------------|-----------|
| ◀ previous ticker       | GPIO 25   |
| ▶ next ticker           | GPIO 26   |
| ⏱ cycle chart timespan  | GPIO 27   |
| ⏻ power (sleep/wake)    | GPIO 33   |

## Setup

1. In VSCode with the ESP-IDF extension: command palette →
   **ESP-IDF: SDK Configuration Editor (menuconfig)**, then under
   **Stock Ticker Configuration** set:
   - WiFi SSID and password (2.4 GHz network — the ESP32 can't see 5 GHz)
   - Stock symbols (comma-separated, up to 4, e.g. `AMZN,GOOGL,MSFT,NVDA`)
   - Seconds to show each ticker before rotating (default 12)
   - Minutes between data refreshes (default 15)
2. **ESP-IDF: Build Your Project**, then **ESP-IDF: Flash Your Device**
   (UART mode, COM3), then **ESP-IDF: Monitor Device** to watch the logs.

Or from an ESP-IDF terminal: `idf.py menuconfig`, `idf.py -p COM3 flash monitor`.

## Behavior

- A borderless layout: the candlestick chart on the left (hollow = up,
  solid = down; red when *Use red* is on), the timespan selector beneath it
  showing all four spans with the active one underlined, and a vertically
  centred info column on the right with the symbol, price, and — in smaller
  text — the price delta and percent change (red when negative). A tick at
  the chart's right edge marks the latest price level.
- Text uses hinted proportional bitmap fonts (Tahoma Bold 16px and Tahoma
  12px) generated into [main/fonts.h](main/fonts.h) by
  `scratchpad/genfont.ps1`, rather than a scaled-up 5×7 grid.
- **Refresh cost depends on red**, measured on this panel:

  | Update | With red | Without red |
  |---|---|---|
  | Screen change | ~11.5s, heavy flashing | **~1.4s, barely a flicker** |
  | Periodic full/base refresh | ~16s | ~16s (every 12th update) |

  Three-colour panels must flush the red pigment on every update, and there
  is no way around it while any red is on screen. Turning off *Use red for
  down candles and losses* in menuconfig switches to the controller's
  black-and-white differential mode, which is ~8× faster. Set *Seconds to
  show each ticker* to match: 60+ with red, 10–15 without.
- The display auto-rotates through the symbols until ◀ or ▶ is pressed;
  after that the selection is manual (reset the board to get auto-rotation
  back).
- ⏱ cycles the chart timespan instantly (always 48 candles):

    4H @ 5-minute candles →
    12H @ 15m →
    24H @ 30m →
    48H @ 60m.

    Hours count hours of trading data (6.5 per weekday session, or 16 if
  extended hours are enabled). Every data refresh fetches 5m, 15m and 60m
  candles per symbol; the 30m view is merged locally from 15m, so no preset
  switch ever waits on the network.
- Optional extended-hours mode (*Include pre-market and after-hours data*
  in menuconfig, off by default): adds pre/post-session candles to every
  view, marked with a black band along the bottom edge of the plot. During
  those sessions the header shows the latest extended price with a
  `PRE`/`AH` tag, and the change % becomes the extended-session move vs.
  the regular close. It's off by default because Yahoo's thin extended-hours
  data sometimes contains price spikes that distort the chart scale.
- ⏻ clears the screen to white and puts the ESP32 into deep sleep (~10µA
  plus board overhead); pressing it again wakes the device, which reboots,
  re-fetches, and restores the ticker/timespan/manual selection it had
  (kept in RTC memory — a real power cycle resets them).
- Ticker rotation uses fast partial refreshes (no flashing); a full refresh
  runs every 12th update to clear ghosting, and after every data refresh.
- The device stays awake to rotate the display, so unlike the original
  deep-sleep version this one is best on USB power.
- On WiFi or fetch failure it shows an error screen and retries every minute,
  reconnecting to WiFi automatically.

## Troubleshooting

- **Screen stays blank / "BUSY pin stuck" in logs** — check wiring, especially
  BUSY (GPIO 4) and RST (GPIO 21). Also confirm the back sticker says **V4**:
  the 2.9" (B) V3 and the original use a UC8151/IL0373 controller whose
  command set is completely different (black RAM `0x10`, red `0x13`) and needs
  a different driver.
- **Everything prints doubled in red, or the image wraps/skews** — the driver
  is built for the wrong panel geometry or the wrong RAM layout. This is what
  the 2.13" driver did on this 2.9" panel: 250×122 vs 296×128, and its
  partial-refresh reference write landed in the red RAM.
- **Content upside down** — enable *Rotate display 180 degrees* in menuconfig.
- **Ghosting builds up** — lower `FULL_REFRESH_EVERY` in [main/main.c](main/main.c).
- **HTTP status 429 in logs** — Yahoo rate-limiting; raise the refresh interval.
- **`idf.py` in a plain terminal complains about `idf5.2_py3.12_env`** — the
  installed IDF v5.2.1 virtualenv is `idf5.2_py3.11_env`; either use the
  ESP-IDF extension's terminal, or set
  `IDF_PYTHON_ENV_PATH=C:\Users\dandi\.espressif\python_env\idf5.2_py3.11_env`
  before running `export.ps1`.

## Project layout

- [main/main.c](main/main.c) — WiFi, Yahoo Finance candle fetch (cJSON),
  candlestick rendering, rotation loop
- [main/epd29b.c](main/epd29b.c) — SSD1680 SPI driver for the 2.9" (B):
  black + red framebuffers, scaled text, full and fast refresh
- [main/font5x7.h](main/font5x7.h) — classic 5×7 bitmap font
- [main/Kconfig.projbuild](main/Kconfig.projbuild) — the menuconfig options above
