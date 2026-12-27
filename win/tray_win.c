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
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CL_ICON_ID 101
#define CL_TRAY_UID 1u
#define CL_TRAY_CALLBACK (WM_APP + 0x51u)
#define CL_TRAY_REFRESH (WM_APP + 0x52u)
#define CL_TRAY_STOP (WM_APP + 0x53u)
#define CL_HOTKEY_ID 1
#define CL_EVENT_QUEUE_CAP 64u

// Keep in sync with platform.blood.
#define CL_EVENT_NONE 0
#define CL_EVENT_OPEN_PANEL (-1)
#define CL_EVENT_QUIT (-2)
#define CL_EVENT_CORE_EXIT (-3)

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
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    (void)SetForegroundWindow(hwnd);
    return 1;
}

// True when the panel window is currently visible on screen.
int32_t cl_panel_visible(uint64_t host) {
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    return (hwnd != NULL && IsWindowVisible(hwnd)) ? 1 : 0;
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
