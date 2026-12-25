/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_IPC_CORE_H
#define NTASI_APPLE_ISP_IPC_CORE_H

/*
 * Apple ISP IPC layer: the runtime-discovered channel table, the 64-byte
 * message ring, and the buffer-exchange list.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * at Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd
 * (isp-fw.c isp_fill_channel_info(), isp-ipc.c, isp-v4l2.c ipc_bt_handle()).
 * Only the wire layout -- structure offsets, channel names, flag values -- is
 * reproduced; the implementation here is this project's own.  See LICENSES.md.
 *
 * ==========================================================================
 * WHY THIS IS THE BESPOKE PART
 * ==========================================================================
 * Every other Apple coprocessor in this repo has a *fixed* endpoint map that
 * the host compiles in.  The ISP does not.  Its firmware allocates its own
 * channels out of the shared IPC surface at boot and then hands the host a
 * table describing them.  The host discovers everything -- how many channels
 * exist, what each is called, which direction it runs, how deep its ring is,
 * and where in IOVA space its ring lives -- by *reading that table and matching
 * on the channel's name string*.
 *
 * Concretely, the handshake is:
 *
 *   stage 2 ends -> GPIO_0 = low 32 bits of the table IOVA
 *                   GPIO_1 = high 32 bits of the table IOVA
 *   host reads N = the channel count it latched from GPIO_0 in stage 2
 *   host translates the table IOVA into its own mapping of the IPC surface
 *   host parses N records of exactly 0x100 bytes
 *   host looks up seven names case-insensitively:
 *       TERMINAL  IO  DEBUG  BUF_H2T  BUF_T2H  SHAREDMALLOC  IO_T2H
 *   any missing name is fatal
 *
 * The table lives in firmware-writable shared memory, so every field is
 * untrusted input.  ntasi_isp_channel_table_parse() therefore validates each
 * record against the surface bounds before the driver ever dereferences a ring
 * pointer -- a hostile or corrupted `iova` here would otherwise be a
 * kernel-mode out-of-bounds write.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- message ring (isp-drv.h:22, :57-67) -------------------------------- */

#define NTASI_ISP_IPC_MESSAGE_SIZE 64u
#define NTASI_ISP_IPC_MESSAGE_ARGS 8u

/*
 * arg0's low nibble carries the handshake flags.  ACK (0x1) is the generic
 * "this slot is consumed" marker; TERMINAL_ACK (0x3) is what the TERMINAL
 * channel uses, and isp-ipc.c:130-134 accepts either as "nothing to do".
 */
#define NTASI_ISP_IPC_FLAG_ACK          0x1u
#define NTASI_ISP_IPC_FLAG_TERMINAL_ACK 0x3u
#define NTASI_ISP_IPC_FLAG_MASK         0xfu

/* isp-ipc.h:9-11 */
#define NTASI_ISP_IPC_CHAN_TYPE_COMMAND 0u /* host -> firmware */
#define NTASI_ISP_IPC_CHAN_TYPE_REPLY   1u
#define NTASI_ISP_IPC_CHAN_TYPE_REPORT  2u /* firmware -> host */

struct ntasi_isp_message {
    uint64_t arg[NTASI_ISP_IPC_MESSAGE_ARGS];
};

/* -- the 0x100-byte channel descriptor (isp-fw.c:140-149) --------------- *
 *
 * VERIFIED offsets, derived by laying out the __packed struct rather than by
 * trusting its field names (this repo has been bitten by name-vs-offset drift
 * before -- see the source-level contract "Verify struct offsets, not headers"):
 *
 *   0x00  char name[64]
 *   0x40  u32  type
 *   0x44  u32  src        (doorbell bit index)
 *   0x48  u32  num        (ring depth in messages)
 *   0x4c  u32  pad
 *   0x50  u64  iova       (ring base, inside the IPC surface)
 *   0x58  u32  padding[0x2a]
 *   0x100 end
 */
#define NTASI_ISP_CHAN_DESC_SIZE        0x100u
#define NTASI_ISP_CHAN_DESC_NAME_OFFSET 0x00u
#define NTASI_ISP_CHAN_DESC_NAME_SIZE   64u
#define NTASI_ISP_CHAN_DESC_TYPE_OFFSET 0x40u
#define NTASI_ISP_CHAN_DESC_SRC_OFFSET  0x44u
#define NTASI_ISP_CHAN_DESC_NUM_OFFSET  0x48u
#define NTASI_ISP_CHAN_DESC_IOVA_OFFSET 0x50u

