# Xteink X4 TRMNL Cover-Poll Prototype

Self-contained prototype that wakes the Xteink X4 on an RTC timer, pulls an
800x480 1-bit cover frame in a single HTTPS request, refreshes the panel only
when the frame changes, and returns to deep sleep for the server-specified
duration.

## How It Minimizes Energy

1. **Zero-SD early-boot path (`src/main.cpp`, `src/network/TrmnlCoverPoll.cpp`)**:
   Timer wakeups branch at the top of `setup()` before `gpio.begin()`,
   `Storage.begin()`, fonts, themes, or plugins. All polling state (~496 bytes)
   lives in ESP32-C3 `RTC_NOINIT_ATTR` RAM guarded by magic + CRC-32.
2. **Un-gated SD card park (`lib/hal/HalPowerManager.cpp`, `lib/hal/HalGPIO.cpp`)**:
   Because X4 has no SD load switch (`sd.powerEnable = PIN_UNASSIGNED`), timer
   sleep holds `GPIO13` HIGH (keeps the battery MOSFET latched for the RTC timer),
   clocks trailing `0xFF` bytes to park the SD card in SPI standby, and latches
   `GPIO12` (`SD_CS`) HIGH across sleep. Timer wakes never initialize SD; normal
   boots release the `GPIO12` hold in `HalGPIO::begin()`.
3. **Sub-second Wi-Fi**:
   Caches AP `BSSID`, `channel`, and DHCP IPv4 lease in RTC RAM (3.5 s fast
   timeout, automatic fallback to `WIFI_FAST_SCAN` + DHCP on miss) and lowers
   TX power when the previous wake's RSSI was strong.
4. **Radio off before e-ink refresh**:
   Closes wolfSSL and powers off Wi-Fi (`WiFi.mode(WIFI_OFF)`) *before*
   initializing SPI or calling `display.displayBuffer(FULL_REFRESH)`.
5. **Single-request + `304 Not Modified`**:
   When `If-None-Match` matches, the server returns `304` with `X-Sleep-Seconds`
   and the X4 goes straight back to sleep without touching SPI or the panel.
6. **Self-protecting cutoffs**:
   - Below `min_battery_percent` (default 15%, on battery): cuts `GPIO13 = LOW`
     (true hardware power-off).
   - After `max_failures` consecutive failures (default 6, with exponential
     backoff): cuts `GPIO13 = LOW` so traveling away from home Wi-Fi cannot
     drain the battery.

## Device Configuration (`/.crosspoint/trmnl.json`)

Create `/.crosspoint/trmnl.json` on the X4's SD card. When absent or
`"enabled": false`, CrossPoint sleeps with its normal `GPIO13 = LOW` power-off.

```json
{
  "enabled": true,
  "url": "https://your-host.example.com/api/x4-cover",
  "api_key": "optional-trmnl-access-token",
  "default_sleep_sec": 1800,
  "initial_sleep_sec": 60,
  "min_sleep_sec": 60,
  "max_sleep_sec": 43200,
  "min_battery_percent": 15,
  "max_failures": 6,
  "invert": false,
  "insecure_tls": true
}
```

- `ssid` and `password` are optional; if omitted, CrossPoint uses the last
  connected network from `/.crosspoint/wifi.json`.
- Setting `"url": ""` enables **zero-Wi-Fi soak mode** (timer wakes sample the
  battery ADC and log `mV` over serial without starting Wi-Fi or SPI).

## Single-Request Endpoint Contract

The X4 sends one `GET` to `url` with telemetry query parameters:

```text
GET /api/x4-cover?mv=3942&pct=78&rssi=-58&wake_ms=912&wakes=14&fail=0
ID: AA:BB:CC:DD:EE:FF
Access-Token: <api_key>
Battery-Voltage: 3.94
RSSI: -58
If-None-Match: "<last-etag>"
Accept-Encoding: deflate
Accept: application/octet-stream, image/bmp
```

Supported responses:

- **`304 Not Modified`** with `X-Sleep-Seconds: <N>` (or `Refresh-Rate: <N>`):
  skips display refresh completely.
- **`200 OK`** with `X-Sleep-Seconds: <N>`, `ETag: "<hash>"`, and one of:
  1. **Deflate/zlib compressed 48,000-byte raw 1-bit framebuffer** (`Content-Encoding: deflate`, ~4-12 KB on the wire — recommended).
  2. **Uncompressed 48,000-byte raw 1-bit framebuffer** (800x480, MSB-first, 1 = white, 0 = black).
  3. **1-bit 800x480 BMP** (`Content-Type: image/bmp`, standard TRMNL output).

## Companion Adapter (`scripts/trmnl_x4_proxy.py`)

Run behind your HTTPS reverse proxy to wrap an existing self-hosted TRMNL
server into the single-request deflated endpoint with overnight quiet hours and
CSV battery-drain logging:

```sh
python3 scripts/trmnl_x4_proxy.py \
  --bind 127.0.0.1 --port 8787 \
  --upstream-display-url http://127.0.0.1:4567/api/display \
  --quiet-start 23 --quiet-end 7 \
  --csv-log x4_battery_log.csv
```

## Hardware Verification Without an Ammeter

1. **Build & flash** (`pio run -e default -t upload`).
2. **Verify normal wake & sleep**:
   - Put `/.crosspoint/trmnl.json` with `"initial_sleep_sec": 30`, press Sleep.
   - Confirm the X4 wakes after ~30 s, refreshes the cover, and goes back to sleep.
   - Press the power button during sleep and confirm CrossPoint boots normally
     and mounts the SD card (`GPIO12` hold released cleanly).
3. **Measure real battery impact remotely**:
   - Charge to ~80% (~3.95-4.05 V), let it run 48 hours, and inspect
     `x4_battery_log.csv`:
     - Check `wake_ms` (target ~700-1,500 ms on `304`, ~2.5-3.5 s on `200`).
     - Check `mv` drop over 48 h: <= 10-15 mV indicates low SD standby (~150-300 uA,
       multi-month life); >= 50-100 mV indicates a high-idle SD card (try swapping
       cards or testing `"url": ""` with the SD card removed).
4. **Verify safety cutoffs**:
   - Temporarily set an unreachable SSID or stop the proxy with `"max_failures": 2`
     and confirm the X4 backs off and then performs a hard `GPIO13 = LOW` power-off
     after 2 failures.
