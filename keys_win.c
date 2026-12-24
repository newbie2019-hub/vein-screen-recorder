// Keyboard events on Windows for the keystroke visualizer: a low-level keyboard hook on its
// own thread while recording, drained by Blood like the cursor, and label text drawn with GDI
// for the export. The same functions and records as keys_mac.m. Keys only ever leave here
// through vein_keys_drain (Blood writes them to the recording's events.json): nothing in this
// file logs or stores them anywhere else.
//
// Password fields. Windows has no "secure input" switch to ask, as macOS has, so a second
// thread asks UI Automation whether the focused control is a password field (browsers, Win32,
// WPF and WinUI all say). A key is only handed on once that was false both before and after
// it; when the answer can't be had, the key is dropped. What this can't see: a password typed
// into a terminal, or into an app that draws its own fields and tells UI Automation nothing.
// Keys sent by other programs (a password manager typing for you) are never recorded.
// NOT YET RUN ON WINDOWS: it compiles against the mingw-w64 headers, nothing more.
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <objbase.h>
#include <uiautomationclient.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "keycodes_win.h"

double vein_rec_now(void);     // capture_win.c: seconds since the video started
int32_t vein_win_state(void);  // and the recorder's state

// Our own copies, so no GUID import library is needed (as in capture_win.c).
static const GUID V_CUIAutomation = {0xff48dba4, 0x60ef, 0x4201, {0xaa, 0x87, 0x54, 0x10, 0x3e, 0xef, 0x59, 0x4e}};
static const GUID V_IUIAutomation = {0x30cbe57d, 0xd9d0, 0x452a, {0xab, 0x13, 0x7a, 0xc5, 0xac, 0x48, 0x25, 0xee}};

// One event is EV doubles: t, kind (0 down, 1 up, 2 modifiers changed), key code (macOS's:
// keycodes_win.h), modifiers (1 the Windows key, 2 shift, 4 alt, 8 control: where macOS has
// cmd, shift, option, control), the character typed, and the key's own character.
enum { EV = 6, MAX_WAITING = 1024 };
enum { KM_ON = WM_APP + 1, KM_OFF };
enum { M_LSHIFT = 1, M_RSHIFT = 2, M_LCTRL = 4, M_RCTRL = 8, M_LALT = 16, M_RALT = 32, M_LWIN = 64, M_RWIN = 128 };
#define M_SHIFT (M_LSHIFT | M_RSHIFT)
#define M_CTRL (M_LCTRL | M_RCTRL)
#define M_ALT (M_LALT | M_RALT)
#define M_WIN (M_LWIN | M_RWIN)

// How often the focus is looked at, and how long a key waits before the look that clears it
// (so the app it went to has acted on the key before it: Tab into a password field).
#define LOOK_MS 40
#define SETTLE 0.06

// A key waiting for the password check.
typedef struct {
    double ev[EV];
    double at;   // when the hook saw it
    LONG secure; // what the last look before it found
} Waiting;

static SRWLOCK g_lock = SRWLOCK_INIT;
static double *g_ev;                 // checked events, for vein_keys_drain
static size_t g_len, g_cap, g_read;
static Waiting g_wait[MAX_WAITING];
static size_t g_nwait;
static volatile LONG g_secure = 1;   // the focus is in a password field, or nobody could say
static volatile LONG g_hooked, g_uia;
static HANDLE g_hook_thread, g_look_thread, g_ready, g_wake;
static DWORD g_hook_tid;
static unsigned g_down;              // modifier keys held (M_*); the hook thread's, like the next two
static int g_caps_held, g_caps_on;

