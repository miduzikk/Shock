#include "upscaler.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

constexpr float PI = 3.14159265358979323846f;

float lanczos3(float x) {
    if (x == 0.0f) return 1.0f;
    if (x < 0.0f) x = -x;
    if (x >= 3.0f) return 0.0f;
    float px = PI * x;
    float a = std::sin(px) / px;
    float b = std::sin(px / 3.0f) / (px / 3.0f);
    return a * b;
}

struct Tap { int idx; float w; };

void compute_taps_for(int out, int src_size, int out_size, Tap* taps) {
    float scale = (float)src_size / (float)out_size;
    float s = ((float)out + 0.5f) * scale - 0.5f;
    int i0 = (int)std::floor(s) - 2;
    float sum = 0.0f;
    for (int k = 0; k < 6; k++) {
        int idx = i0 + k;
        float w = lanczos3((float)idx - s);
        taps[k].idx = std::clamp(idx, 0, src_size - 1);
        taps[k].w = w;
        sum += w;
    }
    if (sum != 0.0f) {
        for (int k = 0; k < 6; k++) taps[k].w /= sum;
    }
}

template <typename Fn>
void parallel_rows(int begin, int end, Fn fn) {
    if (end <= begin) return;
#pragma omp parallel for schedule(static)
    for (int i = begin; i < end; i++) fn(i);
}

inline uint8_t clamp8(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)(v + 0.5f);
}

void sharpen_rgba(uint8_t* img, int w, int h, float amount,
                  std::vector<uint8_t>& copy) {
    if (amount <= 0.001f) return;
    size_t bytes = (size_t)w * h * 4;
    copy.resize(bytes);
    std::memcpy(copy.data(), img, bytes);
    const uint8_t* copy_ptr = copy.data();
    parallel_rows(0, h, [&](int y) {
        int ym = (y > 0) ? y - 1 : y;
        int yp = (y + 1 < h) ? y + 1 : y;
        for (int x = 0; x < w; x++) {
            int xm = (x > 0) ? x - 1 : x;
            int xp = (x + 1 < w) ? x + 1 : x;
            size_t o = ((size_t)y * w + x) * 4;
            for (int c = 0; c < 3; c++) {
                float center = copy_ptr[o + c];
                float up = copy_ptr[((size_t)ym * w + x) * 4 + c];
                float down = copy_ptr[((size_t)yp * w + x) * 4 + c];
                float left = copy_ptr[((size_t)y * w + xm) * 4 + c];
                float right = copy_ptr[((size_t)y * w + xp) * 4 + c];
                float lap = 4.0f * center - (up + down + left + right);
                img[o + c] = clamp8(center + amount * lap);
            }
        }
    });
}

// Cached per-thread scratch memory for the Lanczos path. Recomputing the tap
// tables and reallocating tens of megabytes every frame was the main source
// of stutter when a software upscaler was active.
struct LanczosCache {
    int sw = -1, sh = -1, dw = -1, dh = -1;
    std::vector<Tap> xt, yt;
    std::vector<float> tmp;
    std::vector<uint8_t> sharpen_copy;
};

LanczosCache& lanczos_cache() {
    static thread_local LanczosCache c;
    return c;
}

} // namespace

void upscale_bilinear(const uint8_t* src, int sw, int sh,
                      uint8_t* dst, int dw, int dh) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    float sx = (float)sw / (float)dw;
    float sy = (float)sh / (float)dh;
    parallel_rows(0, dh, [&](int y) {
        float fy = ((float)y + 0.5f) * sy - 0.5f;
        int y0 = (int)std::floor(fy);
        float ty = fy - (float)y0;
        int y1 = std::clamp(y0 + 1, 0, sh - 1);
        y0 = std::clamp(y0, 0, sh - 1);
        for (int x = 0; x < dw; x++) {
            float fx = ((float)x + 0.5f) * sx - 0.5f;
            int x0 = (int)std::floor(fx);
            float tx = fx - (float)x0;
            int x1 = std::clamp(x0 + 1, 0, sw - 1);
            x0 = std::clamp(x0, 0, sw - 1);
            const uint8_t* p00 = src + ((size_t)y0 * sw + x0) * 4;
            const uint8_t* p10 = src + ((size_t)y0 * sw + x1) * 4;
            const uint8_t* p01 = src + ((size_t)y1 * sw + x0) * 4;
            const uint8_t* p11 = src + ((size_t)y1 * sw + x1) * 4;
            uint8_t* d = dst + ((size_t)y * dw + x) * 4;
            for (int c = 0; c < 4; c++) {
                float v = (p00[c] * (1 - tx) + p10[c] * tx) * (1 - ty) +
                          (p01[c] * (1 - tx) + p11[c] * tx) * ty;
                d[c] = clamp8(v);
            }
        }
    });
}

void upscale_lanczos3(const uint8_t* src, int sw, int sh,
                      uint8_t* dst, int dw, int dh, float sharpen) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    LanczosCache& cache = lanczos_cache();
    if (cache.sw != sw || cache.sh != sh || cache.dw != dw || cache.dh != dh) {
        cache.sw = sw; cache.sh = sh; cache.dw = dw; cache.dh = dh;
        cache.xt.resize((size_t)dw * 6);
        cache.yt.resize((size_t)dh * 6);
        for (int x = 0; x < dw; x++) compute_taps_for(x, sw, dw, &cache.xt[(size_t)x * 6]);
        for (int y = 0; y < dh; y++) compute_taps_for(y, sh, dh, &cache.yt[(size_t)y * 6]);
        cache.tmp.resize((size_t)dw * sh * 4);
    }
    const std::vector<Tap>& xt = cache.xt;
    const std::vector<Tap>& yt = cache.yt;
    std::vector<float>& tmp = cache.tmp;

    // Horizontal pass: src (sw x sh) -> tmp (dw x sh), float.
    parallel_rows(0, sh, [&](int y) {
        const uint8_t* srow = src + (size_t)y * sw * 4;
        float* trow = tmp.data() + (size_t)y * dw * 4;
        for (int x = 0; x < dw; x++) {
            const Tap* tp = &xt[(size_t)x * 6];
            float r = 0, g = 0, b = 0, a = 0;
            for (int k = 0; k < 6; k++) {
                const uint8_t* p = srow + (size_t)tp[k].idx * 4;
                float w = tp[k].w;
                r += p[0] * w; g += p[1] * w; b += p[2] * w; a += p[3] * w;
            }
            float* o = trow + (size_t)x * 4;
            o[0] = r; o[1] = g; o[2] = b; o[3] = a;
        }
    });

    // Vertical pass: tmp (dw x sh) -> dst (dw x dh).
    parallel_rows(0, dh, [&](int y) {
        const Tap* tp = &yt[(size_t)y * 6];
        uint8_t* drow = dst + (size_t)y * dw * 4;
        for (int x = 0; x < dw; x++) {
            float r = 0, g = 0, b = 0, a = 0;
            for (int k = 0; k < 6; k++) {
                const float* p = tmp.data() + ((size_t)tp[k].idx * dw + x) * 4;
                float w = tp[k].w;
                r += p[0] * w; g += p[1] * w; b += p[2] * w; a += p[3] * w;
            }
            uint8_t* d = drow + (size_t)x * 4;
            d[0] = clamp8(r); d[1] = clamp8(g); d[2] = clamp8(b); d[3] = clamp8(a);
        }
    });

    sharpen_rgba(dst, dw, dh, sharpen, cache.sharpen_copy);
}
