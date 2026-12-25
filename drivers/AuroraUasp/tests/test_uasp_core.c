/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for AuroraUaspCore (descriptor parser, IU codec, tag pool,
 * and SRB completion evaluator), including the real RTL9210B-CG capture.
 */

#include "../AuroraUaspCore.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Real live capture from Realtek RTL9210B-CG (VID 0BDA, PID 9210) on J514s */
static const uint8_t kRtl9210bConfigDesc[] = {
    0x09, 0x02, 0x79, 0x00, 0x01, 0x01, 0x00, 0x80, 0x70,
    /* Interface 0 Alt 0: BOT (08/06/50) */
    0x09, 0x04, 0x00, 0x00, 0x02, 0x08, 0x06, 0x50, 0x00,
    0x07, 0x05, 0x81, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x0F, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x02, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x0F, 0x00, 0x00, 0x00,
    /* Interface 0 Alt 1: UAS (08/06/62), 32 streams on Data-In/Out/Status */
    0x09, 0x04, 0x00, 0x01, 0x04, 0x08, 0x06, 0x62, 0x00,
    0x07, 0x05, 0x81, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x0F, 0x05, 0x00, 0x00,
    0x04, 0x24, 0x03, 0x00,
    0x07, 0x05, 0x02, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x0F, 0x05, 0x00, 0x00,
    0x04, 0x24, 0x04, 0x00,
    0x07, 0x05, 0x83, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x0F, 0x05, 0x00, 0x00,
    0x04, 0x24, 0x02, 0x00,
    0x07, 0x05, 0x04, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x00, 0x00, 0x00, 0x00,
    0x04, 0x24, 0x01, 0x00
};

/* USB 2.0 High-Speed UAS descriptor (no SS companion descriptors => 0 streams) */
static const uint8_t kUsb2UasConfigDesc[] = {
    0x09, 0x02, 0x3E, 0x00, 0x01, 0x01, 0x00, 0x80, 0xFA,
    0x09, 0x04, 0x00, 0x01, 0x04, 0x08, 0x06, 0x62, 0x00,
    0x07, 0x05, 0x01, 0x02, 0x00, 0x02, 0x00, 0x04, 0x24, 0x01, 0x00,
    0x07, 0x05, 0x82, 0x02, 0x00, 0x02, 0x00, 0x04, 0x24, 0x02, 0x00,
    0x07, 0x05, 0x83, 0x02, 0x00, 0x02, 0x00, 0x04, 0x24, 0x03, 0x00,
    0x07, 0x05, 0x04, 0x02, 0x00, 0x02, 0x00, 0x04, 0x24, 0x04, 0x00
};

static void
test_parse_rtl9210b_descriptor(void)
{
    aurora_uasp_interface_info info;
    int rc = aurora_uasp_parse_config_descriptor(
        kRtl9210bConfigDesc, sizeof(kRtl9210bConfigDesc), &info);

    assert(rc == 0);
    assert(info.configuration_value == 1u);
    assert(info.interface_number == 0u);
    assert(info.alternate_setting == 1u);
    assert(info.interface_desc_offset == 44u);

    assert(info.cmd_ep.address == 0x04u);
    assert(info.cmd_ep.pipe_id == AURORA_UAS_PIPE_ID_COMMAND);
    assert(info.cmd_ep.max_packet_size == 1024u);
    assert(info.cmd_ep.max_streams == 0u);

    assert(info.status_ep.address == 0x83u);
    assert(info.status_ep.pipe_id == AURORA_UAS_PIPE_ID_STATUS);
    assert(info.status_ep.max_streams == 32u);

    assert(info.data_in_ep.address == 0x81u);
    assert(info.data_in_ep.pipe_id == AURORA_UAS_PIPE_ID_DATA_IN);
    assert(info.data_in_ep.max_streams == 32u);

    assert(info.data_out_ep.address == 0x02u);
    assert(info.data_out_ep.pipe_id == AURORA_UAS_PIPE_ID_DATA_OUT);
    assert(info.data_out_ep.max_streams == 32u);

    assert(info.device_max_streams == 32u);
    assert(aurora_uasp_negotiate_streams(info.device_max_streams, 64u, 32u) == 32u);
    assert(aurora_uasp_negotiate_streams(info.device_max_streams, 16u, 32u) == 16u);
    assert(aurora_uasp_negotiate_streams(info.device_max_streams, 1u, 32u) == 0u);
}

static void
test_parse_usb2_and_malformed(void)
{
    aurora_uasp_interface_info info;
    uint8_t bad_dir[sizeof(kUsb2UasConfigDesc)];

    assert(aurora_uasp_parse_config_descriptor(
               kUsb2UasConfigDesc, sizeof(kUsb2UasConfigDesc), &info) == 0);
    assert(info.device_max_streams == 0u);
    assert(info.cmd_ep.address == 0x01u);
    assert(info.status_ep.address == 0x82u);
    assert(info.data_in_ep.address == 0x83u);
    assert(info.data_out_ep.address == 0x04u);
    assert(aurora_uasp_negotiate_streams(info.device_max_streams, 32u, 32u) == 0u);

    /* Truncated descriptor fails closed */
    assert(aurora_uasp_parse_config_descriptor(
               kRtl9210bConfigDesc, 40u, &info) != 0);

    /* Wrong endpoint direction for Command pipe (IN instead of OUT) fails closed */
    memcpy(bad_dir, kUsb2UasConfigDesc, sizeof(bad_dir));
    bad_dir[20] = 0x81u;
    assert(aurora_uasp_parse_config_descriptor(bad_dir, sizeof(bad_dir), &info) != 0);
}

