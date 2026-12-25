/* SPDX-License-Identifier: MIT */
#include "../AppleDartRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>

static uint64_t l1[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
static uint64_t l2[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
static uint64_t msi_l2[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
static uint64_t rejected_msi_l2[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
/* Only the L1/MSI-L2/reserved-client-L2 pages; the fourth (descriptor) page
 * is validated separately by AppleDartWirelessHandoffCoreTests.c. */
static uint64_t inherited_carveout[NTASI_DART_TABLE_ENTRIES * 3u]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
static uint8_t used[NTASI_DART_USED_BYTES];

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dart-runtime: FAIL: %s\n", what);
        exit(1);
    }
}

int main(void)
{
    struct ntasi_dart_runtime runtime = {0};
    uint64_t iova0 = 0;
    uint64_t iova1 = 0;
    uint64_t physical = 0;
    size_t index;
    uint64_t inherited_l1 = 0;
    uint64_t inherited_leaf = 0;

    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                                0x10022004000ull, 0,
                                &inherited_l1) == NTASI_DART_OK &&
              ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                                    NTASI_DART_MSI_PAGE_BASE, 0,
                                    &inherited_leaf) == NTASI_DART_OK,
          "encode inherited deny-all entries");
    inherited_carveout[NTASI_DART_MSI_L1_INDEX] = inherited_l1;
    inherited_carveout[NTASI_DART_TABLE_ENTRIES +
                       NTASI_DART_MSI_L2_INDEX] = inherited_leaf;
    check(ntasi_dart_runtime_validate_inherited_deny_all(
              inherited_carveout, sizeof(inherited_carveout),
              0x10022000000ull) == NTASI_DART_RUNTIME_OK,
          "validate exact inherited deny-all carveout");
    inherited_carveout[17] = NTASI_DART_PTE_VALID;
    check(ntasi_dart_runtime_validate_inherited_deny_all(
              inherited_carveout, sizeof(inherited_carveout),
              0x10022000000ull) == NTASI_DART_RUNTIME_ERR_LAYOUT,
          "reject an unexpected client mapping");
    inherited_carveout[17] = 0;
    inherited_carveout[NTASI_DART_TABLE_ENTRIES * 2u] =
        UINT64_C(0xfeedface);
    check(ntasi_dart_runtime_validate_inherited_deny_all(
              inherited_carveout, sizeof(inherited_carveout),
              0x10022000000ull) == NTASI_DART_RUNTIME_ERR_LAYOUT,
          "reject nonzero reserved client-table storage");
    inherited_carveout[NTASI_DART_TABLE_ENTRIES * 2u] = 0;
    check(ntasi_dart_runtime_validate_inherited_deny_all(
              inherited_carveout, sizeof(inherited_carveout) - 8u,
              0x10022000000ull) == NTASI_DART_RUNTIME_ERR_ARGUMENT &&
              ntasi_dart_runtime_validate_inherited_deny_all(
                  inherited_carveout, sizeof(inherited_carveout),
                  0x10022000001ull) == NTASI_DART_RUNTIME_ERR_ALIGN,
          "reject malformed inherited carveout geometry");

    check(ntasi_dart_runtime_init(&runtime, l1, l2, 0x100000000ull,
                                  0x100004000ull, 0x20000000ull, used) == 0,
          "initialize T8110 tables");
    check((l1[16] & NTASI_DART_PTE_VALID) != 0, "L1 points at L2");
    check(ntasi_dart_runtime_install_msi_doorbell(
              &runtime, msi_l2, 0x100008000ull) == 0,
          "install dedicated MSI doorbell window");
    check(runtime.l1_physical == 0x100000000ull &&
              runtime.msi_installed == 1 && runtime.msi_l2 == msi_l2 &&
              runtime.msi_l2_physical == 0x100008000ull,
          "MSI window ownership recorded");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                l1[NTASI_DART_MSI_L1_INDEX],
                                &physical) == 0 &&
              physical == 0x100008000ull,
          "MSI L1 entry points at the dedicated L2");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                msi_l2[NTASI_DART_MSI_L2_INDEX],
                                &physical) == 0 &&
              physical == NTASI_DART_MSI_PAGE_BASE,
          "MSI leaf identity-maps the containing DART page");
    for (index = 0u; index < NTASI_DART_MSI_L2_INDEX; index++)
        check(msi_l2[index] == 0,
              "every MSI-window neighbor remains invalid");
    check(NTASI_DART_MSI_PAGE_BASE + 0x3000u ==
              NTASI_DART_MSI_DOORBELL_IOVA,
          "MSI write lands at offset 0x3000 in the mapped page");
    check(ntasi_dart_runtime_install_msi_doorbell(
              &runtime, rejected_msi_l2, 0x10000c000ull) ==
              NTASI_DART_RUNTIME_ERR_STATE,
          "second MSI window is rejected");
    check(ntasi_dart_runtime_map(&runtime, 0x100100000ull, 0x8000,
                                 &iova0) == 0,
          "map two pages");
    check(iova0 == 0x20000000ull, "first-fit IOVA");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8110, l2[1],
                                &physical) == 0 &&
              physical == 0x100104000ull,
          "second page physical translation");
    check(ntasi_dart_runtime_map(&runtime, 0x100200000ull, 0x4000,
                                 &iova1) == 0 &&
              iova1 == 0x20008000ull,
          "second allocation follows first");
    check(ntasi_dart_runtime_unmap(&runtime, iova0, 0x8000) == 0,
          "unmap first allocation");
    check(ntasi_dart_runtime_map(&runtime, 0x100300000ull, 0x4000,
                                 &iova0) == 0 &&
              iova0 == 0x20000000ull,
          "freed IOVA is reusable");
    check(ntasi_dart_runtime_unmap(&runtime, 0x20004000ull, 0x4000) ==
              NTASI_DART_RUNTIME_ERR_STATE,
          "double/unowned unmap rejected");
    check(ntasi_dart_runtime_unmap(&runtime, NTASI_DART_MSI_PAGE_BASE,
                                   NTASI_DART_PAGE_SIZE) ==
              NTASI_DART_RUNTIME_ERR_RANGE,
          "wireless allocator cannot unmap the dedicated MSI page");
    check(ntasi_dart_runtime_map(&runtime, 0x100301000ull, 0x4000,
                                 &iova0) == NTASI_DART_RUNTIME_ERR_ALIGN,
          "unaligned physical address rejected");

    check(ntasi_dart_runtime_init(&runtime, l1, l2, 0x100000000ull,
                                  0x100004000ull, 0x20000000ull, used) == 0,
          "reset tables for MSI failure cases");
    rejected_msi_l2[0] = UINT64_C(0xfeedface);
    l1[NTASI_DART_MSI_L1_INDEX] = NTASI_DART_PTE_VALID;
    check(ntasi_dart_runtime_install_msi_doorbell(
              &runtime, rejected_msi_l2, 0x10000c000ull) ==
              NTASI_DART_RUNTIME_ERR_STATE &&
              rejected_msi_l2[0] == UINT64_C(0xfeedface),
          "occupied MSI L1 slot fails without clearing caller storage");
    l1[NTASI_DART_MSI_L1_INDEX] = 0;
    check(ntasi_dart_runtime_install_msi_doorbell(
              &runtime, l2, 0x10000c000ull) ==
              NTASI_DART_RUNTIME_ERR_ARGUMENT,
          "MSI L2 cannot alias the wireless L2");
    rejected_msi_l2[0] = UINT64_C(0xfeedface);
    check(ntasi_dart_runtime_install_msi_doorbell(
              &runtime, rejected_msi_l2, 0x100000000ull) ==
              NTASI_DART_RUNTIME_ERR_ARGUMENT &&
              rejected_msi_l2[0] == UINT64_C(0xfeedface) &&
              l1[NTASI_DART_MSI_L1_INDEX] == 0,
          "MSI L2 cannot physically alias the root L1 table");
    check(ntasi_dart_runtime_install_msi_doorbell(
              &runtime, rejected_msi_l2, 0x10000c001ull) ==
              NTASI_DART_RUNTIME_ERR_ALIGN,
          "misaligned MSI L2 physical address rejected");
    check(ntasi_dart_runtime_init(&runtime, l1, l2, 0x100004000ull,
                                  0x100004000ull, 0x20000000ull, used) ==
              NTASI_DART_RUNTIME_ERR_ARGUMENT,
          "root and wireless L2 physical alias rejected");
    /* The OS and hardware page sizes differ. Adjacent tables may start
     * on a 4 KiB virtual boundary, but overlaps must fail before clearing. */
    {
        uint64_t *first = inherited_carveout + 4096 / sizeof(uint64_t);
        uint64_t *second = first + NTASI_DART_TABLE_ENTRIES;
        first[0] = UINT64_C(0xfeedface);
        check(ntasi_dart_runtime_init(&runtime, first, first + 512,
                  0x100000000ull, 0x100004000ull, 0x20000000ull, used) ==
                  NTASI_DART_RUNTIME_ERR_ARGUMENT &&
                  first[0] == UINT64_C(0xfeedface), "reject partial overlap");
        check(ntasi_dart_runtime_init(&runtime, first, second,
                  0x100000000ull, 0x100004000ull, 0x20000000ull, used) ==
                  NTASI_DART_RUNTIME_OK, "adjacent tables at 4 KiB VA");
        check(ntasi_dart_runtime_install_msi_doorbell(
                  &runtime, second - 512, 0x100008000ull) ==
                  NTASI_DART_RUNTIME_ERR_ARGUMENT, "reject overlapping MSI");
    }
    printf("apple-dart-runtime: bounded T8110 mapping passed\n");
    return 0;
}
