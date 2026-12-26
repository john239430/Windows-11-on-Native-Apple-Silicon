/* SPDX-License-Identifier: MIT
 *
 * First-draw gate and log (see tritonFirstDraw.h). Every failure here refuses
 * or stays silent; nothing in this file may block or crash the compositor.
 */
#include <windows.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "tritonBridge.h"
#include "tritonDdiGuard.h"
#include "tritonFdGate.h"
#include "tritonFirstDraw.h"

static const WCHAR *const g_fd_device_keys[] = {
    L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\AURA6030\\0",
    L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\AURA6031\\0",
    L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\AURA8171\\0",
    L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0024\\0",
};
/* J715 (MacBook Air 15" M4): the render-only adapter is the root device
 * ROOT\AGXWJ715R, whose instance ID PnP picks at install (ROOT\SYSTEM\000n),
 * so no fixed key names it. Its service, AppleAgxWddmJ715
 * (targets/j715/windows/drivers/agxw-j715-render/AppleAgxWddmJ715.inf),
 * lists the instance under Enum while the driver runs. Read only when no key
 * above exists (row 19 of FAILURE-MODES-test-admission.md). */
#define FD_J715_SERVICE_ENUM \
    L"SYSTEM\\CurrentControlSet\\Services\\AppleAgxWddmJ715\\Enum"
#define FD_ENUM_ROOT L"SYSTEM\\CurrentControlSet\\Enum\\"
#define FD_CLASS_ROOT L"SYSTEM\\CurrentControlSet\\Control\\Class\\"
#define FD_ENV "HONEYKRISP_RT_DEVICE"
#define FD_LINE_CAP 2000

_Static_assert(TRITON_FD_MAGIC == AGXW_AGREE_SWITCH_ON,
               "the DLL's switch value is the agreement's");

static INIT_ONCE g_fd_once = INIT_ONCE_STATIC_INIT;
static LONG g_fd_status = ERROR_SUCCESS; /* opening the driver key */
static const char *g_fd_step = "none";   /* the failing call, if any */
/* The admission switches as read (present only as REG_DWORD of 4 bytes),
 * with each read's status and raw value for the log. */
static struct triton_fd_dword g_fd_umd;  /* AgxwFirstDrawUmd */
static struct triton_fd_dword g_fd_test; /* AgxwFirstDrawTest */
static struct triton_fd_dword g_fd_all;  /* AgxwFirstDrawAll */
static LONG g_fd_umd_status = ERROR_FILE_NOT_FOUND;
static LONG g_fd_test_status = ERROR_FILE_NOT_FOUND;
static LONG g_fd_all_status = ERROR_FILE_NOT_FOUND;
static DWORD g_fd_umd_raw, g_fd_test_raw, g_fd_all_raw;
static DWORD g_fd_present;               /* AgxwFirstDrawPresent, 0 if absent */
static LONG g_fd_present_status = ERROR_FILE_NOT_FOUND;
static WCHAR g_fd_log[MAX_PATH];         /* AgxwFirstDrawLog, empty = silent */
static LONG g_fd_lines;
static LONG g_fd_env_set;                /* this DLL set FD_ENV (tail SET) */
static DWORD g_fd_shared_bgra_only;      /* AgxwSharedBgraOnly, 0 if absent */

/* One admission switch: the input tritonFdGateDecide() takes. */
static struct triton_fd_dword
tritonFdReadSwitch(HKEY key, const WCHAR *name, LONG *status, DWORD *raw)
{
    DWORD type = REG_NONE, value = 0u, size = sizeof(value);

    *status = RegGetValueW(key, NULL, name, RRF_RT_REG_DWORD, &type, &value,
                           &size);
    *raw = *status == ERROR_SUCCESS ? value : 0u;
    return tritonFdDwordRead(*status, type, size, value);
}

/* Read-only, local registry: the device's Driver value names its driver
 * (software) key under Control\Class. Run once per process, from
 * CreateDevice or a log call, never from DllMain. */
