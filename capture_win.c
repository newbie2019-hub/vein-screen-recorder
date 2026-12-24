// Recording on Windows: DXGI Desktop Duplication (a display, or the part of one that a window
// covers; the duplicated picture has no cursor), WASAPI loopback (system audio) and capture
// (microphone) -> source.c. One capture thread does all of it, so source.c has one caller.
// Start and stop are asynchronous so a UI never blocks: poll vein_rec_state(). The cursor is
// sampled at 120 Hz on that thread and drained by Blood.
// Exports the same functions as capture_mac.m, but for recording thumbnails (stills_win.c) and
// the tray icon (tray_win.c). Every time here is seconds on QueryPerformanceCounter since
// capture started; positions are physical pixels (Blood's manifest makes the process
// per-monitor DPI aware).
// NOT YET RUN ON WINDOWS: it compiles against the mingw-w64 headers, nothing more. docs/windows.md
// lists what to check on a real machine.
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00  // Windows 10: the SDK's default; mingw-w64's is older
#endif
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <audioclient.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "nv12.h"
#include "source.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011  // Windows 10 2004 and later
#endif

enum { ST_IDLE = 0, ST_STARTING = 1, ST_RECORDING = 2, ST_STOPPING = 3, ST_DONE = 4 };

// Our own copies, so no GUID import library is needed with either the Windows SDK or mingw-w64.
static const GUID V_IDXGIFactory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
static const GUID V_IDXGIOutput1 = {0x00cddea8, 0x939b, 0x4b83, {0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc}};
static const GUID V_ID3D11Texture2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID V_MMDeviceEnumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID V_IMMDeviceEnumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID V_IAudioClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID V_IAudioCaptureClient = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};

// One WASAPI endpoint being read: the default speakers in loopback, or the default microphone.
typedef struct {
    IAudioClient *client;
    IAudioCaptureClient *cap;
    int ch, rate, fmt;  // fmt: an interleaved AVSampleFormat
} Audio;

static volatile LONG g_state;    // ST_* or a negative error
static volatile LONG g_stop;     // asked to stop
static volatile LONG g_mute[2];  // 0 system audio, 1 microphone: drop its samples
static HANDLE g_thread;
static char g_path[4096];
static int g_fps, g_kbps, g_err, g_frames, g_w, g_h;
static uint32_t g_kind, g_id;
static double g_t0;
static double g_scale = 1;       // source pixels per point: the display's DPI / 96
static HMONITOR g_mon;           // the display being recorded, or holding the recorded window
static HWND g_window;            // NULL when recording a whole display
static int g_part;               // recording only g_region of the display
static double g_region[4];       // that part: x, y, w, h in points from the display's top-left
static RECT g_mon_rect;          // that display, in desktop pixels
static volatile LONG g_cx, g_cy; // the recording's top-left inside the display's picture
static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static IDXGIOutputDuplication *g_dup;
static ID3D11Texture2D *g_stage; // CPU-readable copy of the display's latest picture
static int g_tex_w, g_tex_h;     // its size
static uint8_t *g_y, *g_uv;      // the frame for source.c: NV12, g_w bytes a row
static Audio g_sys, g_mic;
static HWND g_hidden[32];        // our windows hidden from capture for this recording
static int g_nhidden;
static volatile LONG g_hid_tick; // GetTickCount() when one was last hidden
static SRWLOCK g_cur_lock = SRWLOCK_INIT;
static double *g_cur;            // cursor samples: t, x, y, buttons
static size_t g_cur_len, g_cur_cap, g_cur_read;
static double g_last_x = -1, g_last_y = -1, g_last_b = -1;

static double host_now(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
}

static double scale_of(HMONITOR m) {
    UINT dx = 96, dy = 96;
    if (FAILED(GetDpiForMonitor(m, MDT_EFFECTIVE_DPI, &dx, &dy)) || dx == 0) return 1;
    return dx / 96.0;
}

static HMONITOR primary(void) { return MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY); }

static RECT rect_of(HMONITOR m) {
    MONITORINFO mi = {.cbSize = sizeof mi};
    GetMonitorInfoW(m, &mi);
    return mi.rcMonitor;
}

// ---- audio (WASAPI) ----