/*
 * isp-drv.h:21 sets ISP_MAX_CHANNELS 6, but that constant counts *camera*
 * channels, not IPC channels; isp->ipc_chans is allocated from the
 * firmware-reported count with no ceiling at all.  We impose one: the firmware
 * reports 7 on every machine Asahi has seen (isp-fw.c:382 warns otherwise), and
 * an unbounded count out of shared memory is an allocation primitive we are not
 * going to hand the firmware.
 */
#define NTASI_ISP_IPC_MAX_CHANNELS      16u
#define NTASI_ISP_IPC_EXPECTED_CHANNELS 7u

/*
 * The seven channels the driver requires by name.  isp-fw.c:528-540 looks each
 * one up with strcasecmp and fails the whole boot if any is missing.
 */
enum ntasi_isp_chan_role {
    NTASI_ISP_CHAN_TERMINAL = 0, /* firmware log strings */
    NTASI_ISP_CHAN_IO,           /* the CISP command channel */
    NTASI_ISP_CHAN_DEBUG,
    NTASI_ISP_CHAN_BUF_H2T,      /* host submits buffers */
    NTASI_ISP_CHAN_BUF_T2H,      /* firmware returns buffers */
    NTASI_ISP_CHAN_SHAREDMALLOC, /* firmware asks the host to allocate */
    NTASI_ISP_CHAN_IO_T2H,
    NTASI_ISP_CHAN_ROLE_COUNT
};

/* Canonical name for a role, or NULL. */
const char *ntasi_isp_chan_role_name(enum ntasi_isp_chan_role role);

/*
 * Match a descriptor name against the seven roles, case-insensitively and
 * ASCII-only (the reference uses strcasecmp; a locale-sensitive comparison here
 * would be a bug waiting for a Turkish-locale kernel).  Returns
 * NTASI_ISP_CHAN_ROLE_COUNT when nothing matches, which is not an error --
 * unknown channels are simply not wired to a handler.
 */
enum ntasi_isp_chan_role ntasi_isp_chan_role_from_name(const char *name);

struct ntasi_isp_channel {
    char     name[NTASI_ISP_CHAN_DESC_NAME_SIZE + 1u];
    uint32_t type;
    uint32_t src;
    uint32_t num;      /* ring depth, in messages */
    uint32_t doorbell; /* 1u << src */
    uint64_t iova;     /* ring base */
    uint64_t size;     /* num * NTASI_ISP_IPC_MESSAGE_SIZE */
    uint64_t offset;   /* iova - surface_iova: where the ring is in our mapping */
    uint32_t cursor;
    enum ntasi_isp_chan_role role;
};

struct ntasi_isp_channel_table {
    struct ntasi_isp_channel channels[NTASI_ISP_IPC_MAX_CHANNELS];
    uint32_t count;
    /* Index into channels[] for each role, or NTASI_ISP_IPC_MAX_CHANNELS. */
    uint32_t role_index[NTASI_ISP_CHAN_ROLE_COUNT];
};

enum ntasi_isp_ipc_status {
    NTASI_ISP_IPC_OK = 0,
    NTASI_ISP_IPC_ERR_ARGUMENT = -100,
    NTASI_ISP_IPC_ERR_COUNT = -101,       /* 0, or above the ceiling */
    NTASI_ISP_IPC_ERR_TRUNCATED = -102,   /* table shorter than count records */
    NTASI_ISP_IPC_ERR_CHAN_TYPE = -103,
    NTASI_ISP_IPC_ERR_CHAN_DEPTH = -104,  /* num == 0, or ring too large */
    NTASI_ISP_IPC_ERR_CHAN_BOUNDS = -105, /* ring outside the IPC surface */
    NTASI_ISP_IPC_ERR_CHAN_NAME = -106,   /* empty or unterminated */
    NTASI_ISP_IPC_ERR_CHAN_SRC = -107,    /* src >= 32: doorbell would overflow */
    NTASI_ISP_IPC_ERR_DUPLICATE = -108,   /* two channels claim one role */
    NTASI_ISP_IPC_ERR_MISSING = -109,     /* a required role is absent */
    NTASI_ISP_IPC_ERR_OVERLAP = -110      /* two rings overlap */
};

/*
 * Bounds-checked IOVA -> surface-offset translation; this is
 * apple_isp_translate()'s contract (isp-fw.c:86-113) with the pointer
 * arithmetic left to the caller.  Rejects zero-length, wrapping and
 * out-of-surface requests.  On success *offset is iova - surface_iova.
 */
