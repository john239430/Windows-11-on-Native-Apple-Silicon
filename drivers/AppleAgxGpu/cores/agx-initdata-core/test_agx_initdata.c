/* SPDX-License-Identifier: MIT */
#include "agx_initdata.h"
#include "../agx-cmdstream-core/agx_cmdstream.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("agx-initdata: FAIL: %s\n", what);
        failures++;
    }
}

#define CHECK_OFF(type, field, expect)                                                          \
    check(offsetof(type, field) == (expect), #type "." #field " offset")

/* --------------------------------------------------------------------
 * Compile-time layout pins. These are the authoritative claims of this
 * seam: every offset here was hand-derived from initdata.py's field
 * order + primitive sizes (construct.Struct has zero implicit padding),
 * as documented in agx_initdata.h. The runtime section below re-checks
 * the identical set of facts via offsetof()/sizeof() so a layout
 * regression fails loudly at both compile time and test time.
 * -------------------------------------------------------------------- */

/* UatLevelInfo, initdata.py:2091-2102. */
_Static_assert(sizeof(struct ntasi_agx_initdata_uat_level_info) == 0x20, "uat_level_info size");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, unk_3) == 0x00, "unk_3");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, unk_1) == 0x01, "unk_1");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, unk_2) == 0x02, "unk_2");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, index_shift) == 0x03, "index_shift");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, num_entries) == 0x04, "num_entries");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, unk_4) == 0x06, "unk_4");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, unk_8) == 0x08, "unk_8");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, phys_mask) == 0x10, "phys_mask");
_Static_assert(offsetof(struct ntasi_agx_initdata_uat_level_info, index_mask) == 0x18, "index_mask");

/* ChannelInfo / ChannelInfoSet, channels.py:553-562. */
_Static_assert(sizeof(struct ntasi_agx_initdata_channel_info) == 0x10, "channel_info size");
_Static_assert(offsetof(struct ntasi_agx_initdata_channel_info, ringbuffer_addr) == 0x08,
               "channel_info.ringbuffer_addr");
_Static_assert(sizeof(struct ntasi_agx_initdata_channel_info_set) == 0x110, "channel_info_set size");

/* InitData_FWStatus, initdata.py:10-27. */
_Static_assert(sizeof(struct ntasi_agx_initdata_fw_status) == 0x80, "fw_status size");
_Static_assert(offsetof(struct ntasi_agx_initdata_fw_status, halt_count) == 0x10, "halt_count");
_Static_assert(sizeof(((struct ntasi_agx_initdata_fw_status *)0)->halt_count) == 8,
               "current Asahi halt_count width");
_Static_assert(offsetof(struct ntasi_agx_initdata_fw_status, halted) == 0x20, "halted");
_Static_assert(offsetof(struct ntasi_agx_initdata_fw_status, resume) == 0x30, "resume");
_Static_assert(offsetof(struct ntasi_agx_initdata_fw_status, unk_40) == 0x40, "unk_40");
_Static_assert(offsetof(struct ntasi_agx_initdata_fw_status, unk_ctr) == 0x50, "unk_ctr");
_Static_assert(offsetof(struct ntasi_agx_initdata_fw_status, unk_60) == 0x60, "unk_60");
_Static_assert(offsetof(struct ntasi_agx_initdata_fw_status, unk_70) == 0x70, "unk_70");

/* IOMapping, initdata.py:1013-1025. */
_Static_assert(sizeof(struct ntasi_agx_initdata_io_mapping) == 0x20, "io_mapping size");
_Static_assert(offsetof(struct ntasi_agx_initdata_io_mapping, virt_addr) == 0x08, "virt_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_io_mapping, size) == 0x10, "size");
_Static_assert(offsetof(struct ntasi_agx_initdata_io_mapping, range_size) == 0x14, "range_size");
_Static_assert(offsetof(struct ntasi_agx_initdata_io_mapping, readwrite) == 0x18, "readwrite");

/* BufferMgrCtl, initdata.py:1425-1442. */
_Static_assert(sizeof(struct ntasi_agx_initdata_buffer_mgr_ctl) == 0x10, "buffer_mgr_ctl size");
_Static_assert(sizeof(struct ntasi_agx_initdata_buffer_mgr_ctl_array) == 0x7f0,
               "buffer_mgr_ctl_array size");

/* GPU (global) stats TA/3D, initdata.py:1447-1580. */
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_queue_stats_ta) == 0x18, "queue_stats_ta size");
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_stats_ta) == 0x134, "gpu_stats_ta size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta, queues) == 0x04, "stats_ta.queues");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta, unk_68) == 0x64, "stats_ta.unk_68");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta, unk_70) == 0x6c, "stats_ta.unk_70");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta, unk_74) == 0x70, "stats_ta.unk_74");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta, unk_timestamp) == 0x74,
               "stats_ta.unk_timestamp");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta, unk_80) == 0xf4, "stats_ta.unk_80");
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_global_stats_ta) == 0x138, "global_stats_ta size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_global_stats_ta, stats) == 0x04,
               "global_stats_ta.stats");

_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_queue_stats_3d) == 0x28, "queue_stats_3d size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_queue_stats_3d, cur_cmdqueue) == 0x04,
               "queue_stats_3d.cur_cmdqueue");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_queue_stats_3d, unk_c) == 0x0c,
               "queue_stats_3d.unk_c");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_queue_stats_3d, unk_14) == 0x14,
               "queue_stats_3d.unk_14");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_queue_stats_3d, pad_24) == 0x24,
               "queue_stats_3d.pad_24");

_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_stats_3d) == 0x1c0, "gpu_stats_3d size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d, queues) == 0x18, "stats_3d.queues");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d, unk_d0) == 0xb8, "stats_3d.unk_d0");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d, tvb_overflows_1) == 0xf0,
               "stats_3d.tvb_overflows_1");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d, cur_stamp_id) == 0x100,
               "stats_3d.cur_stamp_id");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d, unk_timestamp) == 0x130,
               "stats_3d.unk_timestamp");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d, unk_138) == 0x138,
               "stats_3d.unk_138");
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_global_stats_3d) == 0x1c8, "global_stats_3d size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_global_stats_3d, stats) == 0x08,
               "global_stats_3d.stats");

/* G14X variants of GPU (global) stats, initdata.py:1464-1580's G >= G14X
 * branches. Selected by ntasi_agx_initdata_ver.x == true. See the block
 * comment in agx_initdata.h for why this is NOT just "queues widen 4 -> 8"
 * (unk_684 / unk_d0_0_pre / unk_d0_0_post are additional G14X-exclusive
 * padding blocks, not captured by that summary alone). */
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_stats_ta_g14x) == 0x994,
               "gpu_stats_ta_g14x size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta_g14x, queues) == 0x04,
               "stats_ta_g14x.queues");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta_g14x, unk_68) == 0xc4,
               "stats_ta_g14x.unk_68");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta_g14x, unk_70) == 0xcc,
               "stats_ta_g14x.unk_70");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta_g14x, unk_74) == 0xd0,
               "stats_ta_g14x.unk_74");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta_g14x, unk_timestamp) == 0xd4,
               "stats_ta_g14x.unk_timestamp");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta_g14x, unk_80) == 0x154,
               "stats_ta_g14x.unk_80");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_ta_g14x, unk_684) == 0x194,
               "stats_ta_g14x.unk_684");
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_global_stats_ta_g14x) == 0x998,
               "global_stats_ta_g14x size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_global_stats_ta_g14x, stats) == 0x04,
               "global_stats_ta_g14x.stats");
/* Cross-check: G14X == non-G14X + 4 extra queues (4*0x18) + unk_684 (0x800). */
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_stats_ta_g14x) ==
                   sizeof(struct ntasi_agx_initdata_gpu_stats_ta) +
                       4 * sizeof(struct ntasi_agx_initdata_gpu_queue_stats_ta) + 0x800,
               "gpu_stats_ta_g14x == gpu_stats_ta + 4 queues + unk_684");

_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_stats_3d_g14x) == 0xad0,
               "gpu_stats_3d_g14x size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, unk_d0_0_pre) == 0x18,
               "stats_3d_g14x.unk_d0_0_pre");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, queues) == 0x68,
               "stats_3d_g14x.queues");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, unk_d0_0_post) == 0x1a8,
               "stats_3d_g14x.unk_d0_0_post");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, unk_d0) == 0x9c8,
               "stats_3d_g14x.unk_d0");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, tvb_overflows_1) == 0xa00,
               "stats_3d_g14x.tvb_overflows_1");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, cur_stamp_id) == 0xa10,
               "stats_3d_g14x.cur_stamp_id");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, unk_timestamp) == 0xa40,
               "stats_3d_g14x.unk_timestamp");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_stats_3d_g14x, unk_138) == 0xa48,
               "stats_3d_g14x.unk_138");
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_global_stats_3d_g14x) == 0xad8,
               "global_stats_3d_g14x size");
_Static_assert(offsetof(struct ntasi_agx_initdata_gpu_global_stats_3d_g14x, stats) == 0x08,
               "global_stats_3d_g14x.stats");
/* Cross-check: G14X == non-G14X + 4 extra queues (4*0x28) + unk_d0_0_pre(0x50)
 * + unk_d0_0_post(0x820). */
_Static_assert(sizeof(struct ntasi_agx_initdata_gpu_stats_3d_g14x) ==
                   sizeof(struct ntasi_agx_initdata_gpu_stats_3d) +
                       4 * sizeof(struct ntasi_agx_initdata_gpu_queue_stats_3d) + 0x50 + 0x820,
               "gpu_stats_3d_g14x == gpu_stats_3d + 4 queues + unk_d0_0_pre + unk_d0_0_post");

/* AGXFaultInfo, initdata.py:1581-1615. */
_Static_assert(sizeof(struct ntasi_agx_initdata_fault_info) == 0x80, "fault_info size");
_Static_assert(offsetof(struct ntasi_agx_initdata_fault_info, total_halts) == 0x18,
               "fault_info.total_halts");
_Static_assert(offsetof(struct ntasi_agx_initdata_fault_info, unk_7c) == 0x7c, "fault_info.unk_7c");

/* InitData_RegionB, initdata.py:1624-1704. Total size must equal the
 * source's own "# allocation size: 0x6bc0" comment (initdata.py:2122). */
_Static_assert(sizeof(struct ntasi_agx_initdata_region_b) == 0x6bc0, "region_b size");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, pad_110) == 0x110, "region_b.pad_110");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_160) == 0x160, "region_b.unk_160");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_168) == 0x168, "region_b.unk_168");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, stats_ta_addr) == 0x170,
               "region_b.stats_ta_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, stats_3d_addr) == 0x178,
               "region_b.stats_3d_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, stats_cp_addr) == 0x180,
               "region_b.stats_cp_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, hwdata_a_addr) == 0x188,
               "region_b.hwdata_a_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, fault_info_addr) == 0x190,
               "region_b.fault_info_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unkptr_198) == 0x198,
               "region_b.unkptr_198");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, hwdata_b_addr) == 0x1a0,
               "region_b.hwdata_b_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, hwdata_b_addr2) == 0x1a8,
               "region_b.hwdata_b_addr2");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, fwlog_ring2) == 0x1b0,
               "region_b.fwlog_ring2");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unkptr_1b8) == 0x1b8,
               "region_b.unkptr_1b8");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unkptr_1c0) == 0x1c0,
               "region_b.unkptr_1c0");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unkptr_1c8) == 0x1c8,
               "region_b.unkptr_1c8");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_1d0) == 0x1d0, "region_b.unk_1d0");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_1d8) == 0x1d8, "region_b.unk_1d8");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, buffer_mgr_ctl_gpu_addr) == 0x214,
               "region_b.buffer_mgr_ctl_gpu_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, buffer_mgr_ctl_addr) == 0x21c,
               "region_b.buffer_mgr_ctl_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_224) == 0x224, "region_b.unk_224");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_6a80) == 0x6a80,
               "region_b.unk_6a80");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, gpu_idle) == 0x6a84,
               "region_b.gpu_idle");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_counters) == 0x6a9c,
               "region_b.unk_counters");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, pad_6b00) == 0x6b00,
               "region_b.pad_6b00");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, unk_6b38) == 0x6b38,
               "region_b.unk_6b38");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b, pad_6b3c) == 0x6b3c,
               "region_b.pad_6b3c");