static int av_fmt(const WAVEFORMATEX *wf) {
    WORD tag = wf->wFormatTag;
    // The shared-mode mix format is WAVE_FORMAT_EXTENSIBLE; its sub-format's first field is the old tag.
    if (tag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) tag = (WORD)((const WAVEFORMATEXTENSIBLE *)wf)->SubFormat.Data1;
    if (tag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return AV_SAMPLE_FMT_FLT;
    if (tag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 16) return AV_SAMPLE_FMT_S16;
    if (tag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 32) return AV_SAMPLE_FMT_S32;
    return -1;
}

static void audio_close(Audio *a) {
    if (a->client) IAudioClient_Stop(a->client);
    if (a->cap) IAudioCaptureClient_Release(a->cap);
    if (a->client) IAudioClient_Release(a->client);
    memset(a, 0, sizeof *a);
}

// Starts reading the default endpoint of `flow`: eRender is what the speakers play (loopback),
// eCapture the microphone. No such device leaves the track silent.
static void audio_open(Audio *a, EDataFlow flow) {
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    WAVEFORMATEX *wf = NULL;
    HRESULT hr = CoCreateInstance(&V_MMDeviceEnumerator, NULL, CLSCTX_ALL, &V_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(dev, &V_IAudioClient, CLSCTX_ALL, NULL, (void **)&a->client);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetMixFormat(a->client, &wf);
    if (SUCCEEDED(hr)) {
        a->fmt = av_fmt(wf);
        a->ch = wf->nChannels;
        a->rate = (int)wf->nSamplesPerSec;
        // A one-second buffer (in 100 ns units), read every few milliseconds.
        hr = a->fmt < 0 ? E_FAIL
                        : IAudioClient_Initialize(a->client, AUDCLNT_SHAREMODE_SHARED,
                                                  flow == eRender ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0, 10000000, 0, wf, NULL);
    }
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(a->client, &V_IAudioCaptureClient, (void **)&a->cap);
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(a->client);
    if (wf) CoTaskMemFree(wf);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (FAILED(hr)) audio_close(a);
}

// Hands every waiting packet to source.c as track `kind`. Silent or muted packets are skipped:
// source.c fills the gap with silence. A device that went away (unplugged) is closed; the
// capture loop then opens the new default one.
static void audio_drain(Audio *a, int kind) {
    BYTE *data;
    UINT32 frames;
    DWORD flags;
    UINT64 pos, qpc;  // qpc: when the first frame was captured, in 100 ns on the QPC clock
    HRESULT hr = S_OK;
    while (a->cap && (hr = IAudioCaptureClient_GetBuffer(a->cap, &data, &frames, &flags, &pos, &qpc)) == S_OK) {
        if (frames && !g_mute[kind] && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
            const uint8_t *planes[1] = {data};
            if (vsrc_audio(kind, planes, (int)frames, a->ch, a->rate, a->fmt, (double)qpc / 1e7 - g_t0) < 0) g_err = 1;
        }
        IAudioCaptureClient_ReleaseBuffer(a->cap, frames);
    }
    if (FAILED(hr)) audio_close(a);
}

// ---- video (Desktop Duplication) ----

static void dup_close(void) {
    if (g_stage) ID3D11Texture2D_Release(g_stage);
    if (g_dup) IDXGIOutputDuplication_Release(g_dup);
    if (g_ctx) ID3D11DeviceContext_Release(g_ctx);
    if (g_dev) ID3D11Device_Release(g_dev);
    g_stage = NULL;
    g_dup = NULL;
    g_ctx = NULL;
    g_dev = NULL;
    g_tex_w = g_tex_h = 0;
}

// Duplicates the display g_mon, on the adapter it's plugged into. Returns 0, -3 when that
// display is gone, or -20 when Windows refuses (the secure desktop, an unsupported GPU setup).
static int dup_open(void) {
    IDXGIFactory1 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    IDXGIOutput *out = NULL;
    IDXGIOutput1 *out1 = NULL;
    if (FAILED(CreateDXGIFactory1(&V_IDXGIFactory1, (void **)&factory))) return -20;
    for (UINT i = 0; !out && IDXGIFactory1_EnumAdapters1(factory, i, &adapter) == S_OK; i++) {
        IDXGIOutput *o = NULL;
        for (UINT j = 0; !out && IDXGIAdapter1_EnumOutputs(adapter, j, &o) == S_OK; j++) {
            DXGI_OUTPUT_DESC d;
            if (SUCCEEDED(IDXGIOutput_GetDesc(o, &d)) && d.Monitor == g_mon) out = o;
            else IDXGIOutput_Release(o);
        }
        if (!out) IDXGIAdapter1_Release(adapter);
    }
    int r = -3;
    if (out) {
        r = -20;
        if (SUCCEEDED(D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
                                        D3D11_SDK_VERSION, &g_dev, NULL, &g_ctx)) &&
            SUCCEEDED(IDXGIOutput_QueryInterface(out, &V_IDXGIOutput1, (void **)&out1)) &&
            SUCCEEDED(IDXGIOutput1_DuplicateOutput(out1, (IUnknown *)g_dev, &g_dup))) r = 0;
        if (out1) IDXGIOutput1_Release(out1);
        IDXGIOutput_Release(out);
        IDXGIAdapter1_Release(adapter);
    }
    IDXGIFactory1_Release(factory);
    if (r < 0) dup_close();
    return r;
}

// Waits a few milliseconds for the display to change and copies its new picture to g_stage.
// Returns 1 with a new picture, 0 without, -1 when the duplication was lost (a mode change,
// the lock screen, a UAC prompt) and has to be opened again.
static int grab(void) {
    DXGI_OUTDUPL_FRAME_INFO info;
    IDXGIResource *res = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(g_dup, 4, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
    if (FAILED(hr)) return -1;
    int got = 0;
    ID3D11Texture2D *tex = NULL;
    // LastPresentTime is 0 when only the pointer moved; the first frame is always the whole picture.
    if ((info.LastPresentTime.QuadPart || !g_stage) &&
        SUCCEEDED(IDXGIResource_QueryInterface(res, &V_ID3D11Texture2D, (void **)&tex))) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(tex, &d);
        if (g_stage && ((int)d.Width != g_tex_w || (int)d.Height != g_tex_h)) {
            ID3D11Texture2D_Release(g_stage);
            g_stage = NULL;
        }
        if (!g_stage) {
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            if (SUCCEEDED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &g_stage))) {
                g_tex_w = (int)d.Width;
                g_tex_h = (int)d.Height;
            }
        }
        if (g_stage) {
            ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_stage, (ID3D11Resource *)tex);
            got = 1;
        }
        ID3D11Texture2D_Release(tex);
    }
    if (res) IDXGIResource_Release(res);
    IDXGIOutputDuplication_ReleaseFrame(g_dup);
    return got;
}

// Encodes the recorded part of g_stage as the frame at `now`.
static void encode(double now) {
    // The part to record: g_w x g_h at (g_cx, g_cy). If the display has shrunk since the start
    // (a mode change), what's left of that, on black.
    int cw = g_w < g_tex_w ? g_w : g_tex_w & ~1, ch = g_h < g_tex_h ? g_h : g_tex_h & ~1;
    int cx = g_cx, cy = g_cy;
    if (cx > g_tex_w - cw) cx = g_tex_w - cw;
    if (cy > g_tex_h - ch) cy = g_tex_h - ch;
    if (cw < 2 || ch < 2) return;
    if (cw < g_w || ch < g_h) {
        memset(g_y, 16, (size_t)g_w * g_h);
        memset(g_uv, 128, (size_t)g_w * (g_h / 2));
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_stage, 0, D3D11_MAP_READ, 0, &m))) return;
    // ponytail: converted on the CPU (a few ms at 4K); convert on the GPU (ID3D11VideoProcessor)
    // or hand the encoder D3D11 frames if profiling shows it matters.
    bgra_to_nv12((const uint8_t *)m.pData + (size_t)cy * m.RowPitch + (size_t)cx * 4, m.RowPitch, g_y, g_uv, cw, ch, (size_t)g_w);
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_stage, 0);
    if (vsrc_video(g_y, (size_t)g_w, g_uv, (size_t)g_w, g_h, now > 0 ? (int64_t)(now * 1e6) : 0) < 0) g_err = 1;
    else g_frames++;
}

