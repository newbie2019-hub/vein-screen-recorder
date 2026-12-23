// The camera on macOS:
// - capture (AVFoundation) into DIR/camera.mp4 (H.264), timed on the host clock like the
//   screen recording, so the two line up;
// - the live bubble: a floating panel showing the camera. Drag it to move it; drag its edge,
//   scroll or pinch to resize it; S/M/L buttons show on hover. Every change of its frame is
//   logged with its time, so the export can replay where it was;
// - reading camera.mp4 back at export (FFmpeg, with its own decoder).
// The bubble and the capture session belong to the main thread; frames and the file writer to
// the `vein.camera` queue.
#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <QuartzCore/QuartzCore.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

double vein_rec_now(void);  // capture_mac.m: seconds since the screen recording started
uint32_t vein_rec_paused(void);
double vein_rec_paused_for(void);
static double g_offset;  // vein_cam_offset, worked out at the file's first frame

static double host_now(void) { return CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())); }

static NSString *text(const uint8_t *s, uint64_t n) {
    NSString *t = n ? [[NSString alloc] initWithBytes:s length:n encoding:NSUTF8StringEncoding] : nil;
    return t ?: @"";
}

// ---- The bubble's state (its code is further down) ----

@interface VeinBubble : NSPanel
@end
@interface VeinBubbleView : NSView
@end

enum { PRESETS = 3, LOG = 6 };
static const double PRESET[PRESETS] = {0.16, 0.22, 0.30};  // S, M, L: height / screen height
static const double CELL_W = 26, CELL_H = 22, EDGE = 14, MIN_H = 72;

static VeinBubble *g_panel;
static VeinBubbleView *g_view;
static AVCaptureVideoPreviewLayer *g_preview;
static CALayer *g_pill, *g_cells[PRESETS];
static int g_shown, g_mirror = 1;
static double g_round = 0.5, g_border = 0.012;  // corner radius and border width / height
static uint32_t g_rgb = 0xFFFFFF;
static NSTimer *g_anim;
static double *g_log;                // samples: host time, x, y, w, h, shown
static size_t g_log_len, g_log_cap, g_log_read;
static int g_logging;                // frames are being logged: a recording is on
static void bubble_attach(void);
static void log_frame(void);

// ---- Capture ----

@interface VeinCam : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property AVCaptureSession *session;  // set before it runs; frames are timed on its clock
@end

static AVCaptureSession *g_session;
static NSString *g_device;           // what the session was opened with
static int g_open;                   // the camera is wanted (it may still be waiting for permission)
static VeinCam *g_delegate;
static dispatch_queue_t g_q;         // frames and the file writer
static dispatch_queue_t g_ctl;       // starting and stopping the session (both block)
static NSString *g_path;             // where frames go (g_q)
static AVAssetWriter *g_writer;      // (g_q)
static AVAssetWriterInput *g_input;  // (g_q)
static double g_first = -1;          // host-clock seconds of the first frame in the file
static int g_frames;
enum { WARMUP = 15, MAX_H = 720 };

// Whether a frame is black all over: 64 points of it are no brighter than the faint noise of
// a camera that's starting (26 of 255 on a MacBook Air; its darkest real picture had 35).
static BOOL is_black(CVImageBufferRef img) {
    CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(img, 0);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
    size_t w = CVPixelBufferGetWidthOfPlane(img, 0), h = CVPixelBufferGetHeightOfPlane(img, 0);
    size_t dx = w / 8 ? w / 8 : 1, dy = h / 8 ? h / 8 : 1;
    BOOL black = YES;
    for (size_t r = dy / 2; y && black && r < h; r += dy)
        for (size_t c = dx / 2; c < w; c += dx) if (y[r * stride + c] > 32) { black = NO; break; }
    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    return black;
}