bool ntasi_isp_ipc_translate(uint64_t iova, uint64_t size, uint64_t surface_iova,
                             uint64_t surface_size, uint64_t *offset);

/*
 * Parse one 0x100-byte descriptor.  `raw` must have at least
 * NTASI_ISP_CHAN_DESC_SIZE bytes.  Validates everything that a corrupted or
 * hostile firmware table could get wrong before the caller derives a pointer
 * from it.
 */
int ntasi_isp_chan_desc_parse(const uint8_t *raw, uint64_t surface_iova,
                              uint64_t surface_size,
                              struct ntasi_isp_channel *out);

/*
 * Parse the whole table and resolve the seven required roles.
 *
 * `count` is the value the firmware reported in GPIO_0 during stage 2 -- it is
 * NOT derived from raw_len, because the firmware is the only source for it.
 * raw_len is what the caller actually has mapped, and a table that claims more
 * records than that is rejected rather than read past.
 */
int ntasi_isp_channel_table_parse(const uint8_t *raw, size_t raw_len,
                                  uint32_t count, uint64_t surface_iova,
                                  uint64_t surface_size,
                                  struct ntasi_isp_channel_table *out);

/* Convenience: the resolved channel for a role, or NULL. */
const struct ntasi_isp_channel *
ntasi_isp_channel_for_role(const struct ntasi_isp_channel_table *table,
                           enum ntasi_isp_chan_role role);

/* 1u << src.  Split out because src is firmware-supplied and must be bounded. */
uint32_t ntasi_isp_channel_doorbell(uint32_t src);

/* Byte offset of message `index` within a channel ring. */
uint64_t ntasi_isp_channel_message_offset(const struct ntasi_isp_channel *chan,
                                          uint32_t index);

/* isp-ipc.c:98-105: wrap at num - 1, not at num. */
uint32_t ntasi_isp_channel_next_cursor(uint32_t cursor, uint32_t num);

/* -- message encode/decode ---------------------------------------------- */

void ntasi_isp_message_decode(const uint8_t *raw, struct ntasi_isp_message *msg);

/*
 * Encode args 1..7 only.  arg0 is written separately and LAST, because arg0 is
 * what marks a slot valid to the firmware (isp-ipc.c:77-89).  Splitting the two
 * halves is not an optimisation; writing arg0 first is a live race.
 */
void ntasi_isp_message_encode_tail(uint8_t *raw, const struct ntasi_isp_message *msg);
void ntasi_isp_message_encode_arg0(uint8_t *raw, uint64_t arg0);

/* isp-ipc.c:128-135 */
bool ntasi_isp_message_rx_done(uint64_t arg0);
/* isp-ipc.c:158-168: the reply is the request with the ACK bit set. */
bool ntasi_isp_message_tx_acked(uint64_t req_arg0, uint64_t rsp_arg0);

/* -- SHAREDMALLOC (isp-ipc.c:224-275) ----------------------------------- *
 *
 * The firmware asks the host to allocate memory at runtime and hand back an
 * IOVA.  arg0 == 0 is an allocation request of arg1 bytes with a FourCC type in
 * arg2; anything else is a free request that the reference driver deliberately
 * ignores, because "the fw continues to access the surface after" -- freeing on
 * request is a use-after-free.  We keep that behaviour and say so out loud.
 */
#define NTASI_ISP_SM_SURFACE_TYPE_LOG  0x004c4f47u /* "LOG"  */
#define NTASI_ISP_SM_SURFACE_TYPE_MISC 0x4d495343u /* "MISC" */
/*
 * The buffer-return surface is identified only by being a 0xc000-byte MISC
 * allocation.  The reference calls this "hacky"; it is, and it is also the only
 * discriminator the firmware provides.
 */
#define NTASI_ISP_SM_BT_SURFACE_SIZE 0xc000u

/*
 * An upper bound on a single firmware allocation request.  Not in the
 * reference, which passes arg1 straight to the page allocator.  The firmware
 * asking for 2 GB should fail this check, not the allocator.
 */
#define NTASI_ISP_SM_MAX_ALLOC (16u * 1024u * 1024u)

enum ntasi_isp_sm_action {
    NTASI_ISP_SM_ACTION_ALLOCATE = 0,
    NTASI_ISP_SM_ACTION_ACK_ONLY,
    NTASI_ISP_SM_ACTION_REJECT
};

struct ntasi_isp_sm_request {
    enum ntasi_isp_sm_action action;
    uint64_t size;
    uint32_t surface_type;
    bool     want_mapping; /* LOG and the 0xc000 MISC surface must be readable */
    bool     is_log;
    bool     is_buffer_return;
};

