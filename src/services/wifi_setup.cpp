#include "services/wifi_setup.h"

#include <ArduinoOTA.h>
#include <Update.h>
#include <WiFi.h>
#include <WiFiManager.h>

#include <cstdio>
#include <cstring>

#include <Preferences.h>
#include <esp_system.h>
#include <esp_wifi.h>

#ifdef WM_MDNS
#include <ESPmDNS.h>
#endif

#include "config.h"
#include "hardware/display.h"
#include "services/mqtt_backlight.h"
#include "services/radar_location.h"
#include "ui/radar_range.h"
#include "ui/status_screens.h"

portMUX_TYPE s_boot_mux = portMUX_INITIALIZER_UNLOCKED;
volatile bool s_boot_tap_pending = false;
volatile bool s_boot_is_down = false;
volatile unsigned long s_boot_down_ms = 0;
bool s_long_press_handled = false;
bool s_boot_interrupt_attached = false;

void IRAM_ATTR onBootButtonIsr() {
  const bool down = digitalRead(config::kBootPin) == LOW;
  const unsigned long now = millis();
  portENTER_CRITICAL_ISR(&s_boot_mux);
  if (down) {
    s_boot_is_down = true;
    s_boot_down_ms = now;
  } else if (s_boot_is_down) {
    const unsigned long held = now - s_boot_down_ms;
    if (held >= config::kBootTapMinMs && held < config::kBootResetHoldMs) {
      s_boot_tap_pending = true;
    }
    s_boot_is_down = false;
  }
  portEXIT_CRITICAL_ISR(&s_boot_mux);
}

void initBootButton() {
  pinMode(config::kBootPin, INPUT_PULLUP);
  if (s_boot_interrupt_attached) {
    return;
  }
  attachInterrupt(digitalPinToInterrupt(static_cast<uint8_t>(config::kBootPin)),
                  onBootButtonIsr, CHANGE);
  s_boot_interrupt_attached = true;
}

