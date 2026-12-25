/* SPDX-License-Identifier: MIT */
#ifndef AGXW_PAGING_H
#define AGXW_PAGING_H

/* Pure G17 shared aperture refusal; public guarded paging quarantines it. */
#define AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT 197u

/*
 * DxgkDdiBuildPagingBuffer(DXGK_OPERATION_UPDATE_PAGE_TABLE) translation:
 * VidMm's DXGK_PTE array -> AGX UAT page-table entries.
 *
 * THIS FILE REIMPLEMENTS NOTHING. The UAT bit layout, the PTE encoder and the
 * permission matrices all live in drivers/AppleAgxGpu/cores/agx-uat-core, which
 * is already OS-independent and host-tested. This is the translation layer
 * between two page-table models, and only that:
 *
 *      VidMm's model                          AGX UAT's model
 *      -------------                          ---------------
 *      4 KiB PTE granularity                  16 KiB pages (UAT_PGBIT 14)
 *      DXGK_PTE{Valid,ReadOnly,NoExecute,      ntasi_agx_uat_prot{os,ap,uxn,
 *               CacheCoherent,PageAddress}      pxn,attridx,sh,ng}
 *      PageAddress is paddr >> 12              OFFSET field is paddr >> 14
 *
 * The WDDM/AGX page-size reconciliation is the whole reason this file exists.
 * A 4 KiB WDDM leaf table needs four physically contiguous entries for each
 * native AGX PTE. A 64 KiB WDDM leaf table is the lossless inverse: one VidMm
 * PTE expands into four contiguous native 16 KiB AGX PTEs. WDDM
 * defines every logical 4 KiB leaf entry separately, while
 * PageTableSizeInBytes is the hardware-specific backing allocation rather than
 * a CPU shadow copy of the separate DXGK_PTE input array. The descriptor can
 * therefore expose 13 logical index bits while allocating the hardware's 16 KiB
 * table. Four logical DXGK_PTEs are compacted into each of the UAT's 2048
 * physical descriptors. That is sound ONLY IF the pages are contiguous and
 *     carry identical protection -- which agxw_pte_group_coalesce() CHECKS
 *     rather than assumes. Windows system-memory PFNs are not guaranteed to
 *     satisfy that property, which is why normal Aurora allocations are
 *     64 KiB aligned/sized and live in a Use64KBPages segment.
 *
 * DEPENDENCIES: agxw_contract.h, agx-uat-core/agx_uat.h, <stdint.h>. No WDK,
 * no windows.h -- so the whole thing is host-testable, which for page-table
 * code is not a luxury.
 */

#include <stdint.h>

#include "agx_uat.h"
#include "agxw_contract.h"

