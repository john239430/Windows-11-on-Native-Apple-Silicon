/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the DXGK_PTE -> AGX UAT page-table translation.
 *
 * These matter more than most: a wrong PTE maps the wrong physical page into a
 * GPU address space. That is not a rendering artefact, it is memory corruption
 * with a DMA engine behind it, and it is the single worst thing this driver can
 * get wrong. So every encoded PTE here is decoded again through the UAT core
 * and checked field by field, rather than compared against a magic constant
 * that could have been copied from the same mistaken assumption.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_paging.h"
#include "agxw_direct_wb_marks.h"

static int g_checks;

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        printf("agxw-paging: FAIL: %s\n", what);
        exit(1);
    }
}

static struct agxw_dxgk_pte make_pte(uint64_t paddr_bytes)
{
    struct agxw_dxgk_pte p;
    memset(&p, 0, sizeof(p));
    p.valid = 1;
    p.page_address = paddr_bytes;
    p.cache_coherent = 1;
    /* The WDK wrapper resolves either a Segment0 system address or a
     * Segment1 aperture offset to one canonical system physical address. */
    p.segment = 0;
    return p;
}

static void fill_group(struct agxw_dxgk_pte *g, uint64_t base_bytes, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        g[i] = make_pte(base_bytes + (uint64_t)i * 4096u);
    }
}

/* ---------------------------------------------------------------------- */

static void test_entry_counts(void)
{
    /* Must match the DXGK_PAGE_TABLE_LEVEL_DESC reported in Caps.c, and the
     * level bit budget must reconstruct the 39-bit input address size. */
    check(agxw_page_table_entry_count(0) == 2048,
          "UAT leaf has 2048 physical descriptors");
    check(agxw_page_table_entry_count(1) == 2048, "mid level has 2048 entries");
    check(agxw_page_table_entry_count(2) == 8, "root level decodes 8 entries");
    check(agxw_page_table_entry_count(3) == 0, "level 3 does not exist");
    check(agxw_page_table_entry_count(0xFFFFFFFFu) == 0, "huge level rejected");
}

static void test_dxgk_address_reconstruction(void)
{
    uint64_t address = UINT64_MAX;

    check(agxw_dxgk_pte_address_to_bytes(UINT64_C(0x10136c90), &address) == 0,
          "live VidMm PageAddress reconstructs");
    check(address == UINT64_C(0x10136c90000),
          "live VidMm PageAddress restores twelve implicit zero bits");
    check(agxw_dxgk_pte_address_to_bytes(UINT64_C(0x10136c91), &address) == 0 &&
              address == UINT64_C(0x10136c91000),
          "adjacent DXGK pages remain 4 KiB apart after reconstruction");
    check(agxw_dxgk_pte_address_to_bytes(UINT64_MAX >> 12, &address) == 0 &&
              address == UINT64_C(0xfffffffffffff000),
          "largest representable high-52 address reconstructs");
    address = UINT64_MAX;
    check(agxw_dxgk_pte_address_to_bytes((UINT64_MAX >> 12) + 1u,
                                         &address) == -1 &&
              address == 0u,
          "overflowing high-52 address is rejected and cleared");
    check(agxw_dxgk_pte_address_to_bytes(1u, NULL) == -1,
          "NULL reconstructed-address output is rejected");
}

static void test_root_address_validation(void)
{
    /* Live VidMm root from the first 0.1.34 FLUSH_TLB. Its canonical first
     * PFN is only 4 KiB aligned; the KMD resolves it to the aligned hardware
     * twin before publishing or comparing a TTBR. */
    check(agxw_root_page_table_address_validate(
              0u, UINT64_C(0x100e2a63000)) == 0,
          "4 KiB-aligned Segment0 canonical root is accepted");
    check(agxw_root_page_table_address_validate(
              AGXW_SEGMENT_APERTURE, UINT64_C(0x100e2a63000)) == -1,
          "the same unaligned address is not a complete aperture root");
    check(agxw_root_page_table_address_validate(
              0u, UINT64_C(0x103daff0000)) == 0 &&
              agxw_root_page_table_address_validate(
                  AGXW_SEGMENT_APERTURE,
                  UINT64_C(0x103daff0000)) == 0,
          "16 KiB-aligned hardware root is valid in either address class");
    check(agxw_root_page_table_address_validate(0u, 0u) == -1,
          "zero root is rejected");
    check(agxw_root_page_table_address_validate(
              AGXW_SEGMENT_APERTURE, 0u) == 0,
          "aperture page zero is a valid non-null segment identity");
    check(agxw_root_page_table_address_validate(0u, UINT64_C(0x1001)) == -1,
          "sub-page Segment0 alignment is rejected");
    check(agxw_root_page_table_address_validate(
              2u, UINT64_C(0x100000)) == -1,
          "unknown root segment is rejected");
    check(agxw_root_page_table_address_validate(
              0u, UINT64_C(1) << 48) == -1,
          "root outside the 48-bit physical range is rejected");
}

static void test_root_update_action(void)
{
    const uint64_t old_root = UINT64_C(0x400000);
    const uint64_t new_root = UINT64_C(0x800000);
    const uint32_t entries = 8u;

    check(agxw_page_table_root_update_action(
              0u, 0u, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_PUBLISH,
          "the first valid level-2 update publishes the process root");
    check(agxw_page_table_root_update_action(
              old_root, entries, old_root, entries, entries, 0u) ==
              AGXW_ROOT_UPDATE_PUBLISH,
          "an idempotent update of the published root remains publishable");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_PUBLISH,
          "a replacement root publishes desired state without moving contexts");
    check(agxw_page_table_root_update_action(
              new_root, entries, old_root, entries, entries, 0u) ==
              AGXW_ROOT_UPDATE_KEEP,
          "an ordinary late old-root update cannot oscillate desired state");

    check(agxw_page_table_root_update_action(
              0u, entries, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "an empty root with retained entry metadata is refused");
    check(agxw_page_table_root_update_action(
              old_root + AGXW_WDDM_PAGE_SIZE, entries,
              new_root, entries, entries, 1u) == AGXW_ROOT_UPDATE_REFUSE,
          "a malformed existing root is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries - 1u, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "malformed existing root geometry is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root + AGXW_WDDM_PAGE_SIZE,
              entries, entries, 1u) == AGXW_ROOT_UPDATE_REFUSE,
          "an unaligned update root is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, UINT64_C(1) << 48,
              entries, entries, 1u) == AGXW_ROOT_UPDATE_REFUSE,
          "an update root outside the physical aperture is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root, entries - 1u, entries, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "an update with the wrong root geometry is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root, entries, 0u, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "a missing expected root geometry is refused");
}

static void test_historical_root_match(void)
{
    const uint64_t desired = UINT64_C(0x800000);
    const uint64_t page = 20u;
    const uint64_t offset = page * AGXW_WDDM_PAGE_SIZE;

    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) != 0,
          "exact unbound owner-qualified historical root matches");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, 0u, 0u, 1u, 0u, 0u,
              0u, 1u, 1u, desired, desired) != 0,
          "aperture page zero is retained by its nonzero generation");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 1u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0,
          "a live mapping overlap forbids historical reuse");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 0u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 1u, 0u,
                  page, 9u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 1u,
                  page, 9u, 1u, desired, desired) == 0,
          "free prepared and rebound shadows cannot match history");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
              page, 0u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
                  page + 1u, 9u, 1u, desired, desired) == 0,
          "missing generation and foreign aperture page are rejected");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
              page, 9u, 0u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
                  page, 9u, 1u, desired + AGXW_PAGE_SIZE,
                  desired) == 0,
          "foreign owner and wrong hardware root are rejected");
    check(agxw_page_table_historical_root_match(
              0u, offset, 0u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  2u, offset, 0u, 1u, 0u, 0u,
                  page, 9u, 1u, desired, desired) == 0,
          "only Segment-1 historical identities are eligible");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, UINT64_MAX, 0u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0,
          "overflowing historical offsets fail closed");
}

static void test_flush_tlb_slot_action(void)
{
    const uint32_t vm_id = 7u;
    const uint64_t root = UINT64_C(0x800000);

    check(agxw_flush_tlb_slot_action(
              1u, 0u, 0u, vm_id, 0u, 1u, 0u, 0u, 0u, root) ==
              AGXW_FLUSH_SLOT_SKIP,
          "a consistently free VM/backend slot is skipped");
    check(agxw_flush_tlb_slot_action(
              1u, 0u, vm_id, vm_id, 0u, 1u, 0u, 0u, 0u, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a free slot with stale VM identity escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              1u, 0u, 0u, vm_id, 1u, 1u, 0u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a backend context without a VM owner escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 0u, vm_id, vm_id, 1u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a transitional VM slot escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id + 1u, vm_id, 1u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a mismatched VM identity escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 0u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a missing backend context escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 0u,
              root + AGXW_WDDM_PAGE_SIZE, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a malformed backend root escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 0u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_SKIP,
          "a healthy VM owned by another process is skipped");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 1u, root, root) ==
              AGXW_FLUSH_SLOT_SKIP,
          "a temporary driver-owned root cannot cache the VidMm root");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 0u,
              root + AGXW_PAGE_SIZE, root) == AGXW_FLUSH_SLOT_SKIP,
          "a different healthy process root is skipped");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_TARGET,
          "an exact process/root VM is targeted");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 0u, 0u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_TARGET,
          "a process-neutral flush targets an exact root");
}

