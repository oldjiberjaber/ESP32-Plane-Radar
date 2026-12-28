#include "ui/radar_display.h"

#include <lgfx/v1/lgfx_fonts.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "config.h"
#include "hardware/display.h"
#include "hardware/display_font.h"
#include "services/adsb_client.h"
#include "services/radar_location.h"
#include "ui/radar_range.h"
#include "ui/radar_theme.h"
#include "ui/runway_overlay.h"

namespace ui {
namespace radar {

uint16_t kColorBackground = 0x0000;
uint16_t kColorGrid = 0x0320;
uint16_t kColorLabel = 0xFFFF;
uint16_t kColorCenter = 0xFFFF;
uint16_t kColorMilitary = 0xF800;
uint16_t kColorCommercial = 0x07FF;
uint16_t kColorGA = 0x07E0;
uint16_t kColorHeli = 0xFFE0;
uint16_t kColorEmergency = 0xF800;
uint16_t kColorTrackVector = 0xFFFF;
uint16_t kColorTagType = 0x5DFF;
uint16_t kColorTagAltitude = 0xFFE0;
uint16_t kColorRunway = 0x4D5F;
uint16_t kColorRunwayLabel = 0x7DFF;

}  // namespace radar

namespace {

uint16_t getAircraftColor(const services::adsb::Aircraft& plane) {
  if (plane.is_emergency) {
    return radar::kColorEmergency;
  }
  if (plane.is_military ||
      plane.category == services::adsb::AircraftCategory::Military) {
    return radar::kColorMilitary;
  }
  switch (plane.category) {
    case services::adsb::AircraftCategory::Helicopter:
      return radar::kColorHeli;
    case services::adsb::AircraftCategory::GeneralAviation:
      return radar::kColorGA;
    case services::adsb::AircraftCategory::Commercial:
    default:
      return radar::kColorCommercial;
  }
}

bool s_label_metrics_ready = false;
bool s_cardinal_use_vlw = false;
bool s_scale_use_vlw = false;
float s_cardinal_vlw_size = 0.56f;
float s_scale_vlw_size = 0.50f;
float s_tag_vlw_size = 0.56f;
const lgfx::GFXfont* s_cardinal_gfx = &fonts::FreeSansBold12pt7b;
const lgfx::GFXfont* s_scale_gfx = &fonts::FreeSansBold9pt7b;
const lgfx::GFXfont* s_tag_gfx = &fonts::FreeSansBold12pt7b;

bool s_tag_label_metrics_ready = false;
bool s_tag_use_vlw = false;

int s_scale_label_max_w = 0;
int s_scale_label_h = 0;

lgfx::LovyanGFX* s_draw = &tft;
LGFX_Sprite s_frame(&tft);
bool s_frame_ready = false;

class DrawScope {
 public:
  explicit DrawScope(lgfx::LovyanGFX& gfx) : prev_(s_draw) { s_draw = &gfx; }
  ~DrawScope() { s_draw = prev_; }

