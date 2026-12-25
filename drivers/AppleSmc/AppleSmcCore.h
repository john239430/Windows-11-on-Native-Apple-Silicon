/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_H
#define NTASI_APPLE_SMC_H

/*
 * Apple SMC (System Management Controller) message/key protocol codec,
 * host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/smc.c, smc.h).
 * SMC rides on RTKit (see ../AppleRtkit): the SMC endpoint speaks a
 * 64-bit command/result message over the RTKit mailbox, plus a
 * shared-memory buffer (handed to the host as the *first* message payload,
 * received in place of a normal result right after SMC_INITIALIZE) for
 * key values that don't fit inline.
 *
 * smc.c's own commit message calls it "a minimal smc client": it constructs
 * exactly two command shapes -- SMC_INITIALIZE (type+id only) and
 * SMC_WRITE_KEY (type+size+key) -- and parses one result shape (RESULT/ID/
 * SIZE/VALUE). This seam models exactly that: the message field pack/unpack,
 * every message-type constant smc.c defines, the 4CC key <-> u32 codec, and
 * the command builders smc.c itself constructs. No MMIO/UEFI/WDK/RTKit
 * transport deps -- see README.md for what is left to the runtime.
 *
 * Field layout, transcribed verbatim from smc.c (m1n1's GENMASK(msb,lsb)
 * convention -- a contiguous bitfield spanning bits lsb..msb inclusive):
 *
 *   #define SMC_MSG_TYPE         GENMASK(7, 0)    (smc.c:18)
 *   #define SMC_MSG_ID           GENMASK(15, 12)  (smc.c:19)
 *   #define SMC_WRITE_KEY_SIZE   GENMASK(23, 16)  (smc.c:21)
 *   #define SMC_WRITE_KEY_KEY    GENMASK(63, 32)  (smc.c:22)
 *   #define SMC_RESULT_RESULT    GENMASK(7, 0)    (smc.c:24)
 *   #define SMC_RESULT_ID        GENMASK(15, 12)  (smc.c:25)
 *   #define SMC_RESULT_SIZE      GENMASK(31, 16)  (smc.c:26)
 *   #define SMC_RESULT_VALUE     GENMASK(63, 32)  (smc.c:27)
 */

#include <stdbool.h>
#include <stdint.h>

/* GENMASK(h,l): contiguous bit field, bits l..h inclusive (m1n1 types.h). */
#define NTASI_SMC_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & \
     (((uint64_t)~0ull) >> (63 - (h))))

/* Message-type constants, smc.c lines 10-16, verbatim. Only INITIALIZE and
 * WRITE_KEY are ever built by smc.c itself -- see the command builders
 * below and README.md for the rest. */
#define NTASI_SMC_READ_KEY         0x10u
#define NTASI_SMC_WRITE_KEY        0x11u
#define NTASI_SMC_GET_KEY_BY_INDEX 0x12u
#define NTASI_SMC_GET_KEY_INFO     0x13u
#define NTASI_SMC_INITIALIZE       0x17u
#define NTASI_SMC_NOTIFICATION     0x18u
#define NTASI_SMC_RW_KEY           0x20u

/* Command-message field layout, smc.c lines 18-22. */
#define NTASI_SMC_MSG_TYPE_MASK        NTASI_SMC_GENMASK(7, 0)
#define NTASI_SMC_MSG_TYPE_SHIFT       0u
#define NTASI_SMC_MSG_ID_MASK          NTASI_SMC_GENMASK(15, 12)
#define NTASI_SMC_MSG_ID_SHIFT         12u
#define NTASI_SMC_WRITE_KEY_SIZE_MASK   NTASI_SMC_GENMASK(23, 16)
#define NTASI_SMC_WRITE_KEY_SIZE_SHIFT  16u
#define NTASI_SMC_WRITE_KEY_WSIZE_MASK  NTASI_SMC_GENMASK(31, 24)
#define NTASI_SMC_WRITE_KEY_WSIZE_SHIFT 24u
#define NTASI_SMC_WRITE_KEY_KEY_MASK    NTASI_SMC_GENMASK(63, 32)
#define NTASI_SMC_WRITE_KEY_KEY_SHIFT   32u

