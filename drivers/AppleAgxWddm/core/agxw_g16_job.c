/* SPDX-License-Identifier: MIT */
/*
 * J715 (T8132, G16G, 25G83) job backend: the agx3 job contract over the agx16
 * core's asynchronous job calls. See agxw_g16_job.h.
 */
#include "agxw_g16_job.h"
#include "agxw_g16_boot.h"
#include "agxw_kernel_uat.h"
#include "agx16_session.h"
#include "agx16_render.h"

#include <string.h>

#define G16_PAGE UINT64_C(0x4000)
#define G16_RECORD_PAGES 256u /* a census record: at most 4 MiB (the KMD's object limit) */
#define G16_MAX_OBJECTS 96u
#define G16_DRIVER_LO UINT64_C(0x7000000000) /* agx16's client aperture = J715 driver range 2 */
#define G16_DRIVER_HI UINT64_C(0x7100000000)
#define G16_DRIVER1_LO UINT64_C(0x1002000000) /* J715 driver range 1 (unused by agx16) */
#define G16_DRIVER1_HI UINT64_C(0x1080000000)
#define G16_VM_START UINT64_C(0x4000)
#define G16_VM_END ((UINT64_C(1) << 42) - UINT64_C(0x8000))
#define G16_USC_BASE UINT64_C(0x10000000000) /* the USC window: bit 40 (Mesa's G16G shader base) */

/* Must match AgxwG17rObjectProt in km/AppleAgxWddmUnifiedRender.c and agx16's client leaf
 * 0x00c0000000000c8b: OS, AP 2, UXN, AttrIndex 2 (non-snooping), nG. */
static const struct ntasi_agx_uat_prot g16_user_prot = {1u, 2u, 1u, 0u, 2u, 0u, 1u};

struct agxw_g16_job_state
{
    struct agxw_g17_job_memory self_mem;
    struct agx16_session *s;
    uint32_t object_count;
    struct agxw_g17_job_object objects[G16_MAX_OBJECTS];
    uint32_t compute_ordinal; /* computes published, the last one's generation */
    /* the job in flight (agx16 runs one at a time) */
    uint32_t inflight_kind; /* AGX16_JOB_COMPUTE, or 0 */
    uint32_t inflight_generation;
    uint64_t inflight_tag;
    uint64_t inflight_start_ns;
    /* the last retired compute's span in boot counter ticks (CNTVCT on J715: the KMD sums
     * them as timestamp ticks), measured by the CPU at the post and at the retirement */
    uint32_t last_generation;
    uint64_t last_start_ns, last_end_ns;
    struct agxw_g17_compute_command last_compute;
    /* renders: the last command (the KMD replays the open's command with NULL), its span */
    uint32_t render_ordinal;
    uint32_t have_render;
    struct agx16_cmd_render last_render;
    uint32_t last_render_generation;
    uint64_t last_render_start_ns, last_render_end_ns;
    /* the next submit's attachment lists (agxw_g16_job_set_attachments), used once */
    struct agx16_attachment att[3][16]; /* vertex, fragment, compute */
    uint32_t att_count[3];
};

static struct agxw_g16_job_state *g16_state(const struct agxw_g17_job *j)
{
    return j != NULL ? (struct agxw_g16_job_state *)j->g16 : NULL;
}

static struct agx16_session *g16_session(const struct agxw_g17_boot *b)
{
    if (b == NULL || b->config.g16 == NULL || b->config.g16->session == NULL)
        return NULL;
    return b->config.g16->session((struct agxw_g17_boot *)b);
}

static uint64_t g16_counter(const struct agxw_g17_boot *b)
{
    return (b != NULL && b->ops.counter != NULL) ? b->ops.counter(b->ops.context) : 0u;
}

static void g16_barrier(struct agxw_g17_boot *b)
{
    if (b != NULL && b->ops.barrier != NULL)
        b->ops.barrier(b->ops.context);
}

static int g16_live(const struct agxw_g17_job *j)
{
    const struct agxw_g16_job_state *gs = g16_state(j);
    return j != NULL && gs != NULL && gs->s != NULL && j->published && !j->faulted &&
           j->boot != NULL && j->boot->running && !j->boot->faulted;
}

/* A loss (FAILURE-MODES-g16g-25g83.md R1-R3, R5): agx16 found the firmware's state unknown (a
 * halt, a timeout, a crash, or a queue that disagrees with what retired). The job and its boot
 * fault: agxw_g16_boot_fault publishes S1 and stops the ASC, keeping every allocation. Never for a
 * refusal (F1): see refuse(). */
static void job_fault(struct agxw_g17_job *j, enum agxw_g17_job_stage stage, int status,
                      uint64_t detail)
{
    j->trace.stage = (uint32_t)stage;
    if (j->trace.status == 0)
    {
        j->trace.failed_stage = (uint32_t)stage;
        j->trace.status = status;
        j->trace.detail = detail;
    }
    if (j->published)
    {
        j->faulted = 1u;
        j->trace.faulted = 1u;
        j->trace.retained = 1u;
        if (j->boot != NULL)
            agxw_g17_boot_fault(j->boot, AGXW_G17_BOOT_ERR_REPORT, detail);
    }
}

/* A refusal (F1, F2): nothing of the command reached the firmware, the job and the boot stay
 * unfaulted, and nothing stays armed, so the next command, maybe another VM's, never runs with a
 * refused command's attachment lists. The KMD contains it to the device. */
static int refuse(struct agxw_g16_job_state *gs, int status)
{
    if (gs != NULL && status != 0)
        memset(gs->att_count, 0, sizeof(gs->att_count));
    return status;
}

/* ---- VM coverage ------------------------------------------------------------------------ */

static int overlaps(uint64_t va, uint64_t size, uint64_t lo, uint64_t hi)
{
    return va < hi && va + size > lo;
}

/* Every 16 KiB page of [va, va+size) translates in `mapper` with the user class (AP 2, OS,
 * nG; a write needs UXN or PXN), inside the user VM and outside both J715 driver ranges. */
