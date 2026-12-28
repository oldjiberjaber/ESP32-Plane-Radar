#include "services/mqtt_backlight.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClient.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "config.h"
#include "hardware/display.h"

namespace services::backlight {
namespace {

constexpr char kPrefsNamespace[] = "backlight";
constexpr char kKeyBroker[] = "broker";
constexpr char kKeyPort[] = "port";
constexpr char kKeyAuto[] = "auto_bl";
constexpr char kKeyTopic[] = "topic";
constexpr char kKeyMinPct[] = "min_pct";
constexpr char kKeyMaxPct[] = "max_pct";
constexpr char kKeyManual[] = "manual";

constexpr float kMinLux = 5.0f;
constexpr float kMaxLux = 1000.0f;
constexpr float kLuxSpan = 995.0f;
constexpr float kPerceptualExp = 0.42f;
constexpr float kGammaExp = 2.2f;
constexpr int kMinAutoPwm = 6;
constexpr unsigned long kMqttRetryIntervalMs = 5000UL;

struct BacklightState {
  char mqtt_broker[65] = {};
  uint16_t mqtt_port = config::kDefaultMqttPort;
  bool auto_brightness = config::kDefaultAutoBrightness;
  char motion_topic[97] = {};
  uint8_t auto_min_pct = config::kDefaultAutoMinPct;
  uint8_t auto_max_pct = config::kDefaultAutoMaxPct;
  uint8_t manual_brightness = config::kDefaultManualBrightness;

  bool study_presence = true;
  bool study_motion_online = true;
  float local_lux = 0.0f;
  unsigned long lux_timestamp = 0;

  uint8_t active_pct = 50;
  uint8_t active_pwm = 55;
  uint8_t current_pwm = 255;

