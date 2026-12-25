/* SPDX-License-Identifier: MIT */
#ifndef AGXW_VM_H
#define AGXW_VM_H

/*
 * WDDM device -> AGX UAT context transaction.
 *
 * Context zero belongs to firmware/kernel. Each successful
 * DxgkDdiCreateDevice consumes one of contexts/ASIDs 1..63 and owns a real
 * TTBR0 root supplied by the backend. Identity is published only after that
 * backend succeeds; failure returns the ASID slot to the table.
 *
 * This core is intentionally lock-free. The miniport serializes it because
 * backend callbacks allocate page tables and therefore run at PASSIVE_LEVEL.
 * Dependencies: stddef/stdint only. Host-testable.
 */

#include <stddef.h>
#include <stdint.h>
#include "agxw_profile.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_VM_CONTEXT_COUNT 64u
#define AGXW_VM_MAX_USER_CONTEXTS (AGXW_VM_CONTEXT_COUNT - 1u)
#define AGXW_VM_PAGE_SIZE UINT64_C(0x4000)

/* Measured T6020/G14S params_global values. The upper 512 MiB of the user VA
 * aperture is reserved for the per-VM kernel heaps, exactly as VM_CREATE did. */
#define AGXW_VM_ADDRESS_END UINT64_C(0x7fffff8000)
#define AGXW_VM_KERNEL_SIZE UINT64_C(0x20000000)
#define AGXW_VM_KERNEL_START (AGXW_VM_ADDRESS_END - AGXW_VM_KERNEL_SIZE)

enum agxw_vm_status {
    AGXW_VM_OK = 0,
    AGXW_VM_ERR_ARGUMENT = -1,
    AGXW_VM_ERR_BACKEND_UNAVAILABLE = -2,
    AGXW_VM_ERR_CAPACITY = -3,
    AGXW_VM_ERR_NOT_FOUND = -4,
    AGXW_VM_ERR_BUSY = -5,
    AGXW_VM_ERR_BACKEND = -6,
    AGXW_VM_ERR_STATE = -7
};

enum agxw_vm_slot_state {
    AGXW_VM_SLOT_FREE = 0,
    AGXW_VM_SLOT_CREATING,
    AGXW_VM_SLOT_LIVE,
    AGXW_VM_SLOT_DESTROYING
};

struct agxw_vm_description {
    uint64_t kernel_start;
    uint64_t kernel_end;
    uint64_t runtime_device_cookie;
    uint64_t process_cookie;
    uint32_t pasid;
};

struct agxw_vm_slot {
    struct agxw_vm_description description;
    uint32_t vm_id;
    uint32_t live_references;
    uint8_t state;
};

struct agxw_vm_table {
    struct agxw_vm_slot slots[AGXW_VM_MAX_USER_CONTEXTS];
    uint32_t live_count;
};

typedef int32_t (*agxw_vm_backend_fn)(
    void *context,
    uint32_t vm_id,
    const struct agxw_vm_description *description);

struct agxw_vm_backend {
    void *context;
    agxw_vm_backend_fn create_context;
    agxw_vm_backend_fn destroy_context;
};

void agxw_vm_table_init(struct agxw_vm_table *table);
void agxw_vm_description_init(struct agxw_vm_description *description);
int agxw_vm_description_init_profile(struct agxw_vm_description *description,
                                     const struct agxw_hardware_profile *profile);

int agxw_vm_create_profile(const struct agxw_hardware_profile *profile,
                   struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id, int32_t *out_backend_status);

int agxw_vm_create(struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id,
                   int32_t *out_backend_status);

/* Hardware first, identity second. A failed backend destroy keeps the slot
 * live, so a published TTBAT entry can never become an unowned ASID. */
int agxw_vm_destroy(struct agxw_vm_table *table,
                    const struct agxw_vm_backend *backend,
                    uint32_t vm_id,
                    int32_t *out_backend_status);

int agxw_vm_lookup(const struct agxw_vm_table *table,
                   uint32_t vm_id,
                   struct agxw_vm_slot *out_slot);

/* Context/binding paths retain the VM while GPU-visible children exist.
 * Destroy returns BUSY until every retain has a matching release. */
int agxw_vm_retain(struct agxw_vm_table *table, uint32_t vm_id);
int agxw_vm_release(struct agxw_vm_table *table, uint32_t vm_id);

/* J813 G17 render: the firmware accepts user contexts in TTBAT slots 5..62
 * (agxw_g17_boot_publish_context). A device VM is given the lowest slot whose
 * bit is clear in `busy` (slots already assigned, or retained by a job
 * session until reboot). Returns 0 when none is free: the device is refused. */
#define AGXW_VM_G17_FIRST_CONTEXT 5u
#define AGXW_VM_G17_LAST_CONTEXT 62u
uint32_t agxw_vm_g17_pick_context(uint64_t busy);

/*
 * G17 render: scheduler fences in submission order (security fix 2). Each
 * entry names the VM slot whose job owns it; a destroyed device's job moves to
 * a retained slot and its fences move with it, so the poll keeps servicing
 * them until they retire (or the adapter is lost and they are dropped). The
 * head is reported only once it is RETIRED or FAULTED; DROPPED entries are
 * popped silently. Pure; the miniport serializes it under DeviceLock.
 */
