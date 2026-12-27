// Win32 notification-area (system tray) shim for ClashLite.
//
// Owns a small hidden top-level window that:
//   * shows the notification-area icon and tooltip;
//   * turns a left click (or a tray-menu "Open") into CL_EVENT_OPEN_PANEL;
//   * offers a compact right-click menu with Open and Exit;
//   * queues events from the tray, global hotkey (Alt+C) and the mihomo process watcher,
//     then wakes the Blood UI loop through the `ui` package's `ui_win_post_wake`.
//
// All application state and rendering stay in Blood; this file is only the tray integration.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CL_ICON_ID 101
#define CL_TRAY_UID 1u
#define CL_TRAY_CALLBACK (WM_APP + 0x51u)
#define CL_TRAY_REFRESH (WM_APP + 0x52u)
#define CL_TRAY_STOP (WM_APP + 0x53u)
#define CL_TRAY_SHOW (WM_APP + 0x54u)
#define CL_HOTKEY_ID 1
#define CL_EVENT_QUEUE_CAP 64u

// Keep in sync with platform.blood.
#define CL_EVENT_NONE 0
#define CL_EVENT_OPEN_PANEL (-1)
#define CL_EVENT_QUIT (-2)
#define CL_EVENT_CORE_EXIT (-3)
#define CL_EVENT_SHOW_PANEL (-4)

extern uint64_t ui_win_post_wake(uint64_t host);
extern uint64_t ui_win_hwnd_for_host(uint64_t host);

static const wchar_t CL_TRAY_CLASS[] = L"ClashLiteTrayWindowClass";
static const wchar_t CL_TRAY_TITLE[] = L"ClashLite Tray";

static HANDLE g_thread = NULL;
static HANDLE g_started = NULL;
static HWND g_hwnd = NULL;
static HICON g_icon = NULL;
static bool g_icon_owned = false;
static bool g_icon_added = false;
static bool g_class_registered = false;
static bool g_hotkey_registered = false;
static UINT g_taskbar_created = 0;

static SRWLOCK g_lock = SRWLOCK_INIT;
static uint64_t g_host = 0u;
static wchar_t g_tip[128] = L"ClashLite";
static int32_t g_events[CL_EVENT_QUEUE_CAP];
static uint32_t g_head = 0u;
static uint32_t g_tail = 0u;
static uint32_t g_count = 0u;

static bool utf8_to_wide(const char *src, size_t src_len, wchar_t **out, size_t *out_len) {
    if (out == NULL) return false;
    *out = NULL;
    if (out_len != NULL) *out_len = 0u;
    if (src == NULL) {
        wchar_t *empty = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(wchar_t));
        if (empty == NULL) return false;
        *out = empty;
        return true;
    }
    if (src_len > (size_t)INT32_MAX / 2u) return false;
    int need = MultiByteToWideChar(CP_UTF8, 0, src, (int)src_len, NULL, 0);
    if (need < 0) return false;
    wchar_t *buf = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((size_t)need + 1u) * sizeof(wchar_t));
    if (buf == NULL) return false;
    if (need > 0) {
        int got = MultiByteToWideChar(CP_UTF8, 0, src, (int)src_len, buf, need);
        if (got <= 0) {
            HeapFree(GetProcessHeap(), 0, buf);
            return false;
        }
    }
    *out = buf;
    if (out_len != NULL) *out_len = (size_t)need;
    return true;
}

static void wake_host(void) {
    AcquireSRWLockShared(&g_lock);
    uint64_t host = g_host;
    ReleaseSRWLockShared(&g_lock);
    if (host != 0u) (void)ui_win_post_wake(host);
}

static void tray_enqueue(int32_t event) {
    AcquireSRWLockExclusive(&g_lock);
    if (g_count == CL_EVENT_QUEUE_CAP) {
        g_head = (g_head + 1u) % CL_EVENT_QUEUE_CAP;
        g_count--;
    }
    g_events[g_tail] = event;
    g_tail = (g_tail + 1u) % CL_EVENT_QUEUE_CAP;
    g_count++;
    ReleaseSRWLockExclusive(&g_lock);
    wake_host();
}

// Called by the process watcher in sys_win.c when the mihomo process exits.
void cl_tray_notify_core_exit(void) {
    tray_enqueue(CL_EVENT_CORE_EXIT);
}

