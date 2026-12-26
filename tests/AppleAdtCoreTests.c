/* SPDX-License-Identifier: MIT */
/* Host row: cc -std=c11 -Wall -Wextra -Werror tests/AppleAdtCoreTests.c */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../common/adt/AppleAdtCore.h"

struct tree {
    uint8_t bytes[2048];
    uint32_t length;
};

static void u32(struct tree *tree, uint32_t value)
{
    for (unsigned int i = 0; i < 4; ++i)
        tree->bytes[tree->length++] = (uint8_t)(value >> (i * 8));
}

static void node(struct tree *tree, uint32_t properties, uint32_t children)
{
    u32(tree, properties);
    u32(tree, children);
}

static void prop(struct tree *tree, const char *name, const void *data, uint32_t size)
{
    memcpy(tree->bytes + tree->length, name, strlen(name));
    tree->length += 32;
    u32(tree, size);
    memcpy(tree->bytes + tree->length, data, size);
    tree->length += (size + 3u) & ~3u;
}

static void chosen_node(struct tree *tree, uint32_t chosen)
{
    uint8_t chip[4] = {(uint8_t)chosen, (uint8_t)(chosen >> 8)};
    node(tree, 2, 0);
    prop(tree, "name", "chosen", sizeof("chosen"));
    prop(tree, "chip-id", chip, sizeof(chip));
}

static uint32_t detect(const char *arm_name, const char *property, const char *compat,
                       uint32_t compat_size, uint32_t chosen, int chosen_first,
                       int prefix)
{
    struct tree tree = {0};
    node(&tree, 1, chosen || prefix ? 2 : 1);
    prop(&tree, "name", "device-tree", sizeof("device-tree"));
    if (chosen && chosen_first)
        chosen_node(&tree, chosen);
    node(&tree, 2, 0);
    prop(&tree, "name", arm_name, (uint32_t)strlen(arm_name) + 1u);
    prop(&tree, property, compat, compat_size);
    const uint32_t prefix_length = tree.length;
    if ((chosen && !chosen_first) || prefix)
        chosen_node(&tree, chosen);
    return AppleAdtDetectChipId(tree.bytes, prefix ? prefix_length : tree.length);
}

static void prop_u32(struct tree *tree, const char *name, uint32_t value)
{
    uint8_t raw[4] = {
        (uint8_t)value, (uint8_t)(value >> 8),
        (uint8_t)(value >> 16), (uint8_t)(value >> 24),
    };
    prop(tree, name, raw, sizeof(raw));
}

