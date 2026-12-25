/* SPDX-License-Identifier: MIT
 *
 * First-draw experiment on the J813 combined adapter (ACPI\AURA8171\0).
 *
 *   tritonFirstDrawGate()  CreateDevice's gate. Admission only by the driver
 *                          key (decision: tritonFdGate.c, pure): the key has
 *                          AgxwFirstDrawUmd = 'J13F' and the process is
 *                          dwm.exe and wins the per-boot latch, or the key
 *                          has AgxwFirstDrawTest = 'J13F' and the process
 *                          image is AGXW_AGREE_TEST_IMAGE or
 *                          AGXW_AGREE_GEARS_IMAGE (no latch). The
 *                          process environment is never an input. On either
 *                          admission the gate sets HONEYKRISP_RT_DEVICE=1
 *                          for this process before the backend is loaded
 *                          (one shared tail). Returns 2 when admitted (also
 *                          for later devices of the same process), 0 =
 *                          refuse; the old tools value 1 is retired.
 *   tritonFdLog(fmt, ...)  Appends one line to the file named by the driver
 *                          key's AgxwFirstDrawLog (REG_SZ). Silent when the
 *                          value is absent or the file cannot be opened.
 *   tritonFdLogStack(who)  Logs the calling thread's stack limits and use.
 *   tritonFdRunBackend()   Switch-on path only: runs fn(ctx) on a helper
 *                          thread with an 8 MB stack reserve, the device
 *                          bridge handoff published on it, and a crash
 *                          logger (vectored handler) installed meanwhile.
 */
#ifndef TRITON_FIRST_DRAW_H
#define TRITON_FIRST_DRAW_H

#include <windows.h>

#define TRITON_FD_MAGIC 0x4631334Au /* 'J13F' */

struct TRITON_DEVICE;

int tritonFirstDrawGate(void);
/* Clears HONEYKRISP_RT_DEVICE in both environment views after an admission
 * on an adapter older than G15, which has no runtime-device bridge. */
void tritonFdBridgeOff(unsigned generation);
void tritonFdLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void tritonFdLogStack(const char *who);
/* Nonzero only when the driver key has AgxwFirstDrawPresent (REG_DWORD) =
 * TRITON_FD_MAGIC: the real present path. Otherwise LOOK ONLY. */
int tritonFdPresentReal(void);
/* Nonzero only when the driver key has AgxwSharedBgraOnly (REG_DWORD) = 1:
 * the old rule that only 32-bit BGRA/RGBA textures get a shareable runtime
 * allocation. Every other MISC_SHARED texture (DComp's A8_UNORM mask
 * surfaces, FP16/10-bit surfaces) was then created process-local, so DWM
 * could never open it. Absent or any other value: those formats are shared. */
int tritonFdSharedBgraOnly(void);
/* Device call map, first-draw (latch winner) process only. */
int tritonFdMapOn(void);
void tritonFdRuntimeError(const char *where, HRESULT hr);
enum {
    FD_C_DRAW, FD_C_DRAW_INDEXED, FD_C_DRAW_INSTANCED,
    FD_C_DRAW_INDEXED_INSTANCED, FD_C_DRAW_AUTO, FD_C_DRAW_INDIRECT,
    FD_C_DRAW_INDEXED_INDIRECT, FD_C_DISPATCH, FD_C_DISPATCH_INDIRECT,
    FD_C_UAV_CS, FD_C_UAV_OM, FD_C_SO, FD_C_CLEAR_RTV, FD_C_CLEAR_DSV,
    FD_C_CLEAR_UAV, FD_C_CLEAR_VIEW, FD_C_COPY, FD_C_COPY_REGION,
    FD_C_RESOLVE, FD_C_FLUSH, FD_C_RT_SET, FD_C_MAP0,
    FD_C_COUNT = FD_C_MAP0 + 8 /* maps by D3D10_DDI_MAP type 0..7 */
};
extern volatile LONG g_fd_counts[FD_C_COUNT];
#define FD_COUNT(c) InterlockedIncrement(&g_fd_counts[(c)])
/* Queries: op 0 create, 1 begin, 2 end, 3 get data; type = D3D10DDI_QUERY. */
void tritonFdQuery(int op, unsigned type);
/* The frame summary at each of the first three presents (and, at the first,
 * every called entry's count). */
void tritonFdSummaryAtPresent(void);
/* A first-of-a-kind detail line, first-draw process only. */
#define FD_FIRST_DETAIL(...) do {                             \
        if (tritonFdMapOn())                                  \
            FD_FIRST_CALL(__VA_ARGS__);                       \
    } while (0)
/* A resource's identity for detail lines: "%u %ux%u p%u s%u". */
#define FD_RID(r)                                                         \
    (r) ? (unsigned)(r)->hKMAllocation : 0u,                              \
    (r) ? (unsigned)(r)->Width : 0u, (r) ? (unsigned)(r)->Height : 0u,    \
    (r) && (r)->CreatedAsPrimary ? 1u : 0u, (r) && (r)->IsShared ? 1u : 0u

/* Call map: log once per call site (the first call only). */
#define FD_FIRST_CALL(...) do {                               \
        static volatile LONG _fd_first_call;                  \
        if (_fd_first_call == 0 &&                            \
            InterlockedExchange(&_fd_first_call, 1) == 0)     \
            tritonFdLog(__VA_ARGS__);                         \
    } while (0)
HRESULT tritonFdRunBackend(HRESULT (*fn)(void *), void *ctx,
                           struct TRITON_DEVICE *handoff);

#endif