 private:
  lgfx::LovyanGFX* prev_;
};

int absDiff(int a, int b) { return std::abs(a - b); }

int measureGfxHeight(const lgfx::GFXfont& font) {
  tft.setFont(&font);
  tft.setTextSize(1);
  return tft.fontHeight();
}

int measureVlwHeight(float size) {
  tft.setTextSize(size);
  return tft.fontHeight();
}

float findVlwSizeForHeight(int target_px) {
  float lo = 0.25f;
  float hi = 1.2f;
  for (int i = 0; i < 16; ++i) {
    const float mid = (lo + hi) * 0.5f;
    if (measureVlwHeight(mid) < target_px) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return hi;
}

void applyScaleStyle();

const lgfx::GFXfont* pickGfxFontClosest(
    int target_px, const lgfx::GFXfont* const* candidates, size_t count) {
  const lgfx::GFXfont* best = candidates[0];
  int best_diff = absDiff(measureGfxHeight(*best), target_px);

  for (size_t i = 1; i < count; ++i) {
    const int diff = absDiff(measureGfxHeight(*candidates[i]), target_px);
    if (diff < best_diff) {
      best_diff = diff;
      best = candidates[i];
    }
  }
  return best;
}

void initLabelMetrics() {
  if (s_label_metrics_ready) {
    return;
  }

  const int cardinal_target = radar::cardinalLabelHeightPx();

  if (displayFontIsSmooth()) {
    s_cardinal_use_vlw = true;
    s_cardinal_vlw_size = findVlwSizeForHeight(cardinal_target);
    const int cardinal_h = measureVlwHeight(s_cardinal_vlw_size);
    const int scale_target = cardinal_h - radar::scaleBelowCardinalPx();
    s_scale_use_vlw = true;
    s_scale_vlw_size = findVlwSizeForHeight(scale_target);
  } else {
    const lgfx::GFXfont* cardinal_candidates[] = {&fonts::FreeSansBold12pt7b,
                                                  &fonts::FreeSansBold9pt7b};
    s_cardinal_gfx =
        pickGfxFontClosest(cardinal_target, cardinal_candidates, 2);
    s_cardinal_use_vlw = false;

    const int cardinal_h = measureGfxHeight(*s_cardinal_gfx);
    const int scale_target = cardinal_h - radar::scaleBelowCardinalPx();
    const lgfx::GFXfont* scale_candidates[] = {&fonts::FreeSansBold9pt7b,
                                               &fonts::FreeSansBold12pt7b};
    s_scale_gfx = pickGfxFontClosest(scale_target, scale_candidates, 2);
    s_scale_use_vlw = false;
  }

  applyScaleStyle();
  s_scale_label_h = tft.fontHeight();
  s_scale_label_max_w = 0;
  char label[12];
  for (size_t i = 0; i < radar::kRangePresetCount; ++i) {
    for (bool miles : {false, true}) {
      radar::formatRing3Label(label, sizeof(label), radar::kRangePresets[i].ring3_km,
                              miles);
      const int w = tft.textWidth(label);
      if (w > s_scale_label_max_w) {
        s_scale_label_max_w = w;
      }
    }
  }

  s_label_metrics_ready = true;
}

void initTagLabelMetrics() {
  if (s_tag_label_metrics_ready) {
    return;
  }

  const int target = radar::aircraftTagLabelHeightPx();
  if (displayFontIsSmooth()) {
    s_tag_use_vlw = true;
    s_tag_vlw_size = findVlwSizeForHeight(target);
  } else {
    const lgfx::GFXfont* tag_candidates[] = {&fonts::FreeSansBold12pt7b,
                                               &fonts::FreeSansBold9pt7b};
    s_tag_gfx = pickGfxFontClosest(target, tag_candidates, 2);
    s_tag_use_vlw = false;
  }

  s_tag_label_metrics_ready = true;
}

void initPalette() {
  const uint8_t active_pct = displayGetActiveBrightness();
  const bool soft_dim =
      (displayGetModel() == config::DisplayModel::GC9A01_240x240);

  auto scaleChan = [active_pct, soft_dim](uint8_t val) -> uint8_t {
    if (!soft_dim || active_pct >= 100) {
      return val;
    }
    if (active_pct == 0) {
      return 0;
    }
    return static_cast<uint8_t>((static_cast<uint32_t>(val) * active_pct + 50) / 100);
  };

  auto makeColor = [&](uint8_t r, uint8_t g, uint8_t b) -> uint16_t {
    const uint8_t sr = scaleChan(r);
    const uint8_t sg = scaleChan(g);
    const uint8_t sb = scaleChan(b);
    if (config::kDisplayRgbOrder) {
      return tft.color565(sb, sg, sr);
    }
    return tft.color565(sr, sg, sb);
  };

  radar::kColorBackground =
      makeColor(radar::kBgR, radar::kBgG, radar::kBgB);
  radar::kColorGrid =
      makeColor(radar::kGridR, radar::kGridG, radar::kGridB);
  radar::kColorLabel = makeColor(255, 255, 255);
  radar::kColorCenter = makeColor(255, 255, 255);

  radar::kColorMilitary =
      makeColor(radar::kMilitaryR, radar::kMilitaryG, radar::kMilitaryB);
  radar::kColorCommercial =
      makeColor(radar::kCommercialR, radar::kCommercialG, radar::kCommercialB);
  radar::kColorGA =
      makeColor(radar::kGaR, radar::kGaG, radar::kGaB);
  radar::kColorHeli =
      makeColor(radar::kHeliR, radar::kHeliG, radar::kHeliB);
  radar::kColorEmergency =
      makeColor(255, 30, 30);

  radar::kColorTrackVector =
      makeColor(radar::kTrackR, radar::kTrackG, radar::kTrackB);
  radar::kColorTagType =
      makeColor(radar::kTagTypeR, radar::kTagTypeG, radar::kTagTypeB);
  radar::kColorTagAltitude =
      makeColor(radar::kTagAltR, radar::kTagAltG, radar::kTagAltB);
  radar::kColorRunway =
      makeColor(radar::kRunwayR, radar::kRunwayG, radar::kRunwayB);
  radar::kColorRunwayLabel =
      makeColor(radar::kRunwayLabelR, radar::kRunwayLabelG, radar::kRunwayLabelB);
}

constexpr float kKmPerDeg = 111.0f;
constexpr float kDegToRad = 3.14159265f / 180.0f;

void offsetKmFromCenter(float lat, float lon, float* dx_km, float* dy_km,
                        float* dist_km) {
  // Longitude degrees shrink toward the poles; scale by cos(latitude) so
  // east-west distance isn't overstated away from the equator.
  const float center_lat_rad =
      static_cast<float>(services::location::lat()) * kDegToRad;
  *dx_km = static_cast<float>(lon - services::location::lon()) * kKmPerDeg *
           cosf(center_lat_rad);
  *dy_km =
      static_cast<float>(lat - services::location::lat()) * kKmPerDeg;
  *dist_km = sqrtf((*dx_km) * (*dx_km) + (*dy_km) * (*dy_km));
}

float innerRingMaxKm() {
  const float outer_km = radar::rangeCurrent().outer_km;
  return outer_km * (static_cast<float>(radar::gridOuterRadius() -
                                       radar::aircraftInsideRingInsetPx()) /
                     static_cast<float>(radar::gridOuterRadius()));
}

/** Flat lat/lon as x/y: 1° ≈ 111 km, north = screen up. */
void latLonToScreen(float lat, float lon, int* out_x, int* out_y) {
  const float outer_km = radar::rangeCurrent().outer_km;
  const float px_per_km = static_cast<float>(radar::gridOuterRadius()) / outer_km;

  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  offsetKmFromCenter(lat, lon, &dx_km, &dy_km, &dist_km);

  *out_x = radar::centerX() + static_cast<int>(lroundf(dx_km * px_per_km));
  *out_y = radar::centerY() - static_cast<int>(lroundf(dy_km * px_per_km));
}

bool isInsideOuterRingKm(float dist_km) { return dist_km <= innerRingMaxKm(); }

int distSqFromCenter(int x, int y) {
  const int dx = x - radar::centerX();
  const int dy = y - radar::centerY();
  return dx * dx + dy * dy;
}

bool isInsideOuterRing(int x, int y) {
  const int max_r = radar::gridOuterRadius() - radar::aircraftInsideRingInsetPx();
  return distSqFromCenter(x, y) <= max_r * max_r;
}

/** Rim dot from true bearing; always on screen edge (even if target is 50+ km away). */
bool beyondRingEdgeDotFromLatLon(float lat, float lon, int* out_x, int* out_y) {
  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  offsetKmFromCenter(lat, lon, &dx_km, &dy_km, &dist_km);
  if (dist_km < 0.01f) {
    return false;
  }
  if (isInsideOuterRingKm(dist_km)) {
    return false;
  }

  const int cx = radar::centerX();
  const int cy = radar::centerY();
  const int rim_r = radar::centerX() - radar::beyondRingScreenMarginPx();
  const float angle_rad = atan2f(dx_km, dy_km);

  *out_x = cx + static_cast<int>(lroundf(sinf(angle_rad) * rim_r));
  *out_y = cy - static_cast<int>(lroundf(cosf(angle_rad) * rim_r));
  return true;
}

struct DrawnPlane {
  int tip_x = 0;
  int tip_y = 0;
  int p1_x = 0;
  int p1_y = 0;
  int p2_x = 0;
  int p2_y = 0;
  int track_x1 = 0;
  int track_y1 = 0;
  int track_x2 = 0;
  int track_y2 = 0;
  bool has_track = false;
  int tag_x = 0;
  int tag_y = 0;
  int tag_w = 0;
  int tag_h = 0;
  bool has_tag = false;
};

struct DrawnDot {
  int x = 0;
  int y = 0;
  int r = 0;
};

DrawnPlane s_drawn_planes[services::adsb::kMaxAircraft];
size_t s_drawn_planes_count = 0;
DrawnDot s_drawn_dots[services::adsb::kMaxAircraft];
size_t s_drawn_dots_count = 0;

void drawBeyondRingDot(int x, int y, uint16_t color, int y_offset = 0) {
  const int r = radar::beyondRingDotRadiusPx();
  s_draw->fillSmoothCircle(x, y - y_offset, r, color);
}

void clipPointToOuterRing(int x0, int y0, int* x1, int* y1) {
  const int max_r = radar::gridOuterRadius();
  const int max_r_sq = max_r * max_r;
  if (distSqFromCenter(*x1, *y1) <= max_r_sq) {
    return;
  }

  const float cx = static_cast<float>(radar::centerX());
  const float cy = static_cast<float>(radar::centerY());
  const float p0x = static_cast<float>(x0) - cx;
  const float p0y = static_cast<float>(y0) - cy;
  const float dx = static_cast<float>(*x1 - x0);
  const float dy = static_cast<float>(*y1 - y0);

  const float a = dx * dx + dy * dy;
  if (a < 1e-4f) {
    *x1 = x0;
    *y1 = y0;
    return;
  }

  const float b = 2.0f * (p0x * dx + p0y * dy);
  const float c = (p0x * p0x + p0y * p0y) - static_cast<float>(max_r_sq);
  const float disc = b * b - 4.0f * a * c;
  if (disc < 0.0f) {
    *x1 = x0;
    *y1 = y0;
    return;
  }
  const float t = (-b + sqrtf(disc)) / (2.0f * a);
  const float t_clamped = std::max(0.0f, std::min(1.0f, t));
  *x1 = static_cast<int>(lroundf(static_cast<float>(x0) + t_clamped * dx));
  *y1 = static_cast<int>(lroundf(static_cast<float>(y0) + t_clamped * dy));
}

int speedLineLengthPx(float gs_knots) {
  if (gs_knots <= 0.0f) {
    return 0;
  }

  // Fixed screen scale: 60 s horizon at gs, not tied to current range zoom.
  constexpr float kKmPerKnotPerHorizon =
      1.852f * radar::kAircraftTrackHorizonSec / 3600.0f;
  const float px =
      gs_knots * kKmPerKnotPerHorizon * radar::gridOuterRadius() /
      radar::kAircraftTrackRefOuterKm * radar::kAircraftTrackLengthScale;

  const int len = static_cast<int>(px + 0.5f);
  if (len < radar::aircraftSpeedLineMinPx()) {
    return radar::aircraftSpeedLineMinPx();
  }
  return len;
}

void noseTip(int cx, int cy, float heading_deg, int* tip_x, int* tip_y) {
  constexpr float kDegToRad = 0.01745329252f;
  const float rad = heading_deg * kDegToRad;
  *tip_x = cx + static_cast<int>(lroundf(sinf(rad) * radar::aircraftNoseLenPx()));
  *tip_y = cy - static_cast<int>(lroundf(cosf(rad) * radar::aircraftNoseLenPx()));
}

void drawHeadingTriangle(int cx, int cy, float heading_deg, uint16_t color, int y_offset = 0) {
  constexpr float kDegToRad = 0.01745329252f;
  const float rad = heading_deg * kDegToRad;
  const float sin_h = sinf(rad);
  const float cos_h = cosf(rad);

  int tip_x = 0;
  int tip_y = 0;
  noseTip(cx, cy, heading_deg, &tip_x, &tip_y);

  const int base_x =
      cx - static_cast<int>(lroundf(sin_h * static_cast<float>(radar::aircraftTailLenPx())));
  const int base_y =
      cy + static_cast<int>(lroundf(cos_h * static_cast<float>(radar::aircraftTailLenPx())));

  const int wing_x = static_cast<int>(lroundf(cos_h * radar::aircraftTailHalfPx()));
  const int wing_y = static_cast<int>(lroundf(sin_h * radar::aircraftTailHalfPx()));

  s_draw->fillTriangle(tip_x, tip_y - y_offset, base_x + wing_x, base_y + wing_y - y_offset,
                       base_x - wing_x, base_y - wing_y - y_offset, color);
}

void drawSpeedVector(int cx, int cy, float heading_deg, float track_deg,
                     float gs_knots, uint16_t color, int y_offset = 0) {
  const int len = speedLineLengthPx(gs_knots);
  if (len <= 0) {
    return;
  }

  int tip_x = 0;
  int tip_y = 0;
  noseTip(cx, cy, heading_deg, &tip_x, &tip_y);

  constexpr float kDegToRad = 0.01745329252f;
  const float rad = track_deg * kDegToRad;
  int ex = tip_x + static_cast<int>(lroundf(sinf(rad) * len));
  int ey = tip_y - static_cast<int>(lroundf(cosf(rad) * len));
  clipPointToOuterRing(tip_x, tip_y, &ex, &ey);
  if (ex == tip_x && ey == tip_y) {
    return;
  }
  s_draw->drawWideLine(tip_x, tip_y - y_offset, ex, ey - y_offset, radar::aircraftTrackLineHalfWidth(),
                       color);
}

void applyTagStyle() {
  if (s_tag_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_tag_vlw_size);
  } else {
    displayFontSetBitmap(*s_draw, s_tag_gfx);
  }
}

int measureTagBlockWidth(const services::adsb::Aircraft& plane) {
  applyTagStyle();
  int max_w = 0;
  if (plane.callsign[0] != '\0') {
    const int w = s_draw->textWidth(plane.callsign);
    if (w > max_w) {
      max_w = w;
    }
  }
  if (plane.type[0] != '\0') {
    const int w = s_draw->textWidth(plane.type);
    if (w > max_w) {
      max_w = w;
    }
  }
  if (plane.alt[0] != '\0') {
    const int w = s_draw->textWidth(plane.alt);
    if (w > max_w) {
      max_w = w;
    }
  }
  return max_w;
}

struct TagBox {
  int left;
  int top;
  int right;
  int bottom;
};

void drawAircraftTag(int x, int y, const services::adsb::Aircraft& plane,
                     bool emergency_phase, TagBox* placed_boxes, size_t* box_count,
                     int y_offset = 0) {
  if (plane.is_emergency && !emergency_phase) {
    return;
  }
  initTagLabelMetrics();
  applyTagStyle();

  const int line_h = s_draw->fontHeight();
  const int block_w = measureTagBlockWidth(plane);
  if (block_w <= 0) {
    return;
  }
  const int block_h = line_h * 3;
  int ly = y - block_h / 2;

  const int symbol_half =
      radar::aircraftNoseLenPx() + radar::aircraftTailHalfPx();
  // West (left): tag toward center on the right; east (right): tag on the left.
  const bool tag_on_right = x < radar::centerX();
  int anchor_x = 0;
  int left = 0;
  int right = 0;
  if (tag_on_right) {
    anchor_x = x + symbol_half + radar::aircraftLabelGapPx();
    anchor_x = std::min(anchor_x, radar::size() - block_w - 1);
    left = anchor_x;
    right = anchor_x + block_w;
    s_draw->setTextDatum(textdatum_t::top_left);
  } else {
    anchor_x = x - symbol_half - radar::aircraftLabelGapPx();
    anchor_x = std::max(anchor_x, block_w + 1);
    left = anchor_x - block_w;
    right = anchor_x;
    s_draw->setTextDatum(textdatum_t::top_right);
  }
  ly = std::max(1, std::min(ly, radar::size() - block_h - 1));

  if (placed_boxes != nullptr && box_count != nullptr) {
    for (size_t iter = 0; iter < 4; ++iter) {
      bool collision = false;
      const int top = ly;
      const int bottom = ly + block_h;
      for (size_t b = 0; b < *box_count; ++b) {
        const auto& prev = placed_boxes[b];
        if (left < prev.right && right > prev.left && top < prev.bottom && bottom > prev.top) {
          collision = true;
          if (prev.bottom + block_h + 2 < radar::size()) {
            ly = prev.bottom + 2;
          } else if (prev.top - block_h - 2 > 0) {
            ly = prev.top - block_h - 2;
          } else {
            ly = prev.bottom + 2;
          }
          ly = std::max(1, std::min(ly, radar::size() - block_h - 1));
          break;
        }
      }
      if (!collision) {
        break;
      }
    }
    if (*box_count < services::adsb::kMaxAircraft) {
      placed_boxes[*box_count] = {left, ly, right, ly + block_h};
      ++(*box_count);
    }
  }

  if (plane.callsign[0] != '\0') {
    const uint16_t callsign_color = getAircraftColor(plane);
    s_draw->setTextColor(callsign_color, radar::kColorBackground);
    s_draw->drawString(plane.callsign, anchor_x, ly - y_offset);
  }
  ly += line_h;

  if (plane.type[0] != '\0') {
    s_draw->setTextColor(radar::kColorTagType, radar::kColorBackground);
    s_draw->drawString(plane.type, anchor_x, ly - y_offset);
  }
  ly += line_h;

  if (plane.alt[0] != '\0') {
    s_draw->setTextColor(radar::kColorTagAltitude, radar::kColorBackground);
    s_draw->drawString(plane.alt, anchor_x, ly - y_offset);
  }
}

struct AircraftDrawItem {
  size_t index = 0;
  int x = 0;
  int y = 0;
  int dist_sq = 0;
};

struct BeyondDotDrawItem {
  int x = 0;
  int y = 0;
  int dist_sq = 0;
  services::adsb::AircraftCategory category =
      services::adsb::AircraftCategory::Commercial;
  bool is_military = false;
  bool is_emergency = false;
};

void sortDrawItemsFarFirst(AircraftDrawItem* items, size_t count) {
  for (size_t i = 1; i < count; ++i) {
    const AircraftDrawItem key = items[i];
    size_t j = i;
    while (j > 0 && items[j - 1].dist_sq < key.dist_sq) {
      items[j] = items[j - 1];
      --j;
    }
    items[j] = key;
  }
}

void sortBeyondDotsFarFirst(BeyondDotDrawItem* items, size_t count) {
  for (size_t i = 1; i < count; ++i) {
    const BeyondDotDrawItem key = items[i];
    size_t j = i;
    while (j > 0 && items[j - 1].dist_sq < key.dist_sq) {
      items[j] = items[j - 1];
      --j;
    }
    items[j] = key;
  }
}

void drawAircraft(int y_offset = 0) {
  initLabelMetrics();

  const size_t n = services::adsb::aircraftCount();
  const services::adsb::Aircraft* planes = services::adsb::aircraftList();
  const bool emergency_phase = (millis() / 400) % 2 == 0;

  AircraftDrawItem items[services::adsb::kMaxAircraft];
  BeyondDotDrawItem dots[services::adsb::kMaxAircraft];
  size_t draw_count = 0;
  size_t dot_count = 0;

  for (size_t i = 0; i < n; ++i) {
    float dx_km = 0.0f;
    float dy_km = 0.0f;
    float dist_km = 0.0f;
    offsetKmFromCenter(planes[i].lat, planes[i].lon, &dx_km, &dy_km, &dist_km);

    if (isInsideOuterRingKm(dist_km)) {
      int x = 0;
      int y = 0;
      latLonToScreen(planes[i].lat, planes[i].lon, &x, &y);
      items[draw_count].index = i;
      items[draw_count].x = x;
      items[draw_count].y = y;
      items[draw_count].dist_sq = distSqFromCenter(x, y);
      ++draw_count;
      continue;
    }

    int dot_x = 0;
    int dot_y = 0;
    if (!beyondRingEdgeDotFromLatLon(planes[i].lat, planes[i].lon, &dot_x,
                                     &dot_y)) {
      continue;
    }
    dots[dot_count].x = dot_x;
    dots[dot_count].y = dot_y;
    dots[dot_count].dist_sq = distSqFromCenter(dot_x, dot_y);
    dots[dot_count].category = planes[i].category;
    dots[dot_count].is_military = planes[i].is_military;
    dots[dot_count].is_emergency = planes[i].is_emergency;
    ++dot_count;
  }

  sortBeyondDotsFarFirst(dots, dot_count);
  for (size_t d = 0; d < dot_count; ++d) {
    if (dots[d].is_emergency && !emergency_phase) {
      continue;
    }
    uint16_t dot_color = radar::kColorCommercial;
    if (dots[d].is_emergency) {
      dot_color = radar::kColorEmergency;
    } else if (dots[d].is_military ||
               dots[d].category == services::adsb::AircraftCategory::Military) {
      dot_color = radar::kColorMilitary;
    } else if (dots[d].category ==
               services::adsb::AircraftCategory::Helicopter) {
      dot_color = radar::kColorHeli;
    } else if (dots[d].category ==
               services::adsb::AircraftCategory::GeneralAviation) {
      dot_color = radar::kColorGA;
    }

    drawBeyondRingDot(dots[d].x, dots[d].y, dot_color, y_offset);
  }

  sortDrawItemsFarFirst(items, draw_count);
  TagBox placed_boxes[services::adsb::kMaxAircraft];
  size_t box_count = 0;
  for (size_t d = 0; d < draw_count; ++d) {
    const size_t i = items[d].index;
    if (planes[i].is_emergency && !emergency_phase) {
      continue;
    }
    const int x = items[d].x;
    const int y = items[d].y;
    const uint16_t plane_color = getAircraftColor(planes[i]);

    drawSpeedVector(x, y, planes[i].nose_deg, planes[i].track_deg,
                    planes[i].gs_knots, radar::kColorTrackVector, y_offset);
    drawHeadingTriangle(x, y, planes[i].nose_deg, plane_color, y_offset);
    drawAircraftTag(items[d].x, items[d].y, planes[i], emergency_phase, placed_boxes,
                    &box_count, y_offset);
  }
}

void applyCardinalStyle() {
  if (s_cardinal_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_cardinal_vlw_size);
  } else {
    displayFontSetBitmap(*s_draw, s_cardinal_gfx);
  }
}

void applyScaleStyle() {
  if (s_scale_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_scale_vlw_size);
  } else {
    displayFontSetBitmap(*s_draw, s_scale_gfx);
  }
}