static bool tray_add_icon(void) {
    if (g_hwnd == NULL || g_icon == NULL) return false;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = CL_TRAY_UID;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = CL_TRAY_CALLBACK;
    nid.hIcon = g_icon;
    AcquireSRWLockShared(&g_lock);
    wcsncpy(nid.szTip, g_tip, ARRAYSIZE(nid.szTip) - 1u);
    ReleaseSRWLockShared(&g_lock);
    return Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

static void tray_update_tip(void) {
    if (g_hwnd == NULL) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = CL_TRAY_UID;
    nid.uFlags = NIF_TIP | NIF_SHOWTIP;
    AcquireSRWLockShared(&g_lock);
    wcsncpy(nid.szTip, g_tip, ARRAYSIZE(nid.szTip) - 1u);
    ReleaseSRWLockShared(&g_lock);
    if (g_icon_added) (void)Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void tray_remove_icon(void) {
    if (!g_icon_added || g_hwnd == NULL) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = CL_TRAY_UID;
    (void)Shell_NotifyIconW(NIM_DELETE, &nid);
    g_icon_added = false;
}

static void tray_show_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (menu == NULL) return;
    AppendMenuW(menu, MF_STRING, 1u, L"Open ClashLite");
    AppendMenuW(menu, MF_SEPARATOR, 0u, NULL);
    AppendMenuW(menu, MF_STRING, 2u, L"Exit ClashLite");
    POINT pt;
    if (!GetCursorPos(&pt)) {
        pt.x = 0;
        pt.y = 0;
    }
    (void)SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenu(
        menu,
        TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD,
        pt.x, pt.y, 0, hwnd, NULL
    );
    (void)PostMessageW(hwnd, WM_NULL, 0u, 0);
    (void)DestroyMenu(menu);
    if (cmd == 1u) tray_enqueue(CL_EVENT_OPEN_PANEL);
    else if (cmd == 2u) tray_enqueue(CL_EVENT_QUIT);
}

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbar_created != 0u && msg == g_taskbar_created) {
        g_icon_added = false;
        g_icon_added = tray_add_icon();
        return 0;
    }
    switch (msg) {
        case WM_HOTKEY:
            if (wp == CL_HOTKEY_ID) tray_enqueue(CL_EVENT_OPEN_PANEL);
            return 0;
        case CL_TRAY_REFRESH:
            tray_update_tip();
            return 0;
        case CL_TRAY_SHOW:
            tray_enqueue(CL_EVENT_SHOW_PANEL);
            return 0;
        case CL_TRAY_STOP:
            if (g_hotkey_registered) {
                UnregisterHotKey(hwnd, CL_HOTKEY_ID);
                g_hotkey_registered = false;
            }
            tray_remove_icon();
            DestroyWindow(hwnd);
            return 0;
        case CL_TRAY_CALLBACK: {
            UINT ev = (UINT)LOWORD(lp);
            if (ev == WM_LBUTTONUP) {
                tray_enqueue(CL_EVENT_OPEN_PANEL);
            } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                tray_show_menu(hwnd);
            }
            return 0;
        }
        case WM_CLOSE:
            tray_remove_icon();
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static int tray_create(void) {
    HINSTANCE inst = GetModuleHandleW(NULL);
    if (!g_class_registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = tray_wnd_proc;
        wc.hInstance = inst;
        wc.lpszClassName = CL_TRAY_CLASS;
        if (RegisterClassExW(&wc) != 0u) {
            g_class_registered = true;
        } else if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g_class_registered = true;
        } else {
            return 0;
        }
    }
    if (g_hwnd == NULL) {
        g_hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW,
            CL_TRAY_CLASS,
            CL_TRAY_TITLE,
            WS_OVERLAPPED,
            0, 0, 0, 0,
            NULL, NULL, inst, NULL
        );
        if (g_hwnd == NULL) return 0;
        g_hotkey_registered = RegisterHotKey(g_hwnd, CL_HOTKEY_ID, MOD_ALT | MOD_NOREPEAT, 'C') != FALSE;
    }
    if (g_taskbar_created == 0u) {
        g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    }
    // The panel is a standard taskbar window while open, and "收起" hides it to this tray icon.
    if (g_icon == NULL) {
        g_icon = (HICON)LoadImageW(
            inst,
            MAKEINTRESOURCEW(CL_ICON_ID),
            IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR
        );
        g_icon_owned = g_icon != NULL;
        if (g_icon == NULL) g_icon = LoadIconW(NULL, IDI_APPLICATION);
    }
    if (g_icon_added) {
        tray_update_tip();
        return 1;
    }
    g_icon_added = tray_add_icon();
    return g_icon_added ? 1 : 0;
}