static BOOL CALLBACK
tritonFdReadKey(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    WCHAR driver[64], path[128];
    DWORD size;
    HKEY key;
    LONG status = ERROR_FILE_NOT_FOUND;
    BOOL acpi_opened = FALSE;
    size_t i;

    (void)once; (void)param; (void)ctx;
    g_fd_step = "open Enum\\ACPI device key";
    for (i = 0; i < ARRAYSIZE(g_fd_device_keys); ++i) {
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, g_fd_device_keys[i], 0,
                          KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
            acpi_opened = TRUE;
            g_fd_step = "read Driver";
            size = sizeof(driver);
            status = RegGetValueW(key, NULL, L"Driver", RRF_RT_REG_SZ, NULL,
                                  driver, &size);
            RegCloseKey(key);
            if (status == ERROR_SUCCESS)
                break;
        }
    }
    /* J715 only when no ACPI key above exists and the J715 service does:
     * every other machine keeps its status and step exactly as before. */
    if (!acpi_opened &&
        RegOpenKeyExW(HKEY_LOCAL_MACHINE, FD_J715_SERVICE_ENUM, 0,
                      KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        /* The instance its service runs, then that instance's Driver. */
        WCHAR instance[200], device[256];

        g_fd_step = "read AppleAgxWddmJ715 Enum 0";
        size = sizeof(instance);
        status = RegGetValueW(key, NULL, L"0", RRF_RT_REG_SZ, NULL,
                              instance, &size);
        RegCloseKey(key);
        if (status == ERROR_SUCCESS &&
            (instance[0] == L'\0' ||
             wcslen(FD_ENUM_ROOT) + wcslen(instance) >= ARRAYSIZE(device))) {
            g_fd_step = "AppleAgxWddmJ715 instance shape";
            status = ERROR_BAD_FORMAT;
        }
        if (status == ERROR_SUCCESS) {
            wcscpy(device, FD_ENUM_ROOT);
            wcscat(device, instance);
            g_fd_step = "open AppleAgxWddmJ715 device key";
            status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, device, 0,
                                   KEY_QUERY_VALUE, &key);
        }
        if (status == ERROR_SUCCESS) {
            g_fd_step = "read Driver";
            size = sizeof(driver);
            status = RegGetValueW(key, NULL, L"Driver", RRF_RT_REG_SZ, NULL,
                                  driver, &size);
            RegCloseKey(key);
        }
    }
    if (status == ERROR_SUCCESS &&
        (driver[0] != L'{' || wcschr(driver, L'\\') == NULL ||
         wcslen(FD_CLASS_ROOT) + wcslen(driver) >= ARRAYSIZE(path))) {
        g_fd_step = "Driver value shape";
        status = ERROR_BAD_FORMAT;
    }
    if (status == ERROR_SUCCESS) {
        wcscpy(path, FD_CLASS_ROOT);
        wcscat(path, driver);
        g_fd_step = "open driver key";
        status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_QUERY_VALUE,
                               &key);
    }
    if (status == ERROR_SUCCESS) {
        size = sizeof(g_fd_log);
        if (RegGetValueW(key, NULL, L"AgxwFirstDrawLog", RRF_RT_REG_SZ, NULL,
                         g_fd_log, &size) != ERROR_SUCCESS)
            g_fd_log[0] = L'\0';
        size = sizeof(g_fd_present);
        g_fd_present_status = RegGetValueW(key, NULL, L"AgxwFirstDrawPresent",
                                           RRF_RT_REG_DWORD, NULL,
                                           &g_fd_present, &size);
        if (g_fd_present_status != ERROR_SUCCESS)
            g_fd_present = 0u;
        /* The admission switches. A failed read is an absent input to the
         * decision, never a failure of the key: the other switch still
         * counts. */
        g_fd_umd = tritonFdReadSwitch(key, L"AgxwFirstDrawUmd",
                                      &g_fd_umd_status, &g_fd_umd_raw);
        g_fd_test = tritonFdReadSwitch(key, L"AgxwFirstDrawTest",
                                       &g_fd_test_status, &g_fd_test_raw);
        g_fd_all = tritonFdReadSwitch(key, L"AgxwFirstDrawAll",
                                      &g_fd_all_status, &g_fd_all_raw);
        size = sizeof(g_fd_shared_bgra_only);
        if (RegGetValueW(key, NULL, L"AgxwSharedBgraOnly", RRF_RT_REG_DWORD,
                         NULL, &g_fd_shared_bgra_only, &size) != ERROR_SUCCESS)
            g_fd_shared_bgra_only = 0u;
        RegCloseKey(key);
    }
    g_fd_status = status;
    return TRUE;
}

int
tritonFdSharedBgraOnly(void)
{
    InitOnceExecuteOnce(&g_fd_once, tritonFdReadKey, NULL, NULL);
    return g_fd_shared_bgra_only == 1u;
}