void drawCardinalLabel(const char* text, int x, int y, textdatum_t datum) {
  applyCardinalStyle();
  s_draw->setTextDatum(datum);
  s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
  s_draw->drawString(text, x, y);
}

void drawScaleLabelWithBackground(const char* text, int x, int y) {
  applyScaleStyle();
  s_draw->setTextDatum(textdatum_t::middle_right);

  const int tw = s_draw->textWidth(text);
  const int th = s_draw->fontHeight();
  constexpr int kPadX = 3;
  constexpr int kPadY = 2;

  const int left = x - tw - kPadX;
  const int top = y - th / 2 - kPadY;

  s_draw->fillRect(left, top, tw + kPadX * 2, th + kPadY * 2,
                   radar::kColorBackground);
  s_draw->setTextColor(radar::kColorGrid, radar::kColorBackground);
  s_draw->drawString(text, x, y);
}

void drawGridRing(int cx, int cy, int r, uint16_t color, int y_offset = 0) {
  if (r <= 0) {
    return;
  }
  const int thickness =
      std::max(1, static_cast<int>(radar::gridStrokeHalfWidth() * 2.0f));
  for (int i = 0; i < thickness && r - i > 0; ++i) {
    s_draw->drawCircle(cx, cy - y_offset, r - i, color);
  }
}

