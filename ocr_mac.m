// Text recognition on macOS (Vision), for auto-blur. Reads the export decoder's current frame
// (media.c) and writes what it finds for Blood to check:
//   "L\n" starts a line of text, then "W x y w h word\n" per word (source pixels, top-left origin).
#import <Vision/Vision.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int vein_media_luma(const uint8_t **data, int *stride, int *w, int *h);

#define GRID_W 64
#define GRID_H 36
static uint8_t g_grid[GRID_W * GRID_H];
static int g_have_grid;

// True when the frame looks different from the last one recognised (mean change over a coarse
// grid), so a still screen is read once.
static bool changed(const uint8_t *y, int stride, int w, int h) {
    uint8_t grid[GRID_W * GRID_H];
    long diff = 0;
    for (int gy = 0; gy < GRID_H; gy++)
        for (int gx = 0; gx < GRID_W; gx++) {
            int i = gy * GRID_W + gx;
            grid[i] = y[(gy * h / GRID_H) * stride + gx * w / GRID_W];
            diff += abs((int)grid[i] - (int)g_grid[i]);
        }
    bool c = !g_have_grid || diff > GRID_W * GRID_H / 2;  // ~0.5 levels per sample
    memcpy(g_grid, grid, sizeof grid);
    g_have_grid = 1;
    return c;
}

// Forgets the last frame, before scanning a new recording.
void vein_ocr_reset(void) { g_have_grid = 0; }

// Recognises text in the current export frame into `out`. Returns the bytes written, -1 when
// the frame hasn't changed since the last call (the caller reuses its last result), or -2.
int64_t vein_ocr_current(uint8_t *out, uint64_t cap) {
    const uint8_t *y;
    int stride, w, h;
    if (vein_media_luma(&y, &stride, &w, &h) < 0) return -2;
    if (!changed(y, stride, w, h)) return -1;

    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, y, (size_t)stride * h, NULL);
    CGImageRef img = CGImageCreate(w, h, 8, 8, stride, gray, (CGBitmapInfo)kCGImageAlphaNone, dp, NULL, false,
                                   kCGRenderingIntentDefault);
    CGDataProviderRelease(dp);
    CGColorSpaceRelease(gray);
    if (!img) return -2;

    VNRecognizeTextRequest *req = [VNRecognizeTextRequest new];
    req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
    req.usesLanguageCorrection = NO;  // correction "fixes" keys and tokens into words
    VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
    BOOL ok = [handler performRequests:@[req] error:nil];
    CGImageRelease(img);
    if (!ok) return -2;

    uint64_t n = 0;
    NSCharacterSet *ws = [NSCharacterSet whitespaceCharacterSet];
    for (VNRecognizedTextObservation *o in req.results) {
        VNRecognizedText *top = [o topCandidates:1].firstObject;
        if (!top) continue;
        if (n + 2 > cap) break;
        out[n++] = 'L';
        out[n++] = '\n';
        NSString *s = top.string;
        NSUInteger i = 0, len = s.length;
        while (i < len) {
            while (i < len && [ws characterIsMember:[s characterAtIndex:i]]) i++;
            NSUInteger start = i;
            while (i < len && ![ws characterIsMember:[s characterAtIndex:i]]) i++;
            if (i == start) break;
            NSRange r = NSMakeRange(start, i - start);
            VNRectangleObservation *b = [top boundingBoxForRange:r error:nil];
            CGRect bb = b ? b.boundingBox : o.boundingBox;
            const char *word = [[s substringWithRange:r] UTF8String];
            char line[512];
            int k = snprintf(line, sizeof line, "W %.1f %.1f %.1f %.1f %s\n", bb.origin.x * w,
                             (1.0 - bb.origin.y - bb.size.height) * h, bb.size.width * w, bb.size.height * h, word);
            if (k <= 0 || k >= (int)sizeof line || n + (uint64_t)k > cap) continue;
            memcpy(out + n, line, (size_t)k);
            n += (uint64_t)k;
        }
    }
    return (int64_t)n;
}
