/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_INITDATA_H
#define NTASI_AGX_INITDATA_H

/*
 * Apple AGX GPU firmware "initdata" contract, host-testable seam: the config
 * graph the driver builds in host/kernel memory and hands the gfx-asc
 * firmware in the INIT message (`ntasi_agx_msg_init()` in agx-cmdstream-core;
 * `msg = 0x81<<48 | (initdata_dva & ((1<<44)-1))`, agx/__init__.py:15-18).
 *
 * Ported from the MIT-licensed m1n1 driver:
 *   - repos/m1n1/proxyclient/m1n1/fw/agx/initdata.py ("initdata.py" below,
 *     2148 lines) -- the `construct`-based wire-format definitions.
 *   - repos/m1n1/proxyclient/m1n1/agx/initdata.py ("builder.py" below, 662
 *     lines) -- the concrete-value *builder* that fills those structs for a
 *     real boot; used here only as evidence for field ORDER/VALUES (e.g. the
 *     real `UatLevelInfo(36,8,...)` triple), never as a layout source (that's
 *     initdata.py's job).
 *   - repos/m1n1/proxyclient/m1n1/fw/agx/channels.py ("channels.py" below)
 *     for `ChannelInfo`/`ChannelInfoSet`.
 *   - repos/m1n1/proxyclient/m1n1/hw/agx.py ("hw/agx.py" below) for the
 *     `R_FAULT_INFO` MMIO fault register, decoded here alongside
 *     `AGXFaultInfo` since both describe the same GPU fault event.
 * Cross-checked against drivers/AppleAgxGpu/README.md SS6 (initdata graph
 * shape) and SS8.3 (this seam's charter).
 *
 * SCOPE, precisely: the original field catalog covers G13/G14/G14X GPU
 * generations (M1 and M2 families, INCLUDING M2 Pro/Max/Ultra) at firmware
 * **older than V13_0B4** (the oldest fully-specified layout -- i.e. every
 * `Ver("V >= V13_0B4", ...)` /
 * `Ver("V >= V13_2", ...)` / `Ver("V >= V13_3", ...)` gate in initdata.py
 * evaluates false). This is a firmware-*version* baseline, not a hardware
 * claim: a given M1/M2 Mac can run any of several firmware versions
 * depending on macOS version, and this seam does not claim to know which one
 * any particular machine is running -- see "VERSION SCOPE" below and
 * ntasi_agx_initdata_ver. The G14X (`Ver("G >= G14X", ...)`) axis IS now
 * modeled, but only for the three struct families that gate on it directly:
 * RegionB, GPUStatsTA, GPUStats3D (the `_g14x`-suffixed structs below) --
 * every OTHER gate in this file, including every `Ver("G >= G14X", ...)`
 * gate inside AGXHWDataA/AGXHWDataB/RegionC, remains unmodeled (see OUT OF
 * SCOPE below and "VERSION SCOPE" further down). In addition, the bottom of
 * this file defines the exact shipping J414s G14X/V13.5 root/runtime builder,
 * current opaque statistics sizes, and T6020 42-bit UAT geometry. That
 * builder consumes m1n1/Asahi-generated HwDataA/HwDataB/Globals blobs rather
 * than pretending their version-fluid internal layouts are stable C structs.
 *
 * WHY A SUBSET, ON PURPOSE (fail-closed, per this seam's charter): initdata
 * is not one struct, it is a *graph* of pointers to separately-allocated
 * blocks (InitData -> RegionA/B/C, RegionB -> hwdata A/B, GPU stats, fault
 * info, buffer-manager control...). Two of those blocks --
 * `InitData_RegionC` (initdata.py:1796-1932) and `AGXHWDataA`/`AGXHWDataB`
 * (initdata.py:361-1013,1053-1425) -- are genuinely too version/chip-fluid
 * to pin honestly in one sitting: RegionC alone has 20+ independent
 * `Ver("V >= V13_0B4"/"V13_2"/"V13_3"/"G14X", ...)` gates threaded through
 * ~0x11d40 (72 KiB) of mostly-undocumented fields, and AGXHWDataB's
 * `io_mappings` array count alone changes at THREE different firmware
 * sub-thresholds (initdata.py:1067-1070) with chip-ID-conditional branches
 * layered on top (initdata.py:288-324). Modeling those honestly would mean
 * either guessing (forbidden) or shipping a combinatorial explosion of
 * barely-tested variants. This seam therefore models the STABLE CORE: the
 * `InitData` root pointer graph, the fully-resolved `InitData_RegionB`
 * pointer table (every `ROPointer` field it contains is a genuine 0-byte,
 * separate-allocation reference -- see "ROPointer" below -- so RegionB
 * itself turns out to be clean and small despite pointing at RegionC/hwdata)
 * IN BOTH of its two `G`-gated forms (non-G14X and G14X), and the small,
 * non-`V`-version-gated structs RegionB points to (GPU stats/global-stats --
 * themselves modeled in both `G`-gated forms too, fault info, channel info,
 * IO mapping, buffer-manager control). RegionA, RegionC, AGXHWDataA and
 * AGXHWDataB are exposed only as
 * opaque `..._SIZE` byte-count constants (themselves sourced from
 * initdata.py comments, NOT independently verified) with NO field layout --
 * see "OUT OF SCOPE" below. This mirrors the project's explicit G17
 * fail-closed policy (drivers/AppleAgxGpu/README.md SS11), applied here
 * to the *firmware-version* and *hwdata* axes as well, not just the G17 axis.
 *
 * G17/T6050: initdata.py's G13/G14-vs-G14X split is the newest generation
 * split this file (as checked out) actually encodes; G17 is not named
 * anywhere in initdata.py. This seam emits ZERO G17-specific constants.
 * drivers/AppleAgxGpu/README.md SS6.1 confirms the T6050 ADT reports
 * distinct `gfx-data-size`/`gfx1-data-size` values implying a *different*
 * initdata graph shape on G17, which is UNKNOWN in detail. Do not use any
 * offset in this file against a T6050/G17 target.
 *
 * ROPointer (why RegionA/B/C's *dereferenced* fields cost 0 bytes): every
 * `"foo_addr" / Int64ul, "foo" / ROPointer(this.foo_addr, FooType)` pair in
 * initdata.py is m1n1's own idiom for "a pointer field, plus a python-side
 * convenience view of what it points to". `ROPointer._build()`
 * (constructutils.py:377-386) is `return obj` -- it does NOT recurse into
 * `FooType`'s subcon, so it writes zero bytes into the parent struct at
 * build time (`Pointer` fields never consume bytes at their own position;
 * `ROPointer` additionally skips the seek/write to the target entirely).
 * Only the explicit `Int64ul` `..._addr` field is real, on-wire, parent-struct
 * bytes; `FooType`'s own layout belongs to *its own* (separately allocated)
 * struct, not to the parent's. This is the load-bearing fact that makes
 * InitData_RegionB tractable: despite *textually* embedding ChannelInfoSet
 * inline and *textually* embedding AGXHWDataA/AGXHWDataB/stats/fault-info via
 * ROPointer, only ChannelInfoSet (embedded directly, no ROPointer) and the
 * explicit `Int64ul` pointer fields contribute bytes to RegionB's own size --
 * which is exactly how the computed total below reproduces initdata.py's own
 * `# allocation size: 0x6bc0` comment (initdata.py:2122) byte-for-byte.
 *
 * FIELD NAMES ARE NOT OFFSET EVIDENCE: initdata.py's `unk_NNNN` naming
 * convention *usually* encodes the field's byte offset (a documentation
 * habit of the m1n1 authors), and where it does, that fact is used below as
 * an independent cross-check on the arithmetic. But it is NOT always
 * reliable -- e.g. initdata.py:1469's `"unk_68"` actually lands at offset
 * 0x64 in this seam's baseline (see ntasi_agx_initdata_gpu_stats_ta), almost
 * certainly because the name predates a later insertion elsewhere in the
 * struct. The authoritative layout used throughout this file is the
 * `construct.Struct`'s FIELD ORDER + PRIMITIVE SIZES (construct.Struct has
 * zero implicit padding -- it is byte-sequential, exactly like a C
 * `__attribute__((packed))` struct with the same field order), never the
 * field names. Every offset below was computed by hand-summing that
 * sequence, cross-checked against `_Static_assert` in the .c/test files.
 *
 * VERSION SCOPE (ntasi_agx_initdata_ver): the shape below is real code, not
 * just a hypothetical -- drivers/AppleAgxGpu/README.md SS6.2 gives the
 * canonical selector shape (`{gen, x, fw_major, fw_minor}`), which this file
 * mirrors as `struct ntasi_agx_initdata_ver`. TWO axes of that selector are
 * exercised by the structs pinned here:
 *   1. `InitData`'s leading `ver_info` field, present iff firmware >=
 *      V13_0B4 (initdata.py:2117, `Ver("V >= V13_0B4", "ver_info" /
 *      Array(4, Int16ul))`) -- modeled as two distinct root struct types,
 *      `ntasi_agx_initdata_root` (absent, baseline) and
 *      `ntasi_agx_initdata_root_verstamped` (present).
 *   2. `x` (G14X), for exactly the three struct families that textually
 *      contain a `Ver("G < G14X" / "G >= G14X", ...)` gate of their own:
 *      RegionB (initdata.py:1648-1651,1689), InitData_GPUStatsTA
 *      (initdata.py:1467-1468,1475) and InitData_GPUStats3D
 *      (initdata.py:1512-1515) -- modeled as `ntasi_agx_initdata_region_b`
 *      vs. `_region_b_g14x`, `..._gpu_stats_ta` vs. `..._gpu_stats_ta_g14x`,
 *      `..._gpu_stats_3d` vs. `..._gpu_stats_3d_g14x` (and their `_global_`
 *      wrappers), with their historical field catalogs anchored at firmware
 *      < V13_0B4. The stable G14X RegionB pointer table is also paired with
 *      the verstamped root by `ntasi_agx_initdata_g14x_v13_5_build()`.
 * Every OTHER `gen`/`x` combination this file does NOT cover still gets
 * UNKNOWN, not a guess: RegionA and RegionC are opaque at every `gen`/`x`
 * (see OUT OF SCOPE below); AGXHWDataA/AGXHWDataB are opaque at every
 * `gen`/`x` and additionally vary with `fw_major`/`fw_minor` in ways this
 * seam does not model (see OUT OF SCOPE below). The V13.5 path therefore
 * treats modern statistics and calibration blocks as sized opaque
 * allocations, while building their stable root/runtime pointers exactly.
 * This is NOT
 * a hypothetical: T6020/T6021/T6022 (M2 Pro/Max/Ultra) ARE G14X,
 * unconditionally, not just "some SKUs" -- Mesa's own
 * `agx_chip_from_params()`
 * (`worktrees/mesa-agx-failclosed-g15-g17/src/asahi/lib/agx_chip.c:16-25`)
 * derives G14G vs G14X from `num_clusters_total > 1`, and m1n1's
 * `kboot_gpu.c` hard-codes `nclusters = 2` for `case T6020:` (`repos/m1n1/
 * src/kboot_gpu.c:283-285`, the GPU-fuse-leakage cluster count, not a
 * bin-dependent ADT read) -- so every M2 Pro (both the 10-core and 12-core
 * CPU bins; the GPU cluster count is a separate axis from the CPU bin) is a
 * multi-cluster, i.e. G14X, part. See `drivers/AppleAic/README.md`
 * SS7 for the full audit that established this, and the `_g14x` structs
 * below (with their own citations) for what is now modeled for it.
 *
 * OUT OF SCOPE (documented, not modeled -- see the `..._SIZE` constants at
 * the bottom of this file for what IS known about them):
 *   - InitData_RegionA: initdata.py:2119 defines it as `HexDump(Bytes(0x4000))`
 *     -- structurally opaque even in the source; only the 0x4000 allocation
 *     size is known.
 *   - InitData_RegionC (initdata.py:1796-1932): too version-fluid (see
 *     above). Only its first field, `ktrace_enable` (Int32ul, initdata.py:1798,
 *     no Ver() gate), would be safe to pin in isolation, and it is not useful
 *     without the surrounding structure, so this seam pins nothing of
 *     RegionC at all.
 *   - AGXHWDataA (initdata.py:361-1013) / AGXHWDataB (initdata.py:1053-1425)
 *     and their sub-structs (AGXHWDataShared1/2/3, AGXHWDataA130Extra,
 *     AGXHWDataT81xx, PowerZone): too version/chip-fluid (see above). Only
 *     reachable from RegionB via opaque `..._addr` pointers, which this seam
 *     does model (as plain `uint64_t`).
 *
 * No MMIO/UEFI/WDK deps; pure struct definitions plus a couple of small pure
 * helper functions (UatLevelInfo's derived `index_mask`; the FAULT_INFO
 * register decode). This seam assumes a little-endian host, matching every
 * real target (the AArch64 GPU host itself, and every dev/CI machine this is
 * built on) -- unlike agx-cmdstream-core's explicit little-endian byte
 * packers, this file relies on native struct layout (`__attribute__((packed))`
 * + `_Static_assert` on every offset) rather than hand-writing bytes, because
 * that is what a real driver does too: it builds these structs in place in
 * UAT-mapped host memory, not by serializing a wire message by hand.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --------------------------------------------------------------------
 * Version selector (drivers/AppleAgxGpu/README.md SS6.2). See "VERSION
 * SCOPE" above for exactly which axis this seam actually varies on.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_ver {
    uint8_t gen;        /* 13 or 14 -- the only generations this seam models */
    bool x;              /* G14X. false selects ntasi_agx_initdata_region_b /
                           * ..._gpu_stats_ta / ..._gpu_stats_3d; true selects
                           * their _g14x-suffixed counterparts. Every OTHER
                           * struct in this file (root, channel info, fw
                           * status, IO mapping, buffer-mgr ctl, fault info) is
                           * unaffected by this field -- initdata.py gates
                           * nothing else in them on G14X. */
    uint16_t fw_major;
    uint16_t fw_minor;   /* informational only; see VERSION SCOPE above */
};

