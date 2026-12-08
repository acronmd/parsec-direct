#pragma once

#include <stdbool.h>
#include <stdint.h>

void gpu_set_dither(bool enabled);
bool gpu_open(unsigned width, unsigned height);
bool gpu_bind(void);
void gpu_unbind(void);
void gpu_close(void);
bool gpu_draw(const uint8_t *nv12, unsigned width, unsigned height, unsigned visible_top,
              unsigned visible_height, unsigned left, unsigned bottom,
              unsigned output_width, unsigned output_height);
bool gpu_present(void);
