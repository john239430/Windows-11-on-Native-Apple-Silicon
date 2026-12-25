/* SPDX-License-Identifier: MIT */
/*
 * Pure validators for the AppleAgxWddm kernel<->userspace contract.
 *
 * Every function here is total: no allocation, no OS calls, no undefined
 * behaviour on any input including NULL. The miniport calls these from
 * DxgkDdiCreateAllocation / CreateContext / SubmitCommand / Escape, and
 * userspace may call the identical code to pre-validate. One implementation,
 * so the two sides cannot disagree.
 *
 * Overflow discipline: every add that could wrap is checked before it is
 * performed, never after.
 */

#include "agxw_contract.h"

/* Section 1 of agxw_agreement.h: the one package version, in every binary
 * that compiles this file (the kernel image, our D3D11 DLL, vulkan_asahi.dll).
 * `used` keeps it through the linkers' garbage collection; the build script
 * checks the bytes in each output. */
__attribute__((used)) const char agxw_package_version_marker[] =
    AGXW_PACKAGE_VERSION_MARKER;

#include <string.h>

int agxw_perf_elapsed(uint64_t start, uint64_t end, uint64_t *out_ticks)
{
    if (out_ticks == NULL || end < start)
        return -1;
    *out_ticks = end - start;
    return 0;
}

int agxw_perf_scope_begin(struct agxw_perf_scope *scope, uint64_t start,
                          uint32_t initial_phase)
{
    if (scope == NULL || initial_phase >= AGXW_SUBMIT_PERF_PHASE_COUNT)
        return -1;
    scope->start = start;
    scope->active_phase = initial_phase;
    scope->visited_mask = 0u;
    scope->active = 1u;
    return 0;
}

static int agxw_perf_scope_close_interval(
    struct agxw_perf_scope *scope, uint64_t now,
    struct agxw_perf_interval *out_interval)
{
    uint64_t ticks;
    uint32_t bit;

    if (scope == NULL || out_interval == NULL || scope->active == 0u ||
        scope->active_phase >= AGXW_SUBMIT_PERF_PHASE_COUNT ||
        agxw_perf_elapsed(scope->start, now, &ticks) != 0) {
        return -1;
    }
    bit = UINT32_C(1) << scope->active_phase;
    out_interval->ticks = ticks;
    out_interval->phase = scope->active_phase;
    out_interval->first_sample =
        (scope->visited_mask & bit) == 0u ? 1u : 0u;
    scope->visited_mask |= bit;
    scope->start = now;
    return 0;
}

int agxw_perf_scope_transition(struct agxw_perf_scope *scope, uint64_t now,
                               uint32_t next_phase,
                               struct agxw_perf_interval *out_interval)
{
    if (next_phase >= AGXW_SUBMIT_PERF_PHASE_COUNT ||
        agxw_perf_scope_close_interval(scope, now, out_interval) != 0) {
        return -1;
    }
    scope->active_phase = next_phase;
    return 0;
}

int agxw_perf_scope_finish(struct agxw_perf_scope *scope, uint64_t now,
                           struct agxw_perf_interval *out_interval)
{
    if (agxw_perf_scope_close_interval(scope, now, out_interval) != 0)
        return -1;
    scope->active = 0u;
    return 0;
}

int agxw_diagnostics_should_persist(
    uint32_t diagnostics_level,
    enum agxw_diagnostics_persistence_reason reason)
{
    switch (reason) {
    case AGXW_DIAG_PERSIST_SUCCESS:
        return diagnostics_level == AGXW_DIAG_LEVEL_FULL;
    case AGXW_DIAG_PERSIST_FAILURE:
    case AGXW_DIAG_PERSIST_LIFECYCLE:
        return 1;
    default:
        return 0;
    }
}

int agxw_va_range_is_bindable(uint64_t base, uint64_t size)
{
    if (size == 0) {
        return 0;
    }
    /* Contract rule G1: 16 KiB granularity on both ends. */
    if ((base & AGXW_PAGE_MASK) != 0 || (size & AGXW_PAGE_MASK) != 0) {
        return 0;
    }
    /* base + size must not wrap. */
    if (base > UINT64_MAX - size) {
        return 0;
    }
    return 1;
}

int agxw_va_range_is_user(uint64_t base, uint64_t size)
{
    uint64_t end;

    if (!agxw_va_range_is_bindable(base, size)) {
        return 0;
    }
    end = base + size;
    if (base < AGXW_VM_USER_START || end > AGXW_VM_USER_END) {
        return 0;
    }
    /* Must not overlap the single kernel/firmware page that sits inside the
     * user window (uat.c:667-703, agx_initdata.h:1055). Half-open intervals
     * overlap iff each start is below the other's end. */
    if (base < AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE &&
        AGXW_VM_KERNEL_CARVEOUT_BASE < end) {
        return 0;
    }
    return 1;
}

void agxw_va_layout_g14(struct agxw_va_layout *out)
{
    if (out == NULL)
        return;
    out->user_start = AGXW_VM_USER_START;
    out->user_end = AGXW_VM_USER_END;
    out->internal_start = AGXW_VM_KERNEL_CARVEOUT_BASE;
    out->internal_end =
        AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE;
    out->internal2_start = 0u;
    out->internal2_end = 0u;
}

int agxw_va_layout_from_params_ex(uint32_t gpu_generation, uint32_t gpu_variant,
                                  uint64_t vm_start, uint64_t vm_end,
                                  uint64_t vm_kernel_min_size,
                                  struct agxw_va_layout *out)
{
    uint64_t drv_start, drv_end, drv2_start = 0u, drv2_end = 0u;

    if (out == NULL)
        return -1;
    if (gpu_generation < 15u) {
        agxw_va_layout_g14(out);
        return 0;
    }