/* Representative instances identifying the two root-struct variants below.
 * fw_major/fw_minor are illustrative (m1n1's own oldest-named threshold is
 * "12.3" for pre-V13_0B4 firmware); the field that actually matters is
 * whether firmware is before or at/after V13_0B4, i.e. which of
 * ntasi_agx_initdata_root / _root_verstamped applies. */
extern const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g13; /* gen=13, pre-V13_0B4 */
extern const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g14; /* gen=14, pre-V13_0B4 */
/* gen=14, x=true, pre-V13_0B4: the ONLY `x==true` instance in this file --
 * initdata.py names no G13X, only G14X (grep for `G[0-9]+X` across the whole
 * file turns up exactly one generation token: "G14X"). Selects the *_g14x
 * struct variants below (ntasi_agx_initdata_region_b_g14x,
 * ntasi_agx_initdata_gpu_stats_ta_g14x, ntasi_agx_initdata_gpu_stats_3d_g14x
 * and their _global_ wrappers). This is the real selector for T6020/T6021/
 * T6022 (M2 Pro/Max/Ultra) -- see the file-header "G14X" note below. */
extern const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g14x;
/* Exact shipping combination for J414s/T6020. Unlike the historical
 * pre-V13_0B4 selector above, this selector is paired with the explicit
 * G14X/V13.5 root/runtime builder declared at the end of this file. */
extern const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g14x_v13_5;

/* --------------------------------------------------------------------
 * PACKING PORTABILITY -- read before moving any struct across this line.
 *
 * Every struct from here down to the matching NTASI_AGX_PACK_POP marker is a
 * firmware-ABI layout and must be byte-exact. GCC/Clang express that with
 * `__attribute__((packed))`; MSVC's cl.exe cannot parse that syntax AT ALL,
 * which matters because `gpu/agxkmd` is a Windows kernel driver built with
 * cl.exe and includes this header. Before this shim existed, that single
 * incompatibility transitively blocked all 14 driver translation units --
 * 1530 error lines from exactly one root cause.
 *
 * So: the attribute becomes NTASI_AGX_PACKED (empty under MSVC), and MSVC
 * instead gets a `#pragma pack(push, 1)` region covering the same structs.
 *
 * WHY A REGION AND NOT THE WHOLE FILE: this header also contains structs that
 * are deliberately NOT packed -- `ntasi_agx_initdata_ver` (above) and
 * `ntasi_agx_fault_info_reg` (below). A file-wide pragma would silently
 * repack those two and change their layout with no diagnostic. Both sit
 * OUTSIDE this region, which is why the region is scoped rather than global.
 * If you add a non-packed struct, put it outside these markers.
 *
 * This is verified, not asserted: every struct in the region carries a
 * `_Static_assert(sizeof(...) == N)`, so if MSVC's packing ever disagreed
 * with the GCC/Clang layout the build would fail rather than emit a driver
 * with silently wrong firmware structs.
 * -------------------------------------------------------------------- */
#if defined(_MSC_VER)
#  define NTASI_AGX_PACKED
#  pragma pack(push, 1)
#else
#  define NTASI_AGX_PACKED __attribute__((packed))
#endif

/* --------------------------------------------------------------------
 * UatLevelInfo (initdata.py:2091-2113) -- describes one level of the UAT
 * page-table geometry to the firmware. No Ver() gate; stable.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_uat_level_info {
    uint8_t unk_3;        /* @0x00; always 8 (initdata.py:2093,2108) */
    uint8_t unk_1;        /* @0x01; always 14, page bits (initdata.py:2094,2106) */
    uint8_t unk_2;        /* @0x02; always 14, page bits (initdata.py:2095,2107) */
    uint8_t index_shift;  /* @0x03 */
    uint16_t num_entries; /* @0x04 */
    uint16_t unk_4;       /* @0x06; always 0x4000, table size (initdata.py:2098,2109) */
    uint64_t unk_8;       /* @0x08; always 1 (initdata.py:2099,2111) */
    uint64_t phys_mask;   /* @0x10 */
    uint64_t index_mask;  /* @0x18; derived, see ntasi_agx_initdata_uat_level_info_make() */
} NTASI_AGX_PACKED;

/* Builds a level-info record exactly as UatLevelInfo.__init__ does
 * (initdata.py:2104-2113): unk_1=unk_2=14, unk_3=8, unk_4=0x4000, unk_8=1,
 * index_mask=(num_entries-1)<<index_shift. The three real (index_shift,
 * num_entries) pairs used for T8103/T8112 (M1/M2) are (36,8), (25,2048),
 * (14,2048), phys_mask=0xffffffc000 (builder.py:635-648). */
void ntasi_agx_initdata_uat_level_info_make(struct ntasi_agx_initdata_uat_level_info *out,
                                             uint8_t index_shift, uint16_t num_entries,
                                             uint64_t phys_mask);

/* --------------------------------------------------------------------
 * ChannelInfo / ChannelInfoSet (channels.py:553-562). No Ver() gate; stable.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_channel_info {
    uint64_t state_addr;      /* @0x00 */
    uint64_t ringbuffer_addr; /* @0x08 */
} NTASI_AGX_PACKED;

/* channels.py:454-467: 17 named channels (TA/3D/CL x4, DevCtrl, Event,
 * FWLog, KTrace, Stats); FWCtl is excluded from CHANNEL_COUNT ("Not really
 * in normal order", channels.py:462-463) and is not part of ChannelInfoSet. */
#define NTASI_AGX_INITDATA_CHAN_TA0 0u
#define NTASI_AGX_INITDATA_CHAN_3D0 1u
#define NTASI_AGX_INITDATA_CHAN_CL0 2u
#define NTASI_AGX_INITDATA_CHAN_TA1 3u
#define NTASI_AGX_INITDATA_CHAN_3D1 4u
#define NTASI_AGX_INITDATA_CHAN_CL1 5u
#define NTASI_AGX_INITDATA_CHAN_TA2 6u
#define NTASI_AGX_INITDATA_CHAN_3D2 7u
#define NTASI_AGX_INITDATA_CHAN_CL2 8u
#define NTASI_AGX_INITDATA_CHAN_TA3 9u
#define NTASI_AGX_INITDATA_CHAN_3D3 10u
#define NTASI_AGX_INITDATA_CHAN_CL3 11u
#define NTASI_AGX_INITDATA_CHAN_DEVCTRL 12u
#define NTASI_AGX_INITDATA_CHAN_EVENT 13u
#define NTASI_AGX_INITDATA_CHAN_FWLOG 14u
#define NTASI_AGX_INITDATA_CHAN_KTRACE 15u
#define NTASI_AGX_INITDATA_CHAN_STATS 16u
#define NTASI_AGX_INITDATA_CHANNEL_COUNT 17u /* channels.py:467 CHANNEL_COUNT */
#define NTASI_AGX_INITDATA_CHAN_FWCTL 17u
#define NTASI_AGX_INITDATA_CHANNEL_TOTAL_COUNT 18u

