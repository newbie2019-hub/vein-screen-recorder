// The half of the Windows recorder that isn't Win32, run on any machine with FFmpeg
// (scripts/test-win-pipeline.sh): nv12.h's conversion fed the way capture_win.c's encode()
// feeds it (a padded BGRA picture, cropped by pointer offset), then source.c driven as the
// capture thread drives it ("h264", frames at uneven times, WASAPI-shaped interleaved audio).
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "nv12.h"
#include "source.h"

static int near(int a, int b) { return abs(a - b) <= 1; }

int main(int argc, char **argv) {
    // A 1920x1080 "display" with padded rows: red left half, blue right half, a white
    // 200x100 block at (600, 300). The 1280x720 "window" at (500, 250) is recorded.
    enum { TW = 1920, TH = 1080, PITCH = TW * 4 + 64, W = 1280, H = 720, CX = 500, CY = 250 };
    uint8_t *tex = calloc(PITCH, TH), *y = malloc(W * H), *uv = malloc(W * (H / 2));
    for (int r = 0; r < TH; r++)
        for (int x = 0; x < TW; x++) {
            uint8_t *p = tex + (size_t)r * PITCH + x * 4;
            int white = x >= 600 && x < 800 && r >= 300 && r < 400;
            p[0] = white || x >= TW / 2 ? 255 : 0;  // B
            p[1] = white ? 255 : 0;                 // G
            p[2] = white || x < TW / 2 ? 255 : 0;   // R
            p[3] = 255;
        }
    bgra_to_nv12(tex + (size_t)CY * PITCH + CX * 4, PITCH, y, uv, W, H, W);
#define Y(px, py) y[(py) * W + (px)]
#define U(px, py) uv[((py) / 2) * W + ((px) / 2) * 2]
#define V(px, py) uv[((py) / 2) * W + ((px) / 2) * 2 + 1]
    // BT.709 limited range. In window coordinates the red/blue edge is at x = 460 and the
    // block covers (100..300, 50..150).
    assert(near(Y(20, 400), 63) && near(U(20, 400), 102) && near(V(20, 400), 240));     // red
    assert(near(Y(900, 400), 32) && near(U(900, 400), 240) && near(V(900, 400), 118));  // blue
    assert(near(Y(200, 100), 235) && near(U(200, 100), 128) && near(V(200, 100), 128)); // white
    assert(near(Y(459, 10), 63) && near(Y(460, 10), 32));
    assert(near(Y(99, 100), 63) && near(Y(100, 100), 235) && near(Y(299, 100), 235) && near(Y(300, 100), 63));
    assert(near(Y(200, 49), 63) && near(Y(200, 50), 235) && near(Y(200, 149), 235) && near(Y(200, 150), 63));
    assert(near(Y(W - 1, H - 1), 32) && near(V(W - 1, H - 1), 118));  // the last pixel is written
    printf("ok: BGRA -> NV12 (BT.709 limited), crop and padding\n");
    if (argc < 2) return 0;

    // 3 s: frames every 20 ms then every 10 ms, 48 kHz float "loopback" starting late with
    // a half-second gap, 44.1 kHz 16-bit "microphone".
    printf("h264 -> %s, hevc -> %s\n", vsrc_encoder("h264", AV_PIX_FMT_NV12, W, H), vsrc_encoder("hevc", AV_PIX_FMT_NV12, W, H));
    assert(vsrc_encoder("libx264", AV_PIX_FMT_NV12, W, H)[3] == 'x');  // a named encoder is left alone
    int opened = vsrc_open(argv[1], "h264", W, H, 60, 40000, VSRC_SYSTEM | VSRC_MIC);
    assert(opened == 0);
    static float sys[480 * 2];
    static int16_t mic[441 * 2];
    double t = 0;
    for (int i = 0; i < 300; i++, t += 0.01) {
        if (i % 2 == 0 || i > 200) {
            Y(10 + i, 10) = 235;
            int v = vsrc_video(y, W, uv, W, H, (int64_t)(t * 1e6));
            assert(v == 0);
        }
        for (int k = 0; k < 480; k++) sys[k * 2] = sys[k * 2 + 1] = 0.25f * sinf((float)(i * 480 + k) * 6.2831853f * 440 / 48000);
        for (int k = 0; k < 441; k++) mic[k * 2] = mic[k * 2 + 1] = (int16_t)(8000 * sinf((float)(i * 441 + k) * 6.2831853f * 880 / 44100));
        const uint8_t *p0[1] = {(const uint8_t *)sys}, *p1[1] = {(const uint8_t *)mic};
        int a = t >= 0.5 && !(t >= 1.5 && t < 2.0) ? vsrc_audio(0, p0, 480, 2, 48000, AV_SAMPLE_FMT_FLT, t) : 0;
        int m = vsrc_audio(1, p1, 441, 2, 44100, AV_SAMPLE_FMT_S16, t);
        assert(a == 0 && m == 0);
    }
    int closed = vsrc_close();
    assert(closed == 0);
    printf("ok: wrote %s\n", argv[1]);
    return 0;
}
