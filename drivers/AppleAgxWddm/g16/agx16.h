/* SPDX-License-Identifier: MIT
 *
 * agx16: a portable, OS-free core of the Apple G16 (T8132 / M4) GPU firmware protocol, for the
 * 25G83 firmware: InitData, queue graph records, compute work. Pure byte encoders with no
 * allocation, no I/O and no libc beyond memset/memcpy, so the same code serves aura (hardware
 * bring-up from EL2) and a Windows kernel-mode driver.
 *
 * Ported from aurora-silicon/linux drivers/gpu/drm/asahi/g16 (files dual-licensed
 * "GPL-2.0-only OR MIT", used here under MIT), via the hardware-validated Python prototypes in
 * tools/g16_initdata.py, tools/g16_graph.py and tools/g16_compute.py, which every encoder here
 * matches byte for byte (agx16/tests/compare.py). Copyright the aurora-silicon contributors and
 * the windows-boot-air contributors.
 */
#ifndef AGX16_H
#define AGX16_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The compiler's own memset/memcpy: no libc header, so the core builds for a Windows kernel driver
 * (clang --target=aarch64-pc-windows-msvc) and for aura alike. */
#define agx16_memset __builtin_memset
#define agx16_memcpy __builtin_memcpy

#ifdef __cplusplus
extern "C" {
#endif

/* ---- address space ---------------------------------------------------------------------- */
#define AGX16_PAGE            0x4000ull
#define AGX16_PA_MASK         0x3ffffffc000ull
#define AGX16_HOST_START      0xfffffc2000000000ull /* firmware host window (root[2]) */
#define AGX16_HOST_END        0xfffffc2ffc000000ull
#define AGX16_BOOTSTRAP_START 0x7000000000ull       /* context-0 lower aliases */
#define AGX16_BOOTSTRAP_SIZE  0x2000000ull
#define AGX16_USC_WINDOW      0x10000000000ull      /* the USC window must have bit 40 set */

/* Firmware leaf words. */
#define AGX16_PTE_FW         0x00c000000000044bull /* firmware-only, ASC non-cacheable */
#define AGX16_PTE_SHARED     0x00e000000000040bull /* firmware + GPU */
#define AGX16_PTE_FW_CACHED  0x00c0000000000443ull /* firmware-only, ASC write-back */
#define AGX16_PTE_LOWER      0x00c0000000000c8bull /* context-0 lower / client leaves (NC) */
#define AGX16_MMIO_RW        0x00c0000000000447ull
#define AGX16_MMIO_RO        0x0080000000000447ull
#define AGX16_MMIO_PROTECTED 0x00200000000004c7ull

/* ---- InitData (25G83) -------------------------------------------------------------------- */
#define AGX16_VERSION_25G83   0x0c89c357839204b8ull
#define AGX16_OBJECT_COUNT    31
#define AGX16_LOADER_COUNT    42
#define AGX16_LOADER_STRIDE   0x28
#define AGX16_LOADER_RECORDS  42      /* slot 0 through the highest filled slot */
#define AGX16_LOADER_TABLE_DATA_OFFSET 0x1332f0u /* host-written register map in loaded DATA */
#define AGX16_CHANNELS        12
#define AGX16_STATE_SIZE      0x30
#define AGX16_CHANNEL_RING_SIZE 0x1800
#define AGX16_SCRATCH_REGISTER 0xd60000u /* sgx host block */
#define AGX16_SCRATCH_SIZE    0x8000u
#define AGX16_PERF_MAX        11

enum agx16_object {
   AGX16_ROOT, AGX16_BRN, AGX16_RUNTIME, AGX16_GLOBALS, AGX16_CONTROL, AGX16_FIRMWARE_DATA,
   AGX16_POWER, AGX16_DYNAMIC, AGX16_MAIN, AGX16_POWER_PERFORMANCE, AGX16_TIMER,
   AGX16_ACTIVITY_TILER, AGX16_ACTIVITY_FRAGMENT, AGX16_ACTIVITY_COMPUTE, AGX16_ACTIVITY_RECOVERY,
   AGX16_LOG_STATE, AGX16_LOG_ENTRIES, AGX16_LOG_DATA, AGX16_FWCTL, AGX16_DEVCTRL_STATE,
   AGX16_DEVCTRL_RING, AGX16_KTRACE_STATE, AGX16_KTRACE_DATA, AGX16_STATISTICS_STATE,
   AGX16_STATISTICS_DATA, AGX16_TEMPERATURE, AGX16_EVENT_STATE, AGX16_EVENT_DATA,
   AGX16_RETENTION, AGX16_UMA, AGX16_PARAMETER,
};

extern const uint32_t agx16_object_size[AGX16_OBJECT_COUNT];
extern const char *const agx16_object_name[AGX16_OBJECT_COUNT];

/* Words the host reads and writes after publication. */
#define AGX16_FD_FWCTL       0x4f88
#define AGX16_FD_GENERATION  0x4fa0 /* u64: unchanged from phase 1 through phase 3 of one recovery */
#define AGX16_FD_PHASE       0x4fb0 /* 1 or 3: halted for recovery */
#define AGX16_FD_SCHEDULER   0x4fd4
#define AGX16_CONTROL_READY  0x14
#define AGX16_GLOBALS_IDLE_POWER_OFF 0x30
/* The soft-fault word InitData publishes: 3 (aurora g16 fw/initdata.rs, 25G83; Glass's G15C writes 3 at its
 * 26B123 offsets, +0x1235 on T6031 and +0xe2c on T8132). What it does on 25G83 (an out-of-bounds read gives zeros
 * and no halt) is unverified on the Air: a client may advertise SOFT_FAULTS only after a test shows it (G6). */
#define AGX16_GLOBALS_SOFT_FAULTS    0xe28
#define AGX16_SOFT_FAULTS_ON         3u

/* Same-boot recovery (agx16_session_recover). The phase word's handshake, as G15C's 26B123 firmware has it at
 * FirmwareData +0x5190/+0x5180 (Glass core/agxw_g15_boot.c, MIT) and 25G83 at +0x4fb0/+0x4fa0: the firmware
 * halts and writes 1, the host answers 2, the firmware aborts the work and writes 3 with the generation unchanged,
 * the host writes 0 and the firmware goes on. Phase 1 at +0x4fb0 and generation 1 at +0x4fa0 were read on the Air
 * at the 2026-12-03 GMMU fault (runs/gpu-initdata/20261203-211707); 2 and 3 have not run there. */
#define AGX16_PHASE_HALTED   1u
#define AGX16_PHASE_GO       2u
#define AGX16_PHASE_ABORTED  3u
/* The firmware's snapshot of the work in flight at a halt: 448 eight-byte entries at FirmwareData +0x40b8 (aurora
 * fw/initdata.rs, V25G83, a fact only). Unverified layout: our one dump at a halt (2026-12-03, one compute job of
 * target stamp 0x100) holds a single entry, low word 0xf7 and high word 0x100, and the 448 entries end at +0x4eb8,
 * before the next nonzero words at +0x4ec0; dumps after retired jobs hold none. agx16 records it and decides
 * nothing by it unless agx16_session.recover_snapshot asks (off by default). */
#define AGX16_FD_SNAPSHOT         0x40b8u
#define AGX16_FD_SNAPSHOT_ENTRIES 448u
/* The GPU MMU's fault banks (SGX registers, 64-bit): the selector, then the selected bank's status (bit 0: a fault
 * is recorded) and address (in units of 64 bytes). T8132 has 8 banks. Offsets and bank count as Glass's G15C code
 * reads them (core/agxw_g15_boot.c SGX_FAULT_*, g15_spec_t8132.fault_banks); status +0xd8c0 and address +0xd8c8
 * were read on the Air (2026-12-03: status 0x81690a2311, address << 6 = 0x10000000480, the unmapped USC window). */
#define AGX16_SGX_FAULT_BANK   0xd800u
#define AGX16_SGX_FAULT_STATUS 0xd8c0u
#define AGX16_SGX_FAULT_ADDR   0xd8c8u
#define AGX16_FAULT_BANKS      8u
#define AGX16_FAULT_NONE       0xffffffffu

/* Performance states (aurora-silicon/linux g16/power.rs, 25G83 offsets). The firmware runs at the state the host
 * publishes in three GLOBALS words, in hundredths of a state, busy or not. A state is a row of the perf table,
 * 1 .. count - 1 (row 0 is off). InitData publishes AGX16_PSTATE_BOOT; agx16 changes it only when asked
 * (agx16_session_set_pstate). The state the GPU runs at is the low 4 bits of sgx + AGX16_SGX_PSTATE_LIVE (aurora
 * regs.rs: SGX_CORE 0xe00000, + 0x1000). */
#define AGX16_GLOBALS_PSTATE0  0x88
#define AGX16_GLOBALS_PSTATE1  0x8c
#define AGX16_GLOBALS_PSTATE2  0x98
#define AGX16_PSTATE_BOOT      1u
#define AGX16_SGX_PSTATE_LIVE  0xe01000u
#define AGX16_PSTATE_LIVE_MASK 0xfu

/* Ring geometry. */
#define AGX16_RING_SLOTS     256
#define AGX16_STATE_READ     0x00
#define AGX16_STATE_COMPLETION 0x10
#define AGX16_STATE_WRITE    0x20
#define AGX16_DEVCTL_RECORD  0x40
#define AGX16_EVENT_RECORD   0x48
#define AGX16_CHANNEL_RECORD 0x18
#define AGX16_LOG_RINGS      9
#define AGX16_LOG_PAYLOAD    0xd8
#define AGX16_TRACE_SLOTS    512

/* Device-control opcodes (25G83) and RTKit messages. */
#define AGX16_DEVCTL_NOP            0x1a
#define AGX16_DEVCTL_IMPORT_GLOBALS 0x34
#define AGX16_DEVCTL_IDLE_POWER_OFF 0x0a
#define AGX16_EP_FIRMWARE   0x20
#define AGX16_EP_DOORBELL   0x21
#define AGX16_MSG_INITDATA  (0x0081ull << 48)
#define AGX16_INITDATA_ADDR_MASK 0xfffffffffffull
#define AGX16_MSG_RING_SERVICE (0x0042ull << 48)
#define AGX16_DB_DEVCTL_INIT 0x0083000000000011ull
#define AGX16_DB_DEVCTL      0x0084000000000011ull
#define AGX16_DB_RECEIVE     0x0083000000000010ull
#define AGX16_DB_CHANNEL(c)  (0x0083000000000000ull | (uint64_t)(c))
#define AGX16_PPL_MAGIC_25G83 0x4b1d000000000002ull

struct agx16_loader {
   uint64_t pa;
   uint32_t length, requested;
   uint64_t tag;
   uint8_t mode;
   uint64_t attrs;
};
/* The T8132 register map; a zero length is an empty slot. */
extern const struct agx16_loader agx16_loaders[AGX16_LOADER_COUNT];

struct agx16_perf {
   uint32_t count; /* rows including the off state; ceiling = count - 1 */
   uint32_t frequency[AGX16_PERF_MAX], auxiliary[AGX16_PERF_MAX];
   uint32_t voltage[AGX16_PERF_MAX], sram[AGX16_PERF_MAX];
};
bool agx16_perf_valid(const struct agx16_perf *p);
/* 16 ADT states (perf-states, perf-states-sram: MHz and mV) -> the 10-row firmware table. */
int agx16_perf_from_states(const uint32_t core_mhz[16], const uint32_t core_mv[16],
                           const uint32_t sram_mhz[16], const uint32_t sram_mv[16],
                           struct agx16_perf *out);

/* Host-window placement exactly as aurora allocates it. */
struct agx16_mmio_span {
   uint64_t va, pa; /* pa 0 with scratch = 1: the sgx host block */
   uint64_t size, pte;
   int scratch;
};
struct agx16_layout {
   uint64_t fw_next;
   struct { uint64_t va, bytes, pte, lower; } object[AGX16_OBJECT_COUNT];
   struct { uint64_t state_va, state_bytes, ring_va, ring_bytes; } channel[AGX16_CHANNELS];
   uint64_t loader_va[AGX16_LOADER_COUNT];
   struct agx16_mmio_span mmio[24];
   int mmio_count;
   uint64_t scratch_va;
};
void agx16_layout_build(struct agx16_layout *layout);
/* Reserve `bytes` (page multiple) of host window after the layout, plus its guard page. */
uint64_t agx16_layout_alloc(struct agx16_layout *layout, uint64_t size);
uint64_t agx16_object_pte(enum agx16_object id);

struct agx16_initdata_input {
   uint64_t va[AGX16_OBJECT_COUNT];
   uint64_t channel_state[AGX16_CHANNELS], channel_ring[AGX16_CHANNELS];
   uint64_t loader_va[AGX16_LOADER_COUNT];
   uint64_t scratch;
   struct agx16_perf perf;
   uint32_t power_sample_clks;
   uint32_t ktrace_mask;
   uint32_t progress_recovery;
};
/* Encode the complete graph into `objects[i]` (each agx16_object_size[i] bytes; zeroed here).
 * Returns 0, or a negative value naming the first invalid input. */
int agx16_initdata_encode(uint8_t *const objects[AGX16_OBJECT_COUNT],
                          const struct agx16_initdata_input *in);
/* The register map the host publishes at DATA + AGX16_LOADER_TABLE_DATA_OFFSET (0x690 bytes). */
void agx16_loader_bytes(const uint8_t *main, uint8_t out[AGX16_LOADER_RECORDS * AGX16_LOADER_STRIDE]);
void agx16_devctl_record(uint8_t out[AGX16_DEVCTL_RECORD], uint32_t opcode, uint32_t arg0);

/* ---- queue graph ----------------------------------------------------------------------- */
#define AGX16_QINFO_SIZE      0x24c0
#define AGX16_QINFO_HEADER    0xb0
#define AGX16_QINFO_BUSY      0x80
#define AGX16_QSTATE_SIZE     0x60
#define AGX16_QSTATE_READ     0x30
#define AGX16_QSTATE_WRITE    0x40
#define AGX16_QSTATE_CAP      0x50
#define AGX16_QUEUE_CAP       256
#define AGX16_SCHED_CTX_SIZE  0x38
#define AGX16_NOTIFIER_SIZE   0x118
#define AGX16_BARRIER_SIZE    0x40
#define AGX16_CH_TA 0
#define AGX16_CH_FS 1
#define AGX16_CH_COMPUTE 2

void agx16_queue_image(uint8_t out[0xb4], uint64_t state, uint64_t ring, uint64_t job_list,
                       uint64_t qinfo, uint64_t sched_ctx);
void agx16_context_image(uint8_t out[AGX16_SCHED_CTX_SIZE]);
void agx16_notifier_image(uint8_t out[AGX16_NOTIFIER_SIZE], uint64_t threshold, uint32_t context);
void agx16_registration_barrier(uint8_t out[AGX16_BARRIER_SIZE], uint64_t zero_va);
void agx16_submit_record(uint8_t out[AGX16_CHANNEL_RECORD], uint64_t stamp, uint64_t qinfo,
                         uint32_t kind, uint16_t head, uint8_t event, uint8_t new_queue);
/* A registered scheduling context: bytes 0 and 1 not 0xff, byte 2 == 4. */
static inline bool agx16_context_registered(uint32_t word0)
{
   return (word0 & 0xff) != 0xff && ((word0 >> 8) & 0xff) != 0xff && ((word0 >> 16) & 0xff) == 4;
}

/* ---- compute (base unit, no ray state) ---------------------------------------------------- */
#define AGX16_WORK_SIZE        0x2000
#define AGX16_SEQ_SIZE         0x300
#define AGX16_BODY_ACTIVE_END  0xf08
#define AGX16_COMPUTE_EVENT    15 /* compute pipe 0 */
#define AGX16_UMA_DESCRIPTOR_SIZE 0xa0
#define AGX16_UMA_COMPLETED    0x54
#define AGX16_BASE_SEEDS       8192
#define AGX16_FREELIST_RECORDS 16384
#define AGX16_FREELIST_BYTES   (AGX16_FREELIST_RECORDS * 8)
#define AGX16_POOL_BYTES       (AGX16_BASE_SEEDS * 0x1000ull)
#define AGX16_COMPUTE_UMA_SLOT 1
#define AGX16_WORK_PAGE        0x7000100000ull /* compute unit 0 work, context-0 lower alias */
#define AGX16_CDM_TERMINATE    0x40000000u

static inline uint32_t agx16_cdm_barrier(uint8_t flags)
{
   return 0x60000160u | ((uint32_t)(flags & 1) << 12) | ((uint32_t)(flags & 2) << 10) |
          ((uint32_t)(flags & 4) << 8) | ((uint32_t)(flags & 8) >> 2);
}
static inline uint32_t agx16_stamp(uint64_t n) { return (uint32_t)(n * 0x100); }

/* Client placement of base compute unit k. */
struct agx16_unit_gva { uint64_t pool, state, list, preempt, aux, context; };
void agx16_unit_gva(uint32_t k, struct agx16_unit_gva *out);

struct agx16_compute_refs {
   uint64_t notifier, qinfo, user_stamp, fw_stamp, work, work_gva, seq, descriptor_fw;
   uint64_t preempt_gva, its, stats_fw, auxiliary_fw, auxiliary_gva, context_store_gva;
   uint64_t counter_fw, pool_state_gva, page_list_gva, usc_base, record_fw;
   uint8_t binding_generation;
   uint32_t uma_slot, event;
   uint64_t command_id;
   uint32_t compute_index, work_818, target_stamp;
   uint64_t submitted;
};
int agx16_compute_encode(const struct agx16_compute_refs *r, uint64_t cdm_base, uint64_t cdm_end,
                         uint32_t ctx, uint32_t fault_mask, const uint64_t ts_va[2],
                         uint8_t work[AGX16_WORK_SIZE], uint8_t seq[AGX16_SEQ_SIZE]);
/* The same with a command's attachments (aurora encode/compute.rs): n_att <= 16 {pointer, size}
 * pairs, each a nonempty range of the client VM; the firmware cleans and invalidates them in
 * 128-byte lines around the work. A rejected command writes nothing. */
#define AGX16_COMPUTE_MAX_ATTACHMENTS 16
/* A client's control stream and attachments are well-formed (encode_att's checks): 0, -3 (stream)
 * or -5 (attachments). */
int agx16_compute_check(uint64_t cdm_base, uint64_t cdm_end, const uint64_t (*att)[2], unsigned n_att);
int agx16_compute_encode_att(const struct agx16_compute_refs *r, uint64_t cdm_base, uint64_t cdm_end,
                             const uint64_t (*att)[2], unsigned n_att, uint32_t ctx, uint32_t fault_mask,
                             const uint64_t ts_va[2], uint8_t work[AGX16_WORK_SIZE],
                             uint8_t seq[AGX16_SEQ_SIZE]);
void agx16_uma_manager_image(uint8_t out[AGX16_UMA_DESCRIPTOR_SIZE], uint64_t work_fw, uint32_t slot,
                             uint64_t state_gpu, uint64_t list_gpu, uint64_t counter_fw);
void agx16_render_uma_manager_image(uint8_t out[AGX16_UMA_DESCRIPTOR_SIZE], uint64_t descriptor,
                                    uint32_t slot, uint64_t state_gpu, uint64_t list_gpu,
                                    uint64_t submitted_fw);
#define AGX16_RENDER_UMA_SLOT 33 /* + PB slot */
/* Freelist (AGX16_FREELIST_BYTES) and pool table (0x4000) of a fresh base pool. */
void agx16_uma_pool_freelist(uint8_t *out, uint64_t pool_gva);
void agx16_uma_pool_table(uint8_t *out, uint64_t pool_gva);

/* ---- little-endian helpers --------------------------------------------------------------- */
static inline void agx16_put8(uint8_t *b, size_t o, uint8_t v) { b[o] = v; }
static inline void agx16_put16(uint8_t *b, size_t o, uint16_t v)
{
   b[o] = (uint8_t)v;
   b[o + 1] = (uint8_t)(v >> 8);
}
static inline void agx16_put32(uint8_t *b, size_t o, uint32_t v)
{
   for (int i = 0; i < 4; i++)
      b[o + i] = (uint8_t)(v >> (8 * i));
}
static inline void agx16_put64(uint8_t *b, size_t o, uint64_t v)
{
   for (int i = 0; i < 8; i++)
      b[o + i] = (uint8_t)(v >> (8 * i));
}
static inline uint32_t agx16_get32(const uint8_t *b, size_t o)
{
   return (uint32_t)b[o] | (uint32_t)b[o + 1] << 8 | (uint32_t)b[o + 2] << 16 | (uint32_t)b[o + 3] << 24;
}

#ifdef __cplusplus
}
#endif
#endif /* AGX16_H */