struct ntasi_agx_initdata_channel_info_set {
    struct ntasi_agx_initdata_channel_info chan[NTASI_AGX_INITDATA_CHANNEL_COUNT];
} NTASI_AGX_PACKED; /* 0x110 bytes */

/* --------------------------------------------------------------------
 * InitData_FWStatus. Current Linux Asahi's FwStatusFlags uses a 64-bit
 * halt_count; the older m1n1 Python description used a 32-bit field plus
 * zero padding at the same offset. The total size and following offsets are
 * identical, while the C type below matches the current live consumer.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_fw_status {
    struct ntasi_agx_initdata_channel_info fwctl_channel; /* @0x00 */
    uint64_t halt_count;                                   /* @0x10 */
    uint8_t pad_18[0x8];                                    /* @0x18 */
    uint32_t halted;                                        /* @0x20 */
    uint8_t pad_24[0xc];                                    /* @0x24 */
    uint32_t resume;                                        /* @0x30 */
    uint8_t pad_34[0xc];                                    /* @0x34 */
    uint32_t unk_40;                                        /* @0x40 */
    uint8_t pad_44[0xc];                                    /* @0x44 */
    uint32_t unk_ctr;                                       /* @0x50 */
    uint8_t pad_54[0xc];                                    /* @0x54 */
    uint32_t unk_60;                                        /* @0x60 */
    uint8_t pad_64[0xc];                                    /* @0x64 */
    uint32_t unk_70;                                        /* @0x70 */
    uint8_t pad_74[0xc];                                    /* @0x74 */
} NTASI_AGX_PACKED; /* 0x80 bytes */

/* --------------------------------------------------------------------
 * IOMapping (initdata.py:1013-1025). No Ver() gate; stable. Reachable only
 * from AGXHWDataB (out of scope), but the record format itself is clean and
 * independently pinnable.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_io_mapping {
    uint64_t phys_addr;   /* @0x00 */
    uint64_t virt_addr;   /* @0x08 */
    uint32_t size;         /* @0x10 */
    uint32_t range_size;   /* @0x14; usually == size, except MCC sub-ranges */
    uint64_t readwrite;    /* @0x18; 0=RO, 1=RW (initdata.py:1014-1017) */
} NTASI_AGX_PACKED; /* 0x20 bytes */

/* --------------------------------------------------------------------
 * BufferMgrCtl / its 127-entry array (initdata.py:1425-1442). No Ver() gate.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_buffer_mgr_ctl {
    uint32_t unk_0, unk_4, unk_8, unk_c;
} NTASI_AGX_PACKED; /* 0x10 bytes */

#define NTASI_AGX_INITDATA_BUFFER_MGR_CTL_COUNT 127u /* initdata.py:1441 */

struct ntasi_agx_initdata_buffer_mgr_ctl_array {
    struct ntasi_agx_initdata_buffer_mgr_ctl ctl[NTASI_AGX_INITDATA_BUFFER_MGR_CTL_COUNT];
} NTASI_AGX_PACKED; /* 0x7f0 bytes */

/* --------------------------------------------------------------------
 * GPU (global) stats -- reachable from RegionB via stats_ta_addr/
 * stats_3d_addr. G13/G14, non-G14X (4 queues), firmware < V13_0B4 (no
 * unk_c0/unk_1c0 padding block). initdata.py:1447-1580.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_gpu_queue_stats_ta {
    uint32_t busy;           /* @0x00 */
    uint32_t unk_4;          /* @0x04 */
    uint64_t cur_cmdqueue;   /* @0x08 */
    uint32_t cur_count;      /* @0x10 */
    uint32_t unk_14;         /* @0x14 */
} NTASI_AGX_PACKED; /* 0x18 bytes, initdata.py:1447-1454 */

#define NTASI_AGX_INITDATA_GPU_QUEUES_TA_COUNT 4u /* G < G14X, initdata.py:1467 */

struct ntasi_agx_initdata_gpu_stats_ta {
    uint32_t unk_4; /* @0x00 */
    struct ntasi_agx_initdata_gpu_queue_stats_ta
        queues[NTASI_AGX_INITDATA_GPU_QUEUES_TA_COUNT]; /* @0x04 */
    /* NOTE: named "unk_68" at initdata.py:1469, but with 4 queues this
     * struct's real cursor is 0x64 here, not 0x68 -- see "FIELD NAMES ARE NOT
     * OFFSET EVIDENCE" above. */
    uint8_t unk_68[0x8];       /* @0x64 */
    uint32_t unk_70;           /* @0x6c */
    uint32_t unk_74;           /* @0x70 */
    /* Ver("V >= V13_0B4", "unk_c0" / Bytes(0x558)) OMITTED: firmware < V13_0B4. */
    uint64_t unk_timestamp[16]; /* @0x74 */
    uint8_t unk_80[0x40];       /* @0xf4 */
    /* Ver("G >= G14X", "unk_684" / Bytes(0x800)) OMITTED: non-G14X. */
} NTASI_AGX_PACKED; /* 0x134 bytes */

struct ntasi_agx_initdata_gpu_global_stats_ta {
    uint32_t total_cmds;                          /* @0x00 */
    struct ntasi_agx_initdata_gpu_stats_ta stats; /* @0x04 */
} NTASI_AGX_PACKED; /* 0x138 bytes, initdata.py:1559-1563 */

/* Ver("V < V13_0B4", ZPadding(4)) is placed at the END for our baseline
 * (initdata.py:1500); Ver("V >= V13_0B4", ZPadding(4)) would place the same 4
 * bytes right after `busy` instead (initdata.py:1495) -- same total size
 * (0x28) either way, but the offsets of cur_cmdqueue/unk_c/unk_10/unk_14
 * differ by 4 bytes between the two branches. This struct is the V < V13_0B4
 * branch. */
struct ntasi_agx_initdata_gpu_queue_stats_3d {
    uint32_t busy;         /* @0x00 */
    uint64_t cur_cmdqueue; /* @0x04 */
    uint32_t unk_c;        /* @0x0c */
    uint32_t unk_10;       /* @0x10 */
    uint8_t unk_14[0x10];  /* @0x14 */
    uint8_t pad_24[4];     /* @0x24; Ver("V < V13_0B4", ZPadding(4)), initdata.py:1500 */
} NTASI_AGX_PACKED; /* 0x28 bytes, initdata.py:1492-1501 */

#define NTASI_AGX_INITDATA_GPU_QUEUES_3D_COUNT 4u /* G < G14X, initdata.py:1513 */

struct ntasi_agx_initdata_gpu_stats_3d {
    uint8_t unk_0[0x18]; /* @0x00 */
    struct ntasi_agx_initdata_gpu_queue_stats_3d
        queues[NTASI_AGX_INITDATA_GPU_QUEUES_3D_COUNT]; /* @0x18 */
    /* named "unk_d0" at initdata.py:1516; real offset 0xb8 for 4 queues. */
    uint8_t unk_d0[0x38];       /* @0xb8 */
    uint32_t tvb_overflows_1;   /* @0xf0 */
    uint32_t tvb_overflows_2;   /* @0xf4 */
    uint32_t unk_f8;            /* @0xf8 */
    uint32_t unk_fc;            /* @0xfc */
    int32_t cur_stamp_id;       /* @0x100 */
    uint8_t unk_104[0x14];      /* @0x104 */
    int32_t unk_118;            /* @0x118 */
    uint32_t unk_11c;           /* @0x11c */
    uint32_t unk_120;           /* @0x120 */
    uint32_t unk_124;           /* @0x124 */
    uint32_t unk_128;           /* @0x128 */
    uint32_t unk_12c;           /* @0x12c */
    uint64_t unk_timestamp;     /* @0x130 */
    uint8_t unk_138[0x1c0 - 0x138]; /* @0x138; reaches 0x1c0, initdata.py:1530 */
    /* Ver("V >= V13_0B4", "unk_1c0" / Bytes(0x580)) OMITTED: firmware < V13_0B4. */
} NTASI_AGX_PACKED; /* 0x1c0 bytes */

struct ntasi_agx_initdata_gpu_global_stats_3d {
    uint32_t total_cmds;                          /* @0x00 */
    uint32_t unk_4;                                /* @0x04 */
    struct ntasi_agx_initdata_gpu_stats_3d stats; /* @0x08 */
} NTASI_AGX_PACKED; /* 0x1c8 bytes, initdata.py:1569-1574 */

/* --------------------------------------------------------------------
 * G14X variants of GPU (global) stats -- G >= G14X, firmware < V13_0B4 (same
 * fw-version baseline as the non-G14X structs above: the `unk_c0`/`unk_1c0`
 * >= V13_0B4 padding blocks are OMITTED here exactly as they are above).
 * Selected by ntasi_agx_initdata_ver.x == true (ntasi_agx_initdata_ver_g14x).
 *
 * The per-queue element types (ntasi_agx_initdata_gpu_queue_stats_ta/_3d,
 * above) are REUSED unchanged: neither InitData_GPUQueueStatsTA
 * (initdata.py:1447-1454) nor InitData_GPUQueueStats3D (initdata.py:1492-
 * 1501) carries a `Ver("G ..." , ...)` gate of its own -- only the
 * surrounding container's queue COUNT (via Ver("G >= G14X", "queues" /
 * Array(8, ...))) and, for the 3D container only, two extra G14X-exclusive
 * padding blocks change. Verified by grepping the whole file for `G14X`;
 * see ntasi_agx_initdata_ver_g14x's comment above for the full match list.
 *
 * IMPORTANT: the delta here is NOT just "queues widen 4 -> 8". Re-reading
 * the full subcon bodies (not just the two array-count lines) turned up
 * G14X-exclusive padding blocks that a "widen 4->8" summary would miss
 * entirely and that are load-bearing for these structs' sizes:
 *   - InitData_GPUStatsTA gains "unk_684" / Bytes(0x800), Ver("G >= G14X",
 *     ...), initdata.py:1475 -- immediately after the existing unk_80 tail.
 *   - InitData_GPUStats3D gains TWO separate "unk_d0_0" blocks (same field
 *     name reused twice in the construct.Struct field list -- legal in
 *     `construct`, and harmless for pure byte-layout purposes since
 *     construct.Struct is purely positional): 0x50 bytes immediately BEFORE
 *     the queues array (initdata.py:1512) and 0x820 bytes immediately AFTER
 *     it (initdata.py:1515).
 * Both were found only by reading initdata.py directly, not by trusting a
 * prose summary of "what changes for G14X" -- see this file's version-scope
 * doc comment at the top for how this was cross-checked.
 * -------------------------------------------------------------------- */

