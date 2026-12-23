// Export: decode the source recording, crop and scale frames into Blood's I420 buffers, and
// encode Blood's finished frames into the final file. Plain FFmpeg, shared by every OS.
// Audio: the source's "system" and "mic" tracks are decoded, resampled to 48 kHz stereo, mixed
// with their own volumes and encoded as one AAC track. One export at a time (module state).
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <stdint.h>
#include <string.h>
#include "source.h"

#define RATE 48000

static AVFormatContext *in_fmt;
static AVCodecContext *dec;
static int in_idx;
static AVFrame *cur, *nxt;     // frame on screen now, and the one decoded ahead
static int have_cur;
static int64_t nxt_us;         // -1 end of stream, -2 error, INT64_MIN not decoded yet
static AVPacket *ipkt;
static struct SwsContext *sws;

static AVFormatContext *out_fmt;
static AVCodecContext *enc;
static AVStream *ost;
static AVFrame *ofr;
static AVPacket *opkt;
static int out_w, out_h;
static int fit_w, fit_h;       // the size frames are scaled to when it isn't the output's (0: it is)

// One source audio track, read through its own demuxer so video decoding never steals its packets.
typedef struct {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    int idx;
    SwrContext *swr;
    AVAudioFifo *fifo;
    AVFrame *f;
    AVPacket *p;
    int64_t head;  // sample position of the fifo's first sample
    int started, eof;
} In;

static In ins[2];               // 0 system, 1 mic
static AVCodecContext *aenc;
static AVStream *ast;
static AVFrame *aframe;
static int64_t a_pos;           // next output sample position

static void in_open(In *t, const char *path, const char *title) {
    memset(t, 0, sizeof *t);
    if (avformat_open_input(&t->fmt, path, NULL, NULL) < 0) return;
    if (avformat_find_stream_info(t->fmt, NULL) < 0) goto fail;
    t->idx = -1;
    for (unsigned i = 0; i < t->fmt->nb_streams; i++) {
        AVStream *st = t->fmt->streams[i];
        // The MP4 muxer stores a stream's "title" as "name".
        AVDictionaryEntry *e = av_dict_get(st->metadata, "name", NULL, 0);
        if (!e) e = av_dict_get(st->metadata, "title", NULL, 0);
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && e && strcmp(e->value, title) == 0) t->idx = (int)i;
        else st->discard = AVDISCARD_ALL;
    }
    if (t->idx < 0) goto fail;
    AVStream *st = t->fmt->streams[t->idx];
    const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
    if (!c) goto fail;
    t->dec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(t->dec, st->codecpar);
    if (avcodec_open2(t->dec, c, NULL) < 0) goto fail;
    AVChannelLayout out;
    av_channel_layout_default(&out, 2);
    if (swr_alloc_set_opts2(&t->swr, &out, AV_SAMPLE_FMT_FLTP, RATE, &t->dec->ch_layout, t->dec->sample_fmt,
                            t->dec->sample_rate, 0, NULL) < 0 || swr_init(t->swr) < 0) goto fail;
    t->fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, 2, RATE);
    t->f = av_frame_alloc();
    t->p = av_packet_alloc();
    return;
fail:
    avcodec_free_context(&t->dec);
    swr_free(&t->swr);
    avformat_close_input(&t->fmt);
    memset(t, 0, sizeof *t);
}

static void in_close(In *t) {
    avcodec_free_context(&t->dec);
    swr_free(&t->swr);
    if (t->fifo) av_audio_fifo_free(t->fifo);
    av_frame_free(&t->f);
    av_packet_free(&t->p);
    avformat_close_input(&t->fmt);
    memset(t, 0, sizeof *t);
}