    /* Gen 16 includes J715 (T8132 on the agx16 backend): its fixed driver ranges
     * are these native-AGX3 windows (asserted below the function). */
    if (gpu_generation == 15u || gpu_generation == 16u ||
        (gpu_generation == 17u && gpu_variant == 0x50u /* 'P' (T8140 G17P) */)) {
        drv_start = AGXW_J516C_DRIVER_START;
        drv_end = AGXW_J516C_DRIVER_END;
        drv2_start = AGXW_J516C_DRIVER2_START;
        drv2_end = AGXW_J516C_DRIVER2_END;
    } else {
        drv_start = AGXW_J813_DRIVER_START;
        drv_end = AGXW_J813_DRIVER_END;
    }

    out->user_start = out->user_end = 0u;
    out->internal_start = out->internal_end = 0u;
    out->internal2_start = out->internal2_end = 0u;
    if ((vm_start & AGXW_PAGE_MASK) != 0u || (vm_end & AGXW_PAGE_MASK) != 0u ||
        (vm_kernel_min_size & AGXW_PAGE_MASK) != 0u || vm_start == 0u ||
        vm_start > drv_start || drv_end > vm_end ||
        (drv2_end > drv2_start && (vm_start > drv2_start || drv2_end > vm_end)) ||
        vm_end > AGXW_J813_VA_LIMIT || vm_kernel_min_size == 0u ||
        vm_kernel_min_size > drv_end - drv_start)
        return -1;

    out->user_start = vm_start;
    out->user_end = vm_end;
    out->internal_start = drv_start;
    out->internal_end = drv_end;
    out->internal2_start = drv2_start;
    out->internal2_end = drv2_end;
    return 0;
}

/* J715's GET_PARAMS (gen 16) is described by the native-AGX3 windows above; the
 * agx16 core keeps every object at the fixed J715 VAs, so the two must agree. */
_Static_assert(AGXW_J715_DRIVER_START == AGXW_J516C_DRIVER_START &&
                   AGXW_J715_DRIVER_END == AGXW_J516C_DRIVER_END &&
                   AGXW_J715_DRIVER2_START == AGXW_J516C_DRIVER2_START &&
                   AGXW_J715_DRIVER2_END == AGXW_J516C_DRIVER2_END,
               "J715 driver ranges are the gen-16 native AGX3 windows");

int agxw_va_layout_from_params(uint32_t gpu_generation, uint64_t vm_start,
                               uint64_t vm_end, uint64_t vm_kernel_min_size,
                               struct agxw_va_layout *out)
{
    return agxw_va_layout_from_params_ex(gpu_generation, 0u, vm_start, vm_end,
                                         vm_kernel_min_size, out);
}

int agxw_va_layout_range_is_user(const struct agxw_va_layout *layout,
                                 uint64_t base, uint64_t size)
{
    uint64_t end;

    if (layout == NULL || !agxw_va_range_is_bindable(base, size))
        return 0;
    end = base + size;
    if (base < layout->user_start || end > layout->user_end)
        return 0;
    /* Half-open intervals overlap iff each start is below the other's end. */
    if (base < layout->internal_end && layout->internal_start < end)
        return 0;
    if (layout->internal2_end > layout->internal2_start &&
        base < layout->internal2_end && layout->internal2_start < end)
        return 0;
    return 1;
}

static int agxw_va_layout_u64_is_user(const struct agxw_va_layout *layout,
                                      uint64_t address)
{
    uint64_t end;

    if (layout == NULL || (address & (sizeof(uint64_t) - 1u)) != 0u ||
        address > UINT64_MAX - sizeof(uint64_t))
        return 0;
    end = address + sizeof(uint64_t);
    if (address < layout->user_start || end > layout->user_end)
        return 0;
    if (address < layout->internal_end && layout->internal_start < end)
        return 0;
    if (layout->internal2_end > layout->internal2_start &&
        address < layout->internal2_end && layout->internal2_start < end)
        return 0;
    return 1;
}