void
tritonFdLog(const char *fmt, ...)
{
    char line[512];
    SYSTEMTIME now;
    va_list ap;
    HANDLE file;
    DWORD written;
    LONG count;
    int head, body;

    InitOnceExecuteOnce(&g_fd_once, tritonFdReadKey, NULL, NULL);
    if (g_fd_log[0] == L'\0')
        return;
    count = InterlockedIncrement(&g_fd_lines);
    if (count > FD_LINE_CAP + 1)
        return;
    GetSystemTime(&now);
    head = _snprintf_s(line, sizeof(line), _TRUNCATE,
                       "%02u:%02u:%02u.%03uZ [%lu:%lu] ", now.wHour,
                       now.wMinute, now.wSecond, now.wMilliseconds,
                       GetCurrentProcessId(), GetCurrentThreadId());
    if (head < 0)
        return;
    if (count > FD_LINE_CAP) {
        body = _snprintf_s(line + head, sizeof(line) - head - 2, _TRUNCATE,
                           "log cap of %u lines reached", FD_LINE_CAP);
    } else {
        va_start(ap, fmt);
        body = _vsnprintf_s(line + head, sizeof(line) - head - 2, _TRUNCATE,
                            fmt, ap);
        va_end(ap);
    }
    if (body < 0)
        body = (int)strlen(line + head);
    memcpy(line + head + body, "\r\n", 2);
    file = CreateFileW(g_fd_log, FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return;
    (void)WriteFile(file, line, (DWORD)(head + body + 2), &written, NULL);
    CloseHandle(file);
}

/* One variable in both views: the Win32 block (DXVK reads it with
 * GetEnvironmentVariableW) and the shared UCRT table (Mesa's getenv). */
static void
tritonFdSetVar(const char *name, const WCHAR *value)
{
    WCHAR wname[32];
    char narrow[MAX_PATH * 3];

    if (MultiByteToWideChar(CP_ACP, 0, name, -1, wname, ARRAYSIZE(wname)) == 0 ||
        WideCharToMultiByte(CP_ACP, 0, value, -1, narrow, (int)sizeof(narrow),
                            NULL, NULL) == 0)
        return;
    (void)SetEnvironmentVariableW(wname, value);
    (void)_putenv_s(name, narrow);
}

/* Switch-on path only (dwm.exe or explicit test programs), before the backend
 * loads: DXVK's own log (files <image>_d3d11.log and <image>_dxgi.log in the
 * log's folder, e.g. dwm_d3d11.log), the winsys's enumeration switch
 * (effective only in an AGX_GPU_DIAG >= 2 vulkan_asahi), and for dwm.exe only
 * (redirect_stderr != 0) the process's shared UCRT stderr into mesa-stderr.log.
 * General desktop apps admitted via AgxwFirstDrawAll skip this helper so their
 * stderr and disk footprint are never disturbed. */
static void
tritonFdSetEars(int redirect_stderr)
{
    static LONG done;
    WCHAR dir[MAX_PATH], file[MAX_PATH + 32];
    WCHAR *slash;
    FILE *fp = NULL;
    errno_t err = 0;

    if (g_fd_log[0] == L'\0')
        return;
    if (InterlockedExchange(&done, 1) != 0)
        return;
    wcscpy(dir, g_fd_log);
    slash = wcsrchr(dir, L'\\');
    if (slash == NULL || slash == dir) {
        tritonFdLog("ears: log path has no folder; DXVK/Mesa logs not set");
        return;
    }
    *slash = L'\0';
    tritonFdSetVar("DXVK_LOG_PATH", dir);
    tritonFdSetVar("DXVK_LOG_LEVEL", L"info");
    tritonFdSetVar("NTAGX_ENUM_LOG", L"1");
    if (redirect_stderr) {
        wcscpy(file, dir);
        wcscat(file, L"\\mesa-stderr.log");
        err = _wfreopen_s(&fp, file, L"a", stderr);
        if (err == 0 && fp != NULL)
            (void)setvbuf(stderr, NULL, _IONBF, 0);
        tritonFdLog("ears: DXVK_LOG_PATH, DXVK_LOG_LEVEL=info, NTAGX_ENUM_LOG=1 "
                    "set; stderr -> mesa-stderr.log %s (errno %d)",
                    err == 0 && fp != NULL ? "ok" : "FAILED", (int)err);
    } else {
        tritonFdLog("ears: DXVK_LOG_PATH, DXVK_LOG_LEVEL=info, NTAGX_ENUM_LOG=1 "
                    "set; stderr untouched");
    }
}

/* ---- the latch: one dwm.exe process per boot gets a device -------------
 * It removes the restart churn (boot 166: a dwm restart every ~1.5 s, each
 * with new devices) and nothing else. The first dwm.exe to reach this point
 * in a boot creates fd-latch-<boot>.pid in the log's folder with CREATE_NEW
 * (the create is the atomic test) and is allowed every device for its life;
 * every later dwm.exe of the boot is refused like an unswitched process.
 * <boot> is the kernel's boot time minus its clock-adjustment bias
 * (SystemTimeOfDayInformation BootTime - BootTimeBias): every system-time
 * change moves both by the same delta, so the difference is constant within
 * a boot and differs between boots. Anything unusable refuses (fail closed). */
typedef LONG(NTAPI *PFN_FD_QUERY_SYSTEM_INFORMATION)(ULONG, PVOID, ULONG,
                                                     PULONG);

struct fd_timeofday { /* SYSTEM_TIMEOFDAY_INFORMATION (class 3) */
    LARGE_INTEGER BootTime;
    LARGE_INTEGER CurrentTime;
    LARGE_INTEGER TimeZoneBias;
    ULONG TimeZoneId;
    ULONG Reserved;
    ULONGLONG BootTimeBias;
    ULONGLONG SleepTimeBias;
};

static INIT_ONCE g_fd_latch_once = INIT_ONCE_STATIC_INIT;
static BOOL g_fd_latch_won;
static char g_fd_latch_why[160] = "gate: refuse, latch: undecided";
#define FD_LATCH_WHY(...) \
    (void)_snprintf_s(g_fd_latch_why, sizeof(g_fd_latch_why), _TRUNCATE, \
                      __VA_ARGS__)

static BOOL CALLBACK
tritonFdLatchDecide(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    PFN_FD_QUERY_SYSTEM_INFORMATION query;
    struct fd_timeofday tod;
    ULONG got = 0;
    LONG status = -1;
    WCHAR path[MAX_PATH];
    WCHAR *slash;
    char text[64];
    SYSTEMTIME now;
    HANDLE file;
    DWORD n = 0, error;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");

    (void)once; (void)param; (void)ctx;
    query = ntdll == NULL ? NULL :
        (PFN_FD_QUERY_SYSTEM_INFORMATION)(void *)GetProcAddress(
            ntdll, "NtQuerySystemInformation");
    memset(&tod, 0, sizeof(tod));
    if (query != NULL)
        status = query(3u /* SystemTimeOfDayInformation */, &tod,
                       (ULONG)sizeof(tod), &got);
    if (status < 0 || got < offsetof(struct fd_timeofday, SleepTimeBias)) {
        FD_LATCH_WHY("gate: refuse, latch: boot time query failed status "
                    "0x%08lx length %lu", (unsigned long)status, got);
        return TRUE;
    }
    if (g_fd_log[0] != L'\0')
        wcscpy(path, g_fd_log);
    else
        wcscpy(path, L"C:\\Users\\Public\\fd.log");
    slash = wcsrchr(path, L'\\');
    if (slash == NULL || slash == path ||
        (size_t)(slash - path) + 40u >= ARRAYSIZE(path)) {
        FD_LATCH_WHY("gate: refuse, latch: no usable folder in the log path");
        return TRUE;
    }
    if (_snwprintf_s(slash + 1, ARRAYSIZE(path) - (size_t)(slash + 1 - path),
                     _TRUNCATE, L"fd-latch-%016llx.pid",
                     (unsigned long long)((ULONGLONG)tod.BootTime.QuadPart -
                                          tod.BootTimeBias)) < 0) {
        FD_LATCH_WHY("gate: refuse, latch: marker name too long");
        return TRUE;
    }
    file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                       CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        GetSystemTime(&now);
        n = (DWORD)_snprintf_s(text, sizeof(text), _TRUNCATE,
                               "pid %lu since %04u-%02u-%02u %02u:%02u:%02uZ",
                               GetCurrentProcessId(), now.wYear, now.wMonth,
                               now.wDay, now.wHour, now.wMinute, now.wSecond);
        if ((int)n > 0)
            (void)WriteFile(file, text, n, &n, NULL);
        CloseHandle(file);
        g_fd_latch_won = TRUE;
        tritonFdLog("gate: latch won, marker %ls", slash + 1);
        return TRUE;
    }
    error = GetLastError();
    if (error != ERROR_FILE_EXISTS) {
        FD_LATCH_WHY("gate: refuse, latch: marker %ls create failed %lu",
                    slash + 1, error);
        return TRUE;
    }
    n = 0;
    file = CreateFileW(path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        if (!ReadFile(file, text, (DWORD)sizeof(text) - 1u, &n, NULL))
            n = 0;
        CloseHandle(file);
    }
    text[n] = '\0';
    for (DWORD i = 0; i < n; ++i)
        if (text[i] < ' ' || text[i] > '~')
            text[i] = '?';
    /* The latch is per dwm.exe process, with bounded restart recovery if the
     * previous dwm.exe exited (e.g. after a TDR or display reset). If Windows
     * unloads and reloads this DLL inside the same dwm.exe PID, keep the latch
     * for its owner PID. If the recorded PID has exited and restart count < 8,
     * take over the latch so DWM recovers instead of looping on 0x889800b0. */
    {
        char own[32];
        int own_n = _snprintf_s(own, sizeof(own), _TRUNCATE,
                                "pid %lu ", GetCurrentProcessId());
        if (own_n > 0 && n >= (DWORD)own_n &&
            strncmp(text, own, (size_t)own_n) == 0) {
            g_fd_latch_won = TRUE;
            tritonFdLog("gate: latch retained by owner %s", text);
            return TRUE;
        }
    }
    {
        unsigned long old_pid = 0;
        unsigned long restarts = 0;
        BOOL holder_alive = TRUE;

        if (strncmp(text, "pid ", 4) == 0) {
            char *endp = NULL;
            old_pid = strtoul(text + 4, &endp, 10);
            if (endp != NULL) {
                const char *rp = strstr(endp, "restarts ");
                if (rp != NULL)
                    restarts = strtoul(rp + 9, NULL, 10);
            }
        }
        if (old_pid != 0 && old_pid != (unsigned long)GetCurrentProcessId()) {
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                    (DWORD)old_pid);
            if (hp != NULL) {
                DWORD exit_code = 0;
                if (GetExitCodeProcess(hp, &exit_code) &&
                    exit_code != STILL_ACTIVE)
                    holder_alive = FALSE;
                CloseHandle(hp);
            } else if (GetLastError() == ERROR_INVALID_PARAMETER) {
                holder_alive = FALSE;
            }
        }
        if (!holder_alive && restarts < 8ul) {
            HANDLE wf = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (wf != INVALID_HANDLE_VALUE) {
                unsigned long next_restarts = restarts + 1ul;
                GetSystemTime(&now);
                n = (DWORD)_snprintf_s(
                    text, sizeof(text), _TRUNCATE,
                    "pid %lu restarts %lu since %04u-%02u-%02u %02u:%02u:%02uZ",
                    GetCurrentProcessId(), next_restarts, now.wYear, now.wMonth,
                    now.wDay, now.wHour, now.wMinute, now.wSecond);
                if ((int)n > 0)
                    (void)WriteFile(wf, text, n, &n, NULL);
                CloseHandle(wf);
                g_fd_latch_won = TRUE;
                tritonFdLog("gate: latch recovered from dead pid %lu (%lu/8), "
                            "marker %ls", old_pid, next_restarts, slash + 1);
                return TRUE;
            }
        }
    }
    FD_LATCH_WHY("gate: refuse, latch held by %s", n != 0u ? text : "pid ? since ?");
    return TRUE;
}

