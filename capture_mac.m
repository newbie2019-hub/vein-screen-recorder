// Recording on macOS: ScreenCaptureKit (a display or one window, without the cursor; system
// audio; microphone) -> source.c. Start and stop are asynchronous so a UI never blocks: poll vein_rec_state().
// The cursor is sampled at 120 Hz on the capture queue and drained by Blood.
// Every time here is seconds (or microseconds) on the host clock since capture started.
#import <AppKit/AppKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <AVFoundation/AVFoundation.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "source.h"

static void lens_frame(CVPixelBufferRef pb);

enum { ST_IDLE = 0, ST_STARTING = 1, ST_RECORDING = 2, ST_STOPPING = 3, ST_DONE = 4 };

@interface VeinOut : NSObject <SCStreamOutput, SCStreamDelegate>
@end

static _Atomic int g_state;   // ST_* or a negative error
static _Atomic int g_stop_pending;
static SCStream *g_stream;
static VeinOut *g_out;
static dispatch_queue_t g_q;  // every SCK output, the cursor timer and source.c run here
static dispatch_source_t g_timer;
static char g_path[4096];
static int g_fps, g_kbps, g_audio, g_err, g_frames, g_w, g_h;
static double g_t0;
static CGRect g_bounds;       // captured display or window, global points (top-left origin)
static CGDirectDisplayID g_display;  // the display it's on
static CGWindowID g_window;   // 0 when recording a whole display
static CGRect g_region;       // part of the display to record (display points, top-left); empty: all of it
static _Atomic int g_mute[2]; // 0 system audio, 1 microphone: drop its samples
static double g_scale;        // source pixels per point
static double *g_cur;         // cursor samples: t, x, y, buttons
static size_t g_cur_len, g_cur_cap, g_cur_read;
static double g_last_x = -1, g_last_y = -1, g_last_b = -1;

static double host_now(void) { return CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())); }

// Pausing: while g_paused, frames, sound and the cursor are dropped; afterwards every time has
// the paused seconds (g_paused_for) taken off, so the recording carries on without a gap.
static _Atomic int g_paused;
static double g_paused_at, g_paused_for;
// Seconds into the recording at host-clock time `host`.
static double rec_time(double host) { return host - g_t0 - g_paused_for; }

static void finish_on_queue(void) {
    int r = vsrc_close();
    g_stream = nil;
    atomic_store(&g_state, (r < 0 || g_err) ? -5 : ST_DONE);
}

static int av_fmt(const AudioStreamBasicDescription *d) {
    bool planar = d->mFormatFlags & kAudioFormatFlagIsNonInterleaved;
    if (d->mFormatFlags & kAudioFormatFlagIsFloat) {
        if (d->mBitsPerChannel == 64) return planar ? AV_SAMPLE_FMT_DBLP : AV_SAMPLE_FMT_DBL;
        return planar ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_FLT;
    }
    if (d->mBitsPerChannel == 16) return planar ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S16;
    if (d->mBitsPerChannel == 32) return planar ? AV_SAMPLE_FMT_S32P : AV_SAMPLE_FMT_S32;
    return -1;
}

static void push_audio(int kind, CMSampleBufferRef sb) {
    if (atomic_load(&g_paused)) return;
    if (atomic_load(&g_mute[kind])) return;  // source.c fills the gap with silence
    const AudioStreamBasicDescription *d =
        CMAudioFormatDescriptionGetStreamBasicDescription(CMSampleBufferGetFormatDescription(sb));
    if (!d) return;
    size_t need = 0;
    CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sb, &need, NULL, 0, NULL, NULL, 0, NULL);
    AudioBufferList *abl = malloc(need);
    CMBlockBufferRef bb = NULL;
    if (abl && CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
                   sb, NULL, abl, need, NULL, NULL, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &bb) == noErr) {
        const uint8_t *planes[8] = {0};
        for (UInt32 i = 0; i < abl->mNumberBuffers && i < 8; i++) planes[i] = abl->mBuffers[i].mData;
        double secs = rec_time(CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb)));
        if (vsrc_audio(kind, planes, (int)CMSampleBufferGetNumSamples(sb), (int)d->mChannelsPerFrame,
                       (int)d->mSampleRate, av_fmt(d), secs) < 0) g_err = 1;
    }
    if (bb) CFRelease(bb);
    free(abl);
}

@implementation VeinOut
- (void)stream:(SCStream *)s didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    if (atomic_load(&g_state) != ST_RECORDING && atomic_load(&g_state) != ST_STOPPING) return;
    if (type == SCStreamOutputTypeAudio) { push_audio(0, sb); return; }
    if (type == SCStreamOutputTypeMicrophone) { push_audio(1, sb); return; }
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!atts || CFArrayGetCount(atts) == 0) return;
    NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(atts, 0);
    if ([info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb || atomic_load(&g_paused)) return;
    lens_frame(pb);
    double secs = rec_time(CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb)));
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    int r = vsrc_video(CVPixelBufferGetBaseAddressOfPlane(pb, 0), CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
                       CVPixelBufferGetBaseAddressOfPlane(pb, 1), CVPixelBufferGetBytesPerRowOfPlane(pb, 1),
                       (int)CVPixelBufferGetHeightOfPlane(pb, 0), secs > 0 ? (int64_t)(secs * 1e6) : 0);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (r < 0) g_err = 1; else g_frames++;
}

