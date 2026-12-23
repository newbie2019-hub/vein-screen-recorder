// Keyboard events on macOS for the keystroke visualizer: a listen-only event tap on its own
// thread while recording, drained by Blood like the cursor, and label text drawn with CoreText
// for the export. Keys only ever leave here through vein_keys_drain (Blood writes them to the
// recording's events.json): nothing in this file logs or stores them anywhere else.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreText/CoreText.h>
#include <os/lock.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Keyboard layouts and secure input live in Carbon. Asking the linker for it from here keeps
// package.blood's framework list as it is; adding "Carbon" there does the same job.
__asm__(".linker_option \"-framework\", \"Carbon\"");

double vein_rec_now(void);  // capture_mac.m: seconds since the video started
uint32_t vein_rec_paused(void);
int32_t vein_rec_state(void);

// One event is RAW doubles here: t, kind (0 down, 1 up, 2 modifiers changed), key code,
// modifiers (1 cmd, 2 shift, 4 option, 8 control, 16 fn, 32 caps lock), the character typed.
// vein_keys_drain adds a sixth: the key's own character, for naming shortcuts.
enum { RAW = 5, OUT = 6 };

static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static double *g_ev;
static size_t g_len, g_cap, g_read;
static CFMachPortRef g_tap;
static CFRunLoopRef g_loop;

static double host_now(void) { return CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())); }

static double mods_of(CGEventFlags f) {
    return ((f & kCGEventFlagMaskCommand) ? 1 : 0) | ((f & kCGEventFlagMaskShift) ? 2 : 0) |
           ((f & kCGEventFlagMaskAlternate) ? 4 : 0) | ((f & kCGEventFlagMaskControl) ? 8 : 0) |
           ((f & kCGEventFlagMaskSecondaryFn) ? 16 : 0) | ((f & kCGEventFlagMaskAlphaShift) ? 32 : 0);
}

static CGEventRef on_key(CGEventTapProxy proxy, CGEventType type, CGEventRef e, void *ctx) {
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (g_tap) CGEventTapEnable(g_tap, true);
        return e;
    }
    int state = vein_rec_state();
    // A recording that never started or already ended: stop listening until the next one.
    if (state < 1 || state > 3) {
        if (g_tap) CGEventTapEnable(g_tap, false);
        return e;
    }
    // Nothing from a password field, and nothing before the video's clock runs.
    if (state != 2 || IsSecureEventInputEnabled()) return e;
    double kind = type == kCGEventKeyDown ? 0 : type == kCGEventKeyUp ? 1 : 2, typed = 0;
    if (type == kCGEventKeyDown) {
        UniChar ch[4];
        UniCharCount n = 0;
        CGEventKeyboardGetUnicodeString(e, 4, &n, ch);
        if (n >= 2 && CFStringIsSurrogateHighCharacter(ch[0]) && CFStringIsSurrogateLowCharacter(ch[1]))
            typed = CFStringGetLongCharacterForSurrogatePair(ch[0], ch[1]);
        else if (n >= 1) typed = ch[0];
    }
    // The event's own time (nanoseconds on the host clock), not when this callback got to run.
    if (vein_rec_paused()) return e;  // nothing is kept while paused
    double lag = host_now() - (double)CGEventGetTimestamp(e) / 1e9;
    if (!(lag >= 0 && lag < 1)) lag = 0;
    os_unfair_lock_lock(&g_lock);
    if (g_len + RAW > g_cap) {
        size_t cap = g_cap ? g_cap * 2 : 1024 * RAW;
        double *n = realloc(g_ev, cap * sizeof *n);
        if (n) {
            g_ev = n;
            g_cap = cap;
        }
    }
    if (g_len + RAW <= g_cap) {
        double *s = g_ev + g_len;
        s[0] = vein_rec_now() - lag;
        s[1] = kind;
        s[2] = (double)CGEventGetIntegerValueField(e, kCGKeyboardEventKeycode);
        s[3] = mods_of(CGEventGetFlags(e));
        s[4] = typed;
        g_len += RAW;
    }
    os_unfair_lock_unlock(&g_lock);
    return e;
}