int agxw_alloc_private_validate(const struct agxw_alloc_private *alloc,
                                uint32_t blob_size)
{
    if (alloc == NULL) {
        return -1;
    }
    /* The extensibility law lets the tail be missing, but never the fields we
     * must read to interpret the rest. */
    if (blob_size < sizeof(struct agxw_alloc_private)) {
        return -1;
    }
    if (alloc->version != AGXW_ALLOC_PRIVATE_VERSION) {
        return -1;
    }
    if (alloc->struct_size < sizeof(struct agxw_alloc_private) ||
        alloc->struct_size > blob_size) {
        return -1;
    }
    if (alloc->size == 0) {
        return -1;
    }
    /* Rounding up to a UAT page must not wrap. */
    if (alloc->size > UINT64_MAX - AGXW_PAGE_MASK) {
        return -1;
    }
    /* This also rejects the retired bit 3 (contract version 1's
     * AGXW_ALLOC_TIMESTAMP), which is exactly what we want: a stale consumer
     * fails loudly here rather than getting some new meaning silently. */
    if ((alloc->flags & ~(uint32_t)AGXW_ALLOC_FLAGS_ALL) != 0) {
        return -1;
    }
    /* A VM-private BO is by construction not shareable across processes. */
    if ((alloc->flags & AGXW_ALLOC_VM_PRIVATE) != 0 &&
        (alloc->flags & AGXW_ALLOC_SHAREABLE) != 0) {
        return -1;
    }
    /* A standard desktop primary is a CPU-accessible, resource-owned shared
     * object.  A DIRECT_SCANOUT primary is the deliberate WDDM 2.x
     * NonCpuVisiblePrimary exception: DEFAULT/CPUAccess=0 rendering and DCP
     * consume the same allocation-owned pages and Lock2 must fail. */
    if ((alloc->flags & AGXW_ALLOC_PRIMARY) != 0 &&
        ((alloc->flags & AGXW_ALLOC_SHAREABLE) == 0 ||
         (alloc->flags & (AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE |
                          AGXW_ALLOC_NO_CPU_MAP)) !=
             (((alloc->flags & AGXW_ALLOC_DIRECT_SCANOUT) != 0)
                  ? AGXW_ALLOC_NO_CPU_MAP
                  : 0u))) {
        return -1;
    }
#if AGXW_ENABLE_SCANOUT_ADOPTION
    /* A legacy donor is never itself a primary. Keeping that identity
     * separate from DIRECT_SCANOUT prevents the failed two-allocation
     * protocol from being reintroduced through an overloaded flag. */
    if ((alloc->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0 &&
        ((alloc->flags & AGXW_ALLOC_SHAREABLE) == 0 ||
         (alloc->flags &
          (AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE |
           AGXW_ALLOC_NO_CPU_MAP | AGXW_ALLOC_PITCH_ALIGN128 |
           AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING |
           AGXW_ALLOC_DIRECT_SCANOUT)) != 0)) {
        return -1;
    }
    /* Adoption is a primary-only property, and the adopted scanout contract
     * is the exact width*4 pitch. */
    if ((alloc->flags & AGXW_ALLOC_ADOPT_EXISTING) != 0 &&
        ((alloc->flags & AGXW_ALLOC_PRIMARY) == 0 ||
         (alloc->flags & AGXW_ALLOC_PITCH_ALIGN128) != 0)) {
        return -1;
    }
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */
    /* A direct primary owns the one canonical backing domain used by both AGX
     * and DCP. It is deliberately unrelated to the legacy donor latch. */
    if ((alloc->flags & AGXW_ALLOC_DIRECT_SCANOUT) != 0 &&
        ((alloc->flags &
          (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE)) !=
             (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE) ||
         (alloc->flags &
          (AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE |
           AGXW_ALLOC_SCANOUT_DONOR | AGXW_ALLOC_ADOPT_EXISTING)) != 0)) {
        return -1;
    }
    /* Explicit CPU shadow sync applies only to VM-private, CPU-visible
     * command-memory BOs; never shared, primary, or non-CPU-mapped ones. */
    if ((alloc->flags & AGXW_ALLOC_EXPLICIT_CPU_SYNC) != 0 &&
        ((alloc->flags & AGXW_ALLOC_VM_PRIVATE) == 0 ||
         (alloc->flags &
          (AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_NO_CPU_MAP |
           AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SCANOUT_DONOR |
           AGXW_ALLOC_ADOPT_EXISTING | AGXW_ALLOC_DIRECT_SCANOUT)) != 0)) {
        return -1;
    }
    if (alloc->align_log2 != 0 && alloc->align_log2 < AGXW_PAGE_BITS) {
        return -1;
    }
    /* Guard the shift in any consumer: 63 is the largest meaningful value. */
    if (alloc->align_log2 > 63u) {
        return -1;
    }
    if (alloc->reserved != 0 &&
        (alloc->flags & AGXW_ALLOC_SHAREABLE) == 0) {
        return -1;
    }
    if (alloc->reserved != 0 &&
        agxw_standard_desc_unpack(alloc->reserved, NULL, NULL, NULL) != 0) {
        return -1;
    }
    return 0;
}

int agxw_standard_desc_pack(uint32_t width, uint32_t height, uint32_t format,
                            uint64_t *out_descriptor)
{
    if (out_descriptor == NULL || width == 0 || height == 0 ||
        format > AGXW_STANDARD_DESC_FORMAT_MASK) {
        return -1;
    }

    if (format == 0 && height == 1 && width > AGXW_STANDARD_DESC_DIM_MASK) {
        /* D3D12 cross-adapter byte-buffer heap (D3DDDIFMT_UNKNOWN, >= 1 MiB). */
        *out_descriptor =
            (AGXW_STANDARD_DESC_BUFFER_TAG << 56) | (uint64_t)width;
        return 0;
    }

    if (width > AGXW_STANDARD_DESC_DIM_MASK ||
        height > AGXW_STANDARD_DESC_DIM_MASK) {
        return -1;
    }

    *out_descriptor =
        (AGXW_STANDARD_DESC_TAG << 56) |
        ((uint64_t)format << 40) |
        ((uint64_t)height << 20) |
        (uint64_t)width;
    return 0;
}

int agxw_standard_desc_unpack(uint64_t descriptor, uint32_t *out_width,
                              uint32_t *out_height, uint32_t *out_format)
{
    const uint64_t tag = descriptor >> 56;
    if (tag == AGXW_STANDARD_DESC_BUFFER_TAG) {
        const uint64_t payload = descriptor & UINT64_C(0x00ffffffffffffff);
        if (payload == 0 || payload > UINT32_MAX) {
            return -1;
        }
        if (out_width != NULL) {
            *out_width = (uint32_t)payload;
        }
        if (out_height != NULL) {
            *out_height = 1u;
        }
        if (out_format != NULL) {
            *out_format = 0u;
        }
        return 0;
    }

    const uint32_t width = (uint32_t)(descriptor & AGXW_STANDARD_DESC_DIM_MASK);
    const uint32_t height =
        (uint32_t)((descriptor >> 20) & AGXW_STANDARD_DESC_DIM_MASK);
    const uint32_t format =
        (uint32_t)((descriptor >> 40) & AGXW_STANDARD_DESC_FORMAT_MASK);

    if (tag != AGXW_STANDARD_DESC_TAG || width == 0 || height == 0) {
        return -1;
    }
    if (out_width != NULL) {
        *out_width = width;
    }
    if (out_height != NULL) {
        *out_height = height;
    }
    if (out_format != NULL) {
        *out_format = format;
    }
    return 0;
}

int agxw_handle_is_plausible(uint32_t handle)
{
    /* Deliberately only a null check. D3DKMT handle VALUES are large and
     * sparse (see the header): there is no legitimate range to test, and a
     * range test here would be exactly the mistake this function exists to
     * warn about. */
    return handle != 0 ? 1 : 0;
}

int agxw_va_protection_validate(uint64_t driver_protection, uint64_t base,
                                uint64_t size, int is_map)
{
    if ((driver_protection & ~(uint64_t)AGXW_VAPROT_ALL) != 0) {
        return -1;
    }
    if (!agxw_va_range_is_bindable(base, size)) {
        return -1;
    }
    /* Every one of these bits describes how a range is MAPPED. On an unmap
     * there is no mapping to describe, and Asahi's own unbind path requires
     * flags == 0 (file.rs:869-876). Accepting them here would let a caller
     * believe an unmap was selective when it is not. */
    if (!is_map && driver_protection != 0) {
        return -1;
    }
    /* SINGLE_PAGE repeats one physical page across the range, so pairing it
     * with a timestamp binding would alias every timestamp slot onto the same
     * page and silently produce garbage. */
    if ((driver_protection & AGXW_VAPROT_SINGLE_PAGE) != 0 &&
        (driver_protection & AGXW_VAPROT_TIMESTAMP) != 0) {
        return -1;
    }
    /* The firmware writes timestamps; a write-only-to-the-GPU mapping the CPU
     * can never read back is not a query pool. */
    if ((driver_protection & AGXW_VAPROT_TIMESTAMP) != 0 &&
        (driver_protection & AGXW_VAPROT_WRITE_ONLY) != 0) {
        return -1;
    }
    /* USC ranges hold shader code; timestamps are data. */
    if ((driver_protection & AGXW_VAPROT_TIMESTAMP) != 0 &&
        (driver_protection & AGXW_VAPROT_USC) != 0) {
        return -1;
    }
    return 0;
}

int agxw_shared_mapping_compatible(uint32_t alloc_flags,
                                   int mapping_cache_coherent)
{
    const int alloc_wants_cached = (alloc_flags & AGXW_ALLOC_WRITEBACK) != 0;

    if ((alloc_flags & ~(uint32_t)AGXW_ALLOC_FLAGS_ALL) != 0) {
        return -1;
    }
    /* Cacheability is fixed at allocation time and every mapping must derive
     * from it. Normalise both sides to 0/1 before comparing so a caller passing
     * a raw bitfield value cannot accidentally compare unequal. */
    if (alloc_wants_cached != (mapping_cache_coherent != 0)) {
        return -1;
    }
    return 0;
}

int agxw_resource_private_validate(const struct agxw_resource_private *res,
                                   uint32_t blob_size)
{
    /* No resource-level data at all is legal: Vulkan has no resource /
     * allocation split at this layer, so Honeykrisp passes size 0. */
    if (blob_size == 0) {
        return 0;
    }
    if (res == NULL) {
        return -1;
    }
    if (blob_size < sizeof(struct agxw_resource_private)) {
        return -1;
    }
    if (res->version != AGXW_RESOURCE_PRIVATE_VERSION) {
        return -1;
    }
    if (res->struct_size < sizeof(struct agxw_resource_private) ||
        res->struct_size > blob_size) {
        return -1;
    }
    /* Ordinary resources remain one-allocation-only in
     * agxw_create_allocation_plan().  The atomic direct-scanout envelope is
     * the sole two-allocation exception and validates the donor/adopter shape
     * before splitting it into two ordinary creates in the KMD.  Rejecting 2
     * here made that exception internally impossible: every otherwise-valid
     * atomic request failed before either allocation was attempted. */
    if (res->allocation_count == 0 ||
        res->allocation_count > AGXW_ATOMIC_SCANOUT_ALLOCATIONS) {
        return -1;
    }
    if (res->flags != 0) {
        return -1;
    }
    return 0;
}

int agxw_context_private_validate(const struct agxw_context_private *ctx,
                                  uint32_t blob_size, uint64_t usc_window_base,
                                  uint64_t usc_window_size)
{
    struct agxw_va_layout g14;

    agxw_va_layout_g14(&g14);
    return agxw_context_private_validate_layout(ctx, blob_size, usc_window_base,
                                                usc_window_size, &g14);
}

int agxw_context_private_validate_layout(
    const struct agxw_context_private *ctx, uint32_t blob_size,
    uint64_t usc_window_base, uint64_t usc_window_size,
    const struct agxw_va_layout *layout)
{
    if (ctx == NULL) {
        return -1;
    }
    if (blob_size < sizeof(struct agxw_context_private)) {
        return -1;
    }
    if (ctx->version != AGXW_CONTEXT_PRIVATE_VERSION) {
        return -1;
    }
    if (ctx->struct_size < sizeof(struct agxw_context_private) ||
        ctx->struct_size > blob_size) {
        return -1;
    }
    if (ctx->priority > (uint32_t)AGXW_PRIORITY_REALTIME) {
        return -1;
    }
    if ((ctx->flags & ~AGXW_CONTEXT_PRIVATE_FLAGS_KNOWN) != 0u) {
        return -1;
    }
    if ((ctx->usc_exec_base & AGXW_PAGE_MASK) != 0) {
        return -1;
    }
    /* usc_exec_base is the origin of a 32-bit USC offset window, so the whole
     * window has to be a legal user address. Check the base page here; the
     * window containment check is the caller's reservation, below. */
    if (!agxw_va_layout_range_is_user(layout, ctx->usc_exec_base,
                                      AGXW_PAGE_SIZE)) {
        return -1;
    }
    if (usc_window_size != 0) {
        if (!agxw_va_range_is_bindable(usc_window_base, usc_window_size)) {
            return -1;
        }
        if (ctx->usc_exec_base < usc_window_base ||
            ctx->usc_exec_base >= usc_window_base + usc_window_size) {
            return -1;
        }
    }
    return 0;
}

int agxw_submit_private_validate(const struct agxw_submit_private *submit,
                                 uint32_t blob_size)
{
    struct agxw_va_layout g14;

    agxw_va_layout_g14(&g14);
    return agxw_submit_private_validate_layout(submit, blob_size, &g14);
}

static int agxw_submit_primary_validate(
    const struct agxw_submit_private *submit, uint32_t blob_size,
    const struct agxw_va_layout *layout)
{
    const struct agxw_submit_private_v6 *v6 = (const void *)submit;
    const struct agxw_submit_read_range *ranges;
    uint32_t counts[2], offset = 0u;
    uint64_t size;
    if (blob_size < sizeof(*v6) || submit->struct_size != sizeof(*v6) ||
        submit->in_sync_count != 0u || submit->out_sync_count != 0u ||
        submit->result_allocation != 0u ||
        (submit->flags & ~(AGXW_SUBMIT_HOST_WRITES_RELEASED |
                           AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS)) !=
            (AGXW_SUBMIT_READ_SET_COMPLETE |
             AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE) ||
        v6->read_range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        v6->primary_write_range_count > AGXW_MAX_PRIMARY_WRITE_RANGES)
        return -1;
    counts[0] = v6->read_range_count;
    counts[1] = v6->primary_write_range_count;
    size = sizeof(*v6) + (uint64_t)(counts[0] + counts[1]) *
                            sizeof(struct agxw_submit_read_range);
    if (size != blob_size) return -1;
    ranges = (const void *)(v6 + 1);
    for (uint32_t vector = 0u; vector < 2u; vector++) {
        uint64_t previous_end = 0u, pages = 0u;
        for (uint32_t i = 0u; i < counts[vector]; i++) {
            const struct agxw_submit_read_range *r = &ranges[offset + i];
            uint64_t end;
            if (r->length == 0u || r->gpu_va > UINT64_MAX - r->length ||
                !agxw_va_layout_range_is_user(layout, r->gpu_va, r->length))
                return -1;
            end = r->gpu_va + r->length;
            if (i != 0u && r->gpu_va < previous_end) return -1;
            pages += ((end - 1u) >> 14) - (r->gpu_va >> 14) + 1u;
            if (pages > AGXW_MAX_PRIMARY_WRITE_PAGES) return -1;
            previous_end = end;
        }
        offset += counts[vector];
    }
    return 0;
}

int agxw_submit_private_validate_layout(
    const struct agxw_submit_private *submit, uint32_t blob_size,
    const struct agxw_va_layout *layout)
{
    uint64_t total_syncs;
    uint64_t read_range_bytes = 0;
    uint64_t clean_range_bytes = 0;
    uint64_t fence_dependency_bytes = 0;
    uint64_t sync_bytes;
    uint64_t needed;
    uint32_t read_range_count = 0;
    uint32_t clean_range_count = 0;
    uint32_t fence_dependency_count = 0;

    if (submit == NULL) {
        return -1;
    }
    if (blob_size < sizeof(struct agxw_submit_private)) {
        return -1;
    }
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V6)
        return agxw_submit_primary_validate(submit, blob_size, layout);
    if (submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V1 &&
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V2 &&
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5) {
        return -1;
    }
    if (submit->struct_size < sizeof(struct agxw_submit_private) ||
        submit->struct_size > blob_size) {
        return -1;
    }
    if ((submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V1 &&
         submit->flags != 0) ||
        (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V2 &&
         (submit->flags & ~AGXW_SUBMIT_WRITE_SET_COMPLETE) != 0) ||
        ((submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 ||
          submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V4) &&
         ((submit->flags & ~AGXW_SUBMIT_FLAGS_ALL) != 0 ||
          (submit->flags & AGXW_SUBMIT_READ_SET_COMPLETE) == 0 ||
          (submit->flags & AGXW_SUBMIT_CLEAN_SET_COMPLETE) != 0)) ||
        (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
         ((submit->flags & ~AGXW_SUBMIT_V5_FLAGS_ALL) != 0 ||
          (submit->flags & (AGXW_SUBMIT_READ_SET_COMPLETE |
                            AGXW_SUBMIT_CLEAN_SET_COMPLETE)) !=
              (AGXW_SUBMIT_READ_SET_COMPLETE |
               AGXW_SUBMIT_CLEAN_SET_COMPLETE)))) {
        return -1;
    }
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 ||
        submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V4 ||
        submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V5) {
        const struct agxw_submit_read_range *ranges;
        uint64_t previous_end = 0;
        uint32_t index;

        if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V3) {
            const struct agxw_submit_private_v3 *v3;

            if (submit->struct_size != sizeof(*v3))
                return -1;
            v3 = (const struct agxw_submit_private_v3 *)submit;
            if (v3->reserved != 0u)
                return -1;
            read_range_count = v3->read_range_count;
        } else if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V4) {
            const struct agxw_submit_private_v4 *v4;

            if (submit->struct_size != sizeof(*v4))
                return -1;
            v4 = (const struct agxw_submit_private_v4 *)submit;
            if (v4->reserved0 != 0u || v4->reserved1 != 0u)
                return -1;
            read_range_count = v4->read_range_count;
            fence_dependency_count = v4->fence_dependency_count;
        } else {
            const struct agxw_submit_private_v5 *v5;

            if (submit->struct_size != sizeof(*v5))
                return -1;
            v5 = (const struct agxw_submit_private_v5 *)submit;
            read_range_count = v5->read_range_count;
            clean_range_count = v5->clean_range_count;
        }
        if (read_range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
            clean_range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
            fence_dependency_count >
                AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT)
            return -1;
        read_range_bytes =
            (uint64_t)read_range_count * sizeof(struct agxw_submit_read_range);
        if ((uint64_t)submit->struct_size + read_range_bytes > blob_size)
            return -1;
        ranges = agxw_submit_private_read_ranges(submit);
        if (read_range_count != 0u && ranges == NULL)
            return -1;
        for (index = 0u; index < read_range_count; index++) {
            uint64_t end;

            if (ranges[index].length == 0u ||
                ranges[index].gpu_va > UINT64_MAX - ranges[index].length)
                return -1;
            end = ranges[index].gpu_va + ranges[index].length;
            if (!agxw_va_layout_range_is_user(layout,
                    ranges[index].gpu_va, ranges[index].length) ||
                (index != 0u && ranges[index].gpu_va < previous_end))
                return -1;
            previous_end = end;
        }
        if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V5) {
            const struct agxw_submit_read_range *clean_ranges =
                agxw_submit_private_clean_ranges(submit);
            uint32_t read_index = 0u;

            clean_range_bytes =
                (uint64_t)clean_range_count *
                sizeof(struct agxw_submit_read_range);
            if ((uint64_t)submit->struct_size + read_range_bytes +
                    clean_range_bytes > blob_size ||
                (clean_range_count != 0u && clean_ranges == NULL))
                return -1;
            previous_end = 0u;
            for (index = 0u; index < clean_range_count; index++) {
                uint64_t end;

                if (clean_ranges[index].length == 0u ||
                    clean_ranges[index].gpu_va >
                        UINT64_MAX - clean_ranges[index].length)
                    return -1;
                end = clean_ranges[index].gpu_va +
                      clean_ranges[index].length;
                if (!agxw_va_layout_range_is_user(layout,
                        clean_ranges[index].gpu_va,
                        clean_ranges[index].length) ||
                    (index != 0u &&
                     clean_ranges[index].gpu_va < previous_end))
                    return -1;
                while (read_index < read_range_count &&
                       ranges[read_index].gpu_va +
                               ranges[read_index].length <=
                           clean_ranges[index].gpu_va)
                    read_index++;
                /* A clean-only page has no submission lifetime owner.  Make
                 * the optimization prove that every synchronized byte is
                 * also in the complete retained read set. */
                if (read_index == read_range_count ||
                    clean_ranges[index].gpu_va <
                        ranges[read_index].gpu_va ||
                    end > ranges[read_index].gpu_va +
                              ranges[read_index].length)
                    return -1;
                previous_end = end;
            }
        }
        if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V4) {
            const struct agxw_submit_fence_dependency *dependencies;
            int saw_signal = 0;

            fence_dependency_bytes =
                (uint64_t)fence_dependency_count *
                sizeof(struct agxw_submit_fence_dependency);
            if ((uint64_t)submit->struct_size + read_range_bytes +
                    fence_dependency_bytes >
                blob_size)
                return -1;
            dependencies =
                agxw_submit_private_fence_dependencies(submit);
            if (fence_dependency_count != 0u && dependencies == NULL)
                return -1;
            for (index = 0u; index < fence_dependency_count; index++) {
                uint32_t operation = dependencies[index].flags &
                    (AGXW_SUBMIT_FENCE_WAIT | AGXW_SUBMIT_FENCE_SIGNAL);

                if (dependencies[index].reserved != 0u ||
                    (dependencies[index].flags &
                     ~AGXW_SUBMIT_FENCE_FLAGS_ALL) != 0u ||
                    (operation != AGXW_SUBMIT_FENCE_WAIT &&
                     operation != AGXW_SUBMIT_FENCE_SIGNAL) ||
                    dependencies[index].current_gpu_va == 0u ||
                    dependencies[index].monitored_gpu_va == 0u ||
                    !agxw_va_layout_u64_is_user(layout,
                        dependencies[index].current_gpu_va) ||
                    !agxw_va_layout_u64_is_user(layout,
                        dependencies[index].monitored_gpu_va))
                    return -1;
                if (operation == AGXW_SUBMIT_FENCE_SIGNAL) {
                    saw_signal = 1;
                } else if (saw_signal) {
                    /* The KMD can check the wait prefix without scanning or
                     * copying signal-only records. */
                    return -1;
                }
            }
        }
    }
    /* Contract version 1 inherits AppleAgxGpu's gap: input dependency barriers
     * are not wired (submit.c:629-630). Refuse rather than silently ignore --
     * silently ignoring an input dependency corrupts rendering. */
    if (submit->in_sync_count != 0) {
        return -1;
    }
    total_syncs = (uint64_t)submit->in_sync_count + (uint64_t)submit->out_sync_count;
    if (total_syncs > AGXW_MAX_SYNCS_PER_SUBMIT) {
        return -1;
    }
    sync_bytes = total_syncs * sizeof(struct agxw_sync);
    needed = (uint64_t)submit->struct_size + read_range_bytes +
             clean_range_bytes + fence_dependency_bytes + sync_bytes;
    if (needed > (uint64_t)blob_size) {
        return -1;
    }
    return 0;
}

