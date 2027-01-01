# MorphingClock8266 — MQTT & Smart Home Guide

`MorphingClock8266` supports bidirectional MQTT for smart-home integration (Home Assistant, Node-RED, Mosquitto, etc.), including retained state, Last Will & Testament (LWT) availability, live settings control, and AWTRIX-style text notifications.

---

## Configuration

Configure MQTT in the Web UI under **MQTT Settings**:

* **Broker / Port:** Hostname or IP address of your MQTT broker (default port `1883`).
* **Username / Password:** Optional broker credentials.
* **Topic Prefix:** Base topic for all clock messages (default: `morphclock`).

All topics below use `<prefix>` to represent your configured topic prefix.

---

## Topics Overview

| Topic | Direction | Retained | Purpose |
| :--- | :--- | :--- | :--- |
| `<prefix>/availability` | Clock → Broker | Yes | `online` when connected, `offline` via LWT on disconnect |
| `<prefix>/state` | Clock → Broker | Yes | Full JSON snapshot of current clock settings and status |
| `<prefix>/set` | Broker → Clock | No | Update clock settings live via JSON |
| `<prefix>/notify` | Broker → Clock | No | Display a text notification (AWTRIX-style JSON or plain text) |

---

## 1. Availability (`<prefix>/availability`)

* Publishes `online` (retained) upon connecting to the broker.
* Configured with an LWT message of `offline` (retained) so smart-home dashboards detect power loss or Wi-Fi drops automatically.

---

## 2. Retained State (`<prefix>/state`)

Published whenever the clock connects or any setting changes. Contains a flat JSON object with the clock's current configuration and runtime state (firmware version, IP address, layout, animation style, colors, night mode, rainbow mode, etc.).

---

## 3. Live Parameter Control (`<prefix>/set`)

Send a JSON object containing one or more settings to update the clock immediately. By default, changes apply live in RAM; include `"save": true` to persist them to LittleFS.

### Common Fields

| Key | Type | Example / Values | Description |
| :--- | :--- | :--- | :--- |
| `color` | string | `"#ff3b30"` | Digit foreground color (hex) |
| `anim` | int | `0`–`8` | Morphing animation style |
| `morphMs` | int | `250` | Morphing duration in milliseconds |
| `military` | bool | `true` / `false` | 24-hour (`true`) vs. 12-hour (`false`) mode |
| `leadZero` | bool | `true` / `false` | Show or suppress leading hour zero |
| `bold` | bool | `true` / `false` | Toggle bold digit font |
| `layout` | int | `0` / `1` | `0` = 6-digit (`HH:MM:SS`), `1` = large 4-digit (`HH:MM`) |
| `rainbow` | bool | `true` / `false` | Toggle calibrated rainbow color cycle |
| `nightMode` | bool | `true` / `false` | Enable or disable Night Mode |
| `nightColor` | string | `"#220000"` | Night Mode dim color (`"#000000"` turns display off) |
| `save` | bool | `true` / `false` | Persist updated settings to flash |

### Example (`mosquitto_pub`)

```bash
mosquitto_pub -h 192.168.1.10 -t "morphclock/set" \
  -m '{"color":"#00e5ff","rainbow":false,"save":true}'
```

---

## 4. Notifications (`<prefix>/notify`)

Triggers an on-screen text notification. Accepts either a **plain-text string** or an **AWTRIX-style JSON payload**.

### Character Support

Notifications use the built-in 5×7 CP437 font and natively map UTF-8 and JSON `\u00XX` escapes for:
* Symbols: `°`, `±`, `²`, `µ`, `£`, `½`, `¼`, `÷`, `¡`, `¿`
* Western European accents: `é`/`É`, `è`, `ê`, `ë`, `ä`/`Ä`, `ö`/`Ö`, `ü`/`Ü`, `ï`, `á`, `à`, `â`, `å`/`Å`, `í`, `ì`, `î`, `ó`, `ò`, `ô`, `ú`, `ù`, `û`, `ç`/`Ç`, `ñ`/`Ñ`, `ß`, `æ`/`Æ`

### JSON Payload Fields

| Key | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `text` | string | *(required)* | Message to display (up to 160 characters). Send `""` to clear an active notification. |
| `color` | string | `"#ffffff"` | Text color (hex `#RRGGBB`) |
| `bg` | string | `"#000000"` | Background fill color (hex `#RRGGBB`) |
| `size` | int | `1` | Font scale: `1` (5×7), `2` (10×14), or `3` (15×21) |
| `duration` | int | `5` | Display duration in seconds (for static/short messages) |
| `repeat` | int | `1` | Number of scroll passes (for scrolling messages) |
| `speed` | int | `35` | Scroll delay in ms per pixel (lower = faster) |
| `wake` | bool | `true` | Temporarily wake the display if Night Mode is active |
| `textCase` | int | `0` | `0` = as sent, `1` = force uppercase |

### Example (`mosquitto_pub`)

```bash
mosquitto_pub -h 192.168.1.10 -t "morphclock/notify" \
  -m '{"text":"Outside: 18.5°C","color":"#38bdf8","size":2,"repeat":2,"wake":true}'
```

---

## 5. Node-RED Quick Example

To send a notification from a Node-RED **Function** node connected to an **MQTT Out** node (`topic: morphclock/notify`):

```javascript
msg.topic = "morphclock/notify";
msg.payload = {
    text: `Living Room: ${msg.payload}°C`,
    color: "#22c55e",
    bg: "#000000",
    size: 2,
    repeat: 2,
    wake: true
};
return msg;
```

To clear a held or active notification early:

```javascript
msg.topic = "morphclock/notify";
msg.payload = { text: "" };
return msg;
```

For more examples import [this file](MorphingClock.json) into Node-RED