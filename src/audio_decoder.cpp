#include "audio_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

struct MPEG_Audio_Decoder::Impl {
    AVFormatContext* fmt = nullptr;
    AVCodecContext*  cc = nullptr;
    AVPacket*        pkt = nullptr;
    AVFrame*         frame = nullptr;
    SwrContext*      swr = nullptr;
    int              vs = -1;
    int              stream_count = 0;
    int              in_rate = 48000;
    int              out_rate = 48000;
    int              out_channels = 2;
    bool             eof_flushed = false;
    int64_t          last_pos = 0;
    int64_t          last_pts = -1;
};

static bool ensure_swr(MPEG_Audio_Decoder::Impl* im, AVFrame* f) {
    if (im->swr) return true;
    if (!f) return false;

    AVChannelLayout out_layout{};
    av_channel_layout_default(&out_layout, im->out_channels);

    AVChannelLayout in_layout{};
    if (f->ch_layout.nb_channels > 0) {
        in_layout = f->ch_layout;
    } else {
        av_channel_layout_default(&in_layout, 2);
    }

    int in_rate = f->sample_rate > 0 ? f->sample_rate : im->in_rate;
    int r = swr_alloc_set_opts2(&im->swr,
                                &out_layout, AV_SAMPLE_FMT_S16, im->out_rate,
                                &in_layout, (AVSampleFormat)f->format, in_rate,
                                0, nullptr);
    if (r < 0 || !im->swr) {
        im->swr = nullptr;
        return false;
    }
    if (swr_init(im->swr) < 0) {
        swr_free(&im->swr);
        return false;
    }
    return true;
}

static bool convert_audio(MPEG_Audio_Decoder::Impl* im, AVFrame* f,
                          Audio_Samples& out) {
    if (!ensure_swr(im, f)) return false;

    int max_out = swr_get_out_samples(im->swr, f->nb_samples);
    if (max_out <= 0) return false;

    size_t old = out.pcm.size();
    size_t add = (size_t)max_out * (size_t)im->out_channels * 2;
    out.pcm.resize(old + add);
    uint8_t* dst[1] = { out.pcm.data() + old };

    int got = swr_convert(im->swr, dst, max_out,
                          (const uint8_t**)f->extended_data, f->nb_samples);
    if (got < 0) {
        out.pcm.resize(old);
        return false;
    }
    out.pcm.resize(old + (size_t)got * (size_t)im->out_channels * 2);
    out.sample_rate = im->out_rate;
    out.channels = im->out_channels;
    return got > 0;
}

MPEG_Audio_Decoder::MPEG_Audio_Decoder() : impl_(new Impl()) {}
MPEG_Audio_Decoder::~MPEG_Audio_Decoder() { close(); delete impl_; impl_ = nullptr; }

bool MPEG_Audio_Decoder::is_open() const {
    return impl_ && impl_->fmt && impl_->cc;
}

bool MPEG_Audio_Decoder::has_audio() const {
    return impl_ && impl_->vs >= 0;
}

int MPEG_Audio_Decoder::audio_stream_count() const {
    return impl_ ? impl_->stream_count : 0;
}

void MPEG_Audio_Decoder::close() {
    if (!impl_) return;
    if (impl_->swr)   swr_free(&impl_->swr);
    if (impl_->pkt)   av_packet_free(&impl_->pkt);
    if (impl_->frame) av_frame_free(&impl_->frame);
    if (impl_->cc)    avcodec_free_context(&impl_->cc);
    if (impl_->fmt)   avformat_close_input(&impl_->fmt);
    impl_->vs = -1;
    impl_->eof_flushed = false;
}

bool MPEG_Audio_Decoder::open(const std::string& path, int out_rate, int out_channels,
                              int stream_index) {
    close();
    if (!impl_) return false;
    impl_->out_rate = out_rate > 0 ? out_rate : 48000;
    impl_->out_channels = out_channels > 0 ? out_channels : 2;

    if (avformat_open_input(&impl_->fmt, path.c_str(), nullptr, nullptr) < 0) {
        close();
        return false;
    }
    if (avformat_find_stream_info(impl_->fmt, nullptr) < 0) {
        close();
        return false;
    }

    // Count audio streams and pick the requested ordinal (0-based).
    impl_->stream_count = 0;
    int chosen = -1;
    for (unsigned i = 0; i < impl_->fmt->nb_streams; i++) {
        AVCodecParameters* cp = impl_->fmt->streams[i]->codecpar;
        if (cp && cp->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (stream_index < 0 || impl_->stream_count == stream_index) {
                if (chosen < 0) chosen = (int)i;
            }
            impl_->stream_count++;
        }
    }
    if (chosen < 0)
        chosen = av_find_best_stream(impl_->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    impl_->vs = chosen;
    if (impl_->vs < 0) {
        close();
        return false;
    }

    AVStream* st = impl_->fmt->streams[impl_->vs];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) { close(); return false; }

    impl_->cc = avcodec_alloc_context3(dec);
    if (!impl_->cc) { close(); return false; }
    if (avcodec_parameters_to_context(impl_->cc, st->codecpar) < 0) { close(); return false; }
    if (avcodec_open2(impl_->cc, dec, nullptr) < 0) { close(); return false; }

    impl_->pkt = av_packet_alloc();
    impl_->frame = av_frame_alloc();
    if (!impl_->pkt || !impl_->frame) { close(); return false; }

    impl_->in_rate = st->codecpar->sample_rate > 0 ? st->codecpar->sample_rate : 48000;
    impl_->eof_flushed = false;
    impl_->last_pos = 0;
    impl_->last_pts = -1;
    return true;
}

