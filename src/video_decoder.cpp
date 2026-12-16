#include "video_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <cstdio>

struct MPEG_Video_Decoder::Impl {
    AVFormatContext* fmt = nullptr;
    AVCodecContext*  cc = nullptr;
    AVPacket*        pkt = nullptr;
    AVFrame*         frame = nullptr;
    SwsContext*      sws = nullptr;   // cached scaler (recreated on format change)
    int              sws_w = 0;
    int              sws_h = 0;
    int              sws_fmt = -1;
    int              vs = -1;
    double           fps = 25.0;
    int64_t          last_pos = 0;
    int64_t          last_pts = 0;
    bool             eof_flushed = false;
};

static bool convert_frame_impl(SwsContext*& sws, int& sws_w, int& sws_h,
                               int& sws_fmt, AVFrame* frame, Video_Frame& out) {
    int w = frame->width;
    int h = frame->height;
    if (w <= 0 || h <= 0) return false;

    if (!sws || sws_w != w || sws_h != h || sws_fmt != frame->format) {
        if (sws) sws_freeContext(sws);
        sws = sws_getContext(w, h, (AVPixelFormat)frame->format,
                             w, h, AV_PIX_FMT_RGBA,
                             SWS_BILINEAR, nullptr, nullptr, nullptr);
        sws_w = w;
        sws_h = h;
        sws_fmt = frame->format;
    }
    if (!sws) return false;

    out.width = w;
    out.height = h;
    out.rgba.assign((size_t)w * h * 4, 0);
    uint8_t* dst[4] = { out.rgba.data(), nullptr, nullptr, nullptr };
    int dst_linesize[4] = { w * 4, 0, 0, 0 };
    sws_scale(sws, frame->data, frame->linesize, 0, h, dst, dst_linesize);
    return true;
}

MPEG_Video_Decoder::MPEG_Video_Decoder() : impl_(new Impl()) {
    av_log_set_level(AV_LOG_ERROR);
}

MPEG_Video_Decoder::~MPEG_Video_Decoder() {
    close();
    delete impl_;
    impl_ = nullptr;
}

bool MPEG_Video_Decoder::is_open() const {
    return impl_ && impl_->fmt && impl_->cc;
}

void MPEG_Video_Decoder::close() {
    if (!impl_) return;
    if (impl_->sws)   sws_freeContext(impl_->sws);
    if (impl_->pkt)   av_packet_free(&impl_->pkt);
    if (impl_->frame) av_frame_free(&impl_->frame);
    if (impl_->cc)    avcodec_free_context(&impl_->cc);
    if (impl_->fmt)   avformat_close_input(&impl_->fmt);
    impl_->sws = nullptr;
    impl_->sws_w = impl_->sws_h = 0;
    impl_->sws_fmt = -1;
    impl_->vs = -1;
    impl_->last_pos = 0;
    impl_->eof_flushed = false;
}

bool MPEG_Video_Decoder::open(const std::string& path, int64_t probe_offset) {
    close();
    if (!impl_) return false;

    if (avformat_open_input(&impl_->fmt, path.c_str(), nullptr, nullptr) < 0) {
        close();
        return false;
    }
    // Some VOBs (notably split karaoke VOBs) contain no video near the start of
    // the file but do contain it at the cell offset. Probe from there so the
    // video stream is discovered instead of falling back to a sibling VOB.
    if (probe_offset > 0 && impl_->fmt->pb) {
        if (avio_seek(impl_->fmt->pb, probe_offset, SEEK_SET) < 0) {
            close();
            return false;
        }
        avformat_flush(impl_->fmt);
    }
    if (avformat_find_stream_info(impl_->fmt, nullptr) < 0) {
        close();
        return false;
    }

    impl_->vs = av_find_best_stream(impl_->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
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

    // Prefer the average frame rate: r_frame_rate is the field rate on
    // interlaced material (e.g. 50 for 25 fps menus).
    AVRational fr = st->avg_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) fr = st->r_frame_rate;
    double fps = (fr.num > 0 && fr.den > 0) ? av_q2d(fr) : 25.0;
    if (fps < 1.0 || fps > 120.0) fps = 25.0;
    impl_->fps = fps;

    impl_->eof_flushed = false;
    return true;
}

double MPEG_Video_Decoder::frame_rate() const {
    return (impl_ && impl_->fps > 0.0) ? impl_->fps : 25.0;
}

int64_t MPEG_Video_Decoder::frame_position() const {
    return impl_ ? impl_->last_pos : 0;
}

int64_t MPEG_Video_Decoder::frame_pts() const {
    return impl_ ? impl_->last_pts : 0;
}

