/* SPDX-License-Identifier: MIT
 *
 * agxw_agreement.h -- THE AGREEMENT between the three pieces of the J813
 * combined driver package, written once (design decision 2, 2026-11-21).
 *
 *   AppleAgxWddm.sys       the kernel driver   (drivers/AppleAgxWddm/km)
 *   AuroraD3D11Triton.dll  our Direct3D 11 user-mode driver   (umd/)
 *   vulkan_asahi.dll       the Mesa Vulkan driver, D3DKMT winsys, built
 *                          from the Mesa commit pinned in tools/one-tree/PINS.json
 *
 * All three compile this header: agxw_contract.h includes it at its end, and
 * each of the three includes agxw_contract.h (Mesa through the contract
 * directory in src/asahi/lib/meson.build). A change to anything here is ONE
 * commit of this tree touching every side it concerns, plus a new Mesa pin
 * when Mesa's side changes. tools/one-tree/build-package.py builds all three
 * from one commit of this tree and checks the version marker in each.
 *
 *   1. the version             4. a present
 *   2. a GPU job               5. the switches (driver-key values)
 *   3. the VA layout and the   6. what the kernel may refuse
 *      shader window           7. what is not part of this agreement
 *
 * What is a rule here is a rule for all three. Where the code does not yet
 * keep a rule, section 6 and drivers/AppleAgxWddm/REFUSALS-FATAL.md say so.
 */
#ifndef AGXW_AGREEMENT_H
#define AGXW_AGREEMENT_H

#ifndef AGXW_CONTRACT_H
#error "include agxw_contract.h, which includes this header at its end"
#endif

/* ---------------------------------------------------------------------------
 * 1. The version. One number for the package: the kernel image, our DLL,
 * the Vulkan driver and the INF's DriverVer. The build script reads it from
 * here and nowhere else; each binary carries AGXW_PACKAGE_VERSION_MARKER
 * (agxw_contract.c defines it, kept by `used`), which the build checks.
 * ------------------------------------------------------------------------- */
#define AGXW_PACKAGE_VERSION_MAJOR 0
#define AGXW_PACKAGE_VERSION_MINOR 51
#define AGXW_PACKAGE_VERSION_BUILD 5
#define AGXW_PACKAGE_VERSION_REVISION 0
#define AGXW_PACKAGE_VERSION_STRING "0.51.5.0"
#define AGXW_PACKAGE_VERSION_MARKER "AGXW-PACKAGE-VERSION 0.51.5.0 J813 one tree"

extern const char agxw_package_version_marker[];

/* ---------------------------------------------------------------------------
 * 2. A GPU job on J813 (T8142, G17 'G'): submit private-data version 6.
 *
 * CONTEXT. D3DKMTCreateContextVirtual with struct agxw_context_private
 * (version 1, 24 bytes): priority, flags (VA_INTERLOCK or 0), usc_exec_base
 * = AGXW_J813_USC_EXEC_BASE (section 3). The kernel refuses a context whose
 * base is not a 4 GiB-aligned user address at or above the driver base
 * (agxw_profile_context_private_validate); that refusal is an error to the
 * caller, not a crash.
 *
 * WHEN v6. The Vulkan driver chooses v6 only when the adapter identity says
 * chip 0x8142, generation 17, variant 'G' and submit_private_max_version 6;
 * the kernel reports 6 only with its primary-write contract on. Nothing else
 * is accepted on J813 (agxw_profile_submit_private_validate).
 *
 * THE BLOB. struct agxw_submit_private_v6: version 6, struct_size 32, flags
 * exactly AGXW_AGREE_V6_FLAGS, no syncs (in/out counts 0), result_allocation
 * 0; then read_range_count read ranges, then primary_write_range_count write
 * ranges, each {gpu_va, length}, each vector ascending with no overlap
 * (touching is allowed); blob size exactly 32 + 16 x (reads + writes).
 *
 * WHAT A JOB READS. Anything mapped in its VM. The READ vector is a superset
 * of every CPU-writable range the GPU may read: the Vulkan driver names the
 * staging DMA BO and every BO with a CPU mapping or SHARED/SHAREABLE, whole.
 * At most AGXW_MAX_READ_RANGES_PER_SUBMIT ranges and AGXW_AGREE_V6_PAGES_PER
 * _VECTOR 16 KiB pages. The kernel acts on declared pages only: an undeclared
 * page is read by the GPU as it is.
 *
 * WHAT A JOB WRITES. Any page its VM maps writable. Every write that can
 * land in a primary is in the WRITE vector: render-pass attachments and
 * resolves, transfer destinations (whole image or buffer span), compute only
 * inside a transfer scope. At most AGXW_MAX_PRIMARY_WRITE_RANGES ranges and
 * AGXW_AGREE_V6_PAGES_PER_VECTOR pages; reads plus writes at most
 * AGXW_MAX_PRIMARY_REFERENCE_PAGES pages. A command whose primary writes
 * cannot be listed (a shader writing memory, transform feedback, compute
 * outside a transfer scope, an internal helper write outside a scope, sparse
 * or aliased images) is never submitted: the Vulkan driver loses the device.
 *
 * ONE COMMAND per submit. Waits: WaitForSynchronizationObjectFromGpu on the
 * context before the submit; signals: SignalSynchronizationObjectFromGpu
 * after it (monitored fences). An accepted submit is reported complete on its
 * fence, in submission order, or the context goes through a TDR; it is never
 * dropped silently.
 * ------------------------------------------------------------------------- */
