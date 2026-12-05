#include "spu_parser.h"
#include <cstdio>

static uint16_t rd_u16_be(const uint8_t* b) { return (uint16_t)((b[0] << 8) | b[1]); }

const char* sp_opcode_name(uint8_t op) {
    switch (op) {
        case 0x00: return "FSTA_DSP";
        case 0x01: return "STA_DSP";
        case 0x02: return "STP_DSP";
        case 0x03: return "SET_COLOR";
        case 0x04: return "SET_CONTR";
        case 0x05: return "SET_DAREA";
        case 0x06: return "SET_DSPXA";
        case 0x07: return "CHG_COLCON";
        case 0xFF: return "CMD_END";
        default:   return "UNKNOWN";
    }
}

void ycbcr_to_rgb(uint8_t y, uint8_t cb, uint8_t cr,
                  uint8_t& r, uint8_t& g, uint8_t& b) {
    int c = (int)y - 16;
    int d = (int)cb - 128;
    int e = (int)cr - 128;
    int rr = (298 * c + 409 * e + 128) >> 8;
    int gg = (298 * c - 100 * d - 208 * e + 128) >> 8;
    int bb = (298 * c + 516 * d + 128) >> 8;
    if (rr < 0) rr = 0; if (rr > 255) rr = 255;
    if (gg < 0) gg = 0; if (gg > 255) gg = 255;
    if (bb < 0) bb = 0; if (bb > 255) bb = 255;
    r = (uint8_t)rr; g = (uint8_t)gg; b = (uint8_t)bb;
}

// Parse one SP_DCSQ starting at `pos`; header = 4 bytes (stm, next_offset).
static bool parse_dcsq(const uint8_t* payload, size_t len, size_t pos, SP_DCSQ& out) {
    if (pos + 4 > len) return false;
    out.stm = rd_u16_be(payload + pos);
    out.next_offset = rd_u16_be(payload + pos + 2);
    pos += 4;

    while (pos < len) {
        uint8_t op = payload[pos++];
        SP_Command cmd{};
        cmd.opcode = op;
        cmd.args_len = 0;
        if (op == 0xFF) { out.commands.push_back(cmd); return true; }

        int nargs = 0;
        switch (op) {
            case 0x00: case 0x01: case 0x02: nargs = 0; break;
            case 0x03: case 0x04: nargs = 2; break;
            case 0x05: nargs = 6; break;
            case 0x06: nargs = 4; break;
            case 0x07: {
                // CHG_COLCON is variable-length. Keep only the size word so the
                // command stream stays in sync without a large fixed buffer.
                if (pos + 2 > len) return false;
                uint16_t sz = rd_u16_be(payload + pos);
                if (sz < 2 || pos + sz > len) return false;
                cmd.args[0] = payload[pos];
                cmd.args[1] = payload[pos + 1];
                cmd.args_len = 2;
                pos += sz;
                out.commands.push_back(cmd);
                continue;
            }
            default:
                std::fprintf(stderr, "[SPU] unknown opcode 0x%02X at pos %zu\n", op, pos - 1);
                return false;
        }
        if (pos + nargs > len) return false;
        for (int i = 0; i < nargs; i++) cmd.args[i] = payload[pos++];
        cmd.args_len = nargs;
        out.commands.push_back(cmd);
    }
    return false;
}

