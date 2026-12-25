/* SPDX-License-Identifier: MIT */
/*
 * AuroraUaspCore.c - Portable, clean-room USB-IF UAS (r1.0) protocol core.
 */

#include "AuroraUaspCore.h"

#include <string.h>

static uint16_t
read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint16_t
read_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void
write_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static uint32_t
min_u32(uint32_t a, uint32_t b)
{
    return (a < b) ? a : b;
}

static bool
assign_uas_endpoint(
    aurora_uasp_interface_info *info,
    uint8_t *found_mask,
    const aurora_uasp_endpoint_info *ep)
{
    bool is_in = (ep->address & AURORA_USB_EP_DIR_IN) != 0;

    switch (ep->pipe_id) {
    case AURORA_UAS_PIPE_ID_COMMAND:
        if (is_in || ((*found_mask) & (1u << 0)) != 0)
            return false;
        info->cmd_ep = *ep;
        *found_mask |= (uint8_t)(1u << 0);
        return true;

    case AURORA_UAS_PIPE_ID_STATUS:
        if (!is_in || ((*found_mask) & (1u << 1)) != 0)
            return false;
        info->status_ep = *ep;
        *found_mask |= (uint8_t)(1u << 1);
        return true;

    case AURORA_UAS_PIPE_ID_DATA_IN:
        if (!is_in || ((*found_mask) & (1u << 2)) != 0)
            return false;
        info->data_in_ep = *ep;
        *found_mask |= (uint8_t)(1u << 2);
        return true;

    case AURORA_UAS_PIPE_ID_DATA_OUT:
        if (is_in || ((*found_mask) & (1u << 3)) != 0)
            return false;
        info->data_out_ep = *ep;
        *found_mask |= (uint8_t)(1u << 3);
        return true;

    default:
        return false;
    }
}

int
aurora_uasp_parse_config_descriptor(
    const uint8_t *config_desc,
    size_t config_len,
    aurora_uasp_interface_info *out_info)
{
    size_t total_len;
    size_t offset;
    bool in_uas_if = false;
    bool has_cur_ep = false;
    uint8_t found_mask = 0;
    aurora_uasp_interface_info candidate;
    aurora_uasp_endpoint_info cur_ep;

    if (config_desc == NULL || out_info == NULL || config_len < 9u)
        return -1;
    if (config_desc[0] < 9u || config_desc[1] != AURORA_USB_DESC_CONFIGURATION)
        return -1;

    total_len = read_le16(&config_desc[2]);
    if (total_len < 9u || total_len > config_len)
        return -1;

    memset(&candidate, 0, sizeof(candidate));
    memset(&cur_ep, 0, sizeof(cur_ep));
    candidate.configuration_value = config_desc[5];

    offset = config_desc[0];
    while (offset < total_len) {
        uint8_t b_len;
        uint8_t b_type;

        if (total_len - offset < 2u)
            return -1;

        b_len = config_desc[offset];
        b_type = config_desc[offset + 1u];
        if (b_len < 2u || b_len > (total_len - offset))
            return -1;

        if (b_type == AURORA_USB_DESC_INTERFACE) {
            if (in_uas_if) {
                if (has_cur_ep && cur_ep.pipe_id != 0) {
                    if (!assign_uas_endpoint(&candidate, &found_mask, &cur_ep))
                        found_mask = 0;
                }
                if (found_mask == 0x0Fu)
                    break;
                /* Previous UAS interface was incomplete; keep scanning */
                in_uas_if = false;
                has_cur_ep = false;
                found_mask = 0;
                memset(&candidate, 0, sizeof(candidate));
                candidate.configuration_value = config_desc[5];
            }

            if (b_len >= 9u &&
                config_desc[offset + 5u] == AURORA_USB_CLASS_MASS_STORAGE &&
                config_desc[offset + 6u] == AURORA_USB_SUBCLASS_SCSI &&
                config_desc[offset + 7u] == AURORA_USB_PROTOCOL_UAS) {
                in_uas_if = true;
                has_cur_ep = false;
                found_mask = 0;
                candidate.interface_number = config_desc[offset + 2u];
                candidate.alternate_setting = config_desc[offset + 3u];
                candidate.interface_desc_offset = offset;
            }
        } else if (in_uas_if && b_type == AURORA_USB_DESC_ENDPOINT) {
            if (has_cur_ep && cur_ep.pipe_id != 0) {
                if (!assign_uas_endpoint(&candidate, &found_mask, &cur_ep))
                    return -1;
            }
            memset(&cur_ep, 0, sizeof(cur_ep));
            has_cur_ep = false;
            if (b_len >= 7u &&
                (config_desc[offset + 3u] & AURORA_USB_EP_TYPE_MASK) ==
                    AURORA_USB_EP_TYPE_BULK) {
                cur_ep.address = config_desc[offset + 2u];
                cur_ep.max_packet_size = read_le16(&config_desc[offset + 4u]);
                has_cur_ep = true;
            }
        } else if (in_uas_if && has_cur_ep &&
                   b_type == AURORA_USB_DESC_SS_EP_COMPANION) {
            if (b_len >= 6u) {
                uint8_t s = config_desc[offset + 3u] & 0x1Fu;
                if (s == 0u)
                    cur_ep.max_streams = 0u;
                else if (s >= 16u)
                    cur_ep.max_streams = 65535u;
                else
                    cur_ep.max_streams = 1u << s;
            }
        } else if (in_uas_if && has_cur_ep &&
                   b_type == AURORA_USB_DESC_PIPE_USAGE) {
            if (b_len >= 4u)
                cur_ep.pipe_id = config_desc[offset + 2u];
        }

        offset += b_len;
    }

    if (in_uas_if && has_cur_ep && cur_ep.pipe_id != 0) {
        if (!assign_uas_endpoint(&candidate, &found_mask, &cur_ep))
            return -1;
    }

    if (found_mask != 0x0Fu)
        return -1;

    candidate.device_max_streams = min_u32(
        candidate.status_ep.max_streams,
        min_u32(candidate.data_in_ep.max_streams,
                candidate.data_out_ep.max_streams));

    *out_info = candidate;
    return 0;
}

