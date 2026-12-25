/* SPDX-License-Identifier: MIT */
#include "../AppleDcpAfkTransportCore.h"
#include "../AppleDcpRtkitTransportCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_IOVA_BASE UINT64_C(0x10000000000)
#define TEST_IOVA_LENGTH NTASI_DART_HANDOFF_WINDOW_SIZE

#if defined(_MSC_VER)
#define TEST_ALIGN __declspec(align(NTASI_DART_PAGE_SIZE))
#else
#define TEST_ALIGN __attribute__((aligned(NTASI_DART_PAGE_SIZE)))
#endif

struct fixture {
    TEST_ALIGN uint64_t root[NTASI_DART_HANDOFF_TABLE_ENTRIES];
    TEST_ALIGN uint64_t table[NTASI_DART_HANDOFF_TABLE_ENTRIES];
    TEST_ALIGN uint8_t shared_page[NTASI_DART_PAGE_SIZE];
    uint64_t physical_page;
    unsigned fail_invalidations;
    unsigned table_allocations;
    unsigned table_releases;
    unsigned page_releases;
    uint8_t expected_rtkit_endpoint;
    uint32_t cpu_control;
    unsigned cpu_stop_stuck;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-transport-lifetime: FAIL: %s\n", what);
        exit(1);
    }
}

static int allocate_table(void *opaque, uint64_t **cpu_address,
                          uint64_t *physical_address)
{
    struct fixture *fixture = opaque;

    if (fixture->table_allocations != 0u)
        return -1;
    fixture->table_allocations++;
    *cpu_address = fixture->table;
    *physical_address = UINT64_C(0x180000000);
    return 0;
}

static void release_table(void *opaque, uint64_t *cpu_address,
                          uint64_t physical_address)
{
    struct fixture *fixture = opaque;

    check(cpu_address == fixture->table &&
              physical_address == UINT64_C(0x180000000),
          "DART table release identity");
    fixture->table_releases++;
}

static void publish_barrier(void *opaque)
{
    (void)opaque;
}

static int invalidate(void *opaque)
{
    struct fixture *fixture = opaque;

    if (fixture->fail_invalidations != 0u) {
        fixture->fail_invalidations--;
        return -1;
    }
    return 0;
}

static const struct ntasi_dart_handoff_ops dart_ops = {
    allocate_table,
    release_table,
    publish_barrier,
    invalidate,
};

static void initialize_dart(struct fixture *fixture,
                            struct ntasi_dart_handoff_runtime *dart,
                            uint64_t physical_page)
{
    uint64_t *roots[NTASI_DART_HANDOFF_ROOT_COUNT];

    memset(fixture, 0, sizeof(*fixture));
    fixture->physical_page = physical_page;
    roots[0] = fixture->root;
    check(ntasi_dart_handoff_init(
              dart, roots, TEST_IOVA_BASE, TEST_IOVA_LENGTH,
              &dart_ops, fixture) == NTASI_DART_HANDOFF_OK,
          "DART init");
}

static uint32_t asc_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    if (offset == NTASI_ASC_CPU_CONTROL)
        return fixture->cpu_control;
    return NTASI_ASC_MBOX_CONTROL_EMPTY;
}

static uint64_t asc_read64(void *opaque, uint32_t offset)
{
    (void)opaque;
    (void)offset;
    return 0u;
}

static void asc_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "ASC CPU write offset");
    if (fixture->cpu_stop_stuck &&
        (value & NTASI_ASC_CPU_CONTROL_START) == 0u) {
        value |= NTASI_ASC_CPU_CONTROL_START;
    }
    fixture->cpu_control = value;
}

static void asc_write64(void *opaque, uint32_t offset, uint64_t value)
{
    (void)opaque;
    (void)offset;
    (void)value;
}

