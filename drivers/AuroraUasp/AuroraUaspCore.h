/* SPDX-License-Identifier: MIT */
/*
 * AuroraUaspCore.h - Portable, clean-room USB-IF UAS (r1.0) protocol core.
 *
 * Zero WDK dependencies: compiles identically into the Windows ARM64
 * StorPort virtual miniport and into macOS/Linux host unit tests.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* USB Mass Storage / UAS descriptor constants (USB-IF UAS r1.0) */
#define AURORA_USB_DESC_CONFIGURATION          0x02u
#define AURORA_USB_DESC_INTERFACE              0x04u
#define AURORA_USB_DESC_ENDPOINT               0x05u
#define AURORA_USB_DESC_PIPE_USAGE             0x24u
#define AURORA_USB_DESC_SS_EP_COMPANION        0x30u

#define AURORA_USB_CLASS_MASS_STORAGE          0x08u
#define AURORA_USB_SUBCLASS_SCSI               0x06u
#define AURORA_USB_PROTOCOL_BOT                0x50u
#define AURORA_USB_PROTOCOL_UAS                0x62u

#define AURORA_USB_EP_TYPE_MASK                0x03u
#define AURORA_USB_EP_TYPE_BULK                0x02u
#define AURORA_USB_EP_DIR_IN                   0x80u

/* UAS Pipe Usage Descriptor bPipeID values */
#define AURORA_UAS_PIPE_ID_COMMAND             0x01u
#define AURORA_UAS_PIPE_ID_STATUS              0x02u
#define AURORA_UAS_PIPE_ID_DATA_IN             0x03u
#define AURORA_UAS_PIPE_ID_DATA_OUT            0x04u

/* UAS Information Unit (IU) IDs */
#define AURORA_UAS_IU_COMMAND                  0x01u
#define AURORA_UAS_IU_SENSE                    0x03u
#define AURORA_UAS_IU_RESPONSE                 0x04u
#define AURORA_UAS_IU_TASK_MANAGEMENT          0x05u
#define AURORA_UAS_IU_READ_READY               0x06u
#define AURORA_UAS_IU_WRITE_READY              0x07u

/* UAS Command IU task attributes (byte 4, bits 2:0) */
#define AURORA_UAS_TASK_ATTR_SIMPLE            0x00u
#define AURORA_UAS_TASK_ATTR_HEAD_OF_QUEUE     0x01u
#define AURORA_UAS_TASK_ATTR_ORDERED           0x02u
#define AURORA_UAS_TASK_ATTR_ACA               0x04u

/* UAS Task Management Function codes (byte 4 of TM IU) */
#define AURORA_UAS_TMF_ABORT_TASK              0x01u
#define AURORA_UAS_TMF_ABORT_TASK_SET          0x02u
#define AURORA_UAS_TMF_CLEAR_TASK_SET          0x04u
#define AURORA_UAS_TMF_LOGICAL_UNIT_RESET      0x08u
#define AURORA_UAS_TMF_IT_NEXUS_RESET          0x10u
#define AURORA_UAS_TMF_CLEAR_ACA               0x40u
#define AURORA_UAS_TMF_QUERY_TASK              0x80u
#define AURORA_UAS_TMF_QUERY_TASK_SET          0x81u
#define AURORA_UAS_TMF_QUERY_ASYNC_EVENT       0x82u

/* UAS Response IU Response Codes (byte 7 of Response IU) */
#define AURORA_UAS_RESP_TMF_COMPLETE           0x00u
#define AURORA_UAS_RESP_INVALID_IU             0x02u
#define AURORA_UAS_RESP_TMF_NOT_SUPPORTED      0x04u
#define AURORA_UAS_RESP_TMF_FAILED             0x05u
#define AURORA_UAS_RESP_TMF_SUCCEEDED          0x08u
#define AURORA_UAS_RESP_INCORRECT_LUN          0x09u
#define AURORA_UAS_RESP_OVERLAPPED_TAG         0x0Au

/* Wire sizing limits */
#define AURORA_UAS_CMD_IU_MIN_SIZE             32u
#define AURORA_UAS_CMD_IU_MAX_SIZE             64u
#define AURORA_UAS_MAX_CDB_LEN                 48u
#define AURORA_UAS_TM_IU_SIZE                  16u
#define AURORA_UAS_SENSE_IU_MIN_SIZE           16u
#define AURORA_UAS_RESPONSE_IU_SIZE            8u
#define AURORA_UAS_READY_IU_SIZE               4u
#define AURORA_UAS_STATUS_BUF_SIZE             512u

/*
 * Tag/stream allocation policy:
 *  - Tag 1 (Stream 1) is reserved exclusively for Task Management IUs so
 *    recovery can always issue ABORT / LUN RESET even when all I/O slots are
 *    busy.
 *  - Tags 2..stream_count (up to 32 streams => 31 concurrent SCSI commands)
 *    are used for SCSI Command IUs.
 *  - In non-stream mode (USB 2.0 High-Speed), 1 concurrent SCSI command uses
 *    Tag 2 (Stream 0) and Task Management uses Tag 1 (Stream 0).
 */
#define AURORA_UASP_MAX_STREAMS                32u
#define AURORA_UASP_TM_TAG                     1u
#define AURORA_UASP_FIRST_CMD_TAG              2u
#define AURORA_UASP_MAX_CMD_SLOTS              (AURORA_UASP_MAX_STREAMS - 1u)

