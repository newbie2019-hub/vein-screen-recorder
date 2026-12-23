// The source recording writer (source.c), called by each platform's recorder.
#pragma once
#include <stddef.h>
#include <stdint.h>

enum { VSRC_SYSTEM = 1, VSRC_MIC = 2 };

// Opens path for writing. `audio` is VSRC_SYSTEM | VSRC_MIC. Returns 0 or a negative error.
int vsrc_open(const char *path, const char *vcodec, int w, int h, int fps, int kbps, int audio);
// One NV12 frame `pts_us` microseconds after the recording started.
int vsrc_video(const uint8_t *y, size_t ystride, const uint8_t *uv, size_t uvstride, int rows, int64_t pts_us);
// Audio for track `kind` (0 system, 1 mic): `nb` samples per channel in any FFmpeg sample format
// (one plane if interleaved), the first one `secs` seconds after the recording started.
int vsrc_audio(int kind, const uint8_t *const *planes, int nb, int ch, int rate, int sample_fmt, double secs);
// Flushes every track and closes the file.
int vsrc_close(void);
// The FFmpeg encoder to use for `want` on this machine: "h264" or "hevc" give the first one
// that really opens for `pix_fmt` (an AVPixelFormat) frames of w x h, trying the OS's own
// encoders, then software (or the first choice when none opens). Any other name comes back as it is.
const char *vsrc_encoder(const char *want, int pix_fmt, int w, int h);