  bool apply_immediate = true;
  bool force_visible = false;
  bool mqtt_connected = false;
  bool needs_reconnect = false;
  bool needs_resubscribe = false;
};

SemaphoreHandle_t s_mutex = nullptr;
BacklightState s_state;
unsigned long s_last_ramp_ms = 0;

// File-scope MQTT objects & buffers (only accessed from mqttTaskFn).
WiFiClient s_mqtt_net;
PubSubClient s_mqtt_client(s_mqtt_net);
TaskHandle_t s_mqtt_task = nullptr;
char s_mqtt_broker_copy[65] = {};
char s_mqtt_client_id[32] = {};
char s_sub_motion_topic[97] = {};
char s_sub_avail_topic[112] = {};
JsonDocument s_mqtt_json_doc;
char s_mqtt_payload_buf[1024] = {};
char s_mqtt_topic_buf[128] = {};

int clampInt(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

void copyTrimmed(const char* src, char* dst, size_t dst_len) {
  if (dst_len == 0) return;
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  while (*src != '\0' && isspace(static_cast<unsigned char>(*src))) {
    ++src;
  }
  size_t len = strlen(src);
  while (len > 0 && isspace(static_cast<unsigned char>(src[len - 1]))) {
    --len;
  }
  if (len >= dst_len) {
    len = dst_len - 1;
  }
  memcpy(dst, src, len);
  dst[len] = '\0';
}

void sanitizeMotionTopic(const char* raw, char* out, size_t out_len) {
  copyTrimmed(raw, out, out_len);
  size_t len = strlen(out);
  while (len > 0 && out[len - 1] == '/') {
    out[--len] = '\0';
  }
}

void sanitizeBrokerAndPort(const char* raw_broker,
                           const char* raw_port,
                           char* out_broker,
                           size_t out_broker_len,
                           uint16_t* out_port) {
  char buf[80];
  copyTrimmed(raw_broker, buf, sizeof(buf));

  const char* host_start = buf;
  if (strncasecmp(host_start, "mqtt://", 7) == 0) {
    host_start += 7;
  }

  uint16_t port = config::kDefaultMqttPort;
  char host_buf[65];
  copyTrimmed(host_start, host_buf, sizeof(host_buf));

  // Split optional embedded host:port if present.
  char* colon = strrchr(host_buf, ':');
  if (colon != nullptr && colon > host_buf) {
    const int parsed = atoi(colon + 1);
    if (parsed >= 1 && parsed <= 65535) {
      port = static_cast<uint16_t>(parsed);
    }
    *colon = '\0';
    copyTrimmed(host_buf, host_buf, sizeof(host_buf));
  }

  if (raw_port != nullptr) {
    char pbuf[16];
    copyTrimmed(raw_port, pbuf, sizeof(pbuf));
    if (pbuf[0] != '\0') {
      const int parsed = atoi(pbuf);
      port = (parsed >= 1 && parsed <= 65535) ? static_cast<uint16_t>(parsed)
                                              : config::kDefaultMqttPort;
    }
  }

  if (host_buf[0] == '\0') {
    strncpy(out_broker, config::kDefaultMqttBroker, out_broker_len - 1);
  } else {
    strncpy(out_broker, host_buf, out_broker_len - 1);
  }
  out_broker[out_broker_len - 1] = '\0';
  *out_port = port;
}

void clampAutoRange(uint8_t* min_pct, uint8_t* max_pct) {
  int mn = clampInt(*min_pct, 5, 80);
  int mx = clampInt(*max_pct, 20, 100);
  if (mx < mn) {
    mx = mn;
  }
  *min_pct = static_cast<uint8_t>(mn);
  *max_pct = static_cast<uint8_t>(mx);
}

const char* computeStatusText(bool auto_enabled,
                              bool has_topic,
                              bool sensor_online,
                              bool presence) {
  if (!auto_enabled || !has_topic) {
    return "Manual (Motion Sensor Disabled)";
  }
  if (!sensor_online) {
    return "Sensor Offline (Fallback ON)";
  }
  return presence ? "Auto (Presence Detected)" : "OFF (No Presence)";
}

void resetCachedSensorStateLocked() {
  s_state.study_presence = true;
  s_state.study_motion_online = true;
  s_state.local_lux = 0.0f;
  s_state.lux_timestamp = 0;
}

uint8_t computePerceptualPct(float lux,
                             bool lux_received,
                             uint8_t min_pct,
                             uint8_t max_pct) {
  if (!lux_received) {
    return static_cast<uint8_t>(clampInt(50, min_pct, max_pct));
  }
  if (lux <= kMinLux) {
    return min_pct;
  }
  if (lux >= kMaxLux) {
    return max_pct;
  }
  const float norm = (lux - kMinLux) / kLuxSpan;
  const float curved = static_cast<float>(min_pct) +
                       static_cast<float>(max_pct - min_pct) *
                           powf(norm, kPerceptualExp);
  return static_cast<uint8_t>(
      clampInt(static_cast<int>(lroundf(curved)), min_pct, max_pct));
}

uint8_t pctToGammaPwm(uint8_t pct) {
  const float raw = 255.0f * powf(static_cast<float>(pct) / 100.0f, kGammaExp);
  return static_cast<uint8_t>(
      clampInt(static_cast<int>(lroundf(raw)), kMinAutoPwm, 255));
}

void recomputeTargetLocked() {
  const bool has_topic = (s_state.motion_topic[0] != '\0');
  if (!s_state.auto_brightness || !has_topic) {
    s_state.active_pwm = s_state.manual_brightness;
    s_state.active_pct = static_cast<uint8_t>(
        lroundf((static_cast<float>(s_state.manual_brightness) * 100.0f) / 255.0f));
    return;
  }

  if (!s_state.study_presence && s_state.study_motion_online) {
    s_state.active_pct = 0;
    s_state.active_pwm = 0;
    return;
  }

  const bool lux_received = (s_state.lux_timestamp != 0);
  const uint8_t pct = computePerceptualPct(
      s_state.local_lux, lux_received, s_state.auto_min_pct, s_state.auto_max_pct);
  s_state.active_pct = pct;
  s_state.active_pwm = pctToGammaPwm(pct);
}

void loadSettingsFromNvs() {
  Preferences prefs;
  char broker[65] = {};
  uint16_t port = config::kDefaultMqttPort;
  bool auto_bl = config::kDefaultAutoBrightness;
  char topic[97] = {};
  uint8_t min_pct = config::kDefaultAutoMinPct;
  uint8_t max_pct = config::kDefaultAutoMaxPct;
  uint8_t manual = config::kDefaultManualBrightness;

  strncpy(broker, config::kDefaultMqttBroker, sizeof(broker) - 1);
  strncpy(topic, config::kDefaultMotionTopic, sizeof(topic) - 1);

  if (prefs.begin(kPrefsNamespace, true)) {
    String b = prefs.getString(kKeyBroker, config::kDefaultMqttBroker);
    port = prefs.getUShort(kKeyPort, config::kDefaultMqttPort);
    auto_bl = prefs.getBool(kKeyAuto, config::kDefaultAutoBrightness);
    if (prefs.isKey(kKeyTopic)) {
      String t = prefs.getString(kKeyTopic, "");
      sanitizeMotionTopic(t.c_str(), topic, sizeof(topic));
    }
    min_pct = prefs.getUChar(kKeyMinPct, config::kDefaultAutoMinPct);
    max_pct = prefs.getUChar(kKeyMaxPct, config::kDefaultAutoMaxPct);
    manual = prefs.getUChar(kKeyManual, config::kDefaultManualBrightness);
    prefs.end();

    char port_buf[8];
    snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned>(port));
    sanitizeBrokerAndPort(b.c_str(), port_buf, broker, sizeof(broker), &port);
  }

  clampAutoRange(&min_pct, &max_pct);

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  strncpy(s_state.mqtt_broker, broker, sizeof(s_state.mqtt_broker) - 1);
  s_state.mqtt_broker[sizeof(s_state.mqtt_broker) - 1] = '\0';
  s_state.mqtt_port = port;
  s_state.auto_brightness = auto_bl;
  strncpy(s_state.motion_topic, topic, sizeof(s_state.motion_topic) - 1);
  s_state.motion_topic[sizeof(s_state.motion_topic) - 1] = '\0';
  s_state.auto_min_pct = min_pct;
  s_state.auto_max_pct = max_pct;
  s_state.manual_brightness = manual;
  resetCachedSensorStateLocked();
  recomputeTargetLocked();
  s_state.apply_immediate = true;
  xSemaphoreGive(s_mutex);
}

void persistSettingsToNvs(const char* broker,
                          uint16_t port,
                          bool auto_bl,
                          const char* topic,
                          uint8_t min_pct,
                          uint8_t max_pct,
                          uint8_t manual,
                          bool include_connection) {
  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  if (include_connection) {
    prefs.putString(kKeyBroker, broker);
    prefs.putUShort(kKeyPort, port);
    prefs.putString(kKeyTopic, topic);
  }
  prefs.putBool(kKeyAuto, auto_bl);
  prefs.putUChar(kKeyMinPct, min_pct);
  prefs.putUChar(kKeyMaxPct, max_pct);
  prefs.putUChar(kKeyManual, manual);
  prefs.end();
}

void subscribeTopics(const char* base_topic) {
  if (base_topic == nullptr || base_topic[0] == '\0') {
    return;
  }
  char avail_topic[112];
  snprintf(avail_topic, sizeof(avail_topic), "%s/availability", base_topic);

  s_mqtt_client.subscribe(base_topic);
  s_mqtt_client.subscribe(avail_topic);

  strncpy(s_sub_motion_topic, base_topic, sizeof(s_sub_motion_topic) - 1);
  s_sub_motion_topic[sizeof(s_sub_motion_topic) - 1] = '\0';
  strncpy(s_sub_avail_topic, avail_topic, sizeof(s_sub_avail_topic) - 1);
  s_sub_avail_topic[sizeof(s_sub_avail_topic) - 1] = '\0';

  Serial.printf("mqtt: subscribed %s (+ /availability)\n", base_topic);
}

void unsubscribeCurrentTopics() {
  if (s_mqtt_client.connected()) {
    if (s_sub_motion_topic[0] != '\0') {
      s_mqtt_client.unsubscribe(s_sub_motion_topic);
    }
    if (s_sub_avail_topic[0] != '\0') {
      s_mqtt_client.unsubscribe(s_sub_avail_topic);
    }
  }
  s_sub_motion_topic[0] = '\0';
  s_sub_avail_topic[0] = '\0';
}

bool parseBoolVariant(JsonVariantConst v, bool* out) {
  if (v.is<bool>()) {
    *out = v.as<bool>();
    return true;
  }
  if (v.is<int>() || v.is<long>() || v.is<unsigned int>()) {
    *out = (v.as<int>() != 0);
    return true;
  }
  if (v.is<const char*>()) {
    char buf[16];
    copyTrimmed(v.as<const char*>(), buf, sizeof(buf));
    if (strcasecmp(buf, "true") == 0 || strcasecmp(buf, "1") == 0 ||
        strcasecmp(buf, "on") == 0) {
      *out = true;
      return true;
    }
    if (strcasecmp(buf, "false") == 0 || strcasecmp(buf, "0") == 0 ||
        strcasecmp(buf, "off") == 0) {
      *out = false;
      return true;
    }
  }
  return false;
}

bool parseAvailabilityVariant(JsonVariantConst v, bool* out_online) {
  if (v.is<bool>()) {
    *out_online = v.as<bool>();
    return true;
  }
  if (v.is<int>() || v.is<long>() || v.is<unsigned int>()) {
    const int n = v.as<int>();
    if (n == 1) {
      *out_online = true;
      return true;
    }
    if (n == 0) {
      *out_online = false;
      return true;
    }
    return false;
  }
  if (v.is<const char*>()) {
    char buf[16];
    copyTrimmed(v.as<const char*>(), buf, sizeof(buf));
    if (strcasecmp(buf, "online") == 0 || strcasecmp(buf, "1") == 0 ||
        strcasecmp(buf, "true") == 0) {
      *out_online = true;
      return true;
    }
    if (strcasecmp(buf, "offline") == 0 || strcasecmp(buf, "0") == 0 ||
        strcasecmp(buf, "false") == 0) {
      *out_online = false;
      return true;
    }
  }
  return false;
}

void applyMotionReading(bool has_presence,
                        bool presence_val,
                        bool has_lux,
                        float lux_val) {
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (!s_state.auto_brightness || s_state.motion_topic[0] == '\0') {
    xSemaphoreGive(s_mutex);
    return;
  }
  s_state.study_motion_online = true;
  if (has_presence) {
    s_state.study_presence = presence_val;
  }
  if (has_lux) {
    s_state.local_lux = (lux_val < 0.0f) ? 0.0f : lux_val;
    const unsigned long now = millis();
    s_state.lux_timestamp = (now != 0) ? now : 1UL;
  }
  recomputeTargetLocked();
  xSemaphoreGive(s_mutex);
}

void applyAvailabilityReading(bool online) {
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (!s_state.auto_brightness || s_state.motion_topic[0] == '\0') {
    xSemaphoreGive(s_mutex);
    return;
  }
  s_state.study_motion_online = online;
  recomputeTargetLocked();
  xSemaphoreGive(s_mutex);
}

void handleMotionPayload(size_t len) {
  s_mqtt_json_doc.clear();
  const DeserializationError err =
      deserializeJson(s_mqtt_json_doc, s_mqtt_payload_buf, len);
  if (err) {
    s_mqtt_json_doc.clear();
    return;
  }

  bool has_presence = false;
  bool presence_val = true;
  if (!s_mqtt_json_doc["presence"].isNull()) {
    has_presence = parseBoolVariant(s_mqtt_json_doc["presence"], &presence_val);
  }

  bool has_lux = false;
  float lux_val = 0.0f;
  JsonVariantConst lux_v = s_mqtt_json_doc["illuminance"];
  if (lux_v.is<float>() || lux_v.is<double>() || lux_v.is<int>() ||
      lux_v.is<unsigned int>() || lux_v.is<long>()) {
    const float candidate = lux_v.as<float>();
    if (!isnan(candidate) && !isinf(candidate)) {
      has_lux = true;
      lux_val = candidate;
    }
  }

  s_mqtt_json_doc.clear();
  applyMotionReading(has_presence, presence_val, has_lux, lux_val);
}

void handleAvailabilityPayload(size_t len) {
  char* p = s_mqtt_payload_buf;
  while (len > 0 && isspace(static_cast<unsigned char>(*p))) {
    ++p;
    --len;
  }
  while (len > 0 && isspace(static_cast<unsigned char>(p[len - 1]))) {
    --len;
  }
  p[len] = '\0';
  if (len == 0) {
    return;
  }

  bool valid = false;
  bool online = true;
  if (p[0] == '{') {
    s_mqtt_json_doc.clear();
    const DeserializationError err = deserializeJson(s_mqtt_json_doc, p, len);
    if (!err && !s_mqtt_json_doc["state"].isNull()) {
      valid = parseAvailabilityVariant(s_mqtt_json_doc["state"], &online);
    }
    s_mqtt_json_doc.clear();
  } else if (strcasecmp(p, "online") == 0 || strcasecmp(p, "1") == 0 ||
             strcasecmp(p, "true") == 0) {
    valid = true;
    online = true;
  } else if (strcasecmp(p, "offline") == 0 || strcasecmp(p, "0") == 0 ||
             strcasecmp(p, "false") == 0) {
    valid = true;
    online = false;
  }

  if (valid) {
    applyAvailabilityReading(online);
  }
}

void processCompleteMqttMessage(size_t total_len) {
  char expected[97] = {};
  char expected_avail[112] = {};
  bool auto_on = false;

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  auto_on = s_state.auto_brightness;
  if (auto_on && s_state.motion_topic[0] != '\0') {
    strncpy(expected, s_state.motion_topic, sizeof(expected) - 1);
    snprintf(expected_avail, sizeof(expected_avail), "%s/availability", expected);
  }
  xSemaphoreGive(s_mutex);

  if (!auto_on || expected[0] == '\0') {
    return;
  }
  if (strcmp(s_mqtt_topic_buf, expected) == 0) {
    handleMotionPayload(total_len);
  } else if (strcmp(s_mqtt_topic_buf, expected_avail) == 0) {
    handleAvailabilityPayload(total_len);
  }
}

void onMqttMessage(char* topic, uint8_t* payload, unsigned int length) {
  if (topic == nullptr || length >= sizeof(s_mqtt_payload_buf)) {
    return;
  }
  const size_t tlen = strlen(topic);
  if (tlen >= sizeof(s_mqtt_topic_buf)) {
    return;
  }
  memcpy(s_mqtt_topic_buf, topic, tlen + 1);
  if (length > 0 && payload != nullptr) {
    memcpy(s_mqtt_payload_buf, payload, length);
  }
  s_mqtt_payload_buf[length] = '\0';
  processCompleteMqttMessage(length);
}

void mqttTaskFn(void*) {
  const uint32_t chip_lo = static_cast<uint32_t>(ESP.getEfuseMac() & 0xFFFFFFULL);
  snprintf(s_mqtt_client_id, sizeof(s_mqtt_client_id), "plane-radar-%06lx",
           static_cast<unsigned long>(chip_lo));

  s_mqtt_client.setBufferSize(1024);
  s_mqtt_client.setKeepAlive(30);
  s_mqtt_client.setSocketTimeout(5);
  s_mqtt_client.setCallback(onMqttMessage);

  unsigned long last_retry_ms = 0;
  bool ever_attempted = false;

  for (;;) {
    bool force_vis = false;
    char broker[65] = {};
    uint16_t port = config::kDefaultMqttPort;
    char topic[97] = {};
    bool auto_on = false;
    bool need_reconnect = false;
    bool need_resub = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    force_vis = s_state.force_visible;
    strncpy(broker, s_state.mqtt_broker, sizeof(broker) - 1);
    port = s_state.mqtt_port;
    strncpy(topic, s_state.motion_topic, sizeof(topic) - 1);
    auto_on = s_state.auto_brightness;
    need_reconnect = s_state.needs_reconnect;
    need_resub = s_state.needs_resubscribe;
    s_state.needs_reconnect = false;
    xSemaphoreGive(s_mutex);

    if (WiFi.status() != WL_CONNECTED || force_vis) {
      if (s_mqtt_client.connected()) {
        s_mqtt_client.disconnect();
        Serial.println("mqtt: disconnected");
      }
      s_sub_motion_topic[0] = '\0';
      s_sub_avail_topic[0] = '\0';
      xSemaphoreTake(s_mutex, portMAX_DELAY);
      s_state.mqtt_connected = false;
      xSemaphoreGive(s_mutex);
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    if (need_reconnect) {
      if (s_mqtt_client.connected()) {
        s_mqtt_client.disconnect();
      }
      s_sub_motion_topic[0] = '\0';
      s_sub_avail_topic[0] = '\0';
      ever_attempted = false;
      xSemaphoreTake(s_mutex, portMAX_DELAY);
      s_state.mqtt_connected = false;
      xSemaphoreGive(s_mutex);
    }

    if (!s_mqtt_client.connected()) {
      const unsigned long now = millis();
      if (!ever_attempted || (now - last_retry_ms) >= kMqttRetryIntervalMs) {
        ever_attempted = true;
        last_retry_ms = now;
        strncpy(s_mqtt_broker_copy, broker, sizeof(s_mqtt_broker_copy) - 1);
        s_mqtt_broker_copy[sizeof(s_mqtt_broker_copy) - 1] = '\0';
        s_mqtt_client.setServer(s_mqtt_broker_copy, port);
        if (s_mqtt_client.connect(s_mqtt_client_id)) {
          Serial.printf("mqtt: connected to %s:%u\n", s_mqtt_broker_copy,
                        static_cast<unsigned>(port));
          s_sub_motion_topic[0] = '\0';
          s_sub_avail_topic[0] = '\0';
          xSemaphoreTake(s_mutex, portMAX_DELAY);
          s_state.mqtt_connected = true;
          s_state.needs_resubscribe = false;
          auto_on = s_state.auto_brightness;
          strncpy(topic, s_state.motion_topic, sizeof(topic) - 1);
          topic[sizeof(topic) - 1] = '\0';
          xSemaphoreGive(s_mutex);
          if (auto_on && topic[0] != '\0') {
            subscribeTopics(topic);
          }
        } else {
          xSemaphoreTake(s_mutex, portMAX_DELAY);
          s_state.mqtt_connected = false;
          xSemaphoreGive(s_mutex);
        }
      }
    } else {
      if (need_resub) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state.needs_resubscribe = false;
        xSemaphoreGive(s_mutex);
        unsubscribeCurrentTopics();
        if (auto_on && topic[0] != '\0') {
          subscribeTopics(topic);
        }
      }

      s_mqtt_client.loop();

      if (!s_mqtt_client.connected()) {
        s_sub_motion_topic[0] = '\0';
        s_sub_avail_topic[0] = '\0';
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state.mqtt_connected = false;
        xSemaphoreGive(s_mutex);
        Serial.println("mqtt: disconnected");
      }
    }

    vTaskDelay(pdMS_TO_TICKS(25));
  }
}

void updateBacklightOutput() {
  const unsigned long now = millis();

  bool force_visible = false;
  bool apply_immediate = false;
  bool auto_mode = true;
  uint8_t target_pwm = 255;
  uint8_t target_pct = 100;
  uint8_t cur_pwm = 255;

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  force_visible = s_state.force_visible;
  apply_immediate = s_state.apply_immediate;
  auto_mode = s_state.auto_brightness && (s_state.motion_topic[0] != '\0');
  target_pwm = s_state.active_pwm;
  target_pct = s_state.active_pct;
  cur_pwm = s_state.current_pwm;
  xSemaphoreGive(s_mutex);

  uint8_t desired_pwm = force_visible ? 255 : target_pwm;
  uint8_t desired_pct = force_visible ? 100 : target_pct;
  const bool immediate = force_visible || apply_immediate || !auto_mode;

  if (immediate) {
    if (cur_pwm != desired_pwm || apply_immediate ||
        displayGetActivePwm() != desired_pwm) {
      xSemaphoreTake(s_mutex, portMAX_DELAY);
      s_state.current_pwm = desired_pwm;
      s_state.apply_immediate = false;
      xSemaphoreGive(s_mutex);
      s_last_ramp_ms = now;
      displaySetRawPwm(desired_pwm, desired_pct);
    }
    return;
  }

  if (cur_pwm == desired_pwm) {
    return;
  }
  if ((now - s_last_ramp_ms) < config::kBacklightRampIntervalMs) {
    return;
  }
  s_last_ramp_ms = now;

  const int diff = static_cast<int>(desired_pwm) - static_cast<int>(cur_pwm);
  int step = abs(diff) / 10;
  if (step < 1) step = 1;
  if (step > 12) step = 12;

  uint8_t next_pwm = cur_pwm;
  if (diff > 0) {
    next_pwm = (step >= diff) ? desired_pwm
                              : static_cast<uint8_t>(cur_pwm + step);
  } else {
    next_pwm = (step >= -diff) ? desired_pwm
                               : static_cast<uint8_t>(cur_pwm - step);
  }

  uint8_t next_pct = 0;
  if (next_pwm == desired_pwm) {
    next_pct = desired_pct;
  } else if (next_pwm == 0) {
    next_pct = 0;
  } else {
    next_pct = static_cast<uint8_t>(
        (static_cast<uint32_t>(next_pwm) * 100 + 127) / 255);
  }

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_state.current_pwm = next_pwm;
  xSemaphoreGive(s_mutex);
  displaySetRawPwm(next_pwm, next_pct);
}

void escapeJsonString(const char* src, char* dst, size_t dst_len) {
  if (dst_len == 0) return;
  size_t j = 0;
  if (src != nullptr) {
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_len; ++i) {
      const unsigned char c = static_cast<unsigned char>(src[i]);
      if (c == '"' || c == '\\') {
        if (j + 2 >= dst_len) break;
        dst[j++] = '\\';
        dst[j++] = static_cast<char>(c);
      } else if (c < 0x20) {
        if (j + 6 >= dst_len) break;
        j += static_cast<size_t>(
            snprintf(dst + j, dst_len - j, "\\u%04x", static_cast<unsigned>(c)));
      } else {
        dst[j++] = static_cast<char>(c);
      }
    }
  }
  dst[j] = '\0';
}

}  // namespace

