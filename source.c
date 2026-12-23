// The source recording writer, shared by every platform's recorder: NV12 video plus up to two
// AAC tracks ("system" audio and "mic") in a fragmented MP4, so a crash keeps everything up to
// the last keyframe. Not thread-safe: the recorder calls it from one serial queue.
#include "source.h"
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RATE 48000
#define GAP (RATE / 20)  // audio gaps longer than 50 ms become silence

typedef struct {
    AVCodecContext *enc;
    AVStream *st;
    SwrContext *swr;
    AVAudioFifo *fifo;
    AVFrame *frame;
    int in_rate, in_ch, in_fmt;
    int64_t head;  // sample position (at RATE) of the first sample in the fifo
    int started;
} Track;

static AVFormatContext *fmt;
static AVCodecContext *venc;
static AVStream *vst;
static AVFrame *vframe;
static AVPacket *pkt;
static Track tracks[2];
static int64_t last_vpts;

// Encoders to try, best first: the OS's own (hardware where there is some), then software.
static const char *const H264[] = {
#if defined(__APPLE__)
    "h264_videotoolbox",
#elif defined(_WIN32)
    "h264_mf", "h264_nvenc", "h264_qsv", "h264_amf",
#endif
    "libopenh264", "libx264", NULL};
static const char *const HEVC[] = {
#if defined(__APPLE__)
    "hevc_videotoolbox",
#elif defined(_WIN32)
    "hevc_mf", "hevc_nvenc", "hevc_qsv", "hevc_amf",
#endif
    "libx265", NULL};

// FFmpeg lists encoders whose hardware isn't in this machine, or that can't do this size, so
// open one to know.
static int opens(const AVCodec *c, int pix_fmt, int w, int h) {
    AVCodecContext *x = avcodec_alloc_context3(c);
    if (!x) return 0;
    x->width = w;
    x->height = h;
    x->pix_fmt = pix_fmt;
    x->time_base = (AVRational){1, 30};
    x->bit_rate = 4000000;
    int ok = avcodec_open2(x, c, NULL) == 0;
    avcodec_free_context(&x);
    return ok;
}

const char *vsrc_encoder(const char *want, int pix_fmt, int w, int h) {
    const char *const *names = strcmp(want, "h264") == 0 ? H264 : strcmp(want, "hevc") == 0 ? HEVC : NULL;
    if (!names) return want;
    const char *forced = getenv("VEIN_ENCODER");  // try another encoder without rebuilding
    if (forced && *forced) return forced;
    const char *pick = names[0];
    int level = av_log_get_level();
    av_log_set_level(AV_LOG_QUIET);  // an encoder that isn't here is expected, not an error
    for (int i = 0; names[i]; i++) {
        const AVCodec *c = avcodec_find_encoder_by_name(names[i]);
        if (c && opens(c, pix_fmt, w, h)) {
            pick = names[i];
            break;
        }
    }
    av_log_set_level(level);
    return pick;
}

static int write_packets(AVCodecContext *enc, AVStream *st) {
    int r;
    while ((r = avcodec_receive_packet(enc, pkt)) == 0) {
        av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
        pkt->stream_index = st->index;
        if (av_interleaved_write_frame(fmt, pkt) < 0) return -1;
    }
    return (r == AVERROR(EAGAIN) || r == AVERROR_EOF) ? 0 : -1;
}

static int track_open(Track *t, const char *title) {
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!c) return -16;
    t->enc = avcodec_alloc_context3(c);
    t->enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    t->enc->sample_rate = RATE;
    av_channel_layout_default(&t->enc->ch_layout, 2);
    t->enc->bit_rate = 160000;
    t->enc->time_base = (AVRational){1, RATE};
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) t->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(t->enc, c, NULL) < 0) return -16;
    t->st = avformat_new_stream(fmt, NULL);
    avcodec_parameters_from_context(t->st->codecpar, t->enc);
    t->st->time_base = t->enc->time_base;
    av_dict_set(&t->st->metadata, "title", title, 0);
    t->fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, 2, RATE);
    t->frame = av_frame_alloc();
    t->frame->format = AV_SAMPLE_FMT_FLTP;
    t->frame->sample_rate = RATE;
    t->frame->nb_samples = t->enc->frame_size;
    av_channel_layout_default(&t->frame->ch_layout, 2);
    if (!t->fifo || av_frame_get_buffer(t->frame, 0) < 0) return -16;
    return 0;
}

