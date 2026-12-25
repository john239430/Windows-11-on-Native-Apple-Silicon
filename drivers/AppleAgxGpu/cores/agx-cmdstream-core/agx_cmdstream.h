/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_CMDSTREAM_H
#define NTASI_AGX_CMDSTREAM_H

/*
 * Apple AGX GPU command-stream contract, host-testable seam: RTKit GPU
 * messages, firmware channel ring math, stamps/fences, and the small
 * work-command/microsequence byte packings that are fully understood.
 *
 * Ported from the MIT-licensed m1n1 driver
 * (repos/m1n1/proxyclient/m1n1/fw/agx/{__init__,channels,cmdqueue,microsequence}.py)
 * cross-checked against the MIT arm of the dual `GPL-2.0-only OR MIT`
 * licensed Linux asahi DRM driver (repos/linux-asahi,
 * drivers/gpu/drm/asahi/{gpu,channel,event,workqueue,fw/{channels,microseq,
 * workqueue}}.rs). Every constant below is G13/G14 VERIFIED per
 * drivers/AppleAgxGpu/README.md; nothing here is a guessed T6050/G17
 * value (see that document's SS11 for the explicit G17 fail-closed list).
 *
 * Layout note: byte packers write little-endian wire bytes explicitly
 * (via put_u32le/put_u64le in the .c), independent of host byte order.
 *
 * No MMIO/UEFI/WDK deps; pure functions over caller-owned buffers.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum ntasi_agx_status {
    NTASI_AGX_OK = 0,
    NTASI_AGX_ERR_ARGUMENT = -1,
    NTASI_AGX_ERR_RANGE = -2,           /* output buffer too small; *len set to the required size */
    NTASI_AGX_ERR_UNKNOWN_CHANNEL = -3, /* channel index outside the 17-channel + FWCtl catalog */
    NTASI_AGX_ERR_UNKNOWN_MESSAGE = -4, /* event message discriminant is not understood */
};

/*
 * Version selector (drivers/AppleAgxGpu/README.md SS6.2). The AGX firmware
 * ABI (message sizes, IDs, layouts) is selected by generation x firmware
 * version, verified in m1n1/Linux as `Ver("G >= G14 && V >= V13_2 && G <
 * G14X", ...)`-style predicates. `fw_major`/`fw_minor` model the version at
 * major.minor granularity only: the one verified threshold that falls at a
 * *beta* boundary (Stats channel width, `V13_0B4`, channels.py:319-322) is
 * therefore approximated here as "fw_major >= 13" (any 13.x build, matching
 * everything from that beta onward); see the comment on the Stats case in
 * ntasi_agx_channel_geom() in the .c.
 */
struct ntasi_agx_ver {
    uint8_t gen;      /* 13, 14, 15, 16, 17 */
    bool x;           /* G14X-style register-array layout (only known to apply to gen==14) */
    uint16_t fw_major;
    uint16_t fw_minor; /* e.g. {13,5} for firmware 13.5 */
};

/* Canonical instances used by the tests and available to callers. */
extern const struct ntasi_agx_ver ntasi_agx_ver_g13;         /* G13, fw 12.3 */
extern const struct ntasi_agx_ver ntasi_agx_ver_g13_13_5;    /* G13, fw 13.5 */
extern const struct ntasi_agx_ver ntasi_agx_ver_g14_pre13_2; /* G14, fw 13.0 (narrow pipe msgs) */
extern const struct ntasi_agx_ver ntasi_agx_ver_g14_13_2;    /* G14, fw 13.2 (wide pipe msgs) */
extern const struct ntasi_agx_ver ntasi_agx_ver_g14x;        /* G14X, fw 13.5 (padded Barrier) */

/*
 * Pipe identity shared by doorbell channel encoding and the microsequence
 * WaitForIdle argument. VERIFIED as `PipeType` (Vertex=0/Fragment=1/
 * Compute=2), fw/channels.rs:118-123 (`enum PipeType`).
 */
#define NTASI_AGX_PIPE_VERTEX 0u
#define NTASI_AGX_PIPE_FRAGMENT 1u
#define NTASI_AGX_PIPE_COMPUTE 2u