@implementation VeinCam {
    int _warm;  // black frames left out since this camera started
}
- (void)captureOutput:(AVCaptureOutput *)o didOutputSampleBuffer:(CMSampleBufferRef)sb fromConnection:(AVCaptureConnection *)c {
    CVImageBufferRef img = CMSampleBufferGetImageBuffer(sb);
    if (!img) return;
    // A camera's first few frames after it starts are black. They're left out of the file, for
    // WARMUP frames at most in case the lens is covered.
    if (_warm < WARMUP && is_black(img)) { _warm++; return; }
    _warm = WARMUP;
    if (!g_path || vein_rec_paused()) return;
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
    // After a pause, later frames move back by the paused time, so the file has no gap.
    double gap = vein_rec_paused_for();
    CMSampleBufferRef shifted = NULL;
    if (gap > 0 && g_writer) {
        CMSampleTimingInfo ti = { .duration = CMSampleBufferGetDuration(sb), .decodeTimeStamp = kCMTimeInvalid,
                                  .presentationTimeStamp = CMTimeSubtract(pts, CMTimeMakeWithSeconds(gap, 1000000)) };
        if (CMSampleBufferCreateCopyWithNewTiming(NULL, sb, 1, &ti, &shifted) == noErr) sb = shifted;
    }
    if (!g_writer) {
        // The file starts with the first frame after vein_cam_record(): that frame's shape, no
        // more than MAX_H high (the session's preset doesn't make every camera deliver that).
        size_t h = CVPixelBufferGetHeight(img), w = CVPixelBufferGetWidth(img);
        if (h > MAX_H) { w = (w * MAX_H / h) & ~(size_t)1; h = MAX_H; }
        NSError *err = nil;
        AVAssetWriter *wr = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:g_path] fileType:AVFileTypeMPEG4 error:&err];
        AVAssetWriterInput *in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
            AVVideoCodecKey: AVVideoCodecTypeH264,
            AVVideoWidthKey: @(w),
            AVVideoHeightKey: @(h),
            // The export composites in BT.709, whatever the camera delivers.
            AVVideoColorPropertiesKey: @{
                AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2,
                AVVideoTransferFunctionKey: AVVideoTransferFunction_ITU_R_709_2,
                AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2,
            },
            AVVideoCompressionPropertiesKey: @{
                AVVideoAverageBitRateKey: @(w * h * 6),
                AVVideoMaxKeyFrameIntervalKey: @60,
                AVVideoAllowFrameReorderingKey: @NO,
            },
        }];
        in.expectsMediaDataInRealTime = YES;
        if (!wr || ![wr canAddInput:in]) { NSLog(@"vein: camera file: %@", err); g_path = nil; return; }
        [wr addInput:in];
        if (![wr startWriting]) { NSLog(@"vein: camera file: %@", wr.error); g_path = nil; return; }
        [wr startSessionAtSourceTime:pts];
        g_writer = wr;
        g_input = in;
        CMClockRef clock = self.session.synchronizationClock;
        CMClockRef host = CMClockGetHostTimeClock();
        g_first = CMTimeGetSeconds(clock ? CMSyncConvertTime(pts, clock, host) : pts);
        g_offset = g_first - (host_now() - vein_rec_now());
    }
    if (g_input.readyForMoreMediaData && [g_input appendSampleBuffer:sb]) g_frames++;
    if (shifted) CFRelease(shifted);
}
@end

static void queues(void) {
    if (g_q) return;
    g_q = dispatch_queue_create("vein.camera", DISPATCH_QUEUE_SERIAL);
    g_ctl = dispatch_queue_create("vein.camera.control", DISPATCH_QUEUE_SERIAL);
}

static NSArray<AVCaptureDevice *> *cameras(void) {
    return [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeExternal, AVCaptureDeviceTypeContinuityCamera]
                              mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified].devices;
}

// The camera with this id, or else with this in its name; the default one for "".
static AVCaptureDevice *find_camera(NSString *want) {
    if (want.length) {
        for (AVCaptureDevice *d in cameras()) if ([d.uniqueID isEqualToString:want]) return d;
        for (AVCaptureDevice *d in cameras()) if ([d.localizedName localizedCaseInsensitiveContainsString:want]) return d;
    }
    return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
}