void drawRings(int cx, int cy, int outer_radius, int y_offset = 0) {
  for (int i = 1; i <= radar::kRingCount; ++i) {
    const int r = (outer_radius * i) / radar::kRingCount;
    drawGridRing(cx, cy, r, radar::kColorGrid, y_offset);
  }
}

void drawCrosshairs(int cx, int cy, int radius, uint16_t color, int y_offset = 0) {
  s_draw->drawWideLine(cx, cy - radius - y_offset, cx, cy + radius - y_offset,
                       radar::gridStrokeHalfWidth(), color);
  s_draw->drawWideLine(cx - radius, cy - y_offset, cx + radius, cy - y_offset,
                       radar::gridStrokeHalfWidth(), color);
}

void drawCenterDot(int cx, int cy, int y_offset = 0) {
  s_draw->fillSmoothCircle(cx, cy - y_offset, radar::centerDotRadius(), radar::kColorCenter);
}

void drawCardinalLabels(int y_offset = 0) {
  const int cx = radar::centerX();
  const int cy = radar::centerY();
  const int edge = radar::size() - 1;

  drawCardinalLabel("N", cx, radar::cardinalNorthOffsetY() - y_offset, textdatum_t::top_center);
  drawCardinalLabel("S", cx, edge + radar::cardinalSouthOffsetY() - y_offset,
                    textdatum_t::bottom_center);
  drawCardinalLabel("W", 0, cy - y_offset, textdatum_t::middle_left);
  drawCardinalLabel("E", edge, cy - y_offset, textdatum_t::middle_right);
}