#define AGXW_AGREE_SUBMIT_VERSION AGXW_SUBMIT_PRIVATE_VERSION_V6
#define AGXW_AGREE_V6_FLAGS \
    (AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE)
#define AGXW_AGREE_V6_PAGES_PER_VECTOR AGXW_MAX_PRIMARY_WRITE_PAGES
#define AGXW_AGREE_J813_CHIP_ID 0x8142u
#define AGXW_AGREE_J813_GPU_GENERATION 17u
#define AGXW_AGREE_J813_GPU_VARIANT 'G'
#define AGXW_AGREE_J516C_CHIP_ID 0x6031u
#define AGXW_AGREE_J516C_GPU_GENERATION 15u
#define AGXW_AGREE_J516C_GPU_VARIANT 'C'
#define AGXW_AGREE_J313_CHIP_ID 0x8103u
#define AGXW_AGREE_J313_GPU_GENERATION 13u
#define AGXW_AGREE_J313_GPU_VARIANT 'G'

_Static_assert(AGXW_AGREE_SUBMIT_VERSION == 6u, "agreement: J813 submits are v6");
_Static_assert(AGXW_AGREE_V6_FLAGS == 0x12u, "agreement: v6 flags are 0x2|0x10");
_Static_assert(sizeof(struct agxw_submit_private_v6) == 32, "agreement: v6 header is 32 bytes");
_Static_assert(offsetof(struct agxw_submit_private_v6, read_range_count) == 24,
               "agreement: v6 read count at 24");
_Static_assert(offsetof(struct agxw_submit_private_v6, primary_write_range_count) == 28,
               "agreement: v6 write count at 28");
_Static_assert(sizeof(struct agxw_submit_read_range) == 16, "agreement: a range is 16 bytes");
_Static_assert(AGXW_MAX_READ_RANGES_PER_SUBMIT == 256u, "agreement: 256 read ranges");
_Static_assert(AGXW_MAX_PRIMARY_WRITE_RANGES == 20u, "agreement: 20 write ranges");
_Static_assert(AGXW_AGREE_V6_PAGES_PER_VECTOR == 16384u, "agreement: 16384 pages per vector");
_Static_assert(AGXW_MAX_PRIMARY_REFERENCE_PAGES == 32768u, "agreement: 32768 pages per submit");
_Static_assert(AGXW_PAGE_SIZE == 16384u, "agreement: 16 KiB GPU pages");
_Static_assert(AGXW_CONTEXT_PRIVATE_VERSION == 1u, "agreement: context private v1");
_Static_assert(sizeof(struct agxw_context_private) == 24, "agreement: context private is 24 bytes");

