/* SPDX-License-Identifier: MIT */
/*
 * tso-run.exe - Run an x86/x64 Windows app with barrier-free Prism
 * (ARM64SINGLECORESPECIFIC) + refcounted Apple Silicon hardware TSO.
 *
 * Usage:
 *   tso-run.exe [--quiet] <program.exe> [args...]
 *   tso-run.exe --register   [--system] <program.exe>
 *   tso-run.exe --unregister [--system] <program.exe>
 *
 * Opens \\.\AppleTso (GENERIC_READ; no elevation needed once the driver is
 * running), acquires a handle-bound TSO session, launches the target with
 * __COMPAT_LAYER=ARM64SINGLECORESPECIFIC, waits for exit, and closes the
 * handle. Even if tso-run.exe is killed or crashes, the Windows kernel runs
 * IRP_MJ_CLEANUP and automatically turns hardware TSO off when the last session ends.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <string>

#include "AppleTsoIoctl.h"

/*
 * Windows Prism's ARM64SINGLECORESPECIFIC compatibility layer disables
 * software memory-ordering barriers, AND also pins process/thread affinity
 * to a single core (typically CPU 0 = 0x1, or another single-core mask such
 * as CPU 1 = 0x2 chosen by Windows) assuming no hardware TSO. Because
 * AppleTso enables Apple Silicon hardware TSO (ACTLR_EL1[EnTSO]=1) across
 * all cores, detect the shim's single-core pin mask from the process or main
 * thread and restore full multi-core affinity (sysMask) for the child process
 * and any thread pinned to that shim mask, while preserving deliberate
 * application thread pins on other cores.
 */
typedef LONG (NTAPI *PFN_NtQueryInformationThread)(
    HANDLE ThreadHandle,
    ULONG ThreadInformationClass,
    PVOID ThreadInformation,
    ULONG ThreadInformationLength,
    PULONG ReturnLength);

typedef struct _APPLE_TSO_THREAD_BASIC_INFORMATION {
    LONG ExitStatus;
    PVOID TebBaseAddress;
    ULONG_PTR UniqueProcess;
    ULONG_PTR UniqueThread;
    DWORD_PTR AffinityMask;
    LONG Priority;
    LONG BasePriority;
} APPLE_TSO_THREAD_BASIC_INFORMATION;

static inline bool is_single_core_mask(DWORD_PTR mask) {
    return mask != 0 && (mask & (mask - 1)) == 0;
}

static bool query_thread_affinity_ro(HANDLE hThread, DWORD expectedPid, DWORD_PTR *outMask) {
    static PFN_NtQueryInformationThread pNtQuery = NULL;
    static bool resolved = false;
    if (!resolved) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll != NULL) {
            pNtQuery = (PFN_NtQueryInformationThread)GetProcAddress(ntdll, "NtQueryInformationThread");
        }
        resolved = true;
    }
    if (pNtQuery == NULL) {
        return false;
    }
    APPLE_TSO_THREAD_BASIC_INFORMATION tbi = {};
    ULONG retLen = 0;
    if (pNtQuery(hThread, 0 /* ThreadBasicInformation */, &tbi, sizeof(tbi), &retLen) != 0) {
        return false;
    }
    if (tbi.UniqueProcess != (ULONG_PTR)expectedPid || tbi.AffinityMask == 0) {
        return false;
    }
    *outMask = tbi.AffinityMask;
    return true;
}

static unsigned unpin_child_affinity(DWORD pid, HANDLE hProc, HANDLE hMainThread,
                                     DWORD_PTR targetMask, DWORD_PTR *shimPinMask) {
    if (targetMask == 0 || is_single_core_mask(targetMask)) {
        return 0;
    }
    DWORD_PTR procMask = 0, sysMask = 0;
    if (GetProcessAffinityMask(hProc, &procMask, &sysMask) && procMask != targetMask) {
        if (*shimPinMask == 0 && is_single_core_mask(procMask)) {
            *shimPinMask = procMask;
        }
        SetProcessAffinityMask(hProc, targetMask);
    }

    /* Detect the shim's single-core mask from the initial main thread during
     * early process startup (before application worker threads apply their own
     * deliberate core pins). Never promote arbitrary worker-thread masks. */
    if (*shimPinMask == 0 && hMainThread != NULL) {
        DWORD_PTR mainMask = 0;
        if (query_thread_affinity_ro(hMainThread, pid, &mainMask) && is_single_core_mask(mainMask)) {
            *shimPinMask = mainMask;
            if (SetThreadAffinityMask(hMainThread, targetMask) != 0) {
                /* Counted below only if not already unpinned; return early if just probing. */
            }
        }
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }
    unsigned unpinned = 0;
    DWORD_PTR matchMask = (*shimPinMask != 0) ? *shimPinMask : (DWORD_PTR)1ULL;
    THREADENTRY32 te = {};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(te.th32OwnerProcessID) &&
                te.th32OwnerProcessID == pid) {
                HANDLE hThread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION,
                                            FALSE, te.th32ThreadID);
                if (hThread != NULL) {
                    DWORD_PTR curMask = 0;
                    if (query_thread_affinity_ro(hThread, pid, &curMask)) {
                        if (curMask == matchMask) {
                            if (SetThreadAffinityMask(hThread, targetMask) != 0) {
                                unpinned++;
                            }
                        }
                    } else {
                        DWORD_PTR prev = SetThreadAffinityMask(hThread, targetMask);
                        if (prev == matchMask) {
                            unpinned++;
                        } else if (prev != 0 && prev != targetMask) {
                            SetThreadAffinityMask(hThread, prev);
                        }
                    }
                    CloseHandle(hThread);
                }
            }
            te.dwSize = sizeof(te);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return unpinned;
}

