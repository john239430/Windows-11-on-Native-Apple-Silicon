/* SPDX-License-Identifier: MIT */
#include "AppleSmcCore.h"

bool ntasi_smc_resource_private_companion_matches(
    uint32_t resource_type,
    uint32_t physical_low,
    uint32_t physical_high,
    uint64_t expected_physical)
{
    uint64_t physical = (uint64_t)physical_low | ((uint64_t)physical_high << 32);

    return resource_type == NTASI_SMC_CM_RESOURCE_TYPE_MEMORY &&
           physical == expected_physical;
}

uint8_t ntasi_smc_next_id(uint32_t *msgid)
{
    uint8_t id = (uint8_t)(*msgid & (NTASI_SMC_NUM_IDS - 1));
    *msgid += 1;
    return id;
}

uint8_t ntasi_smc_msg_type(uint64_t msg)
{
    return (uint8_t)((msg & NTASI_SMC_MSG_TYPE_MASK) >> NTASI_SMC_MSG_TYPE_SHIFT);
}

uint8_t ntasi_smc_msg_id(uint64_t msg)
{
    return (uint8_t)((msg & NTASI_SMC_MSG_ID_MASK) >> NTASI_SMC_MSG_ID_SHIFT);
}

uint64_t ntasi_smc_msg_set_id(uint64_t msg, uint8_t id)
{
    uint64_t field = ((uint64_t)id << NTASI_SMC_MSG_ID_SHIFT) & NTASI_SMC_MSG_ID_MASK;
    return msg | field;
}

uint64_t ntasi_smc_build_initialize(uint8_t id)
{
    uint64_t msg =
        ((uint64_t)NTASI_SMC_INITIALIZE << NTASI_SMC_MSG_TYPE_SHIFT) & NTASI_SMC_MSG_TYPE_MASK;
    return ntasi_smc_msg_set_id(msg, id);
}

uint64_t ntasi_smc_build_write_key(uint32_t key, uint8_t size)
{
    uint64_t msg =
        ((uint64_t)NTASI_SMC_WRITE_KEY << NTASI_SMC_MSG_TYPE_SHIFT) & NTASI_SMC_MSG_TYPE_MASK;
    msg |= ((uint64_t)size << NTASI_SMC_WRITE_KEY_SIZE_SHIFT) & NTASI_SMC_WRITE_KEY_SIZE_MASK;
    msg |= ((uint64_t)key << NTASI_SMC_WRITE_KEY_KEY_SHIFT) & NTASI_SMC_WRITE_KEY_KEY_MASK;
    return msg;
}

uint64_t ntasi_smc_build_rw_key(uint32_t key, uint8_t wsize, uint8_t rsize)
{
    uint64_t msg =
        ((uint64_t)NTASI_SMC_RW_KEY << NTASI_SMC_MSG_TYPE_SHIFT) & NTASI_SMC_MSG_TYPE_MASK;
    msg |= ((uint64_t)rsize << NTASI_SMC_WRITE_KEY_SIZE_SHIFT) & NTASI_SMC_WRITE_KEY_SIZE_MASK;
    msg |= ((uint64_t)wsize << NTASI_SMC_WRITE_KEY_WSIZE_SHIFT) & NTASI_SMC_WRITE_KEY_WSIZE_MASK;
    msg |= ((uint64_t)key << NTASI_SMC_WRITE_KEY_KEY_SHIFT) & NTASI_SMC_WRITE_KEY_KEY_MASK;
    return msg;
}

uint8_t ntasi_smc_write_key_size(uint64_t msg)
{
    return (uint8_t)((msg & NTASI_SMC_WRITE_KEY_SIZE_MASK) >> NTASI_SMC_WRITE_KEY_SIZE_SHIFT);
}

uint32_t ntasi_smc_write_key_key(uint64_t msg)
{
    return (uint32_t)((msg & NTASI_SMC_WRITE_KEY_KEY_MASK) >> NTASI_SMC_WRITE_KEY_KEY_SHIFT);
}

uint8_t ntasi_smc_result_code(uint64_t msg)
{
    return (uint8_t)((msg & NTASI_SMC_RESULT_RESULT_MASK) >> NTASI_SMC_RESULT_RESULT_SHIFT);
}

uint8_t ntasi_smc_result_id(uint64_t msg)
{
    return (uint8_t)((msg & NTASI_SMC_RESULT_ID_MASK) >> NTASI_SMC_RESULT_ID_SHIFT);
}