/* ---- the shared admit tail's environment views --------------------------
 * HONEYKRISP_RT_DEVICE=1 in both views, before the backend loads: the Win32
 * block (read by tritonBridgeRuntimeDeviceRequested and by DXVK) and the
 * shared UCRT table (read by a getenv() in the Vulkan driver, which chooses
 * its runtime-device bridge by it; SetEnvironmentVariable does not refresh
 * the table once it has been filled). tritonFdEnvApply() drives these; the
 * reads here are only that tail's read-back, never an admission input. */
struct fd_env_seen {
    char win32;   /* first character the Win32 block read, '-' if none */
    char crt[4];  /* what getenv returned, "-" if NULL */
    DWORD error;  /* GetLastError after the Win32 read */
};

static int
tritonFdEnvReadsOne(void *ctx)
{
    struct fd_env_seen *seen = ctx;
    char mode[2] = {0};
    const char *crt = getenv(FD_ENV);
    DWORD n = GetEnvironmentVariableA(FD_ENV, mode, (DWORD)sizeof(mode));

    seen->error = GetLastError();
    seen->win32 = n == 1u ? mode[0] : '-';
    (void)_snprintf_s(seen->crt, sizeof(seen->crt), _TRUNCATE, "%s",
                      crt != NULL ? crt : "-");
    return n == 1u && mode[0] == '1' && crt != NULL && strcmp(crt, "1") == 0;
}

static void
tritonFdEnvSetOne(void *ctx)
{
    (void)ctx;
    (void)SetEnvironmentVariableA(FD_ENV, "1");
    (void)_putenv_s(FD_ENV, "1");
}

static void
tritonFdEnvClear(void *ctx)
{
    (void)ctx;
    (void)_putenv_s(FD_ENV, "");
    (void)SetEnvironmentVariableA(FD_ENV, NULL);
}

void
tritonFdBridgeOff(unsigned generation)
{
    tritonFdEnvClear(NULL);
    tritonFdLog("gate: G%u adapter has no runtime-device bridge; %s cleared, "
                "the backend opens its own device", generation, FD_ENV);
}

/* Why the decision refused, for the log only (the decision is made by
 * tritonFdGateDecide alone). */