/* InitData_RegionB, G14X variant. Total size is HAND-SUMMED, not sourced
 * from an initdata.py comment -- initdata.py's only "allocation size"
 * comment for RegionB (initdata.py:2122, "0x6bc0") is a single fixed value
 * from one specific non-G14X machine's runtime dump, not conditioned on G.
 * See agx_initdata.h's block comment on ntasi_agx_initdata_region_b_g14x for
 * the full derivation (drops unkptr_1c0/unkptr_1c8, gains pad_6b00_extra). */
_Static_assert(sizeof(struct ntasi_agx_initdata_region_b_g14x) == 0xb3b0, "region_b_g14x size");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_160) == 0x160,
               "region_b_g14x.unk_160");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, stats_ta_addr) == 0x170,
               "region_b_g14x.stats_ta_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, stats_3d_addr) == 0x178,
               "region_b_g14x.stats_3d_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, hwdata_a_addr) == 0x188,
               "region_b_g14x.hwdata_a_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, fault_info_addr) == 0x190,
               "region_b_g14x.fault_info_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, hwdata_b_addr) == 0x1a0,
               "region_b_g14x.hwdata_b_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, hwdata_b_addr2) == 0x1a8,
               "region_b_g14x.hwdata_b_addr2");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, fwlog_ring2) == 0x1b0,
               "region_b_g14x.fwlog_ring2");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unkptr_1b8) == 0x1b8,
               "region_b_g14x.unkptr_1b8");
/* unkptr_1c0/unkptr_1c8 are ABSENT here -- unk_1d0 lands 0x10 earlier than in
 * the non-G14X struct (0x1c0, not 0x1d0). This is the crux of the "drops two
 * pointer fields" delta the task named; pin it explicitly. */
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_1d0) == 0x1c0,
               "region_b_g14x.unk_1d0 (0x10 earlier than non-G14X's 0x1d0)");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_1d4) == 0x1c4,
               "region_b_g14x.unk_1d4");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_1d8) == 0x1c8,
               "region_b_g14x.unk_1d8");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, buffer_mgr_ctl_gpu_addr) == 0x204,
               "region_b_g14x.buffer_mgr_ctl_gpu_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, buffer_mgr_ctl_addr) == 0x20c,
               "region_b_g14x.buffer_mgr_ctl_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_224) == 0x214,
               "region_b_g14x.unk_224");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_6a80) == 0x6a70,
               "region_b_g14x.unk_6a80");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, gpu_idle) == 0x6a74,
               "region_b_g14x.gpu_idle");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_counters) == 0x6a8c,
               "region_b_g14x.unk_counters");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, pad_6b00) == 0x6af0,
               "region_b_g14x.pad_6b00");
/* pad_6b00_extra: ADDED for G14X, initdata.py:1689 -- the delta this task's
 * framing ("drops two pointer fields") did NOT mention. Pin it explicitly so
 * a future edit cannot silently drop it again. */
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, pad_6b00_extra) == 0x6b28,
               "region_b_g14x.pad_6b00_extra");
_Static_assert(sizeof(((struct ntasi_agx_initdata_region_b_g14x *)0)->pad_6b00_extra) == 0x4800,
               "region_b_g14x.pad_6b00_extra size");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, unk_6b38) == 0xb328,
               "region_b_g14x.unk_6b38");
_Static_assert(offsetof(struct ntasi_agx_initdata_region_b_g14x, pad_6b3c) == 0xb32c,
               "region_b_g14x.pad_6b3c");

/* Independent cross-check via delta arithmetic against the already-verified
 * non-G14X total: -0x10 (two dropped Int64ul pointers) + 0x4800
 * (pad_6b00_extra) net == +0x47f0, so region_b_g14x must be exactly
 * 0x47f0 bytes larger than region_b. This is a genuinely independent check
 * from the hand-summed 0xb3b0 literal above -- it is derived from the delta
 * description in the block comment, not from re-adding the same field list. */
_Static_assert(sizeof(struct ntasi_agx_initdata_region_b_g14x) ==
                   sizeof(struct ntasi_agx_initdata_region_b) - 2 * sizeof(uint64_t) + 0x4800,
               "region_b_g14x == region_b - 2 pointers + pad_6b00_extra (delta cross-check)");

/* Regression guard: G14X and non-G14X RegionB must NEVER be the same size --
 * if they ever compare equal, either the G14X delta collapsed to nothing (a
 * modeling bug) or the two structs were accidentally aliased. */
_Static_assert(sizeof(struct ntasi_agx_initdata_region_b_g14x) !=
                   sizeof(struct ntasi_agx_initdata_region_b),
               "region_b_g14x must differ in size from region_b");

/* InitData root, initdata.py:2115-2145; two variants (see agx_initdata.h). */
_Static_assert(sizeof(struct ntasi_agx_initdata_root) == 0xb4, "root size");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, unk_8) == 0x08, "root.unk_8");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, unk_c) == 0x0c, "root.unk_c");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, regionB_addr) == 0x10, "root.regionB_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, regionC_addr) == 0x18, "root.regionC_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, fw_status_addr) == 0x20,
               "root.fw_status_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, uat_page_size) == 0x28,
               "root.uat_page_size");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, uat_page_bits) == 0x2a,
               "root.uat_page_bits");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, uat_num_levels) == 0x2b,
               "root.uat_num_levels");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, uat_level_info) == 0x2c,
               "root.uat_level_info");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, pad_8c) == 0x8c, "root.pad_8c");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, host_mapped_fw_allocations) == 0xa0,
               "root.host_mapped_fw_allocations");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, unk_ac) == 0xa4, "root.unk_ac");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, unk_b0) == 0xa8, "root.unk_b0");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, unk_b4) == 0xac, "root.unk_b4");
_Static_assert(offsetof(struct ntasi_agx_initdata_root, unk_b8) == 0xb0, "root.unk_b8");

_Static_assert(sizeof(struct ntasi_agx_initdata_root_verstamped) == 0xbc, "root_verstamped size");
_Static_assert(offsetof(struct ntasi_agx_initdata_root_verstamped, regionA_addr) == 0x08,
               "root_verstamped.regionA_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_root_verstamped, regionB_addr) == 0x18,
               "root_verstamped.regionB_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_root_verstamped, regionC_addr) == 0x20,
               "root_verstamped.regionC_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_root_verstamped, fw_status_addr) == 0x28,
               "root_verstamped.fw_status_addr");
_Static_assert(offsetof(struct ntasi_agx_initdata_root_verstamped, uat_level_info) == 0x34,
               "root_verstamped.uat_level_info");
_Static_assert(offsetof(struct ntasi_agx_initdata_root_verstamped, host_mapped_fw_allocations) ==
                   0xa8,
               "root_verstamped.host_mapped_fw_allocations");
/* The verstamped root is exactly 8 bytes (one Array(4,Int16ul)) larger than
 * the baseline root, and every field after ver_info is shifted by exactly
 * that much -- the two variants are not independent claims, they're the same
 * arithmetic with one prefix inserted. */
_Static_assert(sizeof(struct ntasi_agx_initdata_root_verstamped) ==
                   sizeof(struct ntasi_agx_initdata_root) + sizeof(uint16_t) * 4,
               "root_verstamped == root + ver_info");

/* --------------------------------------------------------------------
 * Runtime re-checks of the same facts (offsetof/sizeof), per the task's
 * explicit ask for both compile-time and runtime coverage.
 * -------------------------------------------------------------------- */

static void test_runtime_offsets(void)
{
    CHECK_OFF(struct ntasi_agx_initdata_uat_level_info, index_mask, 0x18);
    check(sizeof(struct ntasi_agx_initdata_uat_level_info) == 0x20, "uat_level_info runtime size");

    CHECK_OFF(struct ntasi_agx_initdata_channel_info_set, chan, 0x00);
    check(sizeof(struct ntasi_agx_initdata_channel_info_set) ==
              NTASI_AGX_INITDATA_CHANNEL_COUNT * sizeof(struct ntasi_agx_initdata_channel_info),
          "channel_info_set == 17 * channel_info");

    CHECK_OFF(struct ntasi_agx_initdata_fw_status, fwctl_channel, 0x00);
    check(sizeof(struct ntasi_agx_initdata_fw_status) == 0x80, "fw_status runtime size");

    check(sizeof(struct ntasi_agx_initdata_gpu_global_stats_ta) ==
              sizeof(uint32_t) + sizeof(struct ntasi_agx_initdata_gpu_stats_ta),
          "global_stats_ta == total_cmds + stats");
    check(sizeof(struct ntasi_agx_initdata_gpu_global_stats_3d) ==
              2 * sizeof(uint32_t) + sizeof(struct ntasi_agx_initdata_gpu_stats_3d),
          "global_stats_3d == total_cmds+unk_4 + stats");

    check(sizeof(struct ntasi_agx_initdata_region_b) == 0x6bc0, "region_b runtime size");
    check(sizeof(struct ntasi_agx_initdata_region_b) ==
              sizeof(struct ntasi_agx_initdata_channel_info_set) + 0x50 /* pad_110 */
                  + 2 * sizeof(uint64_t)                                /* unk_160,unk_168 */
                  + 12 * sizeof(uint64_t) /* the 12 Int64ul pointer/scalar fields through
                                            * fwlog_ring2..unkptr_1c8 */
                  + 2 * sizeof(uint32_t) + 0x3c                         /* unk_1d0,unk_1d4,unk_1d8 */
                  + 2 * sizeof(uint64_t)                                /* buffer_mgr_ctl_* */
                  + 0x685c                                              /* unk_224 */
                  + 2 * sizeof(uint32_t) + 0x14                         /* unk_6a80,gpu_idle,unkpad */
                  + 25 * sizeof(uint32_t)                                /* unk_counters */
                  + 0x38 + sizeof(uint32_t) + 0x84,                     /* pad_6b00,unk_6b38,pad_6b3c */
          "region_b size == hand-summed field list (independent of offsetof)");

    /* G14X GPU stats: independent hand-sums (do not just re-derive the
     * _Static_assert delta-against-non-G14X checks -- add every field from
     * scratch here, exactly like the non-G14X hand-sums above). */
    check(sizeof(struct ntasi_agx_initdata_gpu_stats_ta_g14x) ==
              sizeof(uint32_t)                                                     /* unk_4 */
                  + NTASI_AGX_INITDATA_GPU_QUEUES_TA_G14X_COUNT *
                        sizeof(struct ntasi_agx_initdata_gpu_queue_stats_ta) /* queues[8] */
                  + 0x8 + sizeof(uint32_t) + sizeof(uint32_t)         /* unk_68,unk_70,unk_74 */
                  + 16 * sizeof(uint64_t)                              /* unk_timestamp */
                  + 0x40                                               /* unk_80 */
                  + 0x800,                                             /* unk_684 */
          "gpu_stats_ta_g14x size == hand-summed field list");

    check(sizeof(struct ntasi_agx_initdata_gpu_stats_3d_g14x) ==
              0x18                                                                 /* unk_0 */
                  + 0x50                                                           /* unk_d0_0_pre */
                  + NTASI_AGX_INITDATA_GPU_QUEUES_3D_G14X_COUNT *
                        sizeof(struct ntasi_agx_initdata_gpu_queue_stats_3d) /* queues[8] */
                  + 0x820                                                          /* unk_d0_0_post */
                  + 0x38                                                           /* unk_d0 */
                  + 4 * sizeof(uint32_t) /* tvb_overflows_1,tvb_overflows_2,unk_f8,unk_fc */
                  + sizeof(int32_t)                                          /* cur_stamp_id */
                  + 0x14                                                     /* unk_104 */
                  + sizeof(int32_t) + 5 * sizeof(uint32_t) /* unk_118..unk_12c */
                  + sizeof(uint64_t)                                        /* unk_timestamp */
                  + (0x1c0 - 0x138),                                        /* unk_138 */
          "gpu_stats_3d_g14x size == hand-summed field list");

    /* RegionB G14X: independent hand-sum from scratch (not the delta form
     * pinned at compile time above), mirroring the non-G14X hand-sum. */
    check(sizeof(struct ntasi_agx_initdata_region_b_g14x) == 0xb3b0, "region_b_g14x runtime size");
    check(sizeof(struct ntasi_agx_initdata_region_b_g14x) ==
              sizeof(struct ntasi_agx_initdata_channel_info_set) + 0x50 /* pad_110 */
                  + 2 * sizeof(uint64_t)                                /* unk_160,unk_168 */
                  + 10 * sizeof(uint64_t) /* the 10 Int64ul pointer/scalar fields through
                                            * stats_ta_addr..unkptr_1b8 (unkptr_1c0/1c8 ABSENT) */
                  + 2 * sizeof(uint32_t) + 0x3c                         /* unk_1d0,unk_1d4,unk_1d8 */
                  + 2 * sizeof(uint64_t)                                /* buffer_mgr_ctl_* */
                  + 0x685c                                              /* unk_224 */
                  + 2 * sizeof(uint32_t) + 0x14                         /* unk_6a80,gpu_idle,unkpad */
                  + 25 * sizeof(uint32_t)                                /* unk_counters */
                  + 0x38                                                 /* pad_6b00 */
                  + 0x4800                                               /* pad_6b00_extra (ADDED) */
                  + sizeof(uint32_t) + 0x84,                            /* unk_6b38,pad_6b3c */
          "region_b_g14x size == hand-summed field list (independent of offsetof, "
          "independent of the delta cross-check above)");
}