bool parse_spu(const uint8_t* payload, size_t len, SPU& out_spu, SPU_State& out_state) {
    out_spu = SPU{};
    out_state = SPU_State{};

    if (!payload || len < 4) return false;
    if (len > 65536) return false; // sanity: SPU max is ~53220 bytes
    out_spu.spdsz    = rd_u16_be(payload + 0);
    out_spu.sp_dcsqta = rd_u16_be(payload + 2);
    if (out_spu.sp_dcsqta >= len) return false;

    size_t pos = out_spu.sp_dcsqta;
    for (int guard = 0; guard < 64; guard++) {
        SP_DCSQ d{};
        if (!parse_dcsq(payload, len, pos, d)) break;
        out_spu.dcsqs.push_back(d);
        size_t next = d.next_offset;
        if (next == pos || next == 0) break;
        if (next >= len) break;
        if (next < out_spu.sp_dcsqta) break; // sanity: must not go back
        pos = next;
    }

    if (out_spu.dcsqs.empty()) return false;

    // Apply DCSQs in playback order and stop at the first one that actually
    // starts displaying a complete subpicture. Some streams put STA_DSP in a
    // later DCSQ than the one carrying SET_DAREA/SET_DSPXA.
    for (const SP_DCSQ& dcsq : out_spu.dcsqs) {
        for (const SP_Command& cmd : dcsq.commands) {
            switch (cmd.opcode) {
                case 0x00: case 0x01: out_state.display = true;  break;
                case 0x02: out_state.display = false; break;
                case 0x03:
                    out_state.colors[3] = (cmd.args[0] >> 4) & 0x0F;
                    out_state.colors[2] = cmd.args[0] & 0x0F;
                    out_state.colors[1] = (cmd.args[1] >> 4) & 0x0F;
                    out_state.colors[0] = cmd.args[1] & 0x0F;
                    out_state.has_color = true;
                    break;
                case 0x04:
                    out_state.contrasts[3] = (cmd.args[0] >> 4) & 0x0F;
                    out_state.contrasts[2] = cmd.args[0] & 0x0F;
                    out_state.contrasts[1] = (cmd.args[1] >> 4) & 0x0F;
                    out_state.contrasts[0] = cmd.args[1] & 0x0F;
                    out_state.has_contrast = true;
                    break;
                case 0x05:
                    out_state.start_x = (uint16_t)((cmd.args[0] << 4) | (cmd.args[1] >> 4));
                    out_state.end_x   = (uint16_t)(((cmd.args[1] & 0x0F) << 8) | cmd.args[2]);
                    out_state.start_y = (uint16_t)((cmd.args[3] << 4) | (cmd.args[4] >> 4));
                    out_state.end_y   = (uint16_t)(((cmd.args[4] & 0x0F) << 8) | cmd.args[5]);
                    out_state.has_display_area = true;
                    break;
                case 0x06:
                    out_state.top_field_offset    = rd_u16_be(cmd.args + 0);
                    out_state.bottom_field_offset = rd_u16_be(cmd.args + 2);
                    out_state.has_dspxa = true;
                    break;
                default: break;
            }
        }
        if (out_state.display && out_state.has_display_area && out_state.has_dspxa) break;
    }

    // Decode pixel data if we have offsets + area
    if (out_state.has_display_area && out_state.has_dspxa) {
        int w = (int)out_state.end_x - (int)out_state.start_x + 1;
        int h = (int)out_state.end_y - (int)out_state.start_y + 1;
        if (w > 0 && h > 0 && w <= 1920 && h <= 1080) {
            out_state.width = w;
            out_state.height = h;
            out_state.pixels.assign((size_t)w * h, 0);

            // Top field starts at offset
            if (out_state.top_field_offset < len) {
                decode_rle_field(payload + out_state.top_field_offset,
                                 len - out_state.top_field_offset,
                                 w, h, 0, out_state.pixels.data());
            }
            if (out_state.bottom_field_offset < len) {
                decode_rle_field(payload + out_state.bottom_field_offset,
                                 len - out_state.bottom_field_offset,
                                 w, h, 1, out_state.pixels.data());
            }
        }
    }

    return true;
}

// ============================================================================
// 2-bit RLE decoder for one field (top: lines 0,2,4,...; bottom: lines 1,3,5,...)
// Code lengths are identified by the number of leading zero bits:
//   - 4-bit:  n n c c                       (count 1..3)
//   - 8-bit:  0 0 n n n n c c               (count 4..15)
//   - 12-bit: 0 0 0 0 n n n n n n c c       (count 16..63)
//   - 16-bit: 0 0 0 0 0 0 n*8 c c           (count 64..255, 0 = rest of line)
// The count field already contains the final run length; no bias is added.
// After each line the bit cursor is byte-aligned (4 zero fill bits when needed).
// ============================================================================