/* --------------------------------------------------------------------
 * RTKit GPU messages (agx/__init__.py:12-32,63-66; gpu.rs:91-113,365,1120-1125)
 * -------------------------------------------------------------------- */

#define NTASI_AGX_EP_FIRMWARE 0x20u /* agx/__init__.py:63-66; gpu.rs:91 */
#define NTASI_AGX_EP_DOORBELL 0x21u /* agx/__init__.py:63-66; gpu.rs:94 */

/* INIT: msg = 0x81<<48 | (initdata_dva & ((1<<44)-1)). agx/__init__.py:15-18
 * (InitMsg TYPE=Constant(0x81), INITDATA=bits 43:0); gpu.rs:97-98. */
uint64_t ntasi_agx_msg_init(uint64_t initdata_dva);

/* TX doorbell: msg = 0x83<<48 | channel. agx/__init__.py:24-26 (DoorbellMsg
 * CHANNEL=bits 15:0); gpu.rs:101. */
uint64_t ntasi_agx_msg_doorbell(uint16_t channel);

/* FWCtl doorbell: msg = 0x84<<48. agx/__init__.py:28-29; gpu.rs:103. */
uint64_t ntasi_agx_msg_fwctl(void);

/* RX doorbell test: msg == 0x42<<48 exactly (low 48 bits must be zero).
 * agx/__init__.py:20-22 (EventMsg UNK=bits47:0=Constant(0)); gpu.rs:108,365. */
bool ntasi_agx_msg_is_rx_doorbell(uint64_t msg);

/* Work-submit doorbell channel = pipe | (prio << 2). gpu.rs:1120-1125. */
uint16_t ntasi_agx_doorbell_pipe(uint8_t pipe, uint8_t prio);

#define NTASI_AGX_DOORBELL_KICKFW 0x10u  /* gpu.rs:111,1370 */
#define NTASI_AGX_DOORBELL_DEVCTRL 0x11u /* gpu.rs:113,1193 */

/* --------------------------------------------------------------------
 * Channel ring index math (channels.py:487-497; channel.rs:74-90,148-173)
 * -------------------------------------------------------------------- */

struct ntasi_agx_ring {
    uint32_t count;
    uint32_t msg_size;
};

/* (idx + 1) % count. Returns idx unchanged if r->count == 0 (degenerate). */
uint32_t ntasi_agx_ring_next(const struct ntasi_agx_ring *r, uint32_t idx);

/* TX: ring full iff next_wptr == rptr. channel.rs:153-155. A NULL/zero-count
 * ring reports full (fail closed: nothing should be enqueued into it). */
bool ntasi_agx_ring_full(const struct ntasi_agx_ring *r, uint32_t wptr, uint32_t rptr);

/* RX: ring empty iff wptr == rptr. channel.rs:78. */
bool ntasi_agx_ring_empty(uint32_t wptr, uint32_t rptr);

/* Byte offset of ring entry `idx`: idx * msg_size. channels.py:528-534. */
uint64_t ntasi_agx_ring_msg_off(const struct ntasi_agx_ring *r, uint32_t idx);

/* Channel state block offsets (channels.py:487-491; fw/channels.rs:15-22). */
#define NTASI_AGX_CHANSTATE_RPTR 0x00u
#define NTASI_AGX_CHANSTATE_WPTR 0x20u
#define NTASI_AGX_CHANSTATE_SIZE 0x30u

/* FWCtl's compressed state block (channels.py:493-497; fw/channels.rs:26-33). */
#define NTASI_AGX_FWCTLSTATE_RPTR 0x00u
#define NTASI_AGX_FWCTLSTATE_WPTR 0x10u

/* Offset of channel state block `subchan` within a state-block array:
 * subchan * NTASI_AGX_CHANSTATE_SIZE. channels.py:522. */
uint64_t ntasi_agx_chanstate_off(uint32_t subchan);

/* --------------------------------------------------------------------
 * 17-channel catalog (channels.py:454-485; fw/channels.rs:125-153,245-344)
 * -------------------------------------------------------------------- */