bool MPEG_Video_Decoder::seek_byte(int64_t byte_offset) {
    if (!is_open() || byte_offset < 0) return false;

    if (av_seek_frame(impl_->fmt, -1, byte_offset, AVSEEK_FLAG_BYTE) < 0) {
        // Some demuxers reject byte seeks through av_seek_frame; move the
        // underlying byte stream directly and reset the demuxer state.
        if (avio_seek(impl_->fmt->pb, byte_offset, SEEK_SET) < 0) return false;
        avformat_flush(impl_->fmt);
    }
    avcodec_flush_buffers(impl_->cc);
    impl_->last_pos = byte_offset;
    impl_->eof_flushed = false;
    return true;
}

bool MPEG_Video_Decoder::seek_ptm(int64_t ptm_90k) {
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
    impl_->last_pos = 0;
    impl_->eof_flushed = false;
    return true;
}

bool MPEG_Video_Decoder::next_frame(Video_Frame& out, int64_t end_byte) {
    out = Video_Frame{};
    if (!is_open()) return false;

    // A previously sent packet may still hold buffered frames.
    if (avcodec_receive_frame(impl_->cc, impl_->frame) == 0) {
        {
            int64_t fp = impl_->frame->best_effort_timestamp;
            if (fp == AV_NOPTS_VALUE) fp = impl_->frame->pts;
            if (fp != AV_NOPTS_VALUE) impl_->last_pts = fp;
        }
        bool ok = convert_frame_impl(impl_->sws, impl_->sws_w, impl_->sws_h, impl_->sws_fmt, impl_->frame, out);
        av_frame_unref(impl_->frame);
        if (ok) return true;
    }

    while (true) {
        int r = av_read_frame(impl_->fmt, impl_->pkt);
        if (r < 0) break;
        // Stop at the next VOBU/menu boundary (packet start offset).
        if (end_byte >= 0 && impl_->pkt->pos >= 0 && impl_->pkt->pos >= end_byte) {
            av_packet_unref(impl_->pkt);
            break;
        }
        if (impl_->pkt->stream_index != impl_->vs) {
            av_packet_unref(impl_->pkt);
            continue;
        }
        int64_t pkt_pos = impl_->pkt->pos;
        int sent = avcodec_send_packet(impl_->cc, impl_->pkt);
        av_packet_unref(impl_->pkt);
        if (sent < 0) continue;

        if (avcodec_receive_frame(impl_->cc, impl_->frame) == 0) {
        {
            int64_t fp = impl_->frame->best_effort_timestamp;
            if (fp == AV_NOPTS_VALUE) fp = impl_->frame->pts;
            if (fp != AV_NOPTS_VALUE) impl_->last_pts = fp;
        }
            bool ok = convert_frame_impl(impl_->sws, impl_->sws_w, impl_->sws_h, impl_->sws_fmt, impl_->frame, out);
            av_frame_unref(impl_->frame);
            if (ok) {
                if (pkt_pos >= 0) impl_->last_pos = pkt_pos;
                return true;
            }
        }
    }

    // End of stream: flush the decoder once.
    if (!impl_->eof_flushed) {
        impl_->eof_flushed = true;
        avcodec_send_packet(impl_->cc, nullptr);
    }
    if (avcodec_receive_frame(impl_->cc, impl_->frame) == 0) {
        {
            int64_t fp = impl_->frame->best_effort_timestamp;
            if (fp == AV_NOPTS_VALUE) fp = impl_->frame->pts;
            if (fp != AV_NOPTS_VALUE) impl_->last_pts = fp;
        }
        bool ok = convert_frame_impl(impl_->sws, impl_->sws_w, impl_->sws_h, impl_->sws_fmt, impl_->frame, out);
        av_frame_unref(impl_->frame);
        if (ok) return true;
    }
    return false;
}

int64_t MPEG_Video_Decoder::position() const {
    if (!impl_ || !impl_->fmt || !impl_->fmt->pb) return 0;
    return avio_tell(impl_->fmt->pb);
}

bool MPEG_Video_Decoder::decode_frame(const std::string& path,
                                      int64_t seek_ptm_90k,
                                      Video_Frame& out) {
    out = Video_Frame{};
    if (!open(path)) return false;

    if (seek_ptm_90k > 0) {
        // Fall back to the start of the stream when the timestamp seek fails.
        if (!seek_ptm(seek_ptm_90k) && !seek_ptm(0)) return false;
    }
    return next_frame(out);
}

bool MPEG_Video_Decoder::decode_frame_at_byte(const std::string& path,
                                              int64_t byte_offset,
                                              Video_Frame& out) {
    out = Video_Frame{};
    if (!open(path)) return false;
    if (!seek_byte(byte_offset)) return false;
    return next_frame(out);
}