static int mapper_covers(struct agxw_kernel_uat_mapper *mapper, uint64_t va, uint64_t size,
                         int write)
{
    if (mapper == NULL || size == 0u || va < G16_VM_START || va >= G16_VM_END ||
        size > G16_VM_END - va || overlaps(va, size, G16_DRIVER_LO, G16_DRIVER_HI) ||
        overlaps(va, size, G16_DRIVER1_LO, G16_DRIVER1_HI))
        return 0;
    uint64_t cur = va & ~(G16_PAGE - 1u);
    const uint64_t end = (va + size + G16_PAGE - 1u) & ~(G16_PAGE - 1u);
    while (cur < end)
    {
        uint64_t pa = 0u, pte = 0u;
        if (agxw_kernel_uat_translate(mapper, cur, &pa, &pte) != AGXW_KERNEL_UAT_OK ||
            ((pte >> 6) & 3u) != 2u || ((pte >> 55) & 1u) == 0u || ((pte >> 11) & 1u) == 0u)
            return 0;
        if (write && ((pte >> 54) & 1u) == 0u && ((pte >> 53) & 1u) == 0u)
            return 0;
        cur += G16_PAGE;
    }
    return 1;
}

/* One drm_asahi_cmd_compute: parsed, no prior-command dependencies, a 4-byte aligned control
 * stream of 4 bytes .. 2 GiB that the VM maps (agx16 reads the stream itself; samplers, helper
 * programs and timestamps are ignored, as agx16's UAPI server and G15C do). */
static int validate_compute(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                            const void *payload, size_t bytes,
                            struct agxw_g17_compute_command *out,
                            struct agxw_g17_job_refusal *refusal)
{
    struct agxw_g17_compute_command cmd;
    int st;

    if (refusal != NULL)
        memset(refusal, 0, sizeof(*refusal));
    if (payload == NULL && bytes != 0u)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    st = agxw_g17_parse_compute_command((const uint8_t *)payload, bytes, &cmd);
    if (st != 0)
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PARSE,
                                          AGXW_G17_JOB_ERR_TRANSLATE, st, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.prior_vdm != 0u || cmd.prior_cdm != 0u)
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PRIOR,
                                          AGXW_G17_JOB_ERR_UNSUPPORTED,
                                          AGXW_G17_TRANSLATE_PRIOR_REFUSED, refusal);
        return AGXW_G17_JOB_ERR_UNSUPPORTED;
    }
    const uint64_t base = cmd.control_stream_base, end = cmd.control_stream_end;
    if ((base & 3u) != 0u || (end & 3u) != 0u || end <= base || end - base < 4u ||
        end - base > (UINT64_C(1) << 31) || !mapper_covers(mapper, base, end - base, 0))
    {
        if (refusal != NULL)
        {
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_ADDRESS_RANGE, refusal);
            refusal->detail.range_refused = 1u;
            refusal->detail.range_address = base;
            refusal->detail.range_size = end > base ? end - base : 0u;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (out != NULL)
        *out = cmd;
    return 0;
}

/* ---- Refusal evidence (FAILURE-MODES-g16g-25g83.md F3) --------------------------------- */

/* A render command check refused: the record the KMD journals and persists (REFUSAL,
 * AgxwG17RefusalRecord), in the render translator's terms so agxw_agx3_refusal.c can name the
 * payload field. `status` is the translator status of what refused when the backend's own check
 * did, or agx16's negative code when agx16's post refused (-82 geometry, -83 TPC or tilemap beyond
 * pass slot 0). job_check 0 (a command check); command[] = width, height, layers, utile width |
 * height << 8, samples | sample size << 8, once the 320-byte prefix was read; retained[] = the last
 * retired render and compute generations, the renders and computes posted, the binding generation;
 * compared 0. */
static int render_refused(const struct agxw_g17_job *j, struct agxw_g17_job_refusal *r, int result,
                          uint32_t step, int32_t status, const struct agx16_cmd_render *cmd)
{
    const struct agxw_g16_job_state *gs = g16_state(j);

    if (r == NULL)
        return result;
    r->status = result;
    r->translate_status = status;
    r->job_check = 0u;
    r->detail.step = step;
    if (cmd != NULL)
    {
        r->command[0] = cmd->width_px;
        r->command[1] = cmd->height_px;
        r->command[2] = cmd->layers;
        r->command[3] = (uint64_t)cmd->utile_width_px | ((uint64_t)cmd->utile_height_px << 8);
        r->command[4] = (uint64_t)cmd->samples | ((uint64_t)cmd->sample_size_B << 8);
    }
    if (j != NULL)
    {
        r->retained[0] = j->generation;
        r->retained[1] = j->compute_generation;
    }
    if (gs != NULL && gs->s != NULL)
    {
        r->retained[2] = gs->render_ordinal;
        r->retained[3] = gs->compute_ordinal;
        r->retained[4] = gs->s->binding_generation ? gs->s->binding_generation : 1u;
    }
    return result;
}

/* The field agx16_render_check refused, in its order (the decision stays agx16's). */
static int32_t render_geometry_status(const struct agx16_cmd_render *c, uint32_t n_vertex,
                                      uint32_t n_fragment)
{
    if (c->width_px == 0u || c->height_px == 0u)
        return AGXW_G17_TRANSLATE_DIMENSIONS;
    if (c->layers != 1u)
        return AGXW_G17_TRANSLATE_LAYERS;
    if (c->samples != 1u && c->samples != 2u && c->samples != 4u)
        return AGXW_G17_TRANSLATE_SAMPLES;
    if ((c->utile_width_px != 16u && c->utile_width_px != 32u) ||
        (c->utile_height_px != 16u && c->utile_height_px != 32u))
        return AGXW_G17_TRANSLATE_UTILE_DIMENSIONS;
    if (n_vertex > 16u || n_fragment > 16u)
        return AGXW_G17_TRANSLATE_ATTACHMENT_COUNT;
    return -82; /* agx16's code: a rule this list does not name */
}

/* validate_render's VM checks: every call counted, the refused range kept in the evidence. */
struct render_space
{
    struct agxw_kernel_uat_mapper *mapper;
    struct agxw_g17_job_refusal *refusal;
    uint32_t calls;
};

