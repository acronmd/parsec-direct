#pragma once
#include <stdbool.h>
#include <stdint.h>
#define HUD_WIDTH 164
#define HUD_HEIGHT 25
#define HUD_SCALE 2
#define HUD_MARGIN 12
void hud_toggle(void);
void hud_update(double fps, double mbps, double rtt, unsigned cap, unsigned ceiling, uint64_t missed);
bool hud_snapshot(uint8_t pixels[HUD_WIDTH * HUD_HEIGHT]);