// The window's visible frame (without its invisible resize borders), in desktop pixels.
static int window_rect(HWND w, RECT *r) {
    if (!IsWindow(w) || IsIconic(w)) return 0;
    if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, r, sizeof *r)) && !GetWindowRect(w, r)) return 0;
    return r->right > r->left && r->bottom > r->top;
}

// A recorded window can move: keep the recorded part of the display on it, so the picture
// and the cursor samples stay window-relative.
static void follow_window(void) {
    RECT r;
    if (!g_window || !window_rect(g_window, &r)) return;
    LONG mw = g_mon_rect.right - g_mon_rect.left, mh = g_mon_rect.bottom - g_mon_rect.top;
    LONG x = r.left - g_mon_rect.left, y = r.top - g_mon_rect.top;
    if (x > mw - g_w) x = mw - g_w;
    if (y > mh - g_h) y = mh - g_h;
    InterlockedExchange(&g_cx, x < 0 ? 0 : x);
    InterlockedExchange(&g_cy, y < 0 ? 0 : y);
}

// ---- our own windows stay out of the recording ----

static BOOL CALLBACK hide_one(HWND w, LPARAM unused) {
    (void)unused;
    DWORD pid = 0, shown = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && g_nhidden < 32 && GetWindowDisplayAffinity(w, &shown) && shown == WDA_NONE &&
        SetWindowDisplayAffinity(w, WDA_EXCLUDEFROMCAPTURE)) g_hidden[g_nhidden++] = w;
    return TRUE;
}

// The toolbar and overlays ask `ui` for this themselves (screen_share_private); this covers
// the rest (Home, the chooser) while a recording runs, like capture_mac.m excluding the app.
// Both run on the thread Blood calls us from, which owns the windows: at the start, on each
// vein_rec_area() while recording (windows opened since), and undone once vein_rec_state()
// sees the recording over.
static void hide_own_windows(void) {
    int before = g_nhidden;
    EnumWindows(hide_one, 0);
    if (g_nhidden > before) InterlockedExchange(&g_hid_tick, (LONG)GetTickCount());
}

static BOOL CALLBACK showing_one(HWND w, LPARAM found) {
    DWORD pid = 0, shown = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || !GetWindowDisplayAffinity(w, &shown) || shown != WDA_NONE) return TRUE;
    *(int *)found = 1;
    return FALSE;
}

// Whether a screen grab taken now would have one of our windows in it: one is on screen and
// not hidden from capture, or was hidden so recently the compositor may not have caught up.
// (Any thread may ask; only the app's thread hides.)
static int own_windows_showing(void) {
    int found = 0;
    EnumWindows(showing_one, (LPARAM)&found);
    return found || GetTickCount() - (DWORD)g_hid_tick < 80;
}

static void show_own_windows(void) {
    for (int i = 0; i < g_nhidden; i++) SetWindowDisplayAffinity(g_hidden[i], WDA_NONE);
    g_nhidden = 0;
}

// ---- cursor ----

static void sample_cursor(double now) {
    POINT p;
    if (!GetCursorPos(&p)) return;  // fails on the secure desktop
    double x = p.x - (g_mon_rect.left + g_cx), y = p.y - (g_mon_rect.top + g_cy), b = 0;
    int swapped = GetSystemMetrics(SM_SWAPBUTTON);  // GetAsyncKeyState reads the physical buttons
    if (GetAsyncKeyState(swapped ? VK_RBUTTON : VK_LBUTTON) & 0x8000) b += 1;
    if (GetAsyncKeyState(swapped ? VK_LBUTTON : VK_RBUTTON) & 0x8000) b += 2;
    if (x == g_last_x && y == g_last_y && b == g_last_b) return;
    g_last_x = x;
    g_last_y = y;
    g_last_b = b;
    AcquireSRWLockExclusive(&g_cur_lock);
    if (g_cur_len + 4 > g_cur_cap) {
        size_t cap = g_cur_cap ? g_cur_cap * 2 : 4096;
        double *n = realloc(g_cur, cap * sizeof *n);
        if (n) {
            g_cur = n;
            g_cur_cap = cap;
        }
    }
    if (g_cur_len + 4 <= g_cur_cap) {
        double *s = g_cur + g_cur_len;
        s[0] = now;
        s[1] = x;
        s[2] = y;
        s[3] = b;
        g_cur_len += 4;
    }
    ReleaseSRWLockExclusive(&g_cur_lock);
}

// ---- the capture thread ----