static void test_prot_mapping(void)
{
    struct agxw_dxgk_pte p = make_pte(0x100000);
    struct ntasi_agx_uat_prot prot;
    uint64_t encoded = 0;

    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "baseline prot derived");
    check(prot.os == 1 && prot.ap == 2 && prot.uxn == 1 && prot.pxn == 0 &&
              prot.attridx == 2 && prot.sh == 0 && prot.ng == 1,
          "default uses the exact Asahi GPU-RW user class");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                    UINT64_C(0x100000), &prot, &encoded) ==
                  NTASI_AGX_UAT_OK &&
              encoded == UINT64_C(0x00c0000000100c8b) &&
              ntasi_agx_uat_perm_gpu(encoded) ==
                  (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
          "default leaf has exact GPU-RW encoding");

    p.cache_coherent = 0;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "uncached prot derived");
    check(prot.attridx == 2 && prot.sh == 0,
          "DXGK CacheCoherent does not alter the proven AGX user class");

    p = make_pte(0x100000);
    p.read_only = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "read-only prot derived");
    check(prot.ap == 2 && prot.uxn == 0 && prot.pxn == 0,
          "ReadOnly maps to the exact Asahi GPU-RO matrix entry");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                    UINT64_C(0x100000), &prot, &encoded) ==
                  NTASI_AGX_UAT_OK &&
              encoded == UINT64_C(0x0080000000100c8b) &&
              ntasi_agx_uat_perm_gpu(encoded) == NTASI_AGX_UAT_PERM_R,
          "read-only USC-compatible leaf is actually GPU-readable");

    /* USC is a validated WDDM VA-range contract, not a separate interpretation
     * of AGX's combined permission-matrix bits. */
    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_USC, &prot) == 0,
          "USC prot derived");
    check(prot.ap == 2 && prot.uxn == 1 && prot.pxn == 0 &&
              ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                        UINT64_C(0x100000), &prot,
                                        &encoded) == NTASI_AGX_UAT_OK &&
              ntasi_agx_uat_perm_gpu(encoded) ==
                  (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
          "USC uses the same GPU-readable user protection matrix");

    /* Contradiction: executable and NoExecute at once. */
    p.no_execute = 1;
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_USC, &prot) == -1,
          "USC + NoExecute is a contradiction and is refused");

    /* WRITE_ONLY cannot combine with ReadOnly. */
    p = make_pte(0x100000);
    p.read_only = 1;
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_WRITE_ONLY, &prot) == -1,
          "write-only + read-only is refused");

    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_WRITE_ONLY, &prot) == 0 &&
              prot.ap == 2 && prot.uxn == 0 && prot.pxn == 1 &&
              ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                        UINT64_C(0x100000), &prot,
                                        &encoded) == NTASI_AGX_UAT_OK &&
              encoded == UINT64_C(0x00a0000000100c8b) &&
              ntasi_agx_uat_perm_gpu(encoded) == NTASI_AGX_UAT_PERM_W,
          "write-only maps to the exact Asahi GPU-WO matrix entry");

    /* Rejections. */
    p = make_pte(0x100000);
    p.valid = 0;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1, "invalid PTE refused");

    p = make_pte(0x100000);
    p.segment = AGXW_SEGMENT_APERTURE;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "an unresolved aperture offset is refused by the portable core");

    p = make_pte(0x100000);
    p.large_page = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "LargePage is refused -- we report LargePageSupported = 0");

    p = make_pte(0x100000);
    p.zero = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "Zero is refused -- we report ZeroInPteSupported = 0");

    p = make_pte(0x100000);
    p.physical_adapter_index = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "a linked-adapter PTE is refused on the single-adapter driver");

    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, UINT64_C(1) << 40, &prot) == -1,
          "unknown DriverProtection bit refused");
    check(agxw_pte_prot_from_dxgk(NULL, 0, &prot) == -1, "NULL pte refused");
    check(agxw_pte_prot_from_dxgk(&p, 0, NULL) == -1, "NULL out refused");
}

static void test_update_protection_canonicalization(void)
{
    uint32_t reason = UINT32_MAX;
    uint64_t effective;

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC | AGXW_VAPROT_SINGLE_PAGE,
        AGXW_HONEYKRISP_ZERO_PAGE_BASE,
        AGXW_HONEYKRISP_ZERO_PAGE_SPAN,
        0u, 0u, 0u, &reason);
    check(effective == AGXW_VAPROT_SINGLE_PAGE &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_FIXED_ZERO,
          "the complete Honeykrisp zero anchor is intrinsically non-USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        AGXW_HONEYKRISP_ZERO_PAGE_BASE + AGXW_PAGE_SIZE,
        AGXW_PAGE_SIZE,
        0u, 0u, 0u, &reason);
    check(effective == 0u &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_FIXED_ZERO,
          "a contained zero-anchor subrange does not require a live context");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        AGXW_HONEYKRISP_ZERO_PAGE_BASE +
            AGXW_HONEYKRISP_ZERO_PAGE_SPAN - AGXW_PAGE_SIZE,
        AGXW_PAGE_SIZE * 2u,
        0u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "a range crossing the 64-KiB zero anchor stays USC without proof");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC | AGXW_VAPROT_WRITE_ONLY,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        2u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_WRITE_ONLY &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_OUTSIDE_LIVE_USC,
          "a complete disjoint same-process inventory strips only USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1100000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        1u, 1u, 1u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "an update overlapping a live USC window preserves USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        0u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "no same-process live context means USC is preserved");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        1u, 0u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "an incomplete or malformed context inventory preserves USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_WRITE_ONLY,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        1u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_WRITE_ONLY &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "a non-USC protection is unchanged");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1300000000), 0u,
        1u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "a malformed update span preserves USC");

    check(agxw_update_protection_canonicalize(
              AGXW_VAPROT_USC,
              AGXW_HONEYKRISP_ZERO_PAGE_BASE,
              AGXW_HONEYKRISP_ZERO_PAGE_SPAN,
              0u, 0u, 0u, NULL) == 0u,
          "the canonicalizer permits an omitted reason output");
}

static void test_native_16k_group(void)
{
    struct agxw_dxgk_pte g[1];
    uint64_t pte = 0;
    uint64_t paddr = 0;
    struct ntasi_agx_uat_prot prot;

    g[0] = make_pte(0x200000);
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_NATIVE_16K, 0, &pte) == 0,
          "a native 16 KiB group encodes");

    /* Decode through the core that owns the layout, rather than comparing to a
     * constant we might have derived from the same wrong assumption. */
    check(ntasi_agx_uat_pte_valid_page(pte), "encoded leaf PTE is a valid page");
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, pte, &paddr,
                                   &prot) == NTASI_AGX_UAT_OK,
          "encoded PTE decodes");
    check(paddr == 0x200000, "decoded physical address round-trips");
    check(paddr != (UINT64_C(0x200000) << 12),
          "portable reconstructed byte address is not shifted again");
    check(prot.os == 1 && prot.ng == 1, "decoded ownership round-trips");
    check(prot.ap == 2 && prot.uxn == 1 && prot.pxn == 0 &&
              prot.attridx == 2 && prot.sh == 0,
          "decoded GPU-RW user protection round-trips");
}