/* --------------------------------------------------------------------
 * Regression guard: the non-G14X structs must be BYTE-IDENTICAL to what
 * they were before the G14X variants were added. Selecting the wrong ver.x
 * must be impossible to do by accident -- these checks fail loudly if a
 * future edit ever collapses or aliases the two families.
 * -------------------------------------------------------------------- */

static void test_non_g14x_unchanged(void)
{
    check(sizeof(struct ntasi_agx_initdata_gpu_queue_stats_ta) == 0x18,
          "gpu_queue_stats_ta size unchanged");
    check(sizeof(struct ntasi_agx_initdata_gpu_stats_ta) == 0x134, "gpu_stats_ta size unchanged");
    check(sizeof(struct ntasi_agx_initdata_gpu_global_stats_ta) == 0x138,
          "gpu_global_stats_ta size unchanged");
    check(sizeof(struct ntasi_agx_initdata_gpu_queue_stats_3d) == 0x28,
          "gpu_queue_stats_3d size unchanged");
    check(sizeof(struct ntasi_agx_initdata_gpu_stats_3d) == 0x1c0, "gpu_stats_3d size unchanged");
    check(sizeof(struct ntasi_agx_initdata_gpu_global_stats_3d) == 0x1c8,
          "gpu_global_stats_3d size unchanged");
    check(sizeof(struct ntasi_agx_initdata_region_b) == 0x6bc0, "region_b size unchanged");
    check(NTASI_AGX_INITDATA_GPU_QUEUES_TA_COUNT == 4, "TA queue count unchanged (non-G14X)");
    check(NTASI_AGX_INITDATA_GPU_QUEUES_3D_COUNT == 4, "3D queue count unchanged (non-G14X)");

    /* Every non-G14X / G14X pair must differ in size -- an accidental alias
     * (e.g. a typo'd typedef, or a future refactor that merges the two
     * variants) would make ver.x silently unobservable. */
    check(sizeof(struct ntasi_agx_initdata_gpu_stats_ta) !=
              sizeof(struct ntasi_agx_initdata_gpu_stats_ta_g14x),
          "gpu_stats_ta must differ from gpu_stats_ta_g14x");
    check(sizeof(struct ntasi_agx_initdata_gpu_stats_3d) !=
              sizeof(struct ntasi_agx_initdata_gpu_stats_3d_g14x),
          "gpu_stats_3d must differ from gpu_stats_3d_g14x");
    check(sizeof(struct ntasi_agx_initdata_region_b) !=
              sizeof(struct ntasi_agx_initdata_region_b_g14x),
          "region_b must differ from region_b_g14x");
    check(NTASI_AGX_INITDATA_GPU_QUEUES_TA_COUNT != NTASI_AGX_INITDATA_GPU_QUEUES_TA_G14X_COUNT,
          "TA queue count must differ between non-G14X and G14X");
    check(NTASI_AGX_INITDATA_GPU_QUEUES_3D_COUNT != NTASI_AGX_INITDATA_GPU_QUEUES_3D_G14X_COUNT,
          "3D queue count must differ between non-G14X and G14X");

    /* The per-queue element TYPES are shared (unchanged) between non-G14X
     * and G14X -- only the container COUNT differs. Assert that sharing
     * explicitly, since it is a correctness claim in its own right (see
     * agx_initdata.h's G14X block comment): if InitData_GPUQueueStatsTA or
     * _3D ever grows a G-gate of its own in a future initdata.py revision,
     * this seam would need two distinct per-queue types, not one. */
    check(NTASI_AGX_INITDATA_GPU_QUEUES_TA_G14X_COUNT * sizeof(struct ntasi_agx_initdata_gpu_queue_stats_ta) ==
              2 * NTASI_AGX_INITDATA_GPU_QUEUES_TA_COUNT *
                  sizeof(struct ntasi_agx_initdata_gpu_queue_stats_ta),
          "G14X TA queues array is exactly 2x the non-G14X one (8 vs 4 of the SAME element type)");
    check(NTASI_AGX_INITDATA_GPU_QUEUES_3D_G14X_COUNT * sizeof(struct ntasi_agx_initdata_gpu_queue_stats_3d) ==
              2 * NTASI_AGX_INITDATA_GPU_QUEUES_3D_COUNT *
                  sizeof(struct ntasi_agx_initdata_gpu_queue_stats_3d),
          "G14X 3D queues array is exactly 2x the non-G14X one (8 vs 4 of the SAME element type)");
}

/* RegionB G14X pointer-table round trip -- same shape as
 * test_region_b_worked_values() above but for the G14X struct, spot-checking
 * that the two dropped pointer fields' absence and the pad_6b00_extra
 * insertion did not corrupt any surrounding field's offset in a real build. */
static void test_region_b_g14x_worked_values(void)
{
    struct ntasi_agx_initdata_region_b_g14x *rb = calloc(1, sizeof(*rb));
    check(rb != NULL, "calloc region_b_g14x");
    if (rb == NULL)
        return;

    rb->channels.chan[NTASI_AGX_INITDATA_CHAN_TA0].state_addr = 0xfa00c000000ull;
    rb->channels.chan[NTASI_AGX_INITDATA_CHAN_STATS].ringbuffer_addr = 0xfa00c011000ull;
    rb->stats_ta_addr = 0xfa00d000000ull;
    rb->stats_3d_addr = 0xfa00d001000ull;
    rb->hwdata_b_addr = 0xfa00e100000ull;
    rb->hwdata_b_addr2 = rb->hwdata_b_addr;
    rb->unk_1d0 = 0x11111111u;
    rb->buffer_mgr_ctl_addr = 0xfa010000000ull;
    rb->unk_6b38 = 0x22222222u;

    uint8_t *buf = malloc(sizeof(*rb));
    check(buf != NULL, "malloc region_b_g14x buf");
    if (buf == NULL) {
        free(rb);
        return;
    }
    memcpy(buf, rb, sizeof(*rb));

    /* unk_1d0 must land at 0x1c0 here (not 0x1d0, the non-G14X offset) --
     * this is the direct, byte-level consequence of the two dropped pointer
     * fields. */
    uint32_t unk_1d0_le = 0;
    memcpy(&unk_1d0_le, buf + 0x1c0, sizeof(unk_1d0_le));
    check(unk_1d0_le == 0x11111111u, "raw bytes: unk_1d0 at 0x1c0 (shifted, not 0x1d0)");

    /* unk_6b38 must land at 0xb328, downstream of pad_6b00_extra. */
    uint32_t unk_6b38_le = 0;
    memcpy(&unk_6b38_le, buf + 0xb328, sizeof(unk_6b38_le));
    check(unk_6b38_le == 0x22222222u, "raw bytes: unk_6b38 at 0xb328 (after pad_6b00_extra)");

    uint64_t hwdata_b2_le = 0;
    memcpy(&hwdata_b2_le, buf + offsetof(struct ntasi_agx_initdata_region_b_g14x, hwdata_b_addr2),
           sizeof(hwdata_b2_le));
    check(hwdata_b2_le == rb->hwdata_b_addr,
          "region_b_g14x: hwdata_b_addr2 == hwdata_b_addr (initdata.py:1644)");

    struct ntasi_agx_initdata_region_b_g14x *back = malloc(sizeof(*back));
    check(back != NULL, "malloc region_b_g14x back");
    if (back != NULL) {
        memcpy(back, buf, sizeof(*back));
        check(memcmp(back, rb, sizeof(*rb)) == 0, "region_b_g14x byte-exact round trip");
        check(back->channels.chan[NTASI_AGX_INITDATA_CHAN_STATS].ringbuffer_addr ==
                  0xfa00c011000ull,
              "region_b_g14x channel round trip");
        free(back);
    }

    free(buf);
    free(rb);
}

/* --------------------------------------------------------------------
 * Worked-value round trips.
 * -------------------------------------------------------------------- */

/* Real UAT geometry for T8103/T8112 (M1/M2), builder.py:635-648. */
static void test_uat_level_info_worked_values(void)
{
    const uint64_t phys_mask = 0xffffffc000ull; /* builder.py:640, chip_id in (0x8103, 0x8112) */

    struct ntasi_agx_initdata_uat_level_info l0, l1, l2;
    ntasi_agx_initdata_uat_level_info_make(&l0, 36, 8, phys_mask);      /* builder.py:645 */
    ntasi_agx_initdata_uat_level_info_make(&l1, 25, 2048, phys_mask);   /* builder.py:646 */
    ntasi_agx_initdata_uat_level_info_make(&l2, 14, 2048, phys_mask);   /* builder.py:647 */

    check(l0.unk_1 == 14 && l0.unk_2 == 14 && l0.unk_3 == 8 && l0.unk_4 == 0x4000 && l0.unk_8 == 1,
          "level0 fixed fields");
    check(l0.index_shift == 36 && l0.num_entries == 8, "level0 shift/entries");
    check(l0.phys_mask == phys_mask, "level0 phys_mask");
    /* index_mask = (num_entries-1) << index_shift = 7 << 36 */
    check(l0.index_mask == 0x7000000000ull, "level0 index_mask");

    check(l1.index_shift == 25 && l1.num_entries == 2048, "level1 shift/entries");
    /* (2048-1) << 25 = 2047 << 25 = 2^36 - 2^25 */
    check(l1.index_mask == 0xffe000000ull, "level1 index_mask");

    check(l2.index_shift == 14 && l2.num_entries == 2048, "level2 shift/entries");
    /* (2048-1) << 14 = 2^25 - 2^14 */
    check(l2.index_mask == 0x1ffc000ull, "level2 index_mask");

    /* Pack into a root's uat_level_info[3] array and check total layout,
     * matching initdata.py:2131 (Array(3, UatLevelInfo)) + builder.py:644-648. */
    struct ntasi_agx_initdata_root root;
    memset(&root, 0, sizeof(root));
    root.uat_num_levels = 3;
    root.uat_page_bits = 14;
    root.uat_page_size = 0x4000;
    root.uat_level_info[0] = l0;
    root.uat_level_info[1] = l1;
    root.uat_level_info[2] = l2;
    root.host_mapped_fw_allocations = 1;

    check(root.uat_level_info[1].index_shift == 25, "root.uat_level_info[1] round trip");
    check(root.uat_level_info[2].phys_mask == phys_mask, "root.uat_level_info[2] round trip");

    /* Byte-exact pack/unpack: serialize the whole root to a raw buffer and
     * back, then spot-check specific bytes against the expected
     * little-endian encoding at known offsets (proves no padding/aliasing
     * surprises beyond what _Static_assert already pins at compile time). */
    uint8_t buf[sizeof(root)];
    memcpy(buf, &root, sizeof(root));

    struct ntasi_agx_initdata_root back;
    memcpy(&back, buf, sizeof(back));
    check(memcmp(&back, &root, sizeof(root)) == 0, "root byte-exact round trip");

    uint16_t uat_page_size_le = 0;
    memcpy(&uat_page_size_le, buf + offsetof(struct ntasi_agx_initdata_root, uat_page_size),
           sizeof(uat_page_size_le));
    check(uat_page_size_le == 0x4000, "raw bytes: uat_page_size at 0x28");

    uint32_t host_mapped_le = 0;
    memcpy(&host_mapped_le, buf + offsetof(struct ntasi_agx_initdata_root, host_mapped_fw_allocations),
           sizeof(host_mapped_le));
    check(host_mapped_le == 1, "raw bytes: host_mapped_fw_allocations at 0xa0");
}

