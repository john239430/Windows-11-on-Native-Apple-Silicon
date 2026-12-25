/* SPDX-License-Identifier: MIT */
/*
 * Apple ISP coprocessor contract.  See AppleIspCore.h, in particular the
 * config-index-0 rule: any other value crashes the ISP firmware on this machine.
 */

#include "AppleIspCore.h"

/* DT order: cpu, fe, dprx, vis, be, clr, raw (t602x-die0.dtsi:572-574). */
const uint32_t ntasi_isp_power_domain_order[NTASI_ISP_PS_COUNT] = {
    NTASI_ISP_PS_ISP_CPU,
    NTASI_ISP_PS_ISP_FE,
    NTASI_ISP_PS_DPRX,
    NTASI_ISP_PS_ISP_VIS,
    NTASI_ISP_PS_ISP_BE,
    NTASI_ISP_PS_ISP_CLR,
    NTASI_ISP_PS_ISP_RAW,
};

/*
 * Parent of each entry above, as an index into the same array.  From the live
 * ADT pmgr device graph:
 *   ISP_CPU/ISP_FE/DPRX -> ISP_SYS (outside this array: ROOT)
 *   ISP_VIS/ISP_BE/ISP_RAW -> ISP_FE   (index 1)
 *   ISP_CLR -> ISP_BE                  (index 4)
 */
const uint8_t ntasi_isp_power_domain_parent[NTASI_ISP_PS_COUNT] = {
    NTASI_ISP_PS_PARENT_ROOT, /* cpu  -> ps_isp_sys */
    NTASI_ISP_PS_PARENT_ROOT, /* fe   -> ps_isp_sys */
    NTASI_ISP_PS_PARENT_ROOT, /* dprx -> ps_isp_sys */
    1u,                       /* vis  -> fe */
    1u,                       /* be   -> fe */
    4u,                       /* clr  -> be */
    1u,                       /* raw  -> fe */
};

const uint32_t ntasi_isp_sensor_power_gates[NTASI_ISP_PS_SENSOR_COUNT] = {
    NTASI_ISP_PS_ISPSENS0,
    NTASI_ISP_PS_ISPSENS1,
    NTASI_ISP_PS_ISPSENS2,
    NTASI_ISP_PS_ISPSENS3,
};

/* Entries 0, 2, 4, 6, 8 of the mode table. */
const uint8_t ntasi_isp_j414s_landscape_modes[NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT] = {
    0u, 2u, 4u, 6u, 8u,
};

/*
 * isp-imx558-cfg0.dtsi, verbatim.  Every entry is config-index 0 with a
 * 1920x1920 input; the visible resolution is produced by crop + scale.
 */
const struct ntasi_isp_mode ntasi_isp_j414s_modes[NTASI_ISP_J414S_MODE_COUNT] = {
    /*  out W  out H  in W  in H  crop x  y     w     h    landscape */
    { 1920, 1080, 1920, 1920,   0, 420, 1920, 1080, true  }, /* preset0 */
    { 1080, 1920, 1920, 1920, 420,   0, 1080, 1920, false }, /* preset1 */
    { 1920, 1440, 1920, 1920,   0, 240, 1920, 1440, true  }, /* preset2 */
    { 1440, 1920, 1920, 1920, 240,   0, 1440, 1920, false }, /* preset3 */
    { 1280,  720, 1920, 1920,   0, 420, 1920, 1080, true  }, /* preset4 */
    {  720, 1280, 1920, 1920, 420,   0, 1080, 1920, false }, /* preset5 */
    { 1280,  960, 1920, 1920,   0, 240, 1920, 1440, true  }, /* preset6 */
    {  960, 1280, 1920, 1920, 240,   0, 1440, 1920, false }, /* preset7 */
    {  640,  480, 1920, 1920,   0, 240, 1920, 1440, true  }, /* preset8 */
    {  480,  640, 1920, 1920, 240,   0, 1440, 1920, false }, /* preset9 */
};

enum ntasi_isp_firmware_version ntasi_isp_firmware_version(uint32_t a, uint32_t b,
                                                          uint32_t c)
{
    if (a == 12u && b == 3u && c <= 1u)
        return NTASI_ISP_FW_12_3;
    if (a == 12u && b == 4u && c == 0u)
        return NTASI_ISP_FW_12_4;
    if (a == 13u && b == 5u && c == 0u)
        return NTASI_ISP_FW_13_5;
    return NTASI_ISP_FW_UNKNOWN;
}