static const struct ntasi_asc_ops asc_ops = {
    asc_read32,
    asc_write32,
    asc_read32,
    asc_read64,
    asc_write64,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

static int rtkit_allocate_pages(
    void *opaque, uint8_t endpoint, size_t size, size_t alignment,
    struct asi_dcp_rtkit_page_allocation *allocation)
{
    (void)opaque;
    (void)endpoint;
    (void)size;
    (void)alignment;
    (void)allocation;
    return -1;
}

static void rtkit_release_pages(
    void *opaque, uint8_t endpoint,
    struct asi_dcp_rtkit_page_allocation *allocation)
{
    struct fixture *fixture = opaque;

    check(endpoint == fixture->expected_rtkit_endpoint &&
              allocation->cpu_address == fixture->shared_page,
          "RTKit page release identity");
    fixture->page_releases++;
}

static const struct asi_dcp_rtkit_transport_ops rtkit_ops = {
    rtkit_allocate_pages,
    rtkit_release_pages,
    NULL,
};

static int afk_allocate_pages(
    void *opaque, size_t size, size_t alignment,
    struct asi_dcp_afk_page_allocation *allocation)
{
    (void)opaque;
    (void)size;
    (void)alignment;
    (void)allocation;
    return -1;
}

static void afk_release_pages(
    void *opaque, struct asi_dcp_afk_page_allocation *allocation)
{
    struct fixture *fixture = opaque;

    check(allocation->cpu_address == fixture->shared_page,
          "AFK page release identity");
    fixture->page_releases++;
}

static int afk_send(void *opaque, uint8_t endpoint, uint64_t payload)
{
    (void)opaque;
    (void)endpoint;
    (void)payload;
    return 0;
}

static const struct asi_dcp_afk_transport_ops afk_ops = {
    afk_allocate_pages,
    afk_release_pages,
    afk_send,
    NULL,
    NULL,
};

static void test_rtkit_release_retry(void)
{
    struct fixture fixture;
    struct ntasi_dart_handoff_runtime dart;
    struct ntasi_asc_transport asc;
    struct asi_dcp_rtkit_transport transport;
    struct asi_dcp_rtkit_buffer *buffer;
    uint64_t iova = 0u;

    initialize_dart(&fixture, &dart, UINT64_C(0x300000000));
    check(ntasi_asc_init(&asc, &asc_ops, &fixture, 1u) == NTASI_ASC_OK,
          "ASC init");
    check(asi_dcp_rtkit_transport_init(
              &transport, &dart, &asc, &rtkit_ops, &fixture, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK,
          "RTKit transport init");
    check(ntasi_dart_handoff_map_pages(
              &dart, &fixture.physical_page, 1u, &iova) ==
              NTASI_DART_HANDOFF_OK,
          "RTKit page map");

    buffer = &transport.buffers[0];
    buffer->allocation.cpu_address = fixture.shared_page;
    buffer->allocation.size = sizeof(fixture.shared_page);
    buffer->allocation.physical_pages = &fixture.physical_page;
    buffer->allocation.page_count = 1u;
    buffer->iova = iova;
    buffer->mapped_length = NTASI_DART_PAGE_SIZE;
    buffer->endpoint = NTASI_RTKIT_EP_CRASHLOG;
    fixture.expected_rtkit_endpoint = NTASI_RTKIT_EP_CRASHLOG;
    buffer->allocation_active = 1u;
    buffer->mapping_owned = 1u;
    transport.rtkit.crashlog.cpu_address = fixture.shared_page;
    transport.rtkit.crashlog.device_address = iova;
    transport.rtkit.crashlog.size = NTASI_DART_PAGE_SIZE;

    fixture.fail_invalidations = 1u;
    check(asi_dcp_rtkit_transport_release(&transport) ==
              ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE,
          "RTKit first release reports invalidate failure");
    check(buffer->allocation_active != 0u &&
              buffer->mapping_owned != 0u &&
              buffer->release_pending != 0u &&
              fixture.page_releases == 0u,
          "RTKit failed release pins mapping and pages");
    check(asi_dcp_rtkit_transport_release(&transport) ==
              ASI_DCP_RTKIT_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "RTKit ordinary release resumes retained cleanup");
    check(asi_dcp_rtkit_transport_release(&transport) ==
              ASI_DCP_RTKIT_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "RTKit third release is idempotent");
    check(ntasi_dart_handoff_detach(&dart) == NTASI_DART_HANDOFF_OK,
          "RTKit DART detach after retry");
}

static void test_rtkit_application_release_retry(void)
{
    struct fixture fixture;
    struct ntasi_dart_handoff_runtime dart;
    struct ntasi_asc_transport asc;
    struct asi_dcp_rtkit_transport transport;
    struct asi_dcp_rtkit_buffer *buffer;
    uint64_t iova = 0u;
    const uint8_t endpoint = 0x37u;

    initialize_dart(&fixture, &dart, UINT64_C(0x305000000));
    check(ntasi_asc_init(&asc, &asc_ops, &fixture, 1u) == NTASI_ASC_OK,
          "application ASC init");
    check(asi_dcp_rtkit_transport_init(
              &transport, &dart, &asc, &rtkit_ops, &fixture, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK,
          "application RTKit transport init");
    check(ntasi_dart_handoff_map_pages(
              &dart, &fixture.physical_page, 1u, &iova) ==
              NTASI_DART_HANDOFF_OK,
          "application page map");

    buffer = &transport.application;
    buffer->allocation.cpu_address = fixture.shared_page;
    buffer->allocation.size = sizeof(fixture.shared_page);
    buffer->allocation.physical_pages = &fixture.physical_page;
    buffer->allocation.page_count = 1u;
    buffer->iova = iova;
    buffer->mapped_length = NTASI_DART_PAGE_SIZE;
    buffer->endpoint = endpoint;
    buffer->allocation_active = 1u;
    buffer->mapping_owned = 1u;
    fixture.expected_rtkit_endpoint = endpoint;

    fixture.fail_invalidations = 1u;
    check(asi_dcp_rtkit_transport_release(&transport) ==
              ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE,
          "application first release reports invalidate failure");
    check(buffer->allocation_active != 0u &&
              buffer->mapping_owned != 0u &&
              buffer->release_pending != 0u &&
              fixture.page_releases == 0u,
          "application failed release pins mapping and pages");
    check(asi_dcp_rtkit_transport_release(&transport) ==
              ASI_DCP_RTKIT_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "ordinary release resumes application cleanup");
    check(asi_dcp_rtkit_transport_release(&transport) ==
              ASI_DCP_RTKIT_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "application third release is idempotent");
    check(ntasi_dart_handoff_detach(&dart) == NTASI_DART_HANDOFF_OK,
          "application DART detach after retry");
}

static void test_rtkit_partial_boot_abort(void)
{
    struct fixture fixture;
    struct ntasi_dart_handoff_runtime dart;
    struct ntasi_asc_transport asc;
    struct asi_dcp_rtkit_transport transport;
    struct asi_dcp_rtkit_buffer *buffer;
    uint64_t iova = 0u;

    initialize_dart(&fixture, &dart, UINT64_C(0x308000000));
    check(ntasi_asc_init(&asc, &asc_ops, &fixture, 2u) == NTASI_ASC_OK,
          "abort ASC init");
    check(asi_dcp_rtkit_transport_init(
              &transport, &dart, &asc, &rtkit_ops, &fixture, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK,
          "abort RTKit transport init");
    check(ntasi_dart_handoff_map_pages(
              &dart, &fixture.physical_page, 1u, &iova) ==
              NTASI_DART_HANDOFF_OK,
          "abort page map");

    buffer = &transport.buffers[0];
    buffer->allocation.cpu_address = fixture.shared_page;
    buffer->allocation.size = sizeof(fixture.shared_page);
    buffer->allocation.physical_pages = &fixture.physical_page;
    buffer->allocation.page_count = 1u;
    buffer->iova = iova;
    buffer->mapped_length = NTASI_DART_PAGE_SIZE;
    buffer->endpoint = NTASI_RTKIT_EP_CRASHLOG;
    buffer->allocation_active = 1u;
    buffer->mapping_owned = 1u;
    buffer->firmware_has_buffer = 1u;
    transport.rtkit.crashlog.cpu_address = fixture.shared_page;
    transport.rtkit.crashlog.device_address = iova;
    transport.rtkit.crashlog.size = NTASI_DART_PAGE_SIZE;
    fixture.expected_rtkit_endpoint = NTASI_RTKIT_EP_CRASHLOG;
    fixture.cpu_control = NTASI_ASC_CPU_CONTROL_START;
    fixture.cpu_stop_stuck = 1u;

    check(asi_dcp_rtkit_transport_abort_boot(&transport, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_ERR_STATE,
          "stuck partial-Boot CPU refuses abort");
    check(buffer->firmware_has_buffer != 0u &&
              buffer->allocation_active != 0u &&
              buffer->mapping_owned != 0u &&
              fixture.page_releases == 0u,
          "failed CPU stop retains firmware pages and mapping");

    fixture.cpu_stop_stuck = 0u;
    fixture.fail_invalidations = 1u;
    check(asi_dcp_rtkit_transport_abort_boot(&transport, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_ERR_RELEASE,
          "partial-Boot abort reports invalidate failure");
    check((fixture.cpu_control & NTASI_ASC_CPU_CONTROL_START) == 0u &&
              buffer->firmware_has_buffer == 0u &&
              buffer->allocation_active != 0u &&
              buffer->mapping_owned != 0u &&
              buffer->release_pending != 0u &&
              fixture.page_releases == 0u,
          "successful CPU stop retains invalidate retry ownership");
    check(asi_dcp_rtkit_transport_abort_boot(&transport, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "partial-Boot abort retry releases pages exactly once");
    check(asi_dcp_rtkit_transport_abort_boot(&transport, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "partial-Boot abort is idempotent after release");
    check(ntasi_dart_handoff_detach(&dart) == NTASI_DART_HANDOFF_OK,
          "abort DART detach after retry");

    initialize_dart(&fixture, &dart, UINT64_C(0x309000000));
    check(ntasi_asc_init(&asc, &asc_ops, &fixture, 2u) == NTASI_ASC_OK,
          "pre-start ASC init");
    check(asi_dcp_rtkit_transport_init(
              &transport, &dart, &asc, &rtkit_ops, &fixture, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK,
          "pre-start RTKit transport init");
    check(asi_dcp_rtkit_transport_abort_boot(&transport, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK,
          "pre-start abort is a safe no-op release");
    check(ntasi_dart_handoff_detach(&dart) == NTASI_DART_HANDOFF_OK,
          "pre-start DART detach");

    initialize_dart(&fixture, &dart, UINT64_C(0x30a000000));
    check(ntasi_asc_init(&asc, &asc_ops, &fixture, 2u) == NTASI_ASC_OK,
          "fail-stop ASC init");
    check(asi_dcp_rtkit_transport_init(
              &transport, &dart, &asc, &rtkit_ops, &fixture, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK,
          "fail-stop RTKit transport init");
    transport.rtkit.booted = true;
    fixture.cpu_control = NTASI_ASC_CPU_CONTROL_START;
    check(asi_dcp_rtkit_transport_abort_boot(&transport, 1u) ==
              ASI_DCP_RTKIT_TRANSPORT_OK &&
              !transport.rtkit.booted &&
              (fixture.cpu_control & NTASI_ASC_CPU_CONTROL_START) == 0u,
          "failed graceful quiesce falls back to bounded CPU stop");
    check(ntasi_dart_handoff_detach(&dart) == NTASI_DART_HANDOFF_OK,
          "fail-stop DART detach");
}

static void test_afk_release_retry(void)
{
    struct fixture fixture;
    struct ntasi_dart_handoff_runtime dart;
    struct asi_dcp_afk_transport transport;
    uint64_t iova = 0u;

    initialize_dart(&fixture, &dart, UINT64_C(0x310000000));
    check(asi_dcp_afk_transport_init(
              &transport, &dart, 0x23u, &afk_ops, &fixture) ==
              ASI_DCP_AFK_TRANSPORT_OK,
          "AFK transport init");
    check(ntasi_dart_handoff_map_pages(
              &dart, &fixture.physical_page, 1u, &iova) ==
              NTASI_DART_HANDOFF_OK,
          "AFK page map");

    transport.allocation.cpu_address = fixture.shared_page;
    transport.allocation.size = sizeof(fixture.shared_page);
    transport.allocation.physical_pages = &fixture.physical_page;
    transport.allocation.page_count = 1u;
    transport.iova = iova;
    transport.mapped_length = NTASI_DART_PAGE_SIZE;
    transport.allocation_active = 1u;
    transport.mapping_owned = 1u;
    transport.afk.buffer.cpu_address = fixture.shared_page;
    transport.afk.buffer.device_address = iova;
    transport.afk.buffer.size = NTASI_DART_PAGE_SIZE;

    fixture.fail_invalidations = 1u;
    check(asi_dcp_afk_transport_release(&transport) ==
              ASI_DCP_AFK_TRANSPORT_ERR_RELEASE,
          "AFK first release reports invalidate failure");
    check(transport.allocation_active != 0u &&
              transport.mapping_owned != 0u &&
              transport.release_pending != 0u &&
              fixture.page_releases == 0u,
          "AFK failed release pins mapping and pages");
    check(asi_dcp_afk_transport_release(&transport) ==
              ASI_DCP_AFK_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "AFK ordinary release resumes retained cleanup");
    check(asi_dcp_afk_transport_release(&transport) ==
              ASI_DCP_AFK_TRANSPORT_OK &&
              fixture.page_releases == 1u,
          "AFK third release is idempotent");
    check(ntasi_dart_handoff_detach(&dart) == NTASI_DART_HANDOFF_OK,
          "AFK DART detach after retry");
}

int main(void)
{
    test_rtkit_release_retry();
    test_rtkit_application_release_retry();
    test_rtkit_partial_boot_abort();
    test_afk_release_retry();
    puts("apple-dcp-transport-lifetime: retained release retry passed");
    return 0;
}