/* RegionB pointer-table round trip with representative (fake but
 * well-formed) DVAs, exercising every pointer field's offset via a real
 * struct build + byte-exact pack/unpack. */
static void test_region_b_worked_values(void)
{
    struct ntasi_agx_initdata_region_b *rb = calloc(1, sizeof(*rb));
    check(rb != NULL, "calloc region_b");
    if (rb == NULL)
        return;

    rb->channels.chan[NTASI_AGX_INITDATA_CHAN_TA0].state_addr = 0xfa00c000000ull;
    rb->channels.chan[NTASI_AGX_INITDATA_CHAN_TA0].ringbuffer_addr = 0xfa00c001000ull;
    rb->channels.chan[NTASI_AGX_INITDATA_CHAN_STATS].state_addr = 0xfa00c010000ull;
    rb->channels.chan[NTASI_AGX_INITDATA_CHAN_STATS].ringbuffer_addr = 0xfa00c011000ull;

    rb->stats_ta_addr = 0xfa00d000000ull;
    rb->stats_3d_addr = 0xfa00d001000ull;
    rb->hwdata_a_addr = 0xfa00e000000ull;
    rb->hwdata_b_addr = 0xfa00e100000ull;
    rb->hwdata_b_addr2 = rb->hwdata_b_addr; /* initdata.py:1644: repeat of hwdata_b_addr */
    rb->fault_info_addr = 0xfa00f000000ull;
    rb->buffer_mgr_ctl_addr = 0xfa010000000ull;
    rb->buffer_mgr_ctl_gpu_addr = 0x420000000ull; /* builder.py:590-593 */

    uint8_t *buf = malloc(sizeof(*rb));
    check(buf != NULL, "malloc region_b buf");
    if (buf == NULL) {
        free(rb);
        return;
    }
    memcpy(buf, rb, sizeof(*rb));

    uint64_t stats_ta_le = 0;
    memcpy(&stats_ta_le, buf + offsetof(struct ntasi_agx_initdata_region_b, stats_ta_addr),
           sizeof(stats_ta_le));
    check(stats_ta_le == rb->stats_ta_addr, "raw bytes: stats_ta_addr at 0x170");

    uint64_t hwdata_b2_le = 0;
    memcpy(&hwdata_b2_le, buf + offsetof(struct ntasi_agx_initdata_region_b, hwdata_b_addr2),
           sizeof(hwdata_b2_le));
    check(hwdata_b2_le == rb->hwdata_b_addr, "hwdata_b_addr2 == hwdata_b_addr (initdata.py:1644)");

    struct ntasi_agx_initdata_region_b *back = malloc(sizeof(*back));
    check(back != NULL, "malloc region_b back");
    if (back != NULL) {
        memcpy(back, buf, sizeof(*back));
        check(memcmp(back, rb, sizeof(*rb)) == 0, "region_b byte-exact round trip");
        check(back->channels.chan[NTASI_AGX_INITDATA_CHAN_STATS].ringbuffer_addr ==
                  0xfa00c011000ull,
              "region_b channel round trip");
        free(back);
    }

    free(buf);
    free(rb);
}

/* --------------------------------------------------------------------
 * R_FAULT_INFO decode, hw/agx.py:7-24.
 * -------------------------------------------------------------------- */

static void test_fault_info_decode(void)
{
    /* Construct a worked register value: addr=0x1000 (>>30 => 4), sideband=5,
     * context=3, unit=0x08 (VDMn group0, hw/agx.py:56-57), level=1, unk_5=2,
     * read=1, reason=WRITE_ONLY(2), faulted=1. */
    uint64_t reg = 0;
    reg |= ((uint64_t)4) << 30;
    reg |= ((uint64_t)5) << 23;
    reg |= ((uint64_t)3) << 17;
    reg |= ((uint64_t)0x08) << 9;
    reg |= ((uint64_t)1) << 7;
    reg |= ((uint64_t)2) << 5;
    reg |= ((uint64_t)1) << 4;
    reg |= ((uint64_t)2) << 1;
    reg |= (uint64_t)1;

    struct ntasi_agx_fault_info_reg out;
    memset(&out, 0xaa, sizeof(out));
    ntasi_agx_fault_info_decode(reg, &out);

    check(out.addr == 4, "fault addr");
    check(out.sideband == 5, "fault sideband");
    check(out.context == 3, "fault context");
    check(out.unit == 0x08, "fault unit");
    check(out.level == 1, "fault level");
    check(out.unk_5 == 2, "fault unk_5");
    check(out.read == true, "fault read");
    check(out.reason == NTASI_AGX_FAULT_REASON_WRITE_ONLY, "fault reason");
    check(out.reason_raw == 2, "fault reason_raw");
    check(out.faulted == true, "fault faulted");

    /* Reserved reason encodings (6,7) decode to UNK, not a guessed name. */
    struct ntasi_agx_fault_info_reg out2;
    ntasi_agx_fault_info_decode((uint64_t)7 << 1, &out2);
    check(out2.reason == NTASI_AGX_FAULT_REASON_UNK, "reserved reason -> UNK");
    check(out2.reason_raw == 7, "reserved reason_raw preserved");
}

/* --------------------------------------------------------------------
 * Fixed catalog sanity: opaque-region size constants and channel indices
 * are internally consistent with the structs above.
 * -------------------------------------------------------------------- */

static void test_catalog(void)
{
    check(NTASI_AGX_INITDATA_REGIONA_SIZE == 0x4000, "RegionA size");
    check(NTASI_AGX_INITDATA_HWDATA_B_SIZE == 0xb80, "hwdata_b size");
    check(NTASI_AGX_INITDATA_STATS_CP_SIZE == 0x180, "stats_cp size");
    check(NTASI_AGX_INITDATA_UNKPTR_198_SIZE == 0xc0, "unkptr_198 size");
    check(NTASI_AGX_INITDATA_UNKPTR_1B8_SIZE == 0x1000, "unkptr_1b8 size");
    check(NTASI_AGX_INITDATA_UNKPTR_1C0_SIZE == 0x300, "unkptr_1c0 size");

    check(NTASI_AGX_INITDATA_CHAN_TA0 == 0, "chan TA0");
    check(NTASI_AGX_INITDATA_CHAN_STATS == 16, "chan STATS");
    check(NTASI_AGX_INITDATA_CHANNEL_COUNT == 17, "channel count");

    check(ntasi_agx_initdata_ver_g13.gen == 13 && ntasi_agx_initdata_ver_g13.x == false,
          "ver_g13");
    check(ntasi_agx_initdata_ver_g14.gen == 14 && ntasi_agx_initdata_ver_g14.x == false,
          "ver_g14");
    check(ntasi_agx_initdata_ver_g14x.gen == 14 && ntasi_agx_initdata_ver_g14x.x == true,
          "ver_g14x (the T6020/T6021/T6022 selector)");
    check(ntasi_agx_initdata_ver_g14x_v13_5.gen == 14 &&
              ntasi_agx_initdata_ver_g14x_v13_5.x == true &&
              ntasi_agx_initdata_ver_g14x_v13_5.fw_major == 13 &&
              ntasi_agx_initdata_ver_g14x_v13_5.fw_minor == 5,
          "exact J414s G14X/V13.5 selector");

    check(NTASI_AGX_INITDATA_G14X_V13_5_UAT_OAS == 42,
          "T6020 UAT output address width");
    check(NTASI_AGX_INITDATA_G14X_V13_5_UAT_PHYS_MASK ==
              (((UINT64_C(1) << 42) - 1) & ~UINT64_C(0x3fff)),
          "T6020 42-bit UAT physical mask");
    check(NTASI_AGX_INITDATA_G14X_V13_5_STATS_VTX_SIZE == 0x3004 &&
              NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE == 0x1a34 &&
              NTASI_AGX_INITDATA_G14X_V13_5_STATS_COMP_SIZE == 0x3000,
          "current Asahi opaque statistics allocation sizes");
    check(NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE == 0x6c34 &&
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE == 0x1884 &&
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE == 0x1715c,
          "pinned m1n1 G14X/V13.5 calibration blob sizes");
    check(NTASI_AGX_INITDATA_G14X_V13_5_PENDING_SUBMISSIONS_OFFSET ==
              0xd1c0 &&
              (NTASI_AGX_INITDATA_G14X_V13_5_PENDING_SUBMISSIONS_OFFSET &
               3u) == 0 &&
              NTASI_AGX_INITDATA_G14X_V13_5_PENDING_SUBMISSIONS_OFFSET +
                      sizeof(uint32_t) <=
                  NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
          "pending_submissions matches m1n1 GlobalsG14XV13_5");
    check(NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE == 0x8000 &&
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE == 0x4000 &&
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE == 0x18000,
          "G14X/V13.5 calibration blobs round up to 16-KiB UAT pages");
    check(NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE >=
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE &&
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE -
                      NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE <
                  0x4000 &&
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE >=
                  NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE &&
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE >=
                  NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
          "calibration mapping extents are minimal 16-KiB round-ups");

    check(NTASI_AGX_INITDATA_GPU_QUEUES_TA_G14X_COUNT == 8, "TA queue count G14X");
    check(NTASI_AGX_INITDATA_GPU_QUEUES_3D_G14X_COUNT == 8, "3D queue count G14X");
}