#define NTASI_AGX_INITDATA_GPU_QUEUES_TA_G14X_COUNT 8u /* G >= G14X, initdata.py:1468 */
#define NTASI_AGX_INITDATA_GPU_QUEUES_3D_G14X_COUNT 8u /* G >= G14X, initdata.py:1514 */

struct ntasi_agx_initdata_gpu_stats_ta_g14x {
    uint32_t unk_4; /* @0x000 */
    struct ntasi_agx_initdata_gpu_queue_stats_ta
        queues[NTASI_AGX_INITDATA_GPU_QUEUES_TA_G14X_COUNT]; /* @0x004; initdata.py:1468 */
    uint8_t unk_68[0x8];        /* @0x0c4 */
    uint32_t unk_70;            /* @0x0cc */
    uint32_t unk_74;            /* @0x0d0 */
    /* Ver("V >= V13_0B4", "unk_c0" / Bytes(0x558)) OMITTED: firmware < V13_0B4. */
    uint64_t unk_timestamp[16]; /* @0x0d4 */
    uint8_t unk_80[0x40];       /* @0x154 */
    uint8_t unk_684[0x800];     /* @0x194; G >= G14X only, initdata.py:1475 */
} NTASI_AGX_PACKED; /* 0x994 bytes -- hand-summed (no source comment for this
                             * total; see "IMPORTANT" note above and README.md) */

struct ntasi_agx_initdata_gpu_global_stats_ta_g14x {
    uint32_t total_cmds;                               /* @0x00 */
    struct ntasi_agx_initdata_gpu_stats_ta_g14x stats; /* @0x04 */
} NTASI_AGX_PACKED; /* 0x998 bytes, initdata.py:1559-1563 (G14X stats operand) */

struct ntasi_agx_initdata_gpu_stats_3d_g14x {
    uint8_t unk_0[0x18];         /* @0x000 */
    uint8_t unk_d0_0_pre[0x50];  /* @0x018; G >= G14X only, initdata.py:1512 (first
                                   * "unk_d0_0" occurrence, BEFORE queues) */
    struct ntasi_agx_initdata_gpu_queue_stats_3d
        queues[NTASI_AGX_INITDATA_GPU_QUEUES_3D_G14X_COUNT]; /* @0x068; initdata.py:1514 */
    uint8_t unk_d0_0_post[0x820]; /* @0x1a8; G >= G14X only, initdata.py:1515 (second
                                    * "unk_d0_0" occurrence, AFTER queues -- same field
                                    * name as unk_d0_0_pre in the source, split here into
                                    * two differently-named C fields since C, unlike
                                    * construct.Struct, cannot have two members share a
                                    * name) */
    uint8_t unk_d0[0x38];         /* @0x9c8 */
    uint32_t tvb_overflows_1;     /* @0xa00 */
    uint32_t tvb_overflows_2;     /* @0xa04 */
    uint32_t unk_f8;              /* @0xa08 */
    uint32_t unk_fc;              /* @0xa0c */
    int32_t cur_stamp_id;         /* @0xa10 */
    uint8_t unk_104[0x14];        /* @0xa14 */
    int32_t unk_118;              /* @0xa28 */
    uint32_t unk_11c;             /* @0xa2c */
    uint32_t unk_120;             /* @0xa30 */
    uint32_t unk_124;             /* @0xa34 */
    uint32_t unk_128;             /* @0xa38 */
    uint32_t unk_12c;             /* @0xa3c */
    uint64_t unk_timestamp;       /* @0xa40 */
    uint8_t unk_138[0x1c0 - 0x138]; /* @0xa48; reaches 0xad0, initdata.py:1530 */
    /* Ver("V >= V13_0B4", "unk_1c0" / Bytes(0x580)) OMITTED: firmware < V13_0B4. */
} NTASI_AGX_PACKED; /* 0xad0 bytes -- hand-summed (no source comment for this
                             * total; see "IMPORTANT" note above and README.md) */

struct ntasi_agx_initdata_gpu_global_stats_3d_g14x {
    uint32_t total_cmds;                                /* @0x00 */
    uint32_t unk_4;                                      /* @0x04 */
    struct ntasi_agx_initdata_gpu_stats_3d_g14x stats; /* @0x08 */
} NTASI_AGX_PACKED; /* 0xad8 bytes, initdata.py:1569-1574 (G14X stats operand) */

/* --------------------------------------------------------------------
 * AGXFaultInfo (initdata.py:1581-1615). No Ver() gate. Reachable from
 * RegionB.fault_info_addr; comment there confirms "size: 0x80, empty"
 * (initdata.py:1638), matching the computed size below exactly.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_fault_info {
    uint32_t status;        /* @0x00 */
    uint32_t do_not_halt;    /* @0x04 */
    uint32_t did_not_halt;   /* @0x08 */
    uint32_t unk_c;
    uint32_t unk_10;
    uint32_t unk_14;
    uint32_t total_halts; /* @0x18 */
    uint32_t unk_1c;
    uint32_t unk_20;
    uint32_t unk_24;
    uint32_t unk_28;
    uint32_t unk_2c;
    uint32_t unk_30;
    uint32_t unk_34;
    uint32_t unk_38;
    uint32_t unk_3c;
    uint32_t unk_40;
    uint32_t unk_44;
    uint32_t unk_48;
    uint32_t unk_4c;
    uint32_t unk_50;
    uint32_t unk_54;
    uint32_t unk_58;
    uint32_t unk_5c;
    uint32_t unk_60;
    uint32_t unk_64;
    uint32_t unk_68;
    uint32_t unk_6c;
    uint32_t unk_70;
    uint32_t unk_74;
    uint32_t unk_78;
    uint32_t unk_7c;
} NTASI_AGX_PACKED; /* 0x80 bytes */

/* --------------------------------------------------------------------
 * InitData_RegionB (initdata.py:1624-1704). The pointer table: channel info
 * inline, then every other sub-block by 8-byte pointer (see "ROPointer"
 * above for why the pointed-to structs cost 0 bytes here). This seam models
 * the G < G14X branch (initdata.py:1648-1651 present); firmware < V13_0B4
 * (no other Ver() gate touches RegionB itself). Total size below reproduces
 * initdata.py's own "# allocation size: 0x6bc0" comment (initdata.py:2122)
 * exactly -- a strong independent check on this whole struct.
 *
 * unk_6a9c..unk_6afc (initdata.py:1663-1687) are 25 individually-named but
 * semantically undifferentiated Int32ul fields ("Written to by DC_09",
 * initdata.py:1658) with no offset-bearing names of their own beyond the
 * ones kept below; they are consolidated into unk_counters[25] here, which
 * is byte-IDENTICAL to 25 separate uint32_t fields (construct.Struct has no
 * implicit padding, so N sequential Int32ul == uint32_t[N]).
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_region_b {
    struct ntasi_agx_initdata_channel_info_set channels; /* @0x000 */
    uint8_t pad_110[0x50];                                /* @0x110 */
    uint64_t unk_160;                                     /* @0x160 */
    uint64_t unk_168;                                     /* @0x168 */
    uint64_t stats_ta_addr;      /* @0x170 -> ntasi_agx_initdata_gpu_global_stats_ta */
    uint64_t stats_3d_addr;      /* @0x178 -> ntasi_agx_initdata_gpu_global_stats_3d */
    uint64_t stats_cp_addr;      /* @0x180 -> opaque, 0x180 bytes at this fw (initdata.py:1634-1635,
                                   * builder.py:492-496: grew across firmware revisions) */
    uint64_t hwdata_a_addr;      /* @0x188 -> AGXHWDataA; OUT OF SCOPE, see file header */
    uint64_t fault_info_addr;    /* @0x190 -> ntasi_agx_initdata_fault_info */
    uint64_t unkptr_198;         /* @0x198 -> opaque 0xc0 bytes; "fw writes timestamps into this"
                                   * (initdata.py:1640-1641) */
    uint64_t hwdata_b_addr;      /* @0x1a0 -> AGXHWDataB; OUT OF SCOPE, see file header */
    uint64_t hwdata_b_addr2;     /* @0x1a8; repeat of hwdata_b_addr (initdata.py:1644) */
    uint64_t fwlog_ring2;        /* @0x1b0 */
    uint64_t unkptr_1b8;         /* @0x1b8 -> opaque, unallocated at init, 0x1000 bytes
                                   * (initdata.py:1646-1647) */
    uint64_t unkptr_1c0;         /* @0x1c0 -> opaque, unallocated, 0x300 bytes; G < G14X only
                                   * (initdata.py:1648-1649) */
    uint64_t unkptr_1c8;         /* @0x1c8 -> opaque; G < G14X only. initdata.py's own comment says
                                   * "unknown size" (initdata.py:1650) even though the builder
                                   * allocates 0x1000 (builder.py:585) -- true size UNKNOWN, not
                                   * guessed here. */
    uint32_t unk_1d0;            /* @0x1d0 */
    uint32_t unk_1d4;            /* @0x1d4 */
    uint8_t unk_1d8[0x3c];       /* @0x1d8 */
    uint64_t buffer_mgr_ctl_gpu_addr; /* @0x214; GPU-side VA of the same allocation
                                        * (initdata.py:1655, builder.py:590-593) */
    uint64_t buffer_mgr_ctl_addr;     /* @0x21c -> ntasi_agx_initdata_buffer_mgr_ctl_array */
    uint8_t unk_224[0x685c];     /* @0x224; opaque, "Written to by DC_09" (initdata.py:1658-1659) */
    uint32_t unk_6a80;           /* @0x6a80 */
    uint32_t gpu_idle;           /* @0x6a84 */
    uint8_t unkpad_6a88[0x14];   /* @0x6a88 */
    uint32_t unk_counters[25];   /* @0x6a9c..0x6b00; see block comment above */
    uint8_t pad_6b00[0x38];      /* @0x6b00 */
    uint32_t unk_6b38;           /* @0x6b38 */
    uint8_t pad_6b3c[0x84];      /* @0x6b3c */
} NTASI_AGX_PACKED; /* 0x6bc0 bytes */