// Decodes one more packet's worth of samples into the fifo. Sets eof at the end.
static void in_decode(In *t) {
    if (av_read_frame(t->fmt, t->p) < 0) {
        avcodec_send_packet(t->dec, NULL);
        t->eof = 1;
    } else {
        if (t->p->stream_index == t->idx) avcodec_send_packet(t->dec, t->p);
        av_packet_unref(t->p);
    }
    while (avcodec_receive_frame(t->dec, t->f) == 0) {
        int64_t pos = av_rescale_q(t->f->pts, t->fmt->streams[t->idx]->time_base, (AVRational){1, RATE});
        if (!t->started) { t->head = pos; t->started = 1; }
        // The recorder already filled long gaps with silence; close any small one left.
        int64_t end = t->head + av_audio_fifo_size(t->fifo);
        if (pos > end) {
            static float zeros[4096];
            void *z[2] = {zeros, zeros};
            for (int64_t n = pos - end; n > 0; n -= 4096) av_audio_fifo_write(t->fifo, z, n > 4096 ? 4096 : (int)n);
        }
        int cap = swr_get_out_samples(t->swr, t->f->nb_samples);
        uint8_t *out[2] = {NULL, NULL};
        if (av_samples_alloc(out, NULL, 2, cap, AV_SAMPLE_FMT_FLTP, 0) < 0) continue;
        int got = swr_convert(t->swr, out, cap, (const uint8_t **)t->f->extended_data, t->f->nb_samples);
        if (got > 0) av_audio_fifo_write(t->fifo, (void **)out, got);
        av_freep(&out[0]);
    }
}

// Adds `n` samples of this track starting at sample position `pos`, times `gain`, into l and r.
static void in_mix(In *t, int64_t pos, int n, float gain, float *l, float *r) {
    while (!t->eof && (!t->started || t->head + av_audio_fifo_size(t->fifo) < pos + n)) in_decode(t);
    if (!t->started) return;
    if (t->head < pos) {  // drop samples before pos
        int d = (int)(pos - t->head < av_audio_fifo_size(t->fifo) ? pos - t->head : av_audio_fifo_size(t->fifo));
        av_audio_fifo_drain(t->fifo, d);
        t->head += d;
        if (t->head < pos) t->head = pos;
    }
    int64_t skip = t->head - pos;  // silence before the track starts
    if (skip >= n) return;
    int m = n - (int)skip;
    if (m > av_audio_fifo_size(t->fifo)) m = av_audio_fifo_size(t->fifo);
    static float bl[4096], br[4096];
    void *dst[2] = {bl, br};
    m = av_audio_fifo_read(t->fifo, dst, m);
    for (int i = 0; i < m; i++) {
        l[skip + i] += gain * bl[i];
        r[skip + i] += gain * br[i];
    }
    t->head += m;
}

static int to_cstr(char *dst, size_t cap, const uint8_t *s, uint64_t n) {
    if (n == 0 || n >= cap) return -1;
    memcpy(dst, s, n);
    dst[n] = 0;
    return 0;
}

// Opens the source recording and writes its frame size. Returns 0 or a negative error.
int32_t vein_exp_open(const uint8_t *path, uint64_t n, uint32_t *w, uint32_t *h) {
    av_log_set_level(AV_LOG_ERROR);
    char p[4096];
    if (to_cstr(p, sizeof p, path, n)) return -1;
    if (avformat_open_input(&in_fmt, p, NULL, NULL) < 0) return -2;
    if (avformat_find_stream_info(in_fmt, NULL) < 0) return -3;
    const AVCodec *c = NULL;
    in_idx = av_find_best_stream(in_fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &c, 0);
    if (in_idx < 0) return -4;
    dec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(dec, in_fmt->streams[in_idx]->codecpar);
    dec->thread_count = 0;
    if (avcodec_open2(dec, c, NULL) < 0) return -5;
    cur = av_frame_alloc();
    nxt = av_frame_alloc();
    ipkt = av_packet_alloc();
    have_cur = 0;
    nxt_us = INT64_MIN;
    in_open(&ins[0], p, "system");
    in_open(&ins[1], p, "mic");
    *w = (uint32_t)dec->width;
    *h = (uint32_t)dec->height;
    return 0;
}