#define NTASI_AGX_CHAN_TA0 0u
#define NTASI_AGX_CHAN_3D0 1u
#define NTASI_AGX_CHAN_CL0 2u
#define NTASI_AGX_CHAN_TA1 3u
#define NTASI_AGX_CHAN_3D1 4u
#define NTASI_AGX_CHAN_CL1 5u
#define NTASI_AGX_CHAN_TA2 6u
#define NTASI_AGX_CHAN_3D2 7u
#define NTASI_AGX_CHAN_CL2 8u
#define NTASI_AGX_CHAN_TA3 9u
#define NTASI_AGX_CHAN_3D3 10u
#define NTASI_AGX_CHAN_CL3 11u
#define NTASI_AGX_CHAN_DEVCTRL 12u
#define NTASI_AGX_CHAN_EVENT 13u
#define NTASI_AGX_CHAN_FWLOG 14u
#define NTASI_AGX_CHAN_KTRACE 15u
#define NTASI_AGX_CHAN_STATS 16u
#define NTASI_AGX_CHAN_COUNT 17u /* channels.py:467 CHANNEL_COUNT (excludes FWCtl) */
/* FWCtl is not one of the 17 numbered channels (channels.py:454-465 comment
 * "Not really in normal order"); addressed here via a synthetic 18th index. */
#define NTASI_AGX_CHAN_FWCTL 17u

/*
 * Geometry of channel `chan` under firmware/generation `v`: writes
 * {msg_size, count} to *out and the sub-ring count (1, or 6 for FWLog) to
 * *subrings (may be NULL). Returns NTASI_AGX_ERR_UNKNOWN_CHANNEL for
 * chan > NTASI_AGX_CHAN_FWCTL. Pipe/DevCtrl/Event/KTrace/Stats/FWCtl
 * geometry follows channels.py; FWLog follows current Linux Asahi's compact
 * RawFwLogMsg ring plus separate RawFwLogPayloadMsg storage.
 */
int ntasi_agx_channel_geom(const struct ntasi_agx_ver *v, unsigned chan,
                            struct ntasi_agx_ring *out, unsigned *subrings);

/* --------------------------------------------------------------------
 * Stamps / fences (event.rs:31,56-90,160-164)
 * -------------------------------------------------------------------- */

uint32_t ntasi_agx_stamp_init(uint8_t slot);              /* slot << 24. event.rs:160-164 */
uint32_t ntasi_agx_stamp_next(uint32_t v);                /* v + 0x100, wrapping. event.rs:56-60 */
int32_t ntasi_agx_stamp_delta(uint32_t a, uint32_t b);     /* (int32_t)(a-b) >> 8. event.rs:87-90 */
bool ntasi_agx_stamp_reached(uint32_t cur, uint32_t want); /* stamp_delta(cur,want) >= 0 */

/* --------------------------------------------------------------------
 * Byte packings (little-endian wire bytes)
 * -------------------------------------------------------------------- */

/*
 * RunCmdQueueMsg (channels.py:15-27; fw/channels.rs:125-141;
 * workqueue.rs:501-527 for the send call). On entry *len is the capacity of
 * `buf`; on NTASI_AGX_OK *len is set to the bytes written (0x30, or 0x40 for
 * G14-non-X firmware >= 13.2). On NTASI_AGX_ERR_RANGE *len is set to the
 * required size and nothing is written. The wire `timestamp` field
 * (offset 0x18) is not exposed by this signature and is written as 0.
 */
int ntasi_agx_pack_run_cmdqueue(const struct ntasi_agx_ver *v, uint8_t queue_type,
                                 uint64_t cmdqueue_dva, uint32_t head, uint32_t event_number,
                                 bool new_queue, uint8_t *buf, size_t *len);

