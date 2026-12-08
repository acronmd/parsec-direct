#pragma once
#include <arm_neon.h>
#include <stdint.h>

static inline uint8_t clamp8(int value)
{
    return value < 0 ? 0 : value > 255 ? 255 : (uint8_t)value;
}

static inline uint32_t rgba_pixel(uint8_t y, uint8_t u, uint8_t v)
{
    int luma = 298 * ((int)y - 16);
    int cb = (int)u - 128;
    int cr = (int)v - 128;
    uint32_t r = clamp8((luma + 409 * cr + 128) >> 8);
    uint32_t g = clamp8((luma - 100 * cb - 208 * cr + 128) >> 8);
    uint32_t b = clamp8((luma + 516 * cb + 128) >> 8);
    return r | (g << 8) | (b << 16) | 0xff000000U;
}

static inline int16x8_t centered(uint8x8_t value, int16_t center)
{
    return vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(value)), vdupq_n_s16(center));
}

static inline int16x4_t rounded(int32x4_t value)
{
    return vqshrn_n_s32(vaddq_s32(value, vdupq_n_s32(128)), 8);
}

static inline void rgba_vectors(uint8_t *output, uint8x8_t y, uint8x8_t u, uint8x8_t v)
{
    int16x8_t luma = centered(y, 16);
    int16x8_t cb = centered(u, 128);
    int16x8_t cr = centered(v, 128);
    int32x4_t low = vmull_n_s16(vget_low_s16(luma), 298);
    int32x4_t high = vmull_high_n_s16(luma, 298);
    uint8x8x4_t channels = {{
        vqmovun_s16(vcombine_s16(rounded(vmlal_n_s16(low, vget_low_s16(cr), 409)),
                                  rounded(vmlal_high_n_s16(high, cr, 409)))),
        vqmovun_s16(vcombine_s16(
            rounded(vmlsl_n_s16(vmlsl_n_s16(low, vget_low_s16(cb), 100), vget_low_s16(cr), 208)),
            rounded(vmlsl_high_n_s16(vmlsl_high_n_s16(high, cb, 100), cr, 208)))),
        vqmovun_s16(vcombine_s16(rounded(vmlal_n_s16(low, vget_low_s16(cb), 516)),
                                  rounded(vmlal_high_n_s16(high, cb, 516)))),
        vdup_n_u8(255),
    }};
    vst4_u8(output, channels);
}


static inline void rgba_eight(uint8_t *output, const uint8_t *y, const uint8_t *u,
                              const uint8_t *v)
{
    rgba_vectors(output, vld1_u8(y), vld1_u8(u), vld1_u8(v));
}

typedef struct {
    unsigned base;
    uint8x8_t luma;
    uint8x8_t chroma;
} PixelGather;

// A 16-byte table covers most eight-pixel groups. Its base is even so
// interleaved NV12 chroma pairs line up with the corresponding luma pixels.
static inline PixelGather pixel_gather(const unsigned *columns, unsigned width)
{
    PixelGather gather = {.base = width};
    if (width < 16)
        return gather;
    unsigned base = columns[0] & ~1U;
    if (base > width - 16)
        base = width - 16;
    if ((columns[7] | 1U) - base >= 16)
        return gather;
    uint8_t indices[8];
    for (unsigned lane = 0; lane < 8; ++lane)
        indices[lane] = columns[lane] - base;
    gather.base = base;
    gather.luma = vld1_u8(indices);
    gather.chroma = vand_u8(gather.luma, vdup_n_u8(0xfe));
    return gather;
}

static inline void rgba_gather(uint8_t *output, const uint8_t *luma, const uint8_t *chroma,
                               PixelGather gather)
{
    uint8x16_t uv = vld1q_u8(chroma + gather.base);
    rgba_vectors(output, vqtbl1_u8(vld1q_u8(luma + gather.base), gather.luma),
                 vqtbl1_u8(uv, gather.chroma),
                 vqtbl1_u8(uv, vadd_u8(gather.chroma, vdup_n_u8(1))));
}