static int start_session(void) {
    AVCaptureDevice *dev = find_camera(g_device);
    if (!dev) return -1;
    NSError *err = nil;
    AVCaptureDeviceInput *in = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
    if (!in) { NSLog(@"vein: camera: %@", err); return -3; }
    AVCaptureSession *s = [AVCaptureSession new];
    AVCaptureVideoDataOutput *out = [AVCaptureVideoDataOutput new];
    out.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    out.alwaysDiscardsLateVideoFrames = YES;
    g_delegate = [VeinCam new];  // the output doesn't keep it alive
    g_delegate.session = s;
    [out setSampleBufferDelegate:g_delegate queue:g_q];
    if (![s canAddInput:in] || ![s canAddOutput:out]) return -3;
    [s addInput:in];
    [s addOutput:out];
    // ponytail: 720p at the camera's own frame rate (30 on every Mac camera so far); add a
    // resolution option (here and MAX_H) if someone wants the bubble full screen.
    if ([s canSetSessionPreset:AVCaptureSessionPreset1280x720]) s.sessionPreset = AVCaptureSessionPreset1280x720;
    g_session = s;
    bubble_attach();
    dispatch_async(g_ctl, ^{ [s startRunning]; });
    return 0;
}

// 1 when there's a camera to use.
uint32_t vein_cam_available(void) {
    return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo] ? 1 : 0;
}

// Camera permission: 1 allowed, 0 not asked yet, -1 refused (System Settings › Privacy &
// Security › Camera changes it).
int32_t vein_cam_access(void) {
    AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    return st == AVAuthorizationStatusAuthorized ? 1 : st == AVAuthorizationStatusNotDetermined ? 0 : -1;
}

// Lists the cameras into `out`, one "id<TAB>name" per line; returns the bytes written.
uint64_t vein_cam_devices(uint8_t *out, uint64_t cap) {
    NSMutableString *s = [NSMutableString string];
    for (AVCaptureDevice *d in cameras()) [s appendFormat:@"%@\t%@\n", d.uniqueID, d.localizedName];
    NSData *bytes = [s dataUsingEncoding:NSUTF8StringEncoding];
    uint64_t n = bytes.length < cap ? bytes.length : cap;
    memcpy(out, bytes.bytes, n);
    return n;
}

// Turns the camera on: `device` is an id from vein_cam_devices(), part of a camera's name, or
// empty for the default camera. The first time, macOS asks for permission and the camera
// starts once it's given. Returns 0, -1 when there's no such camera, -2 when permission was
// refused, -3 when the camera can't be used.
int32_t vein_cam_open(const uint8_t *device, uint64_t n) {
    NSString *want = text(device, n);
    if (g_session && [g_device isEqualToString:want]) { g_open = 1; return 0; }
    AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (st == AVAuthorizationStatusDenied || st == AVAuthorizationStatusRestricted) return -2;
    queues();
    AVCaptureSession *old = g_session;
    g_session = nil;
    if (old) dispatch_async(g_ctl, ^{ [old stopRunning]; });
    g_device = want;
    g_open = 1;
    if (st == AVAuthorizationStatusNotDetermined) {
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL ok) {
            if (ok) dispatch_async(dispatch_get_main_queue(), ^{ if (g_open && !g_session) start_session(); });
        }];
        return 0;
    }
    return start_session();
}

// From the next frame on, the camera is written to `path` (an .mp4). Returns 0, also when it
// is already being written.
int32_t vein_cam_record(const uint8_t *path, uint64_t n) {
    NSString *p = text(path, n);
    if (!p.length) return -1;
    queues();
    dispatch_sync(g_q, ^{
        if (g_path) return;
        [NSFileManager.defaultManager removeItemAtPath:p error:nil];
        g_first = -1;
        g_frames = 0;
        g_path = p;
    });
    g_logging = 1;
    log_frame();
    return 0;
}