static void test_4k_coalescing(void)
{
    struct agxw_dxgk_pte g[AGXW_PTE_GROUP_COALESCE_4K];
    uint64_t pte = 0;
    uint64_t paddr = 0;
    struct ntasi_agx_uat_prot prot;

    /* Four physically contiguous 4 KiB pages -> one 16 KiB UAT PTE. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "four contiguous 4 KiB PTEs coalesce");
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, pte, &paddr,
                                   &prot) == NTASI_AGX_UAT_OK,
          "coalesced PTE decodes");
    check(paddr == 0x400000, "coalesced PTE points at the group's base page");

    /* CacheCoherent is a DXGK policy field, not an AGX user-UAT MAIR selector.
     * A complete Segment0 group always uses Asahi's Shared/uncached class. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[0].cache_coherent = 0;
    g[1].cache_coherent = 0;
    g[2].cache_coherent = 0;
    g[3].cache_coherent = 0;
    check(agxw_pte_group_coalesce(
              g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "a non-coherent Segment0 leaf group encodes");
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, pte,
                                   &paddr, &prot) == NTASI_AGX_UAT_OK &&
              prot.attridx == 2 && prot.sh == 0,
          "non-coherent Segment0 leaves retain the shared AGX user class");

    /* THE safety check. A discontiguous group must never be coalesced: doing so
     * would map three physical pages the caller never asked for. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[2].page_address += 4096u;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a physically discontiguous group is REFUSED, not silently coalesced");

    /* Differing attributes within a group cannot be represented by one PTE. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[1].read_only = 1;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a group with mixed protections is refused");

    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[3].cache_coherent = 0;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "mixed DXGK cache hints encode identically under AGX user policy");

    /* Mixed valid/invalid: VidMm mapping finer than the UAT can express. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[2].valid = 0;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a partially-valid group is refused");

    /* An all-invalid group is a legitimate unmap. */
    memset(g, 0, sizeof(g));
    pte = 0xdeadbeef;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "an all-invalid group is a legitimate unmap");
    check(pte == 0, "unmap produces a zero PTE");

    memset(g, 0, sizeof(g));
    g[0].zero = 1;
    check(agxw_pte_group_coalesce(
              g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "an invalid Zero PTE is still refused under the advertised caps");

    /* A 16 KiB-misaligned physical base cannot be expressed by the UAT OFFSET
     * field at all. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[0].page_address = 0x401000;
    g[1].page_address = 0x402000;
    g[2].page_address = 0x403000;
    g[3].page_address = 0x404000;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a 16 KiB-misaligned contiguous group is refused");

    /* Bad arguments. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    check(agxw_pte_group_coalesce(g, 2, 0, &pte) == -1, "group size 2 refused");
    check(agxw_pte_group_coalesce(g, 0, 0, &pte) == -1, "group size 0 refused");
    check(agxw_pte_group_coalesce(NULL, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "NULL group refused");
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, NULL) == -1,
          "NULL out refused");
}

static void test_paging_dma_twin_leaf_spans(void)
{
    const uint64_t limit = UINT64_C(1) << 48;
    const uint64_t twin = UINT64_C(0x800000);
    struct agxw_dxgk_pte entries[16];
    uint32_t index;

    /* Exact .835 failure record. Its source happened to be contiguous, but
     * the hardware mapping uses the process-owned twin and cannot rely on
     * that incidental Windows PFN layout. */
    fill_group(entries, UINT64_C(0x1035a9d4000), 4u);
    for (index = 0u; index < 4u; index++)
        entries[index].no_execute = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == 0,
          "the measured four-PTE native scheduler mapping is accepted");

    fill_group(entries, UINT64_C(0x400000), 16u);
    for (index = 0u; index < 16u; index++)
        entries[index].page_address += (uint64_t)index * 4096u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 16u, 0u, UINT64_C(0x04000000),
              twin, limit) == 0,
          "the measured sixteen-PTE discontiguous scheduler mapping is accepted");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 16u, 8176u, UINT64_C(0x01ff0000),
              twin, limit) == 0,
          "the final aligned sixteen-PTE logical span is accepted");

    fill_group(entries, UINT64_C(0x500000), 4u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == 0,
          "a nonzero aligned four-PTE logical span is accepted");
    /* Exact .839 first source PA is 0x2000 into a native granule. The other
     * identities remain deliberately discontiguous because none is encoded. */
    entries[0].page_address = UINT64_C(0x100416e2000);
    entries[1].page_address = UINT64_C(0x100416f0000);
    entries[2].page_address = UINT64_C(0x10041703000);
    entries[3].page_address = UINT64_C(0x10041714000);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == 0,
          "discontiguous four-PTE source PFNs resolve through the twin");

    fill_group(entries, UINT64_C(0x501000), 4u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == 0,
          "a merely 4-KiB-aligned source resolves through the native twin");
    fill_group(entries, UINT64_C(0x500000), 4u);
    entries[1].read_only = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == -1,
          "mixed four-PTE protections are rejected");

    fill_group(entries, UINT64_C(0x400000), 16u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 8u, 0u, UINT64_C(0x04000000),
              twin, limit) == -1 &&
              agxw_paging_dma_twin_leaf_span_validate(
                  entries, 1u, 0u, UINT64_C(0x04000000),
                  twin, limit) == -1,
          "unmeasured paging-DMA entry counts are rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 2u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "a partial logical group is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "a mismatched virtual-address index is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02001000),
              twin, limit) == -1,
          "a non-native-aligned virtual address is rejected");

    entries[0].valid = 0u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "an invalid source PTE is rejected");
    entries[0] = make_pte(UINT64_C(0x400000));
    entries[0].segment = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "an unresolved segment offset is rejected");
    entries[0] = make_pte(UINT64_C(0x400000));
    entries[0].page_table_page_size = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "an unexpected source page-size class is rejected");

    fill_group(entries, UINT64_C(0x400000), 4u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin + 4096u, limit) == -1,
          "a misaligned process twin is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, twin + UINT64_C(0x8000)) == -1,
          "a truncated 64-KiB process twin is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              NULL, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1 &&
              agxw_paging_dma_twin_leaf_span_validate(
                  entries, 4u, 0u, UINT64_C(0x02000000),
                  twin, 0u) == -1,
          "invalid paging-DMA validator arguments are rejected");
}

static void test_64k_expansion(void)
{
    struct agxw_dxgk_pte p = make_pte(UINT64_C(0x800000));
    uint64_t encoded[AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE];
    uint32_t index;

    check(agxw_pte_expand_64k(&p, 0u, encoded) == 0,
          "a 64 KiB VidMm PTE expands into native AGX entries");
    for (index = 0u; index < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE; index++) {
        uint64_t paddr = 0u;
        struct ntasi_agx_uat_prot prot;

        check(ntasi_agx_uat_pte_decode(
                  &ntasi_agx_uat_params_g13g14, encoded[index],
                  &paddr, &prot) == NTASI_AGX_UAT_OK,
              "each expanded AGX PTE decodes");
        check(paddr == UINT64_C(0x800000) +
                           (uint64_t)index * AGXW_PAGE_SIZE,
              "expanded AGX PTE names the matching 16 KiB subpage");
    }

    p.page_address += AGXW_PAGE_SIZE;
    check(agxw_pte_expand_64k(&p, 0u, encoded) == -1,
          "a 64 KiB-misaligned physical base is refused");
    memset(&p, 0, sizeof(p));
    memset(encoded, 0xa5, sizeof(encoded));
    check(agxw_pte_expand_64k(&p, 0u, encoded) == 0,
          "an invalid 64 KiB PTE expands as an unmap");
    for (index = 0u; index < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE; index++) {
        check(encoded[index] == 0u,
              "every native subpage is cleared by a 64 KiB unmap");
    }
    check(agxw_pte_expand_64k(NULL, 0u, encoded) == -1,
          "NULL 64 KiB input is refused");
    check(agxw_pte_expand_64k(&p, 0u, NULL) == -1,
          "NULL 64 KiB output is refused");
}

static void test_nonleaf_table_entries(void)
{
    struct agxw_dxgk_pte p = make_pte(0x800000);
    uint64_t encoded = UINT64_MAX;

    p.cache_coherent = 0;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == 0,
          "a level-1 table pointer encodes");
    check(encoded == (UINT64_C(0x800000) | NTASI_AGX_UAT_PTE_TYPE |
                      NTASI_AGX_UAT_PTE_VALID),
          "table pointer contains only base, TYPE and VALID");

    p.valid = 0;
    check(agxw_table_pte_from_dxgk(&p, 2, 0, &encoded) == 0,
          "an invalid upper-level PTE clears the descriptor");
    check(encoded == 0, "invalid table pointer becomes zero");

    p = make_pte(0x801000);
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == -1,
          "a 4 KiB-aligned but non-16 KiB table is refused");
    p = make_pte(0x800000);
    p.page_table_page_size = 1;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == 0,
          "a level-1 pointer may select the 64 KiB leaf format");
    check(encoded == (UINT64_C(0x800000) | NTASI_AGX_UAT_PTE_TYPE |
                      NTASI_AGX_UAT_PTE_VALID),
          "the AGX table pointer does not encode VidMm's leaf selector");
    check(agxw_table_pte_from_dxgk(&p, 2, 0, &encoded) == -1,
          "the 64 KiB leaf selector is refused above level 1");
    p.page_table_page_size = 2;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == -1,
          "an unknown leaf-table selector is refused");
    p = make_pte(0x800000);
    p.physical_adapter_index = 1;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == -1,
          "a cross-adapter table pointer is refused");
    p = make_pte(0x800000);
    check(agxw_table_pte_from_dxgk(&p, 0, 0, &encoded) == -1,
          "the table helper refuses a leaf level");
    check(agxw_table_pte_from_dxgk(&p, 3, 0, &encoded) == -1,
          "the table helper refuses an out-of-range level");
    check(agxw_table_pte_from_dxgk(&p, 1, AGXW_VAPROT_USC,
                                   &encoded) == -1,
          "driver leaf protection on a table pointer is refused");
}