// The display went away, permission was revoked, ...: close the file properly.
- (void)stream:(SCStream *)s didStopWithError:(NSError *)e {
    NSLog(@"vein: capture stopped: %@", e);
    g_err = 1;
    int expect = ST_RECORDING;
    if (atomic_compare_exchange_strong(&g_state, &expect, ST_STOPPING)) {
        if (g_timer) dispatch_source_cancel(g_timer);
        dispatch_async(g_q, ^{ finish_on_queue(); });
    }
}
@end

// A recorded window can move: follow it so cursor samples stay window-relative.
static void follow_window(void) {
    CFArrayRef ids = CFArrayCreate(NULL, (const void **)(uintptr_t[]){g_window}, 1, NULL);
    CFArrayRef info = CGWindowListCreateDescriptionFromArray(ids);
    CFRelease(ids);
    if (info && CFArrayGetCount(info) > 0) {
        NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(info, 0);
        CGRect r;
        if (CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &r)) g_bounds = r;
    }
    if (info) CFRelease(info);
}

static void sample_cursor(void) {
    static int ticks;
    if (g_window && ++ticks % 12 == 0) follow_window();
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = CGEventGetLocation(e);
    CFRelease(e);
    double x = (p.x - g_bounds.origin.x) * g_scale, y = (p.y - g_bounds.origin.y) * g_scale, b = 0;
    if (CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft)) b += 1;
    if (CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonRight)) b += 2;
    if (x == g_last_x && y == g_last_y && b == g_last_b) return;
    if (atomic_load(&g_paused)) return;
    g_last_x = x;
    g_last_y = y;
    g_last_b = b;
    if (g_cur_len + 4 > g_cur_cap) {
        size_t cap = g_cur_cap ? g_cur_cap * 2 : 4096;
        double *n = realloc(g_cur, cap * sizeof *n);
        if (!n) return;
        g_cur = n;
        g_cur_cap = cap;
    }
    double *s = g_cur + g_cur_len;
    s[0] = rec_time(host_now());
    s[1] = x;
    s[2] = y;
    s[3] = b;
    g_cur_len += 4;
}

static void stop_now(void) {
    atomic_store(&g_state, ST_STOPPING);
    if (g_timer) dispatch_source_cancel(g_timer);
    [g_stream stopCaptureWithCompletionHandler:^(NSError *e) {
        // Queued behind every sample buffer already delivered.
        dispatch_async(g_q, ^{ finish_on_queue(); });
    }];
}

static SCDisplay *display_with(SCShareableContent *c, CGDirectDisplayID id) {
    for (SCDisplay *d in c.displays) if (d.displayID == id) return d;
    return nil;
}

static void begin(SCShareableContent *content) {
    if (!content || content.displays.count == 0) { atomic_store(&g_state, -3); return; }
    // Never record our own toolbar and overlays.
    SCRunningApplication *me = nil;
    for (SCRunningApplication *a in content.applications) if (a.processID == getpid()) me = a;

    SCContentFilter *filter = nil;
    if (g_window) {
        for (SCWindow *w in content.windows) if (w.windowID == g_window) filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:w];
        if (!filter) { atomic_store(&g_state, -4); return; }
        follow_window();
        g_display = CGMainDisplayID();
        uint32_t n = 0;
        CGGetDisplaysWithPoint(CGPointMake(CGRectGetMidX(g_bounds), CGRectGetMidY(g_bounds)), 1, &g_display, &n);
    } else {
        SCDisplay *d = display_with(content, g_display ? g_display : CGMainDisplayID());
        if (!d) d = content.displays[0];
        g_display = d.displayID;
        g_bounds = CGDisplayBounds(d.displayID);
        if (g_region.size.width >= 16 && g_region.size.height >= 16)
            g_bounds = CGRectIntersection(CGRectOffset(g_region, g_bounds.origin.x, g_bounds.origin.y), g_bounds);
        filter = me ? [[SCContentFilter alloc] initWithDisplay:d excludingApplications:@[me] exceptingWindows:@[]]
                    : [[SCContentFilter alloc] initWithDisplay:d excludingWindows:@[]];
    }
    // ponytail: the size is fixed at the start; a window resized while recording is scaled
    // into it. Restart the encoder on a size change if that looks bad.
    g_scale = filter.pointPixelScale > 0 ? filter.pointPixelScale : 1;
    CGSize pts = filter.contentRect.size;
    if (!g_window && g_region.size.width >= 16) pts = g_bounds.size;
    g_w = (int)lround(pts.width * g_scale) & ~1;
    g_h = (int)lround(pts.height * g_scale) & ~1;
    if (g_w < 2 || g_h < 2) { atomic_store(&g_state, -4); return; }

    // Both tracks always exist so either can be switched on mid-recording; a switched-off
    // track is silence.
    int r = vsrc_open(g_path, "hevc_videotoolbox", g_w, g_h, g_fps, g_kbps, VSRC_SYSTEM | VSRC_MIC);
    if (r < 0) { vsrc_close(); atomic_store(&g_state, r); return; }

    SCStreamConfiguration *cfg = [SCStreamConfiguration new];
    cfg.width = g_w;
    cfg.height = g_h;
    cfg.minimumFrameInterval = CMTimeMake(1, g_fps);
    cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    cfg.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
    cfg.showsCursor = NO;
    cfg.queueDepth = 6;
    cfg.capturesAudio = YES;
    cfg.excludesCurrentProcessAudio = YES;
    cfg.sampleRate = 48000;
    cfg.channelCount = 2;
    // The microphone is only opened while it's on (vein_rec_mute switches it), so the mic
    // indicator means it's really being recorded.
    cfg.captureMicrophone = !atomic_load(&g_mute[1]);
    if (!g_window && g_region.size.width >= 16) {
        CGRect db = CGDisplayBounds(g_display);
        cfg.sourceRect = CGRectOffset(g_bounds, -db.origin.x, -db.origin.y);
    }

    g_out = [VeinOut new];
    g_stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:g_out];
    BOOL ok = [g_stream addStreamOutput:g_out type:SCStreamOutputTypeScreen sampleHandlerQueue:g_q error:nil];
    ok = ok && [g_stream addStreamOutput:g_out type:SCStreamOutputTypeAudio sampleHandlerQueue:g_q error:nil];
    ok = ok && [g_stream addStreamOutput:g_out type:SCStreamOutputTypeMicrophone sampleHandlerQueue:g_q error:nil];
    if (!ok) { vsrc_close(); atomic_store(&g_state, -20); return; }
    g_t0 = host_now();
    g_paused_for = 0;
    atomic_store(&g_paused, 0);
    [g_stream startCaptureWithCompletionHandler:^(NSError *e) {
        if (e) {
            NSLog(@"vein: %@", e);
            dispatch_async(g_q, ^{ vsrc_close(); g_stream = nil; atomic_store(&g_state, -20); });
            return;
        }
        atomic_store(&g_state, ST_RECORDING);
        g_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_q);
        dispatch_source_set_timer(g_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 120, NSEC_PER_MSEC);
        dispatch_source_set_event_handler(g_timer, ^{ sample_cursor(); });
        dispatch_resume(g_timer);
        if (atomic_load(&g_stop_pending)) stop_now();
    }];
}