/* --------------------------------------------------------------------
 * InitData_RegionB, G14X variant (same source range, initdata.py:1624-1704,
 * G >= G14X branch). Selected by ntasi_agx_initdata_ver.x == true.
 *
 * The delta from the non-G14X struct above is NOT just "drops two pointer
 * fields", though that IS the first part of it:
 *   1. `unkptr_1c0` and `unkptr_1c8` (present @0x1c0/@0x1c8 in the non-G14X
 *      struct) are DROPPED -- Ver("G < G14X", ...) gates on both,
 *      initdata.py:1648-1651. Their `unk_1c0`/`unk_1c8` Lazy(ROPointer(...))
 *      siblings cost 0 bytes either way (see "ROPointer" in the file
 *      header), so the real on-wire delta from this part alone is exactly
 *      -0x10 bytes (two dropped Int64ul fields), shifting every field from
 *      `unk_1d0` onward up by 0x10 relative to the non-G14X struct.
 *   2. `pad_6b00_extra` / Bytes(0x4800), Ver("G >= G14X", ...),
 *      initdata.py:1689 -- an ADDED 0x4800-byte block immediately after
 *      `pad_6b00`, with NO non-G14X counterpart. This was found only by
 *      reading the RegionB subcon body in full (initdata.py:1625-1692)
 *      rather than trusting the "drops two pointer fields" framing that
 *      scoped this task -- that framing describes initdata.py:1648-1651
 *      accurately but does not mention line 1689. Omitting this field would
 *      undercount the G14X struct's total size by 0x4800 bytes and
 *      misplace every field after `pad_6b00`.
 * Net size delta vs. the non-G14X struct: -0x10 + 0x4800 = +0x47f0, i.e.
 * 0x6bc0 + 0x47f0 = 0xb3b0 (checked two ways: by hand-summing this struct's
 * own field list from scratch, and via this delta arithmetic against the
 * already-verified non-G14X total -- see test_agx_initdata.c).
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_region_b_g14x {
    struct ntasi_agx_initdata_channel_info_set channels; /* @0x000 */
    uint8_t pad_110[0x50];                                /* @0x110 */
    uint64_t unk_160;                                     /* @0x160 */
    uint64_t unk_168;                                     /* @0x168 */
    uint64_t stats_ta_addr;      /* @0x170 -> ntasi_agx_initdata_gpu_global_stats_ta_g14x */
    uint64_t stats_3d_addr;      /* @0x178 -> ntasi_agx_initdata_gpu_global_stats_3d_g14x */
    uint64_t stats_cp_addr;      /* @0x180 -> opaque, see NTASI_AGX_INITDATA_STATS_CP_SIZE caveat */
    uint64_t hwdata_a_addr;      /* @0x188 -> AGXHWDataA; OUT OF SCOPE, see file header */
    uint64_t fault_info_addr;    /* @0x190 -> ntasi_agx_initdata_fault_info */
    uint64_t unkptr_198;         /* @0x198 -> opaque 0xc0 bytes */
    uint64_t hwdata_b_addr;      /* @0x1a0 -> AGXHWDataB; OUT OF SCOPE, see file header */
    uint64_t hwdata_b_addr2;     /* @0x1a8; repeat of hwdata_b_addr (initdata.py:1644) */
    uint64_t fwlog_ring2;        /* @0x1b0 */
    uint64_t unkptr_1b8;         /* @0x1b8 -> opaque, unallocated at init, 0x1000 bytes
                                   * (initdata.py:1646-1647) */
    /* unkptr_1c0 / unkptr_1c8 (present in the non-G14X struct at this
     * position, @0x1c0/@0x1c8) are ABSENT here -- Ver("G < G14X", ...),
     * initdata.py:1648-1651. See block comment above. */
    uint32_t unk_1d0;            /* @0x1c0 (0x10 earlier than the non-G14X struct's 0x1d0) */
    uint32_t unk_1d4;            /* @0x1c4 */
    uint8_t unk_1d8[0x3c];       /* @0x1c8 */
    uint64_t buffer_mgr_ctl_gpu_addr; /* @0x204; GPU-side VA of the same allocation
                                        * (initdata.py:1655, builder.py:590-593) */
    uint64_t buffer_mgr_ctl_addr;     /* @0x20c -> ntasi_agx_initdata_buffer_mgr_ctl_array */
    uint8_t unk_224[0x685c];     /* @0x214; opaque, "Written to by DC_09" (initdata.py:1658-1659) */
    uint32_t unk_6a80;           /* @0x6a70 */
    uint32_t gpu_idle;           /* @0x6a74 */
    uint8_t unkpad_6a88[0x14];   /* @0x6a78 */
    uint32_t unk_counters[25];   /* @0x6a8c..0x6af0; see the non-G14X struct's block
                                   * comment for why 25 Int32ul == uint32_t[25] here too */
    uint8_t pad_6b00[0x38];      /* @0x6af0 */
    /* pad_6b00_extra: ADDED for G14X, no non-G14X counterpart -- see block
     * comment above (initdata.py:1689). */
    uint8_t pad_6b00_extra[0x4800]; /* @0x6b28 */
    uint32_t unk_6b38;           /* @0xb328 */
    uint8_t pad_6b3c[0x84];      /* @0xb32c */
} NTASI_AGX_PACKED; /* 0xb3b0 bytes -- hand-summed; initdata.py has no
                             * "allocation size" comment conditioned on G14X (the one
                             * comment that exists, initdata.py:2122, is a single fixed
                             * "0x6bc0" value from one specific non-G14X machine's
                             * runtime dump, not a per-generation constant) */

/* --------------------------------------------------------------------
 * InitData root (initdata.py:2115-2145). Two variants selected by firmware
 * version (see VERSION SCOPE above): `ver_info` is present iff firmware >=
 * V13_0B4 (initdata.py:2117). regionA/B/C and fw_status are ROPointer
 * fields (0 bytes; see "ROPointer" above) -- only their `..._addr` Int64ul
 * siblings are real, on-wire bytes.
 * -------------------------------------------------------------------- */

struct ntasi_agx_initdata_root {
    uint64_t regionA_addr;   /* @0x00 -> opaque 0x4000 bytes, OUT OF SCOPE */
    uint32_t unk_8;           /* @0x08 */
    uint32_t unk_c;           /* @0x0c */
    uint64_t regionB_addr;    /* @0x10 -> ntasi_agx_initdata_region_b */
    uint64_t regionC_addr;    /* @0x18 -> OUT OF SCOPE, see file header */
    uint64_t fw_status_addr;  /* @0x20 -> ntasi_agx_initdata_fw_status */
    uint16_t uat_page_size;   /* @0x28; 0x4000 (builder.py:637) */
    uint8_t uat_page_bits;    /* @0x2a; 14 (builder.py:636) */
    uint8_t uat_num_levels;   /* @0x2b; 3 (builder.py:635) */
    struct ntasi_agx_initdata_uat_level_info uat_level_info[3]; /* @0x2c */
    uint8_t pad_8c[0x14];             /* @0x8c */
    uint32_t host_mapped_fw_allocations; /* @0xa0; must be 1 (initdata.py:2133) */
    uint32_t unk_ac;                     /* @0xa4 (name says 0xac; real offset 0xa4) */
    uint32_t unk_b0;                     /* @0xa8 */
    uint32_t unk_b4;                     /* @0xac */
    uint32_t unk_b8;                     /* @0xb0 */
} NTASI_AGX_PACKED; /* 0xb4 bytes; firmware < V13_0B4 */

struct ntasi_agx_initdata_root_verstamped {
    uint16_t ver_info[4]; /* @0x00; firmware >= V13_0B4. E.g. {0x6ba0,0x1f28,0x601,0xb0} for
                            * V13.5 G13/G14 non-G14X, {0xb390,0x70f8,0x601,0xb0} for G14X
                            * (builder.py:478-481, drivers/AppleAgxGpu/README.md SS6.1). This
                            * seam does not decode ver_info's meaning, only its presence/size. */
    uint64_t regionA_addr;   /* @0x08 */
    uint32_t unk_8;           /* @0x10 */
    uint32_t unk_c;           /* @0x14 */
    uint64_t regionB_addr;    /* @0x18 */
    uint64_t regionC_addr;    /* @0x20 */
    uint64_t fw_status_addr;  /* @0x28 */
    uint16_t uat_page_size;   /* @0x30 */
    uint8_t uat_page_bits;    /* @0x32 */
    uint8_t uat_num_levels;   /* @0x33 */
    struct ntasi_agx_initdata_uat_level_info uat_level_info[3]; /* @0x34 */
    uint8_t pad_8c[0x14];             /* @0x94 */
    uint32_t host_mapped_fw_allocations; /* @0xa8 */
    uint32_t unk_ac;                     /* @0xac */
    uint32_t unk_b0;                     /* @0xb0 */
    uint32_t unk_b4;                     /* @0xb4 */
    uint32_t unk_b8;                     /* @0xb8 */
} NTASI_AGX_PACKED; /* 0xbc bytes; firmware >= V13_0B4 */

/* NTASI_AGX_PACK_POP -- end of the byte-exact firmware-ABI region opened by
 * the PACKING PORTABILITY block above. Structs below here are NOT packed and
 * must stay outside the pragma region. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* --------------------------------------------------------------------
 * Opaque out-of-scope blocks: sizes only (sourced from initdata.py comments,
 * not independently verified -- see file header "OUT OF SCOPE"), NO layout.
 * -------------------------------------------------------------------- */

#define NTASI_AGX_INITDATA_REGIONA_SIZE 0x4000u  /* initdata.py:2118 comment */
/* RegionC has no single quoted allocation size in initdata.py; builder.py:627
 * shows a commented-out `0x88000` guess that m1n1's own authors did not
 * enable -- deliberately not repeated here as a size constant. */
#define NTASI_AGX_INITDATA_HWDATA_B_SIZE 0xb80u  /* initdata.py:1642 comment */
#define NTASI_AGX_INITDATA_STATS_CP_SIZE 0x180u  /* current-firmware size per initdata.py:1634-1635;
                                                    * builder.py:492-496 notes it grew across 13.0 and
                                                    * 13.3 -- treat as this seam's baseline only */