static int render_covers(struct render_space *sp, uint64_t va, uint64_t size, int write)
{
    sp->calls++;
    if (mapper_covers(sp->mapper, va, size, write))
        return 1;
    if (sp->refusal != NULL)
    {
        sp->refusal->detail.covers_calls = sp->calls;
        sp->refusal->detail.range_refused = 1u;
        sp->refusal->detail.range_access =
            write ? (uint32_t)AGXW_G17_GPU_WRITE : (uint32_t)AGXW_G17_GPU_READ;
        sp->refusal->detail.range_address = va;
        sp->refusal->detail.range_size = size;
    }
    return 0;
}

/* One drm_asahi_cmd_render: Mesa's 320-byte prefix (agx16_cmd_render), and nothing set after it
 * (prior_vdm/prior_cdm, ray query, the G18 suffix: agx16 runs none of them, up to 528 bytes);
 * geometry agx16 handles (one layer, 1/2/4 samples, 16/32 utiles); the VDM stream, the
 * background/end-of-tile programs and the ISP arrays mapped. A refusal clears and fills
 * `refusal` (NULL: none kept). */
static int validate_render(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                           const void *payload, size_t bytes, uint32_t n_vertex,
                           uint32_t n_fragment, struct agx16_cmd_render *out,
                           struct agxw_g17_job_refusal *refusal)
{
    struct agx16_cmd_render cmd;
    struct render_space sp = {mapper, refusal, 0u};
    const uint8_t *p = (const uint8_t *)payload;

    if (refusal != NULL)
        memset(refusal, 0, sizeof(*refusal));
    if (p == NULL || bytes < sizeof(cmd) || bytes > 528u)
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_TRANSLATE,
                              AGXW_G17_TRANSLATE_STEP_PARSE, AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED,
                              NULL);
    memcpy(&cmd, p, sizeof(cmd));
    /* prior_vdm/prior_cdm first, as the render translator orders it, then the rest of the tail */
    for (size_t i = sizeof(cmd); i < bytes; i++)
        if (p[i] != 0u)
            return i < AGXW_G17_UAPI_RENDER_RAY_QUERY
                       ? render_refused(j, refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                                        AGXW_G17_TRANSLATE_STEP_PRIOR,
                                        AGXW_G17_TRANSLATE_PRIOR_REFUSED, &cmd)
                       : render_refused(j, refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                                        AGXW_G17_TRANSLATE_STEP_PARSE,
                                        AGXW_G17_TRANSLATE_PAYLOAD_TAIL, &cmd);
    for (int i = 0; i < 8; i++)
        if (cmd.ts_frag_end_copies[i].handle != 0u)
            return render_refused(j, refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                                  AGXW_G17_TRANSLATE_STEP_PARSE, AGXW_G17_TRANSLATE_PAYLOAD_TAIL,
                                  &cmd);
    if (agx16_render_check(&cmd, n_vertex, n_fragment) != 0)
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                              AGXW_G17_TRANSLATE_STEP_COMMAND,
                              render_geometry_status(&cmd, n_vertex, n_fragment), &cmd);
    if ((cmd.vdm_ctrl_stream_base & 3u) != 0u)
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_TRANSLATE,
                              AGXW_G17_TRANSLATE_STEP_COMMAND,
                              AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT, &cmd);
    if (!render_covers(&sp, cmd.vdm_ctrl_stream_base, 4u, 0))
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_TRANSLATE,
                              AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_RANGE,
                              &cmd);
    const struct agx16_bg_eot *prog[4] = {&cmd.bg, &cmd.eot, &cmd.partial_bg, &cmd.partial_eot};
    for (int i = 0; i < 4; i++)
        if (prog[i]->usc != 0u &&
            !render_covers(&sp, G16_USC_BASE + (prog[i]->usc & ~UINT32_C(63)), 4u, 0))
            return render_refused(j, refusal, AGXW_G17_JOB_ERR_TRANSLATE,
                                  AGXW_G17_TRANSLATE_STEP_COMMAND,
                                  AGXW_G17_TRANSLATE_ADDRESS_RANGE, &cmd);
    if ((cmd.isp_scissor_base != 0u && !render_covers(&sp, cmd.isp_scissor_base, 4u, 0)) ||
        (cmd.isp_dbias_base != 0u && !render_covers(&sp, cmd.isp_dbias_base, 4u, 0)) ||
        (cmd.isp_oclqry_base != 0u && !render_covers(&sp, cmd.isp_oclqry_base, 16u, 1)) ||
        (cmd.depth.base != 0u && !render_covers(&sp, cmd.depth.base, 4u, 1)) ||
        (cmd.stencil.base != 0u && !render_covers(&sp, cmd.stencil.base, 4u, 1)))
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_TRANSLATE,
                              AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_RANGE,
                              &cmd);
    if (out != NULL)
        *out = cmd;
    return 0;
}

/* ---- The census: agx16's client-aperture objects ------------------------------------------ */

/* Every session object with a client GVA in agx16's client aperture, cut into records of at
 * most 4 MiB at the same VA, physical address and CPU view. The work images, queues, rings,
 * stamps and notifiers have no client GVA: the firmware reaches them through context 0. */
static int build_census(struct agxw_g16_job_state *gs)
{
    const struct agx16_session *s = gs->s;
    gs->object_count = 0u;
    for (int i = 0; i < G_COUNT; i++)
    {
        const struct agx16_obj *o = &s->g[i];
        if (o->bytes == 0u || o->client < G16_DRIVER_LO || o->client >= G16_DRIVER_HI)
            continue;
        if ((o->client & (G16_PAGE - 1u)) != 0u || (o->pa & (G16_PAGE - 1u)) != 0u ||
            o->cpu == NULL || o->client + o->bytes > G16_DRIVER_HI)
            return AGXW_G17_JOB_ERR_MAPPING;
        const uint64_t total = (o->bytes + G16_PAGE - 1u) & ~(G16_PAGE - 1u);
        for (uint64_t off = 0u; off < total; off += (uint64_t)G16_RECORD_PAGES * G16_PAGE)
        {
            uint64_t chunk = total - off;
            if (chunk > (uint64_t)G16_RECORD_PAGES * G16_PAGE)
                chunk = (uint64_t)G16_RECORD_PAGES * G16_PAGE;
            if (gs->object_count >= G16_MAX_OBJECTS)
                return AGXW_G17_JOB_ERR_MAPPING;
            struct agxw_g17_job_object *r = &gs->objects[gs->object_count++];
            memset(r, 0, sizeof(*r));
            r->va = o->client + off;
            r->bytes = chunk;
            r->flags = AGXW_G17_BUNDLE_RW;
            r->memory.cpu = o->cpu + off;
            r->memory.physical = o->pa + off;
            r->memory.bytes = chunk;
        }
    }
    return gs->object_count != 0u ? 0 : AGXW_G17_JOB_ERR_MAPPING;
}

