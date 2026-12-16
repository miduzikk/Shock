#include "cdg_decoder.h"

#include <cstring>
#include <fstream>

void CDG_Decoder::reset() {
    std::memset(fb_, 0, sizeof(fb_));
    for (int i = 0; i < 16; i++) {
        palette_[i][0] = 0;
        palette_[i][1] = 0;
        palette_[i][2] = 0;
        palette_[i][3] = 255;
    }
    h_offset_ = v_offset_ = 0;
    transparent_ = -1;
    packet_ = 0;
    scratch_.assign((size_t)WIDTH * HEIGHT, 0);
}

bool CDG_Decoder::load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    std::streamoff size = f.tellg();
    if (size <= 0) return false;
    f.seekg(0, std::ios::beg);
    data_.resize((size_t)size);
    if (!f.read((char*)data_.data(), size)) {
        data_.clear();
        return false;
    }
    data_.resize((size_t)size - (size_t)size % 24); // whole packets only
    loaded_ = true;
    reset();
    return true;
}

void CDG_Decoder::scroll(int h_cmd, int v_cmd, int color, bool preset,
                         bool& changed) {
    static constexpr int DX[3] = { 0, 6, -6 };
    static constexpr int DY[3] = { 0, 12, -12 };
    int dx = DX[(h_cmd >= 0 && h_cmd <= 2) ? h_cmd : 0];
    int dy = DY[(v_cmd >= 0 && v_cmd <= 2) ? v_cmd : 0];
    if (dx == 0 && dy == 0) return;

    const size_t n = (size_t)WIDTH * HEIGHT;
    if (scratch_.size() != n) scratch_.resize(n);
    std::memcpy(scratch_.data(), fb_, n);

    for (int y = 0; y < HEIGHT; y++) {
        for (int x = 0; x < WIDTH; x++) {
            int sx = x - dx;
            int sy = y - dy;
            if (preset) {
                if (sx < 0 || sx >= WIDTH || sy < 0 || sy >= HEIGHT)
                    fb_[y][x] = (uint8_t)color;
                else
                    fb_[y][x] = scratch_[(size_t)sy * WIDTH + sx];
            } else {
                sx %= WIDTH;  if (sx < 0) sx += WIDTH;
                sy %= HEIGHT; if (sy < 0) sy += HEIGHT;
                fb_[y][x] = scratch_[(size_t)sy * WIDTH + sx];
            }
        }
    }
    changed = true;
}

void CDG_Decoder::exec_packet(const uint8_t* p, bool& changed) {
    if ((p[0] & 0x3F) != 0x09) return; // not a TV-graphics packet
    int inst = p[1] & 0x3F;
    uint8_t d[16];
    for (int i = 0; i < 16; i++) d[i] = p[4 + i] & 0x3F;

    switch (inst) {
        case 0x01: { // Memory preset
            int color = d[0] & 0x0F;
            int repeat = d[1] & 0x0F;
            if (repeat != 0) return; // 16x redundant; execute once
            std::memset(fb_, color, sizeof(fb_));
            h_offset_ = v_offset_ = 0;
            changed = true;
            break;
        }
        case 0x02: { // Border preset
            int color = d[0] & 0x0F;
            for (int y = 0; y < HEIGHT; y++) {
                bool yb = (y < 12 || y >= 204);
                for (int x = 0; x < WIDTH; x++) {
                    if (yb || x < 6 || x >= 294) fb_[y][x] = (uint8_t)color;
                }
            }
            changed = true;
            break;
        }
        case 0x06:   // Tile block (normal)
        case 0x26: { // Tile block (XOR)
            int color0 = d[0] & 0x0F;
            int color1 = d[1] & 0x0F;
            int row = d[2] & 0x1F;
            int col = d[3] & 0x3F;
            if (row > 17 || col > 49) break;
            int base_y = row * 12, base_x = col * 6;
            for (int dy = 0; dy < 12; dy++) {
                uint8_t bits = d[4 + dy];
                for (int dx = 0; dx < 6; dx++) {
                    int bit = (bits >> (5 - dx)) & 1;
                    uint8_t c = (uint8_t)(bit ? color1 : color0);
                    uint8_t& px = fb_[base_y + dy][base_x + dx];
                    if (inst == 0x06) px = c;
                    else px ^= c;
                }
            }
            changed = true;
            break;
        }
        case 0x14:   // Scroll preset
        case 0x18: { // Scroll copy
            int color = d[0] & 0x0F;
            int h_cmd = (d[1] & 0x30) >> 4;
            int v_cmd = (d[2] & 0x30) >> 4;
            h_offset_ = (uint8_t)(d[1] & 0x07);
            v_offset_ = (uint8_t)(d[2] & 0x0F);
            if (h_offset_ > 5) h_offset_ = 5;
            if (v_offset_ > 11) v_offset_ = 11;
            scroll(h_cmd, v_cmd, color, inst == 0x14, changed);
            break;
        }
        case 0x1C: // Define transparent color
            transparent_ = d[0] & 0x0F;
            changed = true;
            break;
        case 0x1E:   // Load color table low (0..7)
        case 0x1F: { // Load color table high (8..15)
            int offset = (inst == 0x1E) ? 0 : 8;
            for (int i = 0; i < 8; i++) {
                uint8_t b0 = d[2 * i] & 0x3F;
                uint8_t b1 = d[2 * i + 1] & 0x3F;
                int r4 = (b0 & 0x3C) >> 2;
                int g4 = ((b0 & 0x03) << 2) | ((b1 & 0x30) >> 4);
                int b4 = b1 & 0x0F;
                palette_[offset + i][0] = (uint8_t)(r4 * 17);
                palette_[offset + i][1] = (uint8_t)(g4 * 17);
                palette_[offset + i][2] = (uint8_t)(b4 * 17);
                palette_[offset + i][3] = 255;
            }
            changed = true;
            break;
        }
        default:
            break;
    }
}

bool CDG_Decoder::decode_next() {
    if (!loaded_ || packet_ >= packet_count()) return false;
    bool changed = false;
    exec_packet(&data_[packet_ * 24], changed);
    packet_++;
    return changed;
}

bool CDG_Decoder::advance_to(size_t target) {
    bool any = false;
    while (packet_ < target && packet_ < packet_count()) {
        if (decode_next()) any = true;
    }
    return any;
}

bool CDG_Decoder::seek_to(size_t target) {
    reset();
    return advance_to(target);
}

void CDG_Decoder::to_rgba(uint8_t* out) const {
    if (!out) return;
    for (int y = 0; y < VIEW_H; y++) {
        int sy = 12 + y + v_offset_;
        for (int x = 0; x < VIEW_W; x++) {
            int sx = 6 + x + h_offset_;
            uint8_t idx = fb_[sy][sx] & 0x0F;
            uint8_t* px = out + ((size_t)y * VIEW_W + x) * 4;
            px[0] = palette_[idx][0];
            px[1] = palette_[idx][1];
            px[2] = palette_[idx][2];
            bool transparent = (idx == transparent_);
            if (!transparent && black_transparent_ &&
                (idx == 0 ||
                 (palette_[idx][0] == 0 && palette_[idx][1] == 0 && palette_[idx][2] == 0)))
                transparent = true;
            px[3] = transparent ? 0 : palette_[idx][3];
        }
    }
}