uint32_t
aurora_uasp_negotiate_streams(
    uint32_t device_max_streams,
    uint32_t host_max_streams,
    uint32_t driver_max_streams)
{
    uint32_t n;

    if (device_max_streams < 2u || host_max_streams < 2u ||
        driver_max_streams < 2u)
        return 0u;

    n = min_u32(device_max_streams,
                min_u32(host_max_streams, driver_max_streams));
    if (n > AURORA_UASP_MAX_STREAMS)
        n = AURORA_UASP_MAX_STREAMS;
    return (n >= 2u) ? n : 0u;
}

void
aurora_uasp_encode_sam_lun(uint8_t lun, uint8_t out_lun[8])
{
    memset(out_lun, 0, 8u);
    out_lun[1] = lun;
}

int
aurora_uasp_encode_command_iu(
    uint16_t tag,
    uint8_t task_attr,
    uint8_t lun,
    const uint8_t *cdb,
    size_t cdb_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len)
{
    size_t extra_bytes = 0u;
    size_t total_len;

    if (tag < 1u || tag > 0xFFFDu || cdb == NULL || out_buf == NULL ||
        out_len == NULL)
        return -1;
    if (cdb_len == 0u || cdb_len > AURORA_UAS_MAX_CDB_LEN)
        return -1;

    if (cdb_len > 16u) {
        extra_bytes = (cdb_len - 16u + 3u) & ~(size_t)3u;
        if (extra_bytes > 252u)
            return -1;
    }

    total_len = AURORA_UAS_CMD_IU_MIN_SIZE + extra_bytes;
    if (total_len > out_cap)
        return -1;

    memset(out_buf, 0, total_len);
    out_buf[0] = AURORA_UAS_IU_COMMAND;
    out_buf[1] = 0x00u;
    write_be16(&out_buf[2], tag);
    out_buf[4] = (uint8_t)(task_attr & 0x07u);
    out_buf[5] = 0x00u;
    /* UAS r1.0 Table 16: bits 7:2 = additional CDB dwords, bits 1:0 = 0. */
    out_buf[6] = (uint8_t)extra_bytes;
    out_buf[7] = 0x00u;
    aurora_uasp_encode_sam_lun(lun, &out_buf[8]);
    memcpy(&out_buf[16], cdb, cdb_len);

    *out_len = total_len;
    return 0;
}

int
aurora_uasp_encode_tm_iu(
    uint16_t tag,
    uint8_t tm_function,
    uint16_t managed_tag,
    uint8_t lun,
    uint8_t out_buf[AURORA_UAS_TM_IU_SIZE])
{
    if (tag < 1u || tag > 0xFFFDu || out_buf == NULL)
        return -1;

    memset(out_buf, 0, AURORA_UAS_TM_IU_SIZE);
    out_buf[0] = AURORA_UAS_IU_TASK_MANAGEMENT;
    out_buf[1] = 0x00u;
    write_be16(&out_buf[2], tag);
    out_buf[4] = tm_function;
    out_buf[5] = 0x00u;
    write_be16(&out_buf[6], managed_tag);
    aurora_uasp_encode_sam_lun(lun, &out_buf[8]);
    return 0;
}