static void
test_command_and_tm_iu_encoding(void)
{
    uint8_t cdb6[6] = {0x12, 0x00, 0x00, 0x00, 0x24, 0x00};
    uint8_t cdb20[20];
    uint8_t iu[AURORA_UAS_CMD_IU_MAX_SIZE];
    uint8_t tm[AURORA_UAS_TM_IU_SIZE];
    size_t len = 0u;
    size_t i;

    assert(aurora_uasp_encode_command_iu(
               0x001Fu, AURORA_UAS_TASK_ATTR_SIMPLE, 0u,
               cdb6, sizeof(cdb6), iu, sizeof(iu), &len) == 0);
    assert(len == 32u);
    assert(iu[0] == 0x01u);
    assert(iu[2] == 0x00u && iu[3] == 0x1Fu);
    assert(iu[4] == 0x00u);
    assert(iu[6] == 0x00u);
    assert(iu[8] == 0x00u && iu[9] == 0x00u);
    assert(memcmp(&iu[16], cdb6, sizeof(cdb6)) == 0);
    assert(iu[22] == 0x00u && iu[31] == 0x00u);

    /* Extended >16-byte CDB (20 bytes => 4 extra bytes => 1 extra dword => byte 6 = 0x04) */
    for (i = 0; i < sizeof(cdb20); i++)
        cdb20[i] = (uint8_t)(0xA0u + i);
    assert(aurora_uasp_encode_command_iu(
               0x0102u, AURORA_UAS_TASK_ATTR_ORDERED, 3u,
               cdb20, sizeof(cdb20), iu, sizeof(iu), &len) == 0);
    assert(len == 36u);
    assert(iu[2] == 0x01u && iu[3] == 0x02u);
    assert(iu[4] == AURORA_UAS_TASK_ATTR_ORDERED);
    assert(iu[6] == 0x04u);
    assert(iu[8] == 0x00u && iu[9] == 0x03u);
    assert(memcmp(&iu[16], cdb20, sizeof(cdb20)) == 0);

    /* Invalid tag 0 or 0xFFFF rejected */
    assert(aurora_uasp_encode_command_iu(
               0u, 0u, 0u, cdb6, sizeof(cdb6), iu, sizeof(iu), &len) != 0);
    assert(aurora_uasp_encode_command_iu(
               0xFFFFu, 0u, 0u, cdb6, sizeof(cdb6), iu, sizeof(iu), &len) != 0);

    /* Task Management IU */
    assert(aurora_uasp_encode_tm_iu(
               AURORA_UASP_TM_TAG, AURORA_UAS_TMF_ABORT_TASK, 0x0007u, 2u, tm) == 0);
    assert(tm[0] == 0x05u);
    assert(tm[2] == 0x00u && tm[3] == 0x01u);
    assert(tm[4] == AURORA_UAS_TMF_ABORT_TASK);
    assert(tm[6] == 0x00u && tm[7] == 0x07u);
    assert(tm[8] == 0x00u && tm[9] == 0x02u);
}

static void
test_status_iu_decoding(void)
{
    uint8_t sense_buf[34] = {
        0x03, 0x00, 0x00, 0x05, /* Sense IU, tag 5 */
        0x00, 0x00,             /* Status qualifier */
        0x02,                   /* CHECK CONDITION */
        0, 0, 0, 0, 0, 0, 0,
        0x00, 0x12,             /* Sense length = 18 */
        0x70, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x0A,
        0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00,
        0x00, 0x00
    };
    uint8_t resp_buf[8] = {0x04, 0x00, 0x00, 0x01, 0, 0, 0, 0x08};
    uint8_t ready_buf[4] = {0x06, 0x00, 0x00, 0x02};
    aurora_uasp_status_iu iu;

    assert(aurora_uasp_decode_status_iu(sense_buf, sizeof(sense_buf), &iu) == 0);
    assert(iu.iu_id == AURORA_UAS_IU_SENSE);
    assert(iu.tag == 5u);
    assert(iu.scsi_status == AURORA_SCSI_STAT_CHECK_CONDITION);
    assert(iu.sense_length == 18u);
    assert(iu.sense_data != NULL && iu.sense_data[0] == 0x70u && iu.sense_data[12] == 0x20u);

    /* Oversized declared sense_length is clamped safely to received bytes */
    sense_buf[14] = 0x01u;
    sense_buf[15] = 0x00u;
    assert(aurora_uasp_decode_status_iu(sense_buf, sizeof(sense_buf), &iu) == 0);
    assert(iu.sense_length == 18u);

    assert(aurora_uasp_decode_status_iu(resp_buf, sizeof(resp_buf), &iu) == 0);
    assert(iu.iu_id == AURORA_UAS_IU_RESPONSE);
    assert(iu.tag == 1u);
    assert(iu.response_code == AURORA_UAS_RESP_TMF_SUCCEEDED);

    assert(aurora_uasp_decode_status_iu(ready_buf, sizeof(ready_buf), &iu) == 0);
    assert(iu.iu_id == AURORA_UAS_IU_READ_READY && iu.tag == 2u);
}