/* ---------------------------------------------------------------------------
 * 3. The VA layout of a J813 device VM and the shader (USC) window.
 *
 * User VA: [0x4000, 2^42 - 0x8000) minus the kernel's private range. The
 * kernel's driver objects live in [AGXW_J813_DRIVER_START, AGXW_J813_DRIVER
 * _END) inside every device VM; user mode never maps there. The shader window
 * is 4 GiB at AGXW_J813_USC_EXEC_BASE = 0x100_0000_0000: every context's
 * usc_exec_base on J813 is exactly this value (our DLL's present context
 * included; boot 166's refused present used the G14 value 0x4000), and the
 * kernel's job translation uses the same value.
 * ------------------------------------------------------------------------- */
#define AGXW_J813_USER_START UINT64_C(0x0000000000004000)
#define AGXW_J813_USER_END ((UINT64_C(1) << 42) - UINT64_C(0x8000))
#define AGXW_42BIT_USC_EXEC_BASE UINT64_C(0x0000010000000000)
#define AGXW_J813_USC_EXEC_BASE AGXW_42BIT_USC_EXEC_BASE
#define AGXW_J313_USC_EXEC_BASE UINT64_C(0x0000001100000000)
#define AGXW_J813_USC_WINDOW_SIZE (UINT64_C(1) << 32)

_Static_assert((AGXW_J813_USC_EXEC_BASE & (AGXW_J813_USC_WINDOW_SIZE - 1u)) == 0,
               "agreement: the shader window is 4 GiB aligned");
_Static_assert(AGXW_J813_USC_EXEC_BASE >= AGXW_J813_DRIVER_END,
               "agreement: the shader window is above the driver range");
_Static_assert(AGXW_J813_USC_EXEC_BASE + AGXW_J813_USC_WINDOW_SIZE <= AGXW_J813_USER_END,
               "agreement: the shader window is user VA");

/* ---------------------------------------------------------------------------
 * 4. A present, as built in 0.21.0.0 (copy to the panel; no direct scan-out).
 *
 * - Our DLL makes one present context per device (CreateContextVirtual,
 *   flags VA_INTERLOCK, usc_exec_base as in section 3).
 * - A present is pfnPresentCb on that context: a FLIP (Flip, FlipWithNoWait
 *   or RedirectedFlip) of a standard primary of the mode's size, PRIMARY and
 *   SHAREABLE. DxgkDdiPresent returns success with an empty DMA buffer.
 *   A copy (Blt) present is refused there with STATUS_INVALID_PARAMETER; a
 *   flip of a surface that is not shareable with STATUS_GRAPHICS_CANNOTCOLOR
 *   CONVERT. Both are errors to the DLL, not crashes.
 * - The scheduler then submits that packet. Once the kernel classifies a
 *   packet as a user present (AgxwSubmitUserPresentPacket) it retires it in
 *   fence order and returns success: a present the kernel accepted at
 *   DxgkDdiPresent is never refused at submit.
 * - dxgkrnl programs the flip through SetVidPnSourceAddress (or its MPO
 *   variants). The flip worker fills a snapshot slot from the primary's CPU
 *   backing (written back from the GPU's shadow when the job that drew it
 *   retired) and points the display at the slot. A flip whose copy cannot be
 *   made at once is parked at most 250 ms, then completed with the retained
 *   picture; a flip is never left without a completion.
 * - The DLL presents for real only with AgxwFirstDrawPresent (section 5);
 *   otherwise it logs the present and fails it ("look only").
 * ------------------------------------------------------------------------- */
#define AGXW_AGREE_FLIP_PARK_MAX_MS 250u