enum agxw_submit_input_sync_mode
agxw_submit_private_derived_sync_mode(
    const struct agxw_submit_private *submit)
{
    const uint32_t complete = AGXW_SUBMIT_READ_SET_COMPLETE |
                              AGXW_SUBMIT_CLEAN_SET_COMPLETE;

    if (submit != NULL &&
        submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v5) &&
        (submit->flags & ~AGXW_SUBMIT_V5_FLAGS_ALL) == 0u &&
        (submit->flags & complete) == complete) {
        return AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY;
    }
    return AGXW_SUBMIT_INPUT_SYNC_PUBLISH;
}

int agxw_submit_private_host_writes_released(
    const struct agxw_submit_private *submit)
{
    const uint32_t required = AGXW_SUBMIT_READ_SET_COMPLETE |
                              AGXW_SUBMIT_CLEAN_SET_COMPLETE |
                              AGXW_SUBMIT_HOST_WRITES_RELEASED;
    const uint32_t required_v6 = AGXW_SUBMIT_READ_SET_COMPLETE |
                                 AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE |
                                 AGXW_SUBMIT_HOST_WRITES_RELEASED;

    if (submit == NULL)
        return 0;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v6) &&
        (submit->flags & ~AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS) == required_v6)
        return 1;
    return submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
           submit->struct_size == sizeof(struct agxw_submit_private_v5) &&
           (submit->flags & ~AGXW_SUBMIT_V5_FLAGS_ALL) == 0u &&
           (submit->flags & required) == required;
}

