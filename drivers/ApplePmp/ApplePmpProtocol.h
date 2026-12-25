/* SPDX-License-Identifier: MIT */
#ifndef APPLE_PMP_PROTOCOL_H_
#define APPLE_PMP_PROTOCOL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ApplePmpDart.h"
#include "ApplePmpHandoff.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

#define APPLE_PMP_APP_ENDPOINT         0x20u
#define APPLE_PMP_MAX_IOREG_ENTRIES    2048u
#define APPLE_PMP_MALLOC_SIZE_MAX      0x00FFFFFFu
#define APPLE_PMP_MALLOC_LIVE_MAX      64u
#define APPLE_PMP_MALLOC_TOTAL_MAX     (4u * UINT64_C(0x00FFFFFF))
#define APPLE_PMP_PIO_VM_BASE          UINT64_C(0xC0000000)
#define APPLE_PMP_PIO_STRIDE           UINT64_C(0x01000000)
#define APPLE_PMP_IOVA_TABLE_ENTRIES   170u

enum apple_pmp_agx_mode {
    APPLE_PMP_AGX_NONE = 0,
    APPLE_PMP_AGX_T600X_PTD_VOTE,
    APPLE_PMP_AGX_T602X_RTKIT_VOTE,
    APPLE_PMP_AGX_T6030_RTKIT_AND_PTD,
    APPLE_PMP_AGX_T6031_PTD_EDGE,
    APPLE_PMP_AGX_GENERIC_PTD,
};

/*
 * Immutable per-SoC PMP contract table (exact Linux pmp.rs / pmp-report.c matrix
 * covering M1..M5/M6, with safe dynamic fallback for future M-series SoCs).
 */
struct apple_pmp_soc_profile {
    uint32_t chip_id;
    const char *name;
    bool     pmp_v1;
    uint32_t dma_bits;            /* 32, 36, or 42 */
    bool     check_uuid;
    bool     ep7_coreanalytics;   /* Enable RTKit EP 7 (CoreAnalytics) */
    bool     self_ack_start;      /* Wait up to 20 ms for FW self-ACK before INIT */
    bool     confirm_ioreg_len;   /* UPDATE_IOREG returns len (T8112/T6030/T6031/T8132) */
    bool     register_ack_index;  /* false on T6030/T6031 (index field = 0) */
    bool     use_pio_table;       /* true on T6000/T6001/T6002 */
    bool     running_any;         /* T8132/T6041/T8142/T6050/T8152: status != 0 means running */
    bool     floor_enable;        /* Enable CPU/GPU SOC-DEV-DVFS memory floor governor */
    bool     floor_all_clients;   /* Write EACC + PACC0 (+ PACC1) vs PACC0 only */
    bool     floor_ordered_slots; /* Claim soc-device-ps-group bits (T602x, T6031) */
    bool     floor_confirm;       /* Confirm DVFS-STATE[0] nibbles within 1000 ms */
    uint8_t  floor_class21;       /* SOC/fabric floor level (0..15) */
    uint8_t  floor_class25;       /* DCS/DRAM floor level (0..15) */
    uint8_t  fast_die_lanes;      /* 0, 2, or 3 */
    bool     fast_die_wide;       /* true => 64-bit readq, false => 32-bit readl */
    enum apple_pmp_agx_mode agx_mode;
};

struct apple_pmp_ioreg_entry {
    uint32_t fw_id;
    uint32_t len;
};

struct apple_pmp_protocol {
    const struct apple_pmp_soc_profile *profile;
    const AURA_PMP_HANDOFF_HEADER      *handoff;
    const void                         *handoff_blob;
    struct apple_pmp_dart              *dart;
    struct ntasi_rtkit_runtime         *rtkit;

    /* PMPv2 EP 0x20 RPC state */
    bool     iova_table_sent;
    bool     pio_mapped;
    uint64_t iova_table_dva;
    uint64_t value_buf_dva;
    bool     has_value_buf;

    uint32_t rpc_count;
    uint32_t pmp_malloc_live;
    uint64_t pmp_malloc_bytes;

    struct apple_pmp_ioreg_entry ioregs[APPLE_PMP_MAX_IOREG_ENTRIES];
    uint32_t ioreg_count;
    uint32_t ioreg_total_seen;
    uint32_t ioreg_matched_prop;
    uint32_t ioreg_miss_count;
    uint32_t ioreg_oversized_count;
    uint32_t ioreg_overflow;
    uint32_t update_ioreg_count;
    uint32_t update_ioreg_nonzero;
    char     ioreg_misses[8][49];

    /* PMPv1 (T8103) state */
    bool     v1_ready;
    void    *v1_shmem_va;
    uint64_t v1_shmem_dva;

    /* EP 0x20 serialized device-power command state */
    bool     pwr_cmd_failed;
    bool     pwr_cmd_in_flight;
    uint8_t  pwr_cmd_expect;
    bool     pwr_cmd_got_reply;
    int32_t  last_error;
};

const struct apple_pmp_soc_profile *apple_pmp_lookup_profile(uint32_t chip_id);

void apple_pmp_protocol_init(struct apple_pmp_protocol *proto,
                             const struct apple_pmp_soc_profile *profile,
                             const AURA_PMP_HANDOFF_HEADER *handoff,
                             const void *handoff_blob,
                             struct apple_pmp_dart *dart,
                             struct ntasi_rtkit_runtime *rtkit);

/* Dispatch a single inbound EP 0x20 message (RPC or power-command reply). */
int apple_pmp_protocol_handle_ep20(struct apple_pmp_protocol *proto, uint64_t msg);

/* Send a serialized EP 0x20 device-power command (cmd 0x0e/0x0f, dev 0..15, en 0/1)
 * and synchronously poll RTKit for its reply (handling interleaved RPCs safely). */
int apple_pmp_protocol_set_device_power(struct apple_pmp_protocol *proto,
                                        uint8_t cmd,
                                        uint8_t dev_id,
                                        bool enable,
                                        uint32_t max_polls,
                                        void (*delay_us)(void *ctx, uint32_t us),
                                        void *delay_ctx);

#endif /* APPLE_PMP_PROTOCOL_H_ */
