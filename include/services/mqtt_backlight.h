#pragma once

#include <cstddef>
#include <cstdint>

namespace services::backlight {

struct StatusSnapshot {
  bool mqtt_connected = false;
  bool auto_brightness = true;
  char mqtt_broker[65] = {};
  uint16_t mqtt_port = 1883;
  char motion_topic[97] = {};
  uint8_t auto_min_pct = 10;
  uint8_t auto_max_pct = 100;
  uint8_t manual_brightness = 255;
  bool presence = true;
  bool sensor_online = true;
  bool lux_received = false;
  float lux = 0.0f;
  unsigned long lux_age_sec = 0;
  uint8_t active_pct = 100;
  uint8_t active_pwm = 255;
  uint8_t current_pwm = 255;
  const char* status_text = "Auto (Presence Detected)";
};

void init();
void loop();

/** Force backlight full-on (AP setup / OTA) or restore normal mode. */
void setForceVisible(bool force);

/** Live partial update from POST /set-brightness. Pass nullptr for unchanged fields. */
void applyBrightnessUpdate(const int* auto_brightness,
                           const int* auto_min_pct,
                           const int* auto_max_pct,
                           const int* manual_brightness,
                           bool save_nvs);

/** Persist full MQTT & backlight settings from Web Portal form submit. */
void savePortalSettings(const char* broker,
                        const char* port_str,
                        bool auto_brightness,
                        const char* motion_topic,
                        int auto_min_pct,
                        int auto_max_pct,
                        int manual_brightness);

StatusSnapshot getStatusSnapshot();
size_t writeStatusJson(char* out, size_t out_len);

}  // namespace services::backlight