// Finds what to record and opens the display and the file. Returns 0 or the error for vein_rec_state().
static int setup(void) {
    g_window = NULL;
    g_part = 0;
    g_cx = g_cy = 0;
    if (g_kind == 1) {
        // ponytail: a recorded window is the part of its display it covers, so a window in
        // front of it shows up, and it isn't followed onto another display.
        // Windows.Graphics.Capture (IGraphicsCaptureItemInterop::CreateForWindow) fixes both.
        g_window = (HWND)(LONG_PTR)(LONG)g_id;
        RECT r;
        if (!window_rect(g_window, &r)) return -4;
        g_mon = MonitorFromWindow(g_window, MONITOR_DEFAULTTONEAREST);
        g_mon_rect = rect_of(g_mon);
        RECT part;
        if (!IntersectRect(&part, &r, &g_mon_rect)) return -4;
        g_w = (part.right - part.left) & ~1;
        g_h = (part.bottom - part.top) & ~1;
    } else {
        g_mon = g_id ? (HMONITOR)(LONG_PTR)(LONG)g_id : primary();
        MONITORINFO mi = {.cbSize = sizeof mi};
        if (!GetMonitorInfoW(g_mon, &mi)) {  // unplugged since it was listed
            g_mon = primary();
            GetMonitorInfoW(g_mon, &mi);
        }
        g_mon_rect = mi.rcMonitor;
    }
    g_scale = scale_of(g_mon);
    int r = dup_open();
    if (r < 0) return r;
    if (!g_window) {
        // ponytail: a rotated display is recorded as the panel sees it (sideways); rotate in
        // encode() from DXGI_OUTDUPL_DESC.Rotation if someone records a portrait monitor.
        DXGI_OUTDUPL_DESC d;
        IDXGIOutputDuplication_GetDesc(g_dup, &d);
        g_w = (int)d.ModeDesc.Width & ~1;
        g_h = (int)d.ModeDesc.Height & ~1;
        if (g_kind == 2 && g_region[2] >= 16 && g_region[3] >= 16) {
            // Only the part of the display given to vein_rec_region(), kept inside it.
            int x = (int)lround(g_region[0] * g_scale), y = (int)lround(g_region[1] * g_scale);
            int w = (int)lround(g_region[2] * g_scale), h = (int)lround(g_region[3] * g_scale);
            if (x < 0) { w += x; x = 0; }
            if (y < 0) { h += y; y = 0; }
            if (w > g_w - x) w = g_w - x;
            if (h > g_h - y) h = g_h - y;
            g_part = 1;
            g_cx = x;
            g_cy = y;
            g_w = w & ~1;
            g_h = h & ~1;
        }
    }
    follow_window();
    // ponytail: the size is fixed at the start; a window resized while recording keeps its
    // first size (more or less of the display shows). Restart the encoder if that looks bad.
    if (g_w < 2 || g_h < 2) return -4;
    g_y = malloc((size_t)g_w * g_h);
    g_uv = malloc((size_t)g_w * (g_h / 2));
    if (!g_y || !g_uv) return -15;
    // Both tracks always exist so either can be switched on mid-recording; a switched-off
    // track is silence. H.264: every Windows has an encoder for it, HEVC needs the right GPU.
    return vsrc_open(g_path, "h264", g_w, g_h, g_fps, g_kbps, VSRC_SYSTEM | VSRC_MIC);
}

static DWORD WINAPI capture_main(void *unused) {
    (void)unused;
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int r = setup();
    if (r < 0) {
        vsrc_close();
        goto done;
    }
    g_t0 = host_now();
    InterlockedCompareExchange(&g_state, ST_RECORDING, ST_STARTING);

    int dirty = 0;  // g_stage holds a picture that isn't encoded yet
    double last_frame = -1, last_cursor = -1, last_slow = -1, lost_since = -1, audio_retry = 0;
    while (g_state == ST_RECORDING && !g_stop) {
        double now = host_now() - g_t0;
        int got = g_dup ? grab() : -1;
        if (got > 0) dirty = 1;
        if (got < 0) {
            // Lost (or not back yet): try again every quarter second, and give up after 30 s.
            dup_close();
            dirty = 0;
            if (lost_since < 0) lost_since = now;
            if (dup_open() < 0) {
                if (now - lost_since > 30) { g_err = 1; break; }
                Sleep(250);
            } else {
                g_mon_rect = rect_of(g_mon);  // a mode change resizes the display
            }
        } else {
            lost_since = -1;
        }
        now = host_now() - g_t0;
        // The display can refresh faster than the recording's frame rate: keep the newest picture.
        if (dirty && now - last_frame >= 0.9 / g_fps) {
            encode(now);
            dirty = 0;
            last_frame = now;
        }
        audio_drain(&g_sys, 0);
        audio_drain(&g_mic, 1);
        if (now - last_cursor >= 1.0 / 120) {
            sample_cursor(now);
            last_cursor = now;
        }
        if (now - last_slow >= 0.1) {
            last_slow = now;
            follow_window();
            // The microphone is only open while it's on, so Windows' mic indicator means it's
            // really being recorded (switched back on, it opens on the next pass). A device
            // that's missing is looked for again every 2 s.
            if (g_mute[1]) {
                audio_close(&g_mic);
                audio_retry = 0;
            }
            if (now >= audio_retry) {
                audio_retry = now + 2;
                if (!g_sys.client) audio_open(&g_sys, eRender);
                if (!g_mic.client && !g_mute[1]) audio_open(&g_mic, eCapture);
            }
        }
    }
    InterlockedExchange(&g_state, ST_STOPPING);
    if (dirty) encode(host_now() - g_t0);
    audio_drain(&g_sys, 0);
    audio_drain(&g_mic, 1);
    if (vsrc_close() < 0) g_err = 1;
    r = g_err ? -5 : ST_DONE;

done:
    audio_close(&g_sys);
    audio_close(&g_mic);
    dup_close();
    free(g_y);
    free(g_uv);
    g_y = g_uv = NULL;
    if (SUCCEEDED(com)) CoUninitialize();
    InterlockedExchange(&g_state, r);
    return 0;
}

// ---- what Blood calls (the same functions as capture_mac.m) ----

// Starts recording at native pixels, without the cursor (export draws it), into `path`:
// display `id` (`kind` 0; id 0 is the main display), window `id` (`kind` 1), as listed by
// vein_rec_targets(), or the part of display `id` given to vein_rec_region() (`kind` 2). `audio`: which tracks start on, 1 system audio, 2 microphone
// (vein_rec_mute switches them later). Returns 0 once started in the background, or -1 if a
// recording is already running. (-2, no permission, is macOS only: Windows asks for none.)
// Later failures show up in vein_rec_state().
int32_t vein_rec_start(const uint8_t *path, uint64_t path_len, uint32_t fps, uint32_t kbps, uint32_t audio,
                       uint32_t kind, uint32_t id) {
    LONG s = g_state;
    if (s == ST_STARTING || s == ST_RECORDING || s == ST_STOPPING) return -1;
    if (path_len == 0 || path_len >= sizeof g_path || fps == 0) return -13;
    if (g_thread) {  // the last recording's thread has set its final state: it's about to return
        WaitForSingleObject(g_thread, INFINITE);
        CloseHandle(g_thread);
    }
    av_log_set_level(AV_LOG_ERROR);
    memcpy(g_path, path, path_len);
    g_path[path_len] = 0;
    g_cur_len = g_cur_read = 0;
    g_last_x = g_last_y = g_last_b = -1;
    g_fps = (int)fps;
    g_kbps = (int)kbps;
    g_kind = kind;
    g_id = id;
    g_err = g_frames = 0;
    InterlockedExchange(&g_mute[0], !(audio & VSRC_SYSTEM));
    InterlockedExchange(&g_mute[1], !(audio & VSRC_MIC));
    InterlockedExchange(&g_stop, 0);
    InterlockedExchange(&g_state, ST_STARTING);
    hide_own_windows();
    g_thread = CreateThread(NULL, 0, capture_main, NULL, 0, NULL);
    if (!g_thread) {
        InterlockedExchange(&g_state, -20);
        return -20;
    }
    return 0;
}