// 1 when this app (or the terminal it runs in) is allowed under Input Monitoring.
uint32_t vein_keys_available(void) { return CGPreflightListenEventAccess() ? 1 : 0; }

// The same, after asking macOS to show its prompt when it isn't. A new grant takes effect the
// next time the app starts.
uint32_t vein_keys_request(void) { return (CGPreflightListenEventAccess() || CGRequestListenEventAccess()) ? 1 : 0; }

// Starts listening (keys are kept only while a recording runs). 0 when listening, -1 without
// Input Monitoring permission (the prompt was shown), -2 when the tap couldn't be made.
int32_t vein_keys_start(void) {
    os_unfair_lock_lock(&g_lock);
    g_len = g_read = 0;
    os_unfair_lock_unlock(&g_lock);
    if (g_tap) {
        CGEventTapEnable(g_tap, true);
        return 0;
    }
    if (!CGPreflightListenEventAccess()) {
        CGRequestListenEventAccess();
        return -1;
    }
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged);
    CFMachPortRef tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly, mask, on_key, NULL);
    if (!tap) return -2;
    g_tap = tap;
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    [NSThread detachNewThreadWithBlock:^{
        CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(NULL, tap, 0);
        g_loop = (CFRunLoopRef)CFRetain(CFRunLoopGetCurrent());
        CFRunLoopAddSource(g_loop, src, kCFRunLoopCommonModes);
        CGEventTapEnable(tap, true);
        // Signalled from inside the loop, so a stop right after start finds it running.
        CFRunLoopPerformBlock(g_loop, kCFRunLoopCommonModes, ^{ dispatch_semaphore_signal(ready); });
        CFRunLoopRun();
        CFRelease(src);
    }];
    dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
    return 0;
}

// Stops listening. What was captured stays until it's drained.
void vein_keys_stop(void) {
    if (!g_tap) return;
    CGEventTapEnable(g_tap, false);
    CFRunLoopStop(g_loop);
    CFRelease(g_loop);
    CFMachPortInvalidate(g_tap);
    CFRelease(g_tap);
    g_tap = NULL;
    g_loop = NULL;
}

// The key's own character in the current keyboard layout, uppercased: what a shortcut is named
// after ("K" for cmd+shift+K, whatever option or control would have typed). Main thread only
// (the layout calls insist on it).
static double base_char(uint16_t code, int cmd) {
    TISInputSourceRef src = TISCopyCurrentKeyboardLayoutInputSource();
    if (!src) return 0;
    CFDataRef data = TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData);
    double out = 0;
    if (data) {
        UInt32 dead = 0;
        UniChar ch[4];
        UniCharCount n = 0;
        // With cmd held a layout may switch tables ("Dvorak - QWERTY ⌘").
        UInt32 mods = cmd ? (cmdKey >> 8) & 0xFF : 0;
        OSStatus r = UCKeyTranslate((const UCKeyboardLayout *)CFDataGetBytePtr(data), code, kUCKeyActionDisplay, mods,
                                    LMGetKbdType(), kUCKeyTranslateNoDeadKeysMask, &dead, 4, &n, ch);
        if (r == noErr && n > 0) out = [[[NSString stringWithCharacters:ch length:n] uppercaseString] characterAtIndex:0];
    }
    CFRelease(src);
    return out;
}

// Moves events captured since the last call into `out`, six doubles each (see RAW above).
// Returns how many events it wrote. Call it on the main thread.
uint64_t vein_keys_drain(double *out, uint64_t cap) {
    os_unfair_lock_lock(&g_lock);
    size_t avail = (g_len - g_read) / RAW;
    uint64_t n = avail < cap / OUT ? avail : cap / OUT;
    for (uint64_t i = 0; i < n; i++) memcpy(out + i * OUT, g_ev + g_read + i * RAW, RAW * sizeof(double));
    g_read += n * RAW;
    if (g_read == g_len) g_read = g_len = 0;
    os_unfair_lock_unlock(&g_lock);
    for (uint64_t i = 0; i < n; i++) {
        double *e = out + i * OUT;
        e[5] = e[1] == 0 ? base_char((uint16_t)e[2], ((int)e[3] & 1) != 0) : 0;
    }
    return n;
}