// Starts recording at native pixels, without the cursor (export draws it), into `path`:
// display `id` (`kind` 0; id 0 is the main display) or window `id` (`kind` 1), as listed by
// vein_rec_targets(). `audio`: which tracks start on, 1 system audio, 2 microphone
// (vein_rec_mute switches them later). Returns 0 once started in the background, -1 if a
// recording is already running, or -2 without Screen Recording permission (the prompt was
// shown). Later failures show up in vein_rec_state().
int32_t vein_rec_start(const uint8_t *path, uint64_t path_len, uint32_t fps, uint32_t kbps, uint32_t audio,
                       uint32_t kind, uint32_t id) {
    int s = atomic_load(&g_state);
    if (s == ST_STARTING || s == ST_RECORDING || s == ST_STOPPING) return -1;
    av_log_set_level(AV_LOG_ERROR);
    (void)NSApplication.sharedApplication;  // connects to the window server (window lookups need it)
    if (!CGPreflightScreenCaptureAccess()) { CGRequestScreenCaptureAccess(); return -2; }
    if (path_len == 0 || path_len >= sizeof g_path) return -13;
    memcpy(g_path, path, path_len);
    g_path[path_len] = 0;
    if (!g_q) g_q = dispatch_queue_create("vein.capture", DISPATCH_QUEUE_SERIAL);
    dispatch_sync(g_q, ^{
        g_cur_len = g_cur_read = 0;
        g_last_x = g_last_y = g_last_b = -1;
    });
    g_fps = (int)fps;
    g_kbps = (int)kbps;
    g_audio = (int)audio;
    atomic_store(&g_mute[0], !(audio & VSRC_SYSTEM));
    atomic_store(&g_mute[1], !(audio & VSRC_MIC));
    g_window = kind == 1 ? id : 0;
    if (kind != 2) g_region = CGRectZero;
    g_display = kind == 1 ? 0 : id;
    g_err = g_frames = 0;
    g_timer = nil;
    atomic_store(&g_stop_pending, 0);
    atomic_store(&g_state, ST_STARTING);
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent *c, NSError *e) { dispatch_async(g_q, ^{ begin(c); }); }];
    return 0;
}

// Switches a track on or off while recording (`kind` 0 system audio, 1 microphone). A
// switched-off microphone is closed, not just ignored. Before a recording, sets how it starts.
void vein_rec_mute(uint32_t kind, uint32_t off) {
    if (kind > 1) return;
    atomic_store(&g_mute[kind], off != 0);
    SCStream *st = g_stream;
    if (kind != 1 || !st || atomic_load(&g_state) != ST_RECORDING) return;
    SCStreamConfiguration *cfg = [SCStreamConfiguration new];
    cfg.width = g_w;
    cfg.height = g_h;
    cfg.minimumFrameInterval = CMTimeMake(1, g_fps);
    cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    cfg.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
    cfg.showsCursor = NO;
    cfg.queueDepth = 6;
    cfg.capturesAudio = YES;
    cfg.excludesCurrentProcessAudio = YES;
    cfg.sampleRate = 48000;
    cfg.channelCount = 2;
    cfg.captureMicrophone = !off;
    [st updateConfiguration:cfg completionHandler:^(NSError *e) { if (e) NSLog(@"vein: mic switch: %@", e); }];
}

static NSString *one_line(NSString *s) {
    NSMutableCharacterSet *cut = [NSCharacterSet.newlineCharacterSet mutableCopy];
    [cut addCharactersInString:@"\t"];
    return [[s componentsSeparatedByCharactersInSet:cut] componentsJoinedByString:@" "];
}

static NSArray *g_items;              // what vein_rec_targets listed, in order (SCDisplay / SCWindow)

