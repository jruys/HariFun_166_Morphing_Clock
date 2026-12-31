# MorphingClock8266

A modernized **ESP8266** firmware for 64×32 HUB75 RGB LED matrix clocks, evolved from HariFun's *Morphing Digital Clock* and SnowHead's parallel-morphing fork.

## Major Features

* **Responsive Web Interface:** Dark-mode UI with live preview before saving, optional Basic Auth (with a 10-minute power-cycle recovery window), a `/info` diagnostics page, JSON `/status` endpoint, and browser-based OTA firmware updates.
* **Proper Time & Timezones:** Native POSIX timezone support with automatic global DST via SNTP, including automatic local NTP discovery via DHCP Option 42.
* **Display & Animations:** Parallel digit morphing across 9 animation styles, 6-digit or large 4-digit layouts, bold font toggle, leading-zero suppression, calibrated rainbow mode, X/Y alignment shift, and Night Mode (display off or dimmed color override).
* **Text Notifications:** On-demand static or scrolling messages triggered from the Web UI, HTTP API, or MQTT—supporting 3 font sizes, custom foreground/background colors, wake-from-sleep, degree symbols (`°`), and accented Western European characters.
* **MQTT & Smart Home Integration:** Retained device state, LWT availability, AWTRIX-style notifications, and live parameter control. See [**MQTT.md**](MQTT.md) for topics, JSON payloads, and Node-RED examples.

## Hardware & Panel Notes

For the physical build, power supply, and wiring guide, refer to the original [Instructables guide](https://www.instructables.com/id/Morphing-Digital-Clock/).

* **Recommended Panels:** Use a standard **64×32, 1/16-scan (`16S`) HUB75** indoor RGB LED matrix (P2.5, P3, P4, or P5). Avoid 1/32-scan (`32S`) HUB75E panels and `3840 Hz` S-PWM driver panels (such as `ICN2053` / `FM6353`), which are not supported by `PxMatrix`.
* **Panel Quirks:** Pin definitions and `configureMatrixQuirks()` live near the top of `MorphingClock8266/MorphingClock8266.ino` if your panel requires a color-order swap (`RGB`/`RBG`/`BGR`) or `FM6124` / `FM6126A` driver initialization.

## Building & First Setup

1. **Dependencies:** Install **ESP8266 Arduino Core 3.x** along with `PxMatrix`, `WiFiManager`, and `PubSubClient` (v2.8+).
2. **Board Settings (Arduino IDE):**
   * **CPU Frequency:** `160 MHz` *(strongly recommended for smooth notification scrolling and responsive web/MQTT handling)*
   * **Flash Size:** Select a layout with **LittleFS** enabled.
3. **Precompiled Binary:** A ready-to-flash binary (with build target details) is also available in the [`binary/`](binary/) folder.
4. **First Boot:** On first startup (or when Wi-Fi is unavailable), the clock starts a setup access point named **`MorphClock`** (password: `MorphClock`) at `http://192.168.4.1`.
5. **Access & Updates:** Once connected, the clock displays its IP address on the matrix and is also reachable via mDNS (`.local`). Subsequent firmware updates can be uploaded directly through the Web UI.

## Web Interface

![MorphingClock8266 Web Interface](images/IF_8266.png)

## Demo Videos

Original by HariFun:

[![Morphing Clock (Original)](https://img.youtube.com/vi/i0M6F4wRxGc/0.jpg)](https://www.youtube.com/watch?v=i0M6F4wRxGc)

Parallel morphing by SnowHead:

[![Morphing Clock (Parallel Morphing)](https://img.youtube.com/vi/GLg5dzmM7W4/0.jpg)](https://youtu.be/GLg5dzmM7W4)

## Credits & History

* [**HariFun**](https://www.instructables.com/id/Morphing-Digital-Clock/) for the original *Morphing Digital Clock* concept, segment-morphing engine, and hardware build guide.
* **SnowHead** for reworking the animation engine so all digits morph simultaneously, and for introducing the original persistent web interface and night mode.