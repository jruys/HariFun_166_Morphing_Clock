# Precompiled Firmware Binaries

This folder contains ready-to-flash `.bin` firmware builds for **MorphingClock8266**.

## Build Target

Unless noted otherwise in the filename, binaries in this folder are compiled with the following Arduino IDE settings:

* **Board:** LOLIN (WEMOS) D1 mini (ESP8266)
* **CPU Frequency:** `160 MHz`
* **Flash Size:** `4MB (FS:1MB OTA:~1019KB)`
* **Panel Configuration:** Standard **64×32, 1/16-scan (`16S`) HUB75** using the default pinout in `MorphingClock8266.ino` (no color-order swap or `FM6124`/`FM6126A` driver quirks enabled).

*(If your panel requires custom pins or `configureMatrixQuirks()` overrides, compile from source in the `latest/` folder.)*

## Flashing Instructions

### Option 1: Web UI OTA Update (Existing Clocks)
If your clock is already running **v3.18 or newer**, you can upload the `.bin` file directly through the Web UI:

1. Open the clock's Web UI and navigate to the **Firmware Update (OTA)** section.
2. Select the `.bin` file from this folder and click **Upload**.
3. Wait for the clock to verify the firmware tag and reboot automatically.

### Option 2: Initial USB Flash (Fresh Board)
For a new ESP8266 board (or when upgrading from an older fork), flash the binary over USB at address `0x00000` using `esptool`:

```bash
esptool.py --chip esp8266 --port <PORT> --baud 460800 write_flash 0x00000 MorphingClock8266-vX.XX-d1mini-160MHz.bin
```

Replace `<PORT>` with your serial port (e.g., `COM3` on Windows or `/dev/cu.usbserial-*` on macOS) and update the filename to match the `.bin` file in this folder.