namespace {

/** Separate from planeradar prefs (rangeInit) to avoid NVS handle conflicts. */
constexpr char kWifiPrefsNamespace[] = "wifi";
constexpr char kPrefsForcePortalKey[] = "portal";

bool s_force_config_portal = false;
WiFiManager s_wm;
bool s_wm_configured = false;

void ensureWifiManager();
void startLanWebPortal();
void stopLanWebPortal();
bool wifiLinkUp();

constexpr int kCoordParamLen = 20;
constexpr char kCoordInputAttrs[] =
    " inputmode=\"decimal\" placeholder=\"e.g. 52.367600\"";

constexpr char kCustomHead[] =
    "<style>"
    ".radar-card{background:rgba(128,128,128,0.12);border:1px solid rgba(128,128,128,0.3);border-radius:8px;padding:10px;margin:10px 0;text-align:center;}"
    ".rbtn{color:#fff!important;border:none!important;padding:8px 12px!important;border-radius:6px!important;cursor:pointer!important;width:100%!important;margin:3px 0 6px 0!important;display:block!important;font-size:13px!important;}"
    ".rbtn-map{background:#107c41!important;font-weight:bold!important;font-size:14px!important;}"
    ".rbtn-ip{background:#0078d4!important;}"
    ".rbtn-gps{background:#4a5568!important;}"
    "#map-view{height:240px;width:100%;border-radius:6px;margin:8px 0 4px 0;border:1px solid rgba(128,128,128,0.4);display:none;}"
    "#gps-status{font-size:12px;margin-top:4px;min-height:14px;}"
    ".r-slider{width:100%!important;margin:4px 0 8px 0!important;}"
    ".bl-badge{display:inline-block;padding:3px 8px;border-radius:10px;color:#fff;font-size:12px;font-weight:bold;margin:4px 0 8px 0;background:#107c41;}"
    ".bl-row{display:flex;justify-content:space-between;font-size:12px;margin:2px 0;gap:8px;}"
    ".bl-row span:last-child{font-weight:bold;text-align:right;word-break:break-all;}"
    ".radar-footer{text-align:center;margin:20px auto 10px auto;font-size:12px;color:rgba(128,128,128,0.8);border-top:1px solid rgba(128,128,128,0.25);padding-top:10px;max-width:380px;line-height:1.5;}"
    ".radar-footer a{color:#0078d4!important;text-decoration:none!important;font-weight:bold!important;}"
    "</style>"
    "<script>"
    "var _blDrag=false,_blBusy=false,_blPend=null,_blTm=null,_blAuto=true;"
    "function _blTxt(i,t){var e=document.getElementById(i);if(e)e.innerText=t;}"
    "function blSyncH(a,mn,mx,br){"
    "var e=document.getElementById('auto_brightness');if(e)e.value=a?1:0;"
    "e=document.getElementById('_auto_sel');if(e)e.value=a?'1':'0';"
    "e=document.getElementById('auto_min_pct');if(e)e.value=mn;"
    "e=document.getElementById('auto_max_pct');if(e)e.value=mx;"
    "e=document.getElementById('brightness');if(e)e.value=br;}"
    "function blModeUI(a){_blAuto=!!a;"
    "var ab=document.getElementById('bl-auto-box'),mb=document.getElementById('bl-man-box'),tg=document.getElementById('bl-toggle');"
    "if(ab)ab.style.display=_blAuto?'block':'none';"
    "if(mb)mb.style.display=_blAuto?'none':'block';"
    "if(tg){tg.innerText=_blAuto?'Switch to Manual':'Switch to Auto';tg.style.background=_blAuto?'#4a5568':'#107c41';}}"
    "function blApply(d){if(!d)return;"
    "var st=document.getElementById('bl-status');if(st){st.innerText=d.status||'';"
    "st.style.background=(d.status&&d.status.indexOf('OFF')===0)?'#b45309':((d.status&&d.status.indexOf('Offline')>=0)?'#dc2626':(d.auto_brightness?'#107c41':'#0078d4'));}"
    "_blTxt('bl-mqtt',d.mqtt_connected?'Connected':'Disconnected');"
    "_blTxt('bl-topic',d.motion_topic||'(none)');"
    "_blTxt('bl-pres',d.presence?'Detected':'Clear');"
    "_blTxt('bl-onl',d.sensor_online?'Online':'Offline');"
    "_blTxt('bl-lux',d.lux_received?(Number(d.lux).toFixed(1)+' lx · '+d.lux_age_sec+'s ago'):'Waiting for lux');"
    "_blTxt('bl-bri',d.brightness_pct+'% · PWM '+d.brightness_pwm+'/255');"
    "blModeUI(d.auto_brightness);"
    "if(!_blDrag){"
    "var mn=document.getElementById('bl-min'),mx=document.getElementById('bl-max'),br=document.getElementById('bl-man');"
    "if(mn)mn.value=d.auto_min_pct;_blTxt('bl-min-v',d.auto_min_pct+'%');"
    "if(mx)mx.value=d.auto_max_pct;_blTxt('bl-max-v',d.auto_max_pct+'%');"
    "if(br)br.value=d.manual_brightness;_blTxt('bl-man-v',d.manual_brightness+'/255');"
    "blSyncH(d.auto_brightness,d.auto_min_pct,d.auto_max_pct,d.manual_brightness);}}"
    "function _blFlush(b){if(_blBusy){_blPend=b;return;}_blBusy=true;"
    "fetch('/set-brightness',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})"
    ".then(function(r){return r.json();}).then(blApply).catch(function(){})"
    ".finally(function(){_blBusy=false;if(_blPend!==null){var n=_blPend;_blPend=null;_blFlush(n);}});}"
    "function blSend(b,imm){if(_blTm){clearTimeout(_blTm);_blTm=null;}if(imm){_blFlush(b);}else{_blTm=setTimeout(function(){_blTm=null;_blFlush(b);},60);}}"
    "function blSlide(w,sv){_blDrag=!sv;"
    "var mnE=document.getElementById('bl-min'),mxE=document.getElementById('bl-max'),brE=document.getElementById('bl-man');"
    "var mn=mnE?parseInt(mnE.value,10):10,mx=mxE?parseInt(mxE.value,10):100,br=brE?parseInt(brE.value,10):255;"
    "if(w==='min'&&mn>mx){mx=mn;if(mxE)mxE.value=mx;}"
    "if(w==='max'&&mx<mn){mn=mx;if(mnE)mnE.value=mn;}"
    "_blTxt('bl-min-v',mn+'%');_blTxt('bl-max-v',mx+'%');_blTxt('bl-man-v',br+'/255');"
    "blSyncH(_blAuto,mn,mx,br);"
    "if(w==='man'){blSend('brightness='+br+'&save='+(sv?1:0),sv);}"
    "else{blSend('auto_min_pct='+mn+'&auto_max_pct='+mx+'&save='+(sv?1:0),sv);}}"
    "function blSetMode(v){var a=(v==='1'||v===1||v===true);blModeUI(a);"
    "var e=document.getElementById('auto_brightness');if(e)e.value=a?1:0;"
    "e=document.getElementById('_auto_sel');if(e)e.value=a?'1':'0';"
    "blSend('auto_brightness='+(a?1:0)+'&save=1',true);}"
    "function blToggle(){blSetMode(!_blAuto);}"
    "function blPoll(){if(_blDrag||!document.getElementById('bl-card'))return;"
    "fetch('/status',{cache:'no-store'}).then(function(r){return r.json();}).then(blApply).catch(function(){});}"
    "document.addEventListener('DOMContentLoaded',function(){"
    "if(document.getElementById('bl-card')){blPoll();setInterval(blPoll,2000);}"
    "if(document.getElementById('radar-repo-footer'))return;"
    "var f=document.createElement('div');f.id='radar-repo-footer';f.className='radar-footer';"
    "f.innerHTML='<div>Plane Radar <strong>" PLANE_RADAR_VERSION "</strong></div><div style=\"margin-top:4px;\"><a href=\"https://github.com/oldjiberjaber/ESP32-Plane-Radar\" target=\"_blank\" rel=\"noopener\">&#x1F517; GitHub: oldjiberjaber/ESP32-Plane-Radar</a></div>';"
    "var c=document.querySelector('.container')||document.querySelector('div')||document.body;"
    "if(c&&c.parentNode&&c!==document.body){c.appendChild(f);}else{document.body.appendChild(f);}"
    "});"
    "</script>";

constexpr char kBacklightHomeCardHtml[] =
    "<div id='bl-card' class='radar-card' style='text-align:left;'>"
    "<div style='text-align:center;font-size:15px;font-weight:bold;'>&#x1F4A1; Backlight &amp; Motion Sensor</div>"
    "<div style='text-align:center;'><span id='bl-status' class='bl-badge'>Loading...</span></div>"
    "<div class='bl-row'><span>MQTT Broker</span><span id='bl-mqtt'>-</span></div>"
    "<div class='bl-row'><span>Topic</span><span id='bl-topic'>-</span></div>"
    "<div class='bl-row'><span>Presence</span><span id='bl-pres'>-</span></div>"
    "<div class='bl-row'><span>Sensor</span><span id='bl-onl'>-</span></div>"
    "<div class='bl-row'><span>Illuminance</span><span id='bl-lux'>-</span></div>"
    "<div class='bl-row'><span>Brightness</span><span id='bl-bri'>-</span></div>"
    "<button type='button' id='bl-toggle' class='rbtn' style='background:#4a5568;margin-top:8px;' onclick='blToggle()'>Switch to Manual</button>"
    "<div id='bl-auto-box'>"
    "<div class='bl-row'><span>Auto Dark Floor (Min %)</span><span id='bl-min-v'>10%</span></div>"
    "<input type='range' id='bl-min' class='r-slider' min='5' max='80' value='10' oninput=\"blSlide('min',false)\" onchange=\"blSlide('min',true)\">"
    "<div class='bl-row'><span>Auto Daylight Ceiling (Max %)</span><span id='bl-max-v'>100%</span></div>"
    "<input type='range' id='bl-max' class='r-slider' min='20' max='100' value='100' oninput=\"blSlide('max',false)\" onchange=\"blSlide('max',true)\">"
    "</div>"
    "<div id='bl-man-box' style='display:none;'>"
    "<div class='bl-row'><span>Manual Brightness (0-255)</span><span id='bl-man-v'>255/255</span></div>"
    "<input type='range' id='bl-man' class='r-slider' min='0' max='255' value='255' oninput=\"blSlide('man',false)\" onchange=\"blSlide('man',true)\">"
    "</div>"
    "</div>";

constexpr char kGpsToolsHtml[] =
    "<div class='radar-card'>"
    "<div style='font-size:15px;font-weight:bold;margin-bottom:6px;'>&#x1F4CD; Radar Center Location</div>"
    "<button type='button' class='rbtn rbtn-map' onclick='openMapPicker()'>&#x1F5FA;&#xFE0F; Pick Location on Map</button>"
    "<button type='button' class='rbtn rbtn-ip' onclick='fetchIpLocation()'>&#x1F310; Auto-Detect via IP</button>"
    "<button type='button' class='rbtn rbtn-gps' onclick='fetchPhoneGps()'>&#x1F4CD; Use Phone GPS Sensor</button>"
    "<div id='map-view'></div><div id='gps-status'></div>"
    "</div>"
    "<script>"
    "function openMapPicker(){"
    "var mEl=document.getElementById('map-view'),s=document.getElementById('gps-status');mEl.style.display='block';"
    "var eLa=document.getElementById('radar_lat')||document.querySelector('input[name=\"radar_lat\"]');"
    "var eLo=document.getElementById('radar_lon')||document.querySelector('input[name=\"radar_lon\"]');"
    "var cLa=parseFloat(eLa?eLa.value:0)||52.3676,cLo=parseFloat(eLo?eLo.value:0)||4.9041;"
    "function initM(){"
    "if(window._rM){window._rM.invalidateSize();window._rM.setView([cLa,cLo],14);if(window._rMk)window._rMk.setLatLng([cLa,cLo]);return;}"
    "var map=L.map('map-view').setView([cLa,cLo],14);window._rM=map;"
    "L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png',{maxZoom:19,attribution:'&copy; OSM'}).addTo(map);"
    "var mk=L.marker([cLa,cLo],{draggable:true}).addTo(map);window._rMk=mk;"
    "function uP(la,lo){if(eLa)eLa.value=la.toFixed(6);if(eLo)eLo.value=lo.toFixed(6);s.innerHTML='<span style=\"color:#28a745;font-weight:bold;\">&#x2714; Selected: '+la.toFixed(6)+', '+lo.toFixed(6)+'</span>';}"
    "mk.on('dragend',function(e){var p=e.target.getLatLng();uP(p.lat,p.lng);});"
    "map.on('click',function(e){mk.setLatLng(e.latlng);uP(e.latlng.lat,e.latlng.lng);});"
    "s.innerHTML='<span style=\"color:#107c41;font-weight:bold;\">&#x2705; Map active: Tap anywhere or drag pin</span>';"
    "setTimeout(function(){map.invalidateSize();},250);}"
    "if(window.L){initM();}else{"
    "s.innerHTML='<span style=\"color:#0078d4;\">&#x23F3; Loading map...</span>';"
    "var c=document.createElement('link');c.rel='stylesheet';c.href='https://unpkg.com/leaflet@1.9.4/dist/leaflet.css';document.head.appendChild(c);"
    "var j=document.createElement('script');j.src='https://unpkg.com/leaflet@1.9.4/dist/leaflet.js';j.onload=initM;document.head.appendChild(j);}}"
    "function fetchPhoneGps(){"
    "var s=document.getElementById('gps-status');if(!navigator.geolocation){s.innerHTML='&#x26A0; Not supported';return;}"
    "s.innerHTML='<span style=\"color:#0078d4\">&#x23F3; Getting phone GPS...</span>';"
    "navigator.geolocation.getCurrentPosition(function(p){"
    "var la=p.coords.latitude.toFixed(6),lo=p.coords.longitude.toFixed(6);"
    "var eLa=document.getElementById('radar_lat')||document.querySelector('input[name=\"radar_lat\"]');"
    "var eLo=document.getElementById('radar_lon')||document.querySelector('input[name=\"radar_lon\"]');"
    "if(eLa)eLa.value=la;if(eLo)eLo.value=lo;s.innerHTML='<span style=\"color:#28a745;font-weight:bold;\">&#x2714; Acquired: '+la+', '+lo+'</span>';"
    "if(window._rM){window._rM.setView([parseFloat(la),parseFloat(lo)],15);if(window._rMk)window._rMk.setLatLng([parseFloat(la),parseFloat(lo)]);}"
    "},function(){s.innerHTML='<span style=\"color:#d9534f\">&#x26A0; GPS blocked (requires HTTPS). Tap Map above.</span>';},{enableHighAccuracy:true,timeout:10000});}"
    "function fetchIpLocation(){"
    "var s=document.getElementById('gps-status');s.innerHTML='<span style=\"color:#0078d4\">&#x23F3; Detecting IP location...</span>';"
    "fetch('/api/geolocate').then(function(r){return r.json();}).then(function(d){"
    "if(d&&d.lat&&d.lon){var la=Number(d.lat).toFixed(6),lo=Number(d.lon).toFixed(6);"
    "var eLa=document.getElementById('radar_lat')||document.querySelector('input[name=\"radar_lat\"]');"
    "var eLo=document.getElementById('radar_lon')||document.querySelector('input[name=\"radar_lon\"]');"
    "if(eLa)eLa.value=la;if(eLo)eLo.value=lo;s.innerHTML='<span style=\"color:#28a745;font-weight:bold;\">&#x2714; IP: '+la+', '+lo+'</span>';"
    "if(window._rM){window._rM.setView([parseFloat(la),parseFloat(lo)],14);if(window._rMk)window._rMk.setLatLng([parseFloat(la),parseFloat(lo)]);}"
    "}else throw 1;}).catch(function(){s.innerHTML='<span style=\"color:#d9534f\">Auto-detect unavailable offline.</span>';});}"
    "</script>";

WiFiManagerParameter s_param_gps_tools(kGpsToolsHtml);
WiFiManagerParameter s_param_lat("radar_lat", "Latitude (deg)", "0",
                                kCoordParamLen, kCoordInputAttrs);
WiFiManagerParameter s_param_lon("radar_lon", "Longitude (deg)", "0",
                                kCoordParamLen, kCoordInputAttrs);

char s_miles_checkbox_attrs[32] = "type=\"checkbox\"";
WiFiManagerParameter s_param_miles("use_miles", "Display distances in miles", "T", 2,
                                   s_miles_checkbox_attrs, WFM_LABEL_AFTER);

char s_runways_large_attrs[32] = "type=\"checkbox\"";
WiFiManagerParameter s_param_rwys_large("show_rwys_l", "Show Major / International Airports", "T", 2,
                                        s_runways_large_attrs, WFM_LABEL_AFTER);

char s_runways_medium_attrs[32] = "type=\"checkbox\"";
WiFiManagerParameter s_param_rwys_medium("show_rwys_m", "Show Regional / Medium Airports", "T", 2,
                                         s_runways_medium_attrs, WFM_LABEL_AFTER);

char s_runways_mil_attrs[32] = "type=\"checkbox\"";
WiFiManagerParameter s_param_rwys_mil("show_rwys_mil", "Show Military Airbases & Stations", "T", 2,
                                      s_runways_mil_attrs, WFM_LABEL_AFTER);

char s_runways_small_attrs[32] = "type=\"checkbox\"";
WiFiManagerParameter s_param_rwys_small("show_rwys_s", "Show Small / GA Airfields & Strips", "T", 2,
                                        s_runways_small_attrs, WFM_LABEL_AFTER);

char s_display_card_html[768] = "";
WiFiManagerParameter s_param_display_card(s_display_card_html);
WiFiManagerParameter s_param_display_model("disp_model", "", "0", 4, "type=\"hidden\"", WFM_NO_LABEL);

char s_mqtt_card_html[640] = "";
WiFiManagerParameter s_param_mqtt_card(s_mqtt_card_html);
WiFiManagerParameter s_param_mqtt_broker("mqtt_broker", "MQTT Broker",
                                         config::kDefaultMqttBroker, 64);
WiFiManagerParameter s_param_mqtt_port("mqtt_port", "MQTT Port", "1883", 6,
                                       " inputmode=\"numeric\" placeholder=\"1883\"");
WiFiManagerParameter s_param_motion_topic("motion_topic", "Motion Sensor MQTT Topic",
                                          config::kDefaultMotionTopic, 96);
WiFiManagerParameter s_param_backlight_card(kBacklightHomeCardHtml);
WiFiManagerParameter s_param_auto_bl("auto_brightness", "", "1", 4,
                                     "type=\"hidden\"", WFM_NO_LABEL);
WiFiManagerParameter s_param_auto_min("auto_min_pct", "", "10", 4,
                                      "type=\"hidden\"", WFM_NO_LABEL);
WiFiManagerParameter s_param_auto_max("auto_max_pct", "", "100", 4,
                                      "type=\"hidden\"", WFM_NO_LABEL);
WiFiManagerParameter s_param_manual_br("brightness", "", "255", 4,
                                       "type=\"hidden\"", WFM_NO_LABEL);

constexpr char kFooterHtml[] =
    "<div id='radar-repo-footer' class='radar-footer'>"
    "<div>Plane Radar <strong>" PLANE_RADAR_VERSION "</strong></div>"
    "<div style='margin-top:4px;'><a href='https://github.com/oldjiberjaber/ESP32-Plane-Radar' target='_blank' rel='noopener'>&#x1F517; GitHub: oldjiberjaber/ESP32-Plane-Radar</a></div>"
    "</div>";
WiFiManagerParameter s_param_footer(kFooterHtml);

void refreshPortalParamDefaults() {
  char lat_buf[kCoordParamLen + 1];
  char lon_buf[kCoordParamLen + 1];
  snprintf(lat_buf, sizeof(lat_buf), "%.6f", services::location::lat());
  snprintf(lon_buf, sizeof(lon_buf), "%.6f", services::location::lon());
  s_param_lat.setValue(lat_buf, kCoordParamLen);
  s_param_lon.setValue(lon_buf, kCoordParamLen);
  snprintf(s_miles_checkbox_attrs, sizeof(s_miles_checkbox_attrs), "type=\"checkbox\"%s",
           ui::radar::useMiles() ? " checked" : "");
  s_param_miles.setValue("T", 2);

  snprintf(s_runways_large_attrs, sizeof(s_runways_large_attrs),
           "type=\"checkbox\"%s", ui::radar::showRunwaysLarge() ? " checked" : "");
  s_param_rwys_large.setValue("T", 2);

  snprintf(s_runways_medium_attrs, sizeof(s_runways_medium_attrs),
           "type=\"checkbox\"%s", ui::radar::showRunwaysMedium() ? " checked" : "");
  s_param_rwys_medium.setValue("T", 2);

  snprintf(s_runways_mil_attrs, sizeof(s_runways_mil_attrs),
           "type=\"checkbox\"%s", ui::radar::showRunwaysMilitary() ? " checked" : "");
  s_param_rwys_mil.setValue("T", 2);

  snprintf(s_runways_small_attrs, sizeof(s_runways_small_attrs),
           "type=\"checkbox\"%s", ui::radar::showRunwaysSmall() ? " checked" : "");
  s_param_rwys_small.setValue("T", 2);

  const config::DisplayModel current_model = displayGetModel();
  snprintf(s_display_card_html, sizeof(s_display_card_html),
           "<div class='radar-card' style='text-align:left;'>"
           "<div style='font-size:15px;font-weight:bold;margin-bottom:8px;text-align:center;'>&#x1F4FA; Display Hardware</div>"
           "<label style='display:block;margin:6px 0;cursor:pointer;font-size:13px;'>"
           "<input type='radio' name='_disp_radio' value='0' onchange=\"document.getElementById('disp_model').value='0'\"%s> "
           "<strong>GC9A01 (1.28&quot; 240&times;240 Round)</strong>"
           "</label>"
           "<label style='display:block;margin:6px 0;cursor:pointer;font-size:13px;'>"
           "<input type='radio' name='_disp_radio' value='1' onchange=\"document.getElementById('disp_model').value='1'\"%s> "
           "<strong>GC9B71 / GC9B72 (2.1&quot; 360&times;360 Round)</strong>"
           "</label>"
           "</div>",
           (current_model == config::DisplayModel::GC9A01_240x240) ? " checked" : "",
           (current_model == config::DisplayModel::GC9B71_360x360) ? " checked" : "");
  s_param_display_model.setValue(
      (current_model == config::DisplayModel::GC9B71_360x360) ? "1" : "0", 4);

  const auto bl = services::backlight::getStatusSnapshot();
  snprintf(s_mqtt_card_html, sizeof(s_mqtt_card_html),
           "<div class='radar-card' style='text-align:left;'>"
           "<div style='font-size:15px;font-weight:bold;margin-bottom:6px;text-align:center;'>&#x1F4E1; MQTT &amp; Motion Sensor Backlight</div>"
           "<label for='_auto_sel' style='display:block;font-size:13px;font-weight:bold;margin-bottom:4px;'>Motion Sensor Backlight Control</label>"
           "<select id='_auto_sel' style='width:100%%;padding:6px;border-radius:4px;' onchange='blSetMode(this.value)'>"
           "<option value='1'%s>Enabled (Zigbee2MQTT Auto)</option>"
           "<option value='0'%s>Disabled (Manual Fallback)</option>"
           "</select>"
           "</div>",
           bl.auto_brightness ? " selected" : "",
           bl.auto_brightness ? "" : " selected");

  char port_buf[8];
  char min_buf[5];
  char max_buf[5];
  char man_buf[5];
  snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned>(bl.mqtt_port));
  snprintf(min_buf, sizeof(min_buf), "%u", static_cast<unsigned>(bl.auto_min_pct));
  snprintf(max_buf, sizeof(max_buf), "%u", static_cast<unsigned>(bl.auto_max_pct));
  snprintf(man_buf, sizeof(man_buf), "%u", static_cast<unsigned>(bl.manual_brightness));

