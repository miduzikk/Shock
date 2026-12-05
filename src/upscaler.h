#pragma once
#include <cstdint>

// Software spatial upscalers for the player surface (RGBA8, non-premultiplied).
void upscale_bilinear(const uint8_t* src, int sw, int sh,
                      uint8_t* dst, int dw, int dh);

// Lanczos3 separable upscale + optional unsharp/contrast-adaptive sharpening.
// sharpen: 0.0 = none, ~0.3 = mild, 1.0 = strong.
void upscale_lanczos3(const uint8_t* src, int sw, int sh,
                      uint8_t* dst, int dw, int dh, float sharpen);
