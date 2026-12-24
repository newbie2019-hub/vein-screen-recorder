// The notification-area (tray) icon on Windows: capture_mac.m's menu bar item. A ring with a
// dot, red while recording, with the time in its tooltip. A click opens a menu whose choice
// vein_menu_take hands to the app: 1 record/stop, 2 show/hide the toolbar, 3 open Vein, 4 quit.
// The icon has its own thread and hidden window, so it works whatever the app's windows are
// doing; Blood only leaves it the state to show.
// NOT YET RUN ON WINDOWS: it compiles against the mingw-w64 headers, nothing more.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <shellapi.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { TM_CLICK = WM_APP + 1, TM_SHOW };

static SRWLOCK g_lock = SRWLOCK_INIT;
static int g_rec = -1, g_bar = -1;  // what Blood last said: recording, the toolbar is showing
static long g_secs = -1;            // whole seconds recorded, -1 when not recording
static char g_hints[2][64];         // the record and toolbar hotkeys, as text (UTF-8)
static volatile LONG g_act;         // the menu choice waiting for vein_menu_take
static volatile LONG g_shown;       // the icon is in the tray
static HWND g_wnd;
static HICON g_icons[2];            // idle, recording
static UINT g_taskbar_made;         // Explorer's "the taskbar is new" message: icons must be added again

// A ring with a dot in its middle, `n` pixels square, in one colour with soft edges.
static HICON make_icon(int n, uint8_t r, uint8_t g, uint8_t b) {
    BITMAPINFO bi = {.bmiHeader = {.biSize = sizeof(BITMAPINFOHEADER), .biWidth = n, .biHeight = -n, .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB}};
    uint8_t *px = NULL;
    HICON icon = NULL;
    HBITMAP colour = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    HBITMAP mask = CreateBitmap(n, n, 1, 1, NULL);  // unused beside the colour's own alpha, but required
    if (colour && mask) {
        double c = n / 2.0, dot = n * 0.22, in = n * 0.36, out = n * 0.47;
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                double d = hypot(x + 0.5 - c, y + 0.5 - c);
                double a = fmax(fmin(dot - d + 0.5, 1), fmin(fmin(d - in + 0.5, out - d + 0.5), 1));
                if (a < 0) a = 0;
                uint8_t *p = px + 4 * ((size_t)y * n + x);  // BGRA; an icon's colour isn't multiplied by its alpha
                p[0] = b;
                p[1] = g;
                p[2] = r;
                p[3] = (uint8_t)(255 * a + 0.5);
            }
        ICONINFO info = {.fIcon = TRUE, .hbmMask = mask, .hbmColor = colour};
        icon = CreateIconIndirect(&info);
    }
    if (colour) DeleteObject(colour);
    if (mask) DeleteObject(mask);
    return icon;
}

static NOTIFYICONDATAW icon_data(void) {
    NOTIFYICONDATAW d = {.cbSize = sizeof d, .hWnd = g_wnd, .uID = 1};
    return d;
}

// Puts the icon in the tray, or brings it up to date.
static void show(void) {
    AcquireSRWLockShared(&g_lock);
    int rec = g_rec > 0;
    long secs = g_secs;
    ReleaseSRWLockShared(&g_lock);
    NOTIFYICONDATAW d = icon_data();
    d.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    d.uCallbackMessage = TM_CLICK;
    d.hIcon = g_icons[rec];
    if (rec && secs >= 0) wsprintfW(d.szTip, L"Vein: recording %ld:%02ld", secs / 60, secs % 60);
    else wcscpy(d.szTip, L"Vein");
    // Explorer can restart, or not be up yet at login: then the icon has to be added (again).
    if (g_shown && Shell_NotifyIconW(NIM_MODIFY, &d)) return;
    InterlockedExchange(&g_shown, Shell_NotifyIconW(NIM_ADD, &d) != 0);
}

static void hide_at_exit(void) {
    NOTIFYICONDATAW d = icon_data();
    if (g_shown) Shell_NotifyIconW(NIM_DELETE, &d);
}