// Lists what can be recorded into `out`, one per line: "D <id> <name>" for each display (the
// one with the mouse first) and "W <id> <app — title>" for each app window on screen. Returns
// the bytes written, or 0 when the list can't be read (no Screen Recording permission yet).
uint64_t vein_rec_targets(uint8_t *out, uint64_t cap) {
    __block SCShareableContent *got = nil;
    __block _Atomic int done = 0;
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent *c, NSError *e) { got = c; atomic_store(&done, 1); }];
    CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 5;
    while (!atomic_load(&done) && CFAbsoluteTimeGetCurrent() < end)
        if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true) == kCFRunLoopRunFinished) usleep(5000);
    if (!got) return 0;

    CGEventRef e = CGEventCreate(NULL);
    CGPoint mouse = CGEventGetLocation(e);
    CFRelease(e);
    NSMutableString *s = [NSMutableString string];
    NSMutableArray<SCDisplay *> *displays = [got.displays mutableCopy];
    [displays sortUsingComparator:^NSComparisonResult(SCDisplay *a, SCDisplay *b) {
        return (NSComparisonResult)(CGRectContainsPoint(b.frame, mouse) - CGRectContainsPoint(a.frame, mouse));
    }];
    for (SCDisplay *d in displays) {
        NSString *name = @"Display";
        for (NSScreen *sc in NSScreen.screens)
            if ([sc.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == d.displayID) name = sc.localizedName;
        // AppKit frame: x, y from the bottom-left of the main display.
        CGRect b = CGDisplayBounds(d.displayID);
        double main_h = CGDisplayBounds(CGMainDisplayID()).size.height;
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(d.displayID);
        size_t pw = m ? CGDisplayModeGetPixelWidth(m) : (size_t)b.size.width;
        size_t ph = m ? CGDisplayModeGetPixelHeight(m) : (size_t)b.size.height;
        if (m) CGDisplayModeRelease(m);
        [s appendFormat:@"D %u %@\t%zu %zu\t%g %g %g %g\n", d.displayID, one_line(name), pw, ph,
            b.origin.x, main_h - (b.origin.y + b.size.height), b.size.width, b.size.height];
    }
    NSMutableArray<SCWindow *> *wins = [NSMutableArray array];
    for (SCWindow *w in got.windows) {
        if (w.windowLayer != 0 || !w.onScreen || w.frame.size.width < 120 || w.frame.size.height < 80) continue;
        if (!w.owningApplication || w.owningApplication.processID == getpid()) continue;
        if (w.owningApplication.applicationName.length == 0) continue;
        [wins addObject:w];
    }
    [wins sortUsingComparator:^NSComparisonResult(SCWindow *a, SCWindow *b) {
        return [a.owningApplication.applicationName localizedCaseInsensitiveCompare:b.owningApplication.applicationName];
    }];
    for (SCWindow *w in wins) {
        NSString *bundle = [NSRunningApplication runningApplicationWithProcessIdentifier:w.owningApplication.processID].bundleURL.path ?: @"";
        [s appendFormat:@"W %u %@\t%@\t%@\n", w.windowID, one_line(w.owningApplication.applicationName),
            one_line(w.title ?: @""), bundle];
    }
    g_items = [displays arrayByAddingObjectsFromArray:wins];
    NSData *bytes = [s dataUsingEncoding:NSUTF8StringEncoding];
    uint64_t n = bytes.length < cap ? bytes.length : cap;
    memcpy(out, bytes.bytes, n);
    return n;
}

// Where overlays go while recording: out[0..3] the AppKit frame (x, y from the bottom-left of
// the main display, w, h in points) of the display being recorded, or holding the recorded
// window; out[4..5] the recording's top-left inside that display, in points (it moves with a
// recorded window).
void vein_rec_area(double *out, uint64_t cap) {
    if (cap < 6) return;
    CGDirectDisplayID id = g_display ? g_display : CGMainDisplayID();
    CGRect db = CGDisplayBounds(id);
    double main_h = CGDisplayBounds(CGMainDisplayID()).size.height;
    out[0] = db.origin.x;
    out[1] = main_h - (db.origin.y + db.size.height);
    out[2] = db.size.width;
    out[3] = db.size.height;
    BOOL part = g_window || g_region.size.width >= 16;
    out[4] = part ? g_bounds.origin.x - db.origin.x : 0;
    out[5] = part ? g_bounds.origin.y - db.origin.y : 0;
}

// Whether a key is held right now (macOS virtual key code); needs no permission.
uint32_t vein_key_down(uint32_t code) {
    return CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, (CGKeyCode)code) ? 1 : 0;
}

// This program's absolute path, for the login item; returns its length or 0.
uint64_t vein_exe_path(uint8_t *out, uint64_t cap) {
    char raw[PATH_MAX], real[PATH_MAX];
    uint32_t n = sizeof raw;
    if (_NSGetExecutablePath(raw, &n) != 0 || !realpath(raw, real)) return 0;
    size_t len = strlen(real);
    if (len > cap) return 0;
    memcpy(out, real, len);
    return len;
}

// Asks the recording to stop and close its file; vein_rec_state() reaches 4 (or an error).
int32_t vein_rec_stop(void) {
    int s = atomic_load(&g_state);
    if (s == ST_STARTING) { atomic_store(&g_stop_pending, 1); return 0; }
    if (s != ST_RECORDING) return -1;
    stop_now();
    return 0;
}