enum agxw_submit_input_page_action
agxw_submit_derived_page_action(
    enum agxw_submit_input_sync_mode sync_mode,
    enum agxw_submit_direct_probe_result direct_probe)
{
    if (sync_mode != AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY)
        return AGXW_SUBMIT_INPUT_PAGE_PUBLISH;
    if (direct_probe == AGXW_SUBMIT_DIRECT_PROBE_MATCH)
        return AGXW_SUBMIT_INPUT_PAGE_VALIDATED;
    if (direct_probe == AGXW_SUBMIT_DIRECT_PROBE_MISSING)
        return AGXW_SUBMIT_INPUT_PAGE_SHADOW_FALLBACK;
    return AGXW_SUBMIT_INPUT_PAGE_REJECT;
}

int agxw_submit_clean_set_proof_arm(
    struct agxw_submit_clean_set_proof *proof,
    const struct agxw_submit_private *submit,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id, int all_pages_mapped)
{
    uint32_t range_count;

    if (proof == NULL)
        return -1;
    memset(proof, 0, sizeof(*proof));
    if (!all_pages_mapped ||
        !agxw_submit_private_host_writes_released(submit) ||
        vm_identity == 0u || mapping_generation == 0u ||
        ttbat_physical == 0u || vm_id == 0u)
        return -1;
    range_count = agxw_submit_private_clean_range_count(submit);
    if (range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (range_count != 0u &&
         agxw_submit_private_clean_ranges(submit) == NULL))
        return -1;
    proof->submit = submit;
    proof->vm_identity = vm_identity;
    proof->mapping_generation = mapping_generation;
    proof->ttbat_physical = ttbat_physical;
    proof->vm_id = vm_id;
    proof->armed = 1u;
    return 0;
}