int
aurora_uasp_decode_status_iu(
    const uint8_t *buf,
    size_t len,
    aurora_uasp_status_iu *out_iu)
{
    uint8_t iu_id;

    if (buf == NULL || out_iu == NULL || len < 4u)
        return -1;

    memset(out_iu, 0, sizeof(*out_iu));
    iu_id = buf[0];
    out_iu->iu_id = iu_id;
    out_iu->tag = read_be16(&buf[2]);

    switch (iu_id) {
    case AURORA_UAS_IU_SENSE: {
        uint16_t raw_sense_len;
        size_t avail;

        if (len < AURORA_UAS_SENSE_IU_MIN_SIZE)
            return -1;
        out_iu->status_qualifier = read_be16(&buf[4]);
        out_iu->scsi_status = buf[6];
        raw_sense_len = read_be16(&buf[14]);
        avail = len - AURORA_UAS_SENSE_IU_MIN_SIZE;
        if ((size_t)raw_sense_len > avail)
            raw_sense_len = (uint16_t)avail;
        out_iu->sense_length = raw_sense_len;
        out_iu->sense_data = (raw_sense_len > 0u) ? &buf[16] : NULL;
        return 0;
    }

    case AURORA_UAS_IU_RESPONSE:
        if (len < AURORA_UAS_RESPONSE_IU_SIZE)
            return -1;
        out_iu->response_add_info[0] = buf[4];
        out_iu->response_add_info[1] = buf[5];
        out_iu->response_add_info[2] = buf[6];
        out_iu->response_code = buf[7];
        return 0;

    case AURORA_UAS_IU_READ_READY:
    case AURORA_UAS_IU_WRITE_READY:
        return 0;

    default:
        return -1;
    }
}

void
aurora_uasp_tag_pool_init(
    aurora_uasp_tag_pool *pool,
    uint32_t stream_count)
{
    uint32_t slots;

    if (pool == NULL)
        return;

    if (stream_count >= 2u) {
        slots = stream_count - 1u; /* Tag 1 reserved for Task Management */
        if (slots > AURORA_UASP_MAX_CMD_SLOTS)
            slots = AURORA_UASP_MAX_CMD_SLOTS;
    } else {
        /* USB 2.0 / non-stream mode: single serialized I/O slot (Tag 2) */
        slots = 1u;
    }

    pool->slot_count = slots;
    pool->in_use_mask = 0u;
}

bool
aurora_uasp_tag_pool_alloc(
    aurora_uasp_tag_pool *pool,
    uint32_t *out_slot_index,
    uint16_t *out_tag)
{
    uint32_t i;

    if (pool == NULL || out_slot_index == NULL || out_tag == NULL)
        return false;

    for (i = 0u; i < pool->slot_count; i++) {
        uint64_t bit = (uint64_t)1u << i;
        if ((pool->in_use_mask & bit) == 0u) {
            pool->in_use_mask |= bit;
            *out_slot_index = i;
            *out_tag = (uint16_t)(AURORA_UASP_FIRST_CMD_TAG + i);
            return true;
        }
    }
    return false;
}

bool
aurora_uasp_tag_pool_free(
    aurora_uasp_tag_pool *pool,
    uint32_t slot_index)
{
    uint64_t bit;

    if (pool == NULL || slot_index >= pool->slot_count)
        return false;
    bit = (uint64_t)1u << slot_index;
    if ((pool->in_use_mask & bit) == 0u)
        return false;
    pool->in_use_mask &= ~bit;
    return true;
}

uint32_t
aurora_uasp_tag_pool_active_count(const aurora_uasp_tag_pool *pool)
{
    uint64_t m;
    uint32_t count = 0u;

    if (pool == NULL)
        return 0u;
    m = pool->in_use_mask;
    while (m != 0u) {
        count += (uint32_t)(m & 1u);
        m >>= 1;
    }
    return count;
}