// Switches a track on or off while recording (`kind` 0 system audio, 1 microphone). A
// switched-off microphone is closed, not just ignored. Before a recording, sets how it starts.
void vein_rec_mute(uint32_t kind, uint32_t off) {
    if (kind <= 1) InterlockedExchange(&g_mute[kind], off != 0);
}

// Appends printf-style text to out[*n..cap), or nothing if it doesn't fit.
static void put(uint8_t *out, uint64_t cap, uint64_t *n, const char *fmt, ...) {
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (k <= 0 || k >= (int)sizeof line || *n + (uint64_t)k > cap) return;
    memcpy(out + *n, line, (size_t)k);
    *n += (uint64_t)k;
}

typedef struct {
    uint8_t *out;
    uint64_t cap, n;
    HMONITOR mons[16];
    int nmons;
} Listing;

// What vein_rec_targets() last listed, line by line, for vein_rec_shoot(): a display or a window.
typedef struct {
    HMONITOR mon;
    HWND win;
} Item;

// A picture of one of them: taken on a pool thread, collected by vein_rec_shot().
typedef struct {
    uint8_t *px;  // RGBA
    uint32_t w, h;
    int ready;
} Shot;

enum { MAX_ITEMS = 256 };
static Item g_items[MAX_ITEMS];
static int g_nitems;
static SRWLOCK g_shot_lock = SRWLOCK_INIT;
static Shot g_shots[MAX_ITEMS];   // by index in g_items
static volatile LONG g_list;      // counts the lists made: a picture for an older list is dropped
static volatile LONG g_shooting;  // display pictures being taken
static double g_shot_asked;       // when one was last asked for

// Remembers the line just written (none if it didn't fit) as the next item.
static void list_item(const Listing *l, uint64_t before, HMONITOR mon, HWND win) {
    if (l->n > before && g_nitems < MAX_ITEMS) g_items[g_nitems++] = (Item){mon, win};
}

static BOOL CALLBACK list_monitor(HMONITOR m, HDC dc, RECT *r, LPARAM p) {
    (void)dc;
    (void)r;
    Listing *l = (Listing *)p;
    if (l->nmons < 16) l->mons[l->nmons++] = m;
    return TRUE;
}

static BOOL CALLBACK list_window(HWND w, LPARAM p) {
    Listing *l = (Listing *)p;
    RECT r;
    DWORD pid = 0, cloaked = 0;
    wchar_t title[256], exe[MAX_PATH];
    GetWindowThreadProcessId(w, &pid);
    // App windows only: visible, titled, on this desktop, not ours, not a tool or owned window.
    if (!IsWindowVisible(w) || pid == GetCurrentProcessId() || GetWindow(w, GW_OWNER) || w == GetShellWindow()) return TRUE;
    if (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE;
    if (!window_rect(w, &r) || r.right - r.left < 120 || r.bottom - r.top < 80) return TRUE;
    if (GetWindowTextW(w, title, 256) <= 0) return TRUE;
    for (wchar_t *c = title; *c; c++) if (*c == L'\r' || *c == L'\n' || *c == L'\t') *c = L' ';

    const wchar_t *app = L"";
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    DWORD len = MAX_PATH;
    if (proc && QueryFullProcessImageNameW(proc, 0, exe, &len)) {
        app = exe;
        for (wchar_t *c = exe; *c; c++) if (*c == L'\\') app = c + 1;
        wchar_t *dot = wcsrchr(app, L'.');
        if (dot) *dot = 0;  // "chrome.exe" -> "chrome"
    }
    if (proc) CloseHandle(proc);
    char title8[768], app8[768];
    WideCharToMultiByte(CP_UTF8, 0, title, -1, title8, sizeof title8, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, app, -1, app8, sizeof app8, NULL, NULL);
    uint64_t before = l->n;
    if (*app8) put(l->out, l->cap, &l->n, "W %u %s\t%s\n", (unsigned)(ULONG_PTR)w, app8, title8);
    else put(l->out, l->cap, &l->n, "W %u %s\n", (unsigned)(ULONG_PTR)w, title8);
    list_item(l, before, NULL, w);
    return TRUE;
}

// Lists what can be recorded into `out`, one per line. For each display (the one with the
// mouse first): "D <id> <name>\t<pixels wide> <high>\t<x> <y> <w> <h>", the last four its frame
// as vein_rec_area() gives it. For each app window on screen, front to back:
// "W <id> <app>\t<title>" (the title alone when the app can't be read). Returns the bytes written.
uint64_t vein_rec_targets(uint8_t *out, uint64_t cap) {
    Listing l = {.out = out, .cap = cap};
    // A new list: pictures of the old one's items are no use any more.
    AcquireSRWLockExclusive(&g_shot_lock);
    InterlockedIncrement(&g_list);
    for (int i = 0; i < MAX_ITEMS; i++) {
        free(g_shots[i].px);
        g_shots[i] = (Shot){0};
    }
    ReleaseSRWLockExclusive(&g_shot_lock);
    g_nitems = 0;
    EnumDisplayMonitors(NULL, NULL, list_monitor, (LPARAM)&l);
    POINT mouse = {0, 0};
    GetCursorPos(&mouse);
    HMONITOR first = MonitorFromPoint(mouse, MONITOR_DEFAULTTONEAREST);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < l.nmons; i++) {
            if ((l.mons[i] == first) != (pass == 0)) continue;
            RECT r = rect_of(l.mons[i]);
            long pw = r.right - r.left, ph = r.bottom - r.top;
            double k = scale_of(l.mons[i]);
            uint64_t before = l.n;
            // ponytail: "Display 1"; QueryDisplayConfig has the monitor's real name.
            put(out, cap, &l.n, "D %u Display %d\t%ld %ld\t%g %g %g %g\n", (unsigned)(ULONG_PTR)l.mons[i], i + 1, pw, ph,
                r.left / k, r.top / k, pw / k, ph / k);
            list_item(&l, before, l.mons[i], NULL);
        }
    EnumWindows(list_window, (LPARAM)&l);
    return l.n;
}

