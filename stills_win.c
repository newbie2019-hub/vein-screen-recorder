// Still pictures out of files, for Windows: a recording's thumbnail (capture_mac.m does it with
// AVFoundation) and the background image (backdrop_mac.m: ImageIO), both read with the FFmpeg
// that's already linked for export; and the open dialog for choosing a background.
// Only the dialog is Win32: scripts/test-win-shims.sh runs the rest on any machine with FFmpeg.
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// A picture from the file at `path`, for the caller to av_frame_free; NULL when there's none
// to read. An image's only one; with `secs` (a video: it gets the length), the key frame at
// or before 1 s in when the video is longer than 2 s, as capture_mac.m picks, else its first.
static AVFrame *read_picture(const uint8_t *path, uint64_t n, double *secs) {
    char p[4096];
    AVFormatContext *fmt = NULL;
    AVCodecContext *dec = NULL;
    AVFrame *f = NULL;
    AVPacket *pkt = NULL;
    const AVCodec *c = NULL;
    int got = 0;
    if (n == 0 || n >= sizeof p) return NULL;
    memcpy(p, path, n);
    p[n] = 0;
    av_log_set_level(AV_LOG_ERROR);
    // One file, whatever its name: FFmpeg's image reader would take "50% off.png" for a numbered series.
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "pattern_type", "none", 0);
    int opened = avformat_open_input(&fmt, p, NULL, &opts);
    av_dict_free(&opts);
    if (opened < 0) return NULL;
    if (avformat_find_stream_info(fmt, NULL) < 0) goto done;
    int idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &c, 0);
    if (idx < 0 || !c) goto done;
    if (secs && fmt->duration > 0) *secs = (double)fmt->duration / AV_TIME_BASE;
    // ponytail: the key frame before 1 s, not the frame at it (in a recording that's often
    // the very first one); decode on from there if that matters.
    if (secs && *secs > 2) av_seek_frame(fmt, -1, AV_TIME_BASE, AVSEEK_FLAG_BACKWARD);
    dec = avcodec_alloc_context3(c);
    if (!dec || avcodec_parameters_to_context(dec, fmt->streams[idx]->codecpar) < 0 || avcodec_open2(dec, c, NULL) < 0) goto done;
    f = av_frame_alloc();
    pkt = av_packet_alloc();
    while (f && pkt && !got) {
        int r = avcodec_receive_frame(dec, f);
        if (r == 0) got = 1;
        else if (r != AVERROR(EAGAIN)) break;  // the end, or an error
        else if (av_read_frame(fmt, pkt) < 0) {
            if (avcodec_send_packet(dec, NULL) < 0) break;
        } else {
            if (pkt->stream_index == idx) avcodec_send_packet(dec, pkt);
            av_packet_unref(pkt);
        }
    }
done:
    if (!got) av_frame_free(&f);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return f;
}

// Scales `f` to w x h RGBA (alpha as the file has it, 255 without) into `out`, rows of w * 4 bytes.
static int to_rgba(const AVFrame *f, uint8_t *out, int w, int h) {
    struct SwsContext *sws = sws_getContext(f->width, f->height, f->format, w, h, AV_PIX_FMT_RGBA, SWS_BICUBIC, NULL, NULL, NULL);
    if (!sws) return -1;
    // Video without a matrix written in it is BT.709 from HD up (and all of ours is); swscale
    // would take BT.601 and shift the colours.
    int full = f->color_range == AVCOL_RANGE_JPEG;
    int hd = f->colorspace == AVCOL_SPC_BT709 || (f->colorspace == AVCOL_SPC_UNSPECIFIED && !full && f->height >= 720);
    sws_setColorspaceDetails(sws, sws_getCoefficients(hd ? SWS_CS_ITU709 : SWS_CS_ITU601), full, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0,
                             1 << 16, 1 << 16);
    uint8_t *dst[4] = {out, NULL, NULL, NULL};
    int stride[4] = {w * 4, 0, 0, 0};
    int rows = sws_scale(sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, stride);
    sws_freeContext(sws);
    return rows > 0 ? 0 : -1;
}

