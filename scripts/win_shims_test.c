// The parts of the Windows shims that aren't Win32, run on any machine with FFmpeg
// (scripts/test-win-shims.sh): the key-code table of keycodes_win.h against the Blood tables
// it has to agree with, and stills_win.c's thumbnails and background images on files made here.
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "keycodes_win.h"
#include "nv12.h"
#include "source.h"
#include "keytables.h"  // MAC[], WIN[] (settings.blood) and KEYCAP[] (keys.blood), cut out by the script

uint32_t vein_media_thumb(const uint8_t *path, uint64_t len, uint32_t maxw, uint8_t *out, uint64_t cap, double *info, uint64_t icap);
int32_t vein_pics_load(const uint8_t *path, uint64_t n, uint32_t w, uint32_t h, uint8_t *out, uint64_t cap);

#define N(a) (sizeof(a) / sizeof *(a))

static int is_keycap(unsigned code) {
    for (size_t i = 0; i < N(KEYCAP); i++) if (KEYCAP[i] == code) return 1;
    return 0;
}

static void keys(void) {
    // Every key a hotkey can use: the Windows code gives the macOS one.
    assert(N(MAC) == N(WIN) && N(MAC) == 50);
    for (size_t i = 0; i < N(MAC); i++) assert(mac_key_code(WIN[i], 0) == MAC[i]);
    // The keys that show as a cap.
    static const unsigned caps[][3] = {{0x0D, 0, 36}, {0x0D, 1, 76}, {0x09, 0, 48}, {0x20, 0, 49}, {0x08, 0, 51}, {0x1B, 0, 53},
                                       {0x2E, 1, 117}, {0x25, 1, 123}, {0x27, 1, 124}, {0x28, 1, 125}, {0x26, 1, 126},
                                       {0x24, 1, 115}, {0x23, 1, 119}, {0x21, 1, 116}, {0x22, 1, 121}};
    for (size_t i = 0; i < N(caps); i++) assert(mac_key_code(caps[i][0], (int)caps[i][1]) == caps[i][2] && is_keycap(caps[i][2]));
    for (unsigned f = 0; f < 12; f++) assert(is_keycap(mac_key_code(0x70 + f, 0)));
    assert(mac_key_code(0x14, 0) == 57);  // caps lock: KEYCODE_CAPS
    // No two keys share a code, and a key without a macOS code can't be taken for one with.
    static unsigned char seen[0x1100];
    for (unsigned vk = 1; vk < 256; vk++) {
        unsigned c = mac_key_code(vk, 0);
        assert(c < sizeof seen && !seen[c]);
        seen[c] = 1;
        assert(c < 128 || c == 0x1000 + vk);
    }
    assert(mac_key_code(0xBA, 0) == 0x10BA && !is_keycap(mac_key_code(0x2D, 0)));  // ";" and Insert have none
    printf("ok: Windows key codes -> macOS key codes (%zu hotkey keys, %zu caps)\n", N(MAC), N(caps) + 12);
}

static int near(int a, int b) { return abs(a - b) <= 12; }
static int is_rgb(const uint8_t *p, int r, int g, int b) { return near(p[0], r) && near(p[1], g) && near(p[2], b); }