/* SCSI status values mirrored for portable core */
#define AURORA_SCSI_STAT_GOOD                  0x00u
#define AURORA_SCSI_STAT_CHECK_CONDITION       0x02u
#define AURORA_SCSI_STAT_BUSY                  0x08u
#define AURORA_SCSI_STAT_QUEUE_FULL            0x28u

/* StorPort SRB status values mirrored for portable core */
#define AURORA_SRB_STATUS_SUCCESS              0x01u
#define AURORA_SRB_STATUS_ABORTED              0x02u
#define AURORA_SRB_STATUS_ERROR                0x04u
#define AURORA_SRB_STATUS_BUSY                 0x05u
#define AURORA_SRB_STATUS_INVALID_REQUEST      0x06u
#define AURORA_SRB_STATUS_NO_DEVICE            0x08u
#define AURORA_SRB_STATUS_SELECTION_TIMEOUT    0x0Au
#define AURORA_SRB_STATUS_DATA_OVERRUN         0x12u
#define AURORA_SRB_STATUS_AUTOSENSE_VALID      0x80u

typedef struct aurora_uasp_endpoint_info {
    uint8_t address;
    uint8_t pipe_id;
    uint16_t max_packet_size;
    uint32_t max_streams;
} aurora_uasp_endpoint_info;

typedef struct aurora_uasp_interface_info {
    uint8_t configuration_value;
    uint8_t interface_number;
    uint8_t alternate_setting;
    size_t interface_desc_offset;
    aurora_uasp_endpoint_info cmd_ep;
    aurora_uasp_endpoint_info status_ep;
    aurora_uasp_endpoint_info data_in_ep;
    aurora_uasp_endpoint_info data_out_ep;
    uint32_t device_max_streams;
} aurora_uasp_interface_info;

typedef struct aurora_uasp_status_iu {
    uint8_t iu_id;
    uint16_t tag;
    /* Valid when iu_id == AURORA_UAS_IU_SENSE */
    uint16_t status_qualifier;
    uint8_t scsi_status;
    uint16_t sense_length;
    const uint8_t *sense_data;
    /* Valid when iu_id == AURORA_UAS_IU_RESPONSE */
    uint8_t response_add_info[3];
    uint8_t response_code;
} aurora_uasp_status_iu;

typedef struct aurora_uasp_tag_pool {
    uint32_t slot_count;
    uint64_t in_use_mask;
} aurora_uasp_tag_pool;

typedef enum aurora_uasp_urb_outcome {
    AURORA_URB_NOT_SUBMITTED = 0,
    AURORA_URB_OK            = 1,
    AURORA_URB_CANCELLED     = 2,
    AURORA_URB_STALL         = 3,
    AURORA_URB_BABBLE        = 4,
    AURORA_URB_DEVICE_GONE   = 5,
    AURORA_URB_ERROR         = 6
} aurora_uasp_urb_outcome;

typedef struct aurora_uasp_completion_input {
    uint16_t expected_tag;
    bool has_data_phase;
    uint32_t data_requested;
    uint32_t data_transferred;
    aurora_uasp_urb_outcome cmd_outcome;
    aurora_uasp_urb_outcome status_outcome;
    aurora_uasp_urb_outcome data_outcome;
    bool status_iu_valid;
    aurora_uasp_status_iu status_iu;
    uint32_t srb_sense_buffer_len;
    bool autosense_disabled;
} aurora_uasp_completion_input;

typedef struct aurora_uasp_completion_result {
    uint8_t srb_status;
    uint8_t scsi_status;
    uint32_t final_transfer_length;
    uint32_t sense_copy_length;
    bool needs_data_pipe_reset;
    bool needs_status_pipe_reset;
    bool needs_cmd_pipe_reset;
    bool needs_port_reset;
} aurora_uasp_completion_result;

int aurora_uasp_parse_config_descriptor(
    const uint8_t *config_desc,
    size_t config_len,
    aurora_uasp_interface_info *out_info);

uint32_t aurora_uasp_negotiate_streams(
    uint32_t device_max_streams,
    uint32_t host_max_streams,
    uint32_t driver_max_streams);

void aurora_uasp_encode_sam_lun(uint8_t lun, uint8_t out_lun[8]);

int aurora_uasp_encode_command_iu(
    uint16_t tag,
    uint8_t task_attr,
    uint8_t lun,
    const uint8_t *cdb,
    size_t cdb_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len);

int aurora_uasp_encode_tm_iu(
    uint16_t tag,
    uint8_t tm_function,
    uint16_t managed_tag,
    uint8_t lun,
    uint8_t out_buf[AURORA_UAS_TM_IU_SIZE]);

int aurora_uasp_decode_status_iu(
    const uint8_t *buf,
    size_t len,
    aurora_uasp_status_iu *out_iu);

void aurora_uasp_tag_pool_init(
    aurora_uasp_tag_pool *pool,
    uint32_t stream_count);

bool aurora_uasp_tag_pool_alloc(
    aurora_uasp_tag_pool *pool,
    uint32_t *out_slot_index,
    uint16_t *out_tag);

bool aurora_uasp_tag_pool_free(
    aurora_uasp_tag_pool *pool,
    uint32_t slot_index);

uint32_t aurora_uasp_tag_pool_active_count(
    const aurora_uasp_tag_pool *pool);

void aurora_uasp_evaluate_completion(
    const aurora_uasp_completion_input *in,
    aurora_uasp_completion_result *out);

#ifdef __cplusplus
}
#endif