  s_param_mqtt_broker.setValue(bl.mqtt_broker, 64);
  s_param_mqtt_port.setValue(port_buf, 6);
  s_param_motion_topic.setValue(bl.motion_topic, 96);
  s_param_auto_bl.setValue(bl.auto_brightness ? "1" : "0", 4);
  s_param_auto_min.setValue(min_buf, 4);
  s_param_auto_max.setValue(max_buf, 4);
  s_param_manual_br.setValue(man_buf, 4);
}

void onPortalParamsSaved() {
  if (!services::location::saveFromStrings(s_param_lat.getValue(),
                                           s_param_lon.getValue())) {
    Serial.println("Invalid lat/lon in portal — keeping previous location");
  }
  ui::radar::saveMilesFromPortal(s_param_miles.getValue());
  ui::radar::saveRunwaysLargeFromPortal(s_param_rwys_large.getValue());
  ui::radar::saveRunwaysMediumFromPortal(s_param_rwys_medium.getValue());
  ui::radar::saveRunwaysMilitaryFromPortal(s_param_rwys_mil.getValue());
  ui::radar::saveRunwaysSmallFromPortal(s_param_rwys_small.getValue());
  displaySetModelFromPortal(s_param_display_model.getValue());
  const bool auto_bl = (atoi(s_param_auto_bl.getValue()) != 0);
  services::backlight::savePortalSettings(
      s_param_mqtt_broker.getValue(),
      s_param_mqtt_port.getValue(),
      auto_bl,
      s_param_motion_topic.getValue(),
      atoi(s_param_auto_min.getValue()),
      atoi(s_param_auto_max.getValue()),
      atoi(s_param_manual_br.getValue()));
  refreshPortalParamDefaults();
}

