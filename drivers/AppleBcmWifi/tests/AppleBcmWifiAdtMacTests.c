/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../common/adt/AppleAdtCore.h"

struct adt_tree {
    uint8_t bytes[2048];
    uint32_t length;
};

static void put_u32(struct adt_tree *t, uint32_t v)
{
    for (unsigned i = 0; i < 4u; ++i)
        t->bytes[t->length++] = (uint8_t)(v >> (i * 8u));
}

static void begin_node(struct adt_tree *t, uint32_t nprops, uint32_t nchildren)
{
    put_u32(t, nprops);
    put_u32(t, nchildren);
}

static void put_prop(struct adt_tree *t, const char *name, const void *data, uint32_t size)
{
    memset(t->bytes + t->length, 0, 32u);
    memcpy(t->bytes + t->length, name, strlen(name));
    t->length += 32u;
    put_u32(t, size);
    if (size != 0u)
        memcpy(t->bytes + t->length, data, size);
    t->length += (size + 3u) & ~3u;
}

int main(void)
{
    const uint8_t wlan_mac[6] = { 0x60, 0x3e, 0x5f, 0x11, 0x22, 0x33 };
    const uint8_t chosen_mac[6] = { 0x60, 0x3e, 0x5f, 0x44, 0x55, 0x66 };
    const uint8_t bt_mac[6] = { 0x60, 0x3e, 0x5f, 0x77, 0x88, 0x99 };
    const uint8_t fillmore_mac[8] = { 0x84, 0xac, 0x16, 0x00, 0x07, 0x1d, 0x2f, 0x46 };
    const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };
    const uint8_t bcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    const uint8_t mcast_mac[6] = { 0x01, 0x3e, 0x5f, 0x11, 0x22, 0x33 };
    uint8_t out[6];

    /* 1. /arm-io/wlan local-mac-address takes precedence over /chosen and ignores siblings */
    {
        struct adt_tree t;
        memset(&t, 0, sizeof(t));
        begin_node(&t, 1, 2);
        put_prop(&t, "name", "device-tree", sizeof("device-tree"));
        begin_node(&t, 2, 0);
        put_prop(&t, "name", "chosen", sizeof("chosen"));
        put_prop(&t, "mac-address-wifi0", chosen_mac, sizeof(chosen_mac));
        begin_node(&t, 1, 3);
        put_prop(&t, "name", "arm-io", sizeof("arm-io"));
        begin_node(&t, 2, 0);
        put_prop(&t, "name", "bluetooth", sizeof("bluetooth"));
        put_prop(&t, "local-mac-address", bt_mac, sizeof(bt_mac));
        begin_node(&t, 2, 0);
        put_prop(&t, "name", "fillmore", sizeof("fillmore"));
        put_prop(&t, "local-mac-address", fillmore_mac, sizeof(fillmore_mac));
        begin_node(&t, 2, 0);
        put_prop(&t, "name", "wlan", sizeof("wlan"));
        put_prop(&t, "local-mac-address", wlan_mac, sizeof(wlan_mac));

        assert(AppleAdtQueryWifiMac(t.bytes, t.length, out) == 1);
        assert(memcmp(out, wlan_mac, 6) == 0);
    }

    /* 2. Falls back to /chosen mac-address-wifi0 when /arm-io/wlan is absent */
    {
        struct adt_tree t;
        memset(&t, 0, sizeof(t));
        begin_node(&t, 1, 1);
        put_prop(&t, "name", "device-tree", sizeof("device-tree"));
        begin_node(&t, 2, 0);
        put_prop(&t, "name", "chosen", sizeof("chosen"));
        put_prop(&t, "mac-address-wifi0", chosen_mac, sizeof(chosen_mac));

        assert(AppleAdtQueryWifiMac(t.bytes, t.length, out) == 1);
        assert(memcmp(out, chosen_mac, 6) == 0);
    }

    /* 3. Invalid /arm-io/wlan MAC (multicast/zero/broadcast) falls back to /chosen */
    {
        const uint8_t *bad_cases[3] = { zero_mac, bcast_mac, mcast_mac };
        for (unsigned c = 0; c < 3u; ++c) {
            struct adt_tree t;
            memset(&t, 0, sizeof(t));
            begin_node(&t, 1, 2);
            put_prop(&t, "name", "device-tree", sizeof("device-tree"));
            begin_node(&t, 2, 0);
            put_prop(&t, "name", "chosen", sizeof("chosen"));
            put_prop(&t, "mac-address-wifi0", chosen_mac, sizeof(chosen_mac));
            begin_node(&t, 1, 1);
            put_prop(&t, "name", "arm-io", sizeof("arm-io"));
            begin_node(&t, 2, 0);
            put_prop(&t, "name", "wlan", sizeof("wlan"));
            put_prop(&t, "local-mac-address", bad_cases[c], 6u);

            assert(AppleAdtQueryWifiMac(t.bytes, t.length, out) == 1);
            assert(memcmp(out, chosen_mac, 6) == 0);
        }
    }

    /* 4. Missing or invalid MAC everywhere returns 0 and zeroes outMac */
    {
        struct adt_tree t;
        memset(&t, 0, sizeof(t));
        begin_node(&t, 1, 1);
        put_prop(&t, "name", "device-tree", sizeof("device-tree"));
        begin_node(&t, 1, 1);
        put_prop(&t, "name", "arm-io", sizeof("arm-io"));
        begin_node(&t, 2, 0);
        put_prop(&t, "name", "wlan", sizeof("wlan"));
        put_prop(&t, "local-mac-address", mcast_mac, 6u);

        memset(out, 0xAA, sizeof(out));
        assert(AppleAdtQueryWifiMac(t.bytes, t.length, out) == 0);
        assert(memcmp(out, zero_mac, 6) == 0);
    }

    /* 5. Direct unicast validator checks */
    assert(AppleAdtIsValidUnicastMac(wlan_mac) == 1);
    assert(AppleAdtIsValidUnicastMac(zero_mac) == 0);
    assert(AppleAdtIsValidUnicastMac(bcast_mac) == 0);
    assert(AppleAdtIsValidUnicastMac(mcast_mac) == 0);
    assert(AppleAdtQueryWifiMac(NULL, 0, out) == 0);

    puts("AppleBcmWifi ADT MAC fallback tests: all cases passed");
    return 0;
}