// Decodes the next frame into f. Returns its time in microseconds, -1 at the end, -2 on error.
static int64_t decode_into(AVFrame *f) {
    for (;;) {
        int r = avcodec_receive_frame(dec, f);
        if (r == 0) return av_rescale_q(f->best_effort_timestamp, in_fmt->streams[in_idx]->time_base, (AVRational){1, 1000000});
        if (r == AVERROR_EOF) return -1;
        if (r != AVERROR(EAGAIN)) return -2;
        r = av_read_frame(in_fmt, ipkt);
        if (r < 0) {
            if (avcodec_send_packet(dec, NULL) < 0) return -1;
            continue;
        }
        if (ipkt->stream_index == in_idx && avcodec_send_packet(dec, ipkt) < 0) {
            av_packet_unref(ipkt);
            return -2;
        }
        av_packet_unref(ipkt);
    }
}

// Makes the current frame the latest one at or before t_us (or the first frame, if t_us is
// earlier). The source is variable frame rate, so a frame can stay current for many calls.
// Returns 0, or -2 on a decode error.
int32_t vein_exp_advance(int64_t t_us) {
    if (nxt_us == INT64_MIN) nxt_us = decode_into(nxt);
    while (nxt_us >= 0 && (!have_cur || nxt_us <= t_us)) {
        AVFrame *s = cur;
        cur = nxt;
        nxt = s;
        have_cur = 1;
        nxt_us = decode_into(nxt);
    }
    if (nxt_us == -2 || !have_cur) return -2;
    return 0;
}

// The current frame's luma plane, for text recognition. Returns 0, or -1 when there is no
// 8-bit YUV frame.
int vein_media_luma(const uint8_t **data, int *stride, int *w, int *h) {
    if (!have_cur || (cur->format != AV_PIX_FMT_YUV420P && cur->format != AV_PIX_FMT_NV12 &&
                      cur->format != AV_PIX_FMT_YUVJ420P)) return -1;
    *data = cur->data[0];
    *stride = cur->linesize[0];
    *w = cur->width;
    *h = cur->height;
    return 0;
}

// Sets the size `vein_exp_scale` scales to until the export finishes: the content's, when a
// backdrop puts it inside a larger output.
void vein_exp_content(uint32_t w, uint32_t h) {
    fit_w = (int)w;
    fit_h = (int)h;
}

// Crops the current frame to (cx, cy, cw, ch) source pixels and scales it into the caller's
// I420 planes of the content's size (the output's, unless `vein_exp_content` said otherwise).
// Returns 0 or a negative error.
int32_t vein_exp_scale(int32_t cx, int32_t cy, int32_t cw, int32_t ch,
                       uint8_t *y, uint64_t yn, uint8_t *u, uint64_t un, uint8_t *v, uint64_t vn) {
    int w = fit_w ? fit_w : out_w, h = fit_h ? fit_h : out_h;
    uint64_t luma = (uint64_t)w * h, chroma = (uint64_t)(w / 2) * (h / 2);
    if (!have_cur || yn < luma || un < chroma || vn < chroma) return -1;
    if (cx < 0 || cy < 0 || cw < 2 || ch < 2 || cx + cw > cur->width || cy + ch > cur->height) return -1;
    AVFrame *c = av_frame_clone(cur);
    if (!c) return -1;
    c->crop_left = (size_t)cx;
    c->crop_top = (size_t)cy;
    c->crop_right = (size_t)(cur->width - cx - cw);
    c->crop_bottom = (size_t)(cur->height - cy - ch);
    if (av_frame_apply_cropping(c, AV_FRAME_CROP_UNALIGNED) < 0) { av_frame_free(&c); return -1; }
    sws = sws_getCachedContext(sws, c->width, c->height, c->format, w, h, AV_PIX_FMT_YUV420P,
                               SWS_BICUBIC, NULL, NULL, NULL);
    if (!sws) { av_frame_free(&c); return -1; }
    uint8_t *dst[4] = {y, u, v, NULL};
    int ls[4] = {w, w / 2, w / 2, 0};
    int r = sws_scale(sws, (const uint8_t *const *)c->data, c->linesize, 0, c->height, dst, ls);
    av_frame_free(&c);
    return r > 0 ? 0 : -1;
}