#define AGXW_VM_G17_FENCES 64u
enum agxw_vm_g17_fence_state {
    AGXW_VM_G17_FENCE_FREE = 0,
    AGXW_VM_G17_FENCE_QUEUED = 1,    /* accepted, behind the slot's in-flight generation */
    AGXW_VM_G17_FENCE_PUBLISHED = 2, /* agxw_g17_job_submit accepted it */
    AGXW_VM_G17_FENCE_RETIRED = 3,
    AGXW_VM_G17_FENCE_FAULTED = 4,
    AGXW_VM_G17_FENCE_DROPPED = 5    /* the adapter was lost: never reported */
};
struct agxw_vm_g17_fence {
    uint32_t fence;
    uint8_t slot;
    uint8_t state;
    uint8_t notify_failed;
    uint8_t context_fault; /* FAULTED after in-place recovery: no adapter reset */
};
struct agxw_vm_g17_fence_ring {
    struct agxw_vm_g17_fence entries[AGXW_VM_G17_FENCES];
    uint32_t head;
    uint32_t count;
    uint32_t newest; /* the last fence pushed, valid once pushed != 0 */
    uint32_t pushed;
};
/* FAILURE-MODEL.md A8: fences are scheduler fence IDs (wrapping, compared
 * modulo 2^32). The ring only ever grows in strictly increasing order, so its
 * head is the oldest G17 fence not yet reported. */
int agxw_vm_g17_fence_newer(uint32_t candidate, uint32_t reference);
/* 0 when `fence` is newer than every fence ever pushed; -1 otherwise (a
 * repeat, e.g. a resubmission, or an older ID): it must not be accepted. */
int agxw_vm_g17_fence_admissible(const struct agxw_vm_g17_fence_ring *ring, uint32_t fence);
/* 0 = pushed; -1 = argument/full; -2 = not admissible (nothing changed). */
int agxw_vm_g17_fence_push(struct agxw_vm_g17_fence_ring *ring, uint32_t fence, uint32_t slot,
                           uint8_t state);
/* What the notify path may do with the head, given the newest fence the
 * scheduler was told completed (`last_completed`). *head is its copy. */
enum agxw_vm_g17_report {
    AGXW_VM_G17_REPORT_WAIT = 0,  /* empty, or the head is still queued/running */
    AGXW_VM_G17_REPORT_SEND = 1,  /* retired/faulted and newer than last_completed */
    AGXW_VM_G17_REPORT_DROP = 2,  /* dropped (adapter lost): pop, never report */
    AGXW_VM_G17_REPORT_STALE = 3  /* retired/faulted but not newer: pop, never report */
};
uint32_t agxw_vm_g17_fence_report(const struct agxw_vm_g17_fence_ring *ring,
                                  uint32_t last_completed, struct agxw_vm_g17_fence *head);
/* count << 32 | head fence: one word lock-free readers can trust. */
uint64_t agxw_vm_g17_fence_snapshot(const struct agxw_vm_g17_fence_ring *ring);
/* 1 when a CPU-completed fence must wait: `snapshot` holds a G17 fence older
 * than `fence` (reporting `fence` first would complete that one in VidSch). */
int agxw_vm_g17_fence_holds(uint64_t snapshot, uint32_t fence);
/* The live (QUEUED or PUBLISHED) entry for `fence` on `slot`, or NULL. */
struct agxw_vm_g17_fence *agxw_vm_g17_fence_find(struct agxw_vm_g17_fence_ring *ring,
                                                 uint32_t fence, uint32_t slot);
/* Move every entry of `from` that is not yet reported to `to`. */
uint32_t agxw_vm_g17_fence_relocate(struct agxw_vm_g17_fence_ring *ring, uint32_t from,
                                    uint32_t to);
/* QUEUED/PUBLISHED entries of `slot` (or of every slot when slot is
 * AGXW_VM_G17_ALL_SLOTS) become DROPPED. Returns how many. */
#define AGXW_VM_G17_ALL_SLOTS UINT32_C(0xffffffff)
uint32_t agxw_vm_g17_fence_drop(struct agxw_vm_g17_fence_ring *ring, uint32_t slot);
uint32_t agxw_vm_g17_fence_live(const struct agxw_vm_g17_fence_ring *ring, uint32_t slot);
/* Pop the head if it is `fence` (after its report) or DROPPED. 0 = popped. */
int agxw_vm_g17_fence_pop(struct agxw_vm_g17_fence_ring *ring, uint32_t fence);

/*
 * G17 render: what DestroyDevice must do with the VM's TTBAT slot (security
 * fix 3). VidMm frees the root after DestroyDevice, so a published slot is
 * never left naming it: CLEAR when no job owns the slot and the VM is idle,
 * otherwise REDIRECT to the VM's driver-owned empty root (job slots outlive
 * their device), plus LOSE when work did not go idle within the bounded wait.
 * RETAIN keeps the job, its root pages and its fences on a serviced record.
 */
#define AGXW_VM_G17_DESTROY_CLEAR 0x1u
#define AGXW_VM_G17_DESTROY_REDIRECT 0x2u
#define AGXW_VM_G17_DESTROY_LOSE 0x4u
#define AGXW_VM_G17_DESTROY_RETAIN 0x8u
uint32_t agxw_vm_g17_destroy_action(int published, int job_owned, int idle);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_VM_H */