static const wchar_t *kLayersSubkey =
    L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers";

static std::wstring quote_arg(const wchar_t *arg) {
    if (!arg || !*arg) return L"\"\"";
    bool need = false;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L' ' || *p == L'\t' || *p == L'"') { need = true; break; }
    }
    if (!need) return std::wstring(arg);
    std::wstring out = L"\"";
    size_t bs = 0;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L'\\') {
            bs++;
        } else if (*p == L'"') {
            out.append(bs * 2 + 1, L'\\');
            out.push_back(L'"');
            bs = 0;
        } else {
            out.append(bs, L'\\');
            out.push_back(*p);
            bs = 0;
        }
    }
    out.append(bs * 2, L'\\');
    out.push_back(L'"');
    return out;
}

static bool has_token_ci(const std::wstring &s, const wchar_t *tok) {
    size_t tok_len = wcslen(tok);
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == L' ' || s[i] == L'\t' || s[i] == L'~')) i++;
        size_t start = i;
        while (i < s.size() && s[i] != L' ' && s[i] != L'\t') i++;
        if (i - start == tok_len && _wcsnicmp(s.c_str() + start, tok, tok_len) == 0) {
            return true;
        }
    }
    return false;
}

static int do_register(const wchar_t *raw_path, bool enable, bool system_scope) {
    wchar_t full[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(raw_path, (DWORD)(sizeof(full) / sizeof(full[0])), full, NULL);
    if (n == 0 || n >= sizeof(full) / sizeof(full[0])) {
        fwprintf(stderr, L"tso-run: failed to resolve path '%ls' (err=%lu)\n", raw_path, GetLastError());
        return 2;
    }

    HKEY root = system_scope ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    HKEY hKey = NULL;
    LONG rc = RegCreateKeyExW(root, kLayersSubkey, 0, NULL, 0,
                              KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &hKey, NULL);
    if (rc != ERROR_SUCCESS) {
        fwprintf(stderr, L"tso-run: failed to open %ls AppCompatFlags\\Layers (err=%ld)\n",
                 system_scope ? L"HKLM" : L"HKCU", rc);
        return 2;
    }

    wchar_t cur[2048];
    DWORD curBytes = sizeof(cur) - sizeof(wchar_t);
    DWORD type = 0;
    std::wstring existing;
    if (RegQueryValueExW(hKey, full, NULL, &type, (LPBYTE)cur, &curBytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        cur[curBytes / sizeof(wchar_t)] = L'\0';
        existing = cur;
    }

    if (enable) {
        if (!has_token_ci(existing, APPLE_TSO_PRISM_LAYER_W)) {
            if (existing.empty()) {
                existing = std::wstring(L"~ ") + APPLE_TSO_PRISM_LAYER_W;
            } else {
                existing += L" ";
                existing += APPLE_TSO_PRISM_LAYER_W;
            }
        }
        rc = RegSetValueExW(hKey, full, 0, REG_SZ,
                            (const BYTE *)existing.c_str(),
                            (DWORD)((existing.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hKey);
        if (rc != ERROR_SUCCESS) {
            fwprintf(stderr, L"tso-run: RegSetValueExW failed (err=%ld)\n", rc);
            return 2;
        }
        wprintf(L"Registered [%ls] %ls = \"%ls\"\n",
                system_scope ? L"HKLM" : L"HKCU", full, existing.c_str());
        return 0;
    } else {
        /* Remove ARM64SINGLECORESPECIFIC; delete value if no other tokens remain. */
        std::wstring rebuilt;
        size_t i = 0;
        bool saw_tilde = false;
        while (i < existing.size()) {
            while (i < existing.size() && (existing[i] == L' ' || existing[i] == L'\t')) i++;
            size_t start = i;
            while (i < existing.size() && existing[i] != L' ' && existing[i] != L'\t') i++;
            if (i == start) break;
            std::wstring tok = existing.substr(start, i - start);
            if (tok == L"~") { saw_tilde = true; continue; }
            if (_wcsicmp(tok.c_str(), APPLE_TSO_PRISM_LAYER_W) == 0) continue;
            if (!rebuilt.empty()) rebuilt += L" ";
            rebuilt += tok;
        }
        if (rebuilt.empty()) {
            rc = RegDeleteValueW(hKey, full);
            RegCloseKey(hKey);
            if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
                fwprintf(stderr, L"tso-run: RegDeleteValueW failed (err=%ld)\n", rc);
                return 2;
            }
            wprintf(L"Unregistered [%ls] %ls\n", system_scope ? L"HKLM" : L"HKCU", full);
            return 0;
        }
        if (saw_tilde) rebuilt = std::wstring(L"~ ") + rebuilt;
        rc = RegSetValueExW(hKey, full, 0, REG_SZ,
                            (const BYTE *)rebuilt.c_str(),
                            (DWORD)((rebuilt.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hKey);
        if (rc != ERROR_SUCCESS) {
            fwprintf(stderr, L"tso-run: RegSetValueExW failed (err=%ld)\n", rc);
            return 2;
        }
        wprintf(L"Updated [%ls] %ls = \"%ls\"\n",
                system_scope ? L"HKLM" : L"HKCU", full, rebuilt.c_str());
        return 0;
    }
}

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  tso-run.exe [--quiet] [--keep-single-core] <program.exe> [args...]\n"
            "  tso-run.exe --register   [--system] <program.exe>\n"
            "  tso-run.exe --unregister [--system] <program.exe>\n");
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) {
        usage();
        return 1;
    }

    int idx = 1;
    bool quiet = false;
    bool keep_single_core = false;
    if (wcscmp(argv[idx], L"--register") == 0 || wcscmp(argv[idx], L"--unregister") == 0) {
        bool reg = (wcscmp(argv[idx], L"--register") == 0);
        idx++;
        bool sys = false;
        if (idx < argc && wcscmp(argv[idx], L"--system") == 0) {
            sys = true;
            idx++;
        }
        if (idx >= argc) {
            usage();
            return 1;
        }
        return do_register(argv[idx], reg, sys);
    }
    while (idx < argc) {
        if (wcscmp(argv[idx], L"--quiet") == 0) {
            quiet = true;
            idx++;
        } else if (wcscmp(argv[idx], L"--keep-single-core") == 0) {
            keep_single_core = true;
            idx++;
        } else {
            break;
        }
    }
    if (idx >= argc) {
        usage();
        return 1;
    }

    HANDLE hDrv = CreateFileW(APPLE_TSO_USER_PATH_W, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hDrv == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"tso-run: failed to open %ls (err=%lu). Is AppleTso running?\n",
                 APPLE_TSO_USER_PATH_W, GetLastError());
        return 2;
    }

    APPLE_TSO_STATE_OUT st = {};
    DWORD bytes = 0;
    if (!DeviceIoControl(hDrv, IOCTL_APPLE_TSO_SESSION_ACQUIRE,
                         NULL, 0, &st, sizeof(st), &bytes, NULL)) {
        fwprintf(stderr, L"tso-run: IOCTL_APPLE_TSO_SESSION_ACQUIRE failed (err=%lu)\n", GetLastError());
        CloseHandle(hDrv);
        return 2;
    }
    if (!quiet) {
        fprintf(stderr, "[tso-run] acquired Apple Silicon HW TSO session (effective=%u handle=%u auto=%u manual=%u)\n",
                st.EffectiveTso, st.HandleSessions, st.AutoSessions, st.ManualPin);
    }

    /* Inject ARM64SINGLECORESPECIFIC into child __COMPAT_LAYER */
    wchar_t curLayer[1024];
    DWORD nLayer = GetEnvironmentVariableW(L"__COMPAT_LAYER", curLayer,
                                           (DWORD)(sizeof(curLayer) / sizeof(curLayer[0])));
    std::wstring newLayer = APPLE_TSO_PRISM_LAYER_W;
    if (nLayer > 0 && nLayer < sizeof(curLayer) / sizeof(curLayer[0])) {
        std::wstring prev(curLayer, nLayer);
        if (has_token_ci(prev, APPLE_TSO_PRISM_LAYER_W)) {
            newLayer = prev;
        } else {
            newLayer = prev + L" " + APPLE_TSO_PRISM_LAYER_W;
        }
    }
    SetEnvironmentVariableW(L"__COMPAT_LAYER", newLayer.c_str());

    std::wstring cmdline;
    for (int i = idx; i < argc; i++) {
        if (i > idx) cmdline += L" ";
        cmdline += quote_arg(argv[i]);
    }
    std::wstring mutable_cmd = cmdline;

    DWORD_PTR selfProcMask = 0, sysMask = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &selfProcMask, &sysMask);
    if (sysMask == 0) sysMask = selfProcMask;

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(NULL, &mutable_cmd[0], NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    if (!ok) {
        DWORD err = GetLastError();
        fwprintf(stderr, L"tso-run: CreateProcessW failed (err=%lu) for: %ls\n", err, cmdline.c_str());
        CloseHandle(hDrv);
        return 3;
    }

    if (keep_single_core || sysMask <= 1) {
        WaitForSingleObject(pi.hProcess, INFINITE);
    } else {
        ULONGLONG startMs = GetTickCount64();
        ULONGLONG lastUnpinMs = startMs;
        DWORD_PTR shimPinMask = 0;
        unsigned totalUnpinned = 0;
        bool logged = false;

        /* Fast lightweight startup probe (1ms, no thread-snapshot overhead) to
         * catch ARM64SINGLECORESPECIFIC's exact single-core pin mask during
         * loader init before main() can apply its own deliberate core pins. */
        while (GetTickCount64() - startMs < 100ULL && shimPinMask == 0) {
            DWORD_PTR pm = 0, sm = 0;
            if (GetProcessAffinityMask(pi.hProcess, &pm, &sm) && is_single_core_mask(pm)) {
                shimPinMask = pm;
                SetProcessAffinityMask(pi.hProcess, sysMask);
            }
            DWORD_PTR tm = 0;
            if (query_thread_affinity_ro(pi.hThread, pi.dwProcessId, &tm) && is_single_core_mask(tm)) {
                if (shimPinMask == 0) {
                    shimPinMask = tm;
                }
                if (tm == shimPinMask && SetThreadAffinityMask(pi.hThread, sysMask) != 0) {
                    totalUnpinned++;
                    lastUnpinMs = GetTickCount64();
                    if (!logged && !quiet) {
                        fprintf(stderr, "[tso-run] unpinned ARM64SINGLECORESPECIFIC 0x%llx affinity -> 0x%llx (initial=%u threads)\n",
                                (unsigned long long)shimPinMask,
                                (unsigned long long)sysMask, totalUnpinned);
                        fflush(stderr);
                        logged = true;
                    }
                }
            }
            if (shimPinMask != 0) {
                break;
            }
            if (WaitForSingleObject(pi.hProcess, 1U) != WAIT_TIMEOUT) {
                goto child_exited;
            }
        }

        for (;;) {
            ULONGLONG nowMs = GetTickCount64();
            DWORD pollMs;
            if (nowMs - startMs < 3000ULL) {
                pollMs = 50U;
            } else if (nowMs - lastUnpinMs < 3000ULL) {
                pollMs = 150U;
            } else if (nowMs - lastUnpinMs < 15000ULL) {
                pollMs = 500U;
            } else {
                pollMs = 1000U;
            }
            DWORD wr = WaitForSingleObject(pi.hProcess, pollMs);
            if (wr != WAIT_TIMEOUT) {
                break;
            }
            unsigned n = unpin_child_affinity(pi.dwProcessId, pi.hProcess,
                                              (nowMs - startMs < 1500ULL) ? pi.hThread : NULL,
                                              sysMask, &shimPinMask);
            if (n > 0) {
                lastUnpinMs = GetTickCount64();
                totalUnpinned += n;
                if (!logged && !quiet) {
                    fprintf(stderr, "[tso-run] unpinned ARM64SINGLECORESPECIFIC 0x%llx affinity -> 0x%llx (initial=%u threads)\n",
                            (unsigned long long)(shimPinMask ? shimPinMask : (DWORD_PTR)1ULL),
                            (unsigned long long)sysMask, totalUnpinned);
                    fflush(stderr);
                    logged = true;
                }
            }
        }
    child_exited:
        if (!quiet && totalUnpinned > 0) {
            fprintf(stderr, "[tso-run] total unpinned threads during run: %u (shim mask 0x%llx)\n",
                    totalUnpinned,
                    (unsigned long long)(shimPinMask ? shimPinMask : (DWORD_PTR)1ULL));
            fflush(stderr);
        }
    }
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    /* Explicit release (IRP_MJ_CLEANUP also runs on CloseHandle or crash) */
    APPLE_TSO_STATE_OUT stAfter = {};
    if (DeviceIoControl(hDrv, IOCTL_APPLE_TSO_SESSION_RELEASE,
                        NULL, 0, &stAfter, sizeof(stAfter), &bytes, NULL) && !quiet) {
        fprintf(stderr, "[tso-run] released Apple Silicon HW TSO session (effective=%u handle=%u auto=%u manual=%u)\n",
                stAfter.EffectiveTso, stAfter.HandleSessions, stAfter.AutoSessions, stAfter.ManualPin);
    }
    CloseHandle(hDrv);
    return (int)exitCode;
}