// 0 idle, 1 starting, 2 recording, 3 stopping, 4 done; or a negative error:
// -3 no display, -4 the window is gone, -1x the encoder or file, -20 capture, -5 the
// recording hit an error.
int32_t vein_rec_state(void) { return atomic_load(&g_state); }

int32_t vein_rec_frames(void) { return g_frames; }

void vein_rec_size(uint32_t *w, uint32_t *h) {
    *w = (uint32_t)g_w;
    *h = (uint32_t)g_h;
}

// Seconds since capture started, on the same clock as the video timestamps.
double vein_rec_now(void) { return rec_time(atomic_load(&g_paused) ? g_paused_at : host_now()); }

// Pauses (1) or resumes (0) the recording; the clock stands still while paused.
void vein_rec_pause(uint32_t on) {
    if (on && !atomic_load(&g_paused)) {
        g_paused_at = host_now();
        atomic_store(&g_paused, 1);
    } else if (!on && atomic_load(&g_paused)) {
        g_paused_for += host_now() - g_paused_at;
        atomic_store(&g_paused, 0);
    }
}

uint32_t vein_rec_paused(void) { return atomic_load(&g_paused) ? 1 : 0; }

// For the camera: its frames are retimed by the same amount.
double vein_rec_paused_for(void) { return g_paused_for; }

// Source pixels per screen point (2 on Retina). The drawn cursor is sized from it.
double vein_rec_scale(void) { return g_scale; }

// Moves cursor samples taken since the last call into `out` (t, x, y, buttons each; x and y in
// source pixels; buttons 1 left + 2 right). Returns how many samples it wrote.
uint64_t vein_rec_drain_cursor(double *out, uint64_t cap) {
    if (!g_q) return 0;
    __block uint64_t n = 0;
    dispatch_sync(g_q, ^{
        size_t avail = (g_cur_len - g_cur_read) / 4;
        n = avail < cap / 4 ? avail : cap / 4;
        memcpy(out, g_cur + g_cur_read, n * 4 * sizeof(double));
        g_cur_read += n * 4;
        if (g_cur_read == g_cur_len) g_cur_read = g_cur_len = 0;
    });
    return n;
}

// The main display's size in points, for overlays.
void vein_rec_screen_points(double *w, double *h) {
    CGRect b = CGDisplayBounds(CGMainDisplayID());
    *w = b.size.width;
    *h = b.size.height;
}

// Writes a local "YYYY-MM-DD HH.MM.SS" timestamp for file names; returns its length.
uint64_t vein_rec_stamp(uint8_t *out, uint64_t cap) {
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char buf[32];
    size_t n = strftime(buf, sizeof buf, "%Y-%m-%d %H.%M.%S", &tm);
    if (n > cap) n = cap;
    memcpy(out, buf, n);
    return n;
}

// Sleeps while running the main run loop (ScreenCaptureKit may complete on the main queue).
void vein_rec_sleep_ms(uint32_t ms) {
    CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + ms / 1000.0;
    while (CFAbsoluteTimeGetCurrent() < end)
        if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true) == kCFRunLoopRunFinished) usleep(10000);
}

// Opens a file with its default app, or with `reveal`, shows it selected in Finder.
void vein_open_path(const uint8_t *path, uint64_t len, uint32_t reveal) {
    NSString *p = [[NSString alloc] initWithBytes:path length:len encoding:NSUTF8StringEncoding];
    if (!p) return;
    NSURL *u = [NSURL fileURLWithPath:p];
    if (reveal) [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[u]];
    else [NSWorkspace.sharedWorkspace openURL:u];
}

// Puts the file on the clipboard, as Finder's Copy does: it pastes as the file into Messages,
// Slack, Mail and Finder. 1 on success.
uint32_t vein_copy_file(const uint8_t *path, uint64_t len) {
    NSString *p = [[NSString alloc] initWithBytes:path length:len encoding:NSUTF8StringEncoding];
    if (!p) return 0;
    NSPasteboard *pb = NSPasteboard.generalPasteboard;
    [pb clearContents];
    return [pb writeObjects:@[[NSURL fileURLWithPath:p]]] ? 1 : 0;
}

// The app's stderr goes to ~/Library/Logs/Vein/vein.log, so macOS framework chatter ("Audio
// interruption began", gesture timeouts) and our own messages stay out of the terminal.
void vein_log_to_file(void) {
    NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/Vein"];
    [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    const char *path = [[dir stringByAppendingPathComponent:@"vein.log"] fileSystemRepresentation];
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    dup2(fd, STDERR_FILENO);
    close(fd);
}


// Draws `img` into `out` as straight RGBA on an opaque dark backing (window shots have
// transparent corners), `w` x `h` pixels.
static void to_rgba(CGImageRef img, uint8_t *out, size_t w, size_t h) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(out, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!c) return;
    CGContextSetRGBFillColor(c, 24 / 255.0, 24 / 255.0, 27 / 255.0, 1);
    CGContextFillRect(c, CGRectMake(0, 0, w, h));
    CGContextSetInterpolationQuality(c, kCGInterpolationHigh);
    CGContextDrawImage(c, CGRectMake(0, 0, w, h), img);
    CGContextRelease(c);
}

// Screen shots of listed targets, taken in the background: index -> RGBA, width, height.
static NSMutableDictionary<NSNumber *, NSArray *> *g_shots;