static double now(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

static unsigned mod_bit(unsigned vk) {
    switch (vk) {
    case VK_LSHIFT: return M_LSHIFT;
    case VK_RSHIFT: return M_RSHIFT;
    case VK_LCONTROL: return M_LCTRL;
    case VK_RCONTROL: return M_RCTRL;
    case VK_LMENU: return M_LALT;
    case VK_RMENU: return M_RALT;
    case VK_LWIN: return M_LWIN;
    case VK_RWIN: return M_RWIN;
    }
    return 0;
}

// The character this key types in layout `hkl` with shift and caps lock as they are (and with
// AltGr when `altgr`); 0 for none.
// ponytail: a dead key types nothing here and the letter after it comes without its accent;
// keep the dead key and compose the pair if accented typing should read right.
static double typed_char(const KBDLLHOOKSTRUCT *k, int altgr, HKL hkl) {
    BYTE st[256] = {0};
    WCHAR ch[4];
    if (g_down & M_SHIFT) st[VK_SHIFT] = 0x80;
    if (g_caps_on) st[VK_CAPITAL] = 1;
    if (altgr) st[VK_CONTROL] = st[VK_MENU] = st[VK_LCONTROL] = st[VK_RMENU] = 0x80;
    // Flag 4 (Windows 10 1607 and later): leave the keyboard's own dead-key state alone, so
    // listening never changes what gets typed.
    int n = ToUnicodeEx(k->vkCode, k->scanCode, st, ch, 4, 4, hkl);
    if (n >= 2 && ch[0] >= 0xD800 && ch[0] < 0xDC00 && ch[1] >= 0xDC00 && ch[1] < 0xE000)
        return 0x10000 + ((ch[0] - 0xD800) << 10) + (ch[1] - 0xDC00);
    return n >= 1 ? ch[0] : 0;
}

static void on_event(const KBDLLHOOKSTRUCT *k) {
    int up = (k->flags & LLKHF_UP) != 0;
    unsigned vk = k->vkCode, bit = mod_bit(vk);
    double kind = up ? 1 : 0, typed = 0, base = 0;
    if (bit) {
        unsigned was = g_down;
        g_down = up ? g_down & ~bit : g_down | bit;
        if (g_down == was) return;  // a held modifier repeating
        kind = 2;
    } else if (vk == VK_CAPITAL) {
        int held = g_caps_held;
        g_caps_held = !up;
        if (up || held) return;
        g_caps_on = !g_caps_on;
        kind = 2;
    }
    int state = vein_win_state();
    // A recording that never started or already ended: stop listening until the next one.
    if (state < 1 || state > 3) {
        PostThreadMessageW(GetCurrentThreadId(), KM_OFF, 0, 0);
        return;
    }
    if (state != 2) return;  // nothing before the video's clock runs
    unsigned mods = (g_down & M_WIN ? 1 : 0) | (g_down & M_SHIFT ? 2 : 0) | (g_down & M_ALT ? 4 : 0) | (g_down & M_CTRL ? 8 : 0);
    if (kind == 0) {
        HKL hkl = GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(), NULL));
        if (!hkl) hkl = GetKeyboardLayout(0);
        if ((g_down & M_ALT) && (g_down & (M_CTRL | M_RALT))) {
            // AltGr, which Windows sends as Ctrl+Alt: where the layout has a character for
            // it ("@" on AltGr+Q), that was typing, not a shortcut.
            typed = typed_char(k, 1, hkl);
            if (typed >= 32) mods &= ~12u;
            else typed = 0;
        } else if (!(g_down & (M_CTRL | M_ALT | M_WIN))) {
            typed = typed_char(k, 0, hkl);
        }
        base = (double)(MapVirtualKeyExW(vk, MAPVK_VK_TO_CHAR, hkl) & 0x7FFFFFFF);  // the top bit marks a dead key
    }
    // The event's own time (milliseconds on the tick count), not when this hook got to run.
    double lag = (double)(DWORD)(GetTickCount() - k->time) / 1000.0;
    if (!(lag >= 0 && lag < 1)) lag = 0;
    AcquireSRWLockExclusive(&g_lock);
    if (g_nwait < MAX_WAITING) {  // full when the password check is stuck: dropped
        Waiting *w = &g_wait[g_nwait++];
        w->ev[0] = vein_rec_now() - lag;
        w->ev[1] = kind;
        w->ev[2] = (double)mac_key_code(vk, (k->flags & LLKHF_EXTENDED) != 0);
        w->ev[3] = (double)mods;
        w->ev[4] = typed;
        w->ev[5] = base;
        w->at = now();
        w->secure = g_secure;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// Listen-only: every key goes on to whoever is next.
static LRESULT CALLBACK on_key(int code, WPARAM wp, LPARAM lp) {
    const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
    if (code == HC_ACTION && !(k->flags & LLKHF_INJECTED)) on_event(k);
    return CallNextHookEx(NULL, code, wp, lp);
}

static unsigned held_now(void) {
    static const int vks[8] = {VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN};
    unsigned d = 0;
    for (int i = 0; i < 8; i++) if (GetAsyncKeyState(vks[i]) & 0x8000) d |= 1u << i;
    return d;
}

// The hook lives on this thread: Windows calls it from this message loop, so nothing here
// may be slow (every key press in every app waits for it).
static DWORD WINAPI hook_main(void *unused) {
    (void)unused;
    MSG m;
    HHOOK hook = NULL;
    PeekMessageW(&m, NULL, WM_USER, WM_USER, PM_NOREMOVE);  // makes this thread's message queue
    SetEvent(g_ready);
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message != KM_ON && m.message != KM_OFF) continue;
        if (m.message == KM_ON && !hook) {
            g_down = held_now();
            g_caps_held = 0;
            hook = SetWindowsHookExW(WH_KEYBOARD_LL, on_key, GetModuleHandleW(NULL), 0);
        } else if (m.message == KM_OFF && hook) {
            UnhookWindowsHookEx(hook);
            hook = NULL;
        }
        InterlockedExchange(&g_hooked, hook != NULL);
        SetEvent(g_ready);
    }
    return 0;
}

