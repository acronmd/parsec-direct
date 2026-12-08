#pragma once

#include <stddef.h>
#include <stdint.h>

int frame_receive(const uint8_t *unit, size_t bytes, unsigned width, unsigned height,
                  uint32_t generation);
int frame_tick(void);
void frame_reset(void);
void frame_close(void);
void frame_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#include <stdbool.h>
bool frame_touch_position(unsigned x, unsigned y, bool dragging,
                          unsigned *remote_x, unsigned *remote_y);
typedef enum {
    SCALE_FIT,
    SCALE_INTEGER,
    SCALE_STRETCH,
    SCALE_INTEGER_CROP
} ScaleMode;

void frame_set_output(unsigned height, ScaleMode scaling);
void frame_prefer_gpu(bool enabled);