// Ends a recording: closes the camera file and takes the bubble away. Returns the frames
// written, or -1 when the file couldn't be finished.
int32_t vein_cam_finish(void) {
    g_logging = 0;
    // At once, not faded: the app goes straight into scanning and exporting, which leaves no
    // time for AppKit's animations, and a half-faded bubble would sit there until it's done.
    g_shown = 0;
    [g_anim invalidate];
    g_anim = nil;
    [g_panel orderOut:nil];
    if (!g_q) return 0;
    __block AVAssetWriter *w = nil;
    __block AVAssetWriterInput *in = nil;
    dispatch_sync(g_q, ^{
        w = g_writer;
        in = g_input;
        g_writer = nil;
        g_input = nil;
        g_path = nil;
    });
    if (!w) return 0;
    [in markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [w finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    if (w.status != AVAssetWriterStatusCompleted) { NSLog(@"vein: camera file: %@", w.error); return -1; }
    return g_frames;
}

// Seconds into the screen recording at which the camera file's first frame was taken
// (negative when the camera was already running as the recording started); 0 with no frames.
double vein_cam_offset(void) {
    return g_first < 0 ? 0 : g_offset;
}

// ---- The bubble ----

static void log_frame(void) {
    if (!g_logging || !g_panel || vein_rec_paused()) return;
    if (g_log_len + LOG > g_log_cap) {
        size_t cap = g_log_cap ? g_log_cap * 2 : 1024 * LOG;
        double *n = realloc(g_log, cap * sizeof *n);
        if (!n) return;
        g_log = n;
        g_log_cap = cap;
    }
    NSRect f = g_panel.frame;
    double *s = g_log + g_log_len;
    s[0] = vein_rec_now();  // recording time now, so a later pause doesn't move it
    s[1] = f.origin.x;
    s[2] = f.origin.y;
    s[3] = f.size.width;
    s[4] = f.size.height;
    s[5] = g_shown;
    g_log_len += LOG;
}

static void set_frame(NSRect r) {
    [g_panel setFrame:r display:YES];
    log_frame();
}

// The same shape `k` times the size, around its centre, kept between a usable minimum and
// most of its screen.
static NSRect scaled(NSRect f, double k) {
    double max_h = (g_panel.screen ?: NSScreen.mainScreen).frame.size.height * 0.9;
    double h = fmin(fmax(f.size.height * k, MIN_H), max_h), w = h * f.size.width / f.size.height;
    return NSMakeRect(NSMidX(f) - w / 2, NSMidY(f) - h / 2, w, h);
}

// Glides the bubble to `to` with a little overshoot. Each step is logged, so the video
// shows the same motion.
static void glide(NSRect to) {
    [g_anim invalidate];
    NSRect from = g_panel.frame;
    double t0 = host_now();
    g_anim = [NSTimer timerWithTimeInterval:1.0 / 120 repeats:YES block:^(NSTimer *t) {
        double k = fmin((host_now() - t0) / 0.3, 1), q = k - 1;
        double e = 1 + 1.8 * q * q * q + 0.8 * q * q;  // ease out, 2% past the end and back
        set_frame(NSMakeRect(from.origin.x + (to.origin.x - from.origin.x) * e, from.origin.y + (to.origin.y - from.origin.y) * e,
                             from.size.width + (to.size.width - from.size.width) * e, from.size.height + (to.size.height - from.size.height) * e));
        if (k >= 1) { [t invalidate]; g_anim = nil; }
    }];
    [NSRunLoop.mainRunLoop addTimer:g_anim forMode:NSRunLoopCommonModes];
}

static void restyle(void) {
    if (!g_view) return;
    double h = g_view.bounds.size.height, w = g_view.bounds.size.width;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];  // follow the frame exactly while it's dragged
    CALayer *root = g_view.layer;
    root.cornerRadius = fmin(g_round * h, fmin(w, h) / 2);
    root.borderWidth = g_border * h;
    root.borderColor = [NSColor colorWithSRGBRed:((g_rgb >> 16) & 255) / 255.0 green:((g_rgb >> 8) & 255) / 255.0
                                            blue:(g_rgb & 255) / 255.0 alpha:1].CGColor;
    g_preview.frame = root.bounds;
    g_pill.frame = CGRectMake((w - PRESETS * CELL_W) / 2, h * 0.1, PRESETS * CELL_W, CELL_H);
    [CATransaction commit];
    if (g_preview.connection.supportsVideoMirroring) {
        g_preview.connection.automaticallyAdjustsVideoMirroring = NO;
        g_preview.connection.videoMirrored = g_mirror;
    }
    [g_panel invalidateShadow];
}

// Shows the running camera in the bubble.
static void bubble_attach(void) {
    if (!g_view) return;
    [g_preview removeFromSuperlayer];
    g_preview = nil;
    if (g_session) {
        g_preview = [AVCaptureVideoPreviewLayer layerWithSession:g_session];
        g_preview.videoGravity = AVLayerVideoGravityResizeAspectFill;
        [g_view.layer insertSublayer:g_preview atIndex:0];
    }
    restyle();
}

@implementation VeinBubble
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@implementation VeinBubbleView {
    NSPoint _from;      // where the drag started, on screen
    NSRect _frame;      // the bubble then
    BOOL _resizing;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)e { return YES; }
- (void)setFrameSize:(NSSize)s { [super setFrameSize:s]; restyle(); }

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea *a in self.trackingAreas.copy) [self removeTrackingArea:a];
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:NSZeroRect
        options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect
          owner:self userInfo:nil]];
}