// Bring the already-running instance's panel to the foreground (called by a second launch).
int32_t cl_tray_request_show(void) {
    HWND hwnd = FindWindowW(CL_TRAY_CLASS, NULL);
    if (hwnd == NULL) return 0;
    return PostMessageW(hwnd, CL_TRAY_SHOW, 0u, 0) ? 1 : 0;
}

static DWORD WINAPI tray_thread(void *unused) {
    (void)unused;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int ok = tray_create();
    if (g_started != NULL) SetEvent(g_started);
    if (!ok) return 1;
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    tray_remove_icon();
    if (g_icon != NULL) {
        if (g_icon_owned) (void)DestroyIcon(g_icon);
        g_icon = NULL;
        g_icon_owned = false;
    }
    if (g_hwnd != NULL) {
        (void)DestroyWindow(g_hwnd);
        g_hwnd = NULL;
    }
    return 0;
}

void cl_tray_start(void) {
    if (g_thread != NULL) return;
    g_started = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_started == NULL) return;
    g_thread = CreateThread(NULL, 0, tray_thread, NULL, 0, NULL);
    if (g_thread != NULL) {
        (void)WaitForSingleObject(g_started, 3000u);
    }
}

// Wake the UI host from any thread (used by the background worker).
uint64_t cl_tray_wake(uint64_t host) {
    return ui_win_post_wake(host);
}