/* One census record into `mapper` (G15C map_user_obj_into): identical leaves already there are
 * adopted when allow_aliased, anything else conflicting refuses. */
static int map_record(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                      const struct agxw_g17_job_object *o, int allow_aliased)
{
    static const struct ntasi_agx_uat_params geometry = {42u, 42u};
    const uint32_t pages = (uint32_t)(o->bytes / G16_PAGE);
    if (pages == 0u || pages > AGXW_G17_JOB_JOURNAL || pages > G16_RECORD_PAGES)
        return AGXW_G17_JOB_ERR_MAPPING;
    for (uint32_t p = 0; p < pages; p++)
        j->pages[p] = o->memory.physical + (uint64_t)p * G16_PAGE;
    if (allow_aliased)
    {
        int all_match = 1;
        for (uint32_t p = 0; p < pages && all_match; p++)
        {
            uint64_t pa = 0u, pte = 0u, expected = 0u;
            if (ntasi_agx_uat_pte_encode(&geometry, j->pages[p], &g16_user_prot, &expected) != 0)
                return AGXW_G17_JOB_ERR_MAPPING;
            if (agxw_kernel_uat_translate(mapper, o->va + (uint64_t)p * G16_PAGE, &pa, &pte) !=
                    AGXW_KERNEL_UAT_OK ||
                pa != j->pages[p] || pte != expected)
                all_match = 0;
        }
        if (all_match)
            return agxw_kernel_uat_adopt_mapping(mapper, o->va, pages) == 0
                       ? 0
                       : AGXW_G17_JOB_ERR_MAPPING;
    }
    int st = agxw_kernel_uat_map_pages(mapper, o->va, j->pages, pages, &g16_user_prot, j->journal,
                                       pages);
    if (st == AGXW_KERNEL_UAT_ERR_CONFLICT && allow_aliased)
    {
        st = agxw_kernel_uat_adopt_mapping(mapper, o->va, pages);
        if (st == 0)
            st = agxw_kernel_uat_reconcile_pages(mapper, o->va, j->pages, pages, &g16_user_prot,
                                                 j->journal, pages);
    }
    return st == 0 ? 0 : AGXW_G17_JOB_ERR_MAPPING;
}

static int map_census(struct agxw_g17_job *j, struct agxw_g16_job_state *gs,
                      struct agxw_kernel_uat_mapper *mapper, int allow_aliased)
{
    for (uint32_t i = 0; i < gs->object_count; i++)
    {
        const int st = map_record(j, mapper, &gs->objects[i], allow_aliased);
        if (st != 0)
        {
            j->handoff_detail = gs->objects[i].va;
            return st;
        }
        gs->objects[i].mapped = 1u;
        j->trace.user_mappings++;
    }
    return 0;
}

/* ---- Open ------------------------------------------------------------------------------- */

static int open_common(struct agxw_g17_job *j, struct agxw_g17_boot *boot,
                       const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                       const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes,
                       int is_compute);

/* The first command is a render: it is checked and kept, and the KMD replays it (submit with
 * no command) after prepare_graphics. agx16 must have its render objects. */
int agxw_g16_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes)
{
    return open_common(job, boot, ops, gfx_data_view, vm, first, first_bytes, 0);
}

int agxw_g16_job_open_compute(struct agxw_g17_job *j, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_vm *vm, const void *first,
                              size_t first_bytes)
{
    return open_common(j, boot, ops, gfx_data_view, vm, first, first_bytes, 1);
}