// 1 when the focused control is a password field, or when that can't be found out.
static LONG focus_is_password(IUIAutomation *uia) {
    IUIAutomationElement *el = NULL;
    BOOL pw = TRUE;
    if (FAILED(IUIAutomation_GetFocusedElement(uia, &el)) || !el) return 1;
    if (FAILED(IUIAutomationElement_get_CurrentIsPassword(el, &pw))) pw = TRUE;
    IUIAutomationElement_Release(el);
    return pw != FALSE;
}

// Looks at the focus while keys are listened for, and hands on the waiting keys it clears.
static DWORD WINAPI look_main(void *unused) {
    (void)unused;
    IUIAutomation *uia = NULL;
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(&V_CUIAutomation, NULL, CLSCTX_INPROC_SERVER, &V_IUIAutomation, (void **)&uia))) uia = NULL;
    InterlockedExchange(&g_uia, uia != NULL);
    SetEvent(g_ready);
    while (uia) {
        if (!g_hooked && !g_nwait) {
            WaitForSingleObject(g_wake, INFINITE);  // until vein_keys_start
            continue;
        }
        Sleep(LOOK_MS);
        if (!g_nwait && vein_win_state() != 2) continue;
        double t = now();
        LONG secure = focus_is_password(uia);
        AcquireSRWLockExclusive(&g_lock);
        size_t keep = 0;
        for (size_t i = 0; i < g_nwait; i++) {
            Waiting *w = &g_wait[i];
            if (w->at + SETTLE > t) {  // this look came too soon after it
                g_wait[keep++] = *w;
                continue;
            }
            if (w->secure || secure) continue;
            if (g_len + EV > g_cap) {
                size_t cap = g_cap ? g_cap * 2 : 1024 * EV;
                double *n = realloc(g_ev, cap * sizeof *n);
                if (n) {
                    g_ev = n;
                    g_cap = cap;
                }
            }
            if (g_len + EV <= g_cap) {
                memcpy(g_ev + g_len, w->ev, sizeof w->ev);
                g_len += EV;
            }
        }
        g_nwait = keep;
        InterlockedExchange(&g_secure, secure);
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return 0;
}

// Windows asks no permission for this (macOS: Input Monitoring).
uint32_t vein_keys_available(void) { return 1; }
uint32_t vein_keys_request(void) { return 1; }