int scaleLabelAnchorX(int cx, int outer_radius) {
  return cx + outer_radius - radar::scaleGapFromOuterRing();
}

void drawScaleLabel(int cx, int cy, int outer_radius, int y_offset = 0) {
  char scale_label[12];
  radar::formatCurrentRing3Label(scale_label, sizeof(scale_label));
  drawScaleLabelWithBackground(scale_label,
                               scaleLabelAnchorX(cx, outer_radius), cy - y_offset);
}

template <typename Gfx>
void drawStaticGrid(Gfx& gfx, int y_offset = 0) {
  initPalette();
  initLabelMetrics();
  const DrawScope scope(gfx);
  displayFontEnsureLoaded(gfx);
  const int cx = radar::centerX();
  const int cy = radar::centerY();
  const int grid_r = radar::gridOuterRadius();

  gfx.fillScreen(radar::kColorBackground);
  drawRings(cx, cy, grid_r, y_offset);
  drawCrosshairs(cx, cy, grid_r, radar::kColorGrid, y_offset);
  runway::drawLargeAirportRunways(gfx, y_offset);
  drawCenterDot(cx, cy, y_offset);
  drawCardinalLabels(y_offset);
  drawScaleLabel(cx, cy, grid_r, y_offset);
  gfx.setTextDatum(textdatum_t::top_left);
}