void attachPortalParams(WiFiManager& wm) {
  refreshPortalParamDefaults();
  wm.addParameter(&s_param_gps_tools);
  wm.addParameter(&s_param_lat);
  wm.addParameter(&s_param_lon);
  wm.addParameter(&s_param_miles);
  wm.addParameter(&s_param_rwys_large);
  wm.addParameter(&s_param_rwys_medium);
  wm.addParameter(&s_param_rwys_mil);
  wm.addParameter(&s_param_rwys_small);
  wm.addParameter(&s_param_display_card);
  wm.addParameter(&s_param_display_model);
  wm.addParameter(&s_param_mqtt_card);
  wm.addParameter(&s_param_mqtt_broker);
  wm.addParameter(&s_param_mqtt_port);
  wm.addParameter(&s_param_motion_topic);
  wm.addParameter(&s_param_backlight_card);
  wm.addParameter(&s_param_auto_bl);
  wm.addParameter(&s_param_auto_min);
  wm.addParameter(&s_param_auto_max);
  wm.addParameter(&s_param_manual_br);
  wm.addParameter(&s_param_footer);
  wm.setSaveParamsCallback(onPortalParamsSaved);
}

void markForceConfigPortal() {
  s_force_config_portal = true;
  Preferences prefs;
  if (!prefs.begin(kWifiPrefsNamespace, false)) {
    return;
  }
  prefs.putBool(kPrefsForcePortalKey, true);
  prefs.end();
}