// "Start Recording<TAB>Ctrl+Alt+R": the hotkey sits at the menu's right edge.
static void add_item(HMENU menu, int id, const wchar_t *title, const char *hint) {
    wchar_t text[160], keys[64] = L"";
    MultiByteToWideChar(CP_UTF8, 0, hint, -1, keys, 64);
    keys[63] = 0;
    wcscpy(text, title);
    if (*keys) {
        wcscat(text, L"\t");
        wcscat(text, keys);
    }
    AppendMenuW(menu, MF_STRING, (UINT_PTR)id, text);
}

static void open_menu(HWND w) {
    char hints[2][64];
    AcquireSRWLockShared(&g_lock);
    int rec = g_rec > 0, bar = g_bar > 0;
    memcpy(hints, g_hints, sizeof hints);
    ReleaseSRWLockShared(&g_lock);
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    add_item(menu, 1, rec ? L"Stop Recording" : L"Start Recording", hints[0]);
    add_item(menu, 2, bar ? L"Hide Toolbar" : L"Show Toolbar", hints[1]);
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    add_item(menu, 3, L"Open Vein", "");
    add_item(menu, 4, L"Quit Vein", "");
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(w);  // or the menu stays up when the click lands elsewhere
    int choice = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, w, NULL);
    PostMessageW(w, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (choice > 0) InterlockedExchange(&g_act, choice);
}

static LRESULT CALLBACK on_message(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == TM_CLICK) {
        if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_RBUTTONUP) open_menu(w);
        return 0;
    }
    if (m == TM_SHOW || (g_taskbar_made && m == g_taskbar_made)) {
        if (m != TM_SHOW) InterlockedExchange(&g_shown, 0);
        show();
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static DWORD WINAPI tray_main(void *ready) {
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSW cls = {.lpfnWndProc = on_message, .hInstance = inst, .lpszClassName = L"VeinTray"};
    RegisterClassW(&cls);
    int n = GetSystemMetrics(SM_CXSMICON);
    if (n < 16) n = 16;
    g_icons[0] = make_icon(n, 0x9A, 0x9A, 0xA2);  // a grey that shows on a dark and on a light taskbar
    g_icons[1] = make_icon(n, 0xFF, 0x45, 0x3A);
    g_taskbar_made = RegisterWindowMessageW(L"TaskbarCreated");
    // Never shown. A top-level window (not a message-only one) so it hears "TaskbarCreated".
    g_wnd = CreateWindowExW(WS_EX_TOOLWINDOW, cls.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    SetEvent((HANDLE)ready);
    if (!g_wnd) return 0;
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
    return 0;
}

// Updates the tray icon (made on first use). `record_hint`, `bar_hint`: the hotkeys, shown
// beside their menu items.
void vein_menu_update(uint32_t recording, double secs, uint32_t bar_shown, const uint8_t *record_hint, uint64_t rlen,
                      const uint8_t *bar_hint, uint64_t blen) {
    static int started;
    if (!started) {
        started = 1;
        HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL);
        HANDLE thread = ready ? CreateThread(NULL, 0, tray_main, ready, 0, NULL) : NULL;
        if (thread) {
            WaitForSingleObject(ready, 5000);
            CloseHandle(thread);
            atexit(hide_at_exit);  // or the icon lingers until the mouse passes over it
        }
        if (ready) CloseHandle(ready);
    }
    if (!g_wnd) return;
    long whole = recording ? (long)secs : -1;
    if (rlen > 63) rlen = 63;
    if (blen > 63) blen = 63;
    AcquireSRWLockExclusive(&g_lock);
    int changed = (int)recording != g_rec || whole != g_secs;
    g_rec = (int)recording;
    g_secs = whole;
    g_bar = (int)bar_shown;
    memset(g_hints, 0, sizeof g_hints);
    memcpy(g_hints[0], record_hint, (size_t)rlen);
    memcpy(g_hints[1], bar_hint, (size_t)blen);
    ReleaseSRWLockExclusive(&g_lock);
    // The menu is built when it opens; only the icon and its tooltip need telling.
    if (changed || !g_shown) PostMessageW(g_wnd, TM_SHOW, 0, 0);
}

// The menu action chosen since the last call, or 0.
uint32_t vein_menu_take(void) { return (uint32_t)InterlockedExchange(&g_act, 0); }