static void
test_tag_pool(void)
{
    aurora_uasp_tag_pool pool;
    uint32_t slot;
    uint16_t tag;
    uint32_t i;

    aurora_uasp_tag_pool_init(&pool, 32u);
    assert(pool.slot_count == 31u);
    for (i = 0u; i < 31u; i++) {
        assert(aurora_uasp_tag_pool_alloc(&pool, &slot, &tag));
        assert(slot == i);
        assert(tag == (uint16_t)(i + 2u));
    }
    assert(!aurora_uasp_tag_pool_alloc(&pool, &slot, &tag));
    assert(aurora_uasp_tag_pool_active_count(&pool) == 31u);

    assert(aurora_uasp_tag_pool_free(&pool, 5u));
    assert(!aurora_uasp_tag_pool_free(&pool, 5u));
    assert(aurora_uasp_tag_pool_alloc(&pool, &slot, &tag));
    assert(slot == 5u && tag == 7u);

    /* Non-stream mode => 1 slot using Tag 2 */
    aurora_uasp_tag_pool_init(&pool, 0u);
    assert(pool.slot_count == 1u);
    assert(aurora_uasp_tag_pool_alloc(&pool, &slot, &tag));
    assert(slot == 0u && tag == 2u);
    assert(!aurora_uasp_tag_pool_alloc(&pool, &slot, &tag));
}

static void
test_completion_evaluation(void)
{
    aurora_uasp_completion_input in;
    aurora_uasp_completion_result out;

    /* 1. Clean 4 KiB read success */
    memset(&in, 0, sizeof(in));
    in.expected_tag = 2u;
    in.has_data_phase = true;
    in.data_requested = 4096u;
    in.data_transferred = 4096u;
    in.cmd_outcome = AURORA_URB_OK;
    in.status_outcome = AURORA_URB_OK;
    in.data_outcome = AURORA_URB_OK;
    in.status_iu_valid = true;
    in.status_iu.iu_id = AURORA_UAS_IU_SENSE;
    in.status_iu.tag = 2u;
    in.status_iu.scsi_status = AURORA_SCSI_STAT_GOOD;
    aurora_uasp_evaluate_completion(&in, &out);
    assert(out.srb_status == AURORA_SRB_STATUS_SUCCESS);
    assert(out.scsi_status == AURORA_SCSI_STAT_GOOD);
    assert(out.final_transfer_length == 4096u);
    assert(!out.needs_port_reset);

    /* 2. CHECK CONDITION where bridge stalled Data pipe (RTL9210B quirk) */
    in.data_outcome = AURORA_URB_STALL;
    in.data_transferred = 0u;
    in.status_iu.scsi_status = AURORA_SCSI_STAT_CHECK_CONDITION;
    in.status_iu.sense_length = 18u;
    in.srb_sense_buffer_len = 20u;
    aurora_uasp_evaluate_completion(&in, &out);
    assert(out.srb_status == (AURORA_SRB_STATUS_ERROR | AURORA_SRB_STATUS_AUTOSENSE_VALID));
    assert(out.scsi_status == AURORA_SCSI_STAT_CHECK_CONDITION);
    assert(out.sense_copy_length == 18u);
    assert(out.needs_data_pipe_reset);
    assert(!out.needs_port_reset);

    /* 3. Surprise removal */
    in.status_outcome = AURORA_URB_DEVICE_GONE;
    aurora_uasp_evaluate_completion(&in, &out);
    assert(out.srb_status == AURORA_SRB_STATUS_NO_DEVICE);

    /* 4. TASK SET FULL => SRB_STATUS_BUSY */
    in.status_outcome = AURORA_URB_OK;
    in.data_outcome = AURORA_URB_CANCELLED;
    in.status_iu.scsi_status = AURORA_SCSI_STAT_QUEUE_FULL;
    aurora_uasp_evaluate_completion(&in, &out);
    assert(out.srb_status == AURORA_SRB_STATUS_BUSY);
    assert(out.scsi_status == AURORA_SCSI_STAT_QUEUE_FULL);
}

int
main(void)
{
    test_parse_rtl9210b_descriptor();
    test_parse_usb2_and_malformed();
    test_command_and_tm_iu_encoding();
    test_status_iu_decoding();
    test_tag_pool();
    test_completion_evaluation();
    printf("AuroraUaspCore host unit tests: ALL PASSED\n");
    return 0;
}