bool consumeForceConfigPortal() {
  if (s_force_config_portal) {
    s_force_config_portal = false;
    Preferences prefs;
    if (prefs.begin(kWifiPrefsNamespace, false)) {
      prefs.remove(kPrefsForcePortalKey);
      prefs.end();
    }
    return true;
  }

  Preferences prefs;
  if (!prefs.begin(kWifiPrefsNamespace, true)) {
    return false;
  }
  const bool pending = prefs.getBool(kPrefsForcePortalKey, false);
  prefs.end();
  if (!pending) {
    return false;
  }

  if (prefs.begin(kWifiPrefsNamespace, false)) {
    prefs.remove(kPrefsForcePortalKey);
    prefs.end();
  }
  return true;
}

bool storedWifiCredentials() {
  wifi_mode_t mode = WIFI_MODE_NULL;
  if (esp_wifi_get_mode(&mode) != ESP_OK || mode == WIFI_MODE_NULL) {
    WiFi.mode(WIFI_STA);
    delay(50);
  }

  wifi_config_t conf = {};
  if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) {
    return false;
  }
  return conf.sta.ssid[0] != '\0';
}

void eraseWifiCredentials() {
  stopLanWebPortal();
  WiFi.setAutoReconnect(false);
  WiFi.mode(WIFI_OFF);
  delay(100);

  ensureWifiManager();
  WiFi.persistent(true);
  s_wm.resetSettings();
  s_wm.erase();
  WiFi.disconnect(true, true);
  WiFi.persistent(false);

  WiFi.mode(WIFI_OFF);
  delay(100);
}