static void
tritonFdLogRefusal(const struct triton_fd_gate_in *in)
{
    if (!in->key_open)
        tritonFdLog("gate: refuse, driver key: %s failed status %ld",
                    g_fd_step, g_fd_status);
    else if (in->image == NULL)
        tritonFdLog("gate: refuse, process image path unreadable");
    else if (tritonFdBaseNameIs(in->image, in->image_len,
                                AGXW_AGREE_TEST_IMAGE) ||
             tritonFdBaseNameIs(in->image, in->image_len,
                                AGXW_AGREE_GEARS_IMAGE))
        tritonFdLog("gate: refuse, process is " AGXW_AGREE_TEST_IMAGE " or "
                    AGXW_AGREE_GEARS_IMAGE
                    " but AgxwFirstDrawTest 0x%08lx (read status %ld) is not "
                    "0x%08x as REG_DWORD", g_fd_test_raw, g_fd_test_status,
                    AGXW_AGREE_SWITCH_ON);
    else if (tritonFdBaseNameIs(in->image, in->image_len, "dwm.exe"))
        tritonFdLog("gate: refuse, process is dwm.exe but AgxwFirstDrawUmd "
                    "0x%08lx (read status %ld) is not 0x%08x as REG_DWORD",
                    g_fd_umd_raw, g_fd_umd_status, AGXW_AGREE_SWITCH_ON);
    else
        tritonFdLog("gate: refuse, process is neither dwm.exe nor "
                    AGXW_AGREE_TEST_IMAGE " nor " AGXW_AGREE_GEARS_IMAGE
                    " (AgxwFirstDrawUmd 0x%08lx, "
                    "AgxwFirstDrawTest 0x%08lx, "
                    "AgxwFirstDrawAll 0x%08lx status %ld)",
                    g_fd_umd_raw, g_fd_test_raw, g_fd_all_raw,
                    g_fd_all_status);
}

/* CreateDevice's gate. Admission only by a driver-key switch: the decision
 * (tritonFdGateDecide) takes the key's three DWORDs and the image path, never
 * the process environment. FIRST-BUILD LIMIT: dwm.exe and test processes are
 * recognised by their image base name only (any ASCII case); AgxwFirstDrawAll
 * admits any non-dwm.exe process with a valid base name. Returns 0 (refuse) or
 * 2 (admitted: the backend then runs on the helper thread, tritonFdRunBackend). */
int
tritonFirstDrawGate(void)
{
    char image_utf8[MAX_PATH * 3];
    WCHAR image[MAX_PATH];
    struct triton_fd_gate_in in;
    struct fd_env_seen seen;
    struct triton_fd_env_ops ops = {&seen, tritonFdEnvReadsOne,
                                    tritonFdEnvSetOne, tritonFdEnvClear};
    enum triton_fd_verdict verdict;
    enum triton_fd_env env;
    const char *who;
    DWORD n;

    InitOnceExecuteOnce(&g_fd_once, tritonFdReadKey, NULL, NULL);
    n = GetModuleFileNameW(NULL, image, ARRAYSIZE(image));
    if (n == 0u || n >= ARRAYSIZE(image)) {
        n = 0u; /* unreadable or truncated: no image, the decision refuses */
        image[0] = L'\0';
    }
    if (WideCharToMultiByte(CP_UTF8, 0, image, -1, image_utf8,
                            (int)sizeof(image_utf8), NULL, NULL) == 0)
        strcpy(image_utf8, "?");
    tritonFdLog("process %s pid %lu", image_utf8, GetCurrentProcessId());

    memset(&in, 0, sizeof(in));
    in.key_open = g_fd_status == ERROR_SUCCESS;
    in.umd = g_fd_umd;
    in.test = g_fd_test;
    in.all = g_fd_all;
    in.image = n != 0u ? image : NULL;
    in.image_len = n;
    verdict = tritonFdGateDecide(&in);
    if (verdict == TRITON_FD_REFUSE) {
        tritonFdLogRefusal(&in);
        return 0;
    }
    /* One dwm.exe process per boot (decided once per process). Non-dwm
     * verdicts (ADMIT_TEST, ADMIT_ALL) never come here. */
    if (verdict == TRITON_FD_ADMIT_DWM) {
        InitOnceExecuteOnce(&g_fd_latch_once, tritonFdLatchDecide, NULL, NULL);
        if (!g_fd_latch_won) {
            tritonFdLog("%s", g_fd_latch_why);
            return 0;
        }
    }
    if (verdict == TRITON_FD_ADMIT_DWM)
        who = "AgxwFirstDrawUmd and dwm.exe";
    else if (verdict == TRITON_FD_ADMIT_TEST)
        who = "AgxwFirstDrawTest and " AGXW_AGREE_TEST_IMAGE " or "
              AGXW_AGREE_GEARS_IMAGE;
    else
        who = "AgxwFirstDrawAll";
    /* The tail shared by all admissions: FD_ENV=1 in both views, read back;
     * written once per process. */
    memset(&seen, 0, sizeof(seen));
    env = tritonFdEnvApply(&ops, InterlockedCompareExchange(&g_fd_env_set,
                                                            0, 0) != 0);
    if (env == TRITON_FD_ENV_FAILED) {
        InterlockedExchange(&g_fd_env_set, 0);
        tritonFdLog("gate: refuse, %s: environment set failed win32=%c crt=%s "
                    "error %lu; both views cleared", who,
                    seen.win32 ? seen.win32 : '-', seen.crt[0] ? seen.crt : "-",
                    seen.error);
        return 0;
    }
    InterlockedExchange(&g_fd_env_set, 1);
    tritonFdLog("gate: allow, driver key %s (switch 0x%08x); %s %s win32=1 "
                "crt=1", who, AGXW_AGREE_SWITCH_ON, FD_ENV,
                env == TRITON_FD_ENV_KEPT ? "kept (set earlier by this DLL)"
                                          : "set");
    if (verdict == TRITON_FD_ADMIT_DWM)
        tritonFdSetEars(1);
    else if (verdict == TRITON_FD_ADMIT_TEST)
        tritonFdSetEars(0);
    return 2;
}

/* The present switch. Default LOOK ONLY: the kernel's present path for a user
 * context does not exist yet (a flip that passed DxgkDdiPresent would reach
 * SubmitCommandVirtual's argument check and a scheduler-owned packet's
 * error is bugcheck 0x119), so only the exact value turns the real path on.
 * A failed read, a wrong type or any other value is look-only. */
int
tritonFdPresentReal(void)
{
    InitOnceExecuteOnce(&g_fd_once, tritonFdReadKey, NULL, NULL);
    FD_FIRST_CALL("present: mode %s, AgxwFirstDrawPresent 0x%08lx (read "
                  "status %ld)", g_fd_present == TRITON_FD_MAGIC ? "REAL" :
                  "look-only", g_fd_present, g_fd_present_status);
    return g_fd_present == TRITON_FD_MAGIC;
}

