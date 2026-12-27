// Windows system shim for ClashLite: registry system proxy, single-instance mutex, mihomo process
// lifecycle and ShellExecute helpers. Sleep and localhost port probing live in Blood (`platform.blood`).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <wininet.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

int32_t cl_process_running(void);
void cl_tray_notify_core_exit(void);
int32_t cl_tray_request_show(void);

static const wchar_t CL_INET_KEY[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";
static HANDLE g_mutex = NULL;
static HANDLE g_proc = NULL;
static DWORD g_pid = 0u;
static volatile LONG g_proc_gen = 0;

typedef struct ProcWatch {
    HANDLE proc;
    LONG gen;
} ProcWatch;

static DWORD WINAPI proc_watch_thread(LPVOID param) {
    ProcWatch *w = (ProcWatch *)param;
    if (w == NULL) return 0u;
    HANDLE proc = w->proc;
    LONG gen = w->gen;
    HeapFree(GetProcessHeap(), 0, w);
    if (proc != NULL) {
        (void)WaitForSingleObject(proc, INFINITE);
        CloseHandle(proc);
    }
    if (InterlockedCompareExchange(&g_proc_gen, gen, gen) == gen) {
        cl_tray_notify_core_exit();
    }
    return 0u;
}

static wchar_t *widen_alloc(const char *src, size_t len) {
    if (src == NULL) src = "";
    int need = MultiByteToWideChar(CP_UTF8, 0, src, (int)len, NULL, 0);
    if (need < 0) return NULL;
    wchar_t *buf = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((size_t)need + 1u) * sizeof(wchar_t));
    if (buf == NULL) return NULL;
    if (need > 0 && MultiByteToWideChar(CP_UTF8, 0, src, (int)len, buf, need) <= 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    return buf;
}

// UTF-8 directory of the running executable (with trailing backslash), or 0 on failure.
uint32_t cl_exe_dir(uint8_t *buf, uint32_t cap) {
    if (buf == NULL || cap == 0u) return 0u;
    wchar_t wide[1024];
    DWORD n = GetModuleFileNameW(NULL, wide, (DWORD)(sizeof(wide) / sizeof(wide[0])));
    if (n == 0u || n >= (DWORD)(sizeof(wide) / sizeof(wide[0]))) return 0u;
    for (DWORD i = n; i > 0u; i--) {
        if (wide[i - 1u] == L'\\' || wide[i - 1u] == L'/') {
            n = i;
            break;
        }
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, wide, (int)n, NULL, 0, NULL, NULL);
    if (need <= 0 || (uint32_t)need >= cap) return 0u;
    int got = WideCharToMultiByte(CP_UTF8, 0, wide, (int)n, (char *)buf, need, NULL, NULL);
    if (got <= 0) return 0u;
    buf[got] = 0u;
    return (uint32_t)got;
}

// --- System proxy registry ------------------------------------------------------------------

int32_t cl_proxy_enabled(void) {
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, CL_INET_KEY, 0u, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return 0;
    DWORD value = 0u;
    DWORD size = sizeof(value);
    DWORD type = 0u;
    LONG rc = RegQueryValueExW(key, L"ProxyEnable", NULL, &type, (LPBYTE)&value, &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_DWORD) return 0;
    return value != 0u ? 1 : 0;
}

int32_t cl_proxy_points_to(uint32_t port) {
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, CL_INET_KEY, 0u, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return 0;
    wchar_t value[512];
    DWORD size = sizeof(value);
    DWORD type = 0u;
    LONG rc = RegQueryValueExW(key, L"ProxyServer", NULL, &type, (LPBYTE)value, &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_SZ) return 0;
    value[ARRAYSIZE(value) - 1u] = L'\0';
    wchar_t expected[64];
    swprintf(expected, ARRAYSIZE(expected), L"127.0.0.1:%u", port);
    return wcscmp(value, expected) == 0 ? 1 : 0;
}

int32_t cl_proxy_set(int32_t on, uint32_t port) {
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, CL_INET_KEY, 0u, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return 0;
    DWORD enable = on != 0 ? 1u : 0u;
    LONG rc = RegSetValueExW(key, L"ProxyEnable", 0u, REG_DWORD, (const BYTE *)&enable, sizeof(enable));
    if (rc == ERROR_SUCCESS && on != 0) {
        wchar_t server[64];
        swprintf(server, ARRAYSIZE(server), L"127.0.0.1:%u", port);
        rc = RegSetValueExW(key, L"ProxyServer", 0u, REG_SZ, (const BYTE *)server,
                            (DWORD)((wcslen(server) + 1u) * sizeof(wchar_t)));
        if (rc == ERROR_SUCCESS) {
            const wchar_t override_value[] = L"<local>";
            rc = RegSetValueExW(key, L"ProxyOverride", 0u, REG_SZ, (const BYTE *)override_value,
                                (DWORD)sizeof(override_value));
        }
    }
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) return 0;
    (void)InternetSetOptionW(NULL, INTERNET_OPTION_SETTINGS_CHANGED, NULL, 0);
    (void)InternetSetOptionW(NULL, INTERNET_OPTION_REFRESH, NULL, 0);
    return 1;
}