int vsrc_open(const char *path, const char *vcodec, int w, int h, int fps, int kbps, int audio) {
    memset(tracks, 0, sizeof tracks);
    last_vpts = -1;
    const AVCodec *codec = avcodec_find_encoder_by_name(vsrc_encoder(vcodec, AV_PIX_FMT_NV12, w, h));
    if (!codec) return -10;
    if (avformat_alloc_output_context2(&fmt, NULL, "mp4", path) < 0) return -11;
    venc = avcodec_alloc_context3(codec);
    venc->width = w;
    venc->height = h;
    venc->pix_fmt = AV_PIX_FMT_NV12;
    venc->time_base = (AVRational){1, 1000000};
    venc->framerate = (AVRational){fps, 1};
    venc->bit_rate = (int64_t)kbps * 1000;
    venc->gop_size = fps * 2;  // a keyframe every 2 s: fast seeking, little lost on a crash
    venc->max_b_frames = 0;
    venc->color_range = AVCOL_RANGE_MPEG;
    venc->colorspace = AVCOL_SPC_BT709;
    venc->color_primaries = AVCOL_PRI_BT709;
    venc->color_trc = AVCOL_TRC_BT709;
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) venc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_opt_set(venc->priv_data, "realtime", "1", 0);
    if (avcodec_open2(venc, codec, NULL) < 0) return -12;
    vst = avformat_new_stream(fmt, NULL);
    avcodec_parameters_from_context(vst->codecpar, venc);
    if (venc->codec_id == AV_CODEC_ID_HEVC) vst->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
    vst->time_base = venc->time_base;

    if ((audio & VSRC_SYSTEM) && track_open(&tracks[0], "system") < 0) return -16;
    if ((audio & VSRC_MIC) && track_open(&tracks[1], "mic") < 0) return -16;

    if (avio_open(&fmt->pb, path, AVIO_FLAG_WRITE) < 0) return -13;
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "movflags", "+frag_keyframe+empty_moov+default_base_moof", 0);
    int r = avformat_write_header(fmt, &opts);
    av_dict_free(&opts);
    if (r < 0) return -14;
    vframe = av_frame_alloc();
    vframe->format = AV_PIX_FMT_NV12;
    vframe->width = w;
    vframe->height = h;
    pkt = av_packet_alloc();
    if (av_frame_get_buffer(vframe, 0) < 0 || !pkt) return -15;
    return 0;
}

int vsrc_video(const uint8_t *y, size_t ystride, const uint8_t *uv, size_t uvstride, int rows, int64_t pts_us) {
    if (!venc || pts_us <= last_vpts) return 0;
    // The first frame arrives ~0.1 s after capture starts. The muxer moves the earliest packet
    // to 0 and everything else with it, so stamp that frame 0: later frames keep their true
    // times and stay in step with the cursor, keys and marks, which are timed from the start.
    if (last_vpts < 0) pts_us = 0;
    last_vpts = pts_us;
    if (av_frame_make_writable(vframe) < 0) return -1;
    // ponytail: CPU copy of NV12 planes (~8 MB/frame at Retina); hand over hardware frames
    // (AV_PIX_FMT_VIDEOTOOLBOX / D3D11) if profiling shows the copy matters.
    int h = rows < venc->height ? rows : venc->height;
    for (int r = 0; r < h; r++) memcpy(vframe->data[0] + r * vframe->linesize[0], y + r * ystride, venc->width);
    for (int r = 0; r < h / 2; r++) memcpy(vframe->data[1] + r * vframe->linesize[1], uv + r * uvstride, venc->width);
    vframe->pts = pts_us;
    if (avcodec_send_frame(venc, vframe) < 0) return -1;
    return write_packets(venc, vst);
}

