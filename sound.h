#pragma once

#include <stddef.h>
#include <stdint.h>

void sound_receive(const uint8_t *packet, size_t bytes, uint32_t expected_samples);
void sound_close(void);
