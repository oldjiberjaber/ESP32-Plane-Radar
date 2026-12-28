# Plane Radar v2.3.0

### What's New in v2.3.0

- **Zigbee2MQTT Automatic Backlight & Presence Control**:
  - Connects to your MQTT broker (default `192.168.0.6:1883`) via a dedicated `8192`-byte FreeRTOS task using `PubSubClient` (keeping the firmware compact inside the `1.9 MB` OTA partition).
  - Subscribes to `<motion_topic>` (default `zigbee2mqtt/StudyMotion`) and `<motion_topic>/availability`, stripping any trailing `/` and clearing cached sensor state cleanly when toggled or changed.
  - Handles partial motion payloads (retaining last known `illuminance` / `presence`), marks the sensor online on any valid motion message, and accepts both JSON (`{"state": ...}`) and trimmed plain-text availability payloads (`online`/`offline`/`1`/`0`, case-insensitive).
  - Falls back to ON (`Sensor Offline (Fallback ON)`) whenever the motion sensor reports offline.

- **Perceptual Indoor Lux Curve, Gamma 2.2 PWM & Smooth Ramping**:
  - Maps indoor illuminance (`5–1000 lx`) through a perceptual `0.42` power curve clamped to `[auto_min_pct, auto_max_pct]` (pre-lux default `50%`), then converts to hardware PWM with Gamma `2.2` (`clamp(..., 6, 255)`).
  - Turns the backlight cleanly OFF (`0%`, raw PWM `0/255`) with no minimum floor when `!presence && sensor_online`.
  - Runs LEDC backlight PWM at **2 kHz** for flicker-free low-duty dimming and glides smoothly every `20 ms` in Auto mode (`clamp(|diff|/10, 1, 12)`), while applying immediately on boot, manual slider adjustments, AP setup mode, and OTA updates.

- **Configurable NVS Settings & Display-Specific Dimming**:
  - Persists `mqtt_broker`, `mqtt_port`, `auto_brightness` (default enabled), `motion_topic`, `auto_min_pct` (`5–80%`, default `10%`), `auto_max_pct` (`20–100%`, default `100%`), and manual `brightness` (`0–255`, default `255`) in NVS.
  - Uses clean **2 kHz hardware PWM** on the 2.1" GC9B71 (no software double-dimming) and **software RGB palette dimming** to pure black (`0x0000`) on the 1.28" GC9A01.

- **Web Portal Live Diagnostics & Debounced Controls**:
  - Added a live **Backlight & Motion Sensor** status card and controls on `/` (keeping **Reboot** between **Update** and **Exit**) and MQTT/backlight settings on `/param`.
  - Exposes `GET /status` JSON diagnostics and debounced `POST /set-brightness` (`save=0` during drag to avoid NVS wear, `save=1` on release / mode toggle) with Auto/Manual quick toggle and live `Auto Dark Floor`, `Auto Daylight Ceiling`, and `Manual Brightness (0–255)` sliders.
  - Distinguishes `Auto (Presence Detected)`, `OFF (No Presence)`, `Sensor Offline (Fallback ON)`, and `Manual (Motion Sensor Disabled)`.

- **Previous Fixes Retained**:
  - Band double-buffered rendering (zero blink, heap-safe for TLS), exact float geometric runway clipping, unified RGB/BGR palette mapping, and aircraft tag collision de-confliction.

---

### Flashing & Upgrading

#### Option 1: Web Browser Flash (PC or Android Mobile)
1. Open [espressif.github.io/esptool-js](https://espressif.github.io/esptool-js/) or [ESP Web Tools](https://web.esphome.io/) in Google Chrome or Microsoft Edge.
2. Connect your ESP32-C3 Super Mini via USB (USB-C to USB-C / OTG cable works on Android phones too).
3. Select `plane-radar-v2.3.0.bin` at flash offset `0x0`.
4. Click **Program**.

#### Option 2: Over-The-Air (OTA) Wireless Update
1. Open `http://plane-radar.local/update` (or `http://<device-ip>/update`) in your browser.
2. Select the firmware file and click **Update**.

#### Option 3: PlatformIO
```bash
# Via USB Serial
pio run -e supermini -t upload

# Via OTA Wi-Fi
pio run -e supermini_ota -t upload --upload-port <device-ip>
```