// Encodes whole frames from the fifo; with `final`, the last partial frame padded with silence.
static int track_encode(Track *t, int final) {
    int fs = t->enc->frame_size;
    while (av_audio_fifo_size(t->fifo) >= fs || (final && av_audio_fifo_size(t->fifo) > 0)) {
        if (av_frame_make_writable(t->frame) < 0) return -1;
        int n = av_audio_fifo_read(t->fifo, (void **)t->frame->data, fs);
        if (n < fs) av_samples_set_silence(t->frame->data, n, fs - n, 2, AV_SAMPLE_FMT_FLTP);
        t->frame->pts = t->head;
        t->head += fs;
        if (avcodec_send_frame(t->enc, t->frame) < 0 || write_packets(t->enc, t->st) < 0) return -1;
    }
    return 0;
}

// Appends `n` samples of silence, encoding as it goes so a long gap needs little memory.
static int track_silence(Track *t, int64_t n) {
    static float zeros[4096];
    void *z[2] = {zeros, zeros};
    while (n > 0) {
        int k = n > 4096 ? 4096 : (int)n;
        if (av_audio_fifo_write(t->fifo, z, k) < k || track_encode(t, 0) < 0) return -1;
        n -= k;
    }
    return 0;
}

int vsrc_audio(int kind, const uint8_t *const *planes, int nb, int ch, int rate, int sample_fmt, double secs) {
    Track *t = &tracks[kind ? 1 : 0];
    if (!t->enc || nb <= 0 || ch <= 0 || sample_fmt < 0) return 0;
    if (!t->swr || t->in_rate != rate || t->in_ch != ch || t->in_fmt != sample_fmt) {
        swr_free(&t->swr);
        AVChannelLayout in, out;
        av_channel_layout_default(&in, ch);
        av_channel_layout_default(&out, 2);
        if (swr_alloc_set_opts2(&t->swr, &out, AV_SAMPLE_FMT_FLTP, RATE, &in, sample_fmt, rate, 0, NULL) < 0 ||
            swr_init(t->swr) < 0) return -1;
        t->in_rate = rate;
        t->in_ch = ch;
        t->in_fmt = sample_fmt;
    }
    int64_t pos = llround(secs * RATE);
    if (pos < 0) pos = 0;
    if (!t->started) {
        t->head = pos;
        t->started = 1;
    } else {
        int64_t end = t->head + av_audio_fifo_size(t->fifo);
        if (pos > end + GAP && track_silence(t, pos - end) < 0) return -1;
    }
    int cap = swr_get_out_samples(t->swr, nb);
    uint8_t *out[2] = {NULL, NULL};
    if (av_samples_alloc(out, NULL, 2, cap, AV_SAMPLE_FMT_FLTP, 0) < 0) return -1;
    int got = swr_convert(t->swr, out, cap, planes, nb);
    int r = got < 0 ? -1 : 0;
    if (got > 0 && av_audio_fifo_write(t->fifo, (void **)out, got) < got) r = -1;
    av_freep(&out[0]);
    return r < 0 ? r : track_encode(t, 0);
}

int vsrc_close(void) {
    if (!fmt) return 0;
    int r = 0;
    for (int i = 0; i < 2; i++) {
        Track *t = &tracks[i];
        if (!t->enc) continue;
        if (track_encode(t, 1) < 0) r = -1;
        avcodec_send_frame(t->enc, NULL);
        if (write_packets(t->enc, t->st) < 0) r = -1;
    }
    if (venc) {
        avcodec_send_frame(venc, NULL);
        if (write_packets(venc, vst) < 0) r = -1;
    }
    if (av_write_trailer(fmt) < 0) r = -1;
    avio_closep(&fmt->pb);
    for (int i = 0; i < 2; i++) {
        Track *t = &tracks[i];
        avcodec_free_context(&t->enc);
        swr_free(&t->swr);
        if (t->fifo) av_audio_fifo_free(t->fifo);
        av_frame_free(&t->frame);
    }
    memset(tracks, 0, sizeof tracks);
    av_frame_free(&vframe);
    av_packet_free(&pkt);
    avcodec_free_context(&venc);
    avformat_free_context(fmt);
    fmt = NULL;
    return r;
}