static void test_g14x_v13_5_builder(void)
{
    struct ntasi_agx_initdata_root_verstamped root;
    struct ntasi_agx_initdata_region_b_g14x *runtime =
        malloc(sizeof(*runtime));
    struct ntasi_agx_initdata_g14x_v13_5_addresses addresses = {
        .region_a = UINT64_C(0xffffffae00004000),
        .runtime_pointers = UINT64_C(0xffffffae00008000),
        .globals = UINT64_C(0xffffffae00014000),
        .fw_status = UINT64_C(0xffffffae00030000),
        .stats_vtx = UINT64_C(0xffffffae00034000),
        .stats_frag = UINT64_C(0xffffffae00038000),
        .stats_comp = UINT64_C(0xffffffae00040000),
        .hwdata_a = UINT64_C(0xffffffae00044000),
        .unkptr_190 = UINT64_C(0xffffffae00048000),
        .unkptr_198 = UINT64_C(0xffffffae0004c000),
        .hwdata_b = UINT64_C(0xffffffae00050000),
        .fwlog_buf = 0,
        .unkptr_1b8 = UINT64_C(0xffffffae00054000),
        .buffer_mgr_ctl_gpu = UINT64_C(0xffffffae00058000),
        .buffer_mgr_ctl_fw = UINT64_C(0xffffffae0005c000),
    };
    uint8_t *frag = malloc(NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE + 16u);
    uint8_t *hwdata_a =
        calloc(1, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE);
    uint8_t *hwdata_b =
        calloc(1, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE);
    uint8_t *globals =
        calloc(1, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE);
    int32_t value = 0;
    uint32_t *pending_submissions = NULL;
    uint64_t work_stats[3] = {UINT64_MAX, UINT64_MAX, UINT64_MAX};
    struct ntasi_agx_initdata_g14x_v13_5_addresses invalid_addresses;

    check(runtime != NULL, "allocate G14X/V13.5 runtime pointers");
    check(frag != NULL, "allocate G14X/V13.5 fragment stats");
    check(hwdata_a != NULL && hwdata_b != NULL && globals != NULL,
          "allocate G14X/V13.5 calibration fixtures");
    if (runtime == NULL || frag == NULL || hwdata_a == NULL ||
        hwdata_b == NULL || globals == NULL) {
        free(runtime);
        free(frag);
        free(hwdata_a);
        free(hwdata_b);
        free(globals);
        return;
    }

    memset(&root, 0xa5, sizeof(root));
    check(ntasi_agx_initdata_g14x_v13_5_pending_submissions(
              globals, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
              &pending_submissions) == NTASI_AGX_INITDATA_G14X_V13_5_OK &&
              pending_submissions ==
                  (uint32_t *)(globals +
                      NTASI_AGX_INITDATA_G14X_V13_5_PENDING_SUBMISSIONS_OFFSET),
          "resolve exact G14X/V13.5 pending_submissions field");
    if (pending_submissions != NULL) {
        *pending_submissions = UINT32_C(0x12345678);
        check(*pending_submissions == UINT32_C(0x12345678),
              "pending_submissions view aliases the exact Globals bytes");
        *pending_submissions = 0;
    }
    pending_submissions = (uint32_t *)(uintptr_t)UINT32_C(1);
    check(ntasi_agx_initdata_g14x_v13_5_pending_submissions(
              globals, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE - 1u,
              &pending_submissions) == NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE &&
              pending_submissions == (uint32_t *)(uintptr_t)UINT32_C(1),
          "pending_submissions rejects a truncated Globals blob atomically");
    memset(runtime, 0xa5, sizeof(*runtime));
    check(ntasi_agx_initdata_g14x_v13_5_build(&root, runtime, &addresses) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "build exact G14X/V13.5 root/runtime graph");
    check(root.ver_info[0] == 0xb390 && root.ver_info[1] == 0x70f8 &&
              root.ver_info[2] == 0x0601 && root.ver_info[3] == 0x00b0,
          "G14X/V13.5 version stamp");
    check(root.regionA_addr == addresses.region_a &&
              root.regionB_addr == addresses.runtime_pointers &&
              root.regionC_addr == addresses.globals &&
              root.fw_status_addr == addresses.fw_status,
          "G14X/V13.5 root pointers");
    check(root.uat_page_size == 0x4000 && root.uat_page_bits == 14 &&
              root.uat_num_levels == 3 &&
              root.host_mapped_fw_allocations == 1,
          "G14X/V13.5 UAT root constants");
    check(root.uat_level_info[0].index_shift == 36 &&
              root.uat_level_info[0].num_entries == 8 &&
              root.uat_level_info[1].index_shift == 25 &&
              root.uat_level_info[2].index_shift == 14,
          "G14X/V13.5 UAT level geometry");
    check(root.uat_level_info[0].phys_mask ==
              NTASI_AGX_INITDATA_G14X_V13_5_UAT_PHYS_MASK &&
              root.uat_level_info[2].phys_mask ==
                  NTASI_AGX_INITDATA_G14X_V13_5_UAT_PHYS_MASK,
          "G14X/V13.5 42-bit UAT physical mask propagated");
    check(runtime->stats_ta_addr == addresses.stats_vtx &&
              runtime->stats_3d_addr == addresses.stats_frag &&
              runtime->stats_cp_addr == addresses.stats_comp,
          "G14X/V13.5 statistics pointers");
    check(ntasi_agx_initdata_g14x_v13_5_work_stats_addresses(
              &addresses, work_stats) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK &&
              work_stats[0] == addresses.stats_vtx + 4u &&
              work_stats[1] == addresses.stats_frag + 8u &&
              work_stats[2] == addresses.stats_comp,
          "work microsequences use embedded per-pipe statistics payloads");
    invalid_addresses = addresses;
    invalid_addresses.stats_frag += 4u;
    work_stats[0] = UINT64_C(0x1111111111111111);
    work_stats[1] = UINT64_C(0x2222222222222222);
    work_stats[2] = UINT64_C(0x3333333333333333);
    check(ntasi_agx_initdata_g14x_v13_5_work_stats_addresses(
              &invalid_addresses, work_stats) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS &&
              work_stats[0] == UINT64_C(0x1111111111111111) &&
              work_stats[1] == UINT64_C(0x2222222222222222) &&
              work_stats[2] == UINT64_C(0x3333333333333333),
          "work statistics derivation rejects a misaligned outer base atomically");
    check(runtime->hwdata_a_addr == addresses.hwdata_a &&
              runtime->hwdata_b_addr == addresses.hwdata_b &&
              runtime->hwdata_b_addr2 == addresses.hwdata_b,
          "G14X/V13.5 opaque calibration pointers");
    check(runtime->fault_info_addr == addresses.unkptr_190 &&
              runtime->unkptr_198 == addresses.unkptr_198 &&
              runtime->unkptr_1b8 == addresses.unkptr_1b8,
          "G14X/V13.5 scratch pointers");
    check(runtime->buffer_mgr_ctl_gpu_addr == addresses.buffer_mgr_ctl_gpu &&
              runtime->buffer_mgr_ctl_addr == addresses.buffer_mgr_ctl_fw &&
              runtime->unk_6b38 == 0xff,
          "G14X/V13.5 buffer-manager and scratch constants");
    check(runtime->channels.chan[NTASI_AGX_INITDATA_CHAN_DEVCTRL].state_addr == 0 &&
              runtime->channels.chan[NTASI_AGX_INITDATA_CHAN_EVENT].ringbuffer_addr == 0,
          "channels start disconnected like current Asahi");

    memset(frag, 0xa5, NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE + 16u);
    check(ntasi_agx_initdata_g14x_v13_5_stats_frag_init(
              frag, NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE + 16u) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "initialize current opaque fragment stats");
    memcpy(&value, frag + NTASI_AGX_INITDATA_G14X_V13_5_FRAG_CUR_STAMP_OFFSET,
           sizeof(value));
    check(value == -1, "fragment cur_stamp_id starts at -1");
    memcpy(&value, frag + NTASI_AGX_INITDATA_G14X_V13_5_FRAG_UNK_ID_OFFSET,
           sizeof(value));
    check(value == -1, "fragment unk_id starts at -1");
    check(frag[0] == 0 &&
              frag[NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE - 1] == 0 &&
              frag[NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE] == 0xa5,
          "fragment initializer zeros exactly the firmware-visible extent");

    check(ntasi_agx_initdata_g14x_v13_5_build(NULL, runtime, &addresses) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT,
          "G14X/V13.5 builder rejects null root");
    addresses.hwdata_b |= 1u;
    check(ntasi_agx_initdata_g14x_v13_5_build(&root, runtime, &addresses) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS,
          "G14X/V13.5 builder rejects misaligned required DVA");
    check(ntasi_agx_initdata_g14x_v13_5_stats_frag_init(
              frag, NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE - 1u) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE,
          "fragment initializer rejects undersized allocation");
    check(ntasi_agx_initdata_g14x_v13_5_calibration_sizes_validate(
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE,
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "exact G14X/V13.5 calibration blob sizes accepted");
    check(ntasi_agx_initdata_g14x_v13_5_calibration_sizes_validate(
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE + 1u,
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE,
          "mismatched calibration blob size rejected without truncation");
    check(ntasi_agx_initdata_g14x_v13_5_calibration_blobs_validate(
              hwdata_a, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE,
              hwdata_b, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
              globals, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE,
          "zero bootloader calibration placeholders rejected");
    hwdata_a[0] = 1;
    hwdata_b[NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE - 1u] = 1;
    globals[7] = 1;
    check(ntasi_agx_initdata_g14x_v13_5_calibration_blobs_validate(
              hwdata_a, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE,
              hwdata_b, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
              globals, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "nonzero exact-sized calibration blobs accepted");

    free(frag);
    free(runtime);
    free(hwdata_a);
    free(hwdata_b);
    free(globals);
}

static void test_g14x_v13_5_allocation_plan(void)
{
    struct ntasi_agx_initdata_g14x_v13_5_plan plan;
    struct ntasi_agx_initdata_g14x_v13_5_addresses addresses;
    struct ntasi_agx_initdata_root_verstamped root;
    struct ntasi_agx_initdata_region_b_g14x *runtime =
        malloc(sizeof(*runtime));

    check(runtime != NULL, "allocate runtime for planned G14X/V13.5 graph");
    if (runtime == NULL)
        return;
    check(ntasi_agx_initdata_g14x_v13_5_plan_make(&plan) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "make deterministic G14X/V13.5 allocation plan");
    check(plan.allocations[NTASI_AGX_INITDATA_ALLOC_ROOT].dva ==
              NTASI_AGX_INITDATA_IOVA_PRIVATE_START &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].dva ==
                  NTASI_AGX_INITDATA_IOVA_PRIVATE_START + 0x4000 &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS].dva ==
                  NTASI_AGX_INITDATA_IOVA_PRIVATE_START + 0x10000,
          "private objects are packed in role order at 16-KiB boundaries");
    check(plan.allocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS].dva ==
              NTASI_AGX_INITDATA_IOVA_SHARED_START &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_REGION_A].dva ==
                  NTASI_AGX_INITDATA_IOVA_SHARED_RO_START,
          "shared and shared-RO objects use distinct Asahi ranges");
    check(plan.allocations[NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR].dva ==
              NTASI_AGX_INITDATA_BUFFER_MGR_LOW &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR].secondary_dva ==
                  NTASI_AGX_INITDATA_BUFFER_MGR_HIGH,
          "buffer manager receives exact low GPU and high firmware mappings");
    check(plan.allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].access ==
              NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].data_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].map_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_MAP_SIZE &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].access ==
                  NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].data_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].map_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_MAP_SIZE,
          "channel mappings retain exact Asahi cache/visibility classes and extents");

    for (size_t i = 0; i < NTASI_AGX_INITDATA_ALLOC_COUNT; i++) {
        const struct ntasi_agx_initdata_allocation *allocation =
            &plan.allocations[i];
        check((size_t)allocation->role == i,
              "allocation plan role is its canonical array index");
        check(allocation->data_size > 0 &&
                  allocation->map_size >= allocation->data_size &&
                  (allocation->map_size & 0x3fff) == 0 &&
                  (allocation->dva & 0x3fff) == 0,
              "allocation has a minimal aligned nonzero mapping");
        for (size_t j = i + 1; j < NTASI_AGX_INITDATA_ALLOC_COUNT; j++) {
            const struct ntasi_agx_initdata_allocation *other =
                &plan.allocations[j];
            if (allocation->access != other->access ||
                allocation->access == NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL)
                continue;
            check(allocation->dva + allocation->map_size <= other->dva ||
                      other->dva + other->map_size <= allocation->dva,
                  "same-visibility planned allocations do not overlap");
        }
    }

    check(ntasi_agx_initdata_g14x_v13_5_plan_addresses(&plan, &addresses) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "convert canonical allocation plan to root-builder addresses");
    check(addresses.region_a == NTASI_AGX_INITDATA_IOVA_SHARED_RO_START &&
              addresses.runtime_pointers ==
                  plan.allocations[NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].dva &&
              addresses.buffer_mgr_ctl_gpu == NTASI_AGX_INITDATA_BUFFER_MGR_LOW &&
              addresses.buffer_mgr_ctl_fw == NTASI_AGX_INITDATA_BUFFER_MGR_HIGH,
          "planned root addresses preserve visibility and dual mappings");
    check(ntasi_agx_initdata_g14x_v13_5_build(&root, runtime, &addresses) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "canonical plan feeds exact root/runtime builder");
    check(root.regionB_addr == addresses.runtime_pointers &&
              runtime->buffer_mgr_ctl_gpu_addr ==
                  NTASI_AGX_INITDATA_BUFFER_MGR_LOW,
          "planned graph pointers reach emitted firmware structures");

    plan.allocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS].dva += 0x4000;
    check(ntasi_agx_initdata_g14x_v13_5_plan_addresses(&plan, &addresses) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS,
          "mutated allocation plan is rejected before graph construction");
    check(ntasi_agx_initdata_g14x_v13_5_plan_make(NULL) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT,
          "allocation planner rejects null output");

    free(runtime);
}