/*
 * DeviceControlMsg::Initialize has a zero payload and a VERSION-DEPENDENT
 * discriminant: 0x19 before firmware 13.3, 0x1a from 13.3 onward. The shift
 * comes from the `#[ver(V >= V13_3)] Unk0d` variant inserted into the
 * `#[repr(C, u32)]` enum (linux-asahi fw/channels.rs:176-177), and is
 * corroborated by m1n1's three Ver()-gated msg_type constants
 * (proxyclient/m1n1/fw/agx/channels.py:45-48,60-63,87-90).
 *
 * The shipped J414s/T6020 target is G14X + firmware 13.5, so it uses 0x1a.
 * 0x19 on that firmware is Write32 -- an arbitrary 32-bit store, not
 * initialization. See the long comment in agx_cmdstream.c.
 *
 * G14X/V13.5 is the narrow 0x30-byte form; plain G14 >=13.2 is 0x40.
 */
int ntasi_agx_pack_device_control_initialize(
    const struct ntasi_agx_ver *v, uint8_t *buf, size_t *len);

/* The DeviceControl opcodes this driver emits, exposed so a caller (and a
 * regression test) can pin them without re-deriving the variant list. */
uint32_t ntasi_agx_devctrl_opcode_initialize(const struct ntasi_agx_ver *v);
uint32_t ntasi_agx_devctrl_opcode_recover_channel(const struct ntasi_agx_ver *v);
uint32_t ntasi_agx_devctrl_opcode_destroy_context(const struct ntasi_agx_ver *v);

/*
 * DeviceControlMsg::DestroyContext. Asahi sends this synchronously when a
 * RenderQueue or ComputeQueue is dropped, and does not release the referenced
 * GpuContextData/QueueInfo backing until the DeviceControl read pointer has
 * acknowledged the message. The four ctx bytes are firmware-mutated fields
 * sampled from GpuContextData immediately before retirement.
 *
 * G14X/13.5 wire layout is the compact GPU ABI layout, not natural C
 * alignment and not m1n1's stale DC_DestroyContext view:
 *   +0x00 u32 opcode (0x18; 0x17 before firmware 13.3)
 *   +0x04 u32 unk_4 = 0
 *   +0x08 u8  ctx_23
 *   +0x09 u32 unk_c = 0, +0x0d u32 unk_10 = 0
 *   +0x11 u8  ctx_0, +0x12 u8 ctx_1, +0x13 u8 ctx_4
 *   +0x14 u64 gpu_context
 * all other bytes are zero. The message is 0x30 bytes on G14X.
 */
struct ntasi_agx_destroy_context {
    uint64_t gpu_context_dva;
    uint8_t ctx_0;
    uint8_t ctx_1;
    uint8_t ctx_4;
    uint8_t ctx_23;
};

/*
 * Asahi's allocator-pressure cache flush is encoded as the one non-context
 * DestroyContext form accepted by firmware: both leading context bytes are
 * 0xff and the weak context pointer (plus the remaining context bytes) is
 * zero.  Keep construction and recognition explicit so a null pointer can
 * never accidentally turn an ordinary context retirement into a global
 * cache flush.
 */
void ntasi_agx_destroy_context_cache_flush_init(
    struct ntasi_agx_destroy_context *context);
bool ntasi_agx_destroy_context_is_cache_flush(
    const struct ntasi_agx_destroy_context *context);

int ntasi_agx_pack_device_control_destroy_context(
    const struct ntasi_agx_ver *v,
    const struct ntasi_agx_destroy_context *context,
    uint8_t *buf, size_t *len);

/*
 * Retained DestroyContext publication transaction. The caller supplies the
 * already-mapped private DeviceControl ring and shared ChannelState. The core
 * writes the cached ring entry first and the shared wptr only in publish();
 * the platform must flush/order between those two calls, then ring the
 * DeviceControl doorbell and call mark_sent(). Acknowledgement is licensed
 * only by observing firmware's rptr at after_wptr. Keeping this transaction
 * in the queue lifetime object makes timeout retry idempotent: PUBLISHED may
 * resend its doorbell, while SENT may only poll for the original ack.
 */
#define NTASI_AGX_DEVCTRL_MAX_MESSAGE_SIZE 0x40u

enum ntasi_agx_devctrl_destroy_state {
    NTASI_AGX_DEVCTRL_DESTROY_IDLE = 0,
    NTASI_AGX_DEVCTRL_DESTROY_PREPARED,
    NTASI_AGX_DEVCTRL_DESTROY_WRITTEN,
    NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED,
    NTASI_AGX_DEVCTRL_DESTROY_SENT,
    NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED,
};