// Draws `label` in `font` (a font name; empty for the system font) at `px` pixels as 8-bit
// coverage, rows top to bottom, and reports its size. The pixels are copied into `out` when
// it has room for them (pass none to measure). Height depends only on the font and size, so
// every label sits on the same baseline. Returns 0, or -1 if it can't be drawn.
int32_t vein_keys_text(const uint8_t *label, uint64_t len, const uint8_t *font, uint64_t font_len, double px,
                       uint8_t *out, uint64_t cap, uint32_t *w, uint32_t *h) {
    // Drawn labels, by font, size and text: 8 bytes of width and height, then the pixels.
    static NSMutableDictionary<NSString *, NSData *> *cache;
    *w = *h = 0;
    NSString *text = [[NSString alloc] initWithBytes:label length:len encoding:NSUTF8StringEncoding];
    NSString *name = [[NSString alloc] initWithBytes:font length:font_len encoding:NSUTF8StringEncoding];
    if (!text || !name || !(px >= 1 && px <= 512)) return -1;
    NSString *key = [NSString stringWithFormat:@"%@\n%.2f\n%@", name, px, text];
    NSData *hit = cache[key];
    if (!hit) {
        CTFontRef f = name.length ? CTFontCreateWithName((__bridge CFStringRef)name, px, NULL)
                                  : (__bridge_retained CTFontRef)[NSFont systemFontOfSize:px weight:NSFontWeightMedium];
        NSDictionary *attrs = @{ (id)kCTFontAttributeName: (__bridge id)f, (id)kCTForegroundColorFromContextAttributeName: @YES };
        CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)[[NSAttributedString alloc] initWithString:text attributes:attrs]);
        double descent = CTFontGetDescent(f);
        // A pixel of room each side for the soft edges.
        size_t bw = (size_t)ceil(CTLineGetTypographicBounds(line, NULL, NULL, NULL)) + 2;
        size_t bh = (size_t)ceil(CTFontGetAscent(f) + descent) + 2;
        NSMutableData *d = nil;
        if (bw <= 8192) {
            d = [NSMutableData dataWithLength:8 + bw * bh];
            uint32_t dims[2] = { (uint32_t)bw, (uint32_t)bh };
            memcpy(d.mutableBytes, dims, 8);
            CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
            CGContextRef ctx = CGBitmapContextCreate((uint8_t *)d.mutableBytes + 8, bw, bh, 8, bw, gray, (CGBitmapInfo)kCGImageAlphaNone);
            CGColorSpaceRelease(gray);
            if (ctx) {
                CGContextSetGrayFillColor(ctx, 1, 1);
                CGContextSetShouldSmoothFonts(ctx, false);
                CGContextSetTextPosition(ctx, 1, descent + 1);
                CTLineDraw(line, ctx);
                CGContextRelease(ctx);
            } else {
                d = nil;
            }
        }
        CFRelease(line);
        CFRelease(f);
        if (!d) return -1;
        // ponytail: the cache is emptied when it passes 256 labels (a long typed line makes
        // one per character); switch to dropping the oldest if exports with lots of typing crawl.
        if (!cache) cache = [NSMutableDictionary new];
        if (cache.count >= 256) [cache removeAllObjects];
        cache[key] = hit = d;
    }
    uint32_t dims[2];
    memcpy(dims, hit.bytes, 8);
    *w = dims[0];
    *h = dims[1];
    uint64_t size = (uint64_t)dims[0] * dims[1];
    if (cap >= size) memcpy(out, (const uint8_t *)hit.bytes + 8, size);
    return 0;
}