static int open_common(struct agxw_g17_job *j, struct agxw_g17_boot *boot,
                       const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                       const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes,
                       int is_compute)
{
    struct agxw_g17_compute_command first_cmd;
    struct agx16_cmd_render first_render;
    struct agxw_g17_job_memory state_mem;
    struct agxw_g16_job_state *gs;
    uint64_t ttbat_cur[2] = {0, 0};
    int st;

    if (j == NULL || boot == NULL || ops == NULL || vm == NULL || vm->mapper == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (j->attempted)
        return AGXW_G17_JOB_ERR_STATE;
    struct agx16_session *s = g16_session(boot);
    if (!boot->running || boot->faulted || s == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    if (vm->context < 5u || vm->context > 62u)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (boot->job_contexts != 0u)
    {
        j->trace.failed_stage = (uint32_t)AGXW_G17_JOB_STAGE_JOB_GRAPH;
        j->trace.status = AGXW_G17_JOB_ERR_BUSY;
        j->trace.detail = AGXW_G17_JOB_GRAPH_OWNED | (boot->job_contexts >> 5);
        return AGXW_G17_JOB_ERR_BUSY;
    }

    memset(j, 0, sizeof(*j));
    j->attempted = 1u;
    j->boot = boot;
    j->ops = *ops;
    j->gfx_data = gfx_data_view;
    j->vm = vm->mapper;
    j->external_vm = 1u;
    j->context = vm->context;
    j->vm_ttb[0] = vm->ttb0;
    j->vm_ttb[1] = vm->ttb1;
    j->trace.magic = AGXW_G17_JOB_TRACE_MAGIC;
    j->trace.version = AGXW_G17_JOB_TRACE_VERSION;
    j->trace.size = (uint32_t)sizeof(j->trace);
    j->trace.context_id = vm->context;
    j->trace.ttbat[0] = vm->ttb0;
    j->trace.ttbat[1] = vm->ttb1;
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_ADMIT;

    /* the first command before anything is allocated: a refusal leaves no trace */
    memset(&first_cmd, 0, sizeof(first_cmd));
    memset(&first_render, 0, sizeof(first_render));
    if (is_compute)
        st = validate_compute(j, j->vm, first, first_bytes, &first_cmd, &j->refusal);
    else if (!s->render)
        st = AGXW_G17_JOB_ERR_UNSUPPORTED; /* agx16 started without render objects */
    else
        st = validate_render(j, j->vm, first, first_bytes, 0u, 0u, &first_render, &j->refusal);
    if (st != 0)
        return st;
    /* the KMD published the VM before the open */
    if (agxw_g17_boot_read_context(boot, vm->context, ttbat_cur) != 0 ||
        ttbat_cur[0] != vm->ttb0 || ttbat_cur[1] != vm->ttb1)
        return AGXW_G17_JOB_ERR_STATE;
    if (agx16_session_busy(s))
        return AGXW_G17_JOB_ERR_BUSY;

    const uint64_t state_bytes = (sizeof(*gs) + G16_PAGE - 1u) & ~(G16_PAGE - 1u);
    memset(&state_mem, 0, sizeof(state_mem));
    if (j->ops.allocate == NULL ||
        j->ops.allocate(j->ops.context, AGXW_G17_JOB_MEM_HOST, state_bytes, &state_mem) != 0 ||
        state_mem.cpu == NULL || state_mem.bytes != state_bytes)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    j->trace.allocations++;
    j->trace.allocated_bytes += state_bytes;
    gs = (struct agxw_g16_job_state *)(void *)state_mem.cpu;
    memset(gs, 0, sizeof(*gs));
    gs->self_mem = state_mem;
    gs->s = s;
    gs->last_compute = first_cmd;
    if (!is_compute)
    {
        gs->last_render = first_render;
        gs->have_render = 1u;
    }
    j->g16 = gs;

    /* agx16's client-aperture objects into the job's VM, then that ASID's TLB */
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_JOB_GRAPH;
    st = build_census(gs);
    if (st == 0)
        st = map_census(j, gs, j->vm, 1);
    if (st != 0)
    {
        j->trace.failed_stage = (uint32_t)AGXW_G17_JOB_STAGE_JOB_GRAPH;
        j->trace.status = st;
        j->trace.detail = j->handoff_detail;
        return st;
    }
    g16_barrier(boot);
    agxw_g17_boot_invalidate_asid(boot, vm->context);

    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_INSTALL;
    j->published = 1u;
    j->trace.published = 1u;
    boot->job_contexts |= (UINT64_C(1) << vm->context);
    /* agx16 registered the scheduling context and installed its queues at boot */
    j->common_ready = 1u;
    j->queues_installed = 1u;
    j->compute_owner = 1u;
    j->compute_installed = 1u;
    j->graphics_prepared = s->render ? 1u : 0u;
    j->graphics_ready = s->render ? 1u : 0u;
    j->succeeded = 1u;
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DONE;
    return 0;
}

/* ---- Render (phase C) ------------------------------------------------------------------- */

int agxw_g16_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    if (job != NULL)
        memset(&job->refusal, 0, sizeof(job->refusal));
    if (!g16_live(job) || !gs->s->render)
        return refuse(gs, AGXW_G17_JOB_ERR_STATE);
    if (gs->inflight_kind != 0u || job->inflight_generation != 0u)
        return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
    if (command == NULL)
        return gs->have_render && !job->needs_command ? 0 : refuse(gs, AGXW_G17_JOB_ERR_STATE);
    return refuse(gs, validate_render(job, job->vm, command, bytes, gs->att_count[0],
                                      gs->att_count[1], NULL, &job->refusal));
}

int agxw_g16_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal)
{
    (void)job, (void)command, (void)command_bytes, (void)compare, (void)vm_covers,
        (void)vm_context;
    if (refusal != NULL)
        memset(refusal, 0, sizeof(*refusal));
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_check_render_vm(struct agxw_g17_job *job,
                                 struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                 size_t bytes)
{
    if (job != NULL)
        memset(&job->refusal, 0, sizeof(job->refusal));
    if (!g16_live(job) || mapper == NULL || !g16_state(job)->s->render)
        return AGXW_G17_JOB_ERR_STATE;
    return validate_render(job, mapper, payload, bytes, 0u, 0u, NULL, &job->refusal);
}

int agxw_g16_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    struct agx16_cmd_render cmd;
    uint64_t ttbat_cur[2] = {0, 0};
    int st;
    (void)expect;

    if (job != NULL)
        memset(&job->refusal, 0, sizeof(job->refusal));
    if (!g16_live(job) || !gs->s->render)
        return refuse(gs, AGXW_G17_JOB_ERR_STATE);
    if (gs->inflight_kind != 0u || job->inflight_generation != 0u || agx16_session_busy(gs->s))
        return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
    if (gs->render_ordinal >= UINT32_C(0x00ffff00))
        return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
    if (agxw_g17_boot_read_context(job->boot, job->context, ttbat_cur) != 0 ||
        ttbat_cur[0] != job->vm_ttb[0] || ttbat_cur[1] != job->vm_ttb[1])
        return refuse(gs, AGXW_G17_JOB_ERR_STATE);
    const uint32_t nv = gs->att_count[0], nf = gs->att_count[1];
    if (command == NULL)
    {
        if (!gs->have_render || job->needs_command)
            return refuse(gs, AGXW_G17_JOB_ERR_STATE);
        cmd = gs->last_render;
        if (agx16_render_check(&cmd, nv, nf) != 0)
            return refuse(gs, render_refused(job, &job->refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                                             AGXW_G17_TRANSLATE_STEP_COMMAND,
                                             render_geometry_status(&cmd, nv, nf), &cmd));
    }
    else
    {
        st = validate_render(job, job->vm, command, command_bytes, nv, nf, &cmd, &job->refusal);
        if (st != 0)
            return refuse(gs, st);
    }
    memset(gs->att_count, 0, sizeof(gs->att_count));

    const uint64_t start_ns = g16_counter(job->boot);
    st = agx16_session_render_post(gs->s, &cmd, nv != 0u ? gs->att[0] : NULL, nv,
                                   nf != 0u ? gs->att[1] : NULL, nf, G16_USC_BASE, job->context);
    if (st != 0)
    {
        /* -84: the pipe agx16 believed idle is not, after agx16 rewrote the pass slot's work:
         * the firmware's state is unknown, a loss (R5). Every other code: nothing was published,
         * a refusal. */
        if (st == -84)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_DRAW_POLL, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return refuse(gs, AGXW_G17_JOB_ERR_FIRMWARE);
        }
        if (st == -88)
            return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
        if (st == -82 || st == -83)
            return refuse(gs, render_refused(job, &job->refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                                             AGXW_G17_TRANSLATE_STEP_COMMAND, st, &cmd));
        return refuse(gs, AGXW_G17_JOB_ERR_ENCODE); /* -80, -87: not the command's */
    }
    job->trace.doorbells++;
    gs->last_render = cmd;
    gs->have_render = 1u;
    job->needs_command = 0u;

    const uint32_t generation = ++gs->render_ordinal;
    gs->inflight_kind = AGX16_JOB_RENDER;
    gs->inflight_generation = generation;
    gs->inflight_tag = tag;
    gs->inflight_start_ns = start_ns;
    job->submitted_generation = generation;
    job->inflight_count = 1u;
    job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_DRAW;
    job->inflight_generation = generation;
    job->inflight_polls = 0u;
    job->inflight_tag = tag;
    job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL;
    return 0;
}