// The size button under `p`, or -1.
- (int)presetAt:(NSPoint)p {
    CGRect r = g_pill.frame;
    if (g_pill.opacity == 0 || !CGRectContainsPoint(r, p)) return -1;
    int i = (int)((p.x - r.origin.x) / CELL_W);
    return i < 0 ? 0 : i >= PRESETS ? PRESETS - 1 : i;
}

// Within EDGE points of the shape's outline: dragging from there resizes.
- (BOOL)onEdge:(NSPoint)p {
    double hw = self.bounds.size.width / 2, hh = self.bounds.size.height / 2, r = self.layer.cornerRadius;
    double qx = fabs(p.x - hw) - (hw - r), qy = fabs(p.y - hh) - (hh - r);
    double d = hypot(fmax(qx, 0), fmax(qy, 0)) + fmin(fmax(qx, qy), 0) - r;
    return d > -EDGE;
}

- (void)hover:(NSEvent *)e {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    int at = [self presetAt:p];
    for (int i = 0; i < PRESETS; i++) g_cells[i].backgroundColor = i == at ? [NSColor colorWithWhite:1 alpha:0.25].CGColor : nil;
    if (at >= 0) { [NSCursor.pointingHandCursor set]; return; }
    if (![self onEdge:p]) { [NSCursor.openHandCursor set]; return; }
    // A resize arrow pointing away from the centre.
    double a = atan2(p.y - self.bounds.size.height / 2, p.x - self.bounds.size.width / 2);
    static const NSCursorFrameResizePosition around[8] = {
        NSCursorFrameResizePositionRight, NSCursorFrameResizePositionTopRight, NSCursorFrameResizePositionTop,
        NSCursorFrameResizePositionTopLeft, NSCursorFrameResizePositionLeft, NSCursorFrameResizePositionBottomLeft,
        NSCursorFrameResizePositionBottom, NSCursorFrameResizePositionBottomRight,
    };
    int octant = (int)lround(a / (M_PI / 4));
    [[NSCursor frameResizeCursorFromPosition:around[(octant + 8) % 8] inDirections:NSCursorFrameResizeDirectionsAll] set];
}

- (void)mouseEntered:(NSEvent *)e { g_pill.opacity = 1; [self hover:e]; }
- (void)mouseMoved:(NSEvent *)e { [self hover:e]; }
- (void)mouseExited:(NSEvent *)e {
    g_pill.opacity = 0;
    for (int i = 0; i < PRESETS; i++) g_cells[i].backgroundColor = nil;
    [NSCursor.arrowCursor set];
}

- (void)mouseDown:(NSEvent *)e {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    int at = [self presetAt:p];
    _from = NSEvent.mouseLocation;
    _frame = g_panel.frame;
    _resizing = NO;
    if (at >= 0) {
        double screen_h = (g_panel.screen ?: NSScreen.mainScreen).frame.size.height;
        glide(scaled(_frame, PRESET[at] * screen_h / _frame.size.height));
        _frame = NSZeroRect;  // a click, not a drag
        return;
    }
    [g_anim invalidate];
    g_anim = nil;
    _resizing = [self onEdge:p];
    if (!_resizing) [NSCursor.closedHandCursor set];
}