// Starts a picture of item `i` of the last vein_rec_targets list, at most `maxw` pixels wide;
// vein_rec_shot collects it.
void vein_rec_shoot(uint32_t i, uint32_t maxw) {
    NSArray *items = g_items;
    if (i >= items.count || maxw < 16) return;
    if (!g_shots) g_shots = [NSMutableDictionary dictionary];
    id it = items[i];
    // This app's windows change (the Home window opens after the list is made): look them up
    // again, to leave them out.
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent *c, NSError *err) {
        NSMutableArray<SCWindow *> *mine = [NSMutableArray array];
        for (SCWindow *w in c.windows) if (w.owningApplication.processID == getpid()) [mine addObject:w];
        SCContentFilter *f;
        CGSize size;
        if ([it isKindOfClass:SCDisplay.class]) {
            SCDisplay *d = it;
            f = [[SCContentFilter alloc] initWithDisplay:d excludingWindows:mine];
            size = d.frame.size;
        } else {
            SCWindow *w = it;
            f = [[SCContentFilter alloc] initWithDesktopIndependentWindow:w];
            size = w.frame.size;
        }
        if (size.width < 1 || size.height < 1) {
            @synchronized (g_shots) { g_shots[@(i)] = @[[NSData data], @0, @0]; }
            return;
        }
        size_t w = maxw, h = (size_t)lround(maxw * size.height / size.width);
        if (h > maxw) { h = maxw; w = (size_t)lround(maxw * size.width / size.height); }
        SCStreamConfiguration *cfg = [SCStreamConfiguration new];
        cfg.width = w;
        cfg.height = h;
        cfg.showsCursor = NO;
        cfg.scalesToFit = YES;
        [SCScreenshotManager captureImageWithFilter:f configuration:cfg completionHandler:^(CGImageRef img, NSError *e) {
            NSMutableData *px = [NSMutableData dataWithLength:w * h * 4];
            if (img) to_rgba(img, px.mutableBytes, w, h);
            @synchronized (g_shots) { g_shots[@(i)] = img ? @[px, @(w), @(h)] : @[[NSData data], @0, @0]; }
        }];
    }];
}

// Copies a finished shot of item `i` into `out` (RGBA) and its size into dims[0..1]. Returns 1
// when it was ready (dims 0 if it failed), 0 while it's still being taken.
uint32_t vein_rec_shot(uint32_t i, uint8_t *out, uint64_t cap, uint32_t *dims, uint64_t dcap) {
    if (!g_shots || dcap < 2) return 0;
    NSArray *got;
    @synchronized (g_shots) { got = g_shots[@(i)]; [g_shots removeObjectForKey:@(i)]; }
    if (!got) return 0;
    NSData *px = got[0];
    dims[0] = dims[1] = 0;
    if (px.length == 0 || px.length > cap) return 1;
    memcpy(out, px.bytes, px.length);
    dims[0] = [got[1] unsignedIntValue];
    dims[1] = [got[2] unsignedIntValue];
    return 1;
}

// The next display recording covers only this part of the display (points from its top-left);
// start it with kind 2.
void vein_rec_region(double x, double y, double w, double h) { g_region = CGRectMake(x, y, w, h); }

// The default microphone's name, or 0 bytes when there's none.
uint64_t vein_mic_name(uint8_t *out, uint64_t cap) {
    AVCaptureDevice *d = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio];
    NSData *b = [d.localizedName dataUsingEncoding:NSUTF8StringEncoding];
    uint64_t n = b.length < cap ? b.length : cap;
    if (n) memcpy(out, b.bytes, n);
    return n;
}

// A frame from 1 s into the video at `path` (or its start), at most `maxw` pixels wide, as
// RGBA into `out`. info[0..2]: width, height, duration in seconds. Returns 1 on success.
uint32_t vein_media_thumb(const uint8_t *path, uint64_t len, uint32_t maxw, uint8_t *out, uint64_t cap, double *info, uint64_t icap) {
    if (icap < 3) return 0;
    info[0] = info[1] = info[2] = 0;
    NSString *p = [[NSString alloc] initWithBytes:path length:len encoding:NSUTF8StringEncoding];
    if (!p) return 0;
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:p] options:nil];
    info[2] = CMTimeGetSeconds(asset.duration);
    if (!(info[2] >= 0)) info[2] = 0;
    AVAssetImageGenerator *g = [AVAssetImageGenerator assetImageGeneratorWithAsset:asset];
    g.appliesPreferredTrackTransform = YES;
    g.maximumSize = CGSizeMake(maxw, maxw);
    __block CGImageRef img = NULL;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    CMTime at = CMTimeMakeWithSeconds(info[2] > 2 ? 1.0 : 0.0, 600);
    [g generateCGImageAsynchronouslyForTime:at completionHandler:^(CGImageRef im, CMTime t, NSError *e) {
        if (im) img = CGImageRetain(im);
        dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
    if (!img) return 0;
    size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    if (w * h * 4 > cap) { CGImageRelease(img); return 0; }
    to_rgba(img, out, w, h);
    CGImageRelease(img);
    info[0] = w;
    info[1] = h;
    return 1;
}

// The menu bar item: shows Vein and, while recording, a red dot and the time. Its menu sets an
// action that vein_menu_take hands to the app: 1 record/stop, 2 show/hide the toolbar, 3 open
// Vein, 4 quit.
static _Atomic int g_menu_act;
static NSStatusItem *g_status;
static int g_menu_rec = -1, g_menu_bar = -1;
static long g_menu_secs = -1;

@interface VeinMenu : NSObject
@end
@implementation VeinMenu
- (void)act:(NSMenuItem *)m { atomic_store(&g_menu_act, (int)m.tag); }
@end
static VeinMenu *g_menu_target;

static NSMenuItem *menu_item(NSString *title, int tag, NSString *symbol) {
    NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:title action:@selector(act:) keyEquivalent:@""];
    m.target = g_menu_target;
    m.tag = tag;
    if (symbol) m.image = [NSImage imageWithSystemSymbolName:symbol accessibilityDescription:nil];
    return m;
}