/* ---------------------------------------------------------------------------
 * 5. The switches: REG_DWORD values in the device's driver key, each on only
 * when exactly AGXW_AGREE_SWITCH_ON ('J13F'). No machine-wide environment
 * variable is ever part of this agreement.
 *
 *   AgxwFirstDrawLift  kernel: GPU submits on the combined adapter pass
 *                          the no-producer refusal (off: refused).
 *   AgxwFirstDrawUmd       DLL: dwm.exe may get a device (one per boot).
 *   AgxwFirstDrawTest      DLL: the process whose image base name is
 *                          AGXW_AGREE_TEST_IMAGE or AGXW_AGREE_GEARS_IMAGE
 *                          (ASCII case-insensitive) may get a device; no
 *                          per-boot latch, never dwm's. The names are fixed
 *                          here, never read from the registry. The gears
 *                          program is named with boot 2's package (the
 *                          coordinator's ruling of 2026-11-21) under the same
 *                          switch; naming it does not put it in any boot.
 *   AgxwFirstDrawAll       DLL: any non-dwm.exe process with a valid image
 *                          base name may get a device (desktop shell, Task
 *                          Manager, DirectX 11 applications); no per-boot
 *                          latch, never dwm's. dwm.exe still requires
 *                          AgxwFirstDrawUmd and its per-boot latch.
 *   AgxwFirstDrawPresent   DLL: the real present path (off: look only).
 *   AgxwFirstDrawLog       DLL (REG_SZ): the DLL's log file.
 *   AgxwSnapshotSlotCache  kernel start parameter (DWORD 1), not a switch.
 *   HK_WIN32_COMPLETION_TRACKING  Mesa build-time switch, not a driver-key
 *                          value: set by build-windows.sh from
 *                          HONEYKRISP_COMPLETION_TRACKING (hk_cmd_pool.h),
 *                          default on; adds one fence signal after each
 *                          job, outside the v6 blob, enabling compute submit
 *                          packing and the pack cache.
 *
 * The DLL admits a process to CreateDevice ONLY through AgxwFirstDrawUmd,
 * AgxwFirstDrawTest or AgxwFirstDrawAll; the process environment is never an
 * input. On any admission the DLL itself sets HONEYKRISP_RT_DEVICE=1 for that
 * process, the variable Mesa reads to choose its runtime-device bridge.
 * ------------------------------------------------------------------------- */
#define AGXW_AGREE_SWITCH_ON 0x4631334Au /* 'J13F' */
#define AGXW_AGREE_TEST_IMAGE "aurora-offscreen-test.exe"
#define AGXW_AGREE_GEARS_IMAGE "aurora-gears-test.exe"

/* ---------------------------------------------------------------------------
 * 6. What the kernel may refuse.
 *
 * Every refusal the kernel may return to a request of the three pieces, by
 * class. CALLER: an error the calling process sees (a failed create, a lost
 * device); the machine goes on. FATAL: a DDI where Windows treats failure as
 * fatal (paging operations in DxgkDdiBuildPagingBuffer, the submit path,
 * SetVidPnSourceAddress, fence queries, reset): the kernel must never refuse
 * there; every such site is listed in drivers/AppleAgxWddm/REFUSALS-FATAL.md
 * with "cannot happen, because", "bug, fixed in", or "open".
 *
 * X(name, ddi, status, class, condition)
 * ------------------------------------------------------------------------- */
enum agxw_refusal_class {
    AGXW_REFUSAL_CALLER = 1,
    AGXW_REFUSAL_FATAL = 2
};

#define AGXW_AGREEMENT_REFUSALS(X) /* REFUSAL-LIST-PENDING */

/* ---------------------------------------------------------------------------
 * 7. What is not part of this agreement.
 *
 * A backing pool (AGBP). The J813 uses none: Aura produces no pool, and the
 * driver's J813 paths never acquire one. Both existing sides of AGBP v1, m1n1
 * 3b04bd5 (src/gpu_backing_pool_abi.h) and the driver's core/agxw_backing_pool.h
 * (its validator in agxw_backing_pool.c), are hard-coded to T6020 / G14 'S',
 * the J414s. tests/run-host-tests.sh checks their parity only when given
 * --m1n1-git ("legacy J414s backing-pool parity"); it gates no J813 package.
 * If an Aura machine ever needs a pool, the header in Aura, pinned by blob,
 * with a real producer, comes first and gets its own design.
 * ------------------------------------------------------------------------- */

#endif /* AGXW_AGREEMENT_H */