static int write_from(AVCodecContext *c, AVStream *st) {
    int r;
    while ((r = avcodec_receive_packet(c, opkt)) == 0) {
        av_packet_rescale_ts(opkt, c->time_base, st->time_base);
        opkt->stream_index = st->index;
        if (av_interleaved_write_frame(out_fmt, opkt) < 0) return -1;
    }
    return (r == AVERROR(EAGAIN) || r == AVERROR_EOF) ? 0 : -1;
}

static int drain(void) { return write_from(enc, ost); }

// Creates the final file. `codec` is "h264" or "hevc" for the best encoder this machine has
// (vsrc_encoder), or one FFmpeg encoder's name (h264_videotoolbox, libx264, ...).
// Returns 0, -10 when that encoder isn't available, or another negative error.
int32_t vein_exp_create(const uint8_t *path, uint64_t n, const uint8_t *codec, uint64_t cn,
                        uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps) {
    char p[4096], cname[64];
    if (to_cstr(p, sizeof p, path, n) || to_cstr(cname, sizeof cname, codec, cn)) return -1;
    const AVCodec *c = avcodec_find_encoder_by_name(vsrc_encoder(cname, AV_PIX_FMT_YUV420P, (int)w, (int)h));
    if (!c) return -10;
    if (avformat_alloc_output_context2(&out_fmt, NULL, NULL, p) < 0) return -11;
    out_w = (int)w;
    out_h = (int)h;
    enc = avcodec_alloc_context3(c);
    enc->width = out_w;
    enc->height = out_h;
    enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->time_base = (AVRational){1, (int)fps};
    enc->framerate = (AVRational){(int)fps, 1};
    enc->bit_rate = (int64_t)kbps * 1000;
    enc->gop_size = (int)fps * 10;
    enc->color_range = AVCOL_RANGE_MPEG;
    enc->colorspace = AVCOL_SPC_BT709;
    enc->color_primaries = AVCOL_PRI_BT709;
    enc->color_trc = AVCOL_TRC_BT709;
    if (out_fmt->oformat->flags & AVFMT_GLOBALHEADER) enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(enc, c, NULL) < 0) return -12;
    ost = avformat_new_stream(out_fmt, NULL);
    avcodec_parameters_from_context(ost->codecpar, enc);
    if (enc->codec_id == AV_CODEC_ID_HEVC) ost->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
    ost->time_base = enc->time_base;
    if (ins[0].dec || ins[1].dec) {
        const AVCodec *ac = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!ac) return -16;
        aenc = avcodec_alloc_context3(ac);
        aenc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        aenc->sample_rate = RATE;
        av_channel_layout_default(&aenc->ch_layout, 2);
        aenc->bit_rate = 128000;
        aenc->time_base = (AVRational){1, RATE};
        if (out_fmt->oformat->flags & AVFMT_GLOBALHEADER) aenc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (avcodec_open2(aenc, ac, NULL) < 0) return -16;
        ast = avformat_new_stream(out_fmt, NULL);
        avcodec_parameters_from_context(ast->codecpar, aenc);
        ast->time_base = aenc->time_base;
        aframe = av_frame_alloc();
        aframe->format = AV_SAMPLE_FMT_FLTP;
        aframe->sample_rate = RATE;
        aframe->nb_samples = aenc->frame_size;
        av_channel_layout_default(&aframe->ch_layout, 2);
        if (av_frame_get_buffer(aframe, 0) < 0) return -16;
        a_pos = 0;
    }
    if (avio_open(&out_fmt->pb, p, AVIO_FLAG_WRITE) < 0) return -13;
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "movflags", "+faststart", 0);
    int r = avformat_write_header(out_fmt, &opts);
    av_dict_free(&opts);
    if (r < 0) return -14;
    ofr = av_frame_alloc();
    opkt = av_packet_alloc();
    return 0;
}