int agxw_g16_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes)
{
    (void)job, (void)command, (void)bytes;
    return 0;
}

int agxw_g16_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    const struct agxw_g16_job_state *gs = g16_state(job);
    if (gs == NULL || generation == 0u || generation > gs->render_ordinal)
        return 0;
    if (gs->inflight_kind == AGX16_JOB_RENDER && generation == gs->inflight_generation)
        return 0;
    return generation <= job->generation ? 1 : 0;
}

int agxw_g16_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end)
{
    /* counter ticks measured by the CPU: one span covers both stages (agx16 publishes TA
     * and FS together) */
    const struct agxw_g16_job_state *gs = g16_state(job);
    if (gs == NULL || generation == 0u || generation != gs->last_render_generation ||
        gs->last_render_start_ns == 0u || gs->last_render_end_ns <= gs->last_render_start_ns)
        return 0;
    if (ta_start != NULL)
        *ta_start = gs->last_render_start_ns;
    if (ta_end != NULL)
        *ta_end = gs->last_render_end_ns;
    if (frag_start != NULL)
        *frag_start = gs->last_render_start_ns;
    if (frag_end != NULL)
        *frag_end = gs->last_render_end_ns;
    return 1;
}

int agxw_g16_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head)
{
    (void)job, (void)expected_outer_head;
    return 0; /* TA and FS are always published together */
}

/* ---- Compute ---------------------------------------------------------------------------- */

int agxw_g16_job_check_compute_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes)
{
    if (job != NULL)
        memset(&job->refusal, 0, sizeof(job->refusal));
    if (!g16_live(job) || mapper == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return validate_compute(job, mapper, payload, bytes, NULL, &job->refusal);
}

int agxw_g16_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    struct agxw_g17_compute_command cmd;
    uint64_t ttbat_cur[2] = {0, 0};
    int st;

    if (job != NULL)
        memset(&job->refusal, 0, sizeof(job->refusal));
    if (!g16_live(job))
        return refuse(gs, AGXW_G17_JOB_ERR_STATE);
    if (gs->inflight_kind != 0u || job->inflight_generation != 0u || agx16_session_busy(gs->s))
        return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
    if (gs->compute_ordinal >= UINT32_C(0x00ffff00))
        return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
    if (agxw_g17_boot_read_context(job->boot, job->context, ttbat_cur) != 0 ||
        ttbat_cur[0] != job->vm_ttb[0] || ttbat_cur[1] != job->vm_ttb[1])
        return refuse(gs, AGXW_G17_JOB_ERR_STATE);
    st = validate_compute(job, job->vm, payload, bytes, &cmd, &job->refusal);
    if (st != 0)
        return refuse(gs, st);

    uint64_t att[16][2];
    const uint32_t natt = gs->att_count[2];
    for (uint32_t i = 0; i < natt; i++)
    {
        att[i][0] = gs->att[2][i].pointer;
        att[i][1] = gs->att[2][i].size;
    }
    memset(gs->att_count, 0, sizeof(gs->att_count));
    const uint64_t start_ns = g16_counter(job->boot);
    st = agx16_session_compute_post(gs->s, cmd.control_stream_base, cmd.control_stream_end,
                                    natt != 0u ? (const uint64_t(*)[2])att : NULL, natt,
                                    G16_USC_BASE, job->context);
    if (st != 0)
    {
        /* Nothing was published. -62: a pipe agx16 does not find idle, after it rewrote the
         * unit's work: the firmware's queue disagrees with what retired, a loss (R5). Every
         * other code is a refusal; -61 (agx16's encoder refused the stream or the attachments)
         * is the command's, with agx16's code as the translator status. */
        if (st == -62)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_COMPUTE_POLL, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return refuse(gs, AGXW_G17_JOB_ERR_FIRMWARE);
        }
        if (st == -88)
            return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
        if (st == -61)
            agxw_g17_job_compute_evidence(job, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_ENCODE, st, &job->refusal);
        return refuse(gs, AGXW_G17_JOB_ERR_ENCODE);
    }
    job->trace.doorbells++;

    const uint32_t generation = ++gs->compute_ordinal;
    gs->inflight_kind = AGX16_JOB_COMPUTE;
    gs->inflight_generation = generation;
    gs->inflight_tag = tag;
    gs->inflight_start_ns = start_ns;
    gs->last_compute = cmd;
    job->compute_submitted_generation = generation;
    job->inflight_count = 1u;
    job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_COMPUTE;
    job->inflight_generation = generation;
    job->inflight_polls = 0u;
    job->inflight_tag = tag;
    job->compute_polls = 0u;
    job->compute_since = g16_counter(job->boot);
    job->compute_submits++;
    job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL;
    return 0;
}

int agxw_g16_job_can_pipeline_compute(const struct agxw_g17_job *job)
{
    (void)job;
    return 0; /* one compute unit: the KMD queues behind the job in flight */
}