void resetWifiCredentials() {
  markForceConfigPortal();
  eraseWifiCredentials();
  services::location::clear();
  ui::radar::unitsReset();
  Serial.println("WiFi credentials, location, and units cleared");
}

void onConfigPortalApStarted(WiFiManager*) {
  services::backlight::setForceVisible(true);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  WiFi.softAPsetHostname(config::kPortalHostname);
  statusScreenPortal();
#ifdef WM_MDNS
  if (MDNS.begin(config::kPortalHostname)) {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("Setup portal: http://%s.local (or http://%s)\n",
                  config::kPortalHostname, config::kPortalIp);
  } else {
    Serial.printf("Setup portal: http://%s (mDNS unavailable)\n", config::kPortalIp);
  }
#else
  Serial.printf("Setup portal: http://%s\n", config::kPortalIp);
#endif
}

bool wifiLinkUp() {
  return WiFi.status() == WL_CONNECTED &&
         WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

void setupCustomWebRoutes() {
  if (s_wm.server) {
    s_wm.server->on("/api/geolocate", HTTP_GET, []() {
      if (services::location::fetchFromIpGeolocation()) {
        char json[128];
        snprintf(json, sizeof(json), "{\"success\":true,\"lat\":%.6f,\"lon\":%.6f}",
                 services::location::lat(), services::location::lon());
        s_wm.server->send(200, "application/json", json);
      } else {
        s_wm.server->send(500, "application/json", "{\"success\":false}");
      }
    });

    s_wm.server->on("/status", HTTP_GET, []() {
      s_wm.server->sendHeader("Connection", "close");
      s_wm.server->sendHeader("Cache-Control", "no-store");
      char json[512];
      services::backlight::writeStatusJson(json, sizeof(json));
      s_wm.server->send(200, "application/json", json);
    });

    s_wm.server->on("/set-brightness", HTTP_POST, []() {
      s_wm.server->sendHeader("Connection", "close");
      s_wm.server->sendHeader("Cache-Control", "no-store");
      int auto_v = 0;
      int min_v = 0;
      int max_v = 0;
      int man_v = 0;
      const int* p_auto = nullptr;
      const int* p_min = nullptr;
      const int* p_max = nullptr;
      const int* p_man = nullptr;
      if (s_wm.server->hasArg("auto_brightness")) {
        const String av = s_wm.server->arg("auto_brightness");
        auto_v = (av == "1" || av.equalsIgnoreCase("true")) ? 1 : 0;
        p_auto = &auto_v;
      }
      if (s_wm.server->hasArg("auto_min_pct")) {
        min_v = s_wm.server->arg("auto_min_pct").toInt();
        p_min = &min_v;
      }
      if (s_wm.server->hasArg("auto_max_pct")) {
        max_v = s_wm.server->arg("auto_max_pct").toInt();
        p_max = &max_v;
      }
      if (s_wm.server->hasArg("brightness")) {
        man_v = s_wm.server->arg("brightness").toInt();
        p_man = &man_v;
      }
      bool save_nvs = false;
      if (s_wm.server->hasArg("save")) {
        const String sv = s_wm.server->arg("save");
        save_nvs = (sv == "1" || sv.equalsIgnoreCase("true"));
      }
      services::backlight::applyBrightnessUpdate(p_auto, p_min, p_max, p_man,
                                                 save_nvs);
      refreshPortalParamDefaults();
      char json[512];
      services::backlight::writeStatusJson(json, sizeof(json));
      s_wm.server->send(200, "application/json", json);
    });

    s_wm.server->on("/api/brightness", HTTP_GET, []() {
      s_wm.server->sendHeader("Connection", "close");
      if (s_wm.server->hasArg("val")) {
        const int val = s_wm.server->arg("val").toInt();
        if (val >= 0 && val <= 100) {
          const int auto_off = 0;
          const int pwm = static_cast<int>((val * 255 + 50) / 100);
          services::backlight::applyBrightnessUpdate(&auto_off, nullptr, nullptr,
                                                     &pwm, false);
          refreshPortalParamDefaults();
          s_wm.server->send(200, "application/json", "{\"success\":true}");
          return;
        }
      }
      s_wm.server->send(400, "application/json", "{\"error\":\"invalid val\"}");
    });
  }
}

void ensureWifiManager() {
  if (s_wm_configured) {
    return;
  }
  WiFi.setHostname(config::kPortalHostname);
  s_wm.setConfigPortalTimeout(config::kWifiPortalTimeoutSec);
  s_wm.setAPStaticIPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                           IPAddress(255, 255, 255, 0));
  s_wm.setHostname(config::kPortalHostname);
  char title_buf[32];
  snprintf(title_buf, sizeof(title_buf), "Plane Radar %s", config::kFirmwareVersion);
  s_wm.setTitle(title_buf);

  std::vector<const char*> menu = {"custom", "wifi", "param", "info", "update", "restart", "exit"};
  s_wm.setMenu(menu);
  s_wm.setCustomMenuHTML(kBacklightHomeCardHtml);
  s_wm.setCustomHeadElement(kCustomHead);

  s_wm.setAPCallback(onConfigPortalApStarted);
  s_wm.setWebServerCallback(setupCustomWebRoutes);
  attachPortalParams(s_wm);
  s_wm_configured = true;
}

