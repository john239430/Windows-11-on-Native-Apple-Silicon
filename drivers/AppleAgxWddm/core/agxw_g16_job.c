/* SPDX-License-Identifier: MIT */
/*
 * J715 (T8132, G16G, 25G83) job backend: the agx3 job contract over the agx16
 * core's asynchronous job calls. See agxw_g16_job.h.
 */
#include "agxw_g16_job.h"
#include "agxw_agx3_params.h"
#include "agxw_g15_boot.h"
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
    uint32_t census_chunks; /* G6: agx16's render chunks in the census (it appends them in agx16's order) */
    /* G6 part 3 (session 191's evidence, agxw_g16_job_room_record): the room preparations that succeeded since
     * the open, the layered ones, the most layers and the largest size among them, those left short of PB */
    uint32_t room_renders, room_layered, room_max_layers, room_max_width, room_max_height, room_pb_short;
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
    /* same-boot recovery (G4): the job in flight halted for recovery (agx16 said AGX16_HALTED) and
     * waits for agxw_g16_job_recover or agxw_g16_job_fail_stop; phase-1 answers this job saw */
    uint32_t halted;
    uint32_t phase1_answers;
    uint32_t recoveries;
    /* G6 part 2, firmware timestamps (agx16's its_per_job): the ITS of the last 64 retired renders and
     * computes by generation (G15C's r_ts_cache and cp_ts_cache), and the measurement against the boot
     * counter. Untouched with the mode off. */
    struct { uint32_t gen, pad; uint64_t ts[4]; } r_its[64];
    struct { uint32_t gen, pad; uint64_t ts[2]; } c_its[64];
    struct agxw_g16_ts_calib cal;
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

/* The layers a render may have on this session (G6: agx16's room.max_layers, which the J715 start
 * sets; 1 without it). */
static uint32_t g16_max_layers(const struct agxw_g17_job *j)
{
    const struct agx16_session *s = g16_session(j != NULL ? j->boot : NULL);
    if (s == NULL || s->room.max_layers <= 1u)
        return 1u;
    return s->room.max_layers < AGX16_MAX_LAYERS ? s->room.max_layers : AGX16_MAX_LAYERS;
}

/* The field agx16_render_check_layers refused, in its order (the decision stays agx16's). */
static int32_t render_geometry_status(const struct agx16_cmd_render *c, uint32_t n_vertex,
                                      uint32_t n_fragment, uint32_t max_layers)
{
    if (c->width_px == 0u || c->height_px == 0u)
        return AGXW_G17_TRANSLATE_DIMENSIONS;
    if (c->layers == 0u || c->layers > max_layers)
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

/* G6: a layered depth or stencil buffer's last layer starts (layers - 1) layer strides after its base. The
 * stride in Mesa's page form, ((pages - 1) << 14) | 1 (hk_cmd_draw.c), names 16 KiB pages; another form
 * (0: one layer) has no second layer to check. */
static uint64_t last_layer(uint64_t base, uint32_t stride, uint16_t layers)
{
    if (base == 0u || layers <= 1u || (stride & 0x3fffu) != 1u)
        return 0u;
    return base + (uint64_t)(layers - 1u) * ((uint64_t)(stride >> 14) + 1u) * G16_PAGE;
}

/* G6: J715's own bounds (FAILURE-MODES-g16g-25g83.md G5, G13): 16384 pixels a side, as G15C's
 * translator and Mesa; a tile buffer of at most 32 KiB per utile (sample size x utile area x samples),
 * what J715 advertises (no TILE_BUFFER_48K, so Mesa's MAX_BYTES_PER_TILE). */
#define G16_MAX_SIDE 16384u
#define G16_MAX_TILE_BUFFER 32768u

/* One drm_asahi_cmd_render: Mesa's 320-byte prefix (agx16_cmd_render), and nothing set after it
 * (prior_vdm/prior_cdm, ray query, the G18 suffix: agx16 runs none of them, up to 528 bytes);
 * geometry agx16 handles (up to the session's layers (G6), 1/2/4 samples, 16/32 utiles) within
 * J715's bounds; the VDM stream, the background/end-of-tile programs and the ISP arrays mapped, a
 * layered depth or stencil buffer at its last layer too. A refusal clears and fills `refusal`
 * (NULL: none kept). */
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
    const uint32_t max_layers = g16_max_layers(j);
    if (agx16_render_check_layers(&cmd, n_vertex, n_fragment, max_layers) != 0)
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                              AGXW_G17_TRANSLATE_STEP_COMMAND,
                              render_geometry_status(&cmd, n_vertex, n_fragment, max_layers), &cmd);
    if (cmd.width_px > G16_MAX_SIDE || cmd.height_px > G16_MAX_SIDE)
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                              AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_DIMENSIONS, &cmd);
    if ((uint64_t)cmd.sample_size_B * cmd.utile_width_px * cmd.utile_height_px * cmd.samples >
        G16_MAX_TILE_BUFFER)
        return render_refused(j, refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                              AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_TILEBUFFER_SIZE,
                              &cmd);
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
    {
        const uint64_t zl = last_layer(cmd.depth.base, cmd.depth.stride, cmd.layers);
        const uint64_t sl = last_layer(cmd.stencil.base, cmd.stencil.stride, cmd.layers);
        if ((zl != 0u && !render_covers(&sp, zl, 4u, 1)) || (sl != 0u && !render_covers(&sp, sl, 4u, 1)))
            return render_refused(j, refusal, AGXW_G17_JOB_ERR_TRANSLATE,
                                  AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_RANGE,
                                  &cmd);
    }
    if (out != NULL)
        *out = cmd;
    return 0;
}