/* G15C's rule (agxw_g15_job_needs_settle): the job in flight's last stage reports its completion
 * stamp, firmware or service, at the target, so the KMD's short spin of service calls can see agx16
 * retire it (P4). agx16 still decides, with every sign holding for its settle; this only says a
 * spin is worth it. Not for a pipe's first job: no spin covers its 50 ms settle (P6). */
int agxw_g16_job_needs_settle(const struct agxw_g17_job *job)
{
    const struct agxw_g16_job_state *gs = g16_state(job);
    const struct agx16_obj *fw, *user;

    if (!g16_live(job) || gs->inflight_kind == 0u || job->inflight_generation == 0u)
        return 0;
    const struct agx16_session *s = gs->s;
    if (s->job.kind != gs->inflight_kind || s->job.first)
        return 0;
    if (gs->inflight_kind == AGX16_JOB_COMPUTE)
    {
        fw = &s->g[G_C_FW_STAMP];
        user = &s->g[G_C_USER_STAMP];
    }
    else
    {
        fw = &s->g[G_FS_FW_STAMP];
        user = &s->g[G_FS_USER_STAMP];
    }
    return (fw->cpu != NULL && agx16_get32(fw->cpu, 0u) == s->job.target) ||
                   (user->cpu != NULL && agx16_get32(user->cpu, 0u) == s->job.target)
               ? 1
               : 0;
}

int agxw_g16_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out)
{
    const struct agxw_g16_job_state *gs = g16_state(job);
    if (gs == NULL || generation == 0u || generation != gs->last_generation ||
        gs->last_start_ns == 0u || gs->last_end_ns <= gs->last_start_ns)
        return 0;
    if (start_out != NULL)
        *start_out = gs->last_start_ns;
    if (end_out != NULL)
        *end_out = gs->last_end_ns;
    return 1;
}

int agxw_g16_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    const struct agxw_g16_job_state *gs = g16_state(job);
    if (gs == NULL || generation == 0u || generation > gs->compute_ordinal)
        return 0;
    if (gs->inflight_kind != 0u && generation == gs->inflight_generation)
        return 0;
    return generation <= job->compute_generation ? 1 : 0;
}

/* An attachment is client memory the command writes: inside the user VM, outside both
 * driver ranges (agx16 hands it to the firmware as is). */
static int attachment_ok(const struct agx16_attachment *a)
{
    return a->size != 0u && a->size <= (UINT64_C(1) << 32) && a->pointer >= G16_VM_START &&
           a->pointer < G16_VM_END && a->size <= G16_VM_END - a->pointer &&
           !overlaps(a->pointer, a->size, G16_DRIVER_LO, G16_DRIVER_HI) &&
           !overlaps(a->pointer, a->size, G16_DRIVER1_LO, G16_DRIVER1_HI);
}

/* An attachment list refused (G9): the refusal record in the render translator's terms (job_check
 * 0, step COMMAND) for every list; command[0] = the list (0 vertex, 1 fragment, 2 compute),
 * command[1] = the entry (or the count when there are too many), command[2] = its flags; a range
 * refusal keeps the attachment's range, access WRITE (the command writes it). */
static int attachments_refused(struct agxw_g17_job *j, int result, int32_t status, uint32_t list,
                               uint32_t index, const struct agx16_attachment *a)
{
    struct agxw_g17_job_refusal *r = &j->refusal;
    r->status = result;
    r->translate_status = status;
    r->job_check = 0u;
    r->detail.step = AGXW_G17_TRANSLATE_STEP_COMMAND;
    r->command[0] = list;
    r->command[1] = index;
    if (a != NULL)
    {
        r->command[2] = a->flags;
        r->detail.range_refused = 1u;
        r->detail.range_access = (uint32_t)AGXW_G17_GPU_WRITE;
        r->detail.range_address = a->pointer;
        r->detail.range_size = a->size;
    }
    return result;
}

/* The next submit's lists, all or nothing: every entry of all three is checked before any list is
 * armed, and a refusal leaves none armed (F2). */
int agxw_g16_job_set_attachments(struct agxw_g17_job *job, const void *vertex, uint32_t vertex_count,
                                 const void *fragment, uint32_t fragment_count,
                                 const void *compute, uint32_t compute_count)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    const void *src[3] = {vertex, fragment, compute};
    const uint32_t n[3] = {vertex_count, fragment_count, compute_count};
    struct agx16_attachment a;
    _Static_assert(sizeof(struct agx16_attachment) == 24u, "drm_asahi_attachment");
    if (gs == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    memset(&job->refusal, 0, sizeof(job->refusal));
    for (uint32_t k = 0; k < 3u; k++)
    {
        if (n[k] > 16u || (n[k] != 0u && src[k] == NULL))
            return refuse(gs, attachments_refused(job, AGXW_G17_JOB_ERR_ARGUMENT,
                                                  AGXW_G17_TRANSLATE_ATTACHMENT_COUNT, k, n[k],
                                                  NULL));
        for (uint32_t i = 0; i < n[k]; i++)
        {
            memcpy(&a, (const uint8_t *)src[k] + (size_t)i * sizeof(a), sizeof(a));
            if (!attachment_ok(&a))
                return refuse(gs, attachments_refused(job, AGXW_G17_JOB_ERR_TRANSLATE,
                                                      AGXW_G17_TRANSLATE_ADDRESS_RANGE, k, i, &a));
        }
    }
    for (uint32_t k = 0; k < 3u; k++)
    {
        if (n[k] != 0u)
            memcpy(gs->att[k], src[k], (size_t)n[k] * sizeof(gs->att[k][0]));
        gs->att_count[k] = n[k];
    }
    return 0;
}

/* ---- Service and proofs ----------------------------------------------------------------- */