static void verify_magsafe_hpm5_discovery(void)
{
    /* Case 1: T6030/J514s layout (nub-spmi-a0/hpm5 reg=0x06, port-type=0x11) */
    struct tree t1 = {0};
    node(&t1, 1, 2);
    prop(&t1, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t1, 0x6030u);
    node(&t1, 1, 1);
    prop(&t1, "name", "arm-io", sizeof("arm-io"));
    node(&t1, 1, 2);
    prop(&t1, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t1, 2, 0);
    prop(&t1, "name", "hpm0", sizeof("hpm0"));
    prop_u32(&t1, "reg", 0x0Cu);
    node(&t1, 3, 0);
    prop(&t1, "name", "hpm5", sizeof("hpm5"));
    prop_u32(&t1, "reg", 0x06u);
    prop_u32(&t1, "port-type", 0x11u);

    APPLE_ADT_USB_TOPOLOGY topo = {0};
    assert(AppleAdtQueryUsbTopology(t1.bytes, t1.length, &topo) == 1);
    assert(topo.HpmValidMask == 0x01u);
    assert(topo.HpmBus[0] == 0u && topo.HpmUsid[0] == 0x0Cu);
    assert(topo.MagSafeValid == 1u);
    assert(topo.MagSafeHpmBus == 0u && topo.MagSafeHpmUsid == 0x06u);

    /* Case 2: T8122/T8142/T8152 layout (nub-spmi-a0/hpm5 reg=0x08, port-type=0x11) */
    struct tree t2 = {0};
    node(&t2, 1, 2);
    prop(&t2, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t2, 0x8142u);
    node(&t2, 1, 1);
    prop(&t2, "name", "arm-io", sizeof("arm-io"));
    node(&t2, 1, 1);
    prop(&t2, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t2, 3, 0);
    prop(&t2, "name", "hpm5", sizeof("hpm5"));
    prop_u32(&t2, "port-type", 0x11u);
    prop_u32(&t2, "reg", 0x08u);

    assert(AppleAdtQueryUsbTopology(t2.bytes, t2.length, &topo) == 1);
    assert(topo.HpmValidMask == 0u);
    assert(topo.MagSafeValid == 1u);
    assert(topo.MagSafeHpmBus == 0u && topo.MagSafeHpmUsid == 0x08u);

    /* Case 3: non-MagSafe port-type on hpm5 must not enable MagSafeValid */
    struct tree t3 = {0};
    node(&t3, 1, 2);
    prop(&t3, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t3, 0x6030u);
    node(&t3, 1, 1);
    prop(&t3, "name", "arm-io", sizeof("arm-io"));
    node(&t3, 1, 1);
    prop(&t3, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t3, 3, 0);
    prop(&t3, "name", "hpm5", sizeof("hpm5"));
    prop_u32(&t3, "reg", 0x06u);
    prop_u32(&t3, "port-type", 0x02u);

    assert(AppleAdtQueryUsbTopology(t3.bytes, t3.length, &topo) == 1);
    assert(topo.MagSafeValid == 0u);

    /* Case 4: Desktop Mac without hpm5 leaves MagSafeValid=0, MagSafeHpmUsid=0xFF */
    struct tree t4 = {0};
    node(&t4, 1, 2);
    prop(&t4, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t4, 0x6031u);
    node(&t4, 1, 1);
    prop(&t4, "name", "arm-io", sizeof("arm-io"));
    node(&t4, 1, 1);
    prop(&t4, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t4, 2, 0);
    prop(&t4, "name", "hpm0", sizeof("hpm0"));
    prop_u32(&t4, "reg", 0x0Cu);

    assert(AppleAdtQueryUsbTopology(t4.bytes, t4.length, &topo) == 1);
    assert(topo.MagSafeValid == 0u && topo.MagSafeHpmUsid == 0xFFu);
    puts("ADT MagSafe 3 hpm5 discovery: 4/4 cases passed");
}

int main(void)
{
    static const char list[] = "other\0arm-io,t8112";
    static const char both[] = "arm-io,t8112\0arm-io,t8142";
    static const char longer[] = "arm-io,t8112-extra";
    static const char unknown[] = "arm-io,unknown";
    assert(detect("arm-io", "compatible", list, sizeof(list), 0, 0, 0) == 0x8112);
    assert(detect("arm-io", "compatible", both, sizeof(both), 0, 0, 0) == 0x8142);
    assert(detect("arm-io", "compatible", list, sizeof(list), 0x8103, 1, 0) == 0x8103);
    assert(detect("arm-io", "compatible", list, sizeof(list), 0x8103, 0, 0) == 0x8103);
    assert(detect("arm-io", "compatible", list, sizeof(list), 1, 0, 0) == 0x8112);
    assert(detect("arm-io", "compatible", unknown, sizeof(unknown), 0, 0, 0) == 0);
    assert(detect("arm-io", "compatible", list, sizeof(list), 0, 0, 1) == 0x8112);
    assert(detect("arm-io", "compatible", longer, sizeof(longer), 0, 0, 0) == 0);
    assert(detect("arm-io", "name-extra", list, sizeof(list), 0, 0, 0) == 0);
    assert(detect("other", "compatible", list, sizeof(list), 0, 0, 0) == 0);
    puts("ADT chip detection: 10/10 cases passed");

    /* The whole tree has to fit in the window a driver maps, or the walk fails at its end. J815: 0x7c290. */
    assert(AppleAdtMapBytesForChip(0x8142u) >= 0x7c290u);
    verify_magsafe_hpm5_discovery();
    assert(AppleAdtMapBytesForChip(0x8103u) == APPLE_ADT_MAP_BYTES_M1);
    assert(AppleAdtMapBytesForChip(0x8132u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6040u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6041u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x8142u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x8142u) > 0x7C290u);
    assert(AppleAdtMapBytesForChip(0x6050u) == APPLE_ADT_MAP_BYTES_T6050);
    puts("ADT map size selection: 7/7 cases passed");
}
