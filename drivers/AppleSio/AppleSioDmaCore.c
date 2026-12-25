/* SPDX-License-Identifier: MIT */
#include "AppleSioDmaCore.h"

#include <string.h>

_Static_assert(sizeof(struct ntasi_sio_shmem_chan_config) == 20u,
               "sio_shmem_chan_config must be 20 bytes");
_Static_assert(sizeof(struct ntasi_sio_coproc_desc) == 48u,
               "sio_coproc_desc must be 48 bytes");
_Static_assert(NTASI_SIO_SHMEM_DESC_OFFSET +
               NTASI_SIO_MAX_DESC_SLOTS * sizeof(struct ntasi_sio_coproc_desc) <= NTASI_SIO_SHMEM_SIZE,
               "64 descriptors must fit inside 4 KiB SIO shmem");

uint64_t ntasi_sio_msg_encode(uint8_t ep, uint8_t tag, uint8_t type,
                              uint8_t param, uint32_t data)
{
    return ((uint64_t)ep) |
           ((uint64_t)(tag & 0x3fu) << 8) |
           ((uint64_t)type << 16) |
           ((uint64_t)param << 24) |
           ((uint64_t)data << 32);
}

void ntasi_sio_msg_decode(uint64_t raw, struct ntasi_sio_msg_fields *out)
{
    if (out == NULL)
        return;
    out->ep    = (uint8_t)(raw & 0xffu);
    out->tag   = (uint8_t)((raw >> 8) & 0x3fu);
    out->type  = (uint8_t)((raw >> 16) & 0xffu);
    out->param = (uint8_t)((raw >> 24) & 0xffu);
    out->data  = (uint32_t)(raw >> 32);
}

uint64_t ntasi_sio_build_start_msg(uint8_t tag)
{
    return ntasi_sio_msg_encode(0u, tag, NTASI_SIO_MSG_START, 0u, 0u);
}

uint64_t ntasi_sio_build_setup_param_msg(uint32_t key, uint32_t value, uint8_t tag)
{
    return ntasi_sio_msg_encode((uint8_t)((key >> 8) & 0xffu),
                                tag,
                                NTASI_SIO_MSG_SETUP,
                                (uint8_t)(key & 0xffu),
                                value);
}

uint64_t ntasi_sio_build_shmem_addr_msg(uint64_t shmem_iova, uint8_t tag)
{
    return ntasi_sio_msg_encode(0u, tag, NTASI_SIO_MSG_SETUP, 1u,
                                (uint32_t)(shmem_iova >> 12));
}

uint64_t ntasi_sio_build_shmem_size_msg(uint32_t shmem_size, uint8_t tag)
{
    return ntasi_sio_msg_encode(0u, tag, NTASI_SIO_MSG_SETUP, 2u, shmem_size);
}

uint64_t ntasi_sio_build_configure_msg(uint8_t chan, uint8_t tag)
{
    return ntasi_sio_msg_encode(chan, tag, NTASI_SIO_MSG_CONFIGURE, 0u, 0u);
}

uint32_t ntasi_sio_desc_wire_slot(uint32_t desc_index)
{
    return desc_index * 4u;
}

uint64_t ntasi_sio_build_issue_msg(uint8_t chan, uint32_t desc_index, uint8_t tag)
{
    return ntasi_sio_msg_encode(chan, tag, NTASI_SIO_MSG_ISSUE, 0u,
                                ntasi_sio_desc_wire_slot(desc_index));
}

uint64_t ntasi_sio_build_terminate_msg(uint8_t chan, uint8_t tag)
{
    return ntasi_sio_msg_encode(chan, tag, NTASI_SIO_MSG_TERMINATE, 0u, 0u);
}

void ntasi_sio_fill_chan_config(struct ntasi_sio_shmem_chan_config *cfg,
                                uint32_t datashape, uint32_t fifo,
                                uint32_t threshold, uint32_t limit)
{
    if (cfg == NULL)
        return;
    cfg->datashape = datashape;
    cfg->timeout   = 0u;
    cfg->fifo      = fifo;
    cfg->threshold = threshold;
    cfg->limit     = limit;
}

void ntasi_sio_fill_coproc_desc(struct ntasi_sio_coproc_desc *desc,
                                uint64_t iova, uint64_t size)
{
    if (desc == NULL)
        return;
    memset(desc, 0, sizeof(*desc));
    desc->flag = 1u;
    desc->iova = iova;
    desc->size = size;
}

bool ntasi_sio_dart_iova_valid(uint64_t iova)
{
    return (iova & ~NTASI_SIO_DART_IOVA_MAX) == 0u;
}

uint32_t ntasi_sio_dart_l0_index(uint64_t iova)
{
    return (uint32_t)((iova >> 36) & 0x3fu);
}

uint32_t ntasi_sio_dart_l1_index(uint64_t iova)
{
    return (uint32_t)((iova >> 25) & 0x7ffu);
}

uint32_t ntasi_sio_dart_l2_index(uint64_t iova)
{
    return (uint32_t)((iova >> 14) & 0x7ffu);
}

uint32_t ntasi_sio_dart_encode_ttbr(uint64_t root_pa)
{
    return (uint32_t)(((root_pa >> 14) << 2) & 0x3ffffffcu) | NTASI_SIO_DART_TTBR_VALID;
}

uint64_t ntasi_sio_dart_encode_table_pte(uint64_t next_table_pa)
{
    return (((next_table_pa >> 14) << 10) & UINT64_C(0x3ffffffc00)) | NTASI_SIO_DART_PTE_VALID;
}

uint64_t ntasi_sio_dart_encode_leaf_pte(uint64_t page_pa)
{
    return (((page_pa >> 14) << 10) & UINT64_C(0x3ffffffc00)) |
           NTASI_SIO_DART_PTE_SP_END_FULL | NTASI_SIO_DART_PTE_VALID;
}