/* ---- The census: agx16's client-aperture objects ------------------------------------------ */

/* One session object with a client GVA in agx16's client aperture, cut into records of at most
 * 4 MiB at the same VA, physical address and CPU view, at the census's end. */
static int census_add(struct agxw_g16_job_state *gs, const struct agx16_obj *o)
{
    if (o->bytes == 0u || o->client < G16_DRIVER_LO || o->client >= G16_DRIVER_HI)
        return 0;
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
    return 0;
}

/* G6: the render chunks agx16 added since the census last looked (agx16_session_render_room), at its
 * end in agx16's order, so every record before them keeps its place (the KMD's prefix check). The
 * records they get stay unmapped (mapped 0) until map_census_new maps them. */
static int census_grow(struct agxw_g16_job_state *gs)
{
    const struct agx16_session *s = gs->s;
    while (gs->census_chunks < s->room.chunks)
    {
        const int st = census_add(gs, &s->room.chunk[gs->census_chunks]);
        if (st != 0)
            return st;
        gs->census_chunks++;
    }
    return 0;
}

/* Every session object with a client GVA in agx16's client aperture, then agx16's render chunks
 * (G6). The work images, queues, rings, stamps and notifiers have no client GVA: the firmware
 * reaches them through context 0. */
static int build_census(struct agxw_g16_job_state *gs)
{
    const struct agx16_session *s = gs->s;
    gs->object_count = 0u;
    gs->census_chunks = 0u;
    for (int i = 0; i < G_COUNT; i++)
    {
        const int st = census_add(gs, &s->g[i]);
        if (st != 0)
            return st;
    }
    const int st = census_grow(gs);
    if (st != 0)
        return st;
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

/* G6: the records census_grow added (mapped 0) into the job's VM, then that ASID's TLB, as the open
 * does for the whole census (identical leaves already there are adopted). Returns the number mapped, or
 * a MAPPING code with the record's VA in handoff_detail (the records after it stay unmapped, for the
 * next call). */
static int map_census_new(struct agxw_g17_job *j, struct agxw_g16_job_state *gs)
{
    int n = 0;
    for (uint32_t i = 0; i < gs->object_count; i++)
    {
        if (gs->objects[i].mapped)
            continue;
        const int st = map_record(j, j->vm, &gs->objects[i], 1);
        if (st != 0)
        {
            j->handoff_detail = gs->objects[i].va;
            return st;
        }
        gs->objects[i].mapped = 1u;
        j->trace.user_mappings++;
        n++;
    }
    if (n != 0)
    {
        g16_barrier(j->boot);
        agxw_g17_boot_invalidate_asid(j->boot, j->context);
    }
    return n;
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
    j->retired_target_count = gs->census_chunks; /* G6: the render chunks an earlier job grew */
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

/* ---- Firmware timestamps (G6, part 2; FAILURE-MODES-g16g-25g83.md T1-T8) -------------------------
 *
 * With agx16's its_per_job (agxw_g16_job_enable_firmware_timestamps, behind the J715 start's gate) the
 * retirement keeps the firmware's ITS of each job by generation, as G15C's g15_retire_ready_engines keeps its
 * units' ITS (r_ts_cache, cp_ts_cache), and measures it against the boot counter. Without it nothing here runs. */

/* the record's layout, which targets/j715/tools/decode-j715-tscalib.py reads */
_Static_assert(sizeof(struct agxw_g16_ts_calib) == 160u && offsetof(struct agxw_g16_ts_calib, first) == 48u &&
                   offsetof(struct agxw_g16_ts_calib, last) == 88u &&
                   offsetof(struct agxw_g16_ts_calib, hz_low) == 144u,
               "agxw_g16_ts_calib is 160 bytes as AgxwJ715TsCalib's decoder reads it");

static int g16_its_mode(const struct agxw_g16_job_state *gs)
{
    return gs != NULL && gs->s != NULL && gs->s->its_per_job ? 1 : 0;
}

/* a * b as 128 bits (hi, lo), exactly: 32-bit limbs, no compiler helper (the kernel links none) */
static void mul128(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
    const uint64_t al = a & 0xffffffffu, ah = a >> 32, bl = b & 0xffffffffu, bh = b >> 32;
    const uint64_t ll = al * bl, lh = al * bh, hl = ah * bl;
    const uint64_t mid = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);
    *lo = (ll & 0xffffffffu) | (mid << 32);
    *hi = ah * bh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}

/* a * b > c * d, exactly */
static int mul_gt(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    uint64_t h1, l1, h2, l2;
    mul128(a, b, &h1, &l1);
    mul128(c, d, &h2, &l2);
    return h1 > h2 || (h1 == h2 && l1 > l2);
}

/* floor(a * b / d), exactly (restoring division of the 128-bit product); UINT64_MAX when d is 0 or 2^63 or more
 * (no counter window is) or the quotient needs more than 64 bits */
static uint64_t mul_div(uint64_t a, uint64_t b, uint64_t d)
{
    uint64_t hi, lo, q = 0u, r;
    mul128(a, b, &hi, &lo);
    if (d == 0u || (d >> 63) != 0u || hi >= d)
        return UINT64_MAX;
    r = hi; /* below d, so below 2^63: r << 1 never loses a bit */
    for (int i = 63; i >= 0; i--)
    {
        r = (r << 1) | ((lo >> i) & 1u);
        q <<= 1;
        if (r >= d)
        {
            r -= d;
            q |= 1u;
        }
    }
    return q;
}

/* One retirement's sample (T2, T4, T5): seqlock-style, so a reader that copies the record without the
 * KMD's DeviceLock (the journal flush) can tell a torn copy. */
static void its_sample(struct agxw_g17_job *job, struct agxw_g16_job_state *gs, uint32_t kind,
                       uint32_t generation, uint64_t start, uint64_t end, uint64_t post, uint64_t retire)
{
    struct agxw_g16_ts_calib *c = &gs->cal;
    volatile uint32_t *updates = &c->updates;
    *updates = *updates + 1u;
    g16_barrier(job->boot);
    if (start == 0u || end < start || retire < post)
    {
        c->missing++; /* no ITS, or the counter read backwards between CPUs (I3) */
    }
    else
    {
        const struct agxw_g16_ts_sample smp = {start, end, post, retire, kind, generation};
        if (c->samples == 0u)
            c->first = smp;
        else if (start < c->last.its_end)
            c->backwards++;
        /* the job, at the rate the KMD converts at, longer than the counter saw it in flight */
        const uint64_t counter_hz = job->boot->config.counter_hz;
        if (counter_hz != 0u && mul_gt(end - start, counter_hz, retire - post, AGXW_G16_JOB_ITS_HZ))
            c->outside++;
        if (end - start > c->max_its_span)
        {
            c->max_its_span = end - start;
            c->max_cpu_span = retire - post;
        }
        c->last = smp;
        c->samples++;
    }
    g16_barrier(job->boot);
    *updates = *updates + 1u;
}

/* The retired job's ITS (agx16's result), kept by generation; a pair the firmware did not write, or whose end is
 * before its start, is 0 (T4). The sample spans the job: compute start to end, render TA start to FS end. */
static void its_retired(struct agxw_g17_job *job, struct agxw_g16_job_state *gs, uint32_t kind,
                        uint32_t generation, const struct agx16_job_result *res, uint64_t post,
                        uint64_t retire)
{
    uint64_t ts[4] = {res->its[0], res->its[1], res->its[2], res->its[3]};
    for (uint32_t p = 0; p < 2u; p++)
        if (ts[2u * p] == 0u || ts[2u * p + 1u] < ts[2u * p])
            ts[2u * p] = ts[2u * p + 1u] = 0u;
    if (kind == AGX16_JOB_COMPUTE)
    {
        gs->c_its[generation & 63u].gen = generation;
        gs->c_its[generation & 63u].ts[0] = ts[0];
        gs->c_its[generation & 63u].ts[1] = ts[1];
        its_sample(job, gs, kind, generation, ts[0], ts[1], post, retire);
    }
    else
    {
        gs->r_its[generation & 63u].gen = generation;
        memcpy(gs->r_its[generation & 63u].ts, ts, sizeof(ts));
        its_sample(job, gs, kind, generation, ts[0], ts[3], post, retire);
    }
}

static int its_read_render(const struct agxw_g16_job_state *gs, uint32_t generation, uint64_t *ta_start,
                           uint64_t *ta_end, uint64_t *frag_start, uint64_t *frag_end)
{
    if (generation == 0u || gs->r_its[generation & 63u].gen != generation)
        return 0;
    const uint64_t *ts = gs->r_its[generation & 63u].ts;
    if (ta_start != NULL)
        *ta_start = ts[0];
    if (ta_end != NULL)
        *ta_end = ts[1];
    if (frag_start != NULL)
        *frag_start = ts[2];
    if (frag_end != NULL)
        *frag_end = ts[3];
    return 1;
}

static int its_read_compute(const struct agxw_g16_job_state *gs, uint32_t generation, uint64_t *start,
                            uint64_t *end)
{
    if (generation == 0u || gs->c_its[generation & 63u].gen != generation)
        return 0;
    if (start != NULL)
        *start = gs->c_its[generation & 63u].ts[0];
    if (end != NULL)
        *end = gs->c_its[generation & 63u].ts[1];
    return 1;
}

/* ---- Render (phase C) ------------------------------------------------------------------- */

/* G6: room in pass slot 0 for the render before its post, with nothing in flight (the KMD publishes
 * one job at a time on J715): agx16_session_render_room grows the TPC and tilemap in 4 MiB chunks to
 * what the geometry uses and the PB towards Asahi's minimum, within the caps the J715 start sets. The
 * chunks join the census at its end and are mapped in this VM before this returns, also the ones a
 * failed attempt left; on success retired_target_count says how many there are, the KMD's signal to
 * collect the census again and verify the new records (agxw_agx3_job.h, the prepare contract) before
 * the submit, and to map them into every other VM at its next hand-off. Refusals fill the record:
 * agx16's -83 (past a cap) as the post's own; -120/-121 (no RAM, a chunk unmapped) as ALLOCATION or
 * MAPPING with agx16's code; nothing reaches the firmware here (FAILURE-MODES-g16g-25g83.md G4, G6,
 * G12, G14, G15, G17). */
static int make_room(struct agxw_g17_job *job, struct agxw_g16_job_state *gs,
                     const struct agx16_cmd_render *cmd)
{
    unsigned added = 0u;
    const int rc = agx16_session_render_room(gs->s, cmd, &added);
    int st = census_grow(gs);
    if (st == 0)
        st = map_census_new(job, gs);
    if (st < 0)
        return refuse(gs, st);
    switch (rc)
    {
    case 0:
        job->retired_target_count = gs->census_chunks;
        /* G6 part 3: what reached the firmware's pass slot (agxw_g16_job_room_record) */
        gs->room_renders++;
        if (cmd->layers > 1u)
            gs->room_layered++;
        if (cmd->layers > gs->room_max_layers)
            gs->room_max_layers = cmd->layers;
        if (cmd->width_px > gs->room_max_width)
            gs->room_max_width = cmd->width_px;
        if (cmd->height_px > gs->room_max_height)
            gs->room_max_height = cmd->height_px;
        if (gs->s->room.pb_short != 0u)
            gs->room_pb_short++;
        return 0;
    case -88:
        return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
    case -82:
    case -83:
        return refuse(gs, render_refused(job, &job->refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                                         AGXW_G17_TRANSLATE_STEP_COMMAND,
                                         rc == -83 ? -83
                                                   : render_geometry_status(cmd, 0u, 0u,
                                                                            g16_max_layers(job)),
                                         cmd));
    case -120:
    case -121:
        return refuse(gs, render_refused(job, &job->refusal,
                                         rc == -120 ? AGXW_G17_JOB_ERR_ALLOCATION
                                                    : AGXW_G17_JOB_ERR_MAPPING,
                                         AGXW_G17_TRANSLATE_STEP_COMMAND, rc, cmd));
    default:
        return refuse(gs, AGXW_G17_JOB_ERR_STATE); /* -80: no render objects */
    }
}

int agxw_g16_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    struct agx16_cmd_render cmd;
    if (job != NULL)
        memset(&job->refusal, 0, sizeof(job->refusal));
    if (!g16_live(job) || !gs->s->render)
        return refuse(gs, AGXW_G17_JOB_ERR_STATE);
    if (gs->inflight_kind != 0u || job->inflight_generation != 0u)
        return refuse(gs, AGXW_G17_JOB_ERR_BUSY);
    if (command == NULL)
    {
        /* the open's command, which the KMD replays */
        if (!gs->have_render || job->needs_command)
            return refuse(gs, AGXW_G17_JOB_ERR_STATE);
        cmd = gs->last_render;
    }
    else
    {
        const int st = validate_render(job, job->vm, command, bytes, gs->att_count[0],
                                       gs->att_count[1], &cmd, &job->refusal);
        if (st != 0)
            return refuse(gs, st);
    }
    return make_room(job, gs, &cmd);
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
        const uint32_t max_layers = g16_max_layers(job);
        if (agx16_render_check_layers(&cmd, nv, nf, max_layers) != 0)
            return refuse(gs, render_refused(job, &job->refusal, AGXW_G17_JOB_ERR_UNSUPPORTED,
                                             AGXW_G17_TRANSLATE_STEP_COMMAND,
                                             render_geometry_status(&cmd, nv, nf, max_layers),
                                             &cmd));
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
    if (g16_its_mode(gs)) /* G6: the firmware's TA and FS timestamps instead */
        return its_read_render(gs, generation, ta_start, ta_end, frag_start, frag_end);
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

    if (!g16_live(job) || gs->inflight_kind == 0u || job->inflight_generation == 0u || gs->halted)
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
    if (g16_its_mode(gs)) /* G6: the firmware's start and end instead */
        return its_read_compute(gs, generation, start_out, end_out);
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
    if (agx16_session_busy(gs->s) == 0u)
    {
        /* agx16 dropped the job without a retirement: a recovery that failed (agx16 published S1
         * and is no longer ready). A loss, whether or not the KMD fails stop itself. */
        gs->inflight_kind = 0u;
        gs->halted = 0u;
        job_fault(job, kind == AGX16_JOB_COMPUTE ? AGXW_G17_JOB_STAGE_COMPUTE_POLL
                                                 : AGXW_G17_JOB_STAGE_DRAW_POLL,
                  AGXW_G17_JOB_ERR_FIRMWARE, ((uint64_t)gs->inflight_generation << 32) | 0x5eu);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }
    memset(&res, 0, sizeof(res));
    const int rc = agx16_session_poll(gs->s, &res);
    if (rc == 0)
        return AGXW_G17_JOB_SERVICE_PENDING;
    if (rc == AGX16_HALTED)
    {
        /* R1 with recovery (G4): the firmware halted for recovery (FirmwareData phase 1) and waits
         * for the host. No loss yet: the job stays in flight and the boot unfaulted, so the KMD
         * recovers in place (agxw_g17_job_recover -> agxw_g16_job_recover) or fails stop
         * (agxw_g16_job_fail_stop), as G15C's service leaves it for AgxwG17rRecoverG15FaultLocked. */
        gs->halted = 1u;
        job->trace.stage = (uint32_t)(kind == AGX16_JOB_COMPUTE ? AGXW_G17_JOB_STAGE_COMPUTE_POLL
                                                                : AGXW_G17_JOB_STAGE_DRAW_POLL);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }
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
    if (g16_its_mode(gs)) /* G6: the job's firmware timestamps, against the counter values just taken */
        its_retired(job, gs, kind, gs->inflight_generation, &res, gs->inflight_start_ns,
                    kind == AGX16_JOB_COMPUTE ? gs->last_end_ns : gs->last_render_end_ns);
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

/* ---- Same-boot recovery (G4) -------------------------------------------------------------------
 *
 * Modelled on agxw_g15_job_recover (agxw_g15_job.c) with agx16's 25G83 steps
 * (agx16_session_recover_handshake / _quiet / _resync). FAILURE-MODES-g16g-25g83.md R1. */

_Static_assert(AGXW_G16_JOB_RECOVER_MAX_HALTS == AGX16_RECOVER_MAX_HALTS &&
                   AGXW_G16_JOB_RECOVER_TOTAL_US == AGX16_RECOVER_TOTAL_US &&
                   AGXW_G16_JOB_RECOVER_WINDOW_US == AGX16_RECOVER_WINDOW_US &&
                   AGXW_G16_JOB_RECOVER_IDLE_US == AGX16_RECOVER_IDLE_US,
               "the job layer's recovery budgets are agx16's");

/* The backend's handshake hook: one answer on the session (waiting at most limit_us, 0: 1 s),
 * agx16's record in the boot's terms. */
int agxw_g16_job_backend_handshake(struct agxw_g17_boot *b, int has_inflight,
                                   void (*on_phase1)(void *ctx), void *ctx, uint32_t limit_us,
                                   struct agxw_g16_halt *out)
{
    struct agx16_session *s = g16_session(b);
    if (out == NULL)
        return -90;
    memset(out, 0, sizeof(*out));
    out->fault_bank = 0xffffffffu;
    out->snapshot_match = -1;
    if (s == NULL)
        return out->status = -90;
    const uint32_t next = s->rec_next;
    /* a job of agx16's in flight counts as the caller's too: the idle path never ends a real one */
    const int rc = agx16_session_recover_handshake_within(
        s, has_inflight != 0 || agx16_session_busy(s) != 0, on_phase1, ctx, limit_us);
    const struct agx16_recovery *r = &s->rec;
    out->status = rc;
    out->answered = s->rec_next != next ? 1u : 0u; /* agx16 notes each answer 2 it writes */
    out->phase_first = r->phase_first;
    out->phase_last = r->phase_last;
    out->fault_events = r->fault_events;
    out->last_fault_event0 = r->last_fault_event[0];
    if (!out->answered)
        return rc;
    out->generation = r->generation;
    out->generation_end = r->generation_end;
    out->halt_us = r->halt_us;
    out->ack_us = r->ack_us;
    out->job_kind = r->job_kind;
    out->job_n = r->job_n;
    out->banks_read = r->banks_read;
    out->fault_bank = r->fault_bank;
    out->tpc_cleared = r->tpc_cleared;
    for (uint32_t k = 0; k < r->banks_read && k < AGX16_FAULT_BANKS; k++)
        if ((r->fault_status[k] & 1u) != 0u)
            out->bank_mask |= 1u << k;
    /* the first fault as agx16 kept it: for the bank selected already, the read before its scan (a
     * status that clears on read leaves the scan's own read of that bank empty); bank 0's without one */
    if (r->fault_bank < AGX16_FAULT_BANKS)
    {
        out->bank_mask |= 1u << r->fault_bank;
        out->fault_status = r->first_fault_status;
        out->fault_address = r->first_fault_addr >> 6;
    }
    else
    {
        out->fault_status = r->fault_status[0];
        out->fault_address = r->fault_addr[0] >> 6;
    }
    out->snapshot_count = r->snapshot_count;
    out->snapshot_match = r->snapshot_match;
    out->snapshot0 = r->snapshot_count != 0u ? r->snapshot[0] : 0u;
    return rc;
}

uint32_t agxw_g16_job_backend_phase(struct agxw_g17_boot *b)
{
    struct agx16_session *s = g16_session(b);
    return s != NULL ? agx16_session_phase(s) : 0u;
}

/* At phase 1, before the answer: agx16 has already cleared an unfinished TA stage's TPC storage
 * (it owns pass slot 0, G15C's on_phase1 rule); the job counts the halts it saw. */
static void g16_job_on_phase1(void *ctx)
{
    struct agxw_g17_job *job = (struct agxw_g17_job *)ctx;
    struct agxw_g16_job_state *gs = g16_state(job);
    if (gs != NULL)
        gs->phase1_answers++;
}

/* The drain's inputs, for AgxwG15RecoverDiag (diagnosis only): TA, FS and compute queue READ and the
 * host's WRITE, firmware and service stamps and their targets; drained bits as G15C's (0..2 channel
 * caught up, 3..5 queue consumed, 6..8 a stamp at its target, 9 phase not 0). */
static void g16_recover_sample(struct agxw_g16_job_state *gs, struct agxw_g15_recover_diag *d)
{
    static const int qs[3] = {G_TA_QSTATE, G_FS_QSTATE, G_C_QSTATE};
    static const int fw[3] = {G_TA_FW_STAMP, G_FS_FW_STAMP, G_C_FW_STAMP};
    static const int us[3] = {G_TA_USER_STAMP, G_FS_USER_STAMP, G_C_USER_STAMP};
    static const int ch[3] = {AGX16_CH_TA, AGX16_CH_FS, AGX16_CH_COMPUTE};
    struct agx16_session *s = gs->s;
    uint32_t bits = 0u;
    const uint32_t rn = s->job.kind == AGX16_JOB_RENDER ? s->job.n : s->r_draws;
    const uint32_t cn = s->job.kind == AGX16_JOB_COMPUTE ? s->job.n : s->c_jobs;
    for (uint32_t i = 0; i < 3u; i++)
    {
        const struct agx16_obj *st = &s->chan_state[ch[i]];
        d->qread[i] = s->g[qs[i]].cpu != NULL ? agx16_get32(s->g[qs[i]].cpu, AGX16_QSTATE_READ) : 0u;
        d->qhead[i] = s->g[qs[i]].cpu != NULL ? agx16_get32(s->g[qs[i]].cpu, AGX16_QSTATE_WRITE) : 0u;
        d->fw_stamp[i] = s->g[fw[i]].cpu != NULL ? agx16_get32(s->g[fw[i]].cpu, 0u) : 0u;
        d->user_stamp[i] = s->g[us[i]].cpu != NULL ? agx16_get32(s->g[us[i]].cpu, 0u) : 0u;
        d->target_stamp[i] = agx16_stamp(i < 2u ? rn : cn);
        if (st->cpu != NULL && agx16_get32(st->cpu, AGX16_STATE_READ) == s->producer[ch[i]] &&
            agx16_get32(st->cpu, AGX16_STATE_COMPLETION) == s->producer[ch[i]])
            bits |= 1u << i;
        if (d->qread[i] == d->qhead[i])
            bits |= 1u << (3u + i);
        if (d->fw_stamp[i] == d->target_stamp[i] || d->user_stamp[i] == d->target_stamp[i])
            bits |= 1u << (6u + i);
    }
    d->phase_at_end = agx16_session_phase(s);
    if (d->phase_at_end != 0u)
        bits |= 1u << 9;
    d->drained_bits = bits;
}

static int g16_recover_end(struct agxw_g17_job *job, struct agxw_g16_job_state *gs,
                           struct agxw_g15_recover_diag *d, uint64_t start, uint32_t step,
                           int status, int result)
{
    if (d == NULL)
        return result;
    d->fail_step = step;
    d->fail_status = status;
    if (step == AGXW_G15_RECOVER_OK)
        d->succeeded++;
    else
        d->failed++;
    if (gs != NULL && gs->s != NULL)
        g16_recover_sample(gs, d);
    {
        const uint64_t now = g16_counter(job->boot);
        const uint64_t tpu = job->boot->ticks_per_us != 0u ? job->boot->ticks_per_us : 1u;
        const uint64_t us = now > start ? (now - start) / tpu : 0u;
        d->elapsed_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
    }
    return result;
}

/* Microseconds since `since` on the boot counter (a counter that reads behind gives 0, never wraps). */
static uint64_t g16_elapsed_us(const struct agxw_g17_boot *b, uint64_t since)
{
    const uint64_t now = g16_counter(b);
    const uint64_t tpu = b->ticks_per_us != 0u ? b->ticks_per_us : 1u;
    return now > since ? (now - since) / tpu : 0u;
}

/* `ticks` since `since` on the boot counter reached `us`. */
static int g16_expired(const struct agxw_g17_boot *b, uint64_t since, uint64_t us)
{
    return g16_elapsed_us(b, since) >= us;
}

int agxw_g16_job_recover(struct agxw_g17_job *job)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    struct agxw_g15_recover_diag *d =
        (job != NULL && job->boot != NULL) ? agxw_g16_boot_recover_diag(job->boot) : NULL;
    uint64_t attempt_start, window, idle_since = 0u;
    uint32_t further = 0u, polls = 0u, idle = 0u;
    int st;

    if (job == NULL || gs == NULL || gs->s == NULL || !job->published || job->faulted ||
        job->boot == NULL || !job->boot->running || job->boot->faulted || job->boot->powered_off ||
        !gs->s->ready || !gs->s->recover)
    {
        if (d != NULL)
        {
            d->attempts++;
            d->fail_step = AGXW_G15_RECOVER_PRECHECK;
            d->fail_status = AGXW_G17_JOB_ERR_STATE;
            d->failed++;
        }
        return AGXW_G17_JOB_ERR_STATE;
    }
    struct agx16_session *s = gs->s;
    attempt_start = g16_counter(job->boot);
    if (d != NULL)
    {
        d->attempts++;
        d->further_halts = 0u;
        d->halt_budget = AGXW_G16_JOB_RECOVER_MAX_HALTS;
        d->drain_polls = 0u;
        d->entry_order_count = gs->inflight_kind != 0u ? 1u : 0u;
        d->entry_render_inflight = gs->inflight_kind == AGX16_JOB_RENDER ? 1u : 0u;
        d->entry_compute_inflight = gs->inflight_kind == AGX16_JOB_COMPUTE ? 1u : 0u;
    }

    /* 1. The handshake: phase 1 -> 2 -> 3 -> 0, the generation unchanged (agx16 captures the fault
     * banks and the snapshot and clears an unfinished TA stage's TPC storage at phase 1). */
    st = agxw_g16_boot_recover(job->boot, gs->inflight_kind != 0u ? 1 : 0, g16_job_on_phase1, job);
    if (st != 0)
        return g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_HANDSHAKE, st,
                               AGXW_G17_JOB_ERR_FIRMWARE);

    /* 2. The drain: the firmware aborts one piece of work per halt and what is left may halt again;
     * aborted work never writes its stamps, so consumed and idle for 20 ms is drained. */
    window = g16_counter(job->boot);
    for (;;)
    {
        if (agx16_session_service(s) < 0)
            return g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_RINGS, -30,
                                   AGXW_G17_JOB_ERR_FIRMWARE);
        /* a halt first: drained queues with the firmware halted again are not drained */
        const int halted = agx16_session_phase(s) == AGX16_PHASE_HALTED;
        if (!halted)
        {
            const int q = agx16_session_recover_quiet(s);
            if (q == 2)
                break;
            if (q == 1)
            {
                if (idle == 0u)
                    idle_since = g16_counter(job->boot);
                idle++;
                if (g16_expired(job->boot, idle_since, AGXW_G16_JOB_RECOVER_IDLE_US))
                {
                    if (d != NULL)
                        d->abandoned_stamp_drains++;
                    break;
                }
            }
            else
            {
                idle = 0u;
            }
            polls++;
            if (d != NULL)
                d->drain_polls = polls;
        }
        /* The budgets, before a further answer too (G15C checks them between polls only, so its
         * halts could stretch an attempt to 32 answers of up to 1 s each under DeviceLock): the
         * attempt ends within its total, each drain within its window of the last handshake. */
        const uint64_t spent = g16_elapsed_us(job->boot, attempt_start);
        if (spent >= AGXW_G16_JOB_RECOVER_TOTAL_US)
            return g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_TOTAL_BUDGET,
                                   AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT);
        if (g16_expired(job->boot, window, AGXW_G16_JOB_RECOVER_WINDOW_US))
            return g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_DRAIN_WINDOW,
                                   AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT);
        if (halted)
        {
            if (further >= AGXW_G16_JOB_RECOVER_MAX_HALTS)
                return g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_HALT_BUDGET,
                                       (int)further, AGXW_G17_JOB_ERR_FIRMWARE);
            further++;
            if (d != NULL)
                d->further_halts = further;
            /* its answer waits at most what is left of the total */
            st = agxw_g16_boot_recover_within(job->boot, 1, g16_job_on_phase1, job,
                                              (uint32_t)(AGXW_G16_JOB_RECOVER_TOTAL_US - spent));
            if (st != 0)
            {
                /* agx16's -104: the answer ran out of the total, which ends the attempt as above */
                if (job->boot->recovery.last_error == -104)
                    return g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_TOTAL_BUDGET,
                                           AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT);
                return g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_REHANDSHAKE, st,
                                       AGXW_G17_JOB_ERR_FIRMWARE);
            }
            window = g16_counter(job->boot);
            idle = 0u;
            continue;
        }
        agxw_g17_boot_sleep(job->boot, 100u);
    }
    (void)g16_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_OK, 0, 0);

    /* 3. Drained and idle. agx16: the job in flight ends with its ordinal, every completion sign it
     * never wrote gets the value a finished job leaves, the compute unit and pass slot 0 are scrubbed,
     * the next compute and render install their units again (UMA with the completed count, a fresh PB
     * epoch behind an InitBM), and a new binding generation (G15C's bump). */
    const uint32_t kind = gs->inflight_kind, generation = gs->inflight_generation;
    agx16_session_recover_resync(s);
    /* The job layer: the aborted generation counts as done (its fence is the KMD's to report as
     * faulted), nothing stays armed, and the next submit must carry its own command. */
    if (kind == AGX16_JOB_COMPUTE && generation != 0u)
        job->compute_generation = generation;
    else if (kind == AGX16_JOB_RENDER && generation != 0u)
        job->generation = generation;
    gs->inflight_kind = 0u;
    gs->inflight_generation = 0u;
    gs->halted = 0u;
    gs->recoveries++;
    memset(gs->att_count, 0, sizeof(gs->att_count));
    job->inflight_generation = 0u;
    job->inflight_count = 0u;
    job->inflight_polls = 0u;
    job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_NONE;
    job->faulted = 0u;
    job->trace.faulted = 0u;
    job->needs_command = 1u;
    job->scrubbed = 1u;
    job->trace.stage = (uint32_t)(kind == AGX16_JOB_RENDER ? AGXW_G17_JOB_STAGE_DONE
                                                           : AGXW_G17_JOB_STAGE_COMPUTE_DONE);
    g16_barrier(job->boot);
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