// A 1280x720 recording as capture_win.c writes them, 3.5 s long: red left half, blue right.
static void thumb(const char *dir) {
    enum { W = 1280, H = 720 };
    char path[1024];
    snprintf(path, sizeof path, "%s/screen.mp4", dir);
    uint8_t *bgra = malloc(W * H * 4), *y = malloc(W * H), *uv = malloc(W * (H / 2));
    for (int i = 0; i < W * H; i++) {
        int left = i % W < W / 2;
        bgra[4 * i] = left ? 0 : 255;
        bgra[4 * i + 1] = 0;
        bgra[4 * i + 2] = left ? 255 : 0;
        bgra[4 * i + 3] = 255;
    }
    bgra_to_nv12(bgra, W * 4, y, uv, W, H, W);
    int opened = vsrc_open(path, "h264", W, H, 60, 40000, VSRC_SYSTEM | VSRC_MIC);
    assert(opened == 0);
    for (int i = 0; i <= 35; i++) {
        int v = vsrc_video(y, W, uv, W, H, (int64_t)i * 100000);
        assert(v == 0);
    }
    int closed = vsrc_close();
    assert(closed == 0);

    static uint8_t out[520 * 520 * 4];
    double info[3] = {0, 0, 0};
    uint32_t ok = vein_media_thumb((const uint8_t *)path, strlen(path), 520, out, sizeof out, info, 3);
    assert(ok == 1 && info[0] == 520 && info[1] == 292 && info[2] > 3.3 && info[2] < 3.8);
    // BT.709 video comes back as the colours that went in (BT.601 would turn red orange).
    assert(is_rgb(out + 4 * (146 * 520 + 60), 255, 0, 0) && is_rgb(out + 4 * (146 * 520 + 460), 0, 0, 255));
    assert(out[4 * (146 * 520 + 60) + 3] == 255);
    printf("ok: thumbnail %gx%g of a %.1f s recording, colours right\n", info[0], info[1], info[2]);
    // Smaller than asked for: its own size. No room, no such file: 0.
    ok = vein_media_thumb((const uint8_t *)path, strlen(path), 4000, NULL, 0, info, 3);
    assert(ok == 0 && info[0] == 0 && info[2] > 3.3);
    ok = vein_media_thumb((const uint8_t *)"/nowhere/x.mp4", 14, 520, out, sizeof out, info, 3);
    assert(ok == 0 && info[2] == 0);
    free(bgra);
    free(y);
    free(uv);
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

// A 400x100 picture, red left half and blue right, covers a square and a tall canvas with its
// middle; a PNG's transparent half keeps what was there.
static void pics(const char *dir) {
    enum { W = 400, H = 100 };
    char path[1024];
    // The small FFmpeg the macOS app ships reads MP4 and nothing else (macOS reads images
    // itself); the Windows build's FFmpeg reads images too, like Homebrew's.
    if (!av_find_input_format("bmp_pipe")) {
        printf("skipped: this FFmpeg reads no images; try FFMPEG_DIR=\"$(brew --prefix ffmpeg)\"\n");
        return;
    }
    snprintf(path, sizeof path, "%s/50%% wide.bmp", dir);  // a name FFmpeg mustn't read as a pattern
    uint8_t head[54] = {'B', 'M'};
    put32(head + 2, 54 + W * H * 3);
    put32(head + 10, 54);
    put32(head + 14, 40);
    put32(head + 18, W);
    put32(head + 22, H);
    head[26] = 1;
    head[28] = 24;
    FILE *f = fopen(path, "wb");
    assert(f);
    fwrite(head, 1, 54, f);
    for (int i = 0; i < W * H; i++) fwrite(i % W < W / 2 ? "\x00\x00\xff" : "\xff\x00\x00", 1, 3, f);  // BGR
    fclose(f);

    static uint8_t sq[100 * 100 * 4], tall[100 * 200 * 4];
    assert(vein_pics_load((const uint8_t *)path, strlen(path), 100, 100, sq, sizeof sq) == 0);
    assert(is_rgb(sq + 4 * (50 * 100 + 10), 255, 0, 0) && is_rgb(sq + 4 * (50 * 100 + 90), 0, 0, 255));
    assert(vein_pics_load((const uint8_t *)path, strlen(path), 100, 200, tall, sizeof tall) == 0);
    assert(is_rgb(tall + 4 * (5 * 100 + 10), 255, 0, 0) && is_rgb(tall + 4 * (195 * 100 + 90), 0, 0, 255));
    assert(vein_pics_load((const uint8_t *)path, strlen(path), 100, 100, sq, 100) == -1);       // no room
    assert(vein_pics_load((const uint8_t *)"/nowhere/x.png", 14, 16, 16, sq, sizeof sq) == -2);  // no file
    char me[1024];
    snprintf(me, sizeof me, "%s/keytables.h", dir);
    assert(vein_pics_load((const uint8_t *)me, strlen(me), 16, 16, sq, sizeof sq) == -2);        // not an image

    // 64x64: opaque green on the left, nothing on the right.
    const AVCodec *png = avcodec_find_encoder(AV_CODEC_ID_PNG);
    if (!png) { printf("skipped: no PNG encoder in this FFmpeg, so no transparency check\n"); return; }
    AVCodecContext *enc = avcodec_alloc_context3(png);
    enc->width = enc->height = 64;
    enc->pix_fmt = AV_PIX_FMT_RGBA;
    enc->time_base = (AVRational){1, 1};
    int r = avcodec_open2(enc, png, NULL);
    assert(r == 0);
    AVFrame *fr = av_frame_alloc();
    fr->width = fr->height = 64;
    fr->format = AV_PIX_FMT_RGBA;
    r = av_frame_get_buffer(fr, 0);
    assert(r == 0);
    for (int yy = 0; yy < 64; yy++)
        for (int x = 0; x < 64; x++) memcpy(fr->data[0] + yy * fr->linesize[0] + 4 * x, x < 32 ? "\x00\xff\x00\xff" : "\x00\x00\x00\x00", 4);
    AVPacket *pkt = av_packet_alloc();
    r = avcodec_send_frame(enc, fr);
    assert(r == 0);
    avcodec_send_frame(enc, NULL);
    r = avcodec_receive_packet(enc, pkt);
    assert(r == 0);
    snprintf(path, sizeof path, "%s/half.png", dir);
    f = fopen(path, "wb");
    assert(f);
    fwrite(pkt->data, 1, (size_t)pkt->size, f);
    fclose(f);
    av_packet_free(&pkt);
    av_frame_free(&fr);
    avcodec_free_context(&enc);
    static uint8_t on[64 * 64 * 4];
    for (int i = 0; i < 64 * 64; i++) memcpy(on + 4 * i, "\x0a\x14\x1e\x00", 4);
    assert(vein_pics_load((const uint8_t *)path, strlen(path), 64, 64, on, sizeof on) == 0);
    assert(is_rgb(on + 4 * (32 * 64 + 8), 0, 255, 0) && is_rgb(on + 4 * (32 * 64 + 56), 10, 20, 30));
    printf("ok: background image covers its canvas from the middle, transparent parts kept\n");
}

int main(int argc, char **argv) {
    keys();
    if (argc < 2) return 0;
    thumb(argv[1]);
    pics(argv[1]);
    return 0;
}