#define NTASI_AGX_INITDATA_UNKPTR_198_SIZE 0xc0u   /* initdata.py:1640 */
#define NTASI_AGX_INITDATA_UNKPTR_1B8_SIZE 0x1000u /* initdata.py:1646 */
#define NTASI_AGX_INITDATA_UNKPTR_1C0_SIZE 0x300u  /* initdata.py:1648 */
/* unkptr_1c8: initdata.py itself says "unknown size" (initdata.py:1650) --
 * deliberately no size constant emitted. */

/* --------------------------------------------------------------------
 * Exact G14X + firmware 13.5 root/runtime construction.
 *
 * Current Linux Asahi deliberately treats the three statistics allocations
 * as opaque buffers. Their exact G14X sizes and the two required -1 fields
 * are nevertheless part of the live ABI. The power/calibration blocks
 * (HwDataA, HwDataB, Globals) remain opaque here and must be supplied as the
 * exact m1n1/Asahi-generated 13.5 blobs; this builder only connects them to
 * the stable pointer graph.
 * -------------------------------------------------------------------- */

#define NTASI_AGX_INITDATA_G14X_V13_5_UAT_OAS 42u
#define NTASI_AGX_INITDATA_G14X_V13_5_UAT_PHYS_MASK UINT64_C(0x3ffffffc000)
#define NTASI_AGX_INITDATA_G14X_V13_5_STATS_VTX_SIZE 0x3004u
#define NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE 0x1a34u
#define NTASI_AGX_INITDATA_G14X_V13_5_STATS_COMP_SIZE 0x3000u
#define NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE 0x6c34u
#define NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE 0x1884u
#define NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE 0x1715cu
#define NTASI_AGX_INITDATA_G14X_V13_5_PENDING_SUBMISSIONS_OFFSET 0xd1c0u
#define NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE 0x8000u
#define NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE 0x4000u
#define NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE 0x18000u
#define NTASI_AGX_INITDATA_G14X_V13_5_FRAG_CUR_STAMP_OFFSET 0x0a18u
#define NTASI_AGX_INITDATA_G14X_V13_5_FRAG_UNK_ID_OFFSET 0x0a30u
/* RuntimePointers owns the outer global-stat objects.  Work microsequences
 * instead point at their embedded per-pipe statistics payloads: Asahi uses
 * inner_weak_ptr!(stats.vtx, stats) and inner_weak_ptr!(stats.frag, stats).
 * Compute has no outer wrapper. */
#define NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_VTX_OFFSET 0x04u
#define NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_FRAG_OFFSET 0x08u
#define NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_COMP_OFFSET 0x00u

enum ntasi_agx_initdata_g14x_v13_5_result {
    NTASI_AGX_INITDATA_G14X_V13_5_OK = 0,
    NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT = -1,
    NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS = -2,
    NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE = -3,
};

/* Resolve the one mutable host/firmware Globals field used by the submission
 * operation lifetime. The offset is compile-time asserted against m1n1's
 * generated GlobalsG14XV13_5 type; keeping pointer construction here avoids
 * duplicating an unchecked firmware-ABI offset in the Windows adapter. */
int ntasi_agx_initdata_g14x_v13_5_pending_submissions(
    void *globals, size_t globals_size, uint32_t **pending_submissions);

struct ntasi_agx_initdata_g14x_v13_5_addresses {
    uint64_t region_a;
    uint64_t runtime_pointers;
    uint64_t globals;
    uint64_t fw_status;
    uint64_t stats_vtx;
    uint64_t stats_frag;
    uint64_t stats_comp;
    uint64_t hwdata_a;
    uint64_t unkptr_190;
    uint64_t unkptr_198;
    uint64_t hwdata_b;
    uint64_t fwlog_buf; /* Optional; zero matches current Linux Asahi boot. */
    uint64_t unkptr_1b8;
    uint64_t buffer_mgr_ctl_gpu;
    uint64_t buffer_mgr_ctl_fw;
};

/* Zero and populate the exact V13.5 G14X root and RuntimePointers records.
 * All required GPU addresses must be nonzero and 8-byte aligned. */
int ntasi_agx_initdata_g14x_v13_5_build(
    struct ntasi_agx_initdata_root_verstamped *root,
    struct ntasi_agx_initdata_region_b_g14x *runtime_pointers,
    const struct ntasi_agx_initdata_g14x_v13_5_addresses *addresses);

/* Initialize current Asahi's opaque G14X fragment-statistics allocation.
 * The allocation is otherwise zero, with cur_stamp_id and unk_id set to -1. */
int ntasi_agx_initdata_g14x_v13_5_stats_frag_init(void *buffer,
                                                   size_t buffer_size);

/* Derive the three Start/Finalize work pointers without changing the outer
 * addresses published through RuntimePointers.  `work_stats` is unchanged on
 * failure. */
int ntasi_agx_initdata_g14x_v13_5_work_stats_addresses(
    const struct ntasi_agx_initdata_g14x_v13_5_addresses *addresses,
    uint64_t work_stats[3]);

/* Validate the three opaque calibration payload lengths before any copy or
 * UAT mapping. Larger or smaller blobs indicate a version/generation
 * mismatch and are rejected rather than truncated or zero-extended. */
int ntasi_agx_initdata_g14x_v13_5_calibration_sizes_validate(
    size_t hwdata_a_size, size_t hwdata_b_size, size_t globals_size);

/* Also reject null and all-zero payloads. The bootloader DT reserves zero
 * placeholders before m1n1 fills them, so size validation alone cannot prove
 * that calibration generation actually ran.
 *
 * THIS IS NOT SUFFICIENT ON ITS OWN, AND MUST NOT BE USED AS THE GATE.
 * "Not all zero" distinguishes "firmware placeholder" from "something". It
 * does not distinguish the G14X/13.5 initdata this driver was built for from
 * the G13/12.3, G14G/12.4, G13/13.5 or G14G/13.5 graphs the same generator
 * emits on other inputs -- all of which are also not all zero, all of which
 * have different internal layouts, and any of which crashes AGX firmware
 * unrecoverably. Use ntasi_agx_initdata_g14x_v13_5_handoff_validate(). */
int ntasi_agx_initdata_g14x_v13_5_calibration_blobs_validate(
    const void *hwdata_a, size_t hwdata_a_size,
    const void *hwdata_b, size_t hwdata_b_size,
    const void *globals, size_t globals_size);

/* --------------------------------------------------------------------
 * The preboot handoff stamp: what makes the calibration gate IDENTIFY the
 * blobs instead of merely correlating with their presence.
 *
 * m1n1 writes one of these at the end of each published aperture, at
 * `aperture_base + map_size - NTASI_AGX_HANDOFF_STAMP_SIZE`:
 *
 *   aperture      map size   payload    stamp offset
 *   hw_data_a     0x08000    0x06c34    0x07f60
 *   hw_data_b     0x04000    0x01884    0x03f60
 *   globals       0x18000    0x1715c    0x17f60
 *
 * The stamp sits strictly beyond the payload, so it can never be what makes
 * an otherwise-empty aperture look populated. The three stamps are identical
 * apart from `role` and `stamp_crc32`, which is what proves the three
 * apertures are ONE generation run rather than a mixture.
 *
 * Mirrors, field for field, `struct gpu_handoff_stamp_v1` in m1n1's
 * src/gpu_handoff_abi.h and the STAMP_FORMAT in
 * m1n1/proxyclient/m1n1/gpu_handoff.py. All three change together, and
 * NTASI_AGX_HANDOFF_GENERATOR_ABI is bumped when they do -- an exact-match
 * requirement on both sides turns a stale m1n1 paired with a new driver (or
 * the reverse) into a loud refusal rather than a mismatched graph.
 * -------------------------------------------------------------------- */

#define NTASI_AGX_HANDOFF_SIGNATURE 0x31474741u /* "AGG1" */
#define NTASI_AGX_HANDOFF_VERSION 1u
#define NTASI_AGX_HANDOFF_STAMP_SIZE 160u
#define NTASI_AGX_HANDOFF_GENERATOR_ABI 1u

#define NTASI_AGX_HANDOFF_ROLE_HWDATA_A 0u
#define NTASI_AGX_HANDOFF_ROLE_HWDATA_B 1u
#define NTASI_AGX_HANDOFF_ROLE_GLOBALS 2u
#define NTASI_AGX_HANDOFF_ROLE_COUNT 3u

/* Which arm of m1n1's rust_fill_gpu_initdata() match produced the bytes.
 * This driver accepts exactly one of them. */
#define NTASI_AGX_HANDOFF_BUILDER_NONE 0u
#define NTASI_AGX_HANDOFF_BUILDER_G13_V12_3 1u
#define NTASI_AGX_HANDOFF_BUILDER_G14_V12_4 2u
#define NTASI_AGX_HANDOFF_BUILDER_G13_V13_5 3u
#define NTASI_AGX_HANDOFF_BUILDER_G14_V13_5 4u
#define NTASI_AGX_HANDOFF_BUILDER_G14X_V13_5 5u

/* The exact silicon and firmware ABI this driver's initdata graph describes.
 * gpu_variant is the ASCII code point m1n1's GpuVariant enum uses; gpu_core is
 * GpuCore::G14S. */
#define NTASI_AGX_HANDOFF_EXPECT_CHIP_ID 0x6020u
#define NTASI_AGX_HANDOFF_EXPECT_GPU_GEN 14u
#define NTASI_AGX_HANDOFF_EXPECT_GPU_VARIANT 0x53u /* 'S' */
#define NTASI_AGX_HANDOFF_EXPECT_GPU_CORE 16u      /* G14S */
#define NTASI_AGX_HANDOFF_EXPECT_FW_MAJ 13u
#define NTASI_AGX_HANDOFF_EXPECT_FW_MIN 5u

#if defined(_MSC_VER)
#  pragma pack(push, 1)
#endif
struct ntasi_agx_handoff_stamp_v1 {
    uint32_t signature;
    uint16_t version;
    uint16_t structure_size;
    uint32_t generator_abi;
    uint32_t role;

    uint32_t chip_id;
    uint32_t gpu_gen;
    uint32_t gpu_variant;
    uint32_t gpu_core;
    uint32_t gpu_rev_id;
    uint32_t num_cores;

