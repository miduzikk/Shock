#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>

// ============================================================================
// DVD-Video Sub-Picture Unit (SPU) parser + 2-bit RLE decoder
// Reference: docs/dvd_spec_notes.md (source: miduzik)
// ============================================================================

struct SP_Command {
    uint8_t  opcode;
    uint8_t  args[8];
    int      args_len;
};

struct SP_DCSQ {
    uint16_t stm;            // delay in 90kHz/1024 units
    uint16_t next_offset;    // relative to start of SPU
    std::vector<SP_Command> commands;
};

struct SPU {
    uint16_t spdsz = 0;          // total size of subpicture data (may span packets)
    uint16_t sp_dcsqta = 0;      // offset within SPU to SP_DCSQT

    std::vector<SP_DCSQ> dcsqs;
};

struct SPU_State {
    // From SET_COLOR / SET_CONTR
    uint8_t colors[4]     = {0, 0, 0, 0};
    uint8_t contrasts[4]  = {0xF, 0xF, 0xF, 0xF};

    // From SET_DAREA (display area)
    uint16_t start_x = 0, end_x = 0;
    uint16_t start_y = 0, end_y = 0;

    // From SET_DSPXA (pixel data offsets)
    uint16_t top_field_offset = 0;
    uint16_t bottom_field_offset = 0;

    // Whether the subpicture is currently displayed (from STA/FSTA/STP)
    bool display = false;

    // Decoded pixels: 0..3 per pixel; indexed as [y * width + x]
    std::vector<uint8_t> pixels;
    int width = 0;
    int height = 0;

    bool has_display_area = false;
    bool has_color = false;
    bool has_contrast = false;
    bool has_dspxa = false;
};

// Parse SPU: returns true on success. Writes into out_spu, fills out_state
// by applying commands of the FIRST SP_DCSQ (for one-shot rendering).
bool parse_spu(const uint8_t* payload, size_t len, SPU& out_spu, SPU_State& out_state);

// Decode 2-bit RLE data (top or bottom field). Writes into `out` buffer
// of size width*height (only lines with appropriate field parity).
// `field` = 0 for top (lines 0,2,4,...), 1 for bottom (lines 1,3,5,...).
bool decode_rle_field(const uint8_t* data, size_t data_len,
                      int width, int height, int field,
                      uint8_t* out_pixels);

// Optional button highlight override (from PCI SL_COLI + BTN_IT).
// When active, pixels whose video-space coordinate falls inside the button
// rectangle use these color/contrast values instead of the SPU's own
// SET_COLOR/SET_CONTR state.
struct SP_Highlight {
    bool     active = false;
    uint16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; // inclusive, video coordinates
    uint8_t  colors[4] = {0, 0, 0, 0};
    uint8_t  contrasts[4] = {0, 0, 0, 0};
};

// Convert SPU_State (pixels + colors + contrasts + display area) into RGBA8 canvas.
// CLUT is 16 entries × 4 bytes: [index][0] = Y, [1] = Cr, [2] = Cb, [3] = alpha (0).
// Actually PGC CLUT is (0, Y, Cr, Cb) — 4 bytes per entry. We'll accept
// `clut_yuv[16][3]` with Y, Cr, Cb.
void render_spu_to_rgba(const SPU_State& state,
                        const uint8_t clut_yuv[16][3],
                        int canvas_width, int canvas_height,
                        uint8_t* out_rgba,
                        const SP_Highlight* highlight = nullptr);

// BT.601 YCbCr -> RGB
void ycbcr_to_rgb(uint8_t y, uint8_t cb, uint8_t cr,
                  uint8_t& r, uint8_t& g, uint8_t& b);

// Helper
const char* sp_opcode_name(uint8_t op);