uint32_t ntasi_isp_mode_config_index(uint32_t mode_index)
{
    (void)mode_index;
    /*
     * Always 0.  Not a placeholder: isp-imx558-cfg0.dtsi gives every one of the
     * ten presets apple,config-index = <0> precisely because every other config
     * needs the Neural Engine for MLVNR denoising and the ISP firmware crashes
     * without it.
     */
    return 0u;
}

bool ntasi_isp_config_index_is_permitted(uint32_t config_index)
{
    return config_index == 0u;
}

uint32_t ntasi_isp_landscape_mode_count(void)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < NTASI_ISP_J414S_MODE_COUNT; i++)
        if (ntasi_isp_j414s_modes[i].landscape)
            count++;

    return count;
}

uint32_t ntasi_isp_stride(uint32_t width, uint32_t bytes_per_pixel)
{
    uint32_t raw = width * bytes_per_pixel;
    uint32_t remainder = raw % NTASI_ISP_STRIDE_ALIGN;

    if (remainder == 0u)
        return raw;
    return raw + (NTASI_ISP_STRIDE_ALIGN - remainder);
}

bool ntasi_isp_nv12_geometry(uint32_t width, uint32_t height,
                             struct ntasi_isp_frame_geometry *out)
{
    uint32_t stride;
    uint32_t luma;
    uint32_t chroma;

    if (out == NULL)
        return false;
    if (width == 0u || height == 0u)
        return false;
    /* Plane 1 is height/2 rows.  An odd height loses the last chroma row. */
    if ((height & 1u) != 0u)
        return false;
    /* Keep every intermediate inside 32 bits with room to spare. */
    if (width > 0x10000u || height > 0x10000u)
        return false;

    stride = ntasi_isp_stride(width, 1u);
    luma = stride * height;
    chroma = stride * (height / 2u);

    out->width = width;
    out->height = height;
    out->plane_count = NTASI_ISP_PLANE_COUNT;
    out->stride[0] = stride;
    /*
     * Not stride/2.  U and V are interleaved in plane 1, so a chroma row is
     * exactly as many bytes as a luma row; there are simply half as many rows.
     */
    out->stride[1] = stride;
    out->plane_size[0] = luma;
    out->plane_size[1] = chroma;
    out->plane_offset[0] = 0u;
    out->plane_offset[1] = luma;
    out->total_size = luma + chroma;
    return true;
}

bool ntasi_isp_mode_geometry(uint32_t mode_index,
                             struct ntasi_isp_frame_geometry *out)
{
    if (mode_index >= NTASI_ISP_J414S_MODE_COUNT)
        return false;

    return ntasi_isp_nv12_geometry(ntasi_isp_j414s_modes[mode_index].output_width,
                                   ntasi_isp_j414s_modes[mode_index].output_height,
                                   out);
}

const char *ntasi_isp_boot_step_name(enum ntasi_isp_boot_step step)
{
    switch (step) {
    case NTASI_ISP_STEP_POWER_DOMAINS:   return "power-domains";
    case NTASI_ISP_STEP_GPIO_CLOCK_EN:   return "gpio-clock-en";
    case NTASI_ISP_STEP_RESET_EDPRCR:    return "reset-edprcr";
    case NTASI_ISP_STEP_RESET_FABRIC:    return "reset-fabric";
    case NTASI_ISP_STEP_RESET_IRQ_MASKS: return "reset-irq-masks";
    case NTASI_ISP_STEP_RESET_POLL_818:  return "reset-poll-818";
    case NTASI_ISP_STEP_RESET_POLL_81C:  return "reset-poll-81c";
    case NTASI_ISP_STEP_RESET_WAIT_WFI:  return "reset-wait-wfi";
    case NTASI_ISP_STEP_CLEAR_GPIOS:     return "clear-gpios";
    case NTASI_ISP_STEP_MBOX_IRQ_DISABLE: return "mbox-irq-disable";
    case NTASI_ISP_STEP_CONTROL_ZERO:    return "control-zero";
    case NTASI_ISP_STEP_CONTROL_RUN:     return "control-run";
    case NTASI_ISP_STEP_WAIT_MAGIC:      return "wait-magic-8042006";
    case NTASI_ISP_STEP_COUNT:
    default:                             return NULL;
    }
}