static void test_update_validate(void)
{
    const uint32_t n16 = AGXW_PTE_GROUP_NATIVE_16K;
    const uint32_t n4 = AGXW_PTE_GROUP_COALESCE_4K;
    uint32_t destination_index = UINT32_MAX;
    uint32_t output_count = UINT32_MAX;

    check(agxw_update_page_table_validate(0, 0, 2048, n16) == 0,
          "a full native leaf update is valid in the portable core");
    check(agxw_update_page_table_validate(0, 0, 2049, n16) == -1,
          "one entry past the native leaf table is refused");
    check(agxw_update_page_table_validate(2, 0, 8, n16) == 0,
          "a full root update is valid");
    check(agxw_update_page_table_validate(2, 0, 9, n16) == -1,
          "one entry past the root table is refused");
    check(agxw_update_page_table_validate(3, 0, 1, n16) == -1,
          "an invalid level is refused");
    check(agxw_update_page_table_validate(0, 0, 0, n16) == -1,
          "a zero-count update is refused");

    /* Coalescing mode: partial groups would leave a torn UAT entry the
     * firmware could walk between our two writes. */
    check(agxw_update_page_table_validate(0, 0, 4, n4) == 0,
          "an aligned coalescing update is valid");
    check(agxw_update_page_table_validate(0, 1, 4, n4) == -1,
          "a coalescing update starting mid-group is refused");
    check(agxw_update_page_table_validate(0, 0, 3, n4) == -1,
          "a coalescing update ending mid-group is refused");
    check(agxw_update_page_table_validate(0, 0, 2048 * 4, n4) == 0,
          "a full leaf table in 4 KiB units is valid");
    check(agxw_update_page_table_validate(0, 0, 2048 * 4 + 4, n4) == -1,
          "one group past the leaf table is refused");

    /* Coalescing applies to the leaf only; upper levels are table pointers. */
    check(agxw_update_page_table_validate(1, 0, 4, n4) == -1,
          "coalescing at a non-leaf level is refused");

    /* A count large enough to wrap 32-bit arithmetic must not look valid. */
    check(agxw_update_page_table_validate(0, 0xFFFFFFF0u, 0x20u, n16) == -1,
          "a wrapping index range is refused");

    check(agxw_update_page_table_validate(0, 0, 4, 3) == -1,
          "an illegal group size is refused");

    check(agxw_update_page_table_span_64k(
              0u, 512u, &destination_index, &output_count) == 0 &&
              destination_index == 0u && output_count == 2048u,
          "a full 64 KiB WDDM leaf expands over the full AGX table");
    check(agxw_update_page_table_span_64k(
              511u, 1u, &destination_index, &output_count) == 0 &&
              destination_index == 2044u && output_count == 4u,
          "the final 64 KiB leaf entry selects the final four AGX PTEs");
    check(agxw_update_page_table_span_64k(512u, 1u, NULL, NULL) == -1,
          "a 64 KiB leaf update past the 32 MiB span is refused");
    check(agxw_update_page_table_span_64k(0u, 0u, NULL, NULL) == -1,
          "a zero-length 64 KiB leaf update is refused");

    /* Windows initializes the paging-process leaf with one repeated invalid
     * PTE over logical indices 1..8191. That first-time clear may cover the
     * complete hardware groups; the ordinary strict validator must continue
     * refusing the same partial range for live mappings. */
    check(agxw_update_page_table_span(
              0, 1, 8191, n4, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 0u && output_count == 2048u,
          "the live VidMm repeated-invalid initial leaf span covers 2048 AGX entries");
    check(agxw_update_page_table_validate(0, 1, 8191, n4) == -1,
          "the same partial leaf range remains illegal without initial-clear proof");
    check(agxw_update_page_table_span(
              0, 8191, 1, n4, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 2047u && output_count == 1u,
          "a proved initial clear of the final logical PTE touches one AGX entry");
    check(agxw_update_page_table_span(
              0, 8191, 2, n4, 1u,
              &destination_index, &output_count) == -1,
          "partial initial-clear permission never bypasses the leaf range bound");

    /* Exact Windows 26200 paging-process callback captured on J414s. The
     * initial invalid clear is allowed to name the paging scratch VA, while a
     * live update at the same out-of-range/misaligned address remains illegal. */
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x200000001000), 8191u,
              AGXW_WDDM_PAGE_SIZE, 1u) == 0,
          "the live partial initial clear accepts VidMm's paging scratch VA");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x200000001000), 8191u,
              AGXW_WDDM_PAGE_SIZE, 0u) == -1,
          "a normal update cannot use the paging scratch VA exception");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000000004000), 4u,
              AGXW_WDDM_PAGE_SIZE, 0u) == 0,
          "a normal in-range 16 KiB-aligned leaf span is valid");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000000001000), 4u,
              AGXW_WDDM_PAGE_SIZE, 0u) == -1,
          "a normal 4 KiB-offset leaf span remains illegal");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x200000001001), 8191u,
              AGXW_WDDM_PAGE_SIZE, 1u) == -1,
          "the initial-clear exception still requires WDDM page alignment");
    check(agxw_leaf_update_va_validate(
              UINT64_MAX - UINT64_C(0xfff), 2u,
              AGXW_WDDM_PAGE_SIZE, 1u) == -1,
          "the initial-clear exception cannot wrap its virtual range");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000001000000), 4u,
              AGXW_WDDM_LARGE_PAGE_SIZE, 0u) == 0,
          "a 64 KiB leaf update validates its 64 KiB VA span");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000001004000), 1u,
              AGXW_WDDM_LARGE_PAGE_SIZE, 0u) == -1,
          "a 64 KiB leaf update refuses a native-only aligned VA");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000001000000), 1u,
              AGXW_WDDM_LARGE_PAGE_SIZE, 1u) == -1,
          "the 4 KiB initial-clear exception cannot label a 64 KiB update");

    /* Exact allocationless table-page leaf mapping captured from Windows
     * 26200 after the paging-process initial clear. The wrapper resolves the
     * canonical 4 KiB PFN to an existing contiguous 16 KiB hardware twin. */
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 0u, 1u, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 0u && output_count == 1u,
          "the live one-PTE allocationless table mapping is admitted");
    check(agxw_initial_table_leaf_span(
              0u, 4u, 1u, 1u, 0u, 1u, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 1u && output_count == 1u,
          "an aligned later table mapping selects the matching AGX leaf");
    check(agxw_initial_table_leaf_span(
              1u, 0u, 1u, 1u, 0u, 1u, 1u, NULL, NULL) == -1,
          "the allocationless exception is leaf-only");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 0u, 0u, 1u, 1u, NULL, NULL) == -1,
          "a non-initial mapping cannot use the exception");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 1u, 1u, 1u, NULL, NULL) == -1,
          "a repeated mapping cannot use the exception");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 0u, 0u, 1u, NULL, NULL) == -1,
          "an allocation-backed PTE stays on the ordinary mapping path");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 0u, 1u, 0u, NULL, NULL) == -1,
          "an invalid PTE is not a table-page mapping");
    check(agxw_initial_table_leaf_span(
              0u, 1u, 1u, 1u, 0u, 1u, 1u, NULL, NULL) == -1,
          "a table mapping cannot begin inside an AGX leaf group");
    check(agxw_initial_table_leaf_span(
              0u, 8192u, 1u, 1u, 0u, 1u, 1u, NULL, NULL) == -1,
          "a table mapping cannot exceed the logical leaf range");
}

static void test_shadow_unmap_classification(void)
{
    check(agxw_page_table_shadow_unmap_classify(20u, 20u, 4u) ==
              AGXW_SHADOW_UNMAP_CONTAINED,
          "an exact four-page shadow unmap transfers ownership");
    check(agxw_page_table_shadow_unmap_classify(20u, 16u, 12u) ==
              AGXW_SHADOW_UNMAP_CONTAINED,
          "an enclosing unmap transfers the whole shadow");
    check(agxw_page_table_shadow_unmap_classify(20u, 0u, 20u) ==
              AGXW_SHADOW_UNMAP_DISJOINT,
          "a range ending at the shadow start is disjoint");
    check(agxw_page_table_shadow_unmap_classify(20u, 24u, 4u) ==
              AGXW_SHADOW_UNMAP_DISJOINT,
          "a range starting at the shadow end is disjoint");
    check(agxw_page_table_shadow_unmap_classify(20u, 20u, 3u) ==
              AGXW_SHADOW_UNMAP_PARTIAL,
          "removing only the first three pages is refused");
    check(agxw_page_table_shadow_unmap_classify(20u, 21u, 3u) ==
              AGXW_SHADOW_UNMAP_PARTIAL,
          "removing only the last three pages is refused");
    check(agxw_page_table_shadow_unmap_classify(20u, 20u, 0u) ==
              AGXW_SHADOW_UNMAP_PARTIAL,
          "a zero-sized ownership transaction is refused");
    check(agxw_page_table_shadow_unmap_classify(
              20u, UINT64_MAX - 1u, 4u) == AGXW_SHADOW_UNMAP_PARTIAL,
          "an overflowing unmap range is refused");
}

static void test_shadow_owner_reuse(void)
{
    check(agxw_page_table_shadow_owner_action(
              0u, 0x20u, 0u, 0u, 0u) == AGXW_SHADOW_OWNER_REUSE,
          "an unassigned provisional shadow is adopted");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x20u, 1u, 3u, 2u) == AGXW_SHADOW_OWNER_REUSE,
          "the same process always reuses its shadow");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0u, 0u, 0u, 0u) == AGXW_SHADOW_OWNER_REUSE,
          "a system lookup does not steal a process shadow");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 0u, 0u, 0u) == AGXW_SHADOW_OWNER_RECLAIM,
          "an unreachable unbound twin is reclaimed after PFN reuse");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 1u, 0u, 0u) == AGXW_SHADOW_OWNER_COEXIST,
          "an MDL-bound twin coexists across process-local PFN reuse");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 0u, 1u, 0u) == AGXW_SHADOW_OWNER_COEXIST,
          "a device-reachable twin coexists with the new owner");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 0u, 0u, 1u) == AGXW_SHADOW_OWNER_COEXIST,
          "a VM-reachable twin coexists with the new owner");
}

static void test_page_table_transaction_fault_injection(void)
{
    uint32_t fault_after;

    check(agxw_page_table_transaction_fault_hit(0u, 1u) == 0,
          "zero disables table-transaction fault injection");
    check(agxw_page_table_transaction_fault_hit(3u, 0u) == 0,
          "the zero preparation ordinal never faults");
    for (fault_after = 1u; fault_after <= 64u; fault_after++) {
        uint32_t ordinal;
        uint32_t prepared = 0u;
        uint32_t published = 7u;

        for (ordinal = 1u; ordinal <= 64u; ordinal++) {
            if (agxw_page_table_transaction_fault_hit(
                    fault_after, ordinal) != 0) {
                /* Kernel abort returns every prepared reserve object before
                 * publishing the live hierarchy. Model the invariant at
                 * every deterministic kth-resource boundary. */
                prepared = 0u;
                break;
            }
            prepared++;
        }
        check(ordinal == fault_after && prepared == 0u && published == 7u,
              "kth-resource abort preserves the complete old hierarchy");
    }
    check(agxw_page_table_transaction_fault_hit(65u, 64u) == 0,
          "a fault beyond the request does not perturb successful commit");
}

/* ---- MAP/UNMAP_APERTURE_SEGMENT bookkeeping (FAILURE-MODES-aperture-map.md) ----
 * A model of the KMD's aperture ledger driven through the same core plans and
 * apply the KMD uses (AgxwMapApertureSegment, AgxwUnmapApertureSegment), in
 * the KMD's order. Not modelled: the KMD-only checks (owner busy, display
 * reference, page-table shadows). Every case reports itself; the suite fails
 * if any does. */