void init() {
  if (s_mutex == nullptr) {
    s_mutex = xSemaphoreCreateMutex();
  }
  loadSettingsFromNvs();
  updateBacklightOutput();
  if (s_mqtt_task == nullptr) {
    xTaskCreate(mqttTaskFn, "mqtt_bl", config::kMqttTaskStackBytes,
                nullptr, 1, &s_mqtt_task);
  }
}

void loop() {
  if (s_mutex == nullptr) {
    return;
  }
  updateBacklightOutput();
}

void setForceVisible(bool force) {
  if (s_mutex == nullptr) {
    if (force) {
      displaySetRawPwm(255, 100);
    }
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_state.force_visible = force;
  if (force) {
    s_state.current_pwm = 255;
    s_state.apply_immediate = false;
  } else {
    s_state.apply_immediate = true;
  }
  xSemaphoreGive(s_mutex);
  if (force) {
    displaySetRawPwm(255, 100);
  }
}

void applyBrightnessUpdate(const int* auto_brightness,
                           const int* auto_min_pct,
                           const int* auto_max_pct,
                           const int* manual_brightness,
                           bool save_nvs) {
  if (s_mutex == nullptr) {
    return;
  }

  bool do_save = false;
  bool auto_bl = true;
  uint8_t min_pct = config::kDefaultAutoMinPct;
  uint8_t max_pct = config::kDefaultAutoMaxPct;
  uint8_t manual = config::kDefaultManualBrightness;

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  const bool prev_auto = s_state.auto_brightness;
  if (auto_brightness != nullptr) {
    s_state.auto_brightness = (*auto_brightness != 0);
  }
  if (auto_min_pct != nullptr) {
    s_state.auto_min_pct = static_cast<uint8_t>(clampInt(*auto_min_pct, 5, 80));
  }
  if (auto_max_pct != nullptr) {
    s_state.auto_max_pct = static_cast<uint8_t>(clampInt(*auto_max_pct, 20, 100));
  }
  clampAutoRange(&s_state.auto_min_pct, &s_state.auto_max_pct);

  if (manual_brightness != nullptr) {
    s_state.manual_brightness =
        static_cast<uint8_t>(clampInt(*manual_brightness, 0, 255));
  }

  if (s_state.auto_brightness != prev_auto) {
    resetCachedSensorStateLocked();
    s_state.needs_resubscribe = true;
  }

  recomputeTargetLocked();
  if (!s_state.auto_brightness || s_state.motion_topic[0] == '\0' ||
      manual_brightness != nullptr) {
    s_state.apply_immediate = true;
  }

  if (save_nvs) {
    do_save = true;
    auto_bl = s_state.auto_brightness;
    min_pct = s_state.auto_min_pct;
    max_pct = s_state.auto_max_pct;
    manual = s_state.manual_brightness;
  }
  xSemaphoreGive(s_mutex);

  if (do_save) {
    persistSettingsToNvs(nullptr, 0, auto_bl, nullptr, min_pct, max_pct, manual, false);
  }
  updateBacklightOutput();
}

void savePortalSettings(const char* broker,
                        const char* port_str,
                        bool auto_brightness,
                        const char* motion_topic,
                        int auto_min_pct,
                        int auto_max_pct,
                        int manual_brightness) {
  if (s_mutex == nullptr) {
    return;
  }

  char clean_broker[65];
  uint16_t clean_port = config::kDefaultMqttPort;
  sanitizeBrokerAndPort(broker, port_str, clean_broker, sizeof(clean_broker), &clean_port);

  char clean_topic[97];
  sanitizeMotionTopic(motion_topic, clean_topic, sizeof(clean_topic));

  uint8_t min_pct = static_cast<uint8_t>(clampInt(auto_min_pct, 5, 80));
  uint8_t max_pct = static_cast<uint8_t>(clampInt(auto_max_pct, 20, 100));
  clampAutoRange(&min_pct, &max_pct);
  const uint8_t manual = static_cast<uint8_t>(clampInt(manual_brightness, 0, 255));

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  const bool broker_changed = (strcmp(s_state.mqtt_broker, clean_broker) != 0) ||
                              (s_state.mqtt_port != clean_port);
  const bool topic_changed = (strcmp(s_state.motion_topic, clean_topic) != 0);
  const bool auto_changed = (s_state.auto_brightness != auto_brightness);

  strncpy(s_state.mqtt_broker, clean_broker, sizeof(s_state.mqtt_broker) - 1);
  s_state.mqtt_broker[sizeof(s_state.mqtt_broker) - 1] = '\0';
  s_state.mqtt_port = clean_port;
  s_state.auto_brightness = auto_brightness;
  strncpy(s_state.motion_topic, clean_topic, sizeof(s_state.motion_topic) - 1);
  s_state.motion_topic[sizeof(s_state.motion_topic) - 1] = '\0';
  s_state.auto_min_pct = min_pct;
  s_state.auto_max_pct = max_pct;
  s_state.manual_brightness = manual;

  if (topic_changed || auto_changed) {
    resetCachedSensorStateLocked();
    s_state.needs_resubscribe = true;
  }
  if (broker_changed) {
    s_state.needs_reconnect = true;
    s_state.needs_resubscribe = true;
  }

  recomputeTargetLocked();
  s_state.apply_immediate = true;
  xSemaphoreGive(s_mutex);

  persistSettingsToNvs(clean_broker, clean_port, auto_brightness, clean_topic,
                       min_pct, max_pct, manual, true);
  updateBacklightOutput();
}

StatusSnapshot getStatusSnapshot() {
  StatusSnapshot snap;
  if (s_mutex == nullptr) {
    return snap;
  }

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  snap.mqtt_connected = s_state.mqtt_connected;
  snap.auto_brightness = s_state.auto_brightness;
  strncpy(snap.mqtt_broker, s_state.mqtt_broker, sizeof(snap.mqtt_broker) - 1);
  snap.mqtt_port = s_state.mqtt_port;
  strncpy(snap.motion_topic, s_state.motion_topic, sizeof(snap.motion_topic) - 1);
  snap.auto_min_pct = s_state.auto_min_pct;
  snap.auto_max_pct = s_state.auto_max_pct;
  snap.manual_brightness = s_state.manual_brightness;
  snap.presence = s_state.study_presence;
  snap.sensor_online = s_state.study_motion_online;
  snap.lux_received = (s_state.lux_timestamp != 0);
  snap.lux = s_state.local_lux;
  snap.lux_age_sec = snap.lux_received
                         ? (millis() - s_state.lux_timestamp) / 1000UL
                         : 0UL;
  snap.active_pct = s_state.active_pct;
  snap.active_pwm = s_state.active_pwm;
  snap.current_pwm = s_state.current_pwm;
  xSemaphoreGive(s_mutex);

  snap.status_text = computeStatusText(
      snap.auto_brightness, snap.motion_topic[0] != '\0',
      snap.sensor_online, snap.presence);
  return snap;
}

size_t writeStatusJson(char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return 0;
  }
  const StatusSnapshot snap = getStatusSnapshot();
  char broker_esc[96];
  char topic_esc[140];
  escapeJsonString(snap.mqtt_broker, broker_esc, sizeof(broker_esc));
  escapeJsonString(snap.motion_topic, topic_esc, sizeof(topic_esc));
  const float lux_val = snap.lux_received ? snap.lux : 0.0f;

  const int n = snprintf(
      out, out_len,
      "{\"mqtt_connected\":%s,\"auto_brightness\":%s,\"mqtt_broker\":\"%s\","
      "\"mqtt_port\":%u,\"motion_topic\":\"%s\",\"status\":\"%s\","
      "\"auto_min_pct\":%u,\"auto_max_pct\":%u,\"manual_brightness\":%u,"
      "\"presence\":%s,\"sensor_online\":%s,\"lux_received\":%s,"
      "\"lux\":%.1f,\"lux_age_sec\":%lu,\"brightness_pct\":%u,"
      "\"brightness_pwm\":%u}",
      snap.mqtt_connected ? "true" : "false",
      snap.auto_brightness ? "true" : "false",
      broker_esc,
      static_cast<unsigned>(snap.mqtt_port),
      topic_esc,
      snap.status_text,
      static_cast<unsigned>(snap.auto_min_pct),
      static_cast<unsigned>(snap.auto_max_pct),
      static_cast<unsigned>(snap.manual_brightness),
      snap.presence ? "true" : "false",
      snap.sensor_online ? "true" : "false",
      snap.lux_received ? "true" : "false",
      static_cast<double>(lux_val),
      snap.lux_age_sec,
      static_cast<unsigned>(snap.active_pct),
      static_cast<unsigned>(snap.current_pwm));
  if (n < 0) {
    out[0] = '\0';
    return 0;
  }
  return (static_cast<size_t>(n) >= out_len) ? (out_len - 1)
                                             : static_cast<size_t>(n);
}

}  // namespace services::backlight