// --- Single instance ------------------------------------------------------------------------

int32_t cl_single_instance(void) {
    if (g_mutex != NULL) return 1;
    wchar_t name[160];
    wcscpy(name, L"ClashLiteSingleInstance");
    wchar_t inst[64];
    DWORD inst_len = GetEnvironmentVariableW(L"CLASHLITE_INSTANCE", inst, 64u);
    if (inst_len > 0u && inst_len < 64u) {
        wcscat(name, L"-");
        wcscat(name, inst);
    }
    HANDLE m = CreateMutexW(NULL, TRUE, name);
    if (m == NULL) return 0;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m);
        // A second launch (e.g. clicking the exe while hidden) must bring the UI back.
        (void)cl_tray_request_show();
        return 0;
    }
    g_mutex = m;
    return 1;
}

// --- Process lifecycle ----------------------------------------------------------------------

static bool build_command_line(const wchar_t *exe, const wchar_t *args, wchar_t **out) {
    size_t exe_len = wcslen(exe);
    size_t args_len = args != NULL ? wcslen(args) : 0u;
    size_t cap = exe_len + args_len + 8u;
    wchar_t *line = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(wchar_t));
    if (line == NULL) return false;
    line[0] = L'"';
    wmemcpy(line + 1u, exe, exe_len);
    line[exe_len + 1u] = L'"';
    size_t pos = exe_len + 2u;
    if (args_len > 0u) {
        line[pos++] = L' ';
        wmemcpy(line + pos, args, args_len);
        pos += args_len;
    }
    line[pos] = L'\0';
    *out = line;
    return true;
}

static HANDLE open_log_handle(const wchar_t *log_path) {
    if (log_path == NULL) return NULL;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return CreateFileW(log_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

static bool launch_process(const wchar_t *exe, const wchar_t *args, const wchar_t *workdir,
                           const wchar_t *log_path, PROCESS_INFORMATION *pi) {
    memset(pi, 0, sizeof(*pi));
    wchar_t *cmd = NULL;
    if (!build_command_line(exe, args, &cmd)) return false;
    HANDLE log = open_log_handle(log_path);
    HANDLE inherit[2];
    DWORD inherit_count = 0u;
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (log != NULL && log != INVALID_HANDLE_VALUE) {
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdOutput = log;
        si.hStdError = log;
        si.hStdInput = NULL;
        inherit[0] = log;
        inherit_count = 1u;
    }
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    BOOL ok = FALSE;
    if (inherit_count > 0u) {
        ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, flags, NULL, workdir, &si, pi);
    } else {
        ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, flags, NULL, workdir, &si, pi);
    }
    DWORD err = GetLastError();
    if (log != NULL && log != INVALID_HANDLE_VALUE) CloseHandle(log);
    HeapFree(GetProcessHeap(), 0, cmd);
    SetLastError(err);
    return ok != FALSE;
}

int32_t cl_process_start(const char *exe_utf8,
                         const char *args_utf8,
                         const char *workdir_utf8,
                         const char *log_utf8) {
    size_t exe_len = exe_utf8 != NULL ? strlen(exe_utf8) : 0u;
    size_t args_len = args_utf8 != NULL ? strlen(args_utf8) : 0u;
    size_t workdir_len = workdir_utf8 != NULL ? strlen(workdir_utf8) : 0u;
    size_t log_len = log_utf8 != NULL ? strlen(log_utf8) : 0u;
    if (cl_process_running() != 0) return 0;
    wchar_t *exe = widen_alloc(exe_utf8, exe_len);
    wchar_t *args = widen_alloc(args_utf8, args_len);
    wchar_t *workdir = widen_alloc(workdir_utf8, workdir_len);
    wchar_t *log = widen_alloc(log_utf8, log_len);
    PROCESS_INFORMATION pi;
    int32_t answer = 0;
    if (exe != NULL && args != NULL && workdir != NULL && log != NULL) {
        if (launch_process(exe, args, workdir, log, &pi)) {
            CloseHandle(pi.hThread);
            g_proc = pi.hProcess;
            g_pid = pi.dwProcessId;
            LONG gen = InterlockedIncrement(&g_proc_gen);
            HANDLE dup = NULL;
            if (DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &dup,
                                0, FALSE, DUPLICATE_SAME_ACCESS) && dup != NULL) {
                ProcWatch *w = (ProcWatch *)HeapAlloc(GetProcessHeap(), 0, sizeof(ProcWatch));
                if (w != NULL) {
                    w->proc = dup;
                    w->gen = gen;
                    HANDLE th = CreateThread(NULL, 0, proc_watch_thread, w, 0, NULL);
                    if (th != NULL) CloseHandle(th);
                    else { CloseHandle(dup); HeapFree(GetProcessHeap(), 0, w); }
                } else {
                    CloseHandle(dup);
                }
            }
            answer = (int32_t)pi.dwProcessId;
        }
    }
    if (log != NULL) HeapFree(GetProcessHeap(), 0, log);
    if (workdir != NULL) HeapFree(GetProcessHeap(), 0, workdir);
    if (args != NULL) HeapFree(GetProcessHeap(), 0, args);
    if (exe != NULL) HeapFree(GetProcessHeap(), 0, exe);
    return answer;
}