int64_t MPEG_Audio_Decoder::last_byte_position() const {
    return impl_ ? impl_->last_pos : 0;
}

int64_t MPEG_Audio_Decoder::last_frame_pts() const {
    return impl_ ? impl_->last_pts : -1;
}

bool MPEG_Audio_Decoder::seek_byte(int64_t byte_offset) {
    if (!is_open() || byte_offset < 0) return false;
    if (av_seek_frame(impl_->fmt, -1, byte_offset, AVSEEK_FLAG_BYTE) < 0) {
        if (avio_seek(impl_->fmt->pb, byte_offset, SEEK_SET) < 0) return false;
        avformat_flush(impl_->fmt);
    }
    avcodec_flush_buffers(impl_->cc);
    if (impl_->swr) swr_free(&impl_->swr); // resampler may be in a stale state
    impl_->eof_flushed = false;
    impl_->last_pos = byte_offset;
    impl_->last_pts = -1;
    return true;
}

bool MPEG_Audio_Decoder::seek_ptm(int64_t ptm_90k) {
    if (!is_open()) return false;
    AVStream* st = impl_->fmt->streams[impl_->vs];
    int64_t target_ts = 0;
    if (ptm_90k > 0) {
        AVRational src{1, 90000};
        target_ts = av_rescale_q(ptm_90k, src, st->time_base);
    }
    if (av_seek_frame(impl_->fmt, impl_->vs, target_ts, AVSEEK_FLAG_BACKWARD) < 0)
        return false;
    avcodec_flush_buffers(impl_->cc);
    if (impl_->swr) swr_free(&impl_->swr);
    impl_->eof_flushed = false;
    return true;
}

bool MPEG_Audio_Decoder::next_samples(Audio_Samples& out, int64_t end_byte) {
    out = Audio_Samples{};
    out.sample_rate = impl_ ? impl_->out_rate : 0;
    out.channels = impl_ ? impl_->out_channels : 0;
    if (!is_open()) return false;

    // Drain frames already buffered by the decoder.
    while (avcodec_receive_frame(impl_->cc, impl_->frame) == 0) {
        int64_t p = impl_->frame->best_effort_timestamp;
        if (p == AV_NOPTS_VALUE) p = impl_->frame->pts;
        if (p != AV_NOPTS_VALUE) impl_->last_pts = p;
        bool ok = convert_audio(impl_, impl_->frame, out);
        av_frame_unref(impl_->frame);
        if (ok) return true;
    }

    while (true) {
        int r = av_read_frame(impl_->fmt, impl_->pkt);
        if (r < 0) break;
        if (end_byte >= 0 && impl_->pkt->pos >= 0 && impl_->pkt->pos >= end_byte) {
            av_packet_unref(impl_->pkt);
            break;
        }
        if (impl_->pkt->stream_index != impl_->vs) {
            av_packet_unref(impl_->pkt);
            continue;
        }
        if (impl_->pkt->pos >= 0) impl_->last_pos = impl_->pkt->pos;
        int sent = avcodec_send_packet(impl_->cc, impl_->pkt);
        av_packet_unref(impl_->pkt);
        if (sent < 0) continue;

        while (avcodec_receive_frame(impl_->cc, impl_->frame) == 0) {
            int64_t p = impl_->frame->best_effort_timestamp;
            if (p == AV_NOPTS_VALUE) p = impl_->frame->pts;
            if (p != AV_NOPTS_VALUE) impl_->last_pts = p;
            bool ok = convert_audio(impl_, impl_->frame, out);
            av_frame_unref(impl_->frame);
            if (ok) return true;
        }
    }

    if (!impl_->eof_flushed) {
        impl_->eof_flushed = true;
        avcodec_send_packet(impl_->cc, nullptr);
    }
    while (avcodec_receive_frame(impl_->cc, impl_->frame) == 0) {
        int64_t p = impl_->frame->best_effort_timestamp;
        if (p == AV_NOPTS_VALUE) p = impl_->frame->pts;
        if (p != AV_NOPTS_VALUE) impl_->last_pts = p;
        bool ok = convert_audio(impl_, impl_->frame, out);
        av_frame_unref(impl_->frame);
        if (ok) return true;
    }
    return false;
}
