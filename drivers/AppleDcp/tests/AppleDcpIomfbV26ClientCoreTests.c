/* SPDX-License-Identifier: MIT */
/* Replay of the H17G IOMFB client against a scripted DCP. The expected wire
 * sequence and replies follow Linux e50ba38 (side-session spec
 * linux-j813-dcp-startup-spec.md sections 3-4); the method tags, H17G
 * aliases and handled callback set are cross-checked against
 * H17GLinuxTables.h, generated from the Linux source. Cases follow
 * H17G-CLIENT-FAILURE-MODEL.md. */
#include "../AppleDcpIomfbV26ClientCore.h"
#include "H17GLinuxTables.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #expr);                                                 \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

#define MAX_LOG 96
#define FB_W 2560u
#define FB_H 1664u

struct logged {
    char tag[5];
    uint32_t in_len, out_len;
    unsigned int depth;
    uint8_t in[0x230];
};

struct cb_result {
    uint8_t out[0x1004];
    int status;
};

struct fake {
    struct asi_dcp_h17g_client *client;
    struct logged log[MAX_LOG];
    unsigned int count;
    unsigned int depth;
    const char *fail_tag;      /* first call with this tag fails */
    uint32_t dfb_width;
    int storm;                 /* deliver the callback storm inside A401 */
    int alloc_fail, piodma_fail;
    unsigned int allocs, releases, piodma_maps, piodma_unmaps, phys_maps;
    uint64_t next_dva;
    uint8_t prop_storage[0x3000];
    int prop_busy;
    struct cb_result storm_results[64];
    unsigned int storm_count;
};

static struct fake g;

static int deliver(const char *tag, const uint8_t *in, uint32_t in_len,
                   uint32_t out_len, struct cb_result *res)
{
    memset(res->out, 0, sizeof(res->out)); /* the runtime zero-fills */
    res->status = asi_dcp_h17g_client_callback(g.client, tag, in, in_len,
                                               out_len ? res->out : NULL,
                                               out_len);
    return res->status;
}