// A frame from near the start of the video at `path` (see read_picture), at most `maxw` pixels
// wide and high, as RGBA into `out`. info[0..2]: width, height, duration in seconds. Returns 1
// on success.
uint32_t vein_media_thumb(const uint8_t *path, uint64_t len, uint32_t maxw, uint8_t *out, uint64_t cap, double *info, uint64_t icap) {
    if (icap < 3) return 0;
    info[0] = info[1] = info[2] = 0;
    AVFrame *f = read_picture(path, len, &info[2]);
    if (!f) return 0;
    uint32_t ok = 0;
    int w = f->width, h = f->height;
    if (w > 0 && h > 0 && maxw > 0 && maxw <= INT_MAX) {
        if (w >= h && (uint32_t)w > maxw) {
            h = (int)((int64_t)h * maxw / w);
            w = (int)maxw;
        } else if (h > w && (uint32_t)h > maxw) {
            w = (int)((int64_t)w * maxw / h);
            h = (int)maxw;
        }
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        if ((uint64_t)w * (uint64_t)h * 4 <= cap && to_rgba(f, out, w, h) == 0) {
            info[0] = w;
            info[1] = h;
            ok = 1;
        }
    }
    av_frame_free(&f);
    return ok;
}

// Draws the image at `path` so it covers w x h (centred, the overflow cropped) into `out` as
// RGBX bytes, top row first; transparent parts keep what `out` held. Returns 0, -1 for bad
// arguments, or -2 when the file isn't an image that can be read.
// ponytail: a photo is drawn as its pixels are stored, so one whose camera only noted "held
// sideways" (EXIF orientation) comes out sideways; turn it by the frame's display matrix if
// phone photos get used. JPEG, PNG, WebP, BMP, GIF and TIFF read; HEIC depends on the FFmpeg build.
int32_t vein_pics_load(const uint8_t *path, uint64_t n, uint32_t w, uint32_t h, uint8_t *out, uint64_t cap) {
    if (!w || !h || w > 16384 || h > 16384 || cap < (uint64_t)w * h * 4 || n == 0) return -1;
    AVFrame *f = read_picture(path, n, NULL);
    if (!f) return -2;
    int32_t r = -2;
    // The part of the image with the canvas's shape, around its centre.
    int cw = f->width, ch = f->height;
    if ((int64_t)cw * h > (int64_t)ch * w) cw = (int)((int64_t)ch * w / h);
    else ch = (int)((int64_t)cw * h / w);
    if (cw >= 1 && ch >= 1) {
        f->crop_left = (size_t)((f->width - cw) / 2);
        f->crop_right = (size_t)(f->width - cw) - f->crop_left;
        f->crop_top = (size_t)((f->height - ch) / 2);
        f->crop_bottom = (size_t)(f->height - ch) - f->crop_top;
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
        int alpha = d && (d->flags & AV_PIX_FMT_FLAG_ALPHA);
        uint8_t *px = alpha ? malloc((size_t)w * h * 4) : out;
        if (px && av_frame_apply_cropping(f, AV_FRAME_CROP_UNALIGNED) >= 0 && to_rgba(f, px, (int)w, (int)h) == 0) {
            r = 0;
            if (alpha)
                for (size_t i = 0; i < (size_t)w * h * 4; i += 4) {
                    unsigned a = px[i + 3];
                    for (int k = 0; k < 3; k++) out[i + k] = (uint8_t)((px[i + k] * a + out[i + k] * (255 - a) + 127) / 255);
                }
        }
        if (alpha) free(px);
    }
    av_frame_free(&f);
    return r;
}

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>

// Asks for an image file with the system's open dialog; call it on the app's thread, and it
// returns when the dialog closes. Writes the path (UTF-8) into `out` and returns its length,
// or 0 when cancelled (or the path doesn't fit).
uint64_t vein_pics_choose(uint8_t *out, uint64_t cap) {
    wchar_t file[2048] = L"";
    OPENFILENAMEW o = {.lStructSize = sizeof o, .hwndOwner = GetActiveWindow(), .lpstrFile = file, .nMaxFile = 2048,
                       .lpstrFilter = L"Images\0*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.gif;*.tif;*.tiff\0All files\0*.*\0",
                       .lpstrTitle = L"Choose a background image",
                       // NOCHANGEDIR: the dialog mustn't move the app's working folder.
                       .Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR};
    if (!GetOpenFileNameW(&o) || cap > INT_MAX) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, file, -1, (char *)out, (int)cap, NULL, NULL);  // with its 0, or 0 if it doesn't fit
    return n > 1 ? (uint64_t)(n - 1) : 0;
}
#endif
