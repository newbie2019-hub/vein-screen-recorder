// Background images on macOS: decoding and resampling (ImageIO, CoreGraphics), and the open
// panel for choosing one (AppKit). Everything else about backdrops is in background.blood.
#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#include <stdint.h>
#include <string.h>

// Draws the image at `path` so it covers w x h (centred, the overflow cropped) into `out` as
// RGBX bytes, top row first; transparent parts keep what `out` held. Returns 0, -1 for bad
// arguments, or -2 when the file isn't an image that can be read.
int32_t vein_pics_load(const uint8_t *path, uint64_t n, uint32_t w, uint32_t h, uint8_t *out, uint64_t cap) {
    if (!w || !h || cap < (uint64_t)w * h * 4) return -1;
    NSString *p = [[NSString alloc] initWithBytes:path length:n encoding:NSUTF8StringEncoding];
    if (!p.length) return -1;
    NSURL *url = [NSURL fileURLWithPath:p.stringByExpandingTildeInPath];
    CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
    if (!src) return -2;
    // A "thumbnail" turns the picture the way its EXIF says and decodes big photos small.
    // ponytail: twice the canvas's longer side covers it for anything up to 2:1 off its shape;
    // a more extreme panorama is enlarged a little. Size from the image's own shape if it shows.
    NSDictionary *how = @{
        (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
        (id)kCGImageSourceCreateThumbnailWithTransform: @YES,
        (id)kCGImageSourceThumbnailMaxPixelSize: @(MAX(w, h) * 2),
    };
    CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)how);
    CFRelease(src);
    if (!img) return -2;
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(out, w, h, 8, (size_t)w * 4, rgb,
                                           (CGBitmapInfo)kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault);
    CGColorSpaceRelease(rgb);
    if (!c) {
        CGImageRelease(img);
        return -1;
    }
    double iw = CGImageGetWidth(img), ih = CGImageGetHeight(img);
    double s = MAX(w / iw, h / ih);
    CGContextSetInterpolationQuality(c, kCGInterpolationHigh);
    CGContextDrawImage(c, CGRectMake((w - iw * s) / 2, (h - ih * s) / 2, iw * s, ih * s), img);
    CGContextRelease(c);
    CGImageRelease(img);
    return 0;
}

// Asks for an image file with the system's open panel; call it on the main thread, and it
// returns when the panel closes. Writes the path into `out` and returns its length, or 0 when
// cancelled (or the path doesn't fit).
uint64_t vein_pics_choose(uint8_t *out, uint64_t cap) {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.message = @"Choose a background image";
    panel.prompt = @"Choose";
    // ponytail: the deprecated spelling, to stay off the UniformTypeIdentifiers framework.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    panel.allowedFileTypes = NSImage.imageTypes;
#pragma clang diagnostic pop
    [NSApp activateIgnoringOtherApps:YES];
    if ([panel runModal] != NSModalResponseOK || !panel.URL) return 0;
    const char *path = panel.URL.fileSystemRepresentation;
    size_t n = strlen(path);
    if (n > cap) return 0;
    memcpy(out, path, n);
    return n;
}
