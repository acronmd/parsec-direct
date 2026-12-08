#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *data;
    size_t size;
    unsigned type;
} Nal;

static size_t annexb_start(const uint8_t *data, size_t bytes, size_t offset, size_t *prefix)
{
    for (; offset < bytes && bytes - offset >= 3; ++offset) {
        if (data[offset] != 0 || data[offset + 1] != 0)
            continue;
        if (data[offset + 2] == 1) {
            *prefix = 3;
            return offset;
        }
        if (bytes - offset >= 4 && data[offset + 2] == 0 && data[offset + 3] == 1) {
            *prefix = 4;
            return offset;
        }
    }
    return bytes;
}

static bool annexb_next(const uint8_t *data, size_t bytes, size_t *position, Nal *nal)
{
    size_t prefix = 0;
    size_t start = annexb_start(data, bytes, *position, &prefix);
    while (start < bytes && prefix < bytes - start) {
        size_t payload = start + prefix;
        size_t end = annexb_start(data, bytes, payload, &prefix);
        *position = end;
        if (end > payload) {
            *nal = (Nal){data + payload, end - payload, data[payload] & 31U};
            return true;
        }
        start = end;
    }
    *position = bytes;
    return false;
}


static bool annexb_read_ue(const uint8_t *bytes, size_t size, size_t *bit, unsigned *value)
{
    unsigned zeros = 0;
    while (*bit < size * 8 &&
           !(bytes[*bit / 8] & (0x80U >> (*bit % 8)))) {
        ++*bit;
        if (++zeros > 31)
            return false;
    }
    if (*bit >= size * 8 || size * 8 - *bit - 1 < zeros)
        return false;
    ++*bit;
    unsigned code = 1;
    for (unsigned i = 0; i < zeros; ++i, ++*bit)
        code = (code << 1) | ((bytes[*bit / 8] >> (7 - *bit % 8)) & 1U);
    *value = code - 1;
    return true;
}

// H.264 slice_header begins with first_mb_in_slice and slice_type.
static bool annexb_b_slice(const Nal *nal)
{
    if (nal->type != 1 && nal->type != 5)
        return false;
    uint8_t header[16];
    size_t used = 0;
    unsigned zeros = 0;
    for (size_t i = 1; i < nal->size && used < sizeof(header); ++i) {
        uint8_t next = nal->data[i];
        if (zeros == 2 && next == 3) {
            zeros = 0;
            continue;
        }
        header[used++] = next;
        zeros = next == 0 ? zeros + 1 : 0;
    }
    size_t bit = 0;
    unsigned first_mb, type;
    return annexb_read_ue(header, used, &bit, &first_mb) &&
           annexb_read_ue(header, used, &bit, &type) && (type == 1 || type == 6);
}