    uint32_t firmware_compat_maj;
    uint32_t firmware_compat_min;

    uint32_t builder_arm;

    uint32_t os_firmware_0;
    uint32_t os_firmware_1;
    uint32_t os_firmware_2;

    uint32_t hwdata_a_size;
    uint32_t hwdata_b_size;
    uint32_t globals_size;

    uint32_t hwdata_a_map_size;
    uint32_t hwdata_b_map_size;
    uint32_t globals_map_size;

    uint32_t reserved0;
    uint32_t reserved1;

    uint64_t reservation_base;
    uint64_t reservation_size;
    uint64_t hwdata_a_base;
    uint64_t hwdata_b_base;
    uint64_t globals_base;

    uint32_t hwdata_a_crc32;
    uint32_t hwdata_b_crc32;
    uint32_t globals_crc32;

    uint32_t reserved2;
    uint32_t reserved3;

    uint32_t stamp_crc32;
}
#if !defined(_MSC_VER)
__attribute__((packed))
#endif
;
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* Distinct results, because "placeholder" and "wrong firmware" need different
 * responses from a human even though both must stop the boot. */
enum ntasi_agx_initdata_handoff_result {
    NTASI_AGX_INITDATA_HANDOFF_OK = 0,
    /* Arguments, or an aperture length that is not the published one. */
    NTASI_AGX_INITDATA_HANDOFF_ERR_ARGUMENT = -1,
    /* All-zero payload: Mu's placeholder, exactly as _DSD advertises. */
    NTASI_AGX_INITDATA_HANDOFF_ERR_PLACEHOLDER = -2,
    /* No stamp, wrong signature/version, or a corrupt stamp. */
    NTASI_AGX_INITDATA_HANDOFF_ERR_STAMP = -3,
    /* A valid stamp describing initdata this driver was NOT built for. */
    NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT = -4,
    /* The three apertures are not one generation run. */
    NTASI_AGX_INITDATA_HANDOFF_ERR_INCOHERENT = -5,
    /* Payload bytes do not match the CRC32 the stamp claims for them. */
    NTASI_AGX_INITDATA_HANDOFF_ERR_CONTENT = -6,
};

/* zlib/PNG CRC-32 (reflected, poly 0xedb88320). Same function m1n1 stamps
 * with, so a mismatch means the bytes changed, not that the two disagree
 * about arithmetic. */
uint32_t ntasi_agx_initdata_handoff_crc32(const void *data, size_t length);

/* Offset of the stamp inside an aperture, or 0 if the payload would reach it
 * (which the caller must treat as fatal, never as "no stamp"). */
size_t ntasi_agx_initdata_handoff_stamp_offset(size_t map_size,
                                                size_t payload_size);

/*
 * THE GATE. Judges the three PUBLISHED APERTURES (map lengths 0x8000 / 0x4000
 * / 0x18000, i.e. _CRS resources 5/6/7 exactly as mapped), not the payload
 * lengths, because the stamp lives past the payload.
 *
 * In order: aperture geometry, payload non-zero (so a placeholder still
 * reports ERR_PLACEHOLDER and not a confusing stamp error), stamp
 * self-consistency, stamp identity against this driver's compiled-in
 * expectations, cross-aperture coherence, and finally payload CRC32.
 *
 * `stamp_out` is optional and receives the hw_data_a stamp on success.
 */
int ntasi_agx_initdata_g14x_v13_5_handoff_validate(
    const void *hwdata_a, size_t hwdata_a_map_size,
    const void *hwdata_b, size_t hwdata_b_map_size,
    const void *globals, size_t globals_map_size,
    struct ntasi_agx_handoff_stamp_v1 *stamp_out);

/* Current Linux Asahi kernel allocation ranges. Initdata objects are placed
 * in the same visibility classes even though Windows supplies their backing
 * with MDLs instead of GEM objects. */
#define NTASI_AGX_INITDATA_IOVA_PRIVATE_START UINT64_C(0xffffffa000000000)
#define NTASI_AGX_INITDATA_IOVA_PRIVATE_END UINT64_C(0xffffffa600000000)
#define NTASI_AGX_INITDATA_IOVA_SHARED_START UINT64_C(0xffffffa800000000)
#define NTASI_AGX_INITDATA_IOVA_SHARED_END UINT64_C(0xffffffaa00000000)
#define NTASI_AGX_INITDATA_IOVA_SHARED_RO_START UINT64_C(0xffffffaa00000000)
#define NTASI_AGX_INITDATA_IOVA_SHARED_RO_END UINT64_C(0xffffffac00000000)
#define NTASI_AGX_INITDATA_BUFFER_MGR_LOW UINT64_C(0x0000002000000000)
#define NTASI_AGX_INITDATA_BUFFER_MGR_HIGH UINT64_C(0xffffffaeffff0000)

enum ntasi_agx_initdata_allocation_role {
    NTASI_AGX_INITDATA_ALLOC_ROOT = 0,
    NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS,
    NTASI_AGX_INITDATA_ALLOC_GLOBALS,
    NTASI_AGX_INITDATA_ALLOC_HWDATA_A,
    NTASI_AGX_INITDATA_ALLOC_HWDATA_B,
    NTASI_AGX_INITDATA_ALLOC_STATS_VTX,
    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG,
    NTASI_AGX_INITDATA_ALLOC_STATS_COMP,
    NTASI_AGX_INITDATA_ALLOC_UNKPTR_190,
    NTASI_AGX_INITDATA_ALLOC_UNKPTR_198,
    NTASI_AGX_INITDATA_ALLOC_UNKPTR_1B8,
    NTASI_AGX_INITDATA_ALLOC_FW_STATUS,
    NTASI_AGX_INITDATA_ALLOC_REGION_A,
    NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR,
    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE,
    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED,
    NTASI_AGX_INITDATA_ALLOC_COUNT,
};

enum ntasi_agx_initdata_allocation_access {
    NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW = 0,
    NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW,
    NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO,
    NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL,
};

struct ntasi_agx_initdata_allocation {
    enum ntasi_agx_initdata_allocation_role role;
    enum ntasi_agx_initdata_allocation_access access;
    uint64_t dva;
    uint64_t secondary_dva; /* Only BUFFER_MGR_DUAL has a second mapping. */
    size_t data_size;
    size_t map_size;
};

struct ntasi_agx_initdata_g14x_v13_5_plan {
    struct ntasi_agx_initdata_allocation
        allocations[NTASI_AGX_INITDATA_ALLOC_COUNT];
};

/* Exact compact channel backing for J414s G14X/firmware 13.5. Current
 * Linux Asahi allocates each channel object from a 0x80-minimum-alignment
 * heap. Windows packs the same objects into two owned mappings while
 * retaining the same visibility/cache policy: pipe and DeviceControl TX
 * rings are private/cached; all states, RX rings, FWCtl, and FWLog payloads
 * are shared/uncached. Offsets are relative to the corresponding mapping. */
#define NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_ALIGN 0x80u
#define NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE 0x27000u
#define NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_MAP_SIZE 0x28000u
#define NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE 0x76600u
#define NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_MAP_SIZE 0x78000u
#define NTASI_AGX_INITDATA_G14X_V13_5_FWLOG_PAYLOAD_SIZE 0x51000u

enum ntasi_agx_initdata_channel_ring_access {
    NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE = 0,
    NTASI_AGX_INITDATA_CHANNEL_RING_SHARED,
};

struct ntasi_agx_initdata_channel_layout_entry {
    size_t state_offset; /* Always within the shared mapping. */
    size_t ring_offset;
    size_t state_size;
    size_t ring_size;
    uint32_t message_size;
    uint32_t message_count;
    uint32_t subchannels;
    enum ntasi_agx_initdata_channel_ring_access ring_access;
};

struct ntasi_agx_initdata_g14x_v13_5_channel_layout {
    struct ntasi_agx_initdata_channel_layout_entry
        channels[NTASI_AGX_INITDATA_CHANNEL_TOTAL_COUNT];
    size_t fwlog_payload_offset;
    size_t fwlog_payload_size;
    size_t private_data_size;
    size_t private_map_size;
    size_t shared_data_size;
    size_t shared_map_size;
};

/* Calculate and validate every state/ring/payload offset. This is a pure
 * helper; the fixed expected extents above make geometry drift fail closed. */
int ntasi_agx_initdata_g14x_v13_5_channel_layout_make(
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout *layout);

/* Publish a calculated channel graph into the already-built RuntimePointers
 * and FWStatus structures. Backing is owned and zeroed by the caller. */
int ntasi_agx_initdata_g14x_v13_5_channels_publish(
    struct ntasi_agx_initdata_region_b_g14x *runtime_pointers,
    struct ntasi_agx_initdata_fw_status *fw_status,
    uint64_t private_dva, size_t private_size,
    uint64_t shared_dva, size_t shared_size);

/* Produce a deterministic, collision-free 16-KiB allocation plan in the
 * exact Asahi visibility ranges. No memory is allocated by this pure helper. */
int ntasi_agx_initdata_g14x_v13_5_plan_make(
    struct ntasi_agx_initdata_g14x_v13_5_plan *plan);

/* Convert a validated plan into the pointer input for the root builder. */
int ntasi_agx_initdata_g14x_v13_5_plan_addresses(
    const struct ntasi_agx_initdata_g14x_v13_5_plan *plan,
    struct ntasi_agx_initdata_g14x_v13_5_addresses *addresses);

/* --------------------------------------------------------------------
 * Exact G13 (T6000, M1 Pro/Max) + firmware 13.5 root/runtime construction.
 *
 * G13 shares the UAT PTE format and the channel tables with G14/G14X
 * (ntasi_agx_uat_params_g13g14), but its initdata graph is the non-G14X
 * shape: 39-bit VA with the same 36/8, 25/2048, 14/2048 level table,
 * InitData_RegionB (0x6bc0, not 0xb3b0), four per-pipe statistics queues,
 * and the G13 power/calibration payload sizes. Every value below is taken
 * from the m1n1 builder in aura/proxyclient/aura/agx/initdata.py and the
 * G13-selected construct sizes of aura/proxyclient/aura/fw/agx/initdata.py,
 * cross-checked against drivers/gpu/drm/asahi/fw/initdata.rs:
 *
 *   HwDataA           0x421c   (G13 HwDataA::ver, V13_5)
 *   HwDataB           0x1884
 *   Globals           0x12394  (InitData_RegionC, G < G14X)
 *   pending_submissions 0x8974 (Globals::pending_submissions, G < G14X)
 *   stats_vtx         0x3004   (GpuGlobalStatsVtx)
 *   stats_frag        0x1124   (GpuGlobalStatsFrag without the 0x910 G14X
 *                               prefix; cur_stamp_id @0x108, unk_id @0x120)
 *   stats_comp        0x3000   (GpuStatsComp)
 *
 * The G14X builder and every G14X constant above stay untouched.
 * -------------------------------------------------------------------- */