// Updates the menu bar item (made on first use). `record_hint`, `bar_hint`: the hotkeys, shown
// beside their items.
void vein_menu_update(uint32_t recording, double secs, uint32_t bar_shown, const uint8_t *record_hint, uint64_t rlen,
                      const uint8_t *bar_hint, uint64_t blen) {
    if (!g_status) {
        g_menu_target = [VeinMenu new];
        g_status = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
        g_status.button.imagePosition = NSImageLeading;
    }
    long whole = recording ? (long)secs : -1;
    if ((int)recording == g_menu_rec && whole == g_menu_secs && (int)bar_shown == g_menu_bar) return;
    BOOL rebuild = (int)recording != g_menu_rec || (int)bar_shown != g_menu_bar;
    g_menu_rec = (int)recording;
    g_menu_secs = whole;
    g_menu_bar = (int)bar_shown;
    NSStatusBarButton *b = g_status.button;
    if (recording) {
        NSImageSymbolConfiguration *red = [NSImageSymbolConfiguration configurationWithPaletteColors:@[NSColor.systemRedColor]];
        b.image = [[NSImage imageWithSystemSymbolName:@"record.circle.fill" accessibilityDescription:@"Recording"] imageWithSymbolConfiguration:red];
        b.image.template = NO;
        NSFont *mono = [NSFont monospacedDigitSystemFontOfSize:NSFont.systemFontSize weight:NSFontWeightMedium];
        b.attributedTitle = [[NSAttributedString alloc] initWithString:[NSString stringWithFormat:@" %ld:%02ld", whole / 60, whole % 60]
                                                            attributes:@{NSFontAttributeName: mono}];
    } else {
        NSImage *i = [NSImage imageWithSystemSymbolName:@"record.circle" accessibilityDescription:@"Vein"];
        i.template = YES;
        b.image = i;
        b.title = @"";
    }
    if (!rebuild) return;
    NSString *rh = [[NSString alloc] initWithBytes:record_hint length:rlen encoding:NSUTF8StringEncoding] ?: @"";
    NSString *bh = [[NSString alloc] initWithBytes:bar_hint length:blen encoding:NSUTF8StringEncoding] ?: @"";
    NSMenu *m = [NSMenu new];
    [m addItem:menu_item([NSString stringWithFormat:@"%@\t%@", recording ? @"Stop Recording" : @"Start Recording", rh], 1,
                         recording ? @"stop.circle" : @"record.circle")];
    [m addItem:menu_item([NSString stringWithFormat:@"%@\t%@", bar_shown ? @"Hide Toolbar" : @"Show Toolbar", bh], 2, @"menubar.dock.rectangle")];
    [m addItem:NSMenuItem.separatorItem];
    [m addItem:menu_item(@"Open Vein", 3, @"macwindow")];
    [m addItem:menu_item(@"Quit Vein", 4, @"power")];
    g_status.menu = m;
}

// The menu action chosen since the last call, or 0.
uint32_t vein_menu_take(void) { return (uint32_t)atomic_exchange(&g_menu_act, 0); }

// Setting a shortcut: while on, the next key pressed in this app is caught (and not passed on)
// for vein_key_captured.
static id g_key_mon;
static _Atomic int g_cap_code = -1;
static _Atomic unsigned g_cap_mods;

void vein_key_capture(uint32_t on) {
    atomic_store(&g_cap_code, -1);
    if (on && !g_key_mon) {
        g_key_mon = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^NSEvent *(NSEvent *e) {
            NSEventModifierFlags f = e.modifierFlags;
            unsigned m = (f & NSEventModifierFlagCommand ? 1 : 0) | (f & NSEventModifierFlagShift ? 2 : 0) |
                         (f & NSEventModifierFlagOption ? 4 : 0) | (f & NSEventModifierFlagControl ? 8 : 0);
            atomic_store(&g_cap_mods, m);
            atomic_store(&g_cap_code, e.keyCode);
            return nil;
        }];
    } else if (!on && g_key_mon) {
        [NSEvent removeMonitor:g_key_mon];
        g_key_mon = nil;
    }
}

// The key caught since the last call (a macOS key code), or -1. *mods: 1 ⌘, 2 ⇧, 4 ⌥, 8 ⌃.
int32_t vein_key_captured(uint32_t *mods) {
    int code = atomic_exchange(&g_cap_code, -1);
    if (code >= 0) *mods = atomic_load(&g_cap_mods);
    return code;
}

// -- The zoom lens on screen while recording ------------------------------------------------
// A click-through window showing the newest captured frame, cropped to the part the lens
// magnifies. The capture leaves out Vein's own windows, so the lens never sees itself, and the
// export draws its own lens: this one is only so you can see what you're zooming on.

#include <os/lock.h>

static NSPanel *g_lens_win;
static CALayer *g_lens_glass;
static CVPixelBufferRef g_lens_next;   // newest frame, from the capture queue
static CVPixelBufferRef g_lens_shown;  // the one on screen
static os_unfair_lock g_lens_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic int g_lens_on, g_lens_queued;
static double g_lens_src[3];           // the square it shows, in recording pixels: x, y, side
static const double LENS_PAD = 48;     // room round the glass for its shadow