- (void)mouseDragged:(NSEvent *)e {
    if (_frame.size.height == 0) return;
    NSPoint m = NSEvent.mouseLocation;
    if (_resizing) {
        // The edge follows the mouse: the size grows with its distance from the centre.
        double cx = NSMidX(_frame), cy = NSMidY(_frame);
        double was = hypot(_from.x - cx, _from.y - cy), now = hypot(m.x - cx, m.y - cy);
        set_frame(scaled(_frame, was > 1 ? now / was : 1));
    } else {
        set_frame(NSOffsetRect(_frame, m.x - _from.x, m.y - _from.y));
    }
}

- (void)mouseUp:(NSEvent *)e { [self hover:e]; }

- (void)scrollWheel:(NSEvent *)e {
    double d = e.hasPreciseScrollingDeltas ? e.scrollingDeltaY * 0.004 : e.scrollingDeltaY * 0.04;
    if (d != 0) set_frame(scaled(g_panel.frame, exp(d)));
}

- (void)magnifyWithEvent:(NSEvent *)e { set_frame(scaled(g_panel.frame, 1 + e.magnification)); }
@end

static void make_bubble(void) {
    if (g_panel) return;
    (void)NSApplication.sharedApplication;
    NSRect r = NSMakeRect(0, 0, 200, 200);
    g_panel = [[VeinBubble alloc] initWithContentRect:r styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                              backing:NSBackingStoreBuffered defer:NO];
    g_panel.opaque = NO;
    g_panel.backgroundColor = NSColor.clearColor;
    g_panel.hasShadow = YES;
    // Not in the screen recording: the export draws the bubble itself, from the camera's file.
    g_panel.sharingType = NSWindowSharingNone;
    g_panel.level = NSStatusWindowLevel;  // over the drawing layer, so it can still be moved
    g_panel.hidesOnDeactivate = NO;
    g_panel.releasedWhenClosed = NO;
    g_panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
    g_view = [[VeinBubbleView alloc] initWithFrame:r];
    g_view.wantsLayer = YES;
    g_view.layer.masksToBounds = YES;
    g_view.layer.backgroundColor = [NSColor colorWithWhite:0.11 alpha:1].CGColor;  // until the camera's first frame
    g_pill = [CALayer layer];
    g_pill.backgroundColor = [NSColor colorWithWhite:0 alpha:0.55].CGColor;
    g_pill.cornerRadius = CELL_H / 2;
    g_pill.masksToBounds = YES;
    g_pill.opacity = 0;
    for (int i = 0; i < PRESETS; i++) {
        CATextLayer *t = [CATextLayer layer];
        t.string = @[@"S", @"M", @"L"][i];
        t.font = (__bridge CFTypeRef)[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold];
        t.fontSize = 12;
        t.alignmentMode = kCAAlignmentCenter;
        t.foregroundColor = NSColor.whiteColor.CGColor;
        t.contentsScale = 2;
        t.frame = CGRectMake(i * CELL_W, -3, CELL_W, CELL_H);
        g_cells[i] = [CALayer layer];
        g_cells[i].frame = CGRectMake(i * CELL_W, 0, CELL_W, CELL_H);
        [g_pill addSublayer:g_cells[i]];
        [g_pill addSublayer:t];
    }
    [g_view.layer addSublayer:g_pill];
    g_panel.contentView = g_view;
    bubble_attach();
}

// How the bubble looks: `round` is its corner radius and `border` its border width, both as a
// fraction of its height (0.5 makes a circle); `rgb` is the border colour.
void vein_cam_style(double round, uint32_t mirror, uint32_t rgb, double border) {
    g_round = round;
    g_mirror = mirror != 0;
    g_rgb = rgb;
    g_border = border;
    restyle();
}

// Puts the bubble at this frame (points, from the bottom-left of the main display): it fades
// in there, or glides there when it's already on screen.
void vein_cam_show(double x, double y, double w, double h) {
    make_bubble();
    NSRect r = NSMakeRect(x, y, w, h);
    if (g_shown) { glide(r); return; }
    g_shown = 1;
    g_panel.alphaValue = 0;
    set_frame(r);
    [g_panel orderFrontRegardless];
    g_panel.animator.alphaValue = 1;
}

static void hide_bubble(void) {
    if (!g_shown) return;
    [g_anim invalidate];
    g_anim = nil;
    g_shown = 0;
    log_frame();
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *c) { g_panel.animator.alphaValue = 0; }
                        completionHandler:^{ if (!g_shown) [g_panel orderOut:nil]; }];
}