int getBandHeight() {
  if (radar::size() <= 240) {
    return radar::size(); // 240px: 1 band (57.6 KB)
  }
  return 120; // 360px: 3 bands of 120px (43.2 KB)
}

bool ensureFrameSprite() {
  const int target_w = radar::size();
  const int target_h = getBandHeight();

  if (s_frame_ready) {
    if (s_frame.width() == target_w && s_frame.height() == target_h) {
      return true;
    }
    s_frame.deleteSprite();
    s_frame_ready = false;
  }

  s_frame.setColorDepth(8);
  if (s_frame.createSprite(target_w, target_h)) {
    Serial.printf("radar: 8-bit band sprite allocated (%dx%d = %u bytes), free heap=%u\n",
                  target_w, target_h, static_cast<unsigned>(target_w * target_h),
                  static_cast<unsigned>(ESP.getFreeHeap()));
    s_frame_ready = true;
    return true;
  }
  return false;
}

// Double-buffered frame: composite the grid AND aircraft into the off-screen
// band sprite, then blit it to the panel via pushSprite.
// For 240x240: 1 single 240x240 pass (57.6 KB).
// For 360x360: 3 bands of 360x120 (43.2 KB).
// Because the sprite is pre-allocated permanently at boot and uses only 43 KB,
// memory never runs out for SSL / WiFi, and the display NEVER wipes to black.
void renderFrame() {
  if (!ensureFrameSprite()) {
    return;
  }

  const int band_h = getBandHeight();
  const int total_h = radar::size();

  for (int y_offset = 0; y_offset < total_h; y_offset += band_h) {
    drawStaticGrid(s_frame, y_offset);
    {
      const DrawScope scope(s_frame);
      drawAircraft(y_offset);
    }
    s_frame.pushSprite(0, y_offset);
  }
  tft.setTextDatum(textdatum_t::top_left);
}

}  // namespace

void radarDisplayInit() {
  ensureFrameSprite();
}

void radarDisplayDraw() {
  initPalette();
  initLabelMetrics();
  renderFrame();
}

void radarDisplayRefreshAircraft() {
  initPalette();
  renderFrame();
}

}  // namespace ui