// Where overlays go while recording, in `ui`'s points on Windows (pixels / the display's
// scale, from the top-left of the main display): out[0..3] the frame (x, y, w, h) of the
// display being recorded, or holding the recorded window; out[4..5] the recording's top-left
// inside that display (it moves with a recorded window; a recorded part has its own).
void vein_rec_area(double *out, uint64_t cap) {
    if (cap < 6) return;
    if (g_state == ST_RECORDING) hide_own_windows();
    HMONITOR m = g_mon ? g_mon : primary();
    RECT r = rect_of(m);
    double k = scale_of(m);
    out[0] = r.left / k;
    out[1] = r.top / k;
    out[2] = (r.right - r.left) / k;
    out[3] = (r.bottom - r.top) / k;
    out[4] = g_window || g_part ? g_cx / k : 0;
    out[5] = g_window || g_part ? g_cy / k : 0;
}

// Whether a key is held right now (a Windows virtual-key code).
uint32_t vein_key_down(uint32_t code) { return (GetAsyncKeyState((int)code) & 0x8000) ? 1 : 0; }

// This program's absolute path (UTF-8), for the login item; returns its length or 0.
uint64_t vein_exe_path(uint8_t *out, uint64_t cap) {
    wchar_t w[1024];
    DWORD n = GetModuleFileNameW(NULL, w, 1024);
    if (n == 0 || n >= 1024 || cap > INT_MAX) return 0;
    int len = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, (char *)out, (int)cap, NULL, NULL);
    return len > 0 ? (uint64_t)len : 0;
}

// Asks the recording to stop and close its file; vein_rec_state() reaches 4 (or an error).
int32_t vein_rec_stop(void) {
    LONG s = g_state;
    if (s != ST_STARTING && s != ST_RECORDING) return -1;
    InterlockedExchange(&g_stop, 1);
    InterlockedCompareExchange(&g_state, ST_STOPPING, ST_RECORDING);  // seen at once by the caller
    return 0;
}

// 0 idle, 1 starting, 2 recording, 3 stopping, 4 done; or a negative error:
// -3 no display, -4 the window is gone, -1x the encoder or file, -20 capture, -5 the
// recording hit an error.
int32_t vein_rec_state(void) {
    LONG s = g_state;
    // Our windows come back into screenshots once no recording needs them out, nor the Record
    // page's picture of a display (it asks again every second or two while it's open).
    if (g_shooting) hide_own_windows();
    else if (g_nhidden && (s == ST_IDLE || s == ST_DONE || s < 0) && host_now() - g_shot_asked > 4) show_own_windows();
    return s;
}

// The state alone, for the other Windows shims' own threads (vein_rec_state() also tidies up
// windows, which belongs to the app's thread).
int32_t vein_win_state(void) { return g_state; }

int32_t vein_rec_frames(void) { return g_frames; }

void vein_rec_size(uint32_t *w, uint32_t *h) {
    *w = (uint32_t)g_w;
    *h = (uint32_t)g_h;
}

// Seconds since capture started, on the same clock as the video timestamps.
double vein_rec_now(void) { return host_now() - g_t0; }

// Source pixels per screen point (1.5 at 150% scaling). The drawn cursor is sized from it.
double vein_rec_scale(void) { return g_scale; }

// Moves cursor samples taken since the last call into `out` (t, x, y, buttons each; x and y in
// source pixels; buttons 1 left + 2 right). Returns how many samples it wrote.
uint64_t vein_rec_drain_cursor(double *out, uint64_t cap) {
    AcquireSRWLockExclusive(&g_cur_lock);
    size_t avail = (g_cur_len - g_cur_read) / 4;
    uint64_t n = avail < cap / 4 ? avail : cap / 4;
    if (n) memcpy(out, g_cur + g_cur_read, n * 4 * sizeof(double));
    g_cur_read += n * 4;
    if (g_cur_read == g_cur_len) g_cur_read = g_cur_len = 0;
    ReleaseSRWLockExclusive(&g_cur_lock);
    return n;
}

// The main display's size in points, for overlays.
void vein_rec_screen_points(double *w, double *h) {
    RECT r = rect_of(primary());
    double k = scale_of(primary());
    *w = (r.right - r.left) / k;
    *h = (r.bottom - r.top) / k;
}

// Writes a local "YYYY-MM-DD HH.MM.SS" timestamp for file names; returns its length.
uint64_t vein_rec_stamp(uint8_t *out, uint64_t cap) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    uint64_t n = 0;
    put(out, cap, &n, "%04d-%02d-%02d %02d.%02d.%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return n;
}

// Sleeps. (macOS runs its run loop here; the capture thread needs nothing from the caller.)
void vein_rec_sleep_ms(uint32_t ms) { Sleep(ms); }