#define AP_CAP 256u
struct ap_slot {
    uint64_t offset;
    uint64_t pages;
    uint64_t alloc_page_offset;
    uint64_t dummy_page;
    uint64_t device; /* the device the MAP named */
    uint64_t stamp;  /* the allocation's never-reused number */
    uint64_t first_page; /* the physical page the range starts at */
    uint32_t tag; /* the allocation handle; 0 for none */
    uint32_t flags;
    uint8_t in_use;
    uint8_t dummy;
};
/* One MAP_APERTURE_SEGMENT request. */
struct ap_request {
    uint64_t offset;
    uint64_t pages;
    uint64_t alloc; /* the MDL offset: the allocation page the range starts at */
    uint64_t device;
    uint64_t stamp;
    uint64_t first_page;
    uint32_t tag;
    uint32_t flags;
};
struct ap_ledger {
    struct ap_slot s[AP_CAP];
    uint32_t capacity;
    uint32_t count;
};

static void ap_read(void *context, uint32_t index, struct agxw_aperture_entry *out)
{
    const struct ap_ledger *l = (const struct ap_ledger *)context;

    out->offset = l->s[index].offset;
    out->pages = l->s[index].pages;
    out->owner_device = l->s[index].device;
    out->owner_allocation = l->s[index].tag;
    out->dummy_page = l->s[index].dummy_page;
    out->in_use = l->s[index].in_use;
    out->dummy = l->s[index].dummy;
}

static void ap_copy(void *context, uint32_t from, uint32_t to)
{
    struct ap_ledger *l = (struct ap_ledger *)context;

    l->s[to] = l->s[from];
    l->count++;
}

static void ap_keep(void *context, uint32_t index, uint64_t offset, uint64_t pages)
{
    struct ap_ledger *l = (struct ap_ledger *)context;

    l->s[index].alloc_page_offset += offset - l->s[index].offset;
    l->s[index].offset = offset;
    l->s[index].pages = pages;
}

static void ap_release(void *context, uint32_t index)
{
    struct ap_ledger *l = (struct ap_ledger *)context;

    memset(&l->s[index], 0, sizeof(l->s[index]));
    l->count--;
}

static void ap_init(struct ap_ledger *l, uint32_t capacity)
{
    memset(l, 0, sizeof(*l));
    l->capacity = capacity;
}

static void ap_ops(struct ap_ledger *l, struct agxw_aperture_ledger_ops *ops)
{
    ops->context = l;
    ops->capacity = l->capacity;
    ops->read = ap_read;
    ops->copy = ap_copy;
    ops->keep = ap_keep;
    ops->release = ap_release;
}

/* AgxwMapApertureSegment's sequence: 1 mapped, 2 exact replay (at most the
 * owner changes), 0 refused (no change; *differs says what kept it from
 * being a replay, when the one overlap was live). */
static int ap_map_request(struct ap_ledger *l, const struct ap_request *r, uint32_t *differs)
{
    const uint64_t offset = r->offset, pages = r->pages;
    struct agxw_aperture_ledger_ops ops;
    struct agxw_aperture_map_plan plan;
    struct ap_slot *s;
    int result;

    ap_ops(l, &ops);
    *differs = 0u;
    result = agxw_aperture_map_plan(&ops, offset, pages, &plan);
    if (result == AGXW_APERTURE_MAP_REPLAY) {
        struct agxw_aperture_identity entry, request;

        s = &l->s[plan.live_index];
        entry.offset = s->offset;
        entry.pages = s->pages;
        entry.device = s->device;
        entry.allocation = s->tag;
        entry.stamp = s->stamp;
        entry.flags = s->flags;
        request.offset = offset;
        request.pages = pages;
        request.device = r->device;
        request.allocation = r->tag;
        request.stamp = r->stamp;
        request.flags = r->flags;
        *differs = agxw_aperture_replay_differs(&entry, &request,
                                                s->first_page == r->first_page);
        if (*differs != 0u)
            return 0;
        s->device = r->device;
        return 2;
    }
    if (result != AGXW_APERTURE_MAP_OK)
        return 0;
    agxw_aperture_map_apply(&ops, offset, pages, &plan);
    if (plan.new_slot_fresh)
        l->count++;
    s = &l->s[plan.new_slot];
    memset(s, 0, sizeof(*s));
    s->offset = offset;
    s->pages = pages;
    s->alloc_page_offset = r->alloc;
    s->device = r->device;
    s->stamp = r->stamp;
    s->first_page = r->first_page;
    s->tag = r->tag;
    s->flags = r->flags;
    s->in_use = 1u;
    return 1;
}

/* The request of one device whose allocations are never recycled. */
static int ap_map_at(struct ap_ledger *l, uint64_t offset, uint64_t pages, uint32_t tag,
                     uint64_t alloc)
{
    struct ap_request r;
    uint32_t differs;

    memset(&r, 0, sizeof(r));
    r.offset = offset;
    r.pages = pages;
    r.alloc = alloc;
    r.stamp = tag;
    r.tag = tag;
    return ap_map_request(l, &r, &differs);
}

static int ap_map(struct ap_ledger *l, uint64_t offset, uint64_t pages, uint32_t tag)
{
    return ap_map_at(l, offset, pages, tag, 0u);
}

/* AgxwUnmapApertureSegment's sequence: 1 the range is now one dummy, 2
 * success with no change, 0 refused (no change). `tag` is the request's
 * allocation handle (0: none), `dummy_page` its dummy page. */
static int ap_unmap_by(struct ap_ledger *l, uint64_t offset, uint64_t pages, uint32_t tag,
                       uint64_t dummy_page)
{
    struct agxw_aperture_ledger_ops ops;
    struct agxw_aperture_map_plan plan;
    struct ap_slot *s;
    int result;

    ap_ops(l, &ops);
    result = agxw_aperture_unmap_plan(&ops, offset, pages, 0u, tag, dummy_page, &plan);
    if (result == AGXW_APERTURE_UNMAP_NOTHING)
        return 2;
    if (result != AGXW_APERTURE_MAP_OK)
        return 0;
    agxw_aperture_map_apply(&ops, offset, pages, &plan);
    if (plan.new_slot_fresh)
        l->count++;
    s = &l->s[plan.new_slot];
    memset(s, 0, sizeof(*s));
    s->offset = offset;
    s->pages = pages;
    s->dummy_page = dummy_page;
    s->tag = tag;
    s->in_use = 1u;
    s->dummy = 1u;
    return 1;
}

static int ap_unmap(struct ap_ledger *l, uint64_t offset, uint64_t pages)
{
    return ap_unmap_by(l, offset, pages, 0u, 0u);
}

/* I1 and I2: in-use entries disjoint and non-empty; the count is exact. */
static int ap_sound(const struct ap_ledger *l)
{
    uint32_t used = 0u;

    for (uint32_t i = 0u; i < l->capacity; i++) {
        if (!l->s[i].in_use)
            continue;
        used++;
        if (l->s[i].pages == 0u)
            return 0;
        for (uint32_t j = i + 1u; j < l->capacity; j++)
            if (l->s[j].in_use && l->s[i].offset < l->s[j].offset + l->s[j].pages &&
                l->s[j].offset < l->s[i].offset + l->s[i].pages)
                return 0;
    }
    return used == l->count;
}

/* Page `page` belongs to: 0 nothing, 1 a dummy, 2 the live entry `tag`, 3 another live entry. */
static int ap_page(const struct ap_ledger *l, uint64_t page, uint32_t tag)
{
    for (uint32_t i = 0u; i < l->capacity; i++) {
        if (!l->s[i].in_use || page < l->s[i].offset ||
            page >= l->s[i].offset + l->s[i].pages)
            continue;
        if (l->s[i].dummy)
            return 1;
        return l->s[i].tag == tag ? 2 : 3;
    }
    return 0;
}

static int ap_span(const struct ap_ledger *l, uint64_t first, uint64_t end, int want,
                   uint32_t tag)
{
    for (uint64_t page = first; page < end; page++)
        if (ap_page(l, page, tag) != want)
            return 0;
    return 1;
}

static int ap_same(const struct ap_ledger *a, const struct ap_ledger *b)
{
    if (a->count != b->count || a->capacity != b->capacity)
        return 0;
    for (uint32_t i = 0u; i < a->capacity; i++)
        if (a->s[i].in_use != b->s[i].in_use || a->s[i].dummy != b->s[i].dummy ||
            a->s[i].offset != b->s[i].offset || a->s[i].pages != b->s[i].pages ||
            a->s[i].tag != b->s[i].tag || a->s[i].alloc_page_offset != b->s[i].alloc_page_offset ||
            a->s[i].device != b->s[i].device || a->s[i].stamp != b->s[i].stamp ||
            a->s[i].first_page != b->s[i].first_page || a->s[i].flags != b->s[i].flags)
            return 0;
    return 1;
}

/* What Windows was told, page by page: 0 never mapped, AP_FREED unmapped,
 * else the allocation (tag) and the allocation page it put there. */
#define AP_PAGES 256u
#define AP_FREED UINT32_MAX
struct ap_world {
    uint32_t owner[AP_PAGES];
    uint64_t alloc_page[AP_PAGES];
};

static void ap_world_map(struct ap_world *w, uint64_t offset, uint64_t pages, uint32_t tag,
                         uint64_t alloc)
{
    for (uint64_t i = 0u; i < pages && offset + i < AP_PAGES; i++) {
        w->owner[offset + i] = tag;
        w->alloc_page[offset + i] = alloc + i;
    }
}

static void ap_world_unmap(struct ap_world *w, uint64_t offset, uint64_t pages)
{
    for (uint64_t i = 0u; i < pages && offset + i < AP_PAGES; i++) {
        w->owner[offset + i] = AP_FREED;
        w->alloc_page[offset + i] = 0u;
    }
}

