#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Interleaved signed-16-bit PCM produced by MPEG_Audio_Decoder.
struct Audio_Samples {
    int sample_rate = 0;
    int channels = 0;
    std::vector<uint8_t> pcm;
    size_t frames() const {
        return (channels > 0) ? (pcm.size() / ((size_t)channels * 2)) : 0;
    }
};

// Experimental MPEG/AC3/... audio decoder backed by FFmpeg + libswresample.
// Output is always converted to the requested sample rate/channel count so it
// can be queued straight into an SDL2 audio device.
class MPEG_Audio_Decoder {
public:
    MPEG_Audio_Decoder();
    ~MPEG_Audio_Decoder();

    MPEG_Audio_Decoder(const MPEG_Audio_Decoder&) = delete;
    MPEG_Audio_Decoder& operator=(const MPEG_Audio_Decoder&) = delete;

    // stream_index: 0-based ordinal among audio streams (-1 = default/best).
    bool open(const std::string& path, int out_rate, int out_channels,
              int stream_index = -1);
    void close();
    bool is_open() const;
    bool has_audio() const;
    int  audio_stream_count() const;

    bool seek_byte(int64_t byte_offset);
    bool seek_ptm(int64_t ptm_90k);

    // Byte offset of the last audio packet read from the file (useful to
    // re-seek another audio stream to the same position).
    int64_t last_byte_position() const;

    // PTS (90 kHz) of the last decoded audio frame, or -1 if unknown.
    int64_t last_frame_pts() const;

    // Decode one audio frame (converted to S16 interleaved). When end_byte >= 0
    // decoding stops before the packet at that offset so playback can loop
    // inside a menu's VOBU run. Returns false on EOF/error.
    bool next_samples(Audio_Samples& out, int64_t end_byte = -1);

    struct Impl; // opaque implementation (defined in audio_decoder.cpp)

private:
    Impl* impl_ = nullptr;
};