// Opens a file with its default app, or with `reveal`, shows it selected in Explorer.
void vein_open_path(const uint8_t *path, uint64_t len, uint32_t reveal) {
    wchar_t w[2048], arg[2100] = L"/select,\"";
    if (len == 0 || len > INT_MAX) return;
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, w, 2047);
    if (n <= 0) return;
    w[n] = 0;
    for (int i = 0; i < n; i++) if (w[i] == L'/') w[i] = L'\\';  // Blood joins paths with '/'
    if (reveal) {
        memcpy(arg + 9, w, (size_t)n * sizeof *w);  // after the 9 characters of /select,"
        arg[9 + n] = L'"';
        arg[10 + n] = 0;
        ShellExecuteW(NULL, L"open", L"explorer.exe", arg, NULL, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
    }
}

/* The app's stderr goes to %LOCALAPPDATA%\Vein\vein.log (as on macOS, keeps the console quiet). */
void vein_log_to_file(void) {
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (n == 0 || n > MAX_PATH - 20) return;
    wcscat(path, L"\\Vein");
    CreateDirectoryW(path, NULL);
    wcscat(path, L"\\vein.log");
    _wfreopen(path, L"a", stderr);
}

// ---- pictures of what can be recorded, for the Record page ----

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002  // Windows 8.1 and later
#endif

// The sw x sh pixels at (sx, sy) of `src`, scaled to fit maxw x maxw, as RGBA (the caller
// frees it); NULL if they can't be read.
static uint8_t *scaled_rgba(HDC src, int sx, int sy, int sw, int sh, DWORD rop, uint32_t maxw, uint32_t *w, uint32_t *h) {
    if (sw < 1 || sh < 1) return NULL;
    uint32_t tw = maxw, th = (uint32_t)lround((double)maxw * sh / sw);
    if (th > maxw) {
        th = maxw;
        tw = (uint32_t)lround((double)maxw * sw / sh);
    }
    if (tw < 1 || th < 1) return NULL;
    BITMAPINFO bi = {.bmiHeader = {.biSize = sizeof(BITMAPINFOHEADER), .biWidth = (LONG)tw, .biHeight = -(LONG)th,  // top row first
                                   .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB}};
    uint8_t *bits = NULL, *px = NULL;
    HDC mem = CreateCompatibleDC(src);
    HBITMAP bmp = mem ? CreateDIBSection(mem, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0) : NULL;
    if (bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        SetStretchBltMode(mem, HALFTONE);  // averages the pixels it shrinks
        SetBrushOrgEx(mem, 0, 0, NULL);
        if (StretchBlt(mem, 0, 0, (int)tw, (int)th, src, sx, sy, sw, sh, rop) && (px = malloc((size_t)tw * th * 4)) != NULL) {
            GdiFlush();
            for (size_t i = 0; i < (size_t)tw * th; i++) {  // BGRX -> RGBA
                px[4 * i] = bits[4 * i + 2];
                px[4 * i + 1] = bits[4 * i + 1];
                px[4 * i + 2] = bits[4 * i];
                px[4 * i + 3] = 255;
            }
            *w = tw;
            *h = th;
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    if (mem) DeleteDC(mem);
    return px;
}

typedef struct {
    Item it;
    uint32_t i, maxw;
    LONG list;
} ShotJob;

static DWORD WINAPI shot_work(void *arg) {
    ShotJob *j = arg;
    uint32_t w = 0, h = 0;
    uint8_t *px = NULL;
    RECT r, full;
    HDC screen = GetDC(NULL);  // the whole desktop, in pixels
    if (screen && j->it.win) {
        if (window_rect(j->it.win, &r) && GetWindowRect(j->it.win, &full)) {
            // The window draws itself, so nothing in front of it shows. `full` includes the
            // invisible resize borders that `r` leaves out.
            // ponytail: an app Windows scales for it (not DPI aware) comes out small in a
            // corner; scale by its own DPI if those show up.
            HDC mem = CreateCompatibleDC(screen);
            HBITMAP bmp = CreateCompatibleBitmap(screen, full.right - full.left, full.bottom - full.top);
            if (mem && bmp) {
                HGDIOBJ old = SelectObject(mem, bmp);
                if (PrintWindow(j->it.win, mem, PW_RENDERFULLCONTENT))
                    px = scaled_rgba(mem, r.left - full.left, r.top - full.top, r.right - r.left, r.bottom - r.top, SRCCOPY, j->maxw, &w, &h);
                SelectObject(mem, old);
            }
            if (bmp) DeleteObject(bmp);
            if (mem) DeleteDC(mem);
            // A window that won't: the screen where it is.
            if (!px) px = scaled_rgba(screen, r.left, r.top, r.right - r.left, r.bottom - r.top, SRCCOPY | CAPTUREBLT, j->maxw, &w, &h);
        }
    } else if (screen) {
        // The app's thread hides our windows from capture (here and in vein_rec_state, also
        // one that opens just now, like Home): wait for that, but not for ever.
        for (int tries = 0; tries < 25 && own_windows_showing(); tries++) Sleep(40);
        r = rect_of(j->it.mon);
        px = scaled_rgba(screen, r.left, r.top, r.right - r.left, r.bottom - r.top, SRCCOPY | CAPTUREBLT, j->maxw, &w, &h);
    }
    if (screen) ReleaseDC(NULL, screen);
    AcquireSRWLockExclusive(&g_shot_lock);
    if (j->list == g_list) {
        Shot *s = &g_shots[j->i];
        free(s->px);
        *s = (Shot){px, w, h, 1};
        px = NULL;
    }
    ReleaseSRWLockExclusive(&g_shot_lock);
    free(px);
    if (!j->it.win) InterlockedDecrement(&g_shooting);
    free(j);
    return 0;
}

// Starts a picture of item `i` of the last vein_rec_targets list, at most `maxw` pixels wide
// and high, without the mouse pointer; vein_rec_shot collects it. A display's picture leaves
// our own windows out, as its recording would: they're hidden from capture on the app's
// thread, and vein_rec_state() shows them again once the pictures stop being asked for.
void vein_rec_shoot(uint32_t i, uint32_t maxw) {
    if (i >= (uint32_t)g_nitems || maxw < 16) return;
    ShotJob *j = malloc(sizeof *j);
    if (!j) return;
    *j = (ShotJob){.it = g_items[i], .i = i, .maxw = maxw, .list = g_list};
    if (!j->it.win) {
        InterlockedIncrement(&g_shooting);
        g_shot_asked = host_now();
        hide_own_windows();
    }
    if (!QueueUserWorkItem(shot_work, j, WT_EXECUTELONGFUNCTION)) shot_work(j);
}

// Copies a finished picture of item `i` into `out` (RGBA) and its size into dims[0..1]. Returns
// 1 when it was ready (dims 0 if it failed, or was never asked for), 0 while it's being taken.
uint32_t vein_rec_shot(uint32_t i, uint8_t *out, uint64_t cap, uint32_t *dims, uint64_t dcap) {
    if (dcap < 2) return 0;
    dims[0] = dims[1] = 0;
    if (i >= (uint32_t)g_nitems) return 1;
    AcquireSRWLockExclusive(&g_shot_lock);
    Shot *s = &g_shots[i];
    uint32_t ready = (uint32_t)s->ready;
    if (ready) {
        uint64_t size = (uint64_t)s->w * s->h * 4;
        if (s->px && size <= cap) {
            memcpy(out, s->px, (size_t)size);
            dims[0] = s->w;
            dims[1] = s->h;
        }
        free(s->px);
        *s = (Shot){0};
    }
    ReleaseSRWLockExclusive(&g_shot_lock);
    return ready;
}

// The next display recording covers only this part of the display (points from its top-left);
// start it with kind 2.
void vein_rec_region(double x, double y, double w, double h) {
    g_region[0] = x;
    g_region[1] = y;
    g_region[2] = w;
    g_region[3] = h;
}

// The default microphone's name ("Microphone (USB Audio Device)"), or 0 bytes when there's none.
uint64_t vein_mic_name(uint8_t *out, uint64_t cap) {
    // PKEY_Device_FriendlyName, our own copy like the GUIDs above.
    static const PROPERTYKEY name = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IPropertyStore *props = NULL;
    PROPVARIANT v;
    int n = 0;
    PropVariantInit(&v);
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);  // the app's thread already has; this pairs with it
    if (cap <= INT_MAX && SUCCEEDED(CoCreateInstance(&V_MMDeviceEnumerator, NULL, CLSCTX_ALL, &V_IMMDeviceEnumerator, (void **)&en)) &&
        SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &dev)) &&
        SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &props)) && SUCCEEDED(IPropertyStore_GetValue(props, &name, &v)) &&
        v.vt == VT_LPWSTR && v.pwszVal)
        n = WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, (char *)out, (int)cap, NULL, NULL) - 1;  // without its 0
    PropVariantClear(&v);
    if (props) IPropertyStore_Release(props);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (SUCCEEDED(com)) CoUninitialize();
    return n > 0 ? (uint64_t)n : 0;
}