// Anchor the panel to the bottom-right corner of the monitor's work area, above the taskbar,
// and bring it to the foreground for touch input.
int32_t cl_panel_place(uint64_t host) {
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    if (hwnd == NULL || !IsWindow(hwnd)) return 0;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    RECT work;
    if (mon != NULL && GetMonitorInfoW(mon, &mi)) {
        work = mi.rcWork;
    } else {
        work.left = 0; work.top = 0;
        work.right = GetSystemMetrics(SM_CXSCREEN);
        work.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    RECT rc;
    if (!GetWindowRect(hwnd, &rc)) return 0;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    int margin = 24;
    int x = work.right - w - margin;
    int y = work.bottom - h - margin;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;
    SetWindowPos(hwnd, HWND_TOP, x, y, 0, 0, SWP_NOSIZE | SWP_SHOWWINDOW);
    (void)SetForegroundWindow(hwnd);
    return 1;
}

// True when the panel window is currently visible on screen.
int32_t cl_panel_visible(uint64_t host) {
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    return (hwnd != NULL && IsWindowVisible(hwnd)) ? 1 : 0;
}

// Collapse the app to a taskbar button (never hide it with no tray icon to restore it).
int32_t cl_panel_minimize(uint64_t host) {
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    if (hwnd == NULL || !IsWindow(hwnd)) return 0;
    if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
    ShowWindow(hwnd, SW_MINIMIZE);
    return 1;
}

// ---------------------------------------------------------------------------------------------
// Touch adaptation: the Blood UI shell only consumes mouse/wheel messages, while Windows turns
// finger input into promoted mouse messages (no wheel). Subclass the panel window so a vertical
// finger drag becomes EV_SCROLL content-motion events (matching the host wire's 1/16 pt units),
// cancels the pending press so the row under the finger does not click, and coasts with a short
// decaying momentum timer after release. Touch taps still go through to the shell unchanged.
// ---------------------------------------------------------------------------------------------

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

#define CL_EV_SCROLL 6u
#define CL_EV_BLUR 12u
#define CL_TOUCH_SLOP_PT 10.0
#define CL_TOUCH_TIMER_ID 0x5A11u
#define CL_TOUCH_TIMER_MS 16u

static WNDPROC g_touch_old_proc = NULL;
static HWND g_touch_hwnd = NULL;
static uint64_t g_touch_host = 0u;
static bool g_touch_down = false;
static bool g_touch_scrolling = false;
static int g_touch_start_x = 0;
static int g_touch_start_y = 0;
static int g_touch_last_y = 0;
static ULONGLONG g_touch_last_tick = 0u;
static double g_touch_vel_pt_ms = 0.0;
static double g_momentum_vel_pt_ms = 0.0;
static bool g_momentum_on = false;

static bool touch_message_is_finger(void) {
    ULONG_PTR info = GetMessageExtraInfo();
    return (info & (ULONG_PTR)0xFFFFFF00u) == (ULONG_PTR)0xFF515700u;
}

static double touch_dpi_scale(HWND hwnd) {
    UINT dpi = 96u;
    if (hwnd != NULL) {
        UINT got = GetDpiForWindow(hwnd);
        if (got >= 48u && got <= 960u) dpi = got;
    }
    return (double)dpi / 96.0;
}

static void touch_post_scroll_pt(double content_dy_pt) {
    if (g_touch_host == 0u || !isfinite(content_dy_pt) || content_dy_pt == 0.0) return;
    double scaled = content_dy_pt * 16.0;
    if (scaled > 160000000.0) scaled = 160000000.0;
    if (scaled < -160000000.0) scaled = -160000000.0;
    (void)blood_ui_post_event(g_touch_host, (uint64_t)CL_EV_SCROLL, 0u, 0, (int64_t)llround(scaled));
}

static void touch_stop_momentum(HWND hwnd) {
    if (g_momentum_on && hwnd != NULL) (void)KillTimer(hwnd, (UINT_PTR)CL_TOUCH_TIMER_ID);
    g_momentum_on = false;
    g_momentum_vel_pt_ms = 0.0;
}

static void touch_reset(HWND hwnd) {
    g_touch_down = false;
    g_touch_scrolling = false;
    g_touch_vel_pt_ms = 0.0;
    touch_stop_momentum(hwnd);
}

static LRESULT CALLBACK panel_touch_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC old = g_touch_old_proc;
    if (old == NULL) return DefWindowProcW(hwnd, msg, wp, lp);

    if (msg == WM_LBUTTONDOWN && touch_message_is_finger()) {
        LRESULT r = CallWindowProcW(old, hwnd, msg, wp, lp);
        touch_stop_momentum(hwnd);
        g_touch_down = true;
        g_touch_scrolling = false;
        g_touch_start_x = (int)(short)LOWORD(lp);
        g_touch_start_y = (int)(short)HIWORD(lp);
        g_touch_last_y = g_touch_start_y;
        g_touch_last_tick = GetTickCount64();
        g_touch_vel_pt_ms = 0.0;
        return r;
    }

    if (msg == WM_MOUSEMOVE && g_touch_down) {
        int x = (int)(short)LOWORD(lp);
        int y = (int)(short)HIWORD(lp);
        double scale = touch_dpi_scale(hwnd);
        ULONGLONG now = GetTickCount64();
        bool began = false;
        if (!g_touch_scrolling) {
            double dy_pt = (double)(y - g_touch_start_y) / scale;
            double dx_pt = (double)(x - g_touch_start_x) / scale;
            if (fabs(dy_pt) >= CL_TOUCH_SLOP_PT && fabs(dy_pt) > fabs(dx_pt)) {
                began = true;
                g_touch_scrolling = true;
                g_touch_last_y = g_touch_start_y;
                g_touch_last_tick = now;
                g_touch_vel_pt_ms = 0.0;
            }
        }
        LRESULT r = CallWindowProcW(old, hwnd, msg, wp, lp);
        if (g_touch_scrolling) {
            if (began) {
                // Cancel the pressed control (same cancel the mobile hosts send before a drag scroll).
                (void)blood_ui_post_event(g_touch_host, (uint64_t)CL_EV_BLUR, 0u, 0, 0);
            }
            double dy_pt = (double)(y - g_touch_last_y) / scale;
            ULONGLONG dt = now - g_touch_last_tick;
            if (dt == 0u) dt = 1u;
            if (!began && dt <= 120u) {
                double inst = dy_pt / (double)dt;
                g_touch_vel_pt_ms = g_touch_vel_pt_ms * 0.55 + inst * 0.45;
            } else if (dt > 120u) {
                g_touch_vel_pt_ms = 0.0;
            }
            g_touch_last_y = y;
            g_touch_last_tick = now;
            if (dy_pt != 0.0) touch_post_scroll_pt(dy_pt);
        }
        return r;
    }

    if (msg == WM_LBUTTONUP && g_touch_down) {
        bool was_scrolling = g_touch_scrolling;
        ULONGLONG age = GetTickCount64() - g_touch_last_tick;
        double vel = g_touch_vel_pt_ms;
        touch_reset(hwnd);
        if (was_scrolling) {
            if (GetCapture() == hwnd) (void)ReleaseCapture();
            if (age <= 80u && fabs(vel) >= 0.04 && fabs(vel) <= 6.0) {
                g_momentum_vel_pt_ms = vel;
                g_momentum_on = SetTimer(hwnd, (UINT_PTR)CL_TOUCH_TIMER_ID, CL_TOUCH_TIMER_MS, NULL) != 0u;
            }
            return 0; // swallow the lift so the finger drag never clicks a row
        }
        return CallWindowProcW(old, hwnd, msg, wp, lp);
    }

    if (msg == WM_TIMER && wp == (WPARAM)CL_TOUCH_TIMER_ID && g_momentum_on) {
        double step = g_momentum_vel_pt_ms * (double)CL_TOUCH_TIMER_MS;
        g_momentum_vel_pt_ms *= 0.92;
        if (fabs(g_momentum_vel_pt_ms) < 0.015) {
            touch_stop_momentum(hwnd);
            return 0;
        }
        touch_post_scroll_pt(step);
        return 0;
    }

    if ((msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) && g_touch_down) {
        touch_reset(hwnd);
    }
    return CallWindowProcW(old, hwnd, msg, wp, lp);
}