bool decode_rle_field(const uint8_t* data, size_t data_len,
                      int width, int height, int field,
                      uint8_t* out_pixels) {
    if (!data || data_len == 0 || width <= 0 || height <= 0) return false;
    if (data_len > 65536) return false;
    if (width > 1920 || height > 1080) return false;

    // Bit cursor is CONTINUOUS across all lines of this field.
    size_t bit_pos = 0;
    size_t total_bits = data_len * 8;

    auto peek_bits = [&](int n) -> uint32_t {
        uint32_t v = 0;
        for (int i = 0; i < n; i++) {
            size_t bp = bit_pos + i;
            if (bp >= total_bits) return v;
            size_t byte_i = bp / 8;
            int bit_i = 7 - (int)(bp % 8);
            int bit = (data[byte_i] >> bit_i) & 1;
            v = (v << 1) | bit;
        }
        return v;
    };

    for (int line = field; line < height; line += 2) {
        uint8_t* row = out_pixels + (size_t)line * width;
        int x = 0;
        while (x < width) {
            if (bit_pos + 4 > total_bits) return true; // done
            uint32_t code4 = peek_bits(4);
            int count, code, bits;

            if (code4 & 0xC) {
                // First two bits are nonzero -> 4-bit code.
                count = (int)((code4 >> 2) & 0x3);
                code  = (int)(code4 & 0x3);
                bits  = 4;
            } else if (peek_bits(8) & 0xF0) {
                // 00 nnnn cc with a nonzero count nibble -> 8-bit code.
                uint32_t v = peek_bits(8);
                count = (int)((v >> 2) & 0x3F);
                code  = (int)(v & 0x3);
                bits  = 8;
            } else if (peek_bits(12) & 0xFC0) {
                // 0000 nnnnnn cc with a nonzero count -> 12-bit code.
                uint32_t v = peek_bits(12);
                count = (int)((v >> 2) & 0x3FF);
                code  = (int)(v & 0x3);
                bits  = 12;
            } else {
                // 16-bit code.
                uint32_t v = peek_bits(16);
                count = (int)((v >> 2) & 0x3FFF);
                code  = (int)(v & 0x3);
                bits  = 16;
                if (count == 0) {
                    // "until end of line"
                    for (; x < width; x++) row[x] = (uint8_t)code;
                    bit_pos += bits;
                    break;
                }
            }

            bit_pos += bits;
            if (count > width - x) count = width - x;
            for (int i = 0; i < count; i++) row[x++] = (uint8_t)code;
        }
        // Byte-align at end of line
        size_t rem = bit_pos % 8;
        if (rem != 0) bit_pos += (8 - rem);
    }
    return true;
}

// ============================================================================
// Render SPU to RGBA canvas.
// - color index = state.colors[pixel_code]  (index into CLUT, 0..15)
// - contrast    = state.contrasts[pixel_code] (0..15)
// - alpha       = contrast * 17
// ============================================================================
void render_spu_to_rgba(const SPU_State& state,
                        const uint8_t clut_yuv[16][3],
                        int canvas_width, int canvas_height,
                        uint8_t* out_rgba,
                        const SP_Highlight* highlight) {
    // Clear to transparent
    std::memset(out_rgba, 0, (size_t)canvas_width * canvas_height * 4);

    if (!state.display || !state.has_display_area || state.width <= 0 || state.height <= 0) return;
    if (state.pixels.size() < (size_t)state.width * state.height) return;

    for (int y = 0; y < state.height; y++) {
        int dy = state.start_y + y;
        if (dy < 0 || dy >= canvas_height) continue;
        for (int x = 0; x < state.width; x++) {
            int dx = state.start_x + x;
            if (dx < 0 || dx >= canvas_width) continue;

            uint8_t pix = state.pixels[(size_t)y * state.width + x];
            uint8_t color_idx = state.colors[pix & 0x3];
            uint8_t contrast  = state.contrasts[pix & 0x3];

            if (highlight && highlight->active &&
                dx >= (int)highlight->x0 && dx <= (int)highlight->x1 &&
                dy >= (int)highlight->y0 && dy <= (int)highlight->y1) {
                color_idx = highlight->colors[pix & 0x3];
                contrast  = highlight->contrasts[pix & 0x3];
            }

            if (contrast == 0) continue; // fully transparent

            uint8_t Y  = clut_yuv[color_idx & 0x0F][0];
            uint8_t Cr = clut_yuv[color_idx & 0x0F][1];
            uint8_t Cb = clut_yuv[color_idx & 0x0F][2];
            uint8_t r, g, b;
            ycbcr_to_rgb(Y, Cb, Cr, r, g, b);

            uint8_t* px = out_rgba + ((size_t)dy * canvas_width + dx) * 4;
            px[0] = r;
            px[1] = g;
            px[2] = b;
            px[3] = (uint8_t)(contrast * 17); // 0..15 → 0..255
        }
    }
}
