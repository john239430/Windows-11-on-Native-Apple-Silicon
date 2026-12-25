/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SIO_DMA_CORE_H
#define NTASI_APPLE_SIO_DMA_CORE_H

/*
 * Apple SIO coprocessor DMA wire protocol & T8110 3-level 42-bit DART helpers.
 *
 * Matches Linux drivers/dma/apple-sio.c (SPDX: GPL-2.0-only OR MIT) and
 * Glass AppleDartT8110DomainCore.h (MIT) for the T8110 3-level DART format:
 *   - RTKit application endpoint 0x20 (EP_SIO)
 *   - 64-bit SIO message layout:
 *       bits [ 7: 0] = sio_ep (channel number or param high byte)
 *       bits [13: 8] = tag (1..15; 0 reserved)
 *       bits [23:16] = type (START=2, SETUP=3, CONFIGURE=5, ISSUE=6, TERMINATE=8,
 *                            ACK=0x65, NACK=0x66, STARTED=0x67, REPORT=0x68)
 *       bits [31:24] = param (SETUP param low byte)
 *       bits [63:32] = data (u32 payload)
 *   - 4 KiB shared memory:
 *       +0x00 (20 B): struct ntasi_sio_shmem_chan_config
 *       +0x38 (56 B): array of 64 x 48-byte struct ntasi_sio_coproc_desc
 *       descriptor slot sent in MSG_ISSUE data = desc_index * 4
 *   - T8110 3-level 42-bit DART (TCR = TRANSLATE_ENABLE | FOUR_LEVEL = 0x9):
 *       L0[41:36] (64 entries) -> L1[35:25] (2048 entries) -> L2[24:14] (2048 entries)
 *
 * Pure C11, host-testable, zero WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_SIO_RTKIT_EP          0x20u

#define NTASI_SIO_MSG_START         0x02u
#define NTASI_SIO_MSG_SETUP         0x03u
#define NTASI_SIO_MSG_CONFIGURE     0x05u
#define NTASI_SIO_MSG_ISSUE         0x06u
#define NTASI_SIO_MSG_TERMINATE     0x08u
#define NTASI_SIO_MSG_ACK           0x65u
#define NTASI_SIO_MSG_NACK          0x66u
#define NTASI_SIO_MSG_STARTED       0x67u
#define NTASI_SIO_MSG_REPORT        0x68u

#define NTASI_SIO_SHMEM_SIZE        0x1000u
#define NTASI_SIO_SHMEM_DESC_OFFSET 56u
#define NTASI_SIO_MAX_DESC_SLOTS    64u
#define NTASI_SIO_MAX_INFLIGHT      4u
#define NTASI_SIO_NTAGS             16u
#define NTASI_SIO_MAX_CHANNELS      0x80u

#define NTASI_SIO_DATASHAPE_1B      0u
#define NTASI_SIO_DATASHAPE_2B      1u
#define NTASI_SIO_DATASHAPE_4B      2u

/* T8110 3-level 42-bit DART constants (shared dart-sio SID 0). */
#define NTASI_SIO_DART_PAGE_SHIFT        14u
#define NTASI_SIO_DART_PAGE_SIZE         (UINT64_C(1) << NTASI_SIO_DART_PAGE_SHIFT)
#define NTASI_SIO_DART_IOVA_MAX          ((UINT64_C(1) << 42) - UINT64_C(1))
#define NTASI_SIO_DART_TCR_TXEN          UINT32_C(0x00000001)
#define NTASI_SIO_DART_TCR_FOUR_LEVEL    UINT32_C(0x00000008)
#define NTASI_SIO_DART_TCR_42BIT_TXEN    (NTASI_SIO_DART_TCR_TXEN | NTASI_SIO_DART_TCR_FOUR_LEVEL)
#define NTASI_SIO_DART_TTBR_VALID        UINT32_C(0x00000001)
#define NTASI_SIO_DART_PTE_VALID         UINT64_C(1)
#define NTASI_SIO_DART_PTE_SP_END_FULL   (UINT64_C(0xfff) << 40)

struct ntasi_sio_msg_fields {
    uint8_t  ep;
    uint8_t  tag;
    uint8_t  type;
    uint8_t  param;
    uint32_t data;
};

#pragma pack(push, 1)
struct ntasi_sio_shmem_chan_config {
    uint32_t datashape;
    uint32_t timeout;
    uint32_t fifo;
    uint32_t threshold;
    uint32_t limit;
};

struct ntasi_sio_coproc_desc {
    uint32_t pad1;
    uint32_t flag;
    uint64_t unk;
    uint64_t iova;
    uint64_t size;
    uint64_t pad2;
    uint64_t pad3;
};
#pragma pack(pop)

uint64_t ntasi_sio_msg_encode(uint8_t ep, uint8_t tag, uint8_t type,
                              uint8_t param, uint32_t data);
void ntasi_sio_msg_decode(uint64_t raw, struct ntasi_sio_msg_fields *out);

uint64_t ntasi_sio_build_start_msg(uint8_t tag);
uint64_t ntasi_sio_build_setup_param_msg(uint32_t key, uint32_t value, uint8_t tag);
uint64_t ntasi_sio_build_shmem_addr_msg(uint64_t shmem_iova, uint8_t tag);
uint64_t ntasi_sio_build_shmem_size_msg(uint32_t shmem_size, uint8_t tag);
uint64_t ntasi_sio_build_configure_msg(uint8_t chan, uint8_t tag);
uint64_t ntasi_sio_build_issue_msg(uint8_t chan, uint32_t desc_index, uint8_t tag);
uint64_t ntasi_sio_build_terminate_msg(uint8_t chan, uint8_t tag);

uint32_t ntasi_sio_desc_wire_slot(uint32_t desc_index);
void ntasi_sio_fill_chan_config(struct ntasi_sio_shmem_chan_config *cfg,
                                uint32_t datashape, uint32_t fifo,
                                uint32_t threshold, uint32_t limit);
void ntasi_sio_fill_coproc_desc(struct ntasi_sio_coproc_desc *desc,
                                uint64_t iova, uint64_t size);

/* 3-level 42-bit T8110 DART index & entry encoders */
bool ntasi_sio_dart_iova_valid(uint64_t iova);
uint32_t ntasi_sio_dart_l0_index(uint64_t iova);
uint32_t ntasi_sio_dart_l1_index(uint64_t iova);
uint32_t ntasi_sio_dart_l2_index(uint64_t iova);
uint32_t ntasi_sio_dart_encode_ttbr(uint64_t root_pa);
uint64_t ntasi_sio_dart_encode_table_pte(uint64_t next_table_pa);
uint64_t ntasi_sio_dart_encode_leaf_pte(uint64_t page_pa);

#endif