/* ---- device call map (first-draw process only) --------------------------
 * Every DDI scope counts its call site (tritonDdiGuard.h); the first call
 * lands here. Category counters are bumped by the detailed entries. Nothing
 * here calls the runtime or the kernel. */
#define FD_SITES 256

volatile LONG g_fd_counts[FD_C_COUNT];
static struct triton_fd_site *g_fd_sites[FD_SITES];
static volatile LONG g_fd_nsites;
static volatile LONG g_fd_query_counts[4][32];
static volatile LONG g_fd_query_first[4][32];
static volatile LONG g_fd_query_created;

int
tritonFdMapOn(void)
{
    return g_fd_latch_won;
}

void
tritonFdRuntimeError(const char *where, HRESULT hr)
{
    static volatile LONG recorded;
    if (tritonFdMapOn() && InterlockedIncrement(&recorded) <= 16)
        tritonFdLog("runtime-error: %s hr=0x%08lx",
                    where ? where : "?", (unsigned long)hr);
}

void
tritonFdSiteFirst(struct triton_fd_site *site)
{
    LONG i = InterlockedIncrement(&g_fd_nsites) - 1;

    if (i < FD_SITES)
        g_fd_sites[i] = site;
    if (tritonFdMapOn())
        tritonFdLog("ddi: %s", site->name);
}

static const char *
tritonFdQueryName(unsigned type)
{
    static const char *const names[] = {
        "event", "occlusion", "timestamp", "timestamp-disjoint",
        "pipeline-stats", "occlusion-predicate", "so-stats",
        "so-overflow-predicate"};
    return type < sizeof(names) / sizeof(names[0]) ? names[type] : "other";
}

void
tritonFdQuery(int op, unsigned type)
{
    static const char *const ops[] = {"create", "begin", "end", "get-data"};
    const unsigned t = type < 32u ? type : 31u;

    if (op < 0 || op > 3)
        return;
    InterlockedIncrement(&g_fd_query_counts[op][t]);
    if (!tritonFdMapOn())
        return;
    if (op == 0) {
        LONG n = InterlockedIncrement(&g_fd_query_created);
        if (n <= 16)
            tritonFdLog("query: create %ld type=%u (%s)", n, type,
                        tritonFdQueryName(type));
    } else if (g_fd_query_first[op][t] == 0 &&
               InterlockedExchange(&g_fd_query_first[op][t], 1) == 0) {
        tritonFdLog("query: first %s type=%u (%s)", ops[op], type,
                    tritonFdQueryName(type));
    }
}

void
tritonFdSummaryAtPresent(void)
{
    static volatile LONG presents;
    volatile LONG *c = g_fd_counts;
    char text[440];
    int len = 0, w;
    LONG n, sites, i;
    unsigned t;

    if (!tritonFdMapOn())
        return;
    n = InterlockedIncrement(&presents);
    if (n > 3)
        return;
    /* Process-wide counts since the first device. */
    tritonFdLog("frame summary at present %ld: draws=%ld [draw %ld indexed "
                "%ld instanced %ld indexed-instanced %ld auto %ld indirect "
                "%ld indexed-indirect %ld] dispatch=%ld indirect=%ld", n,
                c[FD_C_DRAW] + c[FD_C_DRAW_INDEXED] + c[FD_C_DRAW_INSTANCED] +
                    c[FD_C_DRAW_INDEXED_INSTANCED] + c[FD_C_DRAW_AUTO] +
                    c[FD_C_DRAW_INDIRECT] + c[FD_C_DRAW_INDEXED_INDIRECT],
                c[FD_C_DRAW], c[FD_C_DRAW_INDEXED], c[FD_C_DRAW_INSTANCED],
                c[FD_C_DRAW_INDEXED_INSTANCED], c[FD_C_DRAW_AUTO],
                c[FD_C_DRAW_INDIRECT], c[FD_C_DRAW_INDEXED_INDIRECT],
                c[FD_C_DISPATCH], c[FD_C_DISPATCH_INDIRECT]);
    tritonFdLog("frame summary at present %ld: uav-binds cs=%ld om=%ld "
                "so-binds=%ld clears rtv=%ld dsv=%ld uav=%ld view=%ld "
                "copy=%ld copy-region=%ld resolve=%ld flush=%ld rt-binds=%ld",
                n, c[FD_C_UAV_CS], c[FD_C_UAV_OM], c[FD_C_SO],
                c[FD_C_CLEAR_RTV], c[FD_C_CLEAR_DSV], c[FD_C_CLEAR_UAV],
                c[FD_C_CLEAR_VIEW], c[FD_C_COPY], c[FD_C_COPY_REGION],
                c[FD_C_RESOLVE], c[FD_C_FLUSH], c[FD_C_RT_SET]);
    w = _snprintf_s(text, sizeof(text), _TRUNCATE, "maps by type:");
    len = w > 0 ? w : 0;
    for (t = 0; t < 8u; ++t) {
        w = _snprintf_s(text + len, sizeof(text) - len, _TRUNCATE, " %u=%ld",
                        t, c[FD_C_MAP0 + t]);
        len = w > 0 ? len + w : len;
    }
    w = _snprintf_s(text + len, sizeof(text) - len, _TRUNCATE,
                    "; queries create/begin/end/get-data by type:");
    len = w > 0 ? len + w : len;
    for (t = 0; t < 32u; ++t) {
        if (g_fd_query_counts[0][t] == 0 && g_fd_query_counts[1][t] == 0 &&
            g_fd_query_counts[2][t] == 0 && g_fd_query_counts[3][t] == 0)
            continue;
        w = _snprintf_s(text + len, sizeof(text) - len, _TRUNCATE,
                        " %s=%ld/%ld/%ld/%ld", tritonFdQueryName(t),
                        g_fd_query_counts[0][t], g_fd_query_counts[1][t],
                        g_fd_query_counts[2][t], g_fd_query_counts[3][t]);
        len = w > 0 ? len + w : len;
    }
    tritonFdLog("frame summary at present %ld: %s", n, text);
    if (n != 1)
        return;
    /* Once: every entry called so far and its count, packed. */
    sites = g_fd_nsites < FD_SITES ? g_fd_nsites : FD_SITES;
    len = 0;
    for (i = 0; i < sites; ++i) {
        const struct triton_fd_site *s = g_fd_sites[i];
        const char *name;

        if (s == NULL)
            continue;
        name = strncmp(s->name, "triton", 6) == 0 ? s->name + 6 : s->name;
        w = _snprintf_s(text + len, sizeof(text) - len, _TRUNCATE, " %s=%ld",
                        name, s->count);
        if (w < 0 || len + w > 360) {
            text[len] = '\0';
            tritonFdLog("ddi counts:%s", text);
            len = 0;
            w = _snprintf_s(text, sizeof(text), _TRUNCATE, " %s=%ld", name,
                            s->count);
        }
        len = w > 0 ? len + w : len;
    }
    if (len > 0)
        tritonFdLog("ddi counts:%s", text);
}