// Install the touch-drag subclass on the Blood panel window (call once the UI host handle exists).
int32_t cl_touch_attach(uint64_t host) {
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    if (hwnd == NULL || !IsWindow(hwnd)) return 0;
    if (g_touch_hwnd == hwnd && g_touch_old_proc != NULL) {
        g_touch_host = host;
        return 1;
    }
    LONG_PTR prev = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)panel_touch_proc);
    if (prev == 0) return 0;
    if ((WNDPROC)prev == panel_touch_proc) return 1;
    g_touch_old_proc = (WNDPROC)prev;
    g_touch_hwnd = hwnd;
    g_touch_host = host;
    touch_reset(hwnd);
    return 1;
}

void cl_tray_handoff(uint64_t host) {
    AcquireSRWLockExclusive(&g_lock);
    g_host = host;
    ReleaseSRWLockExclusive(&g_lock);
}

void cl_tray_set_tip(const char *utf8) {
    size_t len = utf8 != NULL ? strlen(utf8) : 0u;
    wchar_t *wide = NULL;
    size_t wide_len = 0u;
    if (!utf8_to_wide(utf8, len, &wide, &wide_len)) return;
    AcquireSRWLockExclusive(&g_lock);
    size_t n = wide_len < ARRAYSIZE(g_tip) - 1u ? wide_len : ARRAYSIZE(g_tip) - 1u;
    wmemcpy(g_tip, wide, n);
    g_tip[n] = L'\0';
    ReleaseSRWLockExclusive(&g_lock);
    HeapFree(GetProcessHeap(), 0, wide);
    if (g_hwnd != NULL) (void)PostMessageW(g_hwnd, CL_TRAY_REFRESH, 0u, 0);
}

void cl_tray_stop(void) {
    if (g_hwnd != NULL) (void)PostMessageW(g_hwnd, CL_TRAY_STOP, 0u, 0);
}

void cl_tray_join(void) {
    if (g_thread != NULL) {
        (void)WaitForSingleObject(g_thread, 5000u);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    if (g_started != NULL) {
        CloseHandle(g_started);
        g_started = NULL;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_host = 0u;
    g_head = 0u;
    g_tail = 0u;
    g_count = 0u;
    ReleaseSRWLockExclusive(&g_lock);
}

int32_t cl_tray_poll_event(void) {
    int32_t event = CL_EVENT_NONE;
    AcquireSRWLockExclusive(&g_lock);
    if (g_count > 0u) {
        event = g_events[g_head];
        g_head = (g_head + 1u) % CL_EVENT_QUEUE_CAP;
        g_count--;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return event;
}