// Starts listening (keys are kept only while a recording runs). 0 when listening, -2 when the
// hook couldn't be set, or when UI Automation isn't there to tell password fields apart.
int32_t vein_keys_start(void) {
    AcquireSRWLockExclusive(&g_lock);
    g_len = g_read = g_nwait = 0;
    ReleaseSRWLockExclusive(&g_lock);
    if (g_hooked) return 0;
    if (!g_ready) {
        g_ready = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!g_ready || !g_wake) return -2;
    }
    if (!g_look_thread) {
        ResetEvent(g_ready);
        g_look_thread = CreateThread(NULL, 0, look_main, NULL, 0, NULL);
        if (g_look_thread) WaitForSingleObject(g_ready, 5000);
    }
    if (!g_uia) {
        fprintf(stderr, "vein: keystrokes are off: UI Automation, which tells password fields apart, isn't available\n");
        return -2;
    }
    if (!g_hook_thread) {
        ResetEvent(g_ready);
        g_hook_thread = CreateThread(NULL, 0, hook_main, NULL, 0, &g_hook_tid);
        if (!g_hook_thread) return -2;
        WaitForSingleObject(g_ready, 5000);
    }
    g_caps_on = GetKeyState(VK_CAPITAL) & 1;
    InterlockedExchange(&g_secure, 1);  // until the first look says otherwise
    ResetEvent(g_ready);
    if (!PostThreadMessageW(g_hook_tid, KM_ON, 0, 0)) return -2;
    WaitForSingleObject(g_ready, 2000);
    if (!g_hooked) return -2;
    SetEvent(g_wake);
    return 0;
}

// Stops listening. What was captured stays until it's drained (keys from the last moment
// are still being checked, and arrive a tenth of a second later).
void vein_keys_stop(void) {
    if (!g_hooked) return;
    ResetEvent(g_ready);
    if (PostThreadMessageW(g_hook_tid, KM_OFF, 0, 0)) WaitForSingleObject(g_ready, 1000);
}

// Moves events captured since the last call into `out`, six doubles each (see EV above).
// Returns how many events it wrote.
uint64_t vein_keys_drain(double *out, uint64_t cap) {
    AcquireSRWLockExclusive(&g_lock);
    size_t avail = (g_len - g_read) / EV;
    uint64_t n = avail < cap / EV ? avail : cap / EV;
    if (n) memcpy(out, g_ev + g_read, (size_t)n * EV * sizeof(double));
    g_read += (size_t)n * EV;
    if (g_read == g_len) g_read = g_len = 0;
    ReleaseSRWLockExclusive(&g_lock);
    return n;
}

// ---- label text ----