/* Result-message field layout, smc.c lines 24-27. */
#define NTASI_SMC_RESULT_RESULT_MASK  NTASI_SMC_GENMASK(7, 0)
#define NTASI_SMC_RESULT_RESULT_SHIFT 0u
#define NTASI_SMC_RESULT_ID_MASK      NTASI_SMC_GENMASK(15, 12)
#define NTASI_SMC_RESULT_ID_SHIFT     12u
#define NTASI_SMC_RESULT_SIZE_MASK    NTASI_SMC_GENMASK(31, 16)
#define NTASI_SMC_RESULT_SIZE_SHIFT   16u
#define NTASI_SMC_RESULT_VALUE_MASK   NTASI_SMC_GENMASK(63, 32)
#define NTASI_SMC_RESULT_VALUE_SHIFT  32u

/* smc.c line 29: max in-flight commands (also the width of SMC_MSG_ID/
 * SMC_RESULT_ID: 4 bits, ids 0..15). smc.c line 31: the RTKit endpoint
 * number SMC is reached on (a transport fact, not a message field --
 * carried here only for reference/documentation). */
#define NTASI_SMC_NUM_IDS  16u
#define NTASI_SMC_ENDPOINT 0x20u

/* Windows emits a CmResourceTypeDevicePrivate companion after each
 * translated 64-bit ACPI QWordMemory descriptor. Data[0] names the
 * companion resource type and Data[1:2] repeat its physical start. Keep
 * this validation host-testable instead of accepting arbitrary private
 * descriptors in the KMDF-only resource parser. */
#define NTASI_SMC_CM_RESOURCE_TYPE_MEMORY 3u

bool ntasi_smc_resource_private_companion_matches(
    uint32_t resource_type,
    uint32_t physical_low,
    uint32_t physical_high,
    uint64_t expected_physical);

/* -- command id sequencing (smc_cmd, smc.c line 95) ----------------------- */

/* id = (*msgid)++ & (SMC_NUM_IDS - 1);
 * Mirrors smc_cmd()'s `u8 id = smc->msgid++ & 0xF;`: returns the pre-
 * increment counter value masked to the 4-bit id field, then advances
 * *msgid. Wraps 0..15,0..15,... exactly like the upstream free-running
 * counter. */
uint8_t ntasi_smc_next_id(uint32_t *msgid);

/* -- generic message-field accessors --------------------------------------- */

uint8_t ntasi_smc_msg_type(uint64_t msg);
uint8_t ntasi_smc_msg_id(uint64_t msg);

/* message |= FIELD_PREP(SMC_MSG_ID, id);  (smc_cmd, smc.c line 99).
 * ORs the id bits into `msg` without clearing them first, exactly like
 * smc.c -- callers (the builders below) guarantee the id field starts at
 * zero. */
uint64_t ntasi_smc_msg_set_id(uint64_t msg, uint8_t id);

/* -- command builders: only the shapes smc.c itself constructs ------------ */

/*
 * smc_init(): FIELD_PREP(SMC_MSG_TYPE, SMC_INITIALIZE) |
 *             FIELD_PREP(SMC_MSG_ID, smc->msgid++);   (smc.c lines 151-152)
 */
uint64_t ntasi_smc_build_initialize(uint8_t id);

/*
 * smc_write_u32(): FIELD_PREP(SMC_MSG_TYPE, SMC_WRITE_KEY) |
 *                  FIELD_PREP(SMC_WRITE_KEY_SIZE, sizeof(value)) |
 *                  FIELD_PREP(SMC_WRITE_KEY_KEY, key);   (smc.c lines 176-178)
 *
 * Does NOT set the id field -- smc_write_u32() itself doesn't; smc_cmd()
 * ORs the id in afterward via `message |= FIELD_PREP(SMC_MSG_ID, id)`.
 * Chain with ntasi_smc_msg_set_id() to reproduce the exact 64-bit word
 * smc_send() puts on the RTKit mailbox.
 */
uint64_t ntasi_smc_build_write_key(uint32_t key, uint8_t size);
uint64_t ntasi_smc_build_rw_key(uint32_t key, uint8_t wsize, uint8_t rsize);

/* Inverse accessors for the two WRITE_KEY-specific fields, for round-
 * tripping ntasi_smc_build_write_key() in tests. smc.c itself never reads
 * these back (it only builds the outgoing message); both use only the
 * masks smc.c defines. */
uint8_t ntasi_smc_write_key_size(uint64_t msg);
uint32_t ntasi_smc_write_key_key(uint64_t msg);

/* -- result-message field accessors (smc_handle_msg / smc_cmd) ------------ */