static struct cb_result *storm_cb(const char *tag, const uint8_t *in,
                                  uint32_t in_len, uint32_t out_len)
{
    struct cb_result *res = &g.storm_results[g.storm_count++];
    CHECK(g.storm_count <= 64);
    deliver(tag, in, in_len, out_len, res);
    return res;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* Index of storm results by name, filled during A401. */
static struct cb_result *r_d121, *r_d582, *r_d000, *r_d206, *r_d207,
    *r_d003, *r_d003null, *r_d006, *r_d114, *r_d411[8], *r_d451, *r_d201,
    *r_d201bad, *r_d454, *r_d452, *r_d452out, *r_d125, *r_d127, *r_d127again,
    *r_d128, *r_d129, *r_d130, *r_d209, *r_d408[3], *r_d414, *r_d575,
    *r_d585, *r_unknown;

static void run_storm(void)
{
    uint8_t in[0x1048];

    r_d121 = storm_cb("D121", NULL, 0, 4);
    memset(in, 0, sizeof(in));
    r_d582 = storm_cb("D582", in, 8, 4);
    r_d000 = storm_cb("D000", NULL, 0, 4);
    (void)storm_cb("D100", NULL, 0, 0);
    r_d206 = storm_cb("D206", NULL, 0, 4);
    r_d207 = storm_cb("D207", NULL, 0, 4);
    memset(in, 0, 4);
    r_d003 = storm_cb("D003", in, 4, 0x14);
    put32(in, 1);
    r_d003null = storm_cb("D003", in, 4, 0x14);
    memset(in, 0, 0x54);
    r_d006 = storm_cb("D006", in, 0x54, 0x50);
    memset(in, 0, 0x1044);
    r_d114 = storm_cb("D114", in, 0x1044, 0x1004);
    for (uint32_t i = 0; i < 8; ++i) {
        memset(in, 0, 0x10);
        memcpy(in, "PIOD", 4);
        put32(in + 4, i);
        r_d411[i] = storm_cb("D411", in, 0x10, 0x1c);
    }
    memset(in, 0, 0x14);
    put64(in + 4, 0x5000); /* size */
    r_d451 = storm_cb("D451", in, 0x14, 0x1c);
    memset(in, 0, 0xc);
    put64(in, get32(r_d451->out + 24));
    r_d201 = storm_cb("D201", in, 0xc, 0x10);
    put64(in, 99);
    r_d201bad = storm_cb("D201", in, 0xc, 0x10);
    memset(in, 0, 0x1a); /* unmap with the right DVA */
    put64(in, get32(r_d451->out + 24));
    put64(in + 16, get64(r_d451->out + 8));
    storm_cb("D202", in, 0x1a, 0);
    memset(in, 0, 4);
    put32(in, get32(r_d451->out + 24));
    r_d454 = storm_cb("D454", in, 4, 1);
    memset(in, 0, 0x18); /* map 0x40 bytes of disp-3 */
    put64(in, UINT64_C(0x286e00000));
    put64(in + 8, 0x40);
    r_d452 = storm_cb("D452", in, 0x18, 0x14);
    put64(in, UINT64_C(0x500000000)); /* not a display register */
    r_d452out = storm_cb("D452", in, 0x18, 0x14);
    memset(in, 0, 0x64);
    memcpy(in, "BLKey", 5);
    put32(in + 0x44, 0x1234abcd);
    r_d125 = storm_cb("D125", in, 0x64, 0x24);
    memset(in, 0, 4);
    put32(in, 0x20);
    r_d127 = storm_cb("D127", in, 4, 4);
    r_d127again = storm_cb("D127", in, 4, 4);
    memset(in, 0, 0x1008);
    put32(in, 0xd3);
    memset(in + 4, 0x5a, 0x1c);
    put32(in + 0x1000, 0);
    put32(in + 0x1004, 0x20);
    r_d128 = storm_cb("D128", in, 0x1008, 4);
    memset(in, 0, 0x40);
    memcpy(in, "TimingElements", 14);
    r_d129 = storm_cb("D129", in, 0x40, 4);
    memset(in, 0, 0x22);
    put64(in, 0x1111);
    put64(in + 8, 0x2222);
    put64(in + 16, 0x3333);
    r_d130 = storm_cb("D130", in, 0x22, 0x14);
    r_d209 = storm_cb("D209", NULL, 0, 8);
    for (int i = 0; i < 3; ++i) {
        static const uint32_t ids[3] = {0x154, 0x194, 0x777};
        memset(in, 0, 8);
        put32(in + 4, ids[i]);
        r_d408[i] = storm_cb("D408", in, 8, 8);
    }
    memset(in, 0, 0x50);
    memcpy(in, "FMOI", 4);
    memcpy(in + 4, "Brightness_Scale", 16);
    put64(in + 0x44, 1000);
    r_d414 = storm_cb("D414", in, 0x50, 4);
    memset(in, 0, 0x10);
    put32(in, 19);
    put32(in + 4, 140000);
    storm_cb("D300", in, 0x10, 0);
    memset(in, 0, 0x58);
    put64(in, 1);
    memset(in + 8, 0x33, 0x4c);
    r_d575 = storm_cb("D575", in, 0x58, 0x4c);
    memset(in, 0, 0xe4);
    memset(in, 0x44, 0xe0);
    r_d585 = storm_cb("D585", in, 0xe4, 0xe0);
    memset(in, 0, 0x730);
    put32(in, 0x51);
    storm_cb("D590", in, 0x730, 0);
    memset(in, 0, 4);
    put32(in, 0x52);
    storm_cb("D593", in, 4, 0);
    in[0] = 1;
    storm_cb("D594", in, 1, 0);
    r_unknown = storm_cb("D777", NULL, 0, 4);
}

static int fake_call(void *opaque, const char wire_tag[4], const void *input,
                     uint32_t in_len, uint32_t out_len, uint8_t *output)
{
    struct logged *l;
    (void)opaque;
    CHECK(g.count < MAX_LOG);
    l = &g.log[g.count++];
    memcpy(l->tag, wire_tag, 4);
    l->tag[4] = 0;
    l->in_len = in_len;
    l->out_len = out_len;
    l->depth = g.depth;
    CHECK(in_len <= sizeof(l->in));
    memset(l->in, 0, sizeof(l->in));
    if (in_len)
        memcpy(l->in, input, in_len);
    if (g.fail_tag && strcmp(l->tag, g.fail_tag) == 0) {
        g.fail_tag = NULL;
        return -1;
    }
    if (out_len)
        memset(output, 0, out_len);
    if (strcmp(l->tag, "A445") == 0) {
        put32(output, g.dfb_width);
        put32(output + 4, FB_H);
    } else if (strcmp(l->tag, "A412") == 0) {
        output[0] = 1;
    } else if (strcmp(l->tag, "A401") == 0 && g.storm) {
        g.depth++;
        run_storm();
        g.depth--;
    }
    return 0;
}

static int fake_alloc(void *opaque, uint64_t size, uint64_t *paddr,
                      uint64_t *dva, void **cookie)
{
    (void)opaque;
    if (g.alloc_fail)
        return -1;
    CHECK((size & 0x3fff) == 0);
    g.allocs++;
    *paddr = UINT64_C(0x10020000000) + g.next_dva;
    *dva = UINT64_C(0x10008000000) + g.next_dva;
    g.next_dva += size;
    *cookie = (void *)(uintptr_t)(0x1000 + g.allocs);
    return 0;
}

static int fake_map_physical(void *opaque, uint64_t paddr, uint64_t size,
                             uint64_t *dva, void **cookie)
{
    (void)opaque;
    (void)size;
    g.phys_maps++;
    *dva = paddr; /* platform's choice; the client only reports it */
    *cookie = (void *)(uintptr_t)0x2000;
    return 0;
}

static void fake_release(void *opaque, void *cookie)
{
    (void)opaque;
    (void)cookie;
    g.releases++;
}

static int fake_map_piodma(void *opaque, void *cookie, uint64_t dva)
{
    (void)opaque;
    (void)cookie;
    CHECK(dva >= UINT64_C(0x10008000000));
    if (g.piodma_fail)
        return -1;
    g.piodma_maps++;
    return 0;
}

static void fake_unmap_piodma(void *opaque, void *cookie)
{
    (void)opaque;
    (void)cookie;
    g.piodma_unmaps++;
}

static uint64_t fake_clock(void *opaque)
{
    (void)opaque;
    return UINT64_C(1762668000123);
}

static int fake_prop_alloc(void *opaque, size_t size, void **buffer)
{
    (void)opaque;
    if (g.prop_busy || size > sizeof(g.prop_storage))
        return -1;
    g.prop_busy = 1;
    *buffer = g.prop_storage;
    return 0;
}

static void fake_prop_free(void *opaque, void *buffer)
{
    (void)opaque;
    CHECK(buffer == g.prop_storage);
    g.prop_busy = 0;
}

static const struct asi_dcp_h17g_client_ops ops = {
    fake_call, fake_alloc, fake_map_physical, fake_release, fake_map_piodma,
    fake_unmap_piodma, fake_clock, fake_prop_alloc, fake_prop_free, NULL, NULL, NULL, NULL,
};

static const struct asi_dcp_h17g_window j813_regs[ASI_DCP_H17G_REGISTER_WINDOWS] = {
    {UINT64_C(0x284000000), 0xb1c000}, {UINT64_C(0x286240000), 0x10000},
    {UINT64_C(0x2863ac000), 0x4000},   {UINT64_C(0x286800000), 0x800000},
    {UINT64_C(0x382700000), 0x114000}, {UINT64_C(0x382720000), 0x8},
    {UINT64_C(0x3827a4000), 0x4},
};

static void reset(struct asi_dcp_h17g_client *client)
{
    memset(&g, 0, sizeof(g));
    g.client = client;
    g.dfb_width = FB_W;
    CHECK(asi_dcp_h17g_client_init(client, &ops, NULL, j813_regs, 24000000) ==
          0);
}

static int all_bytes(const uint8_t *p, size_t n, uint8_t v)
{
    for (size_t i = 0; i < n; ++i)
        if (p[i] != v)
            return 0;
    return 1;
}

static void test_start_sequence(void)
{
    static struct asi_dcp_h17g_client client;
    static const char *const expected[] = {
        "A401",
        /* D121 chain */
        "A385", "A446", "A039", "A038", "A103", "A445", "A104", "A105",
        "A029", "A468", "A037", "A000", "A380", "A465",
        "A472", /* D582 */
        "A037", /* D000 */
        "A386", /* D100 */
        "A131", /* D206 */
        "A132", /* D207 */
        "A427",
        "A445", "A411", "A445", "A415", "A450",
        "A035", "A035", "A035", "A035", "A035", "A035", "A035", "A035",
        "A035",
        "A414", "A478", "A457", "A474", "A478", "A476", "A478",
        "A412",
    };
    static const uint32_t clients[8] = {6, 7, 8, 10, 11, 12, 25, 26};
    unsigned int a035 = 0, a411 = 0;

    reset(&client);
    g.storm = 1;
    CHECK(asi_dcp_h17g_client_start(&client) == ASI_DCP_H17G_CLIENT_OK);
    CHECK(client.start_complete && client.is_main_display);
    CHECK(g.count == sizeof(expected) / sizeof(expected[0]));
    for (unsigned int i = 0; i < g.count; ++i) {
        const struct logged *l = &g.log[i];
        CHECK(strcmp(l->tag, expected[i]) == 0);
        CHECK(l->depth == ((i >= 1 && i <= 19) ? 1u : 0u));
        CHECK(strcmp(l->tag, "A413") && strcmp(l->tag, "A471") &&
              strcmp(l->tag, "A473"));
        if (strcmp(l->tag, "A411") == 0)
            a411++;
        if (strcmp(l->tag, "A035") == 0) {
            CHECK(l->in_len == 0x6c && l->out_len == 0);
            for (unsigned int k = 0; k < 27; ++k)
                CHECK(get32(l->in + 4u * k) == (k < a035 ? clients[k] : 0u));
            a035++;
        }
    }
    CHECK(a411 == 1 && a035 == 9);
    /* Payloads Linux sends. */
    CHECK(get32(g.log[12].in) == 1 && g.log[12].in_len == 4);      /* A000 = 1 */
    CHECK(get32(g.log[7].in) == FB_W && get32(g.log[7].in + 4) == FB_H); /* A104 */
    CHECK(get32(g.log[10].in) == 1);                                /* A468 */
    CHECK(strcmp(g.log[20].tag, "A427") == 0 && get32(g.log[20].in) == 6 &&
          g.log[20].in_len == 8 && g.log[20].out_len == 8);         /* A427 */
    CHECK(strcmp(g.log[40].tag, "A476") == 0 && get32(g.log[40].in) == 1 &&
          g.log[40].in_len == 4);                                   /* A476 */
    /* A472: the H17G default surface, 0x230 in, 4 out. */
    {
        const struct logged *l = &g.log[15];
        uint8_t want[0x230] = {0};
        want[0x002] = 1; memcpy(want + 0xb, "8a3b", 4); want[0x019] = 1;
        want[0x01b] = 1; want[0x01c] = 1; want[0x02b] = 0x4d; want[0x02c] = 1;
        want[0x035] = 2; want[0x051] = 1; want[0x149] = 1;
        CHECK(l->in_len == 0x230 && l->out_len == 4);
        CHECK(memcmp(l->in, want, 0x230) == 0);
    }
    CHECK(client.boot_ok && client.boot_step == 14 &&
          client.dfb_width == FB_W && client.dfb_height == FB_H);

    /* Storm replies. */
    CHECK(r_d121->out[0] == 1 && r_d582->out[0] == 1 && r_d000->out[0] == 1 &&
          r_d206->out[0] == 1 && r_d207->out[0] == 1);
    CHECK(get64(r_d003->out) == UINT64_C(0x382720000) &&
          get64(r_d003->out + 8) == UINT64_C(0x3827a4000) &&
          get32(r_d003->out + 16) == 0);
    CHECK(all_bytes(r_d003null->out, 0x14, 0));
    CHECK(get32(r_d006->out + 0x24) == 0x10000 &&
          get32(r_d006->out + 0x28) == 0x10000 &&
          get32(r_d006->out + 0x2c) == 0x10000 &&
          all_bytes(r_d006->out, 0x24, 0));
    CHECK(r_d114->out[0] == 'd' && all_bytes(r_d114->out + 1, 0x1003, 0));
    for (uint32_t i = 0; i < 7; ++i) {
        CHECK(get64(r_d411[i]->out) == j813_regs[i].base);
        CHECK(get64(r_d411[i]->out + 8) == j813_regs[i].base);
        CHECK(get64(r_d411[i]->out + 16) == j813_regs[i].length);
        CHECK(get32(r_d411[i]->out + 24) == 0);
    }
    CHECK(get32(r_d411[7]->out + 24) == 1 && all_bytes(r_d411[7]->out, 24, 0));
    CHECK(get64(r_d451->out) == UINT64_C(0x10020000000) &&
          get64(r_d451->out + 8) == UINT64_C(0x10008000000) &&
          get64(r_d451->out + 16) == 0x5000 && get32(r_d451->out + 24) == 1);
    CHECK(g.allocs == 1 && g.next_dva == 0x8000); /* ALIGN(ALIGN(0x5000,4K),16K) */
    CHECK(get32(r_d201->out) == 1 && get64(r_d201->out + 4) ==
          UINT64_C(0x10008000000) && get32(r_d201->out + 12) == 0);
    CHECK(get32(r_d201bad->out) == 99 && get64(r_d201bad->out + 4) == 0);
    CHECK(g.piodma_maps == 1 && g.piodma_unmaps == 1);
    CHECK(r_d454->out[0] == 1 && g.releases == 1);
    CHECK(get64(r_d452->out) == UINT64_C(0x286e00000) &&
          get64(r_d452->out + 8) == 0x1000 && get32(r_d452->out + 16) == 1);
    CHECK(all_bytes(r_d452out->out, 0x14, 0) && g.phys_maps == 1);
    CHECK(get32(r_d125->out) == 0x1234abcd && all_bytes(r_d125->out + 4, 0x20, 0));
    CHECK(r_d127->out[0] == 1 && r_d127again->out[0] == 0);
    CHECK(r_d128->out[0] == 1 && r_d129->out[0] == 1);
    CHECK(client.timing_elements_length == 0x20 && !g.prop_busy);
    CHECK(get64(r_d130->out) == 0x1111 && get64(r_d130->out + 8) == 0x2222 &&
          get32(r_d130->out + 16) == 1);
    CHECK(get64(r_d209->out) == UINT64_C(1762668000123));
    CHECK(get64(r_d408[0]->out) == 24000000 && get64(r_d408[1]->out) == 0 &&
          get64(r_d408[2]->out) == 0);
    CHECK(r_d414->out[0] == 1 && client.brightness_scale == 1000);
    CHECK(client.nits_valid && client.reported_nits == 140);
    CHECK(all_bytes(r_d575->out, 0x4c, 0x33) && client.hotplug_connected == 1);
    CHECK(all_bytes(r_d585->out, 0xe0, 0x44));
    CHECK(client.swap_completions == 1 && client.last_swap_id == 0x51);
    CHECK(client.swap_aborts == 1 && client.last_abort_id == 0x52);
    CHECK(client.backlight_enable_requests == 1);
    CHECK(r_unknown->status == ASI_DCP_H17G_CLIENT_UNHANDLED &&
          client.callbacks_unknown == 1 && client.last_unknown == 777);
    CHECK(client.short_replies == 0 && client.short_requests == 0);

    /* A411 must never be sent twice. */
    CHECK(asi_dcp_h17g_client_start(&client) == ASI_DCP_H17G_CLIENT_ERR_STATE);
}

static void test_boot_failures(void)
{
    static struct asi_dcp_h17g_client client;
    struct cb_result res;

    reset(&client);
    g.fail_tag = "A445";
    CHECK(deliver("D121", NULL, 0, 4, &res) == 0);
    CHECK(res.out[0] == 0 && client.boot_step == 6 &&
          client.boot_status == ASI_DCP_H17G_CLIENT_ERR_CALL &&
          !client.boot_ok && client.nested_failures == 1);
    CHECK(strcmp(g.log[g.count - 1].tag, "A445") == 0);

    reset(&client);
    g.dfb_width = 0;
    CHECK(deliver("D121", NULL, 0, 4, &res) == 0);
    CHECK(res.out[0] == 0 && client.boot_status ==
          ASI_DCP_H17G_CLIENT_ERR_REPLY && g.count == 6);

    reset(&client);
    g.fail_tag = "A472";
    CHECK(deliver("D582", (const uint8_t *)"\0\0\0\0\0\0\0\0", 8, 4, &res) == 0);
    CHECK(res.out[0] == 0 && client.nested_failures == 1);

    reset(&client);
    g.fail_tag = "A427";
    CHECK(asi_dcp_h17g_client_start(&client) == ASI_DCP_H17G_CLIENT_ERR_CALL);
    CHECK(client.start_step == 2 && !client.start_complete);
}

static void test_bounds(void)
{
    static struct asi_dcp_h17g_client client;
    struct cb_result res;
    uint8_t in[0x1010];

    reset(&client);
    /* Short reply area: write what fits, count it, never overrun. */
    memset(in, 0, 0x10);
    put32(in + 4, 3);
    memset(res.out, 0xee, sizeof(res.out));
    CHECK(asi_dcp_h17g_client_callback(&client, "D411", in, 0x10, res.out,
                                       0x10) == 0);
    CHECK(get64(res.out) == j813_regs[3].base && res.out[0x10] == 0xee);
    CHECK(client.short_replies == 1 && client.last_short == 411);
    /* Short request: nothing read past in_len, zero reply. */
    memset(res.out, 0, sizeof(res.out));
    CHECK(asi_dcp_h17g_client_callback(&client, "D411", in, 4, res.out, 0x1c) ==
          0);
    CHECK(all_bytes(res.out, 0x1c, 0) && client.short_requests == 1);
    /* D114 with a short reply area still starts with 'd'. */
    memset(in, 0, 0x1010);
    CHECK(asi_dcp_h17g_client_callback(&client, "D114", in, 0x10, res.out, 1) ==
          0);
    CHECK(res.out[0] == 'd' && client.short_replies == 2);
    /* Property transfer: out-of-bounds chunk and bad header are refused and
     * the buffer is always freed. */
    put32(in, 0x10);
    CHECK(deliver("D127", in, 4, 4, &res) == 0 && res.out[0] == 1);
    memset(in, 0, 0x1010);
    put32(in + 0x1000, 8);
    put32(in + 0x1004, 9);
    CHECK(deliver("D128", in, 0x1008, 4, &res) == 0 && res.out[0] == 0);
    memset(in, 0, 0x40);
    memcpy(in, "TimingElements", 14);
    CHECK(deliver("D129", in, 0x40, 4, &res) == 0 && res.out[0] == 0);
    CHECK(!g.prop_busy && client.timing_elements_length == 0);
    put32(in, 0);
    CHECK(deliver("D127", in, 4, 4, &res) == 0 && res.out[0] == 0); /* length 0 */
    put32(in, ASI_DCP_H17G_PROP_MAX_BYTES + 1u);
    CHECK(deliver("D127", in, 4, 4, &res) == 0 && res.out[0] == 0);
    /* Allocation and PIODMA failures. */
    g.alloc_fail = 1;
    memset(in, 0, 0x14);
    put64(in + 4, 0x4000);
    CHECK(deliver("D451", in, 0x14, 0x1c, &res) == 0 && all_bytes(res.out, 0x1c, 0));
    g.alloc_fail = 0;
    CHECK(deliver("D451", in, 0x14, 0x1c, &res) == 0 && get32(res.out + 24) == 1);
    g.piodma_fail = 1;
    memset(in, 0, 0xc);
    put64(in, 1);
    CHECK(deliver("D201", in, 0xc, 0x10, &res) == 0 &&
          get32(res.out) == 1 && get64(res.out + 4) == 0 &&
          client.piodma_rejects == 1);
    /* Release twice: the second is refused, nothing freed twice. */
    memset(in, 0, 4);
    put32(in, 1);
    CHECK(deliver("D454", in, 4, 1, &res) == 0 && res.out[0] == 1);
    CHECK(deliver("D454", in, 4, 1, &res) == 0 && res.out[0] == 0);
    CHECK(g.releases == 1 && client.memdesc_active == 0);
    /* Not a callback tag. */
    CHECK(asi_dcp_h17g_client_callback(&client, "A401", NULL, 0, NULL, 0) ==
          ASI_DCP_H17G_CLIENT_UNHANDLED);
    CHECK(asi_dcp_h17g_client_callback(&client, "Dx12", NULL, 0, NULL, 0) ==
          ASI_DCP_H17G_CLIENT_UNHANDLED);
}

static void test_linux_tables(void)
{
    static struct asi_dcp_h17g_client client;
    const size_t methods = sizeof(h17g_linux_methods) / sizeof(h17g_linux_methods[0]);
    const size_t callbacks = sizeof(h17g_linux_callbacks) / sizeof(h17g_linux_callbacks[0]);
    unsigned int handled = 0;

    /* Every call the client makes uses Linux's H17P tag and H17G alias. */
    for (unsigned int c = 0; c < ASI_DCP_H17G_CALL_COUNT; ++c) {
        const struct asi_dcp_h17g_call_info *info =
            asi_dcp_h17g_call_info((enum asi_dcp_h17g_call)c);
        int found = 0;
        for (size_t m = 0; m < methods; ++m) {
            if (strcmp(h17g_linux_methods[m].tag, info->tag) != 0)
                continue;
            found = 1;
            CHECK(strcmp(info->wire_tag, h17g_linux_methods[m].h17g_tag[0]
                                             ? h17g_linux_methods[m].h17g_tag
                                             : h17g_linux_methods[m].tag) == 0);
        }
        CHECK(found);
    }
    /* Every Linux alias is honoured where the client uses the method. */
    for (size_t m = 0; m < methods; ++m) {
        if (!h17g_linux_methods[m].h17g_tag[0])
            continue;
        for (unsigned int c = 0; c < ASI_DCP_H17G_CALL_COUNT; ++c) {
            const struct asi_dcp_h17g_call_info *info =
                asi_dcp_h17g_call_info((enum asi_dcp_h17g_call)c);
            if (strcmp(info->tag, h17g_linux_methods[m].tag) == 0)
                CHECK(strcmp(info->wire_tag, h17g_linux_methods[m].h17g_tag) == 0);
        }
    }
    CHECK(asi_dcp_h17g_call_info(ASI_DCP_H17G_CALL_COUNT) == NULL);

    /* The handled callback set is exactly Linux's. */
    for (unsigned int n = 0; n < 1000; ++n) {
        int linux_has = 0;
        for (size_t i = 0; i < callbacks; ++i)
            if (h17g_linux_callbacks[i].number == n)
                linux_has = 1;
        CHECK(asi_dcp_h17g_callback_handled(n) == (linux_has != 0));
        handled += linux_has ? 1u : 0u;
    }
    CHECK(handled == 70);

    /* Generic trampolines answer exactly as Linux's: true, false, zero, nop.
     * The reply area is pre-filled with 0xaa to see what is written. */
    reset(&client);
    for (size_t i = 0; i < callbacks; ++i) {
        const struct h17g_linux_callback *cb = &h17g_linux_callbacks[i];
        uint8_t in[0x1100], out[0x1100];
        char tag[5];
        uint32_t out_len = cb->out_len ? cb->out_len : 4;

        if (cb->kind == 0)
            continue;
        snprintf(tag, sizeof(tag), "D%03u", cb->number);
        memset(in, 0, sizeof(in));
        memset(out, 0xaa, sizeof(out));
        CHECK(asi_dcp_h17g_client_callback(&client, tag, in, cb->in_len, out,
                                           out_len) == 0);
        switch (cb->kind) {
        case 1: CHECK(out[0] == 1 && all_bytes(out + 1, out_len - 1, 0xaa)); break;
        case 2: CHECK(out[0] == 0 && all_bytes(out + 1, out_len - 1, 0xaa)); break;
        case 3: CHECK(all_bytes(out, 4, 0) && all_bytes(out + 4, out_len - 4, 0xaa)); break;
        case 4: CHECK(all_bytes(out, out_len, 0xaa)); break;
        default: CHECK(0);
        }
    }
}


struct s2r_trace_entry {
    char tag[5];
    uint32_t in_len;
    uint32_t out_len;
    uint8_t oob;
    uint8_t in_bytes[16];
};

struct s2r_sim {
    struct s2r_trace_entry log[16];
    size_t count;
    uint32_t dart_cb_count;
    uint32_t dart_cb_last;
};

static int s2r_call_impl(void *opaque, const char wire_tag[4],
                         const void *input, uint32_t in_len, uint32_t out_len,
                         uint8_t *output, uint8_t oob)
{
    struct s2r_sim *sim = opaque;
    struct s2r_trace_entry *e;
    if (sim->count >= 16)
        return -1;
    e = &sim->log[sim->count++];
    memcpy(e->tag, wire_tag, 4);
    e->tag[4] = 0;
    e->in_len = in_len;
    e->out_len = out_len;
    e->oob = oob;
    memset(e->in_bytes, 0, sizeof(e->in_bytes));
    if (input != NULL && in_len > 0)
        memcpy(e->in_bytes, input, in_len < 16u ? in_len : 16u);
    if (output != NULL && out_len > 0)
        memset(output, 0, out_len);
    return 0;
}

static int s2r_call(void *opaque, const char wire_tag[4], const void *input,
                    uint32_t in_len, uint32_t out_len, uint8_t *output)
{
    return s2r_call_impl(opaque, wire_tag, input, in_len, out_len, output, 0);
}

static int s2r_call_oob(void *opaque, const char wire_tag[4], const void *input,
                        uint32_t in_len, uint32_t out_len, uint8_t *output)
{
    return s2r_call_impl(opaque, wire_tag, input, in_len, out_len, output, 1);
}

static void s2r_dart_power(void *opaque, uint32_t on)
{
    struct s2r_sim *sim = opaque;
    sim->dart_cb_count++;
    sim->dart_cb_last = on;
}

static void test_s2r_sequence(void)
{
    struct asi_dcp_h17g_client client;
    struct asi_dcp_h17g_client_ops ops;
    struct s2r_sim sim;
    struct asi_dcp_h17g_window regs[5];
    uint64_t clocks[2] = {24000000ull, 24000000ull};
    uint8_t d572_in[4], d572_out[4];

    memset(&ops, 0, sizeof(ops));
    memset(&sim, 0, sizeof(sim));
    memset(regs, 0, sizeof(regs));
    ops.call = s2r_call;
    ops.call_oob = s2r_call_oob;
    ops.dart_power = s2r_dart_power;

    CHECK(asi_dcp_h17g_client_init_v27_2(&client, &ops, &sim, regs, 5, 0, 0,
                                         clocks, 2, 0x2000000ull) ==
          ASI_DCP_H17G_CLIENT_OK);

    /* Suspend: A464(0) -> A539 x2 -> A537(1) -> A539 -> A462 -> A534(0) on CMD */
    CHECK(asi_dcp_h17g_client_s2r_power(&client, false, true, false) ==
          ASI_DCP_H17G_CLIENT_OK);
    CHECK(sim.count == 7);
    CHECK(strcmp(sim.log[0].tag, "A464") == 0 && sim.log[0].in_len == 8 && sim.log[0].oob == 0);
    CHECK(strcmp(sim.log[1].tag, "A539") == 0 && sim.log[1].in_len == 0 && sim.log[1].oob == 0);
    CHECK(strcmp(sim.log[2].tag, "A539") == 0 && sim.log[2].in_len == 0 && sim.log[2].oob == 0);
    CHECK(strcmp(sim.log[3].tag, "A537") == 0 && sim.log[3].in_len == 4 && sim.log[3].in_bytes[0] == 1);
    CHECK(strcmp(sim.log[4].tag, "A539") == 0 && sim.log[4].in_len == 0);
    CHECK(strcmp(sim.log[5].tag, "A462") == 0 && sim.log[5].in_len == 0);
    CHECK(strcmp(sim.log[6].tag, "A534") == 0 && sim.log[6].in_len == 16 && sim.log[6].out_len == 8 && sim.log[6].oob == 0);
    CHECK(sim.log[6].in_bytes[0] == 0 && sim.log[6].in_bytes[13] == 0xaa &&
          sim.log[6].in_bytes[14] == 0xaa && sim.log[6].in_bytes[15] == 0xaa);

    /* D572(0) callback -> tracks off + replies 4 zero bytes */
    memset(d572_in, 0, sizeof(d572_in));
    memset(d572_out, 0xee, sizeof(d572_out));
    CHECK(asi_dcp_h17g_client_callback(&client, "D572", d572_in, 4, d572_out, 4) ==
          ASI_DCP_H17G_CLIENT_OK);
    CHECK(all_bytes(d572_out, 4, 0));
    CHECK(client.dart_power_events == 1 && client.last_dart_power_on == 0);
    CHECK(sim.dart_cb_count == 1 && sim.dart_cb_last == 0);

    /* AP link release: A550 with 0xaaaa0000 */
    CHECK(asi_dcp_h17g_client_s2r_release(&client) == ASI_DCP_H17G_CLIENT_OK);
    CHECK(sim.count == 8);
    CHECK(strcmp(sim.log[7].tag, "A550") == 0 && sim.log[7].in_len == 4 && sim.log[7].out_len == 0);
    CHECK(sim.log[7].in_bytes[0] == 0x00 && sim.log[7].in_bytes[1] == 0x00 &&
          sim.log[7].in_bytes[2] == 0xaa && sim.log[7].in_bytes[3] == 0xaa);

    /* Wake: same prefix + A534(1) on OOBCMD */
    sim.count = 0;
    CHECK(asi_dcp_h17g_client_s2r_power(&client, true, true, true) ==
          ASI_DCP_H17G_CLIENT_OK);
    CHECK(sim.count == 7);
    CHECK(strcmp(sim.log[6].tag, "A534") == 0 && sim.log[6].oob == 1 &&
          sim.log[6].in_bytes[0] == 1 && sim.log[6].in_bytes[13] == 0xaa);

    /* D572(1) callback */
    d572_in[0] = 1;
    CHECK(asi_dcp_h17g_client_callback(&client, "D572", d572_in, 4, d572_out, 4) ==
          ASI_DCP_H17G_CLIENT_OK);
    CHECK(client.dart_power_events == 2 && client.last_dart_power_on == 1);
    CHECK(sim.dart_cb_count == 2 && sim.dart_cb_last == 1);

    /* Verify T8142 S2R power layout matches PR 1941 */
    CHECK(asi_dcp_s2r_layout_t8142.disp_cpu == 0x10000u);
    CHECK(asi_dcp_s2r_layout_t8142.disp_fe == 0x318u);
    CHECK(asi_dcp_s2r_layout_t8142.disp_sys == 0x290u);
    CHECK(asi_dcp_s2r_layout_t8142.ret_ff == 0x11ccu);
    CHECK(asi_dcp_s2r_layout_t8142.ret_mem == 0x11f0u);
    CHECK(asi_dcp_s2r_layout_t8142.dcp_streams == ((1u << 23) | (1u << 24)));
    CHECK(asi_dcp_s2r_layout_t8142.disp_streams == ((1u << 0) | (1u << 16)));
    CHECK(asi_dcp_s2r_layout_t8142.pmc_dcp == 0u && asi_dcp_s2r_layout_t8142.no_secure_port == 1u);
    CHECK(asi_dcp_s2r_layout_t8142.fe_first == 0u);
    CHECK(asi_dcp_s2r_layout_t8142.has_ps_wr_dis == 1u);

    /* Verify T6030 (J514s) S2R power layout matches Linux dcp_s2r_t6030 & t6030-pmgr.dtsi:
     * disp_cpu=0x10000 (child of disp_fe), disp_fe=0x258, disp_sys=0x1c0,
     * ret_ff=0xe6c, ret_mem=0xe90, fe_first=0, has_ps_wr_dis=0, panel_off_only=1. */
    CHECK(asi_dcp_s2r_layout_t6030.disp_cpu == 0x10000u);
    CHECK(asi_dcp_s2r_layout_t6030.disp_fe == 0x258u);
    CHECK(asi_dcp_s2r_layout_t6030.disp_sys == 0x1c0u);
    CHECK(asi_dcp_s2r_layout_t6030.ret_ff == 0xe6cu);
    CHECK(asi_dcp_s2r_layout_t6030.ret_mem == 0xe90u);
    CHECK(asi_dcp_s2r_layout_t6030.dcp_streams == (1u << 5));
    CHECK(asi_dcp_s2r_layout_t6030.disp_streams == ((1u << 0) | (1u << 4)));
    CHECK(asi_dcp_s2r_layout_t6030.pmc_dcp == 0u && asi_dcp_s2r_layout_t6030.no_secure_port == 1u);
    CHECK(asi_dcp_s2r_layout_t6030.fe_first == 0u);
    CHECK(asi_dcp_s2r_layout_t6030.has_ps_wr_dis == 0u);
    CHECK(asi_dcp_s2r_layout_t6030.panel_off_only == 1u);

    /* Verify T6030 v27.2 D003 extended reply reports SOC-DEV-BWR[1] offset 0x988 and size 8. */
    {
        struct asi_dcp_h17g_client t6030_client;
        struct asi_dcp_h17g_window t6030_regs[5];
        uint8_t d003_in[4] = {0, 0, 0, 0};
        uint8_t d003_out[0x2c];

        memset(t6030_regs, 0, sizeof(t6030_regs));
        t6030_regs[4].base = 0x3503d0000ull;
        t6030_regs[4].length = 0x4000u;
        CHECK(asi_dcp_h17g_client_init_v27_2(&t6030_client, &ops, &sim, t6030_regs, 5,
                                             0x3503d0988ull, 0ull, clocks, 2,
                                             0x2000000ull) == ASI_DCP_H17G_CLIENT_OK);
        memset(d003_out, 0xee, sizeof(d003_out));
        CHECK(asi_dcp_h17g_client_callback(&t6030_client, "D003", d003_in,
                                           sizeof(d003_in), d003_out,
                                           sizeof(d003_out)) == ASI_DCP_H17G_CLIENT_OK);
        CHECK(d003_out[0x14] == 0x88u && d003_out[0x15] == 0x09u &&
              d003_out[0x16] == 0x00u && d003_out[0x17] == 0x00u);
        CHECK(d003_out[0x1c] == 0x08u && d003_out[0x1d] == 0x00u &&
              d003_out[0x1e] == 0x00u && d003_out[0x1f] == 0x00u);
    }

    /* Verify T6031 (J516c) S2R power layout matches Linux dcp_s2r_t6031 & t6031-dcp.dtsi:
     * FM-DISP-1: disp_cpu=0x2a0, disp_fe=0x298, disp_sys=0x200, ret_ff=0xa1c, ret_mem=0xa40
     * FM-DISP-2: fe_first=1 (DISP_FE is leaf child of DISP_CPU), has_ps_wr_dis=0
     * dcp_streams=BIT(5), disp_streams=BIT(0)|BIT(4). */
    CHECK(asi_dcp_s2r_layout_t6031.disp_cpu == 0x2a0u);
    CHECK(asi_dcp_s2r_layout_t6031.disp_fe == 0x298u);
    CHECK(asi_dcp_s2r_layout_t6031.disp_sys == 0x200u);
    CHECK(asi_dcp_s2r_layout_t6031.ret_ff == 0xa1cu);
    CHECK(asi_dcp_s2r_layout_t6031.ret_mem == 0xa40u);
    CHECK(asi_dcp_s2r_layout_t6031.dcp_streams == (1u << 5));
    CHECK(asi_dcp_s2r_layout_t6031.disp_streams == ((1u << 0) | (1u << 4)));
    CHECK(asi_dcp_s2r_layout_t6031.pmc_dcp == 0u && asi_dcp_s2r_layout_t6031.no_secure_port == 1u);
    CHECK(asi_dcp_s2r_layout_t6031.fe_first == 1u);
    CHECK(asi_dcp_s2r_layout_t6031.has_ps_wr_dis == 0u);

    /* Verify M4 family (T8132 / T6040 / T6041) S2R power layouts against
     * Linux sleep.c, t8132-pmgr.dtsi, and t6040-pmgr.dtsi. */
    CHECK(asi_dcp_s2r_layout_t8132.disp_cpu == 0x10000u);
    CHECK(asi_dcp_s2r_layout_t8132.disp_fe == 0x248u);
    CHECK(asi_dcp_s2r_layout_t8132.disp_sys == 0x240u);
    CHECK(asi_dcp_s2r_layout_t8132.ret_ff == 0x104cu);
    CHECK(asi_dcp_s2r_layout_t8132.ret_mem == 0x1070u);
    CHECK(asi_dcp_s2r_layout_t8132.dcp_streams == ((1u << 23) | (1u << 24)));
    CHECK(asi_dcp_s2r_layout_t8132.disp_streams == ((1u << 0) | (1u << 16)));
    CHECK(asi_dcp_s2r_layout_t8132.fe_first == 0u &&
          asi_dcp_s2r_layout_t8132.has_ps_wr_dis == 0u &&
          asi_dcp_s2r_layout_t8132.panel_off_only == 1u);

    CHECK(asi_dcp_s2r_layout_t6040.disp_cpu == 0x10000u);
    CHECK(asi_dcp_s2r_layout_t6040.disp_fe == 0x368u);
    CHECK(asi_dcp_s2r_layout_t6040.disp_sys == 0x258u);
    CHECK(asi_dcp_s2r_layout_t6040.ret_ff == 0u &&
          asi_dcp_s2r_layout_t6040.ret_mem == 0u);
    CHECK(asi_dcp_s2r_layout_t6040.dcp_streams == (1u << 23));
    CHECK(asi_dcp_s2r_layout_t6040.disp_streams == ((1u << 0) | (1u << 16)));
    CHECK(asi_dcp_s2r_layout_t6040.panel_off_only == 1u);

    CHECK(memcmp(&asi_dcp_s2r_layout_t6040, &asi_dcp_s2r_layout_t6041,
                 sizeof(asi_dcp_s2r_layout_t6040)) == 0);
}

int main(void)
{
    uint16_t endian = 1;
    CHECK(*(uint8_t *)&endian == 1);
    test_linux_tables();
    test_start_sequence();
    test_boot_failures();
    test_bounds();
    test_s2r_sequence();
    puts("IOMFB H17G client: start sequence, callback storm, bounds and Linux "
         "table cross-check passed");
    return 0;
}