void
tritonFdLogStack(const char *who)
{
    ULONG_PTR low = 0, high = 0, committed;
    volatile char here = 0;

    GetCurrentThreadStackLimits(&low, &high);
    committed = (ULONG_PTR)((PNT_TIB)NtCurrentTeb())->StackLimit;
    tritonFdLog("%s: thread %lu stack base=0x%llx limit=0x%llx size=%llu "
                "in_use=%llu committed=%llu", who, GetCurrentThreadId(),
                (unsigned long long)high, (unsigned long long)low,
                (unsigned long long)(high - low),
                (unsigned long long)(high - (ULONG_PTR)&here),
                (unsigned long long)(high - committed));
}

/* ---- crash logger: a vectored handler for the backend create only ------
 * Runs on the faulting thread, possibly with almost no stack left: static
 * buffers, no printf, no heap, no loader lock; one pre-opened file handle. */
#define FDC_TEXT 6144
#define FDC_RECORDS 8
#define FDC_FRAMES 48
#define FDC_HEAD 40
#define FDC_TAIL 8

static HANDLE g_fdc_file = INVALID_HANDLE_VALUE;
static volatile LONG g_fdc_installed, g_fdc_busy, g_fdc_records, g_fdc_skipped;
static char g_fdc_text[FDC_TEXT];
static unsigned g_fdc_len;
static ULONG64 g_fdc_tail[FDC_TAIL];
static PVOID g_fdc_frames[FDC_FRAMES];

static void
fdc_str(const char *s)
{
    while (*s != '\0' && g_fdc_len < FDC_TEXT - 2u)
        g_fdc_text[g_fdc_len++] = *s++;
}

static void
fdc_num(ULONG64 v, unsigned base)
{
    char digits[24];
    unsigned n = 0;

    if (base == 16u)
        fdc_str("0x");
    do {
        digits[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v != 0u && n < sizeof(digits));
    while (n != 0u && g_fdc_len < FDC_TEXT - 2u)
        g_fdc_text[g_fdc_len++] = digits[--n];
}

/* The module's own name from its export directory, read in place. */
static const char *
fdc_module_name(const BYTE *base)
{
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS64 *nt;
    const IMAGE_DATA_DIRECTORY *dir;
    const IMAGE_EXPORT_DIRECTORY *exp;

    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        dos->e_lfanew > 4096)
        return NULL;
    nt = (const IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT)
        return NULL;
    dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir->VirtualAddress == 0u || dir->Size < sizeof(*exp) ||
        dir->VirtualAddress >= nt->OptionalHeader.SizeOfImage)
        return NULL;
    exp = (const IMAGE_EXPORT_DIRECTORY *)(base + dir->VirtualAddress);
    if (exp->Name == 0u || exp->Name >= nt->OptionalHeader.SizeOfImage)
        return NULL;
    return (const char *)(base + exp->Name);
}

static void
fdc_addr(ULONG64 addr)
{
    HMODULE mod = NULL;
    const char *name;

    fdc_str(" ");
    if (addr != 0u &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(ULONG_PTR)addr, &mod) &&
        mod != NULL) {
        name = fdc_module_name((const BYTE *)mod);
        fdc_str(name != NULL ? name : "?");
        fdc_str("+");
        fdc_num(addr - (ULONG64)(ULONG_PTR)mod, 16u);
    } else {
        fdc_num(addr, 16u);
    }
}