// Draws `label` in `font` (a font family like "Consolas"; empty for Segoe UI Semibold) at `px`
// pixels as 8-bit coverage, rows top to bottom, and reports its size. The pixels are copied
// into `out` when it has room for them (pass none to measure). Height depends only on the
// font and size, so every label sits on the same baseline. Returns 0, or -1 if it can't be
// drawn. Characters the font lacks (⌘ ⌥ ⌫ ...) come from Segoe UI Symbol.
// ponytail: GDI's grey antialiasing, whole-pixel sizes, nothing cached but the fonts.
// DirectWrite (which needs hand-written C declarations: its SDK header is C++ only) would
// give sharper small text and colour emoji; cache labels if exports with lots of typing crawl.
int32_t vein_keys_text(const uint8_t *label, uint64_t len, const uint8_t *font, uint64_t font_len, double px,
                       uint8_t *out, uint64_t cap, uint32_t *w, uint32_t *h) {
    enum { MAX_TEXT = 1024 };
    static HDC dc;
    static HFONT fonts[2];  // the font asked for, and the one with the symbols
    static wchar_t face[LF_FACESIZE];
    static int size;
    wchar_t text[MAX_TEXT], name[LF_FACESIZE] = L"";
    WORD has[2][MAX_TEXT];
    *w = *h = 0;
    if (!(px >= 1 && px <= 512) || len > INT_MAX || font_len > INT_MAX) return -1;
    int n = len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)label, (int)len, text, MAX_TEXT) : 0;
    int fn = font_len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)font, (int)font_len, name, LF_FACESIZE - 1) : 0;
    if ((len && n <= 0) || (font_len && fn <= 0)) return -1;  // too long, or not text
    name[fn] = 0;
    int ipx = (int)(px + 0.5);
    if (!dc) dc = CreateCompatibleDC(NULL);
    if (!dc) return -1;
    if (!fonts[0] || ipx != size || wcscmp(name, face) != 0) {
        for (int i = 0; i < 2; i++) {
            if (fonts[i]) DeleteObject(fonts[i]);
            // A negative height is the font's size (its em), as CoreText takes it.
            fonts[i] = CreateFontW(-ipx, 0, 0, 0, i == 0 && !fn ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                   CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                   i == 1 ? L"Segoe UI Symbol" : fn ? name : L"Segoe UI");
        }
        size = ipx;
        wcscpy(face, name);
    }
    if (!fonts[0] || !fonts[1]) return -1;

    // Which font draws each character: the first that has it (the asked-for one when neither
    // does; the second half of a pair goes with its first).
    HGDIOBJ old_font = SelectObject(dc, fonts[1]);
    if (n) GetGlyphIndicesW(dc, text, n, has[1], GGI_MARK_NONEXISTING_GLYPHS);
    SelectObject(dc, fonts[0]);
    if (n) GetGlyphIndicesW(dc, text, n, has[0], GGI_MARK_NONEXISTING_GLYPHS);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    unsigned char which[MAX_TEXT];
    for (int i = 0; i < n; i++) {
        if (i > 0 && text[i] >= 0xDC00 && text[i] < 0xE000) which[i] = which[i - 1];
        else which[i] = has[0][i] == 0xFFFF && has[1][i] != 0xFFFF;
    }
    // Runs of one font, measured, then drawn left to right on one baseline.
    int starts[MAX_TEXT + 1], widths[MAX_TEXT], runs = 0;
    long total = 0;
    for (int i = 0; i < n; i++) {
        if (i == 0 || which[i] != which[i - 1]) starts[runs++] = i;
        starts[runs] = i + 1;
    }
    for (int r = 0; r < runs; r++) {
        SIZE sz = {0, 0};
        SelectObject(dc, fonts[which[starts[r]]]);
        GetTextExtentPoint32W(dc, text + starts[r], starts[r + 1] - starts[r], &sz);
        widths[r] = sz.cx;
        total += sz.cx;
    }
    // A pixel of room each side for the soft edges.
    long bw = total + 2, bh = tm.tmHeight + 2;
    int32_t result = -1;
    if (bw <= 8192 && bh <= 8192) {
        result = 0;
        *w = (uint32_t)bw;
        *h = (uint32_t)bh;
        if (cap >= (uint64_t)bw * (uint64_t)bh) {
            BITMAPINFO bi = {.bmiHeader = {.biSize = sizeof(BITMAPINFOHEADER), .biWidth = bw, .biHeight = -bh,  // top row first
                                           .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB}};
            uint8_t *bits = NULL;
            HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);  // starts black
            if (bmp) {
                HGDIOBJ old_bmp = SelectObject(dc, bmp);
                SetTextColor(dc, RGB(255, 255, 255));
                SetBkMode(dc, TRANSPARENT);
                SetTextAlign(dc, TA_LEFT | TA_BASELINE);
                int x = 1;
                for (int r = 0; r < runs; r++) {
                    SelectObject(dc, fonts[which[starts[r]]]);
                    TextOutW(dc, x, 1 + tm.tmAscent, text + starts[r], starts[r + 1] - starts[r]);
                    x += widths[r];
                }
                GdiFlush();
                // White on black: any channel is the coverage.
                for (size_t i = 0; i < (size_t)bw * (size_t)bh; i++) out[i] = bits[4 * i + 1];
                SelectObject(dc, old_bmp);
                DeleteObject(bmp);
            } else {
                result = -1;
                *w = *h = 0;
            }
        }
    }
    SelectObject(dc, old_font);
    return result;
}