void
aurora_uasp_evaluate_completion(
    const aurora_uasp_completion_input *in,
    aurora_uasp_completion_result *out)
{
    memset(out, 0, sizeof(*out));
    if (in == NULL)
        return;

    /* Detect endpoint halts independently so caller can clear STALLs. */
    if (in->cmd_outcome == AURORA_URB_STALL)
        out->needs_cmd_pipe_reset = true;
    if (in->status_outcome == AURORA_URB_STALL)
        out->needs_status_pipe_reset = true;
    if (in->has_data_phase && in->data_outcome == AURORA_URB_STALL)
        out->needs_data_pipe_reset = true;

    /* Device surprise removal / disconnect takes priority. */
    if (in->cmd_outcome == AURORA_URB_DEVICE_GONE ||
        in->status_outcome == AURORA_URB_DEVICE_GONE ||
        (in->has_data_phase && in->data_outcome == AURORA_URB_DEVICE_GONE)) {
        out->srb_status = AURORA_SRB_STATUS_NO_DEVICE;
        return;
    }

    /* Cancellation (reset / abort / teardown). */
    if (in->cmd_outcome == AURORA_URB_CANCELLED ||
        in->status_outcome == AURORA_URB_CANCELLED) {
        out->srb_status = AURORA_SRB_STATUS_ABORTED;
        return;
    }

    /* Command IU itself failed to deliver. */
    if (in->cmd_outcome != AURORA_URB_OK) {
        out->srb_status = AURORA_SRB_STATUS_ERROR;
        if (!out->needs_cmd_pipe_reset)
            out->needs_port_reset = true;
        return;
    }

    /* Status IU transport failed or payload malformed / wrong tag. */
    if (in->status_outcome != AURORA_URB_OK || !in->status_iu_valid ||
        in->status_iu.iu_id != AURORA_UAS_IU_SENSE ||
        in->status_iu.tag != in->expected_tag) {
        out->srb_status = AURORA_SRB_STATUS_ERROR;
        if (in->status_outcome == AURORA_URB_BABBLE)
            out->srb_status = AURORA_SRB_STATUS_DATA_OVERRUN;
        if (!out->needs_status_pipe_reset)
            out->needs_port_reset = true;
        return;
    }

    out->scsi_status = in->status_iu.scsi_status;

    /* Handle SCSI CHECK CONDITION with UAS Sense IU autosense. */
    if (in->status_iu.scsi_status == AURORA_SCSI_STAT_CHECK_CONDITION) {
        out->final_transfer_length = in->has_data_phase ?
            min_u32(in->data_transferred, in->data_requested) : 0u;
        out->srb_status = AURORA_SRB_STATUS_ERROR;
        if (!in->autosense_disabled && in->status_iu.sense_length > 0u &&
            in->srb_sense_buffer_len > 0u) {
            out->sense_copy_length = min_u32(
                in->status_iu.sense_length, in->srb_sense_buffer_len);
            if (out->sense_copy_length > 0u)
                out->srb_status |= AURORA_SRB_STATUS_AUTOSENSE_VALID;
        }
        return;
    }

    /* Handle BUSY / TASK SET FULL -> tell StorPort to retry. */
    if (in->status_iu.scsi_status == AURORA_SCSI_STAT_BUSY ||
        in->status_iu.scsi_status == AURORA_SCSI_STAT_QUEUE_FULL) {
        out->final_transfer_length = 0u;
        out->srb_status = AURORA_SRB_STATUS_BUSY;
        return;
    }

    /* Any other non-GOOD SCSI status. */
    if (in->status_iu.scsi_status != AURORA_SCSI_STAT_GOOD) {
        out->final_transfer_length = in->has_data_phase ?
            min_u32(in->data_transferred, in->data_requested) : 0u;
        out->srb_status = AURORA_SRB_STATUS_ERROR;
        return;
    }

    /* SCSI GOOD: check data phase outcome if one was expected. */
    if (in->has_data_phase) {
        if (in->data_outcome == AURORA_URB_BABBLE) {
            out->final_transfer_length =
                min_u32(in->data_transferred, in->data_requested);
            out->srb_status = AURORA_SRB_STATUS_DATA_OVERRUN;
            return;
        }
        if (in->data_outcome != AURORA_URB_OK) {
            out->final_transfer_length = 0u;
            out->srb_status = (in->data_outcome == AURORA_URB_CANCELLED) ?
                AURORA_SRB_STATUS_ABORTED : AURORA_SRB_STATUS_ERROR;
            return;
        }
        out->final_transfer_length =
            min_u32(in->data_transferred, in->data_requested);
    } else {
        out->final_transfer_length = 0u;
    }

    out->srb_status = AURORA_SRB_STATUS_SUCCESS;
}