void agxw_g16_job_fail_stop(struct agxw_g17_job *job, int status, uint64_t detail)
{
    struct agxw_g16_job_state *gs = g16_state(job);
    if (job == NULL)
        return;
    const uint32_t kind = gs != NULL ? gs->inflight_kind : 0u;
    if (gs != NULL)
    {
        gs->inflight_kind = 0u;
        gs->halted = 0u;
    }
    job_fault(job, kind == AGX16_JOB_RENDER ? AGXW_G17_JOB_STAGE_DRAW_POLL
                                            : AGXW_G17_JOB_STAGE_COMPUTE_POLL,
              status != 0 ? status : AGXW_G17_JOB_ERR_FIRMWARE, detail);
    /* job_fault faults the boot only for a published job */
    if (job->boot != NULL && !job->boot->faulted)
        agxw_g17_boot_fault(job->boot, AGXW_G17_BOOT_ERR_REPORT, detail);
}

/* ---- Firmware timestamps and soft faults: the gates' side (G6, part 2) --------------------------------------- */

int agxw_g16_job_enable_firmware_timestamps(struct agxw_g17_boot *b)
{
    struct agx16_session *s = g16_session(b);
    if (s == NULL || !b->running || b->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    if (agx16_session_busy(s) != 0u)
        return AGXW_G17_JOB_ERR_BUSY; /* the mode changes only between jobs (T8) */
    s->its_per_job = true;
    return 0;
}

int agxw_g16_job_firmware_timestamps(const struct agxw_g17_boot *b)
{
    const struct agx16_session *s = g16_session(b);
    return s != NULL && s->its_per_job ? 1 : 0;
}

uint64_t agxw_g16_job_timestamp_hz(const struct agxw_g17_boot *b)
{
    if (agxw_g16_job_firmware_timestamps(b))
        return AGXW_G16_JOB_ITS_HZ;
    return (b != NULL && b->config.counter_hz != 0u) ? b->config.counter_hz : UINT64_C(24000000);
}

int agxw_g16_job_soft_faults(const struct agxw_g17_boot *b)
{
    const struct agx16_session *s = g16_session(b);
    const uint8_t *globals = s != NULL ? s->obj[AGX16_GLOBALS].cpu : NULL;
    return globals != NULL && agx16_get32(globals, AGX16_GLOBALS_SOFT_FAULTS) == AGX16_SOFT_FAULTS_ON ? 1 : 0;
}

uint64_t agxw_g16_job_gated_features(const struct agxw_g17_boot *b, uint32_t gates)
{
    uint64_t features = 0u;
    if ((gates & AGXW_G16_GATE_TIMESTAMPS) != 0u && agxw_g16_job_firmware_timestamps(b))
        features |= AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
    if ((gates & AGXW_G16_GATE_SOFT_FAULTS) != 0u && agxw_g16_job_soft_faults(b))
        features |= AGXW_G17_FEATURE_SOFT_FAULTS;
    return features;
}

uint32_t agxw_g16_job_fault_events(const struct agxw_g17_boot *b, uint32_t last[4])
{
    const struct agx16_session *s = g16_session(b);
    if (last != NULL)
        for (uint32_t i = 0; i < 4u; i++)
            last[i] = s != NULL ? s->rec.last_fault_event[i] : 0u;
    return s != NULL ? s->rec.fault_events : 0u;
}

int agxw_g16_job_timestamp_calibration(const struct agxw_g17_job *job, struct agxw_g16_ts_calib *out)
{
    const struct agxw_g16_job_state *gs = g16_state(job);
    if (out == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (gs == NULL || job->boot == NULL || !g16_its_mode(gs))
        return AGXW_G17_JOB_ERR_STATE;
    /* the journal flush reads without DeviceLock: an odd or changed count is a torn copy */
    const volatile uint32_t *updates = &gs->cal.updates;
    const uint32_t before = *updates;
    g16_barrier(job->boot);
    memcpy(out, &gs->cal, sizeof(*out));
    g16_barrier(job->boot);
    if ((before & 1u) != 0u || *updates != before)
    {
        memset(out, 0, sizeof(*out));
        return AGXW_G17_JOB_ERR_BUSY;
    }
    out->magic = AGXW_G16_TS_CALIB_MAGIC;
    out->version = AGXW_G16_TS_CALIB_VERSION;
    out->size = (uint32_t)sizeof(*out);
    out->its_hz = AGXW_G16_JOB_ITS_HZ;
    out->counter_hz = job->boot->config.counter_hz;
    agxw_g16_ts_calib_bounds(out);
    return 0;
}

void agxw_g16_ts_calib_bounds(struct agxw_g16_ts_calib *c)
{
    if (c == NULL)
        return;
    c->hz_low = c->hz_high = 0u;
    /* first start .. latest end took at least (latest post - first retirement) and at most (latest retirement
     * - first post) counter ticks (T2) */
    const struct agxw_g16_ts_sample *a = &c->first, *z = &c->last;
    if (c->samples < 2u || c->counter_hz == 0u || z->its_end <= a->its_start || z->cpu_retire <= a->cpu_post)
        return;
    const uint64_t ticks = z->its_end - a->its_start;
    c->hz_low = mul_div(ticks, c->counter_hz, z->cpu_retire - a->cpu_post);
    c->hz_high = z->cpu_post > a->cpu_retire ? mul_div(ticks, c->counter_hz, z->cpu_post - a->cpu_retire)
                                             : UINT64_MAX;
}

/* ---- Session 191's evidence: the render room and the event kinds (G6, part 3) ----------------------------------- */

/* the record's layout, which s191.ps1 decodes (AgxwJ715Room) */
_Static_assert(sizeof(struct agxw_g16_room_record) == 256u &&
                   offsetof(struct agxw_g16_room_record, span_bytes) == 64u &&
                   offsetof(struct agxw_g16_room_record, renders) == 88u &&
                   offsetof(struct agxw_g16_room_record, events) == 112u &&
                   offsetof(struct agxw_g16_room_record, event_types) == 120u &&
                   offsetof(struct agxw_g16_room_record, last_other_event) == 184u,
               "agxw_g16_room_record is 256 bytes as s191.ps1 reads AgxwJ715Room");
_Static_assert(AGX16_SPANS == 3, "agxw_g16_room_record keeps the TPC, the tilemap and the PB in that order");

int agxw_g16_job_room_record(const struct agxw_g17_job *job, struct agxw_g16_room_record *out)
{
    if (out == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    const struct agxw_g16_job_state *gs = g16_state(job);
    const struct agx16_session *s = gs != NULL ? gs->s : NULL;
    if (s == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    out->magic = AGXW_G16_ROOM_MAGIC;
    out->version = AGXW_G16_ROOM_VERSION;
    out->size = (uint32_t)sizeof(*out);
    out->max_layers = s->room.max_layers;
    for (uint32_t sp = 0; sp < AGX16_SPANS; sp++)
    {
        out->cap[sp] = s->room.cap[sp];
        out->grown[sp] = s->room.grown[sp];
        out->span_bytes[sp] = agx16_span_bytes(s, sp);
    }
    out->chunks = s->room.chunks;
    out->broken = s->room.broken ? 1u : 0u;
    out->calls = s->room.calls;
    out->refused = s->room.refused;
    out->alloc_failed = s->room.alloc_failed;
    out->pb_short = s->room.pb_short;
    out->renders = gs->room_renders;
    out->layered_renders = gs->room_layered;
    out->max_render_layers = gs->room_max_layers;
    out->max_render_width = gs->room_max_width;
    out->max_render_height = gs->room_max_height;
    out->pb_short_renders = gs->room_pb_short;
    out->events = s->events;
    out->fault_events = s->rec.fault_events;
    for (uint32_t t = 0; t < 16u; t++)
        out->event_types[t] = s->event_types[t];
    for (uint32_t i = 0; i < 18u; i++)
        out->last_other_event[i] = s->last_other_event[i];
    return 0;
}
