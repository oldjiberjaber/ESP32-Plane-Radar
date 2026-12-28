#pragma once

#include "config.h"
#include "hardware/lgfx_config.hpp"

extern LGFX tft;

void displayInit();
config::DisplayModel displayGetModel();
void displaySetModel(config::DisplayModel model);
void displaySetModelFromPortal(const char* val);

void displaySetRawPwm(uint8_t pwm, uint8_t perceptual_pct);
uint8_t displayGetActiveBrightness();
uint8_t displayGetActivePwm();