/* The ledger agrees with Windows: sound; every page Windows has mapped is in
 * one live entry of that allocation that names the same allocation page
 * (AllocationPageOffset included); no live entry for a page Windows was told
 * is free or never mapped. */
static int ap_agrees(const struct ap_ledger *l, const struct ap_world *w)
{
    if (!ap_sound(l))
        return 0;
    for (uint64_t page = 0u; page < AP_PAGES; page++) {
        const struct ap_slot *found = NULL;

        for (uint32_t i = 0u; i < l->capacity; i++)
            if (l->s[i].in_use && page >= l->s[i].offset &&
                page < l->s[i].offset + l->s[i].pages)
                found = &l->s[i];
        if (w->owner[page] != 0u && w->owner[page] != AP_FREED) {
            if (found == NULL || found->dummy || found->tag != w->owner[page] ||
                found->alloc_page_offset + (page - found->offset) != w->alloc_page[page])
                return 0;
        } else if (found != NULL && !found->dummy) {
            return 0;
        }
    }
    return 1;
}

/* The source lookup's view (Memory.c's resolve from tiled mappings reads a
 * live entry's pages as allocation pages from AllocationPageOffset): the
 * aperture page holding allocation page `alloc` of `tag`, or UINT64_MAX. */
static uint64_t ap_source(const struct ap_ledger *l, uint32_t tag, uint64_t alloc)
{
    for (uint32_t i = 0u; i < l->capacity; i++)
        if (l->s[i].in_use && !l->s[i].dummy && l->s[i].tag == tag &&
            alloc >= l->s[i].alloc_page_offset &&
            alloc < l->s[i].alloc_page_offset + l->s[i].pages)
            return l->s[i].offset + (alloc - l->s[i].alloc_page_offset);
    return UINT64_MAX;
}

static int g_ap_failed;