int32_t cl_process_running(void) {
    if (g_proc == NULL) return 0;
    if (WaitForSingleObject(g_proc, 0u) == WAIT_TIMEOUT) return 1;
    CloseHandle(g_proc);
    g_proc = NULL;
    g_pid = 0u;
    return 0;
}

int32_t cl_process_pid(void) {
    return cl_process_running() != 0 ? (int32_t)g_pid : 0;
}

int32_t cl_process_stop(void) {
    InterlockedIncrement(&g_proc_gen);
    if (g_proc == NULL) return 1;
    (void)TerminateProcess(g_proc, 1u);
    (void)WaitForSingleObject(g_proc, 5000u);
    CloseHandle(g_proc);
    g_proc = NULL;
    g_pid = 0u;
    return 1;
}

// Run a process to completion (used for `mihomo -t` validation). Returns its exit code, or -1 on
// launch failure or timeout. Output goes to `log_path`.
int32_t cl_process_run(const char *exe_utf8,
                       const char *args_utf8,
                       const char *workdir_utf8,
                       const char *log_utf8,
                       uint32_t timeout_ms) {
    size_t exe_len = exe_utf8 != NULL ? strlen(exe_utf8) : 0u;
    size_t args_len = args_utf8 != NULL ? strlen(args_utf8) : 0u;
    size_t workdir_len = workdir_utf8 != NULL ? strlen(workdir_utf8) : 0u;
    size_t log_len = log_utf8 != NULL ? strlen(log_utf8) : 0u;
    wchar_t *exe = widen_alloc(exe_utf8, exe_len);
    wchar_t *args = widen_alloc(args_utf8, args_len);
    wchar_t *workdir = widen_alloc(workdir_utf8, workdir_len);
    wchar_t *log = widen_alloc(log_utf8, log_len);
    int32_t answer = -1;
    PROCESS_INFORMATION pi;
    if (exe != NULL && args != NULL && workdir != NULL && log != NULL) {
        if (launch_process(exe, args, workdir, log, &pi)) {
            DWORD wait = WaitForSingleObject(pi.hProcess, timeout_ms);
            if (wait == WAIT_OBJECT_0) {
                DWORD code = 0u;
                if (GetExitCodeProcess(pi.hProcess, &code)) answer = (int32_t)code;
            } else {
                (void)TerminateProcess(pi.hProcess, 1u);
                (void)WaitForSingleObject(pi.hProcess, 2000u);
            }
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    if (log != NULL) HeapFree(GetProcessHeap(), 0, log);
    if (workdir != NULL) HeapFree(GetProcessHeap(), 0, workdir);
    if (args != NULL) HeapFree(GetProcessHeap(), 0, args);
    if (exe != NULL) HeapFree(GetProcessHeap(), 0, exe);
    return answer;
}

// --- Shell helpers --------------------------------------------------------------------------

int32_t cl_open_path(const char *path_utf8, int32_t mode) {
    size_t path_len = path_utf8 != NULL ? strlen(path_utf8) : 0u;
    wchar_t *path = widen_alloc(path_utf8, path_len);
    if (path == NULL) return 0;
    HINSTANCE r;
    if (mode == 0) {
        // Folder: explorer.exe "<path>"
        size_t cap = wcslen(path) + 8u;
        wchar_t *params = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(wchar_t));
        if (params == NULL) {
            HeapFree(GetProcessHeap(), 0, path);
            return 0;
        }
        swprintf(params, cap, L"\"%ls\"", path);
        r = ShellExecuteW(NULL, L"open", L"explorer.exe", params, NULL, SW_SHOWNORMAL);
        HeapFree(GetProcessHeap(), 0, params);
    } else {
        r = ShellExecuteW(NULL, L"open", L"notepad.exe", path, NULL, SW_SHOWNORMAL);
    }
    HeapFree(GetProcessHeap(), 0, path);
    return ((INT_PTR)r > 32) ? 1 : 0;
}