#define NTASI_AGX_INITDATA_G13_V13_5_UAT_OAS 42u
#define NTASI_AGX_INITDATA_G13_V13_5_UAT_PHYS_MASK UINT64_C(0x3ffffffc000)
#define NTASI_AGX_INITDATA_G13_V13_5_STATS_VTX_SIZE 0x3004u
#define NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE 0x1124u
#define NTASI_AGX_INITDATA_G13_V13_5_STATS_COMP_SIZE 0x3000u
#define NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE 0x421cu
#define NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE 0x1884u
#define NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE 0x12394u
#define NTASI_AGX_INITDATA_G13_V13_5_PENDING_SUBMISSIONS_OFFSET 0x8974u
#define NTASI_AGX_INITDATA_G13_V13_5_PENDING_STAMPS_OFFSET 0x111a8u
#define NTASI_AGX_INITDATA_G14X_V13_5_PENDING_STAMPS_OFFSET 0x159f0u
#define NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES 0x800u
_Static_assert(NTASI_AGX_INITDATA_G13_V13_5_PENDING_STAMPS_OFFSET +
                       NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES <=
                   NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE,
               "G13 pending_stamps must fit in Globals");
_Static_assert(NTASI_AGX_INITDATA_G14X_V13_5_PENDING_STAMPS_OFFSET +
                       NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES <=
                   NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
               "G14X pending_stamps must fit in Globals");
#define NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_MAP_SIZE 0x8000u
#define NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_MAP_SIZE 0x4000u
#define NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_MAP_SIZE 0x14000u
#define NTASI_AGX_INITDATA_G13_V13_5_FRAG_CUR_STAMP_OFFSET 0x108u
#define NTASI_AGX_INITDATA_G13_V13_5_FRAG_UNK_ID_OFFSET 0x120u
/* G13's RuntimePointers carries two extra opaque blocks that G14X dropped:
 * unkptr_1c0 (0x300 bytes) and unkptr_1c8 (0x1000 bytes), both allocated by
 * m1n1 (aura/proxyclient/aura/agx/initdata.py:582,585) and present in
 * drm/asahi's non-G14X RuntimePointers. They are carved from the HwDataA
 * aperture's post-payload slack (map 0x8000, payload 0x421c, stamp at
 * 0x7f60) so the fixed 17-allocation plan shared with G14X does not grow.
 * Callers must zero the whole HwDataA mapping before copying the payload. */
#define NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C0_OFFSET 0x5000u
#define NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C0_SIZE 0x300u
#define NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C8_OFFSET 0x6000u
#define NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C8_SIZE 0x1000u
_Static_assert(NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C0_OFFSET +
                       NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C0_SIZE <=
                   NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_MAP_SIZE,
               "G13 unkptr_1c0 must fit in the HwDataA mapping");
_Static_assert(NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C8_OFFSET +
                       NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C8_SIZE <=
                   NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_MAP_SIZE,
               "G13 unkptr_1c8 must fit in the HwDataA mapping");
#define NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_VTX_OFFSET 0x04u
#define NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_FRAG_OFFSET 0x08u
#define NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_COMP_OFFSET 0x00u

enum ntasi_agx_initdata_g13_v13_5_result {
    NTASI_AGX_INITDATA_G13_V13_5_OK = 0,
    NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT = -1,
    NTASI_AGX_INITDATA_G13_V13_5_ERR_ADDRESS = -2,
    NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE = -3,
};

struct ntasi_agx_initdata_g13_v13_5_addresses {
    uint64_t region_a;
    uint64_t runtime_pointers;
    uint64_t globals;
    uint64_t fw_status;
    uint64_t stats_vtx;
    uint64_t stats_frag;
    uint64_t stats_comp;
    uint64_t hwdata_a;
    uint64_t unkptr_190;
    uint64_t unkptr_198;
    uint64_t hwdata_b;
    uint64_t fwlog_buf;
    uint64_t unkptr_1b8;
    uint64_t buffer_mgr_ctl_gpu;
    uint64_t buffer_mgr_ctl_fw;
};

/* Zero and populate the G13 V13.5 root and non-G14X RuntimePointers.
 * ver_info is the G != G14X tuple (0x6ba0,0x1f28,0x601,0xb0). All required
 * GPU addresses must be nonzero and 8-byte aligned. */
int ntasi_agx_initdata_g13_v13_5_build(
    struct ntasi_agx_initdata_root_verstamped *root,
    struct ntasi_agx_initdata_region_b *runtime_pointers,
    const struct ntasi_agx_initdata_g13_v13_5_addresses *addresses);

int ntasi_agx_initdata_g13_v13_5_pending_submissions(
    void *globals, size_t globals_size, uint32_t **pending_submissions);

int ntasi_agx_initdata_g13_v13_5_stats_frag_init(void *buffer,
                                                 size_t buffer_size);

int ntasi_agx_initdata_g13_v13_5_work_stats_addresses(
    const struct ntasi_agx_initdata_g13_v13_5_addresses *addresses,
    uint64_t work_stats[3]);

int ntasi_agx_initdata_g13_v13_5_calibration_sizes_validate(
    size_t hwdata_a_size, size_t hwdata_b_size, size_t globals_size);

int ntasi_agx_initdata_g13_v13_5_calibration_blobs_validate(
    const void *hwdata_a, size_t hwdata_a_size,
    const void *hwdata_b, size_t hwdata_b_size,
    const void *globals, size_t globals_size);

int ntasi_agx_initdata_g13_v13_5_handoff_validate(
    const void *hwdata_a, size_t hwdata_a_map_size,
    const void *hwdata_b, size_t hwdata_b_map_size,
    const void *globals, size_t globals_map_size,
    struct ntasi_agx_handoff_stamp_v1 *stamp_out);

/* The channel layout is generation-independent within V13.5 (RunCmdQueue
 * and DeviceControl 0x30-byte messages, Event/FWLog/KTrace 0x38, Stats
 * 0x40, FWCtl 0x14), so the G13 publisher uses the same calculated layout
 * as G14X but writes the non-G14X RuntimePointers object. */
int ntasi_agx_initdata_g13_v13_5_channel_layout_make(
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout *layout);

int ntasi_agx_initdata_g13_v13_5_channels_publish(
    struct ntasi_agx_initdata_region_b *runtime_pointers,
    struct ntasi_agx_initdata_fw_status *fw_status,
    uint64_t private_dva, size_t private_size,
    uint64_t shared_dva, size_t shared_size);

/* Same 16-KiB allocation-plan shape as G14X, with the G13 payload sizes.
 * The plan type is shared because its only contents are role/access/DVA/
 * size tuples; ntasi_agx_initdata_g13_v13_5_plan_addresses() validates every
 * tuple against the G13 plan before producing pointers. */
int ntasi_agx_initdata_g13_v13_5_plan_make(
    struct ntasi_agx_initdata_g14x_v13_5_plan *plan);

int ntasi_agx_initdata_g13_v13_5_plan_addresses(
    const struct ntasi_agx_initdata_g14x_v13_5_plan *plan,
    struct ntasi_agx_initdata_g13_v13_5_addresses *addresses);

/* --------------------------------------------------------------------
 * R_FAULT_INFO -- the SGX MMIO fault register (hw/agx.py:7-24), decoded
 * alongside AGXFaultInfo/InitData_FaultInfo since both describe the same GPU
 * fault event (AGXFaultInfo is what the firmware reports back into initdata;
 * R_FAULT_INFO is what the driver reads directly off the SGX MMIO register
 * when handling a synchronous fault interrupt).
 * -------------------------------------------------------------------- */

/* hw/agx.py:7-13 FAULT_REASON. Values 6/7 (the field is 3 bits wide, bits
 * 3:1) are not named by hw/agx.py; ntasi_agx_fault_info_decode() reports
 * those as reason==NTASI_AGX_FAULT_REASON_UNK with reason_raw holding the
 * true 0..7 value, rather than guessing a name. */
enum ntasi_agx_fault_reason {
    NTASI_AGX_FAULT_REASON_INVALID = 0,
    NTASI_AGX_FAULT_REASON_AF_FAULT = 1,
    NTASI_AGX_FAULT_REASON_WRITE_ONLY = 2,
    NTASI_AGX_FAULT_REASON_READ_ONLY = 3,
    NTASI_AGX_FAULT_REASON_NO_ACCESS = 4,
    NTASI_AGX_FAULT_REASON_UNK = 5,
};

struct ntasi_agx_fault_info_reg {
    uint64_t addr;              /* bits 63:30 (hw/agx.py:16) */
    uint8_t sideband;            /* bits 29:23 (hw/agx.py:17) */
    uint8_t context;             /* bits 22:17 (hw/agx.py:18) */
    uint8_t unit;                /* bits 16:9 (hw/agx.py:19); decode with agx_decode_unit() semantics
                                   * (hw/agx.py:129-139) -- not reproduced here, MMIO-side concern */
    uint8_t level;                /* bits 8:7 (hw/agx.py:20) */
    uint8_t unk_5;                /* bits 6:5 (hw/agx.py:21) */
    bool read;                    /* bit 4 (hw/agx.py:22) */
    enum ntasi_agx_fault_reason reason; /* bits 3:1 (hw/agx.py:23), see enum comment for 6/7 */
    uint8_t reason_raw;           /* the raw 0..7 field value, always set */
    bool faulted;                 /* bit 0 (hw/agx.py:24) */
};

void ntasi_agx_fault_info_decode(uint64_t reg, struct ntasi_agx_fault_info_reg *out);

/* Zero InitData Globals.pending_stamps[0..255] while firmware is halted
 * (matching Linux Asahi GpuManager::mark_pending_events before recover). */
int ntasi_agx_initdata_clear_pending_stamps(
    bool g13, void *globals, size_t globals_size);

#endif
