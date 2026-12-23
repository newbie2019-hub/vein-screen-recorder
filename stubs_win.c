// What Vein can't do on Windows yet. Each stub answers the way its Blood caller already
// understands as "not here", so the app runs without the feature instead of failing to link.
// To build a feature, move its functions into their own *_win.c with the same signatures (the
// macOS shim beside each group documents them). scripts/check-win-symbols.sh lists any
// function the Blood code binds that is still missing here.
#include <stdint.h>
#include <stdio.h>

// ---- text recognition, for auto-blur (ocr_mac.m: Vision; Windows.Media.Ocr is the match) ----

// -2 from vein_ocr_current is "nothing readable", so a scan finds no secrets: say why, once per scan.
void vein_ocr_reset(void) {
    fprintf(stderr, "vein: text recognition isn't available on Windows yet, so nothing is blurred automatically\n");
}

int64_t vein_ocr_current(uint8_t *out, uint64_t cap) {
    (void)out;
    (void)cap;
    return -2;
}

int64_t vein_ocr_start(void) { return -2; }
int64_t vein_ocr_poll(uint8_t *out, uint64_t cap) { (void)out; (void)cap; return -2; }

// ---- the camera (camera_mac.m: AVFoundation; Media Foundation here) ----
// Past `available`, these mirror the functions the camera feature binds; with no camera none
// of them has anything to do.

uint32_t vein_cam_available(void) { return 0; }
int32_t vein_cam_access(void) { return -1; }
uint64_t vein_cam_devices(uint8_t *out, uint64_t cap) { (void)out; (void)cap; return 0; }
int32_t vein_cam_open(const uint8_t *device, uint64_t len) { (void)device; (void)len; return -1; }
void vein_cam_close(void) {}
int32_t vein_cam_record(const uint8_t *path, uint64_t len) { (void)path; (void)len; return -1; }
int32_t vein_cam_finish(void) { return 0; }
double vein_cam_offset(void) { return 0; }
void vein_cam_style(double round, uint32_t mirror, uint32_t rgb, double border) { (void)round; (void)mirror; (void)rgb; (void)border; }
void vein_cam_show(double x, double y, double w, double h) { (void)x; (void)y; (void)w; (void)h; }
uint32_t vein_cam_frame(double *out, uint64_t cap) { (void)out; (void)cap; return 0; }
uint64_t vein_cam_drain(double *out, uint64_t cap) { (void)out; (void)cap; return 0; }
int32_t vein_cam_play_open(const uint8_t *path, uint64_t len, uint32_t *w, uint32_t *h) { (void)path; (void)len; (void)w; (void)h; return -1; }
int32_t vein_cam_play(int64_t t_us, int32_t cx, int32_t cy, int32_t cw, int32_t ch, uint32_t w, uint32_t h,
                      uint8_t *y, uint64_t yn, uint8_t *u, uint64_t un, uint8_t *v, uint64_t vn) {
    (void)t_us; (void)cx; (void)cy; (void)cw; (void)ch; (void)w; (void)h;
    (void)y; (void)yn; (void)u; (void)un; (void)v; (void)vn;
    return -1;
}

// ---- keystrokes (keys_mac.m: an event tap and CoreText; a WH_KEYBOARD_LL hook and DirectWrite here) ----

uint32_t vein_keys_available(void) { return 0; }
uint32_t vein_keys_request(void) { return 0; }
int32_t vein_keys_start(void) { return -1; }
void vein_keys_stop(void) {}
uint64_t vein_keys_drain(double *out, uint64_t cap) { (void)out; (void)cap; return 0; }
int32_t vein_keys_text(const uint8_t *label, uint64_t label_len, const uint8_t *font, uint64_t font_len, double px,
                       uint8_t *out, uint64_t cap, uint32_t *w, uint32_t *h) {
    (void)label; (void)label_len; (void)font; (void)font_len; (void)px; (void)out; (void)cap; (void)w; (void)h;
    return -1;
}

// ---- background pictures (backdrop_mac.m: ImageIO and NSOpenPanel; WIC and IFileOpenDialog here) ----

uint32_t vein_pics_available(void) { return 0; }
int32_t vein_pics_load(const uint8_t *path, uint64_t len, uint32_t w, uint32_t h, uint8_t *rgba, uint64_t cap) {
    (void)path; (void)len; (void)w; (void)h; (void)rgba; (void)cap;
    return -1;
}
uint64_t vein_pics_choose(uint8_t *out, uint64_t cap) { (void)out; (void)cap; return 0; }

/* Camera playback at export (the camera isn't recorded on Windows yet, so there's nothing to play). */
int32_t vein_cam_play_seek(int64_t t_us) { (void)t_us; return -1; }
double vein_cam_play_since(void) { return 0; }
int32_t vein_cam_play_scale(int32_t cx, int32_t cy, int32_t cw, int32_t ch, uint32_t w, uint32_t h,
                            uint8_t *y, uint64_t yl, uint8_t *u, uint64_t ul, uint8_t *v, uint64_t vl) {
    (void)cx; (void)cy; (void)cw; (void)ch; (void)w; (void)h; (void)y; (void)yl; (void)u; (void)ul; (void)v; (void)vl;
    return -1;
}