void startLanWebPortal() {
  if (!wifiLinkUp() || s_wm.getWebPortalActive() ||
      s_wm.getConfigPortalActive()) {
    return;
  }
  refreshPortalParamDefaults();
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(config::kPortalHostname);
  s_wm.setConfigPortalBlocking(false);
#ifdef WM_MDNS
  MDNS.end();
  if (MDNS.begin(config::kPortalHostname)) {
    MDNS.addService("http", "tcp", 80);
  }
#endif
  s_wm.startWebPortal();
  Serial.printf("LAN config: http://%s.local or http://%s\n",
                config::kPortalHostname, WiFi.localIP().toString().c_str());
}

void stopLanWebPortal() {
  if (!s_wm.getWebPortalActive()) {
    return;
  }
  s_wm.stopWebPortal();
#ifdef WM_MDNS
  MDNS.end();
#endif
}

void prepareSta() {
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(config::kPortalHostname);
  WiFi.setSleep(WIFI_PS_NONE);
  WiFi.setAutoReconnect(true);
}

void startStaConnect(const String& ssid, const String& pass) {
  prepareSta();
  if (ssid.length() > 0) {
    WiFi.begin(ssid.c_str(), pass.c_str());
  } else {
    WiFi.begin();
  }
}

bool waitForLinkWithUi(const char* ssid_for_ui, unsigned long attempt_ms) {
  const unsigned long deadline = millis() + attempt_ms;
  while (millis() < deadline) {
    if (wifiLinkUp()) {
      return true;
    }
    bootButtonPollLongPress();
    statusScreenConnectingTick();
    delay(config::kWifiConnectingFrameMs);
  }
  return wifiLinkUp();
}

bool tryConnectWithUi(const String& ssid, const String& pass, bool show_ui) {
  if (wifiLinkUp()) {
    return true;
  }

  const char* ui_ssid = ssid.length() > 0 ? ssid.c_str() : "network";
  if (show_ui) {
    statusScreenConnectingBegin(ui_ssid);
  }

  for (uint8_t attempt = 1; attempt <= config::kWifiConnectAttempts; ++attempt) {
    if (attempt > 1) {
      Serial.printf("WiFi connect retry %u/%u\n", attempt,
                    config::kWifiConnectAttempts);
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);
      delay(400);
    }

    startStaConnect(ssid, pass);

    if (waitForLinkWithUi(ui_ssid, config::kWifiConnectAttemptMs)) {
      return true;
    }
  }

  return false;
}

bool connectSavedNetwork(bool show_ui) {
  wifi_mode_t mode = WIFI_MODE_NULL;
  if (esp_wifi_get_mode(&mode) != ESP_OK || mode == WIFI_MODE_NULL) {
    WiFi.mode(WIFI_STA);
    delay(50);
  }

  wifi_config_t conf = {};
  if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) {
    return false;
  }

  if (conf.sta.ssid[0] == '\0') {
    return false;
  }

  // ESP-IDF stores the SSID in a fixed 32-byte field. A maximum-length
  // SSID has no room for a trailing NUL, so copy it to a larger buffer
  // and explicitly terminate it before constructing an Arduino String.
  char ssid_buf[sizeof(conf.sta.ssid) + 1] = {};
  memcpy(ssid_buf, conf.sta.ssid, sizeof(conf.sta.ssid));
  ssid_buf[sizeof(conf.sta.ssid)] = '\0';

  char pass_buf[sizeof(conf.sta.password) + 1] = {};
  memcpy(pass_buf, conf.sta.password, sizeof(conf.sta.password));
  pass_buf[sizeof(conf.sta.password)] = '\0';

  const String ssid(ssid_buf);
  const String pass(pass_buf);

  return tryConnectWithUi(ssid, pass, show_ui);
}

bool openConfigPortal() {
  stopLanWebPortal();
  services::backlight::setForceVisible(true);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(50);
  statusScreenPortal();
  refreshPortalParamDefaults();
  s_wm.setConfigPortalBlocking(false);
  s_wm.startConfigPortal(config::kPortalApName);
  bool connected = false;
  while (s_wm.getConfigPortalActive()) {
    bootButtonPollLongPress();
    if (s_wm.process()) {
      connected = true;
      break;
    }
    delay(10);
  }
  services::backlight::setForceVisible(false);
  return connected ? true : wifiLinkUp();
}

}  // namespace

bool wifiShowsSetupScreenOnBoot() {
  if (s_force_config_portal) {
    return true;
  }
  Preferences prefs;
  if (!prefs.begin(kWifiPrefsNamespace, true)) {
    return false;
  }
  const bool pending = prefs.getBool(kPrefsForcePortalKey, false);
  prefs.end();
  return pending;
}

bool wifiBootButtonPressed() {
  return digitalRead(config::kBootPin) == LOW;
}

void bootButtonInit() { initBootButton(); }

bool bootButtonConsumeTap() {
  portENTER_CRITICAL(&s_boot_mux);
  const bool tap = s_boot_tap_pending;
  if (tap) {
    s_boot_tap_pending = false;
  }
  portEXIT_CRITICAL(&s_boot_mux);
  return tap;
}