void ntasi_isp_sm_classify(const struct ntasi_isp_message *req,
                           struct ntasi_isp_sm_request *out);

/* Build the reply for an allocation that succeeded at `iova`. */
void ntasi_isp_sm_reply_allocated_id(struct ntasi_isp_message *rsp, uint64_t iova,
                                     uint32_t surface_id);
void ntasi_isp_sm_reply_allocated(struct ntasi_isp_message *rsp, uint64_t iova);
/* Build the reply for the ignore-the-free case. */
void ntasi_isp_sm_reply_ack(struct ntasi_isp_message *rsp, uint64_t req_arg0);
/* TERMINAL always answers a bare ACK (isp-ipc.c:217-221). */
void ntasi_isp_tm_reply(struct ntasi_isp_message *rsp);

/* -- buffer exchange (isp-ipc.c:18-56, isp-v4l2.c:29-43) ---------------- */

#define NTASI_ISP_BUFEXC_STAT_SIZE    0x280u
#define NTASI_ISP_BUFEXC_FLAG_RENDER  0x10000000u
#define NTASI_ISP_BUFEXC_FLAG_COMMAND 0x30000000u
#define NTASI_ISP_BUFEXC_FLAG_ACK     0x80000000u

/*
 * isp_buflist: u64 type; u64 num_buffers; entry[].
 * isp_buflist_buffer, 0x40 bytes:
 *   0x00 u64 iovas[4]
 *   0x20 u32 flags[4]
 *   0x30 u32 num_planes
 *   0x34 u32 pool_type
 *   0x38 u32 tag
 *   0x3c u32 pad
 */
#define NTASI_ISP_BUFLIST_HEADER_SIZE 0x10u
#define NTASI_ISP_BUFLIST_ENTRY_SIZE  0x40u
#define NTASI_ISP_BUFLIST_MAX_PLANES  4u
#define NTASI_ISP_BUFLIST_TYPE        1u
/* isp-v4l2.c:147 -- every submitted plane carries this. */
#define NTASI_ISP_BUFLIST_PLANE_FLAG  0x40000000u

/* isp-cmd.h:99-120, the pool types this driver uses. */
#define NTASI_ISP_POOL_TYPE_META          0x0u
#define NTASI_ISP_POOL_TYPE_RENDERED      0x1u
#define NTASI_ISP_POOL_TYPE_META_CAPTURE  0x8u
#define NTASI_ISP_POOL_TYPE_RENDERED_SCL1 0x9u

struct ntasi_isp_buflist_entry {
    uint64_t iova[NTASI_ISP_BUFLIST_MAX_PLANES];
    uint32_t flags[NTASI_ISP_BUFLIST_MAX_PLANES];
    uint32_t num_planes;
    uint32_t pool_type;
    uint32_t tag;
};

/* Write the 0x10-byte header.  Returns false if the buffer is too small. */
bool ntasi_isp_buflist_write_header(uint8_t *raw, size_t raw_len,
                                    uint64_t num_buffers);

/* Write entry `index`.  Validates num_planes and the buffer length. */
bool ntasi_isp_buflist_write_entry(uint8_t *raw, size_t raw_len, uint32_t index,
                                   const struct ntasi_isp_buflist_entry *entry);

bool ntasi_isp_buflist_read_entry(const uint8_t *raw, size_t raw_len,
                                  uint32_t index,
                                  struct ntasi_isp_buflist_entry *entry);

bool ntasi_isp_buflist_read_header(const uint8_t *raw, size_t raw_len,
                                   uint64_t *type, uint64_t *num_buffers);

/*
 * The length the host puts in arg1 of a BUF_H2T submission.
 *
 * isp-v4l2.c:185-186 uses max(ISP_IPC_BUFEXC_STAT_SIZE, bytes actually
 * written).  The floor matters: the firmware writes an isp_bufexc_stat back
 * over the same buffer, and a shorter declared length lets it write past what
 * the host reserved.
 */
uint64_t ntasi_isp_buflist_request_length(uint32_t entry_count);

/*
 * Sanity-check a T2H return list before iterating it (isp-v4l2.c:56-70).
 * `declared` is arg1 from the firmware.
 */
bool ntasi_isp_buflist_return_is_sane(uint64_t declared, uint64_t num_buffers,
                                      uint64_t surface_space);

#endif /* NTASI_APPLE_ISP_IPC_CORE_H */