uint8_t ntasi_smc_result_code(uint64_t msg);
uint8_t ntasi_smc_result_id(uint64_t msg);
uint16_t ntasi_smc_result_size(uint64_t msg);
uint32_t ntasi_smc_result_value(uint64_t msg);

/* result == SMC_NOTIFICATION check from smc_handle_msg (smc.c line 51). */
bool ntasi_smc_result_is_notification(uint64_t msg);

/* Inverse of the four result accessors above, for constructing synthetic
 * SMC replies in host tests. Not present in smc.c (which only ever parses
 * an incoming result, never builds one) but uses only the RESULT_* masks
 * defined there. */
uint64_t ntasi_smc_build_result(uint8_t result, uint8_t id, uint16_t size, uint32_t value);

/* -- read-side command builders -------------------------------------------- */

/*
 * smc.c never builds READ_KEY / GET_KEY_BY_INDEX / GET_KEY_INFO, so their
 * field layouts are pinned against the m1n1 project's own Python reference
 * for this endpoint (proxyclient/m1n1/fw/smc.py) and cross-checked against
 * the Linux client (drivers/mfd/macsmc.c, linux-asahi commit
 * 030248d39b401c94695c9f7df2fed630d35120cd):
 *
 *   SMCReadKey:       TYPE = 0x10, SIZE = bits[23:16], KEY = bits[63:32]
 *                     (fw/smc.py class SMCReadKey; macsmc.c:146-148 packs
 *                     the same message via SMC_SIZE/SMC_DATA)
 *   SMCGetKeyByIndex: TYPE = 0x12, INDEX = bits[63:32]
 *                     (fw/smc.py class SMCGetKeyByIndex; macsmc.c:202)
 *   SMCGetKeyInfo:    TYPE = 0x13, KEY = bits[63:32]
 *                     (fw/smc.py class SMCGetKeyInfo; macsmc.c:214)
 *
 * None of these set the id field; chain ntasi_smc_msg_set_id() exactly like
 * the WRITE_KEY builder.
 */
uint64_t ntasi_smc_build_read_key(uint32_t key, uint8_t size);
uint64_t ntasi_smc_build_get_key_by_index(uint32_t index);
uint64_t ntasi_smc_build_get_key_info(uint32_t key);

/*
 * GET_KEY_BY_INDEX returns the key in the result VALUE field byte-swapped
 * relative to the KEY command encoding: fw/smc.py decodes it with
 * `ret.VALUE.to_bytes(4, byteorder="little")` and macsmc.c:204 applies
 * `swab32()`. This helper converts the result VALUE back into the same
 * big-endian u32 encoding ntasi_smc_key_encode() produces.
 */
uint32_t ntasi_smc_key_by_index_result_key(uint64_t result_msg);

/*
 * GET_KEY_INFO deposits 6 bytes in the SMC shared-memory buffer:
 * byte 0 = value size, bytes 1..4 = big-endian 4CC type code, byte 5 =
 * flags (fw/smc.py get_key_info: struct.unpack("B4sB"); macsmc.c:216-219).
 */
struct ntasi_smc_key_info {
    uint8_t size;
    uint32_t type_code; /* same big-endian u32 encoding as the key codec */
    uint8_t flags;
};

void ntasi_smc_key_info_parse(const uint8_t raw[6], struct ntasi_smc_key_info *info);

/* -- 4-character-code key codec -------------------------------------------- */

/*
 * u32 <-> 4-char ASCII SMC key, big-endian: key[0] is the most significant
 * byte (bits[31:24]) of the encoded u32, matching the SMC_WRITE_KEY_KEY /
 * bits[63:32] field smc.c packs a raw key into.
 *
 * smc.c never performs this ASCII<->u32 conversion in C: smc_write_u32()
 * takes an already-encoded u32 `key`, and its one caller (dcp.c) passes a
 * raw device-tree GPIO property value, not a literal 4-character string.
 * The byte order here is confirmed from the m1n1 project's own Python
 * reference implementation for the identical bits[63:32] KEY field defined
 * in smc.c (proxyclient/m1n1/fw/smc.py: SMCWriteKey.KEY = 63,32; encode is
 * `int.from_bytes(key.encode("ascii"), byteorder="big")`). See README.md.
 *
 * `key` need not be NUL-terminated (only 4 bytes are read); `out` receives
 * exactly 4 bytes (no NUL is written).
 */
uint32_t ntasi_smc_key_encode(const char key[4]);
void ntasi_smc_key_decode(uint32_t key, char out[4]);

#endif