static void test_g14x_v13_5_channel_layout(void)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    struct ntasi_agx_initdata_region_b_g14x *runtime =
        calloc(1, sizeof(*runtime));
    struct ntasi_agx_initdata_fw_status fw_status = {0};
    const uint64_t private_dva = UINT64_C(0xffffffa001000000);
    const uint64_t shared_dva = UINT64_C(0xffffffa801000000);

    check(runtime != NULL, "allocate RuntimePointers for channel publication");
    if (runtime == NULL)
        return;
    check(ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "calculate exact G14X/V13.5 channel layout");
    check(layout.channels[NTASI_AGX_INITDATA_CHAN_TA0].state_offset == 0 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL].state_offset == 0x600 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_EVENT].state_offset == 0x680 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_FWLOG].state_offset == 0x700 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_KTRACE].state_offset == 0x880 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_STATS].state_offset == 0x900 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_FWCTL].state_offset == 0x980,
          "channel states are 0x80-aligned with six FWLog state blocks");
    check(layout.channels[NTASI_AGX_INITDATA_CHAN_TA0].ring_offset == 0 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL].ring_offset == 0x24000 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_EVENT].ring_offset == 0x0a00 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_FWLOG].ring_offset == 0x4200 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_KTRACE].ring_offset == 0x19200 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_STATS].ring_offset == 0x20200 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_FWCTL].ring_offset == 0x24200,
          "channel rings have exact compact offsets");
    check(layout.channels[NTASI_AGX_INITDATA_CHAN_FWLOG].message_size == 0x38 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_FWLOG].message_count == 0x100 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_FWLOG].subchannels == 6 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_KTRACE].message_count == 0x200 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_STATS].message_size == 0x40 &&
              layout.channels[NTASI_AGX_INITDATA_CHAN_FWCTL].state_size == 0x20,
          "G14X/V13.5 channel geometry matches current Asahi");
    for (unsigned int channelIndex = NTASI_AGX_INITDATA_CHAN_TA0;
         channelIndex <= NTASI_AGX_INITDATA_CHAN_CL3; channelIndex++) {
        const struct ntasi_agx_initdata_channel_layout_entry *entry =
            &layout.channels[channelIndex];

        check(entry->state_size >=
                  NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) &&
                  entry->state_offset <= layout.shared_map_size &&
                  NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) <=
                      layout.shared_map_size - entry->state_offset,
              "all release-sampled pipe cursor words fit CHANNEL_SHARED");
    }
    for (unsigned int channelIndex = 0;
         channelIndex < NTASI_AGX_INITDATA_CHANNEL_TOTAL_COUNT;
         channelIndex++) {
        struct ntasi_agx_ring geometry;
        unsigned int subchannels = 0;

        check(ntasi_agx_channel_geom(
                  &ntasi_agx_ver_g14x, channelIndex, &geometry,
                  &subchannels) == NTASI_AGX_OK &&
                  layout.channels[channelIndex].message_size ==
                      geometry.msg_size &&
                  layout.channels[channelIndex].message_count ==
                      geometry.count &&
                  layout.channels[channelIndex].subchannels == subchannels,
              "initdata channel layout agrees with cmdstream geometry seam");
    }
    check(layout.fwlog_payload_offset == 0x25600 &&
              layout.fwlog_payload_size == 0x51000 &&
              layout.private_data_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE &&
              layout.private_map_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_MAP_SIZE &&
              layout.shared_data_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE &&
              layout.shared_map_size ==
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_MAP_SIZE,
          "channel backing and FWLog payload have exact guarded extents");

    check(ntasi_agx_initdata_g14x_v13_5_channels_publish(
              runtime, &fw_status,
              private_dva, NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE,
              shared_dva, NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "publish complete channel pointer graph");
    check(runtime->channels.chan[NTASI_AGX_INITDATA_CHAN_TA0].state_addr ==
              shared_dva &&
              runtime->channels.chan[NTASI_AGX_INITDATA_CHAN_TA0].ringbuffer_addr ==
                  private_dva &&
              runtime->channels.chan[NTASI_AGX_INITDATA_CHAN_DEVCTRL].ringbuffer_addr ==
                  private_dva + 0x24000 &&
              runtime->channels.chan[NTASI_AGX_INITDATA_CHAN_EVENT].ringbuffer_addr ==
                  shared_dva + 0x0a00 &&
              runtime->channels.chan[NTASI_AGX_INITDATA_CHAN_FWLOG].state_addr ==
                  shared_dva + 0x700,
          "RuntimePointers receives TX and RX state/ring addresses");
    check(fw_status.fwctl_channel.state_addr == shared_dva + 0x980 &&
              fw_status.fwctl_channel.ringbuffer_addr == shared_dva + 0x24200 &&
              runtime->fwlog_ring2 == shared_dva + 0x25600,
          "FWStatus and FWLog payload pointers are published");
    check(ntasi_agx_initdata_g14x_v13_5_channels_publish(
              runtime, &fw_status, private_dva + 1,
              NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE,
              shared_dva, NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS &&
              ntasi_agx_initdata_g14x_v13_5_channels_publish(
                  runtime, &fw_status, private_dva,
                  NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE - 1u,
                  shared_dva, NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE) ==
                  NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS &&
              ntasi_agx_initdata_g14x_v13_5_channel_layout_make(NULL) ==
                  NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT,
          "channel publication rejects misalignment, wrong extents, and null output");

    free(runtime);
}

/*
 * T600x (M1 Pro/Max/Ultra) initdata version selector, cross-generation
 * consistency check.
 *
 * T6000/T6001/T6002 are gen=13 (G13) parts, exactly like T8103: this file's
 * own header ("VERSION SCOPE" / the ntasi_agx_initdata_ver_g13 comment
 * above) already establishes that initdata.py's `x` (G14X) axis is
 * G14-ONLY -- "initdata.py names no G13X, only G14X" is a fact about the
 * *initdata wire-format struct shape* the m1n1 Python source encodes, not a
 * hardware claim about G13 parts. M1 Pro/Max are G13 multi-cluster and M1
 * Ultra is multi-die (this project's GPU coherency research, see
 * AppleAgxGpu/cores/kmd-uapi-core/test_kmd_uapi.c's G13X-vs-G13G pinning),
 * but that "needs coherency workaround" fact lives entirely in the
 * mesa/UMD-side `agx_shader_key.dev.needs_g13x_coherency` ATOMIC-instruction
 * bit -- a SEPARATE axis from this file's initdata graph shape, which never
 * varies for any G13 part regardless of cluster/die count. So
 * `ntasi_agx_initdata_ver_g13` (gen=13, x=false) is the correct, and ONLY,
 * initdata version selector for T6000, T6001 and T6002 -- identical to
 * T8103's -- and this test pins that explicitly so a future edit cannot
 * silently invent a "G13X" initdata struct variant that does not exist in
 * the ported source.
 */
static void test_t600x_uses_g13_selector(void)
{
    /* T6000/T6001/T6002 select the SAME ver struct as T8103: gen=13,
     * x=false. There is no per-chip variation within G13 in this file. */
    check(ntasi_agx_initdata_ver_g13.gen == 13, "t600x (M1 Pro/Max/Ultra) ver.gen == 13");
    check(ntasi_agx_initdata_ver_g13.x == false,
          "t600x (M1 Pro/Max/Ultra) ver.x == false (no G13X initdata struct shape exists)");

    /* Cross-generation consistency: unlike G14 (which has both
     * ntasi_agx_initdata_ver_g14 and the distinct _g14x selector,
     * test_catalog() above), G13 has exactly ONE selector in this file --
     * T8103 and every T600x chip share it. A future change that gave T600x
     * its own selector would need to add a new extern; this file's
     * "OUT OF SCOPE"/"VERSION SCOPE" header comments (and this test's
     * gen==13 && x==false pin above) are what a reviewer checks that new
     * extern's shape against. */
}

/* --------------------------------------------------------------------
 * The preboot handoff gate. These are the tests that make the difference
 * between "the blobs are non-zero" and "the blobs are the ones this driver
 * was built for", so each one names the wrong-thing it rejects.
 * -------------------------------------------------------------------- */

struct handoff_fixture {
    uint8_t *hwdata_a;
    uint8_t *hwdata_b;
    uint8_t *globals;
};

static void handoff_fixture_free(struct handoff_fixture *f)
{
    free(f->hwdata_a);
    free(f->hwdata_b);
    free(f->globals);
    f->hwdata_a = f->hwdata_b = f->globals = NULL;
}

static void handoff_seal(struct ntasi_agx_handoff_stamp_v1 *stamp)
{
    stamp->stamp_crc32 = 0u;
    stamp->stamp_crc32 =
        ntasi_agx_initdata_handoff_crc32(stamp, sizeof(*stamp));
}

/* Build the exact shape a healthy m1n1 G14X/13.5 run publishes. */
static int handoff_fixture_build(struct handoff_fixture *f)
{
    static const size_t map_size[3] = {
        NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE,
        NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE,
        NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE,
    };
    static const size_t payload[3] = {
        NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE,
        NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
        NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
    };
    uint8_t *aperture[3];
    struct ntasi_agx_handoff_stamp_v1 stamp;
    uint32_t crc[3];
    size_t role;
    size_t index;

    f->hwdata_a = calloc(1, map_size[0]);
    f->hwdata_b = calloc(1, map_size[1]);
    f->globals = calloc(1, map_size[2]);
    if (!f->hwdata_a || !f->hwdata_b || !f->globals)
        return -1;
    aperture[0] = f->hwdata_a;
    aperture[1] = f->hwdata_b;
    aperture[2] = f->globals;

    for (role = 0; role < 3; role++) {
        for (index = 0; index < payload[role]; index++)
            aperture[role][index] = (uint8_t)(0x11u * (role + 1u) + index);
        crc[role] = ntasi_agx_initdata_handoff_crc32(aperture[role],
                                                     payload[role]);
    }

    memset(&stamp, 0, sizeof(stamp));
    stamp.signature = NTASI_AGX_HANDOFF_SIGNATURE;
    stamp.version = NTASI_AGX_HANDOFF_VERSION;
    stamp.structure_size = NTASI_AGX_HANDOFF_STAMP_SIZE;
    stamp.generator_abi = NTASI_AGX_HANDOFF_GENERATOR_ABI;
    stamp.chip_id = NTASI_AGX_HANDOFF_EXPECT_CHIP_ID;
    stamp.gpu_gen = NTASI_AGX_HANDOFF_EXPECT_GPU_GEN;
    stamp.gpu_variant = NTASI_AGX_HANDOFF_EXPECT_GPU_VARIANT;
    stamp.gpu_core = NTASI_AGX_HANDOFF_EXPECT_GPU_CORE;
    stamp.gpu_rev_id = 4u;
    stamp.num_cores = 19u;
    stamp.firmware_compat_maj = NTASI_AGX_HANDOFF_EXPECT_FW_MAJ;
    stamp.firmware_compat_min = NTASI_AGX_HANDOFF_EXPECT_FW_MIN;
    stamp.builder_arm = NTASI_AGX_HANDOFF_BUILDER_G14X_V13_5;
    stamp.hwdata_a_size = NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE;
    stamp.hwdata_b_size = NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE;
    stamp.globals_size = NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE;
    stamp.hwdata_a_map_size = NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE;
    stamp.hwdata_b_map_size = NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE;
    stamp.globals_map_size = NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE;
    stamp.reservation_base = 0x103fbdc000ull;
    stamp.reservation_size = 0x24000ull;
    stamp.hwdata_a_base = 0x103fbdc000ull;
    stamp.hwdata_b_base = 0x103fbe4000ull;
    stamp.globals_base = 0x103fbe8000ull;
    stamp.hwdata_a_crc32 = crc[0];
    stamp.hwdata_b_crc32 = crc[1];
    stamp.globals_crc32 = crc[2];

    for (role = 0; role < 3; role++) {
        size_t offset = ntasi_agx_initdata_handoff_stamp_offset(map_size[role],
                                                                 payload[role]);
        if (offset == 0u)
            return -1;
        stamp.role = (uint32_t)role;
        handoff_seal(&stamp);
        memcpy(aperture[role] + offset, &stamp, sizeof(stamp));
    }
    return 0;
}

static int handoff_validate(const struct handoff_fixture *f,
                            struct ntasi_agx_handoff_stamp_v1 *out)
{
    return ntasi_agx_initdata_g14x_v13_5_handoff_validate(
        f->hwdata_a, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE,
        f->hwdata_b, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE,
        f->globals, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE, out);
}

static struct ntasi_agx_handoff_stamp_v1 *handoff_stamp_at(uint8_t *aperture,
                                                            size_t map_size)
{
    return (struct ntasi_agx_handoff_stamp_v1 *)(aperture + map_size -
                                                 NTASI_AGX_HANDOFF_STAMP_SIZE);
}

static void test_handoff_stamp_geometry(void)
{
    check(sizeof(struct ntasi_agx_handoff_stamp_v1) ==
              NTASI_AGX_HANDOFF_STAMP_SIZE,
          "handoff stamp is exactly 160 packed bytes");

    /* The stamp must sit strictly past the payload in all three apertures.
     * If it did not, the has-data scan would be reading stamp bytes and an
     * all-zero payload would look populated -- reintroducing exactly the
     * defect the stamp exists to remove. */
    check(ntasi_agx_initdata_handoff_stamp_offset(
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE,
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE) >
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE,
          "hw_data_a stamp sits past its payload");
    check(ntasi_agx_initdata_handoff_stamp_offset(
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE,
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE) >
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
          "hw_data_b stamp sits past its payload");
    check(ntasi_agx_initdata_handoff_stamp_offset(
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE,
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE) >
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
          "globals stamp sits past its payload");
    check(ntasi_agx_initdata_handoff_stamp_offset(0x8000u, 0x8000u) == 0u,
          "a payload that reaches the stamp is refused, not silently trimmed");
    check(ntasi_agx_initdata_handoff_stamp_offset(0x8000u, 0u) == 0u,
          "an empty payload is refused");

    /* zlib CRC-32 of "123456789" is the standard 0xcbf43926 check value. The
     * host stamps with Python's zlib.crc32, so this pins the two to the same
     * arithmetic rather than to each other's bugs. */
    check(ntasi_agx_initdata_handoff_crc32("123456789", 9) == 0xcbf43926u,
          "handoff CRC32 is the standard zlib/PNG CRC-32");
}

static void test_handoff_accepts_only_its_own_variant(void)
{
    struct handoff_fixture f = {NULL, NULL, NULL};
    struct ntasi_agx_handoff_stamp_v1 out;
    struct ntasi_agx_handoff_stamp_v1 *stamp;

    if (handoff_fixture_build(&f) != 0) {
        check(0, "handoff fixture allocation");
        handoff_fixture_free(&f);
        return;
    }

    check(handoff_validate(&f, &out) == NTASI_AGX_INITDATA_HANDOFF_OK,
          "a correctly stamped G14X/13.5 handoff is accepted");
    check(out.builder_arm == NTASI_AGX_HANDOFF_BUILDER_G14X_V13_5 &&
              out.num_cores == 19u && out.gpu_rev_id == 4u,
          "the accepted stamp is reported back to the caller");

    /* THE CENTRAL TEST. Non-zero blobs stamped for another GPU variant or
     * another firmware version must be refused, because handing AGX firmware
     * the wrong initdata graph crashes it unrecoverably. Each perturbation is
     * applied to ALL THREE stamps, i.e. a fully self-consistent handoff that
     * simply is not ours -- if only one stamp were changed the incoherence
     * check would catch it and this test would prove nothing. */
    {
        static const struct {
            size_t offset;
            uint32_t value;
            const char *what;
        } perturbations[] = {
            {offsetof(struct ntasi_agx_handoff_stamp_v1, builder_arm),
             NTASI_AGX_HANDOFF_BUILDER_G14_V13_5,
             "G14G/13.5 initdata (same firmware, different variant) refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, builder_arm),
             NTASI_AGX_HANDOFF_BUILDER_G13_V12_3,
             "G13/12.3 initdata refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, firmware_compat_min),
             3u, "firmware 13.3 initdata refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, firmware_compat_maj),
             12u, "firmware 12.x initdata refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, gpu_variant),
             (uint32_t)'C', "G14C variant initdata refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, gpu_gen), 13u,
             "G13 generation initdata refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, gpu_core), 17u,
             "G14C core initdata refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, chip_id), 0x6021u,
             "T6021 initdata refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, generator_abi), 2u,
             "a newer generator ABI refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, hwdata_a_size),
             0x6c30u, "a different HwDataA payload length refused"},
            {offsetof(struct ntasi_agx_handoff_stamp_v1, globals_size),
             0x17000u, "a different Globals payload length refused"},
        };
        size_t index;
        uint8_t *apertures[3];
        size_t map_sizes[3];
        size_t role;

        apertures[0] = f.hwdata_a;
        apertures[1] = f.hwdata_b;
        apertures[2] = f.globals;
        map_sizes[0] = NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE;
        map_sizes[1] = NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE;
        map_sizes[2] = NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE;

        for (index = 0;
             index < sizeof(perturbations) / sizeof(perturbations[0]);
             index++) {
            uint32_t saved[3];

            for (role = 0; role < 3; role++) {
                stamp = handoff_stamp_at(apertures[role], map_sizes[role]);
                memcpy(&saved[role],
                       (uint8_t *)stamp + perturbations[index].offset,
                       sizeof(uint32_t));
                memcpy((uint8_t *)stamp + perturbations[index].offset,
                       &perturbations[index].value, sizeof(uint32_t));
                handoff_seal(stamp);
            }
            check(handoff_validate(&f, NULL) ==
                      NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT,
                  perturbations[index].what);
            for (role = 0; role < 3; role++) {
                stamp = handoff_stamp_at(apertures[role], map_sizes[role]);
                memcpy((uint8_t *)stamp + perturbations[index].offset,
                       &saved[role], sizeof(uint32_t));
                handoff_seal(stamp);
            }
        }
        check(handoff_validate(&f, NULL) == NTASI_AGX_INITDATA_HANDOFF_OK,
              "the fixture is restored between perturbations");
    }

    handoff_fixture_free(&f);
}

static void test_handoff_rejects_placeholders_and_tampering(void)
{
    struct handoff_fixture f = {NULL, NULL, NULL};
    struct ntasi_agx_handoff_stamp_v1 *stamp;

    if (handoff_fixture_build(&f) != 0) {
        check(0, "handoff fixture allocation");
        handoff_fixture_free(&f);
        return;
    }

    check(ntasi_agx_initdata_g14x_v13_5_handoff_validate(
              f.hwdata_a, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE - 1u,
              f.hwdata_b, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE,
              f.globals, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE,
              NULL) == NTASI_AGX_INITDATA_HANDOFF_ERR_ARGUMENT,
          "an aperture that is not the published length is refused");
    check(ntasi_agx_initdata_g14x_v13_5_handoff_validate(
              NULL, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE, f.hwdata_b,
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE, f.globals,
              NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE, NULL) ==
              NTASI_AGX_INITDATA_HANDOFF_ERR_ARGUMENT,
          "a null aperture is refused");

    /* One byte of payload changed with the stamp left alone: still non-zero,
     * still correctly identified, and still wrong. */
    f.globals[0x100] ^= 0xffu;
    check(handoff_validate(&f, NULL) == NTASI_AGX_INITDATA_HANDOFF_ERR_CONTENT,
          "a single flipped payload byte is caught by the payload CRC32");
    f.globals[0x100] ^= 0xffu;
    check(handoff_validate(&f, NULL) == NTASI_AGX_INITDATA_HANDOFF_OK,
          "restoring the byte restores acceptance");

    /* Three apertures from different runs. */
    stamp = handoff_stamp_at(f.globals,
                             NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE);
    stamp->num_cores ^= 1u;
    handoff_seal(stamp);
    check(handoff_validate(&f, NULL) ==
              NTASI_AGX_INITDATA_HANDOFF_ERR_INCOHERENT,
          "a globals stamp from a different run is refused");
    stamp->num_cores ^= 1u;
    handoff_seal(stamp);

    /* A stamp whose CRC was not recomputed after tampering. */
    stamp->gpu_rev_id ^= 1u;
    check(handoff_validate(&f, NULL) == NTASI_AGX_INITDATA_HANDOFF_ERR_STAMP,
          "an unsealed (CRC-stale) stamp is refused");
    stamp->gpu_rev_id ^= 1u;

    /* Mu's zero-filled placeholder: distinct verdict, not a stamp error, so
     * the expected-and-harmless case stays distinguishable in the log from
     * the dangerous one. */
    memset(f.hwdata_b, 0, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE);
    check(handoff_validate(&f, NULL) ==
              NTASI_AGX_INITDATA_HANDOFF_ERR_PLACEHOLDER,
          "an all-zero aperture reports PLACEHOLDER, not a stamp error");

    /* And the one that would silently defeat everything: a stamp present in
     * an otherwise-empty aperture must NOT make it look populated. */
    {
        struct ntasi_agx_handoff_stamp_v1 lone;

        memset(&lone, 0, sizeof(lone));
        lone.signature = NTASI_AGX_HANDOFF_SIGNATURE;
        lone.version = NTASI_AGX_HANDOFF_VERSION;
        lone.structure_size = NTASI_AGX_HANDOFF_STAMP_SIZE;
        lone.generator_abi = NTASI_AGX_HANDOFF_GENERATOR_ABI;
        lone.role = NTASI_AGX_HANDOFF_ROLE_HWDATA_B;
        handoff_seal(&lone);
        memcpy(f.hwdata_b +
                   ntasi_agx_initdata_handoff_stamp_offset(
                       NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE,
                       NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE),
               &lone, sizeof(lone));
        check(handoff_validate(&f, NULL) ==
                  NTASI_AGX_INITDATA_HANDOFF_ERR_PLACEHOLDER,
              "a stamp cannot make an empty payload look populated");
    }

    handoff_fixture_free(&f);
}

static void test_g13_v13_5_builder(void)
{
    struct ntasi_agx_initdata_g14x_v13_5_plan plan;
    struct ntasi_agx_initdata_g13_v13_5_addresses addresses;
    struct ntasi_agx_initdata_root_verstamped root;
    struct ntasi_agx_initdata_region_b *runtime = calloc(1, sizeof(*runtime));
    uint8_t *frag = malloc(NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE + 16u);
    uint64_t work_stats[3];
    int32_t value;

    check(sizeof(struct ntasi_agx_initdata_region_b) == 0x6bc0,
          "G13 uses the non-G14X RegionB (0x6bc0)");
    check(NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE == 0x421c &&
              NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE == 0x1884 &&
              NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE == 0x12394,
          "G13/V13.5 HwDataA/HwDataB/Globals sizes match the G13-selected m1n1 structs");
    check(NTASI_AGX_INITDATA_G13_V13_5_STATS_VTX_SIZE == 0x3004 &&
              NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE == 0x1124 &&
              NTASI_AGX_INITDATA_G13_V13_5_STATS_COMP_SIZE == 0x3000,
          "G13/V13.5 statistics sizes omit the G14X-only fragment prefix");
    check(NTASI_AGX_INITDATA_G13_V13_5_PENDING_SUBMISSIONS_OFFSET == 0x8974,
          "G13 pending_submissions offset is 0x8974, not G14X 0xd1c0");

    check(runtime != NULL && frag != NULL, "allocate G13/V13.5 test objects");
    if (runtime == NULL || frag == NULL) {
        free(runtime);
        free(frag);
        return;
    }
    check(ntasi_agx_initdata_g13_v13_5_plan_make(&plan) ==
              NTASI_AGX_INITDATA_G13_V13_5_OK,
          "make deterministic G13/V13.5 allocation plan");
    check(plan.allocations[NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].data_size ==
              sizeof(struct ntasi_agx_initdata_region_b) &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].map_size == 0x8000,
          "G13 RuntimePointers allocation is the non-G14X 0x6bc0/0x8000 object");
    check(plan.allocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS].data_size ==
              NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS].map_size ==
                  NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_MAP_SIZE,
          "G13 Globals allocation uses the 0x12394/0x14000 extent");
    check(plan.allocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_A].data_size ==
              NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_B].data_size ==
                  NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE &&
              plan.allocations[NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].data_size ==
                  NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE,
          "G13 calibration and fragment-stat allocations use G13 extents");

    check(ntasi_agx_initdata_g13_v13_5_plan_addresses(&plan, &addresses) ==
              NTASI_AGX_INITDATA_G13_V13_5_OK,
          "convert canonical G13 plan to builder addresses");
    check(ntasi_agx_initdata_g13_v13_5_build(&root, runtime, &addresses) ==
              NTASI_AGX_INITDATA_G13_V13_5_OK,
          "build the G13/V13.5 root and RuntimePointers");
    check(root.ver_info[0] == 0x6ba0u && root.ver_info[1] == 0x1f28u &&
              root.ver_info[2] == 0x601u && root.ver_info[3] == 0xb0u,
          "G13/G14 non-G14X ver_info tuple is emitted");
    check(root.uat_page_size == 0x4000u && root.uat_page_bits == 14u &&
              root.uat_num_levels == 3u &&
              root.uat_level_info[0].index_shift == 36u &&
              root.uat_level_info[0].num_entries == 8u,
          "G13 shares the G13/G14 39-bit UAT root geometry");
    check(runtime->stats_ta_addr == addresses.stats_vtx &&
              runtime->stats_3d_addr == addresses.stats_frag &&
              runtime->stats_cp_addr == addresses.stats_comp &&
              runtime->hwdata_a_addr == addresses.hwdata_a &&
              runtime->hwdata_b_addr == addresses.hwdata_b,
          "G13 runtime statistics and calibration pointers");
    check(runtime->unkptr_1c0 ==
              addresses.hwdata_a + NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C0_OFFSET &&
              runtime->unkptr_1c8 ==
                  addresses.hwdata_a + NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C8_OFFSET,
          "G13 publishes its two non-G14X scratch pointers from HwDataA slack");

    check(ntasi_agx_initdata_g13_v13_5_work_stats_addresses(&addresses, work_stats) ==
              NTASI_AGX_INITDATA_G13_V13_5_OK &&
              work_stats[0] == addresses.stats_vtx + 4u &&
              work_stats[1] == addresses.stats_frag + 8u &&
              work_stats[2] == addresses.stats_comp,
          "G13 work microsequences use the same embedded stats payload offsets");

    memset(frag, 0xa5, NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE + 16u);
    check(ntasi_agx_initdata_g13_v13_5_stats_frag_init(
              frag, NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE + 16u) ==
              NTASI_AGX_INITDATA_G13_V13_5_OK,
          "initialize G13 opaque fragment stats");
    memcpy(&value, frag + NTASI_AGX_INITDATA_G13_V13_5_FRAG_CUR_STAMP_OFFSET,
           sizeof(value));
    check(value == -1, "G13 fragment cur_stamp_id starts at 0x108 = -1");
    memcpy(&value, frag + NTASI_AGX_INITDATA_G13_V13_5_FRAG_UNK_ID_OFFSET,
           sizeof(value));
    check(value == -1, "G13 fragment unk_id starts at 0x120 = -1");
    check(frag[NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE] == 0xa5,
          "G13 fragment initializer stops at its 0x1124 extent");

    check(ntasi_agx_initdata_g13_v13_5_calibration_sizes_validate(
              NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE,
              NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE,
              NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G13_V13_5_OK,
          "exact G13/V13.5 calibration sizes accepted");
    check(ntasi_agx_initdata_g13_v13_5_calibration_sizes_validate(
              NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE,
              NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE,
              NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE,
          "a G14X HwDataA blob is rejected by the G13 validator");

    {
        uint8_t *globals = calloc(1, NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE);
        uint32_t *pending = NULL;

        check(globals != NULL, "allocate G13 Globals probe");
        if (globals != NULL) {
            check(ntasi_agx_initdata_g13_v13_5_pending_submissions(
                      globals, NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE,
                      &pending) == NTASI_AGX_INITDATA_G13_V13_5_OK &&
                      pending == (uint32_t *)(globals +
                          NTASI_AGX_INITDATA_G13_V13_5_PENDING_SUBMISSIONS_OFFSET),
                  "G13 pending_submissions resolves at 0x8974");
            free(globals);
        }
    }

    free(frag);
    free(runtime);
}

static void handoff_stamp_fill(struct ntasi_agx_handoff_stamp_v1 *stamp,
                               uint32_t role, uint32_t builder_arm,
                               uint32_t chip_id, uint32_t gen,
                               uint32_t variant, uint32_t core,
                               size_t a_size, size_t b_size, size_t g_size,
                               size_t a_map, size_t b_map, size_t g_map)
{
    memset(stamp, 0, sizeof(*stamp));
    stamp->signature = NTASI_AGX_HANDOFF_SIGNATURE;
    stamp->version = NTASI_AGX_HANDOFF_VERSION;
    stamp->structure_size = NTASI_AGX_HANDOFF_STAMP_SIZE;
    stamp->generator_abi = NTASI_AGX_HANDOFF_GENERATOR_ABI;
    stamp->role = role;
    stamp->chip_id = chip_id;
    stamp->gpu_gen = gen;
    stamp->gpu_variant = variant;
    stamp->gpu_core = core;
    stamp->firmware_compat_maj = 13u;
    stamp->firmware_compat_min = 5u;
    stamp->builder_arm = builder_arm;
    stamp->hwdata_a_size = (uint32_t)a_size;
    stamp->hwdata_b_size = (uint32_t)b_size;
    stamp->globals_size = (uint32_t)g_size;
    stamp->hwdata_a_map_size = (uint32_t)a_map;
    stamp->hwdata_b_map_size = (uint32_t)b_map;
    stamp->globals_map_size = (uint32_t)g_map;
    stamp->hwdata_a_crc32 = 0u;
    stamp->hwdata_b_crc32 = 0u;
    stamp->globals_crc32 = 0u;
}

static void test_g13_v13_5_handoff_variant(void)
{
    static const size_t map[3] = {
        NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_MAP_SIZE,
        NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_MAP_SIZE,
        NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_MAP_SIZE,
    };
    static const size_t payload[3] = {
        NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE,
        NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE,
        NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE,
    };
    uint8_t *aperture[3];
    struct ntasi_agx_handoff_stamp_v1 stamp;

    for (size_t i = 0; i < 3u; i++) {
        aperture[i] = calloc(1, map[i]);
        check(aperture[i] != NULL, "allocate G13 handoff aperture");
        if (aperture[i] == NULL) {
            for (size_t j = 0; j < i; j++) free(aperture[j]);
            return;
        }
        memset(aperture[i], 0x5a, payload[i]);
    }

    for (uint32_t role = 0; role < 3u; role++) {
        handoff_stamp_fill(&stamp, role, NTASI_AGX_HANDOFF_BUILDER_G13_V13_5,
                           0x6000u, 13u, 0x53u, 12u,
                           payload[0], payload[1], payload[2],
                           map[0], map[1], map[2]);
        stamp.hwdata_a_crc32 = ntasi_agx_initdata_handoff_crc32(aperture[0], payload[0]);
        stamp.hwdata_b_crc32 = ntasi_agx_initdata_handoff_crc32(aperture[1], payload[1]);
        stamp.globals_crc32 = ntasi_agx_initdata_handoff_crc32(aperture[2], payload[2]);
        handoff_seal(&stamp);
        memcpy(aperture[role] + ntasi_agx_initdata_handoff_stamp_offset(map[role], payload[role]),
               &stamp, sizeof(stamp));
    }

    check(ntasi_agx_initdata_handoff_stamp_offset(
              map[0], payload[0]) == 0x7f60u &&
              ntasi_agx_initdata_handoff_stamp_offset(
                  map[1], payload[1]) == 0x3f60u &&
              ntasi_agx_initdata_handoff_stamp_offset(
                  map[2], payload[2]) == 0x13f60u,
          "G13 stamp offsets are 0x7f60/0x3f60/0x13f60");
    check(ntasi_agx_initdata_g13_v13_5_handoff_validate(
              aperture[0], map[0], aperture[1], map[1], aperture[2], map[2], NULL) ==
              NTASI_AGX_INITDATA_HANDOFF_OK,
          "G13/V13.5 handoff accepts T6000/G13S builder arm 3");
    check(ntasi_agx_initdata_g14x_v13_5_handoff_validate(
              aperture[0], map[0], aperture[1], map[1], aperture[2], map[2], NULL) !=
              NTASI_AGX_INITDATA_HANDOFF_OK,
          "G14X handoff rejects G13/V13.5 apertures and stamps");

    for (uint32_t role = 0; role < 3u; role++) {
        handoff_stamp_fill(&stamp, role, NTASI_AGX_HANDOFF_BUILDER_G14X_V13_5,
                           0x6020u, 14u, 0x53u, 16u,
                           payload[0], payload[1], payload[2],
                           map[0], map[1], map[2]);
        stamp.hwdata_a_crc32 = ntasi_agx_initdata_handoff_crc32(aperture[0], payload[0]);
        stamp.hwdata_b_crc32 = ntasi_agx_initdata_handoff_crc32(aperture[1], payload[1]);
        stamp.globals_crc32 = ntasi_agx_initdata_handoff_crc32(aperture[2], payload[2]);
        handoff_seal(&stamp);
        memcpy(aperture[role] + ntasi_agx_initdata_handoff_stamp_offset(map[role], payload[role]),
               &stamp, sizeof(stamp));
    }
    check(ntasi_agx_initdata_g13_v13_5_handoff_validate(
              aperture[0], map[0], aperture[1], map[1], aperture[2], map[2], NULL) ==
              NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT,
          "G13 handoff rejects a G14X/T6020 stamp");

    for (size_t i = 0; i < 3u; i++) free(aperture[i]);
}

static void test_clear_pending_stamps(void)
{
    uint8_t *g13 = malloc(NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE);
    uint8_t *g14x = malloc(NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE);
    size_t i;

    check(g13 != NULL && g14x != NULL, "allocate globals buffers");
    memset(g13, 0xa5, NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE);
    memset(g14x, 0x5a, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE);

    check(ntasi_agx_initdata_clear_pending_stamps(true, NULL, NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT &&
          ntasi_agx_initdata_clear_pending_stamps(true, g13, NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE - 1u) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT &&
          ntasi_agx_initdata_clear_pending_stamps(false, g14x, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE - 1u) ==
              NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT,
          "clear_pending_stamps rejects NULL or undersized buffers");

    check(ntasi_agx_initdata_clear_pending_stamps(true, g13, NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "clear_pending_stamps succeeds on G13");
    check(g13[NTASI_AGX_INITDATA_G13_V13_5_PENDING_STAMPS_OFFSET - 1u] == 0xa5u &&
          g13[NTASI_AGX_INITDATA_G13_V13_5_PENDING_STAMPS_OFFSET +
              NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES] == 0xa5u,
          "G13 surrounding globals bytes stay untouched");
    for (i = 0; i < NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES; i++) {
        if (g13[NTASI_AGX_INITDATA_G13_V13_5_PENDING_STAMPS_OFFSET + i] != 0u)
            break;
    }
    check(i == NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES,
          "all 0x800 G13 pending_stamps bytes cleared");

    check(ntasi_agx_initdata_clear_pending_stamps(false, g14x, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE) ==
              NTASI_AGX_INITDATA_G14X_V13_5_OK,
          "clear_pending_stamps succeeds on G14X");
    check(g14x[NTASI_AGX_INITDATA_G14X_V13_5_PENDING_STAMPS_OFFSET - 1u] == 0x5au &&
          g14x[NTASI_AGX_INITDATA_G14X_V13_5_PENDING_STAMPS_OFFSET +
               NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES] == 0x5au,
          "G14X surrounding globals bytes stay untouched");
    for (i = 0; i < NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES; i++) {
        if (g14x[NTASI_AGX_INITDATA_G14X_V13_5_PENDING_STAMPS_OFFSET + i] != 0u)
            break;
    }
    check(i == NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES,
          "all 0x800 G14X pending_stamps bytes cleared");

    free(g13);
    free(g14x);
}

int main(void)
{
    test_clear_pending_stamps();
    test_runtime_offsets();
    test_non_g14x_unchanged();
    test_uat_level_info_worked_values();
    test_region_b_worked_values();
    test_region_b_g14x_worked_values();
    test_fault_info_decode();
    test_catalog();
    test_g14x_v13_5_builder();
    test_g14x_v13_5_allocation_plan();
    test_g14x_v13_5_channel_layout();
    test_g13_v13_5_builder();
    test_g13_v13_5_handoff_variant();
    test_t600x_uses_g13_selector();
    test_handoff_stamp_geometry();
    test_handoff_accepts_only_its_own_variant();
    test_handoff_rejects_placeholders_and_tampering();

    if (failures > 0) {
        printf("agx-initdata: %d check(s) FAILED\n", failures);
        return 1;
    }

    printf("agx-initdata: initdata graph layout contract passed\n");
    return 0;
}