static void lens_contents(void) {
    os_unfair_lock_lock(&g_lens_lock);
    CVPixelBufferRef pb = g_lens_next ? CVPixelBufferRetain(g_lens_next) : NULL;
    os_unfair_lock_unlock(&g_lens_lock);
    if (!pb || !g_lens_glass) { if (pb) CVPixelBufferRelease(pb); return; }
    double w = (double)CVPixelBufferGetWidth(pb), h = (double)CVPixelBufferGetHeight(pb);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    g_lens_glass.contents = (__bridge id)CVPixelBufferGetIOSurface(pb);
    // contentsRect runs up from the bottom of the picture, like the layer.
    g_lens_glass.contentsRect = CGRectMake(g_lens_src[0] / w, 1.0 - (g_lens_src[1] + g_lens_src[2]) / h, g_lens_src[2] / w, g_lens_src[2] / h);
    [CATransaction commit];
    if (g_lens_shown) CVPixelBufferRelease(g_lens_shown);
    g_lens_shown = pb;
}

// From the capture queue: keep the frame and, once at a time, show it on the main thread.
static void lens_frame(CVPixelBufferRef pb) {
    if (!atomic_load(&g_lens_on)) return;
    CVPixelBufferRetain(pb);
    os_unfair_lock_lock(&g_lens_lock);
    CVPixelBufferRef old = g_lens_next;
    g_lens_next = pb;
    os_unfair_lock_unlock(&g_lens_lock);
    if (old) CVPixelBufferRelease(old);
    if (atomic_exchange(&g_lens_queued, 1)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        atomic_store(&g_lens_queued, 0);
        if (atomic_load(&g_lens_on)) lens_contents();
    });
}

static void lens_hide(void) {
    atomic_store(&g_lens_on, 0);
    if (g_lens_win) [g_lens_win orderOut:nil];
    os_unfair_lock_lock(&g_lens_lock);
    CVPixelBufferRef old = g_lens_next;
    g_lens_next = NULL;
    os_unfair_lock_unlock(&g_lens_lock);
    if (old) CVPixelBufferRelease(old);
    if (g_lens_glass) g_lens_glass.contents = nil;
    if (g_lens_shown) { CVPixelBufferRelease(g_lens_shown); g_lens_shown = NULL; }
}

// Shows (on) or hides the lens. x, y, side: where it goes, in screen points (AppKit's, y up);
// round its corner radius; alpha how solid; sx, sy, sside the square of the recording it shows
// (recording pixels); then its border and shadow. 1 when it's shown.
uint32_t vein_rec_lens(uint32_t on, double x, double y, double side, double round, double alpha,
                       double sx, double sy, double sside, double border, uint32_t rgb,
                       double shadow, double shadow_alpha, double shadow_dy) {
    if (![NSThread isMainThread]) return 0;
    if (!on) { if (atomic_load(&g_lens_on) || g_lens_win.visible) lens_hide(); return 0; }
    if (!g_lens_win) {
        g_lens_win = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 10, 10)
                                                styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                  backing:NSBackingStoreBuffered defer:NO];
        g_lens_win.opaque = NO;
        g_lens_win.backgroundColor = NSColor.clearColor;
        g_lens_win.hasShadow = NO;
        g_lens_win.ignoresMouseEvents = YES;
        g_lens_win.level = NSStatusWindowLevel;
        g_lens_win.hidesOnDeactivate = NO;
        g_lens_win.animationBehavior = NSWindowAnimationBehaviorNone;
        g_lens_win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
                                        NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
        NSView *v = g_lens_win.contentView;
        v.wantsLayer = YES;
        g_lens_glass = [CALayer layer];
        g_lens_glass.masksToBounds = YES;
        g_lens_glass.contentsGravity = kCAGravityResize;
        g_lens_glass.backgroundColor = NSColor.blackColor.CGColor;
        [v.layer addSublayer:g_lens_glass];
    }
    g_lens_src[0] = sx; g_lens_src[1] = sy; g_lens_src[2] = sside;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [g_lens_win setFrame:NSMakeRect(x - LENS_PAD, y - LENS_PAD, side + 2 * LENS_PAD, side + 2 * LENS_PAD) display:NO];
    CALayer *root = g_lens_win.contentView.layer;
    g_lens_glass.frame = CGRectMake(LENS_PAD, LENS_PAD, side, side);
    g_lens_glass.cornerRadius = round;
    g_lens_glass.borderWidth = border;
    g_lens_glass.borderColor = CGColorCreateSRGB(((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0, 1.0);
    CGPathRef path = CGPathCreateWithRoundedRect(g_lens_glass.frame, round, round, NULL);
    root.shadowPath = path;
    CGPathRelease(path);
    root.shadowColor = NSColor.blackColor.CGColor;
    root.shadowOpacity = (float)shadow_alpha;
    root.shadowRadius = shadow / 2;
    root.shadowOffset = CGSizeMake(0, -shadow_dy);
    [CATransaction commit];
    g_lens_win.alphaValue = alpha;
    if (!atomic_exchange(&g_lens_on, 1)) {
        lens_contents();
        [g_lens_win orderFrontRegardless];
    } else if (!g_lens_win.visible) {
        [g_lens_win orderFrontRegardless];
    }
    return 1;
}