struct ntasi_agx_devctrl_live {
    uint8_t *ring;
    size_t ring_size;
    uint8_t *state;
    size_t state_size;
    uint32_t message_count;
    uint32_t message_size;
};

struct ntasi_agx_devctrl_destroy_transaction {
    enum ntasi_agx_devctrl_destroy_state state;
    struct ntasi_agx_destroy_context context;
    uint32_t before_rptr;
    uint32_t before_wptr;
    uint32_t after_wptr;
    uint32_t message_count;
    uint32_t message_size;
    uint8_t before_message[NTASI_AGX_DEVCTRL_MAX_MESSAGE_SIZE];
    uint8_t after_message[NTASI_AGX_DEVCTRL_MAX_MESSAGE_SIZE];
};

void ntasi_agx_devctrl_destroy_transaction_init(
    struct ntasi_agx_devctrl_destroy_transaction *transaction);
int ntasi_agx_devctrl_destroy_prepare(
    const struct ntasi_agx_ver *v,
    const struct ntasi_agx_destroy_context *context,
    const struct ntasi_agx_devctrl_live *live,
    struct ntasi_agx_devctrl_destroy_transaction *transaction);
int ntasi_agx_devctrl_destroy_write(
    const struct ntasi_agx_devctrl_live *live,
    struct ntasi_agx_devctrl_destroy_transaction *transaction);
int ntasi_agx_devctrl_destroy_publish(
    const struct ntasi_agx_devctrl_live *live,
    struct ntasi_agx_devctrl_destroy_transaction *transaction);
int ntasi_agx_devctrl_destroy_mark_sent(
    struct ntasi_agx_devctrl_destroy_transaction *transaction);
int ntasi_agx_devctrl_destroy_observe(
    const struct ntasi_agx_devctrl_live *live,
    struct ntasi_agx_devctrl_destroy_transaction *transaction,
    bool *acknowledged);

/*
 * DeviceControlMsg::RecoverChannel (fw/channels.rs:187-192), the message Asahi
 * sends after a ChannelError to make the firmware resume a wedged pipe
 * (gpu.rs:1507-1519). Wire layout, relative to the message start:
 *   0x00 u32 discriminant (0x0e before fw 13.3, 0x0f from 13.3)
 *   0x04 u32 pipe_type       (PipeType: Vertex=0/Fragment=1/Compute=2)
 *   0x08 u64 work_queue      (GpuWeakPointer<QueueInfo>, must be non-zero)
 *   0x10 u32 event_value
 *   0x14 .. zero pad to the DeviceControl message size
 * Same *len in/out convention as ntasi_agx_pack_device_control_initialize.
 *
 * NOTE: unlike Fault/Timeout, Asahi does NOT run the halt/resume handshake for
 * a ChannelError -- it only sends this message and rings the DevCtrl doorbell.
 */
int ntasi_agx_pack_device_control_recover_channel(
    const struct ntasi_agx_ver *v, uint32_t pipe_type,
    uint64_t work_queue_dva, uint32_t event_value, uint8_t *buf, size_t *len);

/*
 * WorkCommandBarrier (cmdqueue.py:9-27) — golden bytes VERIFIED at
 * cmdqueue.py:14-16 (see test_agx_cmdstream.c). Same *len in/out convention
 * as ntasi_agx_pack_run_cmdqueue: 0x20 bytes, or 0x40 for G14X-or-later
 * (v->gen==14 && v->x, or v->gen>14) whose trailing 0x20 bytes are zero pad.
 */
/*
 * `internal_barrier_type` is the G14X-only word at +0x20 (fw/workqueue.rs:42,
 * commented there as "G14X addition"). It is NOT a don't-care: Asahi writes a
 * different value for each of the two barriers it emits, and they are the only
 * two this driver emits as well --
 *
 *   0 -- the INTERNAL render barrier, queued on the fragment pipe so the 3D
 *        phase waits for the vertex stamp (queue/render.rs:366).
 *   1 -- the EXPLICIT cross-command barrier, which also carries the distinct
 *        uuid 0xffffbbbb (queue/mod.rs:814).
 *
 * Before this parameter existed the field was left as memset zero for both,
 * which silently made every explicit barrier claim to be an internal one.
 */
