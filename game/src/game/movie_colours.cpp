// The colours of the movies at the start and between the chapters.
//
// 0x644A5A turns a block of 16x16 pixels from YCbCr into 32 bit RGB. It is hand written MMX and SSE; recompiled, one
// operation at a time, it took about 20 ms a picture on the console, on the title thread and with the guest lock held.
// The movies came to 12 pictures a second and their sound ran dry.
// The original calculates in floats, but every value is a whole number a float holds exactly (above 2^24 it is
// rounded, and is 255 after the clamp either way), so whole numbers give the same bytes.
#include <algorithm>
#include <cstdint>
#include <cstring>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

using kernel::R32;

namespace {

// the factors the caller (0x644C45) puts into mm5 and xmm4 to xmm7, 15 bits after the point
constexpr int32_t kLight = 0x54FB + 0x4000;
constexpr int32_t kBlueCb = 66126, kGreenCr = -26640, kGreenCb = -12812, kRedCr = 52298;

#ifdef __ARM_NEON
inline uint8x8_t Channel(int32x4_t low, int32x4_t high) {
    return vqmovun_s16(vcombine_s16(vqmovn_s32(vshrq_n_s32(low, 15)), vqmovn_s32(vshrq_n_s32(high, 15))));
}

inline void Row(const uint8_t* y, int32x4_t b0, int32x4_t b1, int32x4_t g0, int32x4_t g1, int32x4_t r0, int32x4_t r1,
                uint8_t* out) {
    const int16x8_t light = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y))), vdupq_n_s16(16));
    const int32x4_t l0 = vmulq_n_s32(vmovl_s16(vget_low_s16(light)), kLight);
    const int32x4_t l1 = vmulq_n_s32(vmovl_s16(vget_high_s16(light)), kLight);
    uint8x8x4_t pixel;
    pixel.val[0] = Channel(vaddq_s32(l0, b0), vaddq_s32(l1, b1));
    pixel.val[1] = Channel(vaddq_s32(l0, g0), vaddq_s32(l1, g1));
    pixel.val[2] = Channel(vaddq_s32(l0, r0), vaddq_s32(l1, r1));
    pixel.val[3] = vdup_n_u8(0);
    vst4_u8(out, pixel);
}
#else
inline uint8_t Clamp(int32_t v) { return uint8_t(std::clamp(v >> 15, 0, 255)); }
#endif

// two rows of eight pixels, which share four values of colour
inline void Pair(const uint8_t* y, uint32_t y_pitch, const uint8_t* cb, const uint8_t* cr, uint8_t* out, uint32_t pitch) {
#ifdef __ARM_NEON
    uint32_t cb4, cr4;
    std::memcpy(&cb4, cb, 4);
    std::memcpy(&cr4, cr, 4);
    const int16x4_t middle = vdup_n_s16(128);
    const int32x4_t b = vmovl_s16(vsub_s16(vreinterpret_s16_u16(vget_low_u16(vmovl_u8(vcreate_u8(cb4)))), middle));
    const int32x4_t r = vmovl_s16(vsub_s16(vreinterpret_s16_u16(vget_low_u16(vmovl_u8(vcreate_u8(cr4)))), middle));
    const int32x4_t blue = vmulq_n_s32(b, kBlueCb), red = vmulq_n_s32(r, kRedCr);
    const int32x4_t green = vmlaq_n_s32(vmulq_n_s32(r, kGreenCr), b, kGreenCb);
    const int32x4x2_t blues = vzipq_s32(blue, blue), greens = vzipq_s32(green, green), reds = vzipq_s32(red, red);
    for (int row = 0; row < 2; row++)
        Row(y + row * y_pitch, blues.val[0], blues.val[1], greens.val[0], greens.val[1], reds.val[0], reds.val[1],
            out + row * pitch);
#else
    for (int row = 0; row < 2; row++)
        for (int x = 0; x < 8; x++) {
            const int32_t light = (y[row * y_pitch + x] - 16) * kLight, b = cb[x / 2] - 128, r = cr[x / 2] - 128;
            uint8_t* pixel = out + row * pitch + x * 4;
            pixel[0] = Clamp(light + b * kBlueCb);
            pixel[1] = Clamp(light + r * kGreenCr + b * kGreenCb);
            pixel[2] = Clamp(light + r * kRedCr);
            pixel[3] = 0;
        }
#endif
}

}  // namespace

X86_FUNC(sub_00644A5A) {
    const uint32_t sp = ctx.esp;
    const uint8_t* y = base + X86_VA(R32(sp + 4));
    const uint8_t* cb = base + X86_VA(R32(sp + 8));
    const uint8_t* cr = base + X86_VA(R32(sp + 12));
    const uint32_t y_pitch = R32(sp + 16), c_pitch = R32(sp + 20), pitch = R32(sp + 28);
    uint8_t* out = base + X86_VA(R32(sp + 24));
    for (int rows = 0; rows < 8; rows++) {
        Pair(y, y_pitch, cb, cr, out, pitch);
        Pair(y + 8, y_pitch, cb + 4, cr + 4, out + 32, pitch);
        y += y_pitch * 2;
        cb += c_pitch;
        cr += c_pitch;
        out += pitch * 2;
    }
    ctx.eax = 0;
    ctx.esp = sp + 0x20;
}
