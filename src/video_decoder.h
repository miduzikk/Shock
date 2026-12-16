#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Experimental MPEG-1/2 video decoder backed by FFmpeg (libavformat/libavcodec).
// Supports both one-shot frame grabs and continuous playback, and can seek by
// absolute byte offset so menus on discs with broken/duplicate timestamps still
// resolve to the correct VOBU.
struct Video_Frame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
};

class MPEG_Video_Decoder {
public:
    MPEG_Video_Decoder();
    ~MPEG_Video_Decoder();

    MPEG_Video_Decoder(const MPEG_Video_Decoder&) = delete;
    MPEG_Video_Decoder& operator=(const MPEG_Video_Decoder&) = delete;

    // Open a VOB / MPEG-PS file. Closes any previously opened file.
    // probe_offset >= 0 makes stream discovery start at that byte offset; some
    // karaoke VOBs only contain a video stream partway through the file.
    bool open(const std::string& path, int64_t probe_offset = -1);
    void close();
    bool is_open() const;

    // Seek by absolute byte offset in the file (e.g. VOBU start = rel_lba * 2048).
    bool seek_byte(int64_t byte_offset);

    // Seek by 90 kHz presentation timestamp (fallback path).
    bool seek_ptm(int64_t ptm_90k);

    // Decode the next video frame into out (RGBA32). Returns false at EOF/error.
    // When end_byte >= 0, decoding stops before the packet at that file offset
    // (used to keep a menu's playback inside its VOBU run).
    bool next_frame(Video_Frame& out, int64_t end_byte = -1);

    // Current position in the file, in bytes (approximate after buffering).
    int64_t position() const;

    // Actual video frame rate of the opened stream (25.0 if unknown).
    double frame_rate() const;

    // File offset of the packet that produced the most recent frame.
    int64_t frame_position() const;

    // Presentation timestamp (stream time base) of the most recent frame.
    int64_t frame_pts() const;

    // One-shot helpers: open + seek + decode one frame.
    bool decode_frame(const std::string& path, int64_t seek_ptm_90k, Video_Frame& out);
    bool decode_frame_at_byte(const std::string& path, int64_t byte_offset, Video_Frame& out);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};