static LONG CALLBACK
tritonFdCrashHandler(PEXCEPTION_POINTERS ep)
{
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    const DWORD code = er->ExceptionCode;
    ULONG_PTR low = 0, high = 0;
    DWORD written;

    if (code != 0xC00000FDu && code != 0xC0000005u && code != 0xC000001Du &&
        code != 0x80000003u)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedCompareExchange(&g_fdc_busy, 1, 0) != 0) {
        InterlockedIncrement(&g_fdc_skipped);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (g_fdc_file != INVALID_HANDLE_VALUE && g_fdc_records < FDC_RECORDS) {
        g_fdc_records++;
        GetCurrentThreadStackLimits(&low, &high);
        g_fdc_len = 0;
        fdc_str("crash: code");
        fdc_num(code, 16u);
        fdc_str(" at");
        fdc_addr((ULONG64)(ULONG_PTR)er->ExceptionAddress);
        if (code == 0xC0000005u && er->NumberParameters >= 2u) {
            fdc_str(" access ");
            fdc_num(er->ExceptionInformation[0], 10u);
            fdc_str(" address");
            fdc_addr(er->ExceptionInformation[1]);
        }
        fdc_str(" pid ");
        fdc_num(GetCurrentProcessId(), 10u);
        fdc_str(" thread ");
        fdc_num(GetCurrentThreadId(), 10u);
        fdc_str(" stack base ");
        fdc_num(high, 16u);
        fdc_str(" limit ");
        fdc_num(low, 16u);
        {
            /* Unwind-data walk from this handler: the dispatcher frames, then
             * the faulting frame and its callers (PE unwind info, so it does
             * not depend on frame records). Innermost 48 only. */
            const WORD n = RtlCaptureStackBackTrace(0, FDC_FRAMES,
                                                    g_fdc_frames, NULL);
            WORD i;

            fdc_str("\r\n  frames (unwind):");
            for (i = 0; i < n; ++i)
                fdc_addr((ULONG64)(ULONG_PTR)g_fdc_frames[i]);
        }
#if defined(__aarch64__)
        {
            const CONTEXT *c = ep->ContextRecord;
            ULONG64 fp = c->Fp, next;
            unsigned total = 0, i;

            fdc_str(" sp ");
            fdc_num(c->Sp, 16u);
            fdc_str(" pc");
            fdc_addr(c->Pc);
            fdc_str(" lr");
            fdc_addr(c->Lr);
            fdc_str("\r\n  frames (fp chain):");
            /* Frame records {fp, lr} live between sp and the stack base,
             * 16-byte aligned, strictly increasing. */
            while (fp >= c->Sp && fp <= (ULONG64)high - 16u &&
                   (fp & 15u) == 0u && total < 1000000u) {
                const ULONG64 *record = (const ULONG64 *)(ULONG_PTR)fp;
                if (total < FDC_HEAD)
                    fdc_addr(record[1]);
                else
                    g_fdc_tail[(total - FDC_HEAD) % FDC_TAIL] = record[1];
                total++;
                next = record[0];
                if (next <= fp)
                    break;
                fp = next;
            }
            fdc_str("\r\n  depth ");
            fdc_num(total, 10u);
            if (total > FDC_HEAD) {
                unsigned tail = total - FDC_HEAD;
                unsigned count = tail < FDC_TAIL ? tail : FDC_TAIL;
                fdc_str(", outermost:");
                for (i = tail - count; i < tail; ++i)
                    fdc_addr(g_fdc_tail[i % FDC_TAIL]);
            }
        }
#endif
        g_fdc_text[g_fdc_len++] = '\r';
        g_fdc_text[g_fdc_len++] = '\n';
        (void)WriteFile(g_fdc_file, g_fdc_text, g_fdc_len, &written, NULL);
    }
    InterlockedExchange(&g_fdc_busy, 0);
    return EXCEPTION_CONTINUE_SEARCH;
}

struct fd_helper {
    HRESULT (*fn)(void *);
    void *ctx;
    struct TRITON_DEVICE *handoff;
    HRESULT hr;
};

static DWORD WINAPI
tritonFdHelper(LPVOID param)
{
    struct fd_helper *h = (struct fd_helper *)param;
    ULONG guarantee = 64u * 1024u;
    int published = 0;

    (void)SetThreadStackGuarantee(&guarantee);
    tritonFdLogStack("helper: before backend create");
    if (h->handoff != NULL) {
        published = tritonBridgeSetThreadHandoff(h->handoff);
        if (!published) {
            tritonFdLog("helper: device bridge handoff NOT published; "
                        "backend create not run");
            h->hr = E_FAIL;
            return 0;
        }
    }
    h->hr = h->fn(h->ctx);
    if (published)
        tritonBridgeClearThreadHandoff(h->handoff);
    tritonFdLogStack("helper: after backend create");
    tritonFdLog("helper: backend create returned hr=0x%08lx bridge=%s",
                (unsigned long)h->hr, published ? "published" : "none");
    return 0;
}

HRESULT
tritonFdRunBackend(HRESULT (*fn)(void *), void *ctx,
                   struct TRITON_DEVICE *handoff)
{
    struct fd_helper h = {fn, ctx, handoff, E_FAIL};
    ULONG guarantee = 64u * 1024u;
    HANDLE thread, file = INVALID_HANDLE_VALUE;
    PVOID veh = NULL;
    BOOL own_veh = FALSE;
    DWORD tid = 0, waited = 0;

    (void)SetThreadStackGuarantee(&guarantee);
    InitOnceExecuteOnce(&g_fd_once, tritonFdReadKey, NULL, NULL);
    if (g_fd_log[0] != L'\0' &&
        InterlockedCompareExchange(&g_fdc_installed, 1, 0) == 0) {
        own_veh = TRUE;
        file = CreateFileW(g_fd_log, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE) {
            g_fdc_file = file;
            g_fdc_records = 0;
            g_fdc_skipped = 0;
            veh = AddVectoredExceptionHandler(1, tritonFdCrashHandler);
        }
    }
    tritonFdLog("backend: crash logger %s",
                veh ? "installed" : (own_veh ? "NOT installed" : "shared"));
    thread = CreateThread(NULL, 8u << 20, tritonFdHelper, &h,
                          STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
    if (thread == NULL) {
        tritonFdLog("backend: CreateThread (8 MB reserve) failed %lu; refusing",
                    GetLastError());
        h.hr = E_OUTOFMEMORY;
    } else {
        tritonFdLog("backend: create runs on helper thread %lu (8 MB reserve)",
                    tid);
        while (WaitForSingleObject(thread, 5000) == WAIT_TIMEOUT) {
            waited += 5u;
            tritonFdLog("backend: helper %lu still running after %lu s", tid,
                        waited);
        }
        CloseHandle(thread);
    }
    if (veh != NULL)
        RemoveVectoredExceptionHandler(veh);
    if (file != INVALID_HANDLE_VALUE) {
        /* A handler still running on another thread holds the busy flag:
         * take it before the handle goes away. */
        while (InterlockedCompareExchange(&g_fdc_busy, 1, 0) != 0)
            Sleep(1);
        g_fdc_file = INVALID_HANDLE_VALUE;
        InterlockedExchange(&g_fdc_busy, 0);
        CloseHandle(file);
        tritonFdLog("backend: crash logger removed, records=%ld skipped=%ld",
                    g_fdc_records, g_fdc_skipped);
    }
    if (own_veh)
        InterlockedExchange(&g_fdc_installed, 0);
    return h.hr;
}