uint16_t ntasi_smc_result_size(uint64_t msg)
{
    return (uint16_t)((msg & NTASI_SMC_RESULT_SIZE_MASK) >> NTASI_SMC_RESULT_SIZE_SHIFT);
}

uint32_t ntasi_smc_result_value(uint64_t msg)
{
    return (uint32_t)((msg & NTASI_SMC_RESULT_VALUE_MASK) >> NTASI_SMC_RESULT_VALUE_SHIFT);
}

bool ntasi_smc_result_is_notification(uint64_t msg)
{
    return ntasi_smc_result_code(msg) == NTASI_SMC_NOTIFICATION;
}

uint64_t ntasi_smc_build_result(uint8_t result, uint8_t id, uint16_t size, uint32_t value)
{
    uint64_t msg =
        ((uint64_t)result << NTASI_SMC_RESULT_RESULT_SHIFT) & NTASI_SMC_RESULT_RESULT_MASK;
    msg |= ((uint64_t)id << NTASI_SMC_RESULT_ID_SHIFT) & NTASI_SMC_RESULT_ID_MASK;
    msg |= ((uint64_t)size << NTASI_SMC_RESULT_SIZE_SHIFT) & NTASI_SMC_RESULT_SIZE_MASK;
    msg |= ((uint64_t)value << NTASI_SMC_RESULT_VALUE_SHIFT) & NTASI_SMC_RESULT_VALUE_MASK;
    return msg;
}

uint64_t ntasi_smc_build_read_key(uint32_t key, uint8_t size)
{
    uint64_t msg =
        ((uint64_t)NTASI_SMC_READ_KEY << NTASI_SMC_MSG_TYPE_SHIFT) & NTASI_SMC_MSG_TYPE_MASK;
    msg |= ((uint64_t)size << NTASI_SMC_WRITE_KEY_SIZE_SHIFT) & NTASI_SMC_WRITE_KEY_SIZE_MASK;
    msg |= ((uint64_t)key << NTASI_SMC_WRITE_KEY_KEY_SHIFT) & NTASI_SMC_WRITE_KEY_KEY_MASK;
    return msg;
}

uint64_t ntasi_smc_build_get_key_by_index(uint32_t index)
{
    uint64_t msg = ((uint64_t)NTASI_SMC_GET_KEY_BY_INDEX << NTASI_SMC_MSG_TYPE_SHIFT) &
                   NTASI_SMC_MSG_TYPE_MASK;
    msg |= ((uint64_t)index << NTASI_SMC_WRITE_KEY_KEY_SHIFT) & NTASI_SMC_WRITE_KEY_KEY_MASK;
    return msg;
}

uint64_t ntasi_smc_build_get_key_info(uint32_t key)
{
    uint64_t msg = ((uint64_t)NTASI_SMC_GET_KEY_INFO << NTASI_SMC_MSG_TYPE_SHIFT) &
                   NTASI_SMC_MSG_TYPE_MASK;
    msg |= ((uint64_t)key << NTASI_SMC_WRITE_KEY_KEY_SHIFT) & NTASI_SMC_WRITE_KEY_KEY_MASK;
    return msg;
}

uint32_t ntasi_smc_key_by_index_result_key(uint64_t result_msg)
{
    uint32_t value = ntasi_smc_result_value(result_msg);

    /* fw/smc.py: VALUE.to_bytes(4, "little") is the ASCII key;
     * macsmc.c:204: *key = swab32(*key). Both are the same byte swap. */
    return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8) |
           ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
}

void ntasi_smc_key_info_parse(const uint8_t raw[6], struct ntasi_smc_key_info *info)
{
    info->size = raw[0];
    info->type_code = ((uint32_t)raw[1] << 24) | ((uint32_t)raw[2] << 16) |
                      ((uint32_t)raw[3] << 8) | (uint32_t)raw[4];
    info->flags = raw[5];
}

uint32_t ntasi_smc_key_encode(const char key[4])
{
    return ((uint32_t)(unsigned char)key[0] << 24) | ((uint32_t)(unsigned char)key[1] << 16) |
           ((uint32_t)(unsigned char)key[2] << 8) | (uint32_t)(unsigned char)key[3];
}

void ntasi_smc_key_decode(uint32_t key, char out[4])
{
    out[0] = (char)((key >> 24) & 0xFFu);
    out[1] = (char)((key >> 16) & 0xFFu);
    out[2] = (char)((key >> 8) & 0xFFu);
    out[3] = (char)(key & 0xFFu);
}