int agxw_submit_clean_set_proof_covers(
    const struct agxw_submit_clean_set_proof *proof,
    const struct agxw_submit_private *submit,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id,
    uint64_t gpu_va, uint64_t length)
{
    const struct agxw_submit_read_range *ranges;
    uint64_t covered_end;
    uint64_t end;
    uint32_t count;
    uint32_t low;
    uint32_t high;

    if (proof == NULL || proof->armed != 1u || proof->submit != submit ||
        proof->vm_identity != vm_identity ||
        proof->mapping_generation != mapping_generation ||
        proof->ttbat_physical != ttbat_physical || proof->vm_id != vm_id ||
        !agxw_submit_private_host_writes_released(submit) || length == 0u ||
        gpu_va > UINT64_MAX - length)
        return 0;
    end = gpu_va + length;
    /* Plan-derived descriptor and executable ranges need not be 16-KiB
     * aligned. Match the KMD page walk's window check without imposing bind
     * granularity on these byte ranges. */
    if (gpu_va < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (gpu_va < AGXW_VM_KERNEL_CARVEOUT_BASE +
                      AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return 0;
    count = agxw_submit_private_clean_range_count(submit);
    ranges = agxw_submit_private_clean_ranges(submit);
    if (count == 0u || count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        ranges == NULL)
        return 0;

    /* Validation made this vector sorted and non-overlapping. Find the final
     * range whose base does not exceed gpu_va. Contiguous ranges may jointly
     * cover one derived input, so extend the proof until the first gap. */
    low = 0u;
    high = count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2u;

        if (ranges[middle].gpu_va <= gpu_va)
            low = middle + 1u;
        else
            high = middle;
    }
    if (low == 0u)
        return 0;
    low--;
    if (ranges[low].length == 0u ||
        ranges[low].gpu_va > UINT64_MAX - ranges[low].length)
        return 0;
    covered_end = ranges[low].gpu_va + ranges[low].length;
    if (gpu_va < ranges[low].gpu_va || gpu_va >= covered_end)
        return 0;
    while (covered_end < end && ++low < count) {
        uint64_t next_end;

        if (ranges[low].gpu_va != covered_end || ranges[low].length == 0u ||
            ranges[low].gpu_va > UINT64_MAX - ranges[low].length)
            return 0;
        next_end = ranges[low].gpu_va + ranges[low].length;
        covered_end = next_end;
    }
    return end <= covered_end;
}

enum agxw_submit_exec_failure_boundary
agxw_submit_exec_failure_classify(
    const struct agxw_submit_exec_failure_evidence *evidence)
{
    if (evidence == NULL)
        return AGXW_SUBMIT_EXEC_BOUNDARY_UNATTRIBUTED;
    if (evidence->mapping_live == 0u)
        return AGXW_SUBMIT_EXEC_BOUNDARY_MAPPING_OR_LIFETIME;
    if (evidence->owner_valid == 0u)
        return AGXW_SUBMIT_EXEC_BOUNDARY_OWNER_PROVENANCE;
    if (evidence->republish_succeeded == 0u)
        return AGXW_SUBMIT_EXEC_BOUNDARY_REPUBLICATION_REJECTED;

    if (evidence->shadow_owner != 0u) {
        if (evidence->source_nonzero != 0u &&
            evidence->shadow_nonzero == 0u &&
            evidence->post_nonzero != 0u) {
            return AGXW_SUBMIT_EXEC_BOUNDARY_SHADOW_PUBLICATION;
        }
        if (evidence->shadow_nonzero != 0u ||
            (evidence->source_nonzero != 0u &&
             evidence->post_nonzero == 0u)) {
            return AGXW_SUBMIT_EXEC_BOUNDARY_PHYSICAL_READBACK;
        }
    } else if (evidence->post_nonzero != 0u) {
        if (evidence->validate_only == 0u)
            return AGXW_SUBMIT_EXEC_BOUNDARY_DIRECT_PUBLICATION;
        return evidence->clean_code_covered != 0u
                   ? AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_PUBLICATION
                   : AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_SET_OMISSION;
    }

    return AGXW_SUBMIT_EXEC_BOUNDARY_PRODUCER_OR_PLAN_ZERO;
}

uint32_t
agxw_submit_compute_exec_failure_range(
    enum agxw_submit_compute_exec_failure_boundary boundary)
{
    switch (boundary) {
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_TRUNCATED:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_READ:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_BLOCK_TYPE:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_TRUNCATED:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_READ:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_ZERO:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_OVERFLOW:
        return AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM;
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_SYNC:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_READ:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_ZERO:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_OVERFLOW:
        return AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE;
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_SYNC:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_READ:
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_ALL_ZERO:
        return AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE;
    case AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_UNATTRIBUTED:
    default:
        return AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT;
    }
}

int
agxw_submit_compute_exec_failure_republishes(
    enum agxw_submit_compute_exec_failure_boundary boundary)
{
    return boundary ==
           AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_ALL_ZERO;
}

int agxw_escape_validate(const struct agxw_escape_header *escape,
                         uint32_t blob_size, uint32_t *out_required_payload)
{
    uint32_t required;

    if (escape == NULL || out_required_payload == NULL) {
        return -1;
    }
    if (blob_size < sizeof(struct agxw_escape_header)) {
        return -1;
    }
    if (escape->magic != AGXW_ESCAPE_MAGIC) {
        return -1;
    }
    if (escape->version != AGXW_ESCAPE_VERSION) {
        return -1;
    }
    if (escape->reserved != 0) {
        return -1;
    }

    switch (escape->op) {
    case AGXW_ESC_GET_PARAMS:
        /* Either published layout; the KMD then requires the one its adapter
         * identity announced (params_blob_size). */
        if (escape->payload_size != AGXW_PARAMS_GLOBAL_SIZE &&
            escape->payload_size != AGXW_PARAMS_GLOBAL_G17_SIZE) {
            return -1;
        }
        required = escape->payload_size;
        break;
    case AGXW_ESC_GET_TIME:
        required = AGXW_GET_TIME_SIZE;
        break;
    case AGXW_ESC_GET_POOL:
        required = (uint32_t)sizeof(struct agxw_escape_pool);
        break;
    case AGXW_ESC_QUERY_ALLOCATION:
        required = (uint32_t)sizeof(struct agxw_allocation_info);
        break;
    case AGXW_ESC_G13_PRESENT_FB:
        required = (uint32_t)sizeof(struct agxw_g13_present_fb);
        break;
    case AGXW_ESC_G13_PERF:
        required = (uint32_t)sizeof(struct agxw_g13_perf_info);
        break;
    case AGXW_ESC_VIDEO_COMPLETE:
        required = (uint32_t)sizeof(struct agxw_video_complete);
        break;
    default:
        return -1;
    }

    if (escape->payload_size != required) {
        return -1;
    }
    if ((uint64_t)sizeof(struct agxw_escape_header) + (uint64_t)required >
        (uint64_t)blob_size) {
        return -1;
    }

    *out_required_payload = required;
    return 0;
}

int agxw_video_complete_validate(const struct agxw_video_complete *req)
{
    if (req == NULL) {
        return -1;
    }
    if (req->node_ordinal < 1u || req->node_ordinal >= AGXW_NODE_COUNT ||
        req->flags != 0u || req->tag == 0u) {
        return -1;
    }
    return 0;
}

int agxw_wddm_pages_to_uat_pages(uint64_t offset_in_wddm_pages,
                                 uint64_t size_in_wddm_pages,
                                 uint64_t *out_uat_page_index,
                                 uint64_t *out_uat_page_count)
{
    if (out_uat_page_index == NULL || out_uat_page_count == NULL) {
        return -1;
    }
    if (size_in_wddm_pages == 0) {
        return -1;
    }
    /* Rule G1 restated in page units: both ends land on a UAT page boundary. */
    if ((offset_in_wddm_pages % AGXW_PAGES_PER_UAT_PAGE) != 0 ||
        (size_in_wddm_pages % AGXW_PAGES_PER_UAT_PAGE) != 0) {
        return -1;
    }
    if (offset_in_wddm_pages > UINT64_MAX - size_in_wddm_pages) {
        return -1;
    }
    /* The byte extent must stay inside the 39-bit input address space. */
    if (offset_in_wddm_pages + size_in_wddm_pages >
        (UINT64_C(1) << AGXW_VA_BITS) / AGXW_WDDM_PAGE_SIZE) {
        return -1;
    }

    *out_uat_page_index = offset_in_wddm_pages / AGXW_PAGES_PER_UAT_PAGE;
    *out_uat_page_count = size_in_wddm_pages / AGXW_PAGES_PER_UAT_PAGE;
    return 0;
}
