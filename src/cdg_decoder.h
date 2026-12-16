#pragma once
#include <cstdint>
#include <string>
#include <vector>

// CD+G (Compact Disc + Graphics) decoder.
// A .cdg file is a raw stream of 24-byte packets at 300 packets/second.
// The decoder is stateful: packets are applied incrementally, so seeking
// backwards requires a reset + fast-forward from packet 0.
class CDG_Decoder {
public:
    static constexpr int WIDTH  = 300;   // full framebuffer
    static constexpr int HEIGHT = 216;
    static constexpr int VIEW_W = 288;   // visible safe area
    static constexpr int VIEW_H = 192;

    bool load(const std::string& path);
    void reset();
    bool is_loaded() const { return loaded_; }
    size_t packet_count() const { return data_.size() / 24; }
    size_t current_packet() const { return packet_; }

    // Decode one packet. Returns true if the framebuffer/palette changed.
    bool decode_next();
    // Decode forward until reaching `target` (exclusive). Returns true if any
    // packet modified the visible state.
    bool advance_to(size_t target);
    // Reset and fast-forward to `target` (used for backward seeks).
    bool seek_to(size_t target);

    // Treat pure-black palette entries as transparent (for discs that do not
    // send Define Transparent Color).
    void set_black_transparent(bool on) { black_transparent_ = on; }

    // Convert the visible 288x192 area (respecting scroll offsets) to RGBA8.
    void to_rgba(uint8_t* out) const;

private:
    std::vector<uint8_t> data_;
    std::vector<uint8_t> scratch_;
    uint8_t fb_[HEIGHT][WIDTH] = {};
    uint8_t palette_[16][4] = {};   // RGBA
    uint8_t h_offset_ = 0;
    uint8_t v_offset_ = 0;
    int     transparent_ = -1;   // palette index from Define Transparent Color
    bool    black_transparent_ = false;
    size_t  packet_ = 0;
    bool    loaded_ = false;

    void exec_packet(const uint8_t* p, bool& changed);
    void scroll(int h_cmd, int v_cmd, int color, bool preset, bool& changed);
};