// The bubble's frame (x, y, w, h as in vein_cam_show) into `out`: where it is, or was when it
// was last on screen (all 0 before the first time). Returns 1 while it's on screen.
uint32_t vein_cam_frame(double *out, uint64_t cap) {
    if (cap < 4) return 0;
    NSRect f = g_panel ? g_panel.frame : NSZeroRect;
    out[0] = f.origin.x;
    out[1] = f.origin.y;
    out[2] = g_panel ? f.size.width : 0;
    out[3] = g_panel ? f.size.height : 0;
    return g_shown ? 1 : 0;
}

// Moves the bubble's logged frames into `out`, 6 numbers each: the time in seconds since the
// screen recording started, x, y, w, h (as in vein_cam_show) and 1 when it was on screen.
// Logging runs from vein_cam_record() to vein_cam_finish(). Returns how many it wrote.
uint64_t vein_cam_drain(double *out, uint64_t cap) {
    uint64_t n = 0;
    for (; n < cap / LOG && g_log_read < g_log_len; n++, g_log_read += LOG) {
        memcpy(out + n * LOG, g_log + g_log_read, LOG * sizeof *out);
    }
    if (g_log_read == g_log_len) g_log_read = g_log_len = 0;
    return n;
}

// Turns the camera off and takes the bubble away. A file being written stays open (frames
// simply stop) until vein_cam_finish().
void vein_cam_close(void) {
    g_open = 0;
    hide_bubble();
    AVCaptureSession *s = g_session;
    g_session = nil;
    bubble_attach();
    if (s) dispatch_async(g_ctl, ^{ [s stopRunning]; });
}

// ---- Reading camera.mp4 at export ----
// ponytail: plain FFmpeg, so it moves to a shared C file as it is when another OS gets a camera.

static AVFormatContext *p_fmt;
static AVCodecContext *p_dec;
static int p_idx;
static AVFrame *p_cur, *p_nxt;  // the frame showing now, and the one decoded ahead
static int p_have;
static int64_t p_cur_us;        // the showing frame's time
static int64_t p_since_us;      // when the unbroken run of frames it belongs to began
static int64_t p_nxt_us;        // -1 end of file, -2 error, INT64_MIN not decoded yet
static int64_t p_base;          // the first frame's timestamp: frames are timed from it
enum { PLAY_GAP = 600000 };     // microseconds without a frame: the camera was off
static AVPacket *p_pkt;
static struct SwsContext *p_sws;

static void play_close(void) {
    avcodec_free_context(&p_dec);
    avformat_close_input(&p_fmt);
    av_frame_free(&p_cur);
    av_frame_free(&p_nxt);
    av_packet_free(&p_pkt);
    sws_freeContext(p_sws);
    p_sws = NULL;
    p_have = 0;
}

// Opens a camera file and writes its frame size. Returns 0 or a negative error.
int32_t vein_cam_play_open(const uint8_t *path, uint64_t n, uint32_t *w, uint32_t *h) {
    play_close();
    char p[4096];
    if (n == 0 || n >= sizeof p) return -1;
    memcpy(p, path, n);
    p[n] = 0;
    av_log_set_level(AV_LOG_ERROR);
    const AVCodec *c = NULL;
    if (avformat_open_input(&p_fmt, p, NULL, NULL) < 0) return -2;
    if (avformat_find_stream_info(p_fmt, NULL) < 0 ||
        (p_idx = av_find_best_stream(p_fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &c, 0)) < 0 || !c) {
        play_close();
        return -3;
    }
    p_dec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(p_dec, p_fmt->streams[p_idx]->codecpar);
    p_dec->thread_count = 0;
    if (avcodec_open2(p_dec, c, NULL) < 0) { play_close(); return -4; }
    p_cur = av_frame_alloc();
    p_nxt = av_frame_alloc();
    p_pkt = av_packet_alloc();
    p_nxt_us = INT64_MIN;
    p_base = INT64_MIN;
    p_cur_us = p_since_us = 0;
    *w = (uint32_t)p_dec->width;
    *h = (uint32_t)p_dec->height;
    return 0;
}