int ntasi_agx_pack_barrier(const struct ntasi_agx_ver *v, uint64_t stamp_dva, uint32_t wait_value,
                            uint32_t event_slot, uint32_t stamp_self, uint32_t uuid,
                            uint32_t internal_barrier_type, uint8_t *buf,
                            size_t *len);

/* End/RetireStamp microsequence op header word: OpCode::RetireStamp (0x18)
 * | 0x40000000 == 0x40000018. microsequence.py:897-909 (EndCmd magic=0x18,
 * flags=0x40 at byte 3); fw/microseq.rs:21-24,64-71,103. */
uint32_t ntasi_agx_microseq_end_word(void);

/*
 * WaitForIdle microsequence op header word for `pipe`
 * (NTASI_AGX_PIPE_VERTEX/FRAGMENT/COMPUTE): OpCode::WaitForIdle (0x01) |
 * (pipe_bit << 8), where pipe_bit is Vertex=1<<0, Fragment=1<<8,
 * Compute=1<<15 (fw/microseq.rs:37-40,64-71,111). An out-of-range `pipe`
 * yields pipe_bit=0 (fails closed rather than indexing out of bounds).
 */
uint32_t ntasi_agx_microseq_waitidle_word(uint8_t pipe);

/*
 * Decode a 128-slot Event-channel Flag firing bitmap (four little-endian u32
 * words, slot i = bit (i%32) of firing[i/32]) into the set of fired slot
 * indices, ascending, written to slots_out[0..return). Returns the count of
 * slots set (0..128). channels.py:352-358; fw/channels.rs:262-266.
 */
unsigned ntasi_agx_event_flag_slots(const uint32_t firing[4], uint8_t slots_out[128]);

/* Event RX entries are fixed 0x38-byte records (channels.py:345-381;
 * fw/channels.rs EventChannel). Decode only the message classes whose
 * layouts are source-pinned; unknown discriminants fail closed. */
#define NTASI_AGX_EVENT_MSG_SIZE 0x38u
enum ntasi_agx_event_kind {
    NTASI_AGX_EVENT_FAULT = 0,
    NTASI_AGX_EVENT_FLAG = 1,
    NTASI_AGX_EVENT_TIMEOUT = 4,
    NTASI_AGX_EVENT_GROW_TVB = 7,
    NTASI_AGX_EVENT_CHANNEL_ERROR = 8,
};

struct ntasi_agx_event_message {
    enum ntasi_agx_event_kind kind;
    uint32_t firing[4];       /* FLAG */
    uint32_t timeout_counter; /* TIMEOUT */
    uint32_t timeout_unk;     /* TIMEOUT */
    int32_t timeout_slot;     /* TIMEOUT */
    uint32_t grow_vm_id;      /* GROW_TVB */
    uint32_t grow_buffer_id;  /* GROW_TVB */
    uint32_t grow_counter;    /* GROW_TVB */
    uint32_t channel_error_type;  /* CHANNEL_ERROR */
    uint32_t channel_pipe_type;   /* CHANNEL_ERROR */
    uint32_t channel_event_slot;  /* CHANNEL_ERROR */
    uint32_t channel_event_value; /* CHANNEL_ERROR */
};

int ntasi_agx_decode_event_message(const uint8_t *message, size_t length,
                                    struct ntasi_agx_event_message *out);

/* CommandQueuePointers / RingState field offsets, stride 0x10.
 * fw/workqueue.rs:82-99 (gpu_doneptr, ..., gpu_rptr@0x30, cpu_wptr@0x40,
 * rb_size@0x50); cmdqueue.py:480-494. */
#define NTASI_AGX_QPTR_DONEPTR 0x00u
#define NTASI_AGX_QPTR_RPTR 0x30u
#define NTASI_AGX_QPTR_WPTR 0x40u
#define NTASI_AGX_QPTR_RBSIZE 0x50u

#endif