int agxw_g16_job_service(struct agxw_g17_job *job, uint64_t *tag)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    struct agx16_job_result res;

    if (job == NULL || gs == NULL || !job->published)
        return AGXW_G17_JOB_SERVICE_IDLE;
    if (job->faulted || job->boot == NULL || job->boot->faulted || !job->boot->running)
        return AGXW_G17_JOB_ERR_FIRMWARE;
    if (gs->inflight_kind == 0u)
        return AGXW_G17_JOB_SERVICE_IDLE; /* the KMD's idle path services the firmware */

    const uint32_t kind = gs->inflight_kind;
    job->inflight_polls++;
    if (kind == AGX16_JOB_COMPUTE)
        job->compute_polls++;
    memset(&res, 0, sizeof(res));
    const int rc = agx16_session_poll(gs->s, &res);
    if (rc == 0)
        return AGXW_G17_JOB_SERVICE_PENDING;
    if (rc < 0)
    {
        const int status = (rc == -64 || rc == -86) ? AGXW_G17_JOB_ERR_TIMEOUT
                                                    : AGXW_G17_JOB_ERR_FIRMWARE;
        gs->inflight_kind = 0u;
        job_fault(job, kind == AGX16_JOB_COMPUTE ? AGXW_G17_JOB_STAGE_COMPUTE_POLL
                                                 : AGXW_G17_JOB_STAGE_DRAW_POLL,
                  status, ((uint64_t)gs->inflight_generation << 32) | (uint32_t)rc);
        return status;
    }

    if (kind == AGX16_JOB_COMPUTE)
    {
        gs->last_generation = gs->inflight_generation;
        gs->last_start_ns = gs->inflight_start_ns;
        gs->last_end_ns = g16_counter(job->boot);
        job->compute_generation = gs->inflight_generation;
        job->compute_retired++;
    }
    else
    {
        gs->last_render_generation = gs->inflight_generation;
        gs->last_render_start_ns = gs->inflight_start_ns;
        gs->last_render_end_ns = g16_counter(job->boot);
        job->generation = gs->inflight_generation;
    }
    gs->inflight_kind = 0u;
    gs->inflight_generation = 0u;
    job->inflight_generation = 0u;
    job->inflight_count = 0u;
    job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_NONE;
    job->trace.stage = (uint32_t)(kind == AGX16_JOB_COMPUTE ? AGXW_G17_JOB_STAGE_COMPUTE_DONE
                                                            : AGXW_G17_JOB_STAGE_DONE);
    if (tag != NULL)
        *tag = gs->inflight_tag;
    return AGXW_G17_JOB_SERVICE_RETIRED;
}

int agxw_g16_job_retirement_proven(struct agxw_g17_job *job)
{
    const struct agxw_g16_job_state *gs = g16_state(job);
    if (!g16_live(job))
        return 0;
    /* agx16 retires a job only once every completion sign held through its settle */
    return gs->inflight_kind == 0u && job->inflight_generation == 0u && !agx16_session_busy(gs->s);
}

int agxw_g16_job_handoff_ready(struct agxw_g17_job *job)
{
    return agxw_g16_job_retirement_proven(job);
}

/* ---- VM hand-off ------------------------------------------------------------------------ */

uint32_t agxw_g16_job_collect_objects(struct agxw_g17_job *job,
                                      const struct agxw_g17_job_object **out, uint32_t capacity)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    if (gs == NULL || out == NULL || capacity < gs->object_count)
        return 0u;
    for (uint32_t i = 0; i < gs->object_count; i++)
        out[i] = &gs->objects[i];
    return gs->object_count;
}

int agxw_g16_job_scrub(struct agxw_g17_job *job)
{
    /* agx16 rewrites what a job reads before each job; nothing is left to clear */
    return agxw_g16_job_handoff_ready(job) ? 0 : AGXW_G17_JOB_ERR_STATE;
}

static void adopt_vm(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    /* New roots in the shared context: a new binding epoch for the next work (G15C does this
     * per VM switch; agx16's first VM keeps 1, the hardware-proven value). */
    if (gs != NULL && gs->s != NULL && (job->vm_ttb[0] != vm->ttb0 || job->vm_ttb[1] != vm->ttb1))
    {
        uint8_t next = (uint8_t)((gs->s->binding_generation ? gs->s->binding_generation : 1u) + 1u);
        gs->s->binding_generation = next != 0u ? next : 1u;
    }
    job->vm = vm->mapper;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.ttbat[0] = vm->ttb0;
    job->trace.ttbat[1] = vm->ttb1;
    job->handoffs++;
    job->needs_command = 1u;
    job->scrubbed = 0u;
}

int agxw_g16_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    if (job == NULL || gs == NULL || vm == NULL || vm->mapper == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (vm->context != job->context)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (!agxw_g16_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;
    job->handoff_detail = 0u;
    const int st = map_census(job, gs, vm->mapper, (flags & AGXW_G17_JOB_REBIND_ALLOW_ALIASED) != 0u);
    if (st != 0)
        return st;
    adopt_vm(job, vm);
    g16_barrier(job->boot);
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

int agxw_g16_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    if (job == NULL || gs == NULL || vm == NULL || vm->mapper == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (vm->context != job->context)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (!agxw_g16_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;
    adopt_vm(job, vm);
    return 0;
}

void agxw_g16_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out)
{
    const struct agxw_g16_job_state *gs = g16_state(job);
    (void)snapshot_trace;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (job == NULL || gs == NULL || !job->published)
        return;
    const struct agx16_session *s = gs->s;
    out->stage = job->trace.stage;
    out->phase = job->inflight_phase;
    out->generation = job->inflight_generation != 0u ? job->inflight_generation
                                                     : job->compute_generation;
    out->faulted = (job->faulted || (job->boot != NULL && job->boot->faulted)) ? 1u : 0u;
    out->polls = job->inflight_polls;
    if (s != NULL && s->g[G_C_QSTATE].cpu != NULL && s->g[G_C_FW_STAMP].cpu != NULL)
    {
        out->inner[0] = agx16_get32(s->g[G_C_QSTATE].cpu, AGX16_QSTATE_READ);
        out->inner[1] = agx16_get32(s->g[G_C_QSTATE].cpu, AGX16_QSTATE_WRITE);
        out->inner[2] = s->job.head;
        out->inner_head = s->job.head;
        out->ta_stamp = agx16_get32(s->g[G_C_FW_STAMP].cpu, 0u);
    }
    if (s != NULL)
        out->expected_stamp = s->job.target;
    out->signalled = job->boot != NULL ? job->boot->signalled[0] : 0u;
}