void bootButtonPollLongPress() {
  if (wifiBootButtonPressed()) {
    portENTER_CRITICAL(&s_boot_mux);
    if (!s_boot_is_down) {
      s_boot_is_down = true;
      s_boot_down_ms = millis();
    }
    const unsigned long down_ms = s_boot_down_ms;
    portEXIT_CRITICAL(&s_boot_mux);

    if (!s_long_press_handled &&
        millis() - down_ms >= config::kBootResetHoldMs) {
      s_long_press_handled = true;
      Serial.println("BOOT held — resetting WiFi");
      wifiResetCredentialsAndReboot();
    }
  } else {
    portENTER_CRITICAL(&s_boot_mux);
    s_boot_is_down = false;
    portEXIT_CRITICAL(&s_boot_mux);
    s_long_press_handled = false;
  }
}

void wifiResetCredentialsAndReboot() {
  services::backlight::setForceVisible(true);
  resetWifiCredentials();
  statusScreenWifiReset();
  delay(800);
  esp_restart();
}

bool wifiReconnect() {
  initBootButton();
  Serial.println("WiFi reconnecting...");
  return connectSavedNetwork(true);
}

void setupOtaProgressHooks() {
  static bool s_ota_hooks_initialized = false;
  if (s_ota_hooks_initialized) {
    return;
  }
  s_ota_hooks_initialized = true;

  Update.onProgress([](size_t progress, size_t size) {
    static bool s_update_started = false;
    if (!s_update_started) {
      services::backlight::setForceVisible(true);
      statusScreenUpdateBegin("Firmware Update");
      s_update_started = true;
    }
    if (size > 0) {
      const int percent = static_cast<int>((progress * 100) / size);
      statusScreenUpdateProgress(percent);
    }
  });

  s_wm.setPreOtaUpdateCallback([]() {
    services::backlight::setForceVisible(true);
    statusScreenUpdateBegin("Web OTA Update");
  });

  ArduinoOTA.onStart([]() {
    services::backlight::setForceVisible(true);
    statusScreenUpdateBegin("OTA Update");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    if (total > 0) {
      const int percent = static_cast<int>((progress * 100) / total);
      statusScreenUpdateProgress(percent);
    }
  });
  ArduinoOTA.onEnd([]() {
    statusScreenUpdateEnd();
  });
  ArduinoOTA.onError([](ota_error_t error) {
    services::backlight::setForceVisible(false);
    const char* err_str = "Update Error";
    if (error == OTA_AUTH_ERROR) err_str = "Auth Failed";
    else if (error == OTA_BEGIN_ERROR) err_str = "Begin Failed";
    else if (error == OTA_CONNECT_ERROR) err_str = "Connect Failed";
    else if (error == OTA_RECEIVE_ERROR) err_str = "Receive Failed";
    else if (error == OTA_END_ERROR) err_str = "End Failed";
    statusScreenUpdateError(err_str);
  });
  ArduinoOTA.setHostname(config::kPortalHostname);
  ArduinoOTA.begin();
}

void wifiLoop() {
  ensureWifiManager();
  if (wifiLinkUp()) {
    setupOtaProgressHooks();
    ArduinoOTA.handle();
    if (!s_wm.getWebPortalActive() && !s_wm.getConfigPortalActive()) {
      startLanWebPortal();
    }
    if (s_wm.getWebPortalActive() || s_wm.getConfigPortalActive()) {
      bootButtonPollLongPress();
      // Process pending web server / DNS requests thoroughly
      for (int i = 0; i < 4; ++i) {
        s_wm.process();
      }
    }
  } else {
    stopLanWebPortal();
  }
}

bool wifiSetupConnect() {
  initBootButton();
  ensureWifiManager();

  const bool force_portal = consumeForceConfigPortal();
  WiFi.setAutoReconnect(false);

  if (force_portal) {
    eraseWifiCredentials();
    WiFi.mode(WIFI_OFF);
    delay(100);
  }

  if (force_portal) {
    Serial.println("Opening WiFi setup portal (after reset)");
    if (openConfigPortal() && wifiLinkUp()) {
      WiFi.setAutoReconnect(true);
      if (!services::location::isConfigured()) {
        services::location::fetchFromIpGeolocation();
      }
      Serial.printf("Connected: %s  IP %s\n", WiFi.SSID().c_str(),
                    WiFi.localIP().toString().c_str());
      return true;
    }
    Serial.println("WiFi connection failed");
    statusScreenConnectFailed();
    return false;
  }

  Serial.println("Connecting to WiFi (portal opens if needed)...");

  if (wifiLinkUp()) {
    WiFi.setAutoReconnect(true);
    if (!services::location::isConfigured()) {
      services::location::fetchFromIpGeolocation();
    }
    Serial.printf("Connected: %s  IP %s\n", WiFi.SSID().c_str(),
                  WiFi.localIP().toString().c_str());
    return true;
  }

  if (storedWifiCredentials() && connectSavedNetwork(true)) {
    WiFi.setAutoReconnect(true);
    if (!services::location::isConfigured()) {
      services::location::fetchFromIpGeolocation();
    }
    Serial.printf("Connected: %s  IP %s\n", WiFi.SSID().c_str(),
                  WiFi.localIP().toString().c_str());
    return true;
  }

  if (storedWifiCredentials()) {
    Serial.println("Saved WiFi could not connect — opening setup portal");
  } else {
    Serial.println("No saved WiFi — opening setup portal");
  }

  if (openConfigPortal() && wifiLinkUp()) {
    WiFi.setAutoReconnect(true);
    if (!services::location::isConfigured()) {
      services::location::fetchFromIpGeolocation();
    }
    Serial.printf("Connected: %s  IP %s\n", WiFi.SSID().c_str(),
                  WiFi.localIP().toString().c_str());
    return true;
  }

  Serial.println("WiFi connection failed");
  statusScreenConnectFailed();
  return false;
}