bool ntasi_isp_range_hits_firmware_carveout(uint64_t base, uint64_t size)
{
    uint64_t end;

    if (size == 0u) {
        return false;
    }

    end = base + size;
    if (end < base) {
        /* Wrapped.  Treat as overlapping: never trust such a descriptor. */
        return true;
    }

    return base < NTASI_ISP_FW_CARVEOUT_END && end > NTASI_ISP_FW_CARVEOUT_PHYS;
}

bool ntasi_isp_range_covers_firmware_carveout(uint64_t base, uint64_t size)
{
    uint64_t end;

    if (size == 0u) {
        return false;
    }

    end = base + size;
    if (end < base) {
        return false;
    }

    return base <= NTASI_ISP_FW_CARVEOUT_PHYS && end >= NTASI_ISP_FW_CARVEOUT_END;
}

uint32_t ntasi_isp_gpio_offset(uint32_t index)
{
    return index * 4u;
}

uint32_t ntasi_isp_irq_mask_offset(uint32_t index)
{
    return NTASI_ISP_COPROC_IRQ_MASK_0 + index * NTASI_ISP_COPROC_IRQ_MASK_STRIDE;
}

static uint16_t ntasi_isp_get_le16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static uint32_t ntasi_isp_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static uint32_t ntasi_isp_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         | (uint32_t)p[3];
}

bool ntasi_isp_setfile_is_imx958(const uint8_t *buf, size_t len)
{
    if (buf == NULL || len < NTASI_ISP_SETFILE_MIN_SIZE)
        return false;
    switch (ntasi_isp_get_be32(buf)) {
    case NTASI_ISP_SETFILE_MAGIC_IMX958:
    case NTASI_ISP_SETFILE_MAGIC_IMX958_2226_01:
    case NTASI_ISP_SETFILE_MAGIC_IMX958_2226_02:
        return true;
    default:
        return false;
    }
}

static bool ntasi_isp_is_h17_lsc_tag(uint32_t tag)
{
    return tag == 0xc003u || tag == 0xc01bu || tag == 0xc01cu ||
           tag == 0xc01fu || tag == 0xc021u;
}

/*
 * End of a setfile's section chain ({ le32 size, le32 0, le32 tag, payload }
 * from 0x14 on). The files are padded to a page (0x7000) past the chain end
 * (0x6ff4 for the IMX958 2224/2226 tunings); Linux loads up to the chain end.
 * Returns 0 when the chain is malformed.
 */
uint32_t ntasi_isp_setfile_chain_end(const uint8_t *buf, size_t len)
{
    size_t off = 0x14u;

    if (buf == NULL || len < 0x20u || len > 0xffffffffu)
        return 0u;
    while (off + 12u <= len) {
        uint32_t sec_size = ntasi_isp_get_le32(buf + off);

        if (sec_size < 8u || (size_t)sec_size > len - off - 4u)
            break;
        off += 4u + (size_t)sec_size;
    }
    return off > 0x14u ? (uint32_t)off : 0u;
}

uint32_t ntasi_isp_setfile_fixup_h17(uint8_t *buf, size_t len)
{
    size_t off = 0x14u;
    uint32_t patched = 0u;

    if (buf == NULL || len < 0x20u)
        return 0u;

    while (off + 12u <= len) {
        uint32_t sec_size = ntasi_isp_get_le32(buf + off);
        uint32_t tag = ntasi_isp_get_le32(buf + off + 8u);
        size_t end;

        if (sec_size < 8u || (size_t)sec_size > len - off - 4u)
            break;

        end = off + 4u + (size_t)sec_size;
        if (ntasi_isp_is_h17_lsc_tag(tag)) {
            size_t rec = off + 12u + 10u;
            uint32_t idx;

            for (idx = 0u; idx < 16u && rec + 18u <= end; idx++, rec += 18u) {
                uint16_t m0 = ntasi_isp_get_le16(buf + rec + 2u);
                uint16_t m1 = ntasi_isp_get_le16(buf + rec + 4u);
                uint16_t stride;
                uint16_t width;

                if (m0 != 0x20u || m1 != 0x20u)
                    break;

                stride = ntasi_isp_get_le16(buf + rec + 8u);
                width = ntasi_isp_get_le16(buf + rec + 14u);
                if (stride != 0u && (uint32_t)stride == (uint32_t)width * 2u) {
                    buf[rec + 8u] = 0u;
                    buf[rec + 9u] = 0u;
                    patched++;
                }
            }
        }
        off = end;
    }

    return patched;
}