#if defined(__cplusplus)
extern "C" {
#endif

/*
 * Host-side mirror of the DXGK_PTE fields this driver consumes.
 *
 * Deliberately NOT the WDK's DXGK_PTE: including d3dukmdt.h would drag Windows
 * into a core that is host-tested. km/AppleAgxWddmPaging.c converts field by
 * field and _Static_asserts the WDK struct's size, so a WDK change that alters
 * DXGK_PTE fails the build instead of silently mistranslating.
 *
 * Field provenance, MEASURED d3dukmdt.h:315-340:
 *   Valid:1 Zero:1 CacheCoherent:1 ReadOnly:1 NoExecute:1 Segment:5
 *   LargePage:1 PhysicalAdapterIndex:6 PageTablePageSize:2 ...
 *   PageAddress -- "High 52 bits of 64 bit physical address. Low 12 bits are
 *   zero". The WDK wire field contains those high bits (paddr >> 12), not the
 *   reconstructed byte address. km/AppleAgxWddmPaging.c checks and restores
 *   the twelve implicit zero bits before entering this portable core.
 */
struct agxw_dxgk_pte {
    uint64_t page_address; /* reconstructed byte address, low 12 bits zero */
    uint8_t valid;
    uint8_t zero;           /* VidMm asked for a zero page */
    uint8_t cache_coherent; /* retained DXGK policy; not an AGX MAIR selector */
    uint8_t read_only;
    uint8_t no_execute;
    uint8_t large_page;
    uint8_t segment; /* kernel wrapper normalizes valid entries to segment 0 */
    uint8_t physical_adapter_index;
    uint8_t page_table_page_size;
};

/*
 * How many consecutive DXGK_PTEs make up one UAT PTE. Settled at runtime by
 * what VidMm actually does, not at compile time -- see the header comment.
 * Only 1 and AGXW_PAGES_PER_UAT_PAGE (4) are legal.
 */
#define AGXW_PTE_GROUP_NATIVE_16K 1u
#define AGXW_PTE_GROUP_COALESCE_4K AGXW_PAGES_PER_UAT_PAGE
#define AGXW_PAGING_MAX_STAGED_ENTRIES (1u << AGXW_PT_INDEX_BITS)

#define AGXW_SHADOW_UNMAP_PARTIAL (-1)
#define AGXW_SHADOW_UNMAP_DISJOINT 0
#define AGXW_SHADOW_UNMAP_CONTAINED 1

#define AGXW_SHADOW_OWNER_REFUSE (-1)
#define AGXW_SHADOW_OWNER_REUSE 0
#define AGXW_SHADOW_OWNER_RECLAIM 1
#define AGXW_SHADOW_OWNER_COEXIST 2

#define AGXW_ROOT_UPDATE_REFUSE (-1)
#define AGXW_ROOT_UPDATE_KEEP 0
#define AGXW_ROOT_UPDATE_PUBLISH 1

#define AGXW_FLUSH_SLOT_SKIP 0
#define AGXW_FLUSH_SLOT_TARGET 1
#define AGXW_FLUSH_SLOT_FALLBACK_ALL 2

/* Honeykrisp reserves the first 64 KiB at 4 GiB as its fixed zero anchor.
 * It is ordinary non-executable data even when VidMm echoes a stale USC bit
 * from the surrounding reserve operation. */
#define AGXW_HONEYKRISP_ZERO_PAGE_BASE (UINT64_C(1) << 32)
#define AGXW_HONEYKRISP_ZERO_PAGE_SPAN UINT64_C(0x10000)

/* usc_exec_base is the origin of a 32-bit shader offset. */
#define AGXW_USC_EXEC_WINDOW_SIZE (UINT64_C(1) << 32)

enum agxw_update_protection_canonicalization_reason {
    AGXW_UPDATE_PROTECTION_CANONICAL_NONE = 0,
    AGXW_UPDATE_PROTECTION_CANONICAL_FIXED_ZERO = 1,
    AGXW_UPDATE_PROTECTION_CANONICAL_OUTSIDE_LIVE_USC = 2
};

/*
 * Reconstruct a byte physical address from DXGK_PTE.PageAddress's high-52-bit
 * wire representation. This is deliberately portable and checked: accepting a
 * value that overflows when the twelve implicit zero bits are restored would
 * silently select an unrelated DMA address.
 */
int agxw_dxgk_pte_address_to_bytes(uint64_t address_high52,
                                   uint64_t *address_bytes_out);

/*
 * Validate the wire address of a VidMm-owned root page table before the KMD
 * resolves it to the physically contiguous AGX hardware twin.
 *
 * Segment 0 is a canonical system address. VidMm is allowed to back the
 * 16 KiB allocation with four arbitrary 4 KiB PFNs, so its first physical
 * address is only guaranteed to be 4 KiB aligned. Segment 1 is an aperture
 * offset for the complete hardware-sized allocation and retains the stricter
 * 16 KiB alignment. The kernel wrapper must still resolve either form and
 * verify that the resulting AGX address is 16 KiB aligned before use.
 */
int agxw_root_page_table_address_validate(uint32_t segment_id,
                                          uint64_t segment_offset);

/*
 * Translate one group of DXGK_PTEs into a single UAT PTE.
 *
 * `group` points at `group_size` consecutive entries; `group_size` must be
 * AGXW_PTE_GROUP_NATIVE_16K or AGXW_PTE_GROUP_COALESCE_4K.
 *
 * An all-invalid group produces *pte_out = 0 (an unmapped UAT entry) and
 * returns 0. A group that mixes valid and invalid entries is REFUSED: it means
 * VidMm is mapping at a finer granularity than the UAT can express, and
 * silently rounding would map physical memory the caller did not ask to map.
 *
 * Returns 0 on success, -1 on any violation.
 */
int agxw_pte_group_coalesce(const struct agxw_dxgk_pte *group,
                            uint32_t group_size, uint64_t driver_protection,
                            uint64_t *pte_out);

/*
 * Validate VidMm's handleless paging-DMA mapping before the WDK wrapper
 * substitutes the process-owned contiguous hardware twin. Windows has
 * produced two measured forms: sixteen logical 4 KiB PTEs for a 64 KiB DMA
 * allocation, and four logical 4 KiB PTEs for a 16 KiB allocation. VidMm does
 * not guarantee that either form's source PFNs are physically contiguous.
 * The source fields and addresses remain individually validated, while the
 * process-owned twin is the only physical run encoded into the AGX UAT.
 *
 * `entries` contain reconstructed byte addresses. `twin_physical_address`
 * names a complete 64 KiB per-process twin. Returns 0 only when the original
 * request and every substituted four-PTE group can be encoded losslessly.
 */
int agxw_paging_dma_twin_leaf_span_validate(
    const struct agxw_dxgk_pte *entries,
    uint32_t entry_count, uint32_t start_index,
    uint64_t first_pte_virtual_address,
    uint64_t twin_physical_address,
    uint64_t physical_address_limit);

/* Expand one WDDM 64 KiB leaf PTE into four native 16 KiB AGX PTEs. The
 * physical base must be 64 KiB aligned. Invalid input expands to four zero
 * descriptors. Returns 0 on success, -1 on any violation. */
int agxw_pte_expand_64k(const struct agxw_dxgk_pte *pte,
                        uint64_t driver_protection,
                        uint64_t out_ptes[AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE]);

/*
 * Translate one non-leaf DXGK_PTE into an AGX table descriptor. AGX table
 * descriptors are deliberately only {physical base, TYPE, VALID}; leaf
 * permissions and AF do not belong on a table pointer. An invalid input
 * produces zero. `page_table_level` is a WDDM level and must be 1 or 2.
 */
int agxw_table_pte_from_dxgk(const struct agxw_dxgk_pte *pte,
                             uint32_t page_table_level,
                             uint64_t driver_protection,
                             uint64_t *pte_out);

/*
 * Derive the UAT protection record for a valid PTE. Split out from the above so
 * it can be tested directly, and because the protection mapping is the part
 * most likely to be argued about.
 */
int agxw_pte_prot_from_dxgk(const struct agxw_dxgk_pte *pte,
                            uint64_t driver_protection,
                            struct ntasi_agx_uat_prot *prot_out);

/*
 * Validate a whole UPDATE_PAGE_TABLE request before any of it is applied.
 *
 * `start_index` and `count` are VidMm's PTE-array indices at `page_table_level`
 * (0 = leaf). Writing a partial group would leave a torn UAT entry that the
 * firmware could walk, so a request that does not start and end on a group
 * boundary is refused up front rather than half-applied.
 *
 * Returns 0 on success, -1 on any violation.
 */
int agxw_update_page_table_validate(uint32_t page_table_level,
                                    uint32_t start_index, uint32_t count,
                                    uint32_t group_size);

/*
 * Validate an UPDATE_PAGE_TABLE range and translate VidMm's logical indices
 * into the physical AGX table span. `allow_partial_leaf_groups` is reserved
 * for a caller which has independently proved a repeated, invalid,
 * InitialUpdate PTE: only that first-time table clear can safely round the
 * logical range out to complete 16 KiB hardware entries. Live mappings and
 * invalidations must keep it zero and remain exactly group-aligned.
 */
int agxw_update_page_table_span(uint32_t page_table_level,
                                uint32_t start_index, uint32_t count,
                                uint32_t group_size,
                                uint8_t allow_partial_leaf_groups,
                                uint32_t *destination_index_out,
                                uint32_t *output_count_out);

/* Translate a 64 KiB leaf update into the native AGX table span. A 32 MiB
 * leaf contains 512 WDDM 64 KiB entries, each expanding to four UAT PTEs. */
int agxw_update_page_table_span_64k(uint32_t start_index, uint32_t count,
                                    uint32_t *destination_index_out,
                                    uint32_t *output_count_out);

/* Validate FirstPteVirtualAddress for a leaf update. A normal update must be
 * AGX-addressable and 16 KiB aligned. A caller-proved repeated-invalid
 * InitialUpdate clear may use VidMm's 4 KiB-aligned paging-process scratch VA,
 * which is metadata only and can lie outside the advertised user GPU VA. */
int agxw_leaf_update_va_validate(uint64_t first_pte_virtual_address,
                                 uint32_t count,
                                 uint64_t logical_page_size,
                                 uint8_t partial_initial_clear);

/*
 * Classify VidMm's allocationless paging-process mapping of one page-table
 * allocation into a leaf. The input PTE names the canonical first 4 KiB PFN;
 * the WDK wrapper must replace it with the existing contiguous 16 KiB AGX
 * table twin before encoding. No other allocationless valid leaf mapping is
 * admitted through this exception.
 */
int agxw_initial_table_leaf_span(uint32_t page_table_level,
                                 uint32_t start_index, uint32_t count,
                                 uint8_t initial_update, uint8_t repeat,
                                 uint8_t allocationless, uint8_t pte_valid,
                                 uint32_t *destination_index_out,
                                 uint32_t *output_count_out);

/*
 * Number of physical UAT entries in the page table at `level` (0 = leaf).
 * The leaf has 2048 hardware descriptors while WDDM addresses 8192 logical
 * 4 KiB indices; validation accounts for that four-to-one ratio. Returns 0
 * for an invalid level.
 */
uint32_t agxw_page_table_entry_count(uint32_t level);
/* Root (level 2) index bits used by agxw_page_table_entry_count(2). Default
 * AGXW_PT_ROOT_INDEX_BITS (3, G14); the J813 G17 render start sets 6 from its
 * profile. Accepts 1..AGXW_PT_INDEX_BITS; returns 0, or -1 unchanged. */
int agxw_paging_set_root_index_bits(uint32_t bits);
uint32_t agxw_paging_root_index_bits(void);
/*
 * G17 render (security fix 1b): which native 16 KiB entries of one leaf
 * UPDATE_PAGE_TABLE map VAs that overlap [range_start, range_end), the
 * driver-object range of a G17 device VM. The leaf's base VA is reconstructed
 * as first_pte_va - start_index * logical_page_size (also correct for the
 * rounded InitialUpdate clear), and output entry k maps
 * base + (destination_index + k) * 16 KiB. Returns 0 with the contiguous span
 * to skip (*skip_count == 0: none), or -1 when the update cannot be placed;
 * the caller must then skip the whole update's hardware write.
 */
int agxw_leaf_update_driver_span(uint64_t first_pte_va, uint32_t start_index,
                                 uint64_t logical_page_size, uint32_t destination_index,
                                 uint32_t output_count, uint64_t range_start,
                                 uint64_t range_end, uint32_t *skip_first,
                                 uint32_t *skip_count);
/* agxw_leaf_update_va_validate with an explicit input-address width: the
 * J813 profile maps user pages up to 2^42 (the USC window is at 2^40), which
 * the 39-bit G14 check refuses. va_bits must be 39..48. */
int agxw_leaf_update_va_validate_bits(uint64_t first_pte_virtual_address,
                                      uint32_t count, uint64_t logical_page_size,
                                      uint8_t partial_initial_clear, uint32_t va_bits);

/* Classify one four-page hardware-table shadow against an aperture unmap.
 * PARTIAL must be refused before any mapping/shadow state changes; CONTAINED
 * transfers exact ownership to the unmap transaction; DISJOINT is untouched.
 */
int agxw_page_table_shadow_unmap_classify(uint32_t shadow_mdl_offset,
                                          uint64_t first_mdl_page,
                                          uint64_t number_of_pages);

/* VidMm may recycle a canonical page-table PFN before destroying the former
 * KMD process object. Reclaim is legal only for an unbound twin that no
 * device or VM can still reach. Owner zero is the system/unassigned identity
 * and remains adoptable by the first concrete process. */
int agxw_page_table_shadow_owner_action(uint64_t existing_owner,
                                        uint64_t requested_owner,
                                        uint8_t backing_present,
                                        uint32_t device_references,
                                        uint32_t vm_references);

/* Decide whether a level-2 UPDATE may publish its hardware twin as the
 * process's latest desired root. Rebuilding a different valid root publishes
 * that new desired identity, while SetRootPageTable remains the sole operation
 * which moves each targeted live context/ASID to it. */
int agxw_page_table_root_update_action(uint64_t existing_root,
                                       uint32_t existing_entries,
                                       uint64_t update_root,
                                       uint32_t update_entries,
                                       uint32_t expected_entries,
                                       uint8_t initial_update);

/* Classify one retained, unbound table twin as an exact historical Segment-1
 * SetRootPageTable identity. A formerly bound aperture page is accepted only
 * when no live mapping overlaps the requested 16-KiB range and owner, page,
 * generation and desired hardware root all still agree. */
int agxw_page_table_historical_root_match(
    uint32_t segment_id, uint64_t segment_offset,
    uint8_t live_mapping_overlap, uint8_t shadow_in_use,
    uint8_t shadow_prepared, uint8_t backing_bound,
    uint64_t last_backing_page, uint64_t last_backing_generation,
    uint8_t owner_matches, uint64_t hardware_root,
    uint64_t desired_root);

/* Classify one VM slot for a root-scoped FLUSH_TLB.  Any identity/backend
 * inconsistency escalates the complete request to an all-ASID invalidation;
 * extra invalidation is safe, while a missed stale translation is not. */
int agxw_flush_tlb_slot_action(uint8_t slot_free,
                               uint8_t slot_live,
                               uint32_t slot_vm_id,
                               uint32_t expected_vm_id,
                               uint8_t backend_context_valid,
                               uint8_t process_filter,
                               uint8_t process_matches,
                               uint8_t root_owned,
                               uint64_t context_root,
                               uint64_t requested_root);

/* Deterministic page-table transaction fault point. Zero disables injection;
 * otherwise exactly the requested one-based preparation ordinal fails. This
 * tiny portable predicate is shared with the kernel path so host tests can
 * exhaust every kth-resource rollback boundary without WDK dependencies. */
int agxw_page_table_transaction_fault_hit(uint32_t fault_after,
                                          uint32_t prepare_ordinal);

/* Canonicalize the protection attached to an allocation-backed level-zero
 * UPDATE_PAGE_TABLE after the kernel wrapper has inspected every live context
 * belonging to the update's process.  The fixed zero anchor is intrinsically
 * non-USC.  Every other range loses USC only when at least one same-process
 * live window exists, the inventory is complete, and the whole update is
 * disjoint from all of those windows.  Missing/malformed/overlapping evidence
 * deliberately preserves the raw protection.
 *
 * Only AGXW_VAPROT_USC can be cleared.  Unknown and unrelated bits pass
 * through unchanged so their ordinary validators remain fail-closed. */
uint64_t agxw_update_protection_canonicalize(
    uint64_t raw_driver_protection,
    uint64_t update_base,
    uint64_t update_size,
    uint32_t same_process_live_window_count,
    uint8_t live_window_inventory_complete,
    uint8_t overlaps_live_usc_window,
    uint32_t *reason_out);

/*
 * CONTRACT.md SS3.5/SS4.7 AGXW_VAPROT_SINGLE_PAGE for one level-0 leaf update
 * whose 4 KiB source entries the wrapper has converted and normalized into
 * `group_count` consecutive four-entry groups (FAILURE-MODES-singlepage.md).
 *
 * VidMm's AllocationOffset and repeat encoding are inferred, not proven, so
 * this validates PFNs, never offsets: every group must equal group 0 field by
 * field, and group 0 must be four contiguous 16 KiB-aligned PFNs. The result
 * is ONE AGX PTE for every output entry. It is read-only whatever the request
 * said: every source entry must already be ReadOnly, DriverProtection must
 * carry neither WRITE_ONLY nor TIMESTAMP, the encoder input is forced
 * read-only, and the encoded PTE must decode to exactly the UAT core's
 * read-only user protection. An all-invalid request (unmap, eviction) yields
 * 0. Anything else is refused; there is no partial or "safe enough" encode.
 *
 * Returns AGXW_SINGLE_PAGE_OK with *pte_out and *verdict_out
 * (AGXW_G17_SINGLE_PAGE_* values: 0 invalid, 1 repeated cycle, 2 one group),
 * or a negative AGXW_SINGLE_PAGE_ERR_*.
 */
#define AGXW_SINGLE_PAGE_OK 0
#define AGXW_SINGLE_PAGE_ERR_ARGUMENT (-1)
#define AGXW_SINGLE_PAGE_ERR_MIXED (-2)          /* valid and invalid entries */
#define AGXW_SINGLE_PAGE_ERR_NOT_REPEATING (-3)  /* a group differs from group 0 */
#define AGXW_SINGLE_PAGE_ERR_NOT_CONTIGUOUS (-4) /* group 0 not one encodable 16 KiB page */
#define AGXW_SINGLE_PAGE_ERR_WRITABLE (-5)       /* write asked for, or not provably RO */
int agxw_single_page_leaf_encode(const struct agxw_dxgk_pte *groups, uint32_t group_count,
                                 uint64_t driver_protection, uint64_t *pte_out,
                                 uint32_t *verdict_out);

/*
 * The native entries a dropped level-0 update touches (never-fail paging):
 * its logical range rounded out to whole 16 KiB entries and clamped to the
 * leaf. `use64k` selects 64 KiB logical entries (four native entries each).
 * Returns 0 with a non-empty span, or -1 with *count_out = 0 when no entry of
 * the leaf is touched (count 0, or StartIndex past the leaf).
 */
int agxw_leaf_drop_span(uint32_t start_index, uint32_t count, uint8_t use64k,
                        uint32_t *destination_index_out, uint32_t *count_out);

/*
 * MAP_APERTURE_SEGMENT interval bookkeeping (FAILURE-MODES-aperture-map.md).
 *
 * The KMD's aperture ledger (AGXW_APERTURE_MAPPING[], km/AppleAgxWddm.h) as a
 * map sees it. In-use entries never overlap. A live entry records an MDL; a
 * dummy entry is a range an UNMAP gave back to VidMm (it translates to the
 * dummy page). A page no entry covers was never mapped.
 *
 * The plan decides everything before anything changes: it reads the ledger,
 * finds every slot the map needs and refuses without a change. The apply then
 * cannot fail; it touches only dummy entries, through the caller's callbacks:
 * copy (a free slot becomes a copy of an entry; the caller counts it), keep (an
 * entry keeps only [offset, offset + pages) of itself; the caller moves its
 * allocation-relative offset by the same amount) and release (the entry is no
 * longer in use; the caller uncounts it). The caller fills the new mapping's
 * slot and counts it when plan.new_slot_fresh is set.
 *
 * UNMAP_APERTURE_SEGMENT uses the same plan shape and apply (plan.take_live):
 * the entries it takes over may be live, and the caller fills new_slot with
 * the dummy for the range. The entry's owner handles and dummy page are opaque
 * values the unmap plan only compares.
 */
struct agxw_aperture_entry {
    uint64_t offset; /* first aperture page */
    uint64_t pages;
    uint64_t owner_device;     /* opaque: the handle the entry records */
    uint64_t owner_allocation; /* opaque */
    uint64_t dummy_page;       /* a dummy's dummy page */
    uint8_t in_use;
    uint8_t dummy;
};
struct agxw_aperture_ledger_ops {
    void *context;
    uint32_t capacity;
    void (*read)(void *context, uint32_t index, struct agxw_aperture_entry *out);
    void (*copy)(void *context, uint32_t from, uint32_t to);
    void (*keep)(void *context, uint32_t index, uint64_t offset, uint64_t pages);
    void (*release)(void *context, uint32_t index);
};
#define AGXW_APERTURE_NONE UINT32_MAX
#define AGXW_APERTURE_MAP_OK 0
#define AGXW_APERTURE_MAP_REPLAY 1 /* the one overlap is live: exact replay or refusal, caller decides */
#define AGXW_APERTURE_UNMAP_NOTHING 2 /* unmap: success with no change */
#define AGXW_APERTURE_MAP_ERR_ARGUMENT (-1) /* bad request or a ledger that breaks its own rules */
#define AGXW_APERTURE_MAP_ERR_LIVE (-2)     /* a live entry overlaps, and so does something else */
#define AGXW_APERTURE_MAP_ERR_SLOTS (-4)    /* no free slot for the new mapping or a remnant */
struct agxw_aperture_map_plan {
    uint32_t live_index;  /* REPLAY: the live entry (unmap: the last live overlap) */
    uint32_t left_index;  /* the entry that keeps [its offset, offset) */
    uint32_t right_index; /* the entry that keeps [offset + pages, its end) */
    uint32_t right_slot;  /* right_index, or a free slot when one entry keeps both sides */
    uint32_t new_slot;    /* the new mapping's (unmap: the dummy's) slot */
    uint32_t released;    /* entries wholly inside the range the apply releases */
    uint32_t overlaps;    /* in-use entries the range overlaps */
    uint32_t live;        /* of them live */
    uint32_t single_index; /* the overlap when there is exactly one */
    uint32_t foreign;     /* unmap: live overlaps recorded under other handles */
    uint8_t new_slot_fresh; /* new_slot was free (else it is a reused covered entry) */
    uint8_t take_live;    /* unmap: live overlaps are taken over too */
};
int agxw_aperture_map_plan(const struct agxw_aperture_ledger_ops *ops, uint64_t offset,
                           uint64_t pages, struct agxw_aperture_map_plan *plan);
int agxw_aperture_unmap_plan(const struct agxw_aperture_ledger_ops *ops, uint64_t offset,
                             uint64_t pages, uint64_t device, uint64_t allocation,
                             uint64_t dummy_page, struct agxw_aperture_map_plan *plan);
void agxw_aperture_map_apply(const struct agxw_aperture_ledger_ops *ops, uint64_t offset,
                             uint64_t pages, const struct agxw_aperture_map_plan *plan);
/* AGXW_APERTURE_MAP_REPLAY's other half: whether a MAP over exactly one live
 * entry asks for what that entry already is. Returns 0 for an exact replay,
 * else the terms that differ.
 *
 * The device is not a term. For a shared allocation MapApertureSegment.hDevice
 * is the device the memory manager determined to be the owner, and it is NULL
 * for the primary, so the same mapping can be sent again under another
 * device: when every mapping is made again after a power-down, for one. The
 * caller then records the new owner in the entry. */
#define AGXW_APERTURE_DIFFERS_RANGE 0x1u
#define AGXW_APERTURE_DIFFERS_ALLOCATION 0x2u
#define AGXW_APERTURE_DIFFERS_FLAGS 0x4u
#define AGXW_APERTURE_DIFFERS_PAGES 0x8u
struct agxw_aperture_identity {
    uint64_t offset; /* first aperture page */
    uint64_t pages;
    uint64_t device;     /* opaque; never compared */
    uint64_t allocation; /* opaque: the handle, 0 for none */
    uint64_t stamp;      /* the allocation's never-reused number, 0 for none */
    uint32_t flags;
};
/* `same_pages`: the request's physical pages are the ones the entry's range
 * translates to now. */
uint32_t agxw_aperture_replay_differs(const struct agxw_aperture_identity *entry,
                                      const struct agxw_aperture_identity *request,
                                      uint8_t same_pages);
/* SetRoot's history resolver (km/AppleAgxWddmPaging.c): nonzero when ledger
 * entry `e` keeps a formerly bound table root at [first_page, first_page +
 * pages) from being accepted (FAILURE-MODES-user-present-path-2.md Q11). */
int agxw_aperture_history_blocks(const struct agxw_aperture_entry *e, uint64_t first_page,
                                 uint64_t pages);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_PAGING_H */
