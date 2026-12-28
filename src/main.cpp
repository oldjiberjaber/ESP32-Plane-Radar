/**
 * Plane Radar — WiFi setup, then radar UI on the round GC9A01 display.
 */

#include <Arduino.h>
#include <WiFi.h>

#include "config.h"
#include "hardware/display.h"
#include "services/adsb_client.h"
#include "services/mqtt_backlight.h"
#include "services/radar_location.h"
#include "services/time_service.h"
#include "services/wifi_setup.h"
#include "ui/radar_display.h"
#include "ui/radar_range.h"
#include "ui/status_screens.h"

namespace {

bool g_radar_visible = false;
uint8_t g_last_drawn_pct = 100;
unsigned long g_last_soft_dim_draw_ms = 0;
unsigned long g_wifi_down_since = 0;
unsigned long g_last_reconnect_ms = 0;
unsigned long g_last_adsb_fetch_ms = 0;
unsigned long g_last_blink_ms = 0;

void pollBackgroundServices() {
  wifiLoop();
  services::backlight::loop();
}

void showRadarIfConnected() {
  if (WiFi.status() != WL_CONNECTED) {
    g_radar_visible = false;
    return;
  }
  g_last_drawn_pct = displayGetActiveBrightness();
  g_last_soft_dim_draw_ms = millis();
  ui::radarDisplayDraw();
  g_radar_visible = true;
}

void onRangeTap() {
  ui::radar::rangeNext();
  char range_label[12];
  ui::radar::formatCurrentRing3Label(range_label, sizeof(range_label));
  Serial.printf("Range: %s (outer ~%.0f km)\n", range_label,
                ui::radar::rangeCurrent().outer_km);

  if (g_radar_visible && WiFi.status() == WL_CONNECTED) {
    ui::radarDisplayDraw();
  }
}

void handleBootButton() {
  bootButtonPollLongPress();
  if (bootButtonConsumeTap()) {
    onRangeTap();
  }
}

void fetchAndDrawAircraft() {
  const float fetch_km = ui::radar::fetchRadiusKm();
  wifiLoop();
  if (!services::adsb::fetchUpdate(services::location::lat(),
                                   services::location::lon(), fetch_km)) {
    handleBootButton();
    wifiLoop();
    return;
  }
  ui::radarDisplayRefreshAircraft();
  handleBootButton();
  wifiLoop();
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println();
  Serial.printf("Plane Radar %s\n", config::kFirmwareVersion);

  bootButtonInit();
  displayInit();
  services::backlight::init();
  ui::radarDisplayInit();
  if (wifiShowsSetupScreenOnBoot()) {
    statusScreenPortal();
  }
  services::location::init();
  ui::radar::rangeInit();
  services::adsb::setPollFn(pollBackgroundServices);

  if (wifiSetupConnect()) {
    services::time::init();
    statusScreenConnected(WiFi.localIP().toString().c_str(), config::kPortalHostUrl);
    const unsigned long until = millis() + config::kConnectedStatusDurationMs;
    while (millis() < until) {
      handleBootButton();
      wifiLoop();
      services::backlight::loop();
      delay(20);
    }
    showRadarIfConnected();
  }
}

void loop() {
  handleBootButton();
  wifiLoop();
  services::backlight::loop();

  if (WiFi.status() != WL_CONNECTED) {
    if (g_radar_visible) {
      Serial.println("WiFi lost — will reconnect");
      g_radar_visible = false;
    }

    if (g_wifi_down_since == 0) {
      g_wifi_down_since = millis();
    }

    const unsigned long down_ms = millis() - g_wifi_down_since;
    if (down_ms >= config::kWifiDownGraceMs &&
        millis() - g_last_reconnect_ms >= config::kWifiReconnectIntervalMs) {
      g_last_reconnect_ms = millis();
      if (wifiReconnect()) {
        services::time::init();
        g_wifi_down_since = 0;
        showRadarIfConnected();
      }
    }
  } else {
    g_wifi_down_since = 0;
    const unsigned long now = millis();
    if (!g_radar_visible) {
      showRadarIfConnected();
    } else {
      if (displayGetModel() == config::DisplayModel::GC9A01_240x240) {
        const uint8_t cur_pct = displayGetActiveBrightness();
        if (cur_pct != g_last_drawn_pct &&
            (cur_pct == 0 || now - g_last_soft_dim_draw_ms >= 120)) {
          g_last_drawn_pct = cur_pct;
          g_last_soft_dim_draw_ms = now;
          ui::radarDisplayDraw();
        }
      }

      if (services::adsb::hasEmergencyAircraft() &&
          now - g_last_blink_ms >= 400) {
        g_last_blink_ms = now;
        ui::radarDisplayRefreshAircraft();
      }

      if (now - g_last_adsb_fetch_ms >= config::kAdsbFetchIntervalMs) {
        g_last_adsb_fetch_ms = now;
        fetchAndDrawAircraft();
      }
    }
  }

  yield();
}