/* Setting a shortcut: while on, vein_key_captured reports the next key pressed (a virtual-key
 * code; *mods 1 Win, 2 Shift, 4 Alt, 8 Ctrl), read by polling the keyboard state. */
static int g_cap_on;
static unsigned char g_cap_prev[256];

static int cap_key(int vk) {
    return (vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z') || (vk >= VK_F1 && vk <= VK_F12) ||
           vk == VK_SPACE || vk == VK_TAB || vk == VK_ESCAPE;
}

void vein_key_capture(uint32_t on) {
    g_cap_on = on != 0;
    for (int vk = 0; vk < 256; vk++) g_cap_prev[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;
}

int32_t vein_key_captured(uint32_t *mods) {
    if (!g_cap_on) return -1;
    for (int vk = 0; vk < 256; vk++) {
        if (!cap_key(vk)) continue;
        int down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        int fresh = down && !g_cap_prev[vk];
        g_cap_prev[vk] = (unsigned char)down;
        if (fresh) {
            *mods = ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000 ? 1 : 0) |
                    (GetAsyncKeyState(VK_SHIFT) & 0x8000 ? 2 : 0) | (GetAsyncKeyState(VK_MENU) & 0x8000 ? 4 : 0) |
                    (GetAsyncKeyState(VK_CONTROL) & 0x8000 ? 8 : 0);
            return vk;
        }
    }
    return -1;
}

/* Pausing. ponytail: on Windows the clock and the frames aren't paused yet: the recording
 * keeps going, so pause is a no-op until capture_win.c drops and retimes like capture_mac.m. */
static int g_paused_win;
void vein_rec_pause(uint32_t on) { g_paused_win = on != 0; }
// No live lens on Windows yet: the overlay outlines where the zoom is instead.
uint32_t vein_rec_lens(uint32_t on, double x, double y, double side, double round, double alpha, double sx, double sy,
                       double sside, double border, uint32_t rgb, double shadow, double shadow_alpha, double shadow_dy) {
    (void)on; (void)x; (void)y; (void)side; (void)round; (void)alpha; (void)sx; (void)sy; (void)sside;
    (void)border; (void)rgb; (void)shadow; (void)shadow_alpha; (void)shadow_dy;
    return 0;
}
uint32_t vein_rec_paused(void) { return g_paused_win ? 1u : 0u; }

#include <shlobj.h> /* DROPFILES */

/* Puts the file on the clipboard as a file (CF_HDROP), as Explorer's Copy does. 1 on success. */
uint32_t vein_copy_file(const uint8_t *path, uint64_t len) {
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, NULL, 0);
    if (n <= 0) return 0;
    SIZE_T bytes = sizeof(DROPFILES) + ((SIZE_T)n + 2) * sizeof(WCHAR);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!mem) return 0;
    DROPFILES *df = (DROPFILES *)GlobalLock(mem);
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    WCHAR *names = (WCHAR *)((char *)df + sizeof(DROPFILES));
    MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, names, n);
    for (int i = 0; i < n; i++) if (names[i] == L'/') names[i] = L'\\';
    GlobalUnlock(mem);
    if (!OpenClipboard(NULL)) { GlobalFree(mem); return 0; }
    EmptyClipboard();
    int ok = SetClipboardData(CF_HDROP, mem) != NULL;
    CloseClipboard();
    if (!ok) GlobalFree(mem);
    return ok ? 1 : 0;
}