// Decodes the next frame into f. Returns its time in microseconds since the first frame, -1
// at the end, -2 on error.
static int64_t play_decode(AVFrame *f) {
    for (;;) {
        int r = avcodec_receive_frame(p_dec, f);
        if (r == 0) {
            int64_t us = av_rescale_q(f->best_effort_timestamp, p_fmt->streams[p_idx]->time_base, (AVRational){1, 1000000});
            if (p_base == INT64_MIN) p_base = us;
            return us > p_base ? us - p_base : 0;
        }
        if (r == AVERROR_EOF) return -1;
        if (r != AVERROR(EAGAIN)) return -2;
        r = av_read_frame(p_fmt, p_pkt);
        if (r < 0) {
            if (avcodec_send_packet(p_dec, NULL) < 0) return -1;
            continue;
        }
        if (p_pkt->stream_index == p_idx && avcodec_send_packet(p_dec, p_pkt) < 0) {
            av_packet_unref(p_pkt);
            return -2;
        }
        av_packet_unref(p_pkt);
    }
}

// Moves to the camera's frame at `t_us` microseconds into the file: the latest one at or
// before it (times only go forward). Returns 0, -2 on a decode error, or -9 when the camera
// was off then: no frame for PLAY_GAP before `t_us` (it was switched off for a while, or the
// file ends early).
int32_t vein_cam_play_seek(int64_t t_us) {
    if (!p_dec) return -1;
    if (p_nxt_us == INT64_MIN) p_nxt_us = play_decode(p_nxt);
    while (p_nxt_us >= 0 && (!p_have || p_nxt_us <= t_us)) {
        if (!p_have || p_nxt_us - p_cur_us > PLAY_GAP) p_since_us = p_nxt_us;
        AVFrame *s = p_cur;
        p_cur = p_nxt;
        p_nxt = s;
        p_cur_us = p_nxt_us;
        p_have = 1;
        p_nxt_us = play_decode(p_nxt);
    }
    if (!p_have) return -2;
    return t_us - p_cur_us > PLAY_GAP ? -9 : 0;
}

// Seconds into the file at which the camera last came on, as of the current frame (0 unless
// it was switched off and on again).
double vein_cam_play_since(void) { return (double)p_since_us / 1e6; }

// Crops the current frame to (cx, cy, cw, ch) and scales that into the caller's I420 planes
// of `w` x `h`. Returns 0 or a negative error.
int32_t vein_cam_play_scale(int32_t cx, int32_t cy, int32_t cw, int32_t ch, uint32_t w, uint32_t h,
                            uint8_t *y, uint64_t yn, uint8_t *u, uint64_t un, uint8_t *v, uint64_t vn) {
    if (!p_have) return -2;
    uint64_t luma = (uint64_t)w * h, chroma = (uint64_t)(w / 2) * (h / 2);
    if (w < 2 || h < 2 || yn < luma || un < chroma || vn < chroma) return -1;
    if (cx < 0 || cy < 0 || cw < 2 || ch < 2 || cx + cw > p_cur->width || cy + ch > p_cur->height) return -1;
    AVFrame *c = av_frame_clone(p_cur);
    if (!c) return -1;
    c->crop_left = (size_t)cx;
    c->crop_top = (size_t)cy;
    c->crop_right = (size_t)(p_cur->width - cx - cw);
    c->crop_bottom = (size_t)(p_cur->height - cy - ch);
    if (av_frame_apply_cropping(c, AV_FRAME_CROP_UNALIGNED) < 0) { av_frame_free(&c); return -1; }
    p_sws = sws_getCachedContext(p_sws, c->width, c->height, c->format, (int)w, (int)h, AV_PIX_FMT_YUV420P,
                                 SWS_BICUBIC, NULL, NULL, NULL);
    if (!p_sws) { av_frame_free(&c); return -1; }
    uint8_t *dst[4] = {y, u, v, NULL};
    int ls[4] = {(int)w, (int)w / 2, (int)w / 2, 0};
    int r = sws_scale(p_sws, (const uint8_t *const *)c->data, c->linesize, 0, c->height, dst, ls);
    av_frame_free(&c);
    return r > 0 ? 0 : -1;
}