static void ap_case(const char *name, int ok)
{
    printf("agxw-paging: aperture case %s: %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        g_ap_failed++;
}

/* The same mapping sent again. For a shared allocation the request names
 * whichever device the memory manager determined to be the owner, NULL for
 * the primary, so only the device may differ; the entry then has that owner
 * and nothing else about it changes. */
static void test_aperture_replay_owner(void)
{
    static const uint64_t owners[] = { 0xd2u, 0u, 0xd1u };
    const struct ap_request first = { 10u, 10u, 0u, 0xd1u, 41u, 7000u, 5u, 1u };
    struct ap_ledger l, before;
    struct ap_request r;
    uint32_t differs;
    int ok;

    ap_init(&l, AP_CAP);
    ok = ap_map_request(&l, &first, &differs) == 1;
    for (uint32_t i = 0u; i < sizeof(owners) / sizeof(owners[0]); i++) {
        before = l;
        r = first;
        r.device = owners[i];
        ok = ok && ap_map_request(&l, &r, &differs) == 2 && differs == 0u && ap_sound(&l) &&
             l.count == 1u && l.s[0].device == owners[i];
        before.s[0].device = owners[i];
        ok = ok && ap_same(&l, &before);
    }
    ap_case("replay under another device, or none, is accepted and changes the owner only", ok);

    /* Every other difference is refused unchanged, and named. */
    ap_init(&l, AP_CAP);
    ok = ap_map_request(&l, &first, &differs) == 1;
    before = l;
    r = first;
    r.pages = 5u;
    ok = ok && ap_map_request(&l, &r, &differs) == 0 && differs == AGXW_APERTURE_DIFFERS_RANGE;
    r = first;
    r.offset = 12u;
    ok = ok && ap_map_request(&l, &r, &differs) == 0 && differs == AGXW_APERTURE_DIFFERS_RANGE;
    r = first;
    r.tag = 6u;
    r.stamp = 42u;
    ok = ok && ap_map_request(&l, &r, &differs) == 0 && differs == AGXW_APERTURE_DIFFERS_ALLOCATION;
    r = first;
    r.stamp = 42u; /* a new allocation at a recycled handle */
    ok = ok && ap_map_request(&l, &r, &differs) == 0 && differs == AGXW_APERTURE_DIFFERS_ALLOCATION;
    r = first;
    r.tag = 0u;
    r.stamp = 0u;
    ok = ok && ap_map_request(&l, &r, &differs) == 0 && differs == AGXW_APERTURE_DIFFERS_ALLOCATION;
    r = first;
    r.flags = 0u;
    ok = ok && ap_map_request(&l, &r, &differs) == 0 && differs == AGXW_APERTURE_DIFFERS_FLAGS;
    r = first;
    r.first_page = 7001u;
    r.device = 0xd2u;
    ok = ok && ap_map_request(&l, &r, &differs) == 0 && differs == AGXW_APERTURE_DIFFERS_PAGES &&
         ap_same(&l, &before);
    ap_case("replay that differs in anything but the device is refused unchanged", ok);

    /* A named allocation nobody vouches for never matches; an allocationless
     * mapping (a system page table) replays without one. */
    ap_init(&l, AP_CAP);
    r = first;
    r.stamp = 0u;
    ok = ap_map_request(&l, &r, &differs) == 1 && ap_map_request(&l, &r, &differs) == 0 &&
         differs == AGXW_APERTURE_DIFFERS_ALLOCATION;
    ap_init(&l, AP_CAP);
    r = first;
    r.tag = 0u;
    r.stamp = 0u;
    r.device = 0u;
    ok = ok && ap_map_request(&l, &r, &differs) == 1 && ap_map_request(&l, &r, &differs) == 2;
    ap_case("replay needs the allocation's stamp, or no allocation at all", ok);
}

static void test_aperture_map_bookkeeping(void)
{
    struct ap_ledger l, before;
    int ok;

    /* The map that crosses a placeholder's edge (refused on boot 166?). */
    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_unmap(&l, 10u, 10u) == 1 &&
         ap_map(&l, 15u, 15u, 2u) == 1 && ap_sound(&l) && ap_span(&l, 10u, 15u, 1, 0u) &&
         ap_span(&l, 15u, 30u, 2, 2u) && ap_span(&l, 30u, 40u, 0, 0u);
    ap_case("map crosses a placeholder's right edge", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_unmap(&l, 10u, 10u) == 1 &&
         ap_map(&l, 5u, 10u, 2u) == 1 && ap_sound(&l) && ap_span(&l, 5u, 15u, 2, 2u) &&
         ap_span(&l, 15u, 20u, 1, 0u) && ap_span(&l, 0u, 5u, 0, 0u);
    ap_case("map crosses a placeholder's left edge", ok);

    /* The map that spans two placeholders. */
    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_map(&l, 20u, 10u, 2u) == 1 &&
         ap_unmap(&l, 10u, 10u) == 1 && ap_unmap(&l, 20u, 10u) == 1 &&
         ap_map(&l, 15u, 10u, 3u) == 1 && ap_sound(&l) && l.count == 3u &&
         ap_span(&l, 10u, 15u, 1, 0u) && ap_span(&l, 15u, 25u, 2, 3u) &&
         ap_span(&l, 25u, 30u, 1, 0u);
    ap_case("map spans two placeholders", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_map(&l, 25u, 5u, 2u) == 1 &&
         ap_unmap(&l, 10u, 10u) == 1 && ap_unmap(&l, 25u, 5u) == 1 &&
         ap_map(&l, 5u, 35u, 3u) == 1 && ap_sound(&l) && l.count == 1u &&
         ap_span(&l, 5u, 40u, 2, 3u);
    ap_case("map covers two placeholders and the gap between them", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 0u, 10u, 1u) == 1 && ap_map(&l, 20u, 10u, 2u) == 1 &&
         ap_unmap(&l, 0u, 10u) == 1 && ap_unmap(&l, 20u, 10u) == 1 &&
         ap_map(&l, 10u, 10u, 3u) == 1 && ap_sound(&l) && l.count == 3u &&
         ap_span(&l, 0u, 10u, 1, 0u) && ap_span(&l, 10u, 20u, 2, 3u) &&
         ap_span(&l, 20u, 30u, 1, 0u);
    ap_case("map between two placeholders touches both", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 30u, 1u) == 1 && ap_unmap(&l, 10u, 30u) == 1 &&
         ap_map(&l, 20u, 10u, 2u) == 1 && ap_sound(&l) && l.count == 3u &&
         ap_span(&l, 10u, 20u, 1, 0u) && ap_span(&l, 20u, 30u, 2, 2u) &&
         ap_span(&l, 30u, 40u, 1, 0u);
    ap_case("map inside one placeholder (the shape 0.20.2.0 accepts)", ok);

    /* The map that overlaps a live entry is still refused, with no change. */
    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1;
    before = l;
    ok = ok && ap_map(&l, 15u, 10u, 2u) == 0 && ap_same(&l, &before);
    ap_case("map overlapping a live entry is refused unchanged", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_map(&l, 20u, 10u, 2u) == 1 &&
         ap_unmap(&l, 20u, 10u) == 1;
    before = l;
    ok = ok && ap_map(&l, 15u, 10u, 3u) == 0 && ap_same(&l, &before);
    ap_case("map overlapping a live entry and a placeholder is refused unchanged", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1;
    before = l;
    ok = ok && ap_map(&l, 10u, 10u, 1u) == 2 && ap_same(&l, &before);
    ap_case("exact replay of a live map changes nothing", ok);
    test_aperture_replay_owner();

    /* Part of a mapped range unmapped, then remapped: inside the hole it maps;
     * across into a live remnant it is refused. */
    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 20u, 1u) == 1 && ap_unmap(&l, 15u, 5u) == 1 && ap_sound(&l) &&
         ap_map(&l, 15u, 5u, 2u) == 1 && ap_sound(&l) && ap_span(&l, 10u, 15u, 2, 1u) &&
         ap_span(&l, 15u, 20u, 2, 2u) && ap_span(&l, 20u, 30u, 2, 1u);
    ap_case("partial unmap then a remap of the hole", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 20u, 1u) == 1 && ap_unmap(&l, 15u, 5u) == 1;
    before = l;
    ok = ok && ap_map(&l, 12u, 6u, 2u) == 0 && ap_same(&l, &before);
    ap_case("partial unmap then a remap across into a live remnant is refused unchanged", ok);

    /* dwm's restarts: map, unmap, map of varying sizes over one start, beside a
     * live neighbour. The ledger stays sound and does not grow. */
    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 0u, 50u, 999u) == 1;
    for (uint32_t i = 0u; ok && i < 500u; i++) {
        uint64_t size = (uint64_t)(4u + (i * 7u) % 13u);
        ok = ap_map(&l, 100u, size, i + 1u) == 1 && ap_sound(&l) &&
             ap_span(&l, 100u, 100u + size, 2, i + 1u) && ap_unmap(&l, 100u, size) == 1 &&
             ap_sound(&l) && ap_span(&l, 0u, 50u, 2, 999u) && l.count <= 4u;
    }
    ap_case("500 cycles of map, unmap, map of varying sizes", ok);

    /* A full ledger refuses without a change; the exact refill still fits. */
    ap_init(&l, 3u);
    ok = ap_map(&l, 0u, 10u, 1u) == 1 && ap_map(&l, 20u, 10u, 2u) == 1 &&
         ap_map(&l, 40u, 10u, 3u) == 1 && ap_unmap(&l, 40u, 10u) == 1 && l.count == 3u;
    before = l;
    ok = ok && ap_map(&l, 42u, 3u, 4u) == 0 && ap_same(&l, &before) &&
         ap_map(&l, 40u, 10u, 5u) == 1 && ap_sound(&l) && l.count == 3u;
    ap_case("a full ledger refuses a split unchanged and takes an exact refill", ok);

    check(g_ap_failed == 0, "aperture map bookkeeping cases");
}

/* A small deterministic generator for the mixed sequence. */
static uint32_t ap_next(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static void test_aperture_unmap_bookkeeping(void)
{
    static struct ap_world w;
    static struct ap_ledger l, before;
    int ok;

    /* One allocation mapped in two chunks, unmapped in one call; then the
     * boot 166 route: a new map over the freed range. */
    ap_init(&l, AP_CAP);
    memset(&w, 0, sizeof(w));
    ok = ap_map_at(&l, 10u, 5u, 1u, 0u) == 1 && ap_map_at(&l, 15u, 5u, 1u, 5u) == 1;
    ap_world_map(&w, 10u, 10u, 1u, 0u);
    ok = ok && ap_agrees(&l, &w) && ap_unmap_by(&l, 10u, 10u, 1u, 0u) == 1;
    ap_world_unmap(&w, 10u, 10u);
    ok = ok && ap_agrees(&l, &w) && ap_map(&l, 12u, 6u, 2u) == 1;
    ap_world_map(&w, 12u, 6u, 2u, 0u);
    ok = ok && ap_agrees(&l, &w);
    ap_case("unmap across two live entries, then a map over the range", ok);

    ap_init(&l, AP_CAP);
    memset(&w, 0, sizeof(w));
    ok = ap_map(&l, 10u, 5u, 1u) == 1 && ap_map(&l, 15u, 5u, 2u) == 1 &&
         ap_map(&l, 20u, 5u, 3u) == 1 && ap_unmap_by(&l, 15u, 5u, 2u, 0u) == 1;
    ap_world_map(&w, 10u, 5u, 1u, 0u);
    ap_world_map(&w, 20u, 5u, 3u, 0u);
    ap_world_unmap(&w, 15u, 5u);
    ok = ok && ap_agrees(&l, &w) && ap_unmap_by(&l, 10u, 15u, 0u, 0u) == 1;
    ap_world_unmap(&w, 10u, 15u);
    ok = ok && ap_agrees(&l, &w) && l.count == 1u;
    ap_case("unmap across three entries with a placeholder between", ok);

    ap_init(&l, AP_CAP);
    memset(&w, 0, sizeof(w));
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_map(&l, 20u, 10u, 2u) == 1 &&
         ap_unmap_by(&l, 20u, 10u, 2u, 0u) == 1;
    ap_world_map(&w, 10u, 10u, 1u, 0u);
    ap_world_unmap(&w, 20u, 10u);
    ok = ok && ap_agrees(&l, &w) && ap_unmap_by(&l, 5u, 30u, 1u, 0u) == 1;
    ap_world_unmap(&w, 5u, 30u);
    ok = ok && ap_agrees(&l, &w) && l.count == 1u && ap_span(&l, 5u, 35u, 1, 0u);
    ap_case("unmap wider than what is mapped (part placeholder, part never mapped)", ok);

    ap_init(&l, AP_CAP);
    ok = ap_unmap_by(&l, 100u, 10u, 0u, 0u) == 2 && l.count == 0u;
    ap_case("unmap touching no entry succeeds with no change", ok);

    /* Other handles: Windows owns the range; the unmap is performed. */
    ap_init(&l, AP_CAP);
    memset(&w, 0, sizeof(w));
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_unmap_by(&l, 10u, 10u, 7u, 0u) == 1;
    ap_world_unmap(&w, 10u, 10u);
    ok = ok && ap_agrees(&l, &w);
    ap_init(&l, AP_CAP);
    memset(&w, 0, sizeof(w));
    ok = ok && ap_map(&l, 10u, 20u, 1u) == 1 && ap_unmap_by(&l, 15u, 5u, 7u, 0u) == 1;
    ap_world_map(&w, 10u, 20u, 1u, 0u);
    ap_world_unmap(&w, 15u, 5u);
    ok = ok && ap_agrees(&l, &w);
    ap_case("unmap whose handles differ from the entry's is performed", ok);

    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_unmap_by(&l, 10u, 10u, 1u, 5u) == 1;
    before = l;
    ok = ok && ap_unmap_by(&l, 10u, 10u, 1u, 5u) == 2 && ap_same(&l, &before) &&
         ap_unmap_by(&l, 10u, 10u, 1u, 9u) == 1 && ap_sound(&l) && l.count == 1u &&
         ap_span(&l, 10u, 20u, 1, 0u);
    for (uint32_t i = 0u; i < l.capacity; i++)
        if (l.s[i].in_use)
            ok = ok && l.s[i].dummy_page == 9u;
    ap_case("exact dummy replay changes nothing; a new dummy page rewrites it", ok);

    /* The damage read's item 1: an unmap inside placeholders that already
     * carry its dummy page changes nothing and needs no slot, even at a full
     * ledger; a different dummy page still rewrites (and needs the slots). */
    ap_init(&l, 3u);
    ok = ap_map(&l, 10u, 10u, 1u) == 1 && ap_map(&l, 20u, 10u, 2u) == 1 &&
         ap_map(&l, 40u, 5u, 3u) == 1 && ap_unmap_by(&l, 10u, 10u, 1u, 5u) == 1 &&
         ap_unmap_by(&l, 20u, 10u, 2u, 5u) == 1 && l.count == 3u;
    before = l;
    ok = ok && ap_unmap_by(&l, 13u, 4u, 1u, 5u) == 2 && ap_same(&l, &before) &&
         ap_unmap_by(&l, 15u, 10u, 0u, 5u) == 2 && ap_same(&l, &before) &&
         ap_unmap_by(&l, 13u, 4u, 1u, 6u) == 0 && ap_same(&l, &before);
    ap_case("unmap inside placeholders with the same dummy page needs no slot", ok);

    /* SetRoot after an unmap (FAILURE-MODES-user-present-path-2.md Q11): the
     * history resolver asks every ledger entry whether it blocks the formerly
     * bound root's pages. A placeholder left by the unmap does not; a live
     * entry over those pages (another allocation mapped there) does. */
    ap_init(&l, AP_CAP);
    ok = ap_map(&l, 100u, 4u, 0u) == 1 && ap_map(&l, 0u, 10u, 5u) == 1 &&
         ap_unmap(&l, 100u, 4u) == 1;
    {
        int blocked = 0;
        struct agxw_aperture_entry e;

        for (uint32_t i = 0u; i < l.capacity; i++) {
            ap_read(&l, i, &e);
            blocked |= agxw_aperture_history_blocks(&e, 100u, 4u);
        }
        ok = ok && !blocked;
        ok = ok && ap_map(&l, 100u, 4u, 9u) == 1;
        blocked = 0;
        for (uint32_t i = 0u; i < l.capacity; i++) {
            ap_read(&l, i, &e);
            blocked |= agxw_aperture_history_blocks(&e, 100u, 4u);
        }
        ok = ok && blocked;
    }
    ap_case("SetRoot after an unmap: the placeholder does not block, a new live map does", ok);

    /* F13: the right remnant of a partial unmap begins further into the
     * allocation; the source lookup must find each allocation page where it is. */
    ap_init(&l, AP_CAP);
    memset(&w, 0, sizeof(w));
    ok = ap_map_at(&l, 10u, 20u, 1u, 0u) == 1 && ap_unmap_by(&l, 15u, 5u, 1u, 0u) == 1;
    ap_world_map(&w, 10u, 20u, 1u, 0u);
    ap_world_unmap(&w, 15u, 5u);
    ok = ok && ap_agrees(&l, &w) && ap_source(&l, 1u, 2u) == 12u &&
         ap_source(&l, 1u, 7u) == UINT64_MAX && ap_source(&l, 1u, 12u) == 22u &&
         ap_source(&l, 1u, 19u) == 29u;
    ap_case("partial unmap: the right remnant's allocation offset and the source lookup", ok);

    /* Mixed sequences: Windows maps only free space (in one to three chunks),
     * unmaps whole allocations, parts of them, ranges across and beyond what is
     * mapped, and sometimes under another handle. Every call must succeed and
     * the ledger must agree with Windows after every step. */
    ap_init(&l, AP_CAP);
    memset(&w, 0, sizeof(w));
    ok = 1;
    {
        uint32_t state = 0x13579bdfu, tag = 1u;

        for (uint32_t step = 0u; ok && step < 1500u; step++) {
            uint32_t kind = ap_next(&state) % 4u;
            uint64_t start = ap_next(&state) % (AP_PAGES - 32u);
            uint64_t length = 1u + ap_next(&state) % 24u;

            if (kind == 0u || kind == 1u) {
                int free_space = 1;
                uint64_t chunks = 1u + ap_next(&state) % 3u, done = 0u;

                for (uint64_t p = start; p < start + length; p++)
                    if (w.owner[p] != 0u && w.owner[p] != AP_FREED)
                        free_space = 0;
                if (!free_space)
                    continue;
                tag++;
                for (uint64_t c = 0u; ok && c < chunks && done < length; c++) {
                    uint64_t piece = c + 1u == chunks ? length - done
                                                      : 1u + (length - done) / 2u;
                    if (piece > length - done)
                        piece = length - done;
                    ok = ap_map_at(&l, start + done, piece, tag, done) == 1;
                    done += piece;
                }
                ap_world_map(&w, start, length, tag, 0u);
            } else if (kind == 2u) {
                uint32_t owner = w.owner[start];
                uint64_t first = start, last = start;

                if (owner == 0u || owner == AP_FREED)
                    continue;
                while (first > 0u && w.owner[first - 1u] == owner)
                    first--;
                while (last + 1u < AP_PAGES && w.owner[last + 1u] == owner)
                    last++;
                if ((ap_next(&state) & 1u) != 0u && last > first) {
                    /* a part of the allocation */
                    first += ap_next(&state) % (last - first);
                }
                ok = ap_unmap_by(&l, first, last - first + 1u,
                                 (ap_next(&state) % 5u) == 0u ? owner + 1000u : owner,
                                 0x4000u) == 1;
                ap_world_unmap(&w, first, last - first + 1u);
            } else {
                int r = ap_unmap_by(&l, start, length, 0u, 0x4000u);
                ok = r == 1 || r == 2;
                ap_world_unmap(&w, start, length);
            }
            ok = ok && ap_agrees(&l, &w);
        }
    }
    ap_case("1500 mixed map and unmap steps agree with Windows after every step", ok);

    check(g_ap_failed == 0, "aperture unmap bookkeeping cases");
}

static void test_direct_wb_marks_overlapping_copy(void)
{
    struct agxw_direct_wb_marks tbl;
    struct agxw_direct_wb_marks dst;
    uint64_t staged[AGXW_DIRECT_WB_MARK_WORDS];
    int staged_any;
    uint32_t i;

    /* Forward overlap within one table: entry 0 is WC (unmarked), entry 1 is WB
     * (marked). Copying 0..1 -> 1..2 must clear entry 1 and preserve the WB mark
     * at entry 2 instead of reading entry 1 after it was already cleared. */
    agxw_direct_wb_marks_reset(&tbl);
    agxw_direct_wb_mark_set(&tbl, 1u);
    check(tbl.count == 1u && agxw_direct_wb_mark_test(&tbl, 1u) == 1,
          "direct-wb initial mark set at index 1");

    staged_any = agxw_direct_wb_marks_stage_copy(&tbl, 0u, 2u, staged);
    check(staged_any == 1, "direct-wb forward overlap stage sees mark");
    for (i = 0u; i < 2u; i++) {
        agxw_direct_wb_marks_apply_staged_entry(
            &tbl, 1u + i, 1, staged, staged_any, i);
    }
    check(agxw_direct_wb_mark_test(&tbl, 0u) == 0, "index 0 stays unmarked");
    check(agxw_direct_wb_mark_test(&tbl, 1u) == 0, "index 1 cleared by WC entry 0");
    check(agxw_direct_wb_mark_test(&tbl, 2u) == 1, "index 2 preserves WB mark from entry 1");
    check(tbl.count == 1u, "direct-wb count stays exact after forward overlap");

    /* Backward overlap across a 64-bit word boundary: 63=WB, 64=WC, 65=WB -> 62..64. */
    agxw_direct_wb_marks_reset(&tbl);
    agxw_direct_wb_mark_set(&tbl, 63u);
    agxw_direct_wb_mark_set(&tbl, 65u);
    staged_any = agxw_direct_wb_marks_stage_copy(&tbl, 63u, 3u, staged);
    check(staged_any == 1, "direct-wb cross-word stage sees marks");
    for (i = 0u; i < 3u; i++) {
        agxw_direct_wb_marks_apply_staged_entry(
            &tbl, 62u + i, 1, staged, staged_any, i);
    }
    check(agxw_direct_wb_mark_test(&tbl, 62u) == 1, "index 62 receives WB from 63");
    check(agxw_direct_wb_mark_test(&tbl, 63u) == 0, "index 63 cleared by WC from 64");
    check(agxw_direct_wb_mark_test(&tbl, 64u) == 1, "index 64 receives WB from 65");
    check(agxw_direct_wb_mark_test(&tbl, 65u) == 1, "index 65 untouched");
    check(tbl.count == 3u, "direct-wb count stays exact across word boundary");

    /* Invalid destination entry clears any staged mark on cross-table copy. */
    agxw_direct_wb_marks_reset(&dst);
    agxw_direct_wb_mark_set(&dst, 10u);
    staged_any = agxw_direct_wb_marks_stage_copy(&tbl, 62u, 1u, staged);
    agxw_direct_wb_marks_apply_staged_entry(&dst, 10u, 0, staged, staged_any, 0u);
    check(agxw_direct_wb_mark_test(&dst, 10u) == 0 && dst.count == 0u,
          "invalid copied entry clears destination WB mark");
}

static void test_direct_wb_range_cache_write_exclusion(void)
{
    static struct agxw_direct_range_cache_slot cache[AGXW_DIRECT_RANGE_CACHE_SETS]
                                                    [AGXW_DIRECT_RANGE_CACHE_WAYS];
    uint32_t victim = 0u;
    const uint32_t epoch = 1u;
    const uint64_t wb_start = UINT64_C(0x100000000);
    const uint64_t wb_end = wb_start + UINT64_C(0x8000);
    const uint64_t wc_start = UINT64_C(0x200000000);
    const uint64_t wc_end = wc_start + UINT64_C(0x8000);

    memset(cache, 0, sizeof(cache));

    /* Submit 1 lists buffer A (which contains a direct-WB page) as a write
     * range: it must NOT be admitted to DirectReadRangeCache, so Submit 2
     * reading from buffer A misses the cache and runs the EL1 DC CVAC clean. */
    agxw_direct_range_cache_maybe_insert(
        cache, &victim, epoch, wb_start, wb_end, 1, 0, 1);
    check(agxw_direct_range_cache_lookup(cache, epoch, wb_start, wb_end, 0) == 0,
          "read lookup misses WB-marked write range");
    check(agxw_direct_range_cache_lookup(cache, epoch, wb_start, wb_end, 1) == 0,
          "write lookup misses WB-marked write range");

    /* A pure write-combined write range (neither shadow nor direct-WB) IS
     * admitted and satisfies both subsequent read and write lookups. */
    agxw_direct_range_cache_maybe_insert(
        cache, &victim, epoch, wc_start, wc_end, 1, 0, 0);
    check(agxw_direct_range_cache_lookup(cache, epoch, wc_start, wc_end, 0) == 1,
          "read lookup hits pure WC write range");
    check(agxw_direct_range_cache_lookup(cache, epoch, wc_start, wc_end, 1) == 1,
          "write lookup hits pure WC write range");

    /* A pure WC read range satisfies read lookups only, not write lookups. */
    agxw_direct_range_cache_maybe_insert(
        cache, &victim, epoch, wc_end, wc_end + UINT64_C(0x4000), 0, 0, 0);
    check(agxw_direct_range_cache_lookup(
              cache, epoch, wc_end, wc_end + UINT64_C(0x4000), 0) == 1,
          "read lookup hits pure WC read range");
    check(agxw_direct_range_cache_lookup(
              cache, epoch, wc_end, wc_end + UINT64_C(0x4000), 1) == 0,
          "write lookup does not hit read-only cached range");
}

int main(void)
{
    test_entry_counts();
    test_dxgk_address_reconstruction();
    test_root_address_validation();
    test_root_update_action();
    test_historical_root_match();
    test_flush_tlb_slot_action();
    test_prot_mapping();
    test_update_protection_canonicalization();
    test_native_16k_group();
    test_4k_coalescing();
    test_paging_dma_twin_leaf_spans();
    test_64k_expansion();
    test_nonleaf_table_entries();
    test_update_validate();
    test_shadow_unmap_classification();
    test_shadow_owner_reuse();
    test_page_table_transaction_fault_injection();
    test_aperture_map_bookkeeping();
    test_aperture_unmap_bookkeeping();
    test_direct_wb_marks_overlapping_copy();
    test_direct_wb_range_cache_write_exclusion();

    printf("agxw-paging: OK (%d checks)\n", g_checks);
    return 0;
}