// Encodes one finished frame (I420 planes of the output size) as frame number `index`.
// The planes aren't reference counted, so the encoder copies them before this returns.
int32_t vein_exp_encode(const uint8_t *y, uint64_t yn, const uint8_t *u, uint64_t un,
                        const uint8_t *v, uint64_t vn, int64_t index) {
    uint64_t luma = (uint64_t)out_w * out_h, chroma = (uint64_t)(out_w / 2) * (out_h / 2);
    if (yn < luma || un < chroma || vn < chroma) return -1;
    ofr->format = AV_PIX_FMT_YUV420P;
    ofr->width = out_w;
    ofr->height = out_h;
    ofr->data[0] = (uint8_t *)y;
    ofr->data[1] = (uint8_t *)u;
    ofr->data[2] = (uint8_t *)v;
    ofr->linesize[0] = out_w;
    ofr->linesize[1] = out_w / 2;
    ofr->linesize[2] = out_w / 2;
    ofr->pts = index;
    if (avcodec_send_frame(enc, ofr) < 0) return -1;
    return drain();
}

// Encodes mixed audio up to `until_us`: whole frames, or with `last` everything (padded).
// Gains are linear (1 = as recorded). A no-op when the source has no audio. Returns 0 or -1.
int32_t vein_exp_audio(int64_t until_us, double system_gain, double mic_gain, uint32_t last) {
    if (!aenc) return 0;
    int64_t target = av_rescale(until_us, RATE, 1000000);
    int fs = aenc->frame_size;
    float gains[2] = {(float)system_gain, (float)mic_gain};
    while (a_pos + fs <= target || (last && a_pos < target)) {
        if (av_frame_make_writable(aframe) < 0) return -1;
        float *l = (float *)aframe->data[0], *r = (float *)aframe->data[1];
        memset(l, 0, fs * sizeof *l);
        memset(r, 0, fs * sizeof *r);
        for (int i = 0; i < 2; i++) if (ins[i].dec) in_mix(&ins[i], a_pos, fs, gains[i], l, r);
        // ponytail: hard clip; swap in a limiter if loud system audio plus voice distorts.
        for (int i = 0; i < fs; i++) {
            l[i] = l[i] > 1 ? 1 : l[i] < -1 ? -1 : l[i];
            r[i] = r[i] > 1 ? 1 : r[i] < -1 ? -1 : r[i];
        }
        aframe->pts = a_pos;
        a_pos += fs;
        if (avcodec_send_frame(aenc, aframe) < 0 || write_from(aenc, ast) < 0) return -1;
    }
    return 0;
}

// Flushes and closes both files. Returns 0 or -1.
int32_t vein_exp_finish(void) {
    int r = 0;
    if (aenc) {
        avcodec_send_frame(aenc, NULL);
        if (write_from(aenc, ast) < 0) r = -1;
    }
    if (enc) {
        avcodec_send_frame(enc, NULL);
        if (drain() < 0) r = -1;
        if (av_write_trailer(out_fmt) < 0) r = -1;
        avio_closep(&out_fmt->pb);
    }
    av_frame_free(&ofr);
    av_frame_free(&aframe);
    avcodec_free_context(&aenc);
    for (int i = 0; i < 2; i++) in_close(&ins[i]);
    av_packet_free(&opkt);
    avcodec_free_context(&enc);
    avformat_free_context(out_fmt);
    out_fmt = NULL;
    av_frame_free(&cur);
    av_frame_free(&nxt);
    av_packet_free(&ipkt);
    avcodec_free_context(&dec);
    avformat_close_input(&in_fmt);
    sws_freeContext(sws);
    sws = NULL;
    fit_w = fit_h = 0;
    return r;
}
