/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeCore.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-nvme: FAIL: %s\n", what);
        exit(1);
    }
}

/* ------------------------------------------------------------------ */
/* Struct sizes and offsets -- compile-time asserts live in the header;
 * these are the same facts re-checked at runtime via sizeof/offsetof. */
/* ------------------------------------------------------------------ */

static void test_sqe_layout(void)
{
    check(sizeof(struct ntasi_ans_sqe) == 64, "sizeof(sqe) == 64");
    check(offsetof(struct ntasi_ans_sqe, opcode) == 0x00, "sqe.opcode @ 0x00");
    check(offsetof(struct ntasi_ans_sqe, flags) == 0x01, "sqe.flags @ 0x01");
    check(offsetof(struct ntasi_ans_sqe, tag) == 0x02, "sqe.tag @ 0x02");
    check(offsetof(struct ntasi_ans_sqe, rsvd) == 0x03, "sqe.rsvd @ 0x03");
    check(offsetof(struct ntasi_ans_sqe, nsid) == 0x04, "sqe.nsid @ 0x04");
    check(offsetof(struct ntasi_ans_sqe, cdw2) == 0x08, "sqe.cdw2 @ 0x08");
    check(offsetof(struct ntasi_ans_sqe, cdw3) == 0x0c, "sqe.cdw3 @ 0x0c");
    check(offsetof(struct ntasi_ans_sqe, metadata) == 0x10, "sqe.metadata @ 0x10");
    check(offsetof(struct ntasi_ans_sqe, prp1) == 0x18, "sqe.prp1 @ 0x18");
    check(offsetof(struct ntasi_ans_sqe, prp2) == 0x20, "sqe.prp2 @ 0x20");
    check(offsetof(struct ntasi_ans_sqe, cdw10) == 0x28, "sqe.cdw10 @ 0x28");
    check(offsetof(struct ntasi_ans_sqe, cdw11) == 0x2c, "sqe.cdw11 @ 0x2c");
    check(offsetof(struct ntasi_ans_sqe, cdw12) == 0x30, "sqe.cdw12 @ 0x30");
    check(offsetof(struct ntasi_ans_sqe, cdw13) == 0x34, "sqe.cdw13 @ 0x34");
    check(offsetof(struct ntasi_ans_sqe, cdw14) == 0x38, "sqe.cdw14 @ 0x38");
    check(offsetof(struct ntasi_ans_sqe, cdw15) == 0x3c, "sqe.cdw15 @ 0x3c");
}

static void test_cqe_layout(void)
{
    check(sizeof(struct ntasi_ans_cqe) == 16, "sizeof(cqe) == 16");
    check(offsetof(struct ntasi_ans_cqe, result) == 0x00, "cqe.result @ 0x00");
    check(offsetof(struct ntasi_ans_cqe, rsvd) == 0x08, "cqe.rsvd @ 0x08");
    check(offsetof(struct ntasi_ans_cqe, tag) == 0x0c, "cqe.tag @ 0x0c");
    check(offsetof(struct ntasi_ans_cqe, status) == 0x0e, "cqe.status @ 0x0e");
}

static void test_tcb_layout(void)
{
    check(sizeof(struct ntasi_ans_tcb) == 128, "sizeof(tcb) == 128");
    check(offsetof(struct ntasi_ans_tcb, opcode) == 0x00, "tcb.opcode @ 0x00");
    check(offsetof(struct ntasi_ans_tcb, dma_flags) == 0x01, "tcb.dma_flags @ 0x01");
    check(offsetof(struct ntasi_ans_tcb, command_id) == 0x02, "tcb.command_id @ 0x02");
    check(offsetof(struct ntasi_ans_tcb, _unk0) == 0x03, "tcb._unk0 @ 0x03");
    check(offsetof(struct ntasi_ans_tcb, length) == 0x04, "tcb.length @ 0x04");
    check(offsetof(struct ntasi_ans_tcb, _unk1) == 0x06, "tcb._unk1 @ 0x06");
    check(offsetof(struct ntasi_ans_tcb, prp1) == 0x18, "tcb.prp1 @ 0x18");
    check(offsetof(struct ntasi_ans_tcb, prp2) == 0x20, "tcb.prp2 @ 0x20");
    check(offsetof(struct ntasi_ans_tcb, _unk2) == 0x28, "tcb._unk2 @ 0x28");
    check(offsetof(struct ntasi_ans_tcb, aes_iv) == 0x38, "tcb.aes_iv @ 0x38");
    check(offsetof(struct ntasi_ans_tcb, _aes_unk) == 0x40, "tcb._aes_unk @ 0x40");
}

/* ------------------------------------------------------------------ */
/* Register offsets golden table (nvme.c:18-56, spec section 2)        */
/* ------------------------------------------------------------------ */

static void test_register_offsets_golden_table(void)
{
    check(NTASI_ANS_REG_CC == 0x14u, "REG_CC");
    check(NTASI_ANS_REG_CSTS == 0x1cu, "REG_CSTS");
    check(NTASI_ANS_REG_AQA == 0x24u, "REG_AQA");
    check(NTASI_ANS_REG_ASQ == 0x28u, "REG_ASQ");
    check(NTASI_ANS_REG_ACQ == 0x30u, "REG_ACQ");
    check(NTASI_ANS_REG_DB_ASQ == 0x1000u, "REG_DB_ASQ");
    check(NTASI_ANS_REG_DB_ACQ == 0x1004u, "REG_DB_ACQ");
    check(NTASI_ANS_REG_DB_IOSQ == 0x1008u, "REG_DB_IOSQ");
    check(NTASI_ANS_REG_DB_IOCQ == 0x100cu, "REG_DB_IOCQ");
    check(NTASI_ANS_REG_BOOT_STATUS == 0x1300u, "REG_BOOT_STATUS");
    check(NTASI_ANS_BOOT_STATUS_OK == 0xde71ce55u, "BOOT_STATUS_OK");
    check(NTASI_ANS_REG_MAX_PEND_CMDS == 0x1210u, "REG_MAX_PEND_CMDS");
    check(NTASI_ANS_REG_UNKNOWN_CTRL == 0x24008u, "REG_UNKNOWN_CTRL");
    check(NTASI_ANS_UNKCTRL_PRP_NULL_CHECK == (1u << 11), "UNKCTRL_PRP_NULL_CHECK");
    check(NTASI_ANS_REG_LINEAR_SQ_CTRL == 0x24908u, "REG_LINEAR_SQ_CTRL");
    check(NTASI_ANS_LINEAR_SQ_EN == 1u, "LINEAR_SQ_EN");
    check(NTASI_ANS_REG_DB_LINEAR_ASQ == 0x2490cu, "REG_DB_LINEAR_ASQ");
    check(NTASI_ANS_REG_DB_LINEAR_IOSQ == 0x24910u, "REG_DB_LINEAR_IOSQ");
    check(NTASI_ANS_REG_NVMMU_NUM == 0x28100u, "REG_NVMMU_NUM");
    check(NTASI_ANS_REG_NVMMU_ASQ_BASE == 0x28108u, "REG_NVMMU_ASQ_BASE");
    check(NTASI_ANS_REG_NVMMU_IOSQ_BASE == 0x28110u, "REG_NVMMU_IOSQ_BASE");
    check(NTASI_ANS_REG_NVMMU_TCB_INVAL == 0x28118u, "REG_NVMMU_TCB_INVAL");
    check(NTASI_ANS_REG_NVMMU_TCB_STAT == 0x28120u, "REG_NVMMU_TCB_STAT");

    check(NTASI_ANS_CC_EN == 1u, "CC_EN");
    check(NTASI_ANS_CC_IOSQES_64 == UINT32_C(0x00060000),
          "CC IOSQES encodes 64-byte SQEs");
    check(NTASI_ANS_CC_IOCQES_16 == UINT32_C(0x00400000),
          "CC IOCQES encodes 16-byte CQEs");
    check(NTASI_ANS_CSTS_RDY == 1u, "CSTS_RDY");
    check(NTASI_ANS_CC_SHN_NORMAL == 1u && NTASI_ANS_CC_SHN_ABRUPT == 2u, "CC_SHN values");
    check(NTASI_ANS_CSTS_SHST_BUSY == 1u && NTASI_ANS_CSTS_SHST_DONE == 2u, "CSTS_SHST values");

    check(NTASI_ANS_ADMIN_CMD_DELETE_SQ == 0x00u, "ADMIN_CMD_DELETE_SQ");
    check(NTASI_ANS_ADMIN_CMD_CREATE_SQ == 0x01u, "ADMIN_CMD_CREATE_SQ");
    check(NTASI_ANS_ADMIN_CMD_DELETE_CQ == 0x04u, "ADMIN_CMD_DELETE_CQ");
    check(NTASI_ANS_ADMIN_CMD_CREATE_CQ == 0x05u, "ADMIN_CMD_CREATE_CQ");
    check(NTASI_ANS_QUEUE_CONTIGUOUS == 1u, "QUEUE_CONTIGUOUS");
    check(NTASI_ANS_QUEUE_CQ_IRQ_ENABLED == 2u, "QUEUE_CQ_IRQ_ENABLED");
    check(NTASI_ANS_CMD_FLUSH == 0x00u, "CMD_FLUSH");
    check(NTASI_ANS_CMD_WRITE == 0x01u, "CMD_WRITE");
    check(NTASI_ANS_CMD_READ == 0x02u, "CMD_READ");
    check(NTASI_ANS_TCB_DMA_FROM_DEVICE == 1u, "TCB_DMA_FROM_DEVICE");
    check(NTASI_ANS_TCB_DMA_TO_DEVICE == 2u, "TCB_DMA_TO_DEVICE");

    check(NTASI_ANS_QUEUE_SLOTS == 64u, "QUEUE_SLOTS");
    check(NTASI_ANS_QUEUE_ALIGN == 16384u, "QUEUE_ALIGN");
    check(NTASI_ANS_DATA_ALIGN == 4096u, "DATA_ALIGN");
}

/* ------------------------------------------------------------------ */
/* Register-value arithmetic (nvme.c:353-355, 366)                     */
/* ------------------------------------------------------------------ */

static void test_register_math(void)
{
    check(ntasi_ans_aqa(64) == 0x003F003Fu, "aqa(64) == 0x003F003F");
    check(ntasi_ans_max_pend_cmds(64) == 0x00400040u, "max_pend_cmds(64) == 0x00400040");
    check(ntasi_ans_nvmmu_num(64) == 0x3Fu, "nvmmu_num(64) == 0x3F");
    check(ntasi_ans_cc_config() == UINT32_C(0x00460000),
          "standard controller configuration");

    /* n = 1: queue depth of one -> all-zero register value. */
    check(ntasi_ans_aqa(1) == 0x00000000u, "aqa(1) == 0");
    check(ntasi_ans_nvmmu_num(1) == 0u, "nvmmu_num(1) == 0");

    check(ntasi_ans_sq_bytes(64) == 4096, "sq_bytes(64) == 4096");
    check(ntasi_ans_cq_bytes(64) == 1024, "cq_bytes(64) == 1024");
    check(ntasi_ans_tcb_bytes(64) == 8192, "tcb_bytes(64) == 8192");
    check(ntasi_ans_hw_t8015.submission_mode ==
              NTASI_ANS_SUBMISSION_CONVENTIONAL &&
              ntasi_ans_hw_t8015.max_queue_depth == 16 &&
              ntasi_ans_hw_t8015.admin_queue_depth == 16 &&
              ntasi_ans_hw_t8015.io_command_stride == 128,
          "T8015 conventional queue contract");
    check(ntasi_ans_hw_t8103.submission_mode ==
              NTASI_ANS_SUBMISSION_LINEAR_NVMMU &&
              ntasi_ans_hw_t8103.max_queue_depth == 64 &&
              ntasi_ans_hw_t8103.admin_queue_depth == 2 &&
              ntasi_ans_hw_t8103.io_command_stride == 64,
          "T8103/ANS2/ANS3 linear queue contract");
    check(ntasi_ans_command_bytes(&ntasi_ans_hw_t8015, true, 16) == 1024,
          "T8015 admin SQ allocation size");
    check(ntasi_ans_command_bytes(&ntasi_ans_hw_t8015, false, 16) == 2048,
          "T8015 I/O SQ allocation includes 128-byte stride");
    check(ntasi_ans_command_bytes(&ntasi_ans_hw_t8103, false, 64) == 4096,
          "T8103 I/O SQ allocation size");
}

static void test_doorbell_offsets(void)
{
    check(ntasi_ans_sq_db_off(true) == 0x2490Cu, "sq_db_off(admin) == 0x2490C");
    check(ntasi_ans_sq_db_off(false) == 0x24910u, "sq_db_off(io) == 0x24910");
    check(ntasi_ans_conventional_sq_db_off(true) == 0x1000u,
          "conventional_sq_db_off(admin) == 0x1000");
    check(ntasi_ans_conventional_sq_db_off(false) == 0x1008u,
          "conventional_sq_db_off(io) == 0x1008");
    check(ntasi_ans_cq_db_off(true) == 0x1004u, "cq_db_off(admin) == 0x1004");
    check(ntasi_ans_cq_db_off(false) == 0x100Cu, "cq_db_off(io) == 0x100C");

    /* DSTRD=0 cross-check: 0x1000 + (2*qid+1)*4 (spec section 2.1 INFERENCE). */
    check((uint32_t)(0x1000u + (2u * 0u + 1u) * 4u) == ntasi_ans_cq_db_off(true),
          "DSTRD=0 formula reproduces admin CQ doorbell");
    check((uint32_t)(0x1000u + (2u * 1u + 1u) * 4u) == ntasi_ans_cq_db_off(false),
          "DSTRD=0 formula reproduces IO CQ doorbell");
}

/* ------------------------------------------------------------------ */
/* Command builders (nvme.c:373-396, 482-494, 522-525, 541-549)        */
/* ------------------------------------------------------------------ */

static void test_cmd_create_iocq(void)
{
    struct ntasi_ans_sqe c;
    uint64_t prp1 = 0x1122334455660000ull;

    ntasi_ans_cmd_create_iocq(&c, 1, 64, prp1);
    check(c.opcode == NTASI_ANS_ADMIN_CMD_CREATE_CQ, "create_iocq opcode == 0x05");
    check(c.prp1 == prp1, "create_iocq prp1");
    check(c.cdw10 == 0x003F0001u, "create_iocq cdw10 == 0x003F0001");
    check(c.cdw11 == 0x00000003u, "create_iocq cdw11 == 0x00000003");
    check(c.cdw12 == 0 && c.cdw13 == 0 && c.nsid == 0, "create_iocq other fields zero");
}

static void test_cmd_create_iosq(void)
{
    struct ntasi_ans_sqe c;
    uint64_t prp1 = 0xaabbccddeeff0000ull;

    ntasi_ans_cmd_create_iosq(&c, 1, 1, 64, prp1);
    check(c.opcode == NTASI_ANS_ADMIN_CMD_CREATE_SQ, "create_iosq opcode == 0x01");
    check(c.prp1 == prp1, "create_iosq prp1");
    check(c.cdw10 == 0x003F0001u, "create_iosq cdw10 == 0x003F0001");
    check(c.cdw11 == 0x00010001u, "create_iosq cdw11 == 0x00010001");
}

static void test_cmd_delete_q(void)
{
    struct ntasi_ans_sqe c;

    ntasi_ans_cmd_delete_q(&c, NTASI_ANS_ADMIN_CMD_DELETE_SQ, 1);
    check(c.opcode == 0x00u, "delete_sq opcode");
    check(c.cdw10 == 1u, "delete_sq cdw10 == 1");

    ntasi_ans_cmd_delete_q(&c, NTASI_ANS_ADMIN_CMD_DELETE_CQ, 1);
    check(c.opcode == 0x04u, "delete_cq opcode");
    check(c.cdw10 == 1u, "delete_cq cdw10 == 1");
}

static void test_cmd_flush(void)
{
    struct ntasi_ans_sqe c;

    ntasi_ans_cmd_flush(&c, 5);
    check(c.opcode == NTASI_ANS_CMD_FLUSH, "flush opcode == 0");
    check(c.nsid == 5u, "flush nsid == 5");
    check(c.prp1 == 0 && c.prp2 == 0 && c.cdw10 == 0 && c.cdw12 == 0, "flush other words zero");
}

static void test_cmd_rw(void)
{
    struct ntasi_ans_sqe c;
    uint64_t prp1 = 0x2000ull;

    ntasi_ans_cmd_rw(&c, NTASI_ANS_CMD_READ, 1, 0x123456789ull, 1, prp1, 0);
    check(c.opcode == NTASI_ANS_CMD_READ, "rw opcode == 2");
    check(c.nsid == 1u, "rw nsid == 1");
    check(c.cdw10 == 0x23456789u, "rw cdw10 == 0x23456789");
    check(c.cdw11 == 0x1u, "rw cdw11 == 0x1");
    check(c.cdw12 == 1u, "rw cdw12 == 1");
    check(c.prp1 == prp1, "rw prp1");
    check(c.prp2 == 0, "rw prp2 == 0");
}

/* ------------------------------------------------------------------ */
/* TCB fill from a command (nvme.c:222-228)                            */
/* ------------------------------------------------------------------ */

static void test_tcb_fill(void)
{
    struct ntasi_ans_sqe c;
    struct ntasi_ans_tcb tcb;
    uint64_t prp1 = 0x2000ull;

    ntasi_ans_cmd_rw(&c, NTASI_ANS_CMD_READ, 1, 0x123456789ull, 1, prp1, 0);
    c.tag = 7;

    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_FROM_DEVICE);
    check(tcb.opcode == NTASI_ANS_CMD_READ, "tcb.opcode == 0x02");
    check(tcb.dma_flags == NTASI_ANS_TCB_DMA_FROM_DEVICE, "read TCB is device-to-host");
    check(tcb.command_id == 7u, "tcb.command_id == 7");
    check(tcb.length == 1u, "tcb.length == low 16 bits of cdw12");
    check(tcb.prp1 == prp1, "tcb.prp1 == sqe.prp1");
    check(tcb.prp2 == 0, "tcb.prp2 == sqe.prp2 == 0");
    check(tcb._unk0 == 0, "tcb._unk0 zero");
    for (size_t i = 0; i < sizeof(tcb._unk1); i++)
        check(tcb._unk1[i] == 0, "tcb._unk1 zero");
    for (size_t i = 0; i < sizeof(tcb._unk2); i++)
        check(tcb._unk2[i] == 0, "tcb._unk2 zero");
    for (size_t i = 0; i < sizeof(tcb.aes_iv); i++)
        check(tcb.aes_iv[i] == 0, "tcb.aes_iv zero");
    for (size_t i = 0; i < sizeof(tcb._aes_unk); i++)
        check(tcb._aes_unk[i] == 0, "tcb._aes_unk zero");

    c.cdw12 = 0x1234abcd;
    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_TO_DEVICE);
    check(tcb.dma_flags == NTASI_ANS_TCB_DMA_TO_DEVICE, "write TCB is host-to-device");
    check(tcb.length == 0xabcdu, "TCB length is the wire-format u16");
}

static void test_tcb_fill_no_data_command_has_no_direction(void)
{
    struct ntasi_ans_sqe c;
    struct ntasi_ans_tcb tcb;

    ntasi_ans_cmd_flush(&c, 1);
    c.tag = 3;
    check(c.prp1 == 0, "flush carries no data pointer");
    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_FROM_DEVICE);
    check(tcb.dma_flags == 0,
          "PRP1 == 0 suppresses FROM_DEVICE on a no-data command");
    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_TO_DEVICE);
    check(tcb.dma_flags == 0,
          "PRP1 == 0 suppresses TO_DEVICE on a no-data command");

    ntasi_ans_cmd_rw(&c, NTASI_ANS_CMD_WRITE, 1, 0, 0, 0x3000ull, 0);
    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_TO_DEVICE);
    check(tcb.dma_flags == NTASI_ANS_TCB_DMA_TO_DEVICE,
          "a command with a PRP retains its DMA direction");
}

static void test_secure_bar_hardware_contract(void)
{
    check(ntasi_ans_hw_secure_bar.submission_mode ==
              NTASI_ANS_SUBMISSION_LINEAR_NVMMU,
          "secure-BAR hardware is linear-NVMMU");
    check(!ntasi_ans_hw_secure_bar.linear_sq_ctrl_present &&
              !ntasi_ans_hw_secure_bar.prp_null_check_ctrl_present &&
              !ntasi_ans_hw_secure_bar.max_pend_cmds_ctrl_present,
          "secure-BAR hardware never touches deleted ANS2 controls");
    check(ntasi_ans_hw_secure_bar.secure_io_queue_registers,
          "secure-BAR hardware programs the queue-admission window");
    check(NTASI_ANS_REG_SECURE_IOQA == NTASI_ANS_REG_MAX_PEND_CMDS,
          "secure IOQA deliberately reuses the legacy register offset");
    check(ntasi_ans_hw_t8103.linear_sq_ctrl_present &&
              ntasi_ans_hw_t8103.prp_null_check_ctrl_present &&
              ntasi_ans_hw_t8103.max_pend_cmds_ctrl_present &&
              !ntasi_ans_hw_t8103.secure_io_queue_registers,
          "older ANS2 hardware keeps its existing register contract");
}

/* ------------------------------------------------------------------ */
/* CQ head/phase consumer state machine (nvme.c:153-154, 242-268, 282)  */
/* ------------------------------------------------------------------ */

static void test_cqe_ready_and_code(void)
{
    check(ntasi_ans_cqe_ready(0x0000, 1) == false, "cqe_ready(0x0000, phase=1) == false");
    check(ntasi_ans_cqe_ready(0x0001, 1) == true, "cqe_ready(0x0001, phase=1) == true");
    check(ntasi_ans_cqe_ready(0x0000, 0) == true, "cqe_ready(0x0000, phase=0) == true");
    check(ntasi_ans_cqe_ready(0x0001, 0) == false, "cqe_ready(0x0001, phase=0) == false");

    check(ntasi_ans_cqe_code(0x0001) == 0u, "cqe_code(0x0001) == 0 (success)");
    check(ntasi_ans_cqe_code(0x0003) == 1u, "cqe_code(0x0003) == 1 (failure)");
}

static void test_cq_state_init(void)
{
    struct ntasi_ans_cq_state st = NTASI_ANS_CQ_STATE_INIT;

    check(st.head == 0, "init head == 0");
    check(st.phase == 1, "init phase == 1");
}

static void test_cq_advance(void)
{
    struct ntasi_ans_cq_state st;

    /* No wrap: 62 -> 63, phase unchanged. */
    st.head = 62;
    st.phase = 1;
    ntasi_ans_cq_advance(&st, NTASI_ANS_QUEUE_SLOTS);
    check(st.head == 63 && st.phase == 1, "advance 62,1 -> 63,1");

    /* Wrap at the end of a depth-64 queue: 63 -> 0, phase flips 1 -> 0. */
    st.head = 63;
    st.phase = 1;
    ntasi_ans_cq_advance(&st, NTASI_ANS_QUEUE_SLOTS);
    check(st.head == 0 && st.phase == 0, "advance 63,1 -> 0,0");

    /* Second wrap flips phase back: 63 -> 0, phase flips 0 -> 1. */
    st.head = 63;
    st.phase = 0;
    ntasi_ans_cq_advance(&st, NTASI_ANS_QUEUE_SLOTS);
    check(st.head == 0 && st.phase == 1, "advance 63,0 -> 0,1");
}

/* ------------------------------------------------------------------ */
/* ps_ans2 PMGR reset transaction                                     */
/* ------------------------------------------------------------------ */

struct pmgr_model {
    uint32_t value;
    uint32_t unrelated;
    unsigned writes;
    unsigned stalls;
    unsigned reset_edges;
    int drop_write;
    int sticky_nvmmu;
};

static uint32_t pmgr_read(void *opaque)
{
    return ((struct pmgr_model *)opaque)->value;
}

static void pmgr_write(void *opaque, uint32_t value)
{
    struct pmgr_model *model = opaque;
    uint32_t old = model->value;

    model->writes++;
    if (model->drop_write == (int)model->writes)
        return;
    model->value = value;
    if ((old & NTASI_ANS_PMGR_RESET) == 0 &&
        (value & NTASI_ANS_PMGR_RESET) != 0) {
        model->reset_edges++;
        model->sticky_nvmmu = 0;
    }
}

static void pmgr_stall(void *opaque, uint32_t usec)
{
    struct pmgr_model *model = opaque;
    model->stalls += usec;
}

static void test_pmgr_rmw_values(void)
{
    const uint32_t unrelated = UINT32_C(0x4528a00f) &
        ~(NTASI_ANS_PMGR_RESET | NTASI_ANS_PMGR_PS_RESET |
          NTASI_ANS_PMGR_DEV_DISABLE |
          NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_ACTUAL_MASK);
    uint32_t value = unrelated | NTASI_ANS_PMGR_FLAGS |
                     NTASI_ANS_PMGR_ACTUAL_ACTIVE;

    value = ntasi_ans_pmgr_disable_value(value);
    check((value & unrelated) == unrelated, "PMGR disable preserves unrelated bits");
    check((value & NTASI_ANS_PMGR_FLAGS) == 0, "PMGR disable clears FLAGS");
    check((value & NTASI_ANS_PMGR_DEV_DISABLE) != 0, "PMGR disable sets bit 10");

    value = ntasi_ans_pmgr_assert_value(value);
    check((value & unrelated) == unrelated, "PMGR assert preserves unrelated bits");
    check((value & NTASI_ANS_PMGR_RESET) != 0, "PMGR assert sets bit 31");

    value = ntasi_ans_pmgr_deassert_value(value);
    check((value & unrelated) == unrelated, "PMGR deassert preserves unrelated bits");
    check((value & NTASI_ANS_PMGR_RESET) == 0, "PMGR deassert clears bit 31");
    check((value & NTASI_ANS_PMGR_DEV_DISABLE) != 0,
          "PMGR deassert keeps device disabled");

    value = ntasi_ans_pmgr_enable_value(value);
    check((value & unrelated) == unrelated, "PMGR enable preserves unrelated bits");
    check((value & (NTASI_ANS_PMGR_RESET | NTASI_ANS_PMGR_DEV_DISABLE |
                    NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR enable clears reset, disable, and FLAGS");
}

static void test_pmgr_power_on_clears_stale_control(void)
{
    const uint32_t unrelated = UINT32_C(0x004a0000);
    const uint32_t stale = unrelated | NTASI_ANS_PMGR_ACTUAL_ACTIVE |
        NTASI_ANS_PMGR_AUTO_ENABLE | NTASI_ANS_PMGR_PS_RESET |
        NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_FLAGS;
    uint32_t value = ntasi_ans_pmgr_power_on_value(stale);

    check((value & unrelated) == unrelated,
          "PMGR power-on preserves unrelated state");
    check((value & (NTASI_ANS_PMGR_DEV_DISABLE |
                    NTASI_ANS_PMGR_PS_RESET |
                    NTASI_ANS_PMGR_AUTO_ENABLE |
                    NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR power-on clears stale disable/reset/auto/flags");
    check((value & NTASI_ANS_PMGR_TARGET_MASK) ==
              NTASI_ANS_PMGR_TARGET_ACTIVE,
          "PMGR power-on targets ACTIVE");
}

static void test_pmgr_power_on_contract(void)
{
    static const struct ntasi_ans_pmgr_reset_ops ops = {
        pmgr_read, pmgr_write, pmgr_stall,
    };
    const uint32_t controls = NTASI_ANS_PMGR_AUTO_ENABLE |
        NTASI_ANS_PMGR_PS_RESET | NTASI_ANS_PMGR_DEV_DISABLE |
        NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_TARGET_MASK;
    const uint32_t unrelated = UINT32_C(0x4528a000) & ~controls;
    uint32_t current = unrelated | NTASI_ANS_PMGR_ACTUAL_ACTIVE |
        NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_PS_RESET |
        NTASI_ANS_PMGR_RESET |
        NTASI_ANS_PMGR_AUTO_ENABLE | NTASI_ANS_PMGR_FLAGS | 3u;
    uint32_t programmed = ntasi_ans_pmgr_power_on_value(current);
    struct pmgr_model model = {.value = current};

    check((programmed & unrelated) == unrelated,
          "PMGR power-on preserves unrelated bits");
    check((programmed & (NTASI_ANS_PMGR_AUTO_ENABLE |
                         NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR power-on clears auto/flags");
    check((programmed & (NTASI_ANS_PMGR_DEV_DISABLE |
                         NTASI_ANS_PMGR_PS_RESET)) == 0,
          "PMGR power-on clears stale domain disable/reset bits");
    check((programmed & NTASI_ANS_PMGR_RESET) != 0,
          "PMGR power-on preserves unrelated reset-controller bit");
    check((programmed & NTASI_ANS_PMGR_TARGET_MASK) ==
              NTASI_ANS_PMGR_TARGET_ACTIVE,
          "PMGR power-on requests target state 0xf");
    check(ntasi_ans_pmgr_power_on(&ops, &model, 3) ==
              NTASI_ANS_PMGR_POWER_OK,
          "already-active PMGR domain powers on");
    check(model.writes == 2,
          "PMGR power-on writes target then AUTO_ENABLE");
    check((model.value & NTASI_ANS_PMGR_AUTO_ENABLE) != 0,
          "PMGR power-on enables automatic management after ACTUAL=0xf");

    model = (struct pmgr_model){.value = unrelated};
    check(ntasi_ans_pmgr_power_on(&ops, &model, 3) ==
              NTASI_ANS_PMGR_POWER_ERR_TIMEOUT,
          "PMGR inactive ACTUAL state times out bounded");
    check(model.writes == 1 && model.stalls == 3,
          "PMGR timeout never writes AUTO_ENABLE and stalls exactly limit");
    check((model.value & NTASI_ANS_PMGR_AUTO_ENABLE) == 0,
          "PMGR timeout leaves AUTO_ENABLE clear");
}

static void run_pmgr_cycle(struct pmgr_model *model)
{
    static const struct ntasi_ans_pmgr_reset_ops ops = {
        pmgr_read, pmgr_write, pmgr_stall,
    };

    check(ntasi_ans_pmgr_reset_assert(&ops, model, 4) ==
              NTASI_ANS_PMGR_RESET_OK,
          "PMGR reset assert succeeds");
    check(model->writes == 2, "PMGR assert uses disable then reset writes");
    check((model->value & (NTASI_ANS_PMGR_DEV_DISABLE |
                           NTASI_ANS_PMGR_RESET)) ==
              (NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_RESET),
          "PMGR remains held in reset before driver initialization");
    check(ntasi_ans_pmgr_reset_deassert(&ops, model, 4) ==
              NTASI_ANS_PMGR_RESET_OK,
          "PMGR reset deassert succeeds");
    check(model->writes == 4, "PMGR full cycle uses four ordered writes");
    check((model->value & (NTASI_ANS_PMGR_DEV_DISABLE |
                           NTASI_ANS_PMGR_RESET |
                           NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR fully deasserted before RTKit boot or doorbells");
}

static void test_pmgr_reset_cycle_and_second_boot(void)
{
    struct pmgr_model model = {
        .value = NTASI_ANS_PMGR_ACTUAL_ACTIVE | UINT32_C(0x0040000f),
        .unrelated = UINT32_C(0x0040000f),
        .sticky_nvmmu = 1,
    };

    run_pmgr_cycle(&model);
    check(model.sticky_nvmmu == 0, "PMGR reset clears sticky NVMMU model state");
    check(model.reset_edges == 1, "first boot produces one reset edge");
    check((model.value & model.unrelated) == model.unrelated,
          "first boot preserves unrelated PMGR state");

    /* Model a warm second boot with stale controller state reintroduced. */
    model.writes = 0;
    model.sticky_nvmmu = 1;
    run_pmgr_cycle(&model);
    check(model.sticky_nvmmu == 0, "second boot also clears sticky NVMMU state");
    check(model.reset_edges == 2, "second boot produces a fresh reset edge");
}

static void test_pmgr_fail_closed_and_timeout(void)
{
    static const struct ntasi_ans_pmgr_reset_ops ops = {
        pmgr_read, pmgr_write, pmgr_stall,
    };
    struct pmgr_model model = {
        .value = NTASI_ANS_PMGR_ACTUAL_ACTIVE,
        .drop_write = 1,
    };

    check(ntasi_ans_pmgr_reset_assert(&ops, &model, 3) ==
              NTASI_ANS_PMGR_RESET_ERR_DISABLE_TIMEOUT,
          "PMGR dropped disable write times out");
    check(model.stalls == 3, "PMGR timeout is bounded");

    model = (struct pmgr_model){.value = 0};
    check(ntasi_ans_pmgr_reset_assert(&ops, &model, 3) ==
              NTASI_ANS_PMGR_RESET_ERR_NOT_ACTIVE,
          "PMGR inactive domain fails closed");
    check(model.writes == 0, "PMGR inactive domain is never written");

    model = (struct pmgr_model){
        .value = NTASI_ANS_PMGR_ACTUAL_ACTIVE | NTASI_ANS_PMGR_RESET,
    };
    check(ntasi_ans_pmgr_reset_assert(&ops, &model, 3) ==
              NTASI_ANS_PMGR_RESET_ERR_STALE_CONTROL,
          "PMGR stale reset control fails closed");
    check(model.writes == 0, "PMGR stale control is never overwritten");
}

/* ------------------------------------------------------------------ */
/* PMGR domain ordering -- the whole correctness property              */
/* ------------------------------------------------------------------ */

/*
 * Ordering must be pinned even though all four domains are already ACTIVE on
 * the current J414s (measured 2026-07-30), because the driver has to be
 * correct on a machine where they are not, and because APCIE_ST_SYS has both
 * APCIE_ST and ANS2 as parents -- touching it first would mean touching a
 * domain whose parents are down, which stalls the bus instead of failing.
 */
static void test_pmgr_sequence_order_is_pinned(void)
{
    check(NTASI_ANS_PMGR_DOMAIN_COUNT == 4, "four ANS PMGR domains");

    check(ntasi_ans_pmgr_power_sequence[0].domain ==
              NTASI_ANS_PMGR_DOMAIN_APCIE_ST,
          "step 0 is APCIE_ST");
    check(ntasi_ans_pmgr_power_sequence[1].domain ==
              NTASI_ANS_PMGR_DOMAIN_ANS2,
          "step 1 is ANS2");
    check(ntasi_ans_pmgr_power_sequence[2].domain ==
              NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS,
          "step 2 is APCIE_ST_SYS");
    check(ntasi_ans_pmgr_power_sequence[3].domain ==
              NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS,
          "step 3 is APCIE_ST1_SYS");

    /* ADT spellings (UPPERCASE), not Linux devicetree ps_* names. */
    check(strcmp(ntasi_ans_pmgr_power_sequence[0].adt_name,
                 "APCIE_ST") == 0, "step 0 ADT name");
    check(strcmp(ntasi_ans_pmgr_power_sequence[1].adt_name,
                 "ANS2") == 0, "step 1 ADT name");
    check(strcmp(ntasi_ans_pmgr_power_sequence[2].adt_name,
                 "APCIE_ST_SYS") == 0, "step 2 ADT name");
    check(strcmp(ntasi_ans_pmgr_power_sequence[3].adt_name,
                 "APCIE_ST1_SYS") == 0, "step 3 ADT name");

    /*
     * _CRS ABI from Mu AcpiPlatformDxe: 3=ANS2 4=APCIE_ST 5=APCIE_ST_SYS
     * 6=APCIE_ST1_SYS.  Emission order deliberately differs from bring-up
     * order, which is exactly why this mapping is asserted explicitly.
     */
    check(ntasi_ans_pmgr_power_sequence[0].resource_index == 4,
          "APCIE_ST is _CRS resource 4");
    check(ntasi_ans_pmgr_power_sequence[1].resource_index == 3,
          "ANS2 is _CRS resource 3");
    check(ntasi_ans_pmgr_power_sequence[2].resource_index == 5,
          "APCIE_ST_SYS is _CRS resource 5");
    check(ntasi_ans_pmgr_power_sequence[3].resource_index == 6,
          "APCIE_ST1_SYS is _CRS resource 6");

    /* Offsets within the pmgr_east block (Asahi t602x-pmgr.dtsi). */
    check(ntasi_ans_pmgr_power_sequence[0].block_offset == 0x1a0u,
          "APCIE_ST at +0x1a0");
    check(ntasi_ans_pmgr_power_sequence[1].block_offset == 0x1a8u,
          "ANS2 at +0x1a8");
    check(ntasi_ans_pmgr_power_sequence[2].block_offset == 0x408u,
          "APCIE_ST_SYS at +0x408");
    check(ntasi_ans_pmgr_power_sequence[3].block_offset == 0x410u,
          "APCIE_ST1_SYS at +0x410");
}

/* Records the order in which domains are actually touched. */
struct pmgr_sequence_model {
    struct pmgr_model domains[NTASI_ANS_PMGR_DOMAIN_COUNT];
    int touched[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned touch_count;
    int begun[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned begin_count;
    int refuse_domain; /* domain that never reaches ACTUAL=ACTIVE, or -1 */
};

static struct pmgr_sequence_model *sequence_model;

static uint32_t sequence_read(void *opaque)
{
    struct pmgr_model *model = opaque;
    int domain = (int)(model - sequence_model->domains);
    unsigned i;

    for (i = 0; i < sequence_model->touch_count; ++i)
        if (sequence_model->touched[i] == domain)
            break;
    if (i == sequence_model->touch_count)
        sequence_model->touched[sequence_model->touch_count++] = domain;
    return model->value;
}

static void sequence_write(void *opaque, uint32_t value)
{
    struct pmgr_model *model = opaque;
    int domain = (int)(model - sequence_model->domains);

    model->writes++;
    if (domain == sequence_model->refuse_domain) {
        /* Accept the write but never report ACTUAL=ACTIVE. */
        model->value = value & ~NTASI_ANS_PMGR_ACTUAL_MASK;
        return;
    }
    model->value = value;
}

static void sequence_stall(void *opaque, uint32_t usec)
{
    struct pmgr_model *model = opaque;
    model->stalls += usec;
}

static void *sequence_domain(void *context,
                             enum ntasi_ans_pmgr_domain_id domain)
{
    struct pmgr_sequence_model *model = context;

    /*
     * A resolver must report an unavailable domain rather than dereference,
     * which is exactly what the driver's PmgrSequenceDomain does when a PMGR
     * aperture failed to map.
     */
    if (model == NULL || domain >= NTASI_ANS_PMGR_DOMAIN_COUNT)
        return NULL;
    return &model->domains[domain];
}

static void sequence_begin(void *context,
                           const struct ntasi_ans_pmgr_domain_step *step)
{
    struct pmgr_sequence_model *model = context;

    model->begun[model->begin_count++] = (int)step->domain;
}

static const struct ntasi_ans_pmgr_reset_ops sequence_ops = {
    sequence_read, sequence_write, sequence_stall,
};
static const struct ntasi_ans_pmgr_sequence_ops sequence_seq_ops = {
    sequence_domain, sequence_begin, NULL,
};

static const struct ntasi_ans_pmgr_soc_layout *t602x_soc(void)
{
    return ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
}

static void init_sequence_model(struct pmgr_sequence_model *model,
                                uint32_t value, int refuse)
{
    unsigned i;

    memset(model, 0, sizeof(*model));
    model->refuse_domain = refuse;
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        model->domains[i].value = value;
    sequence_model = model;
}

static void test_pmgr_sequence_executes_in_table_order(void)
{
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    /* Cold: nothing active yet, every domain must be powered up in order. */
    init_sequence_model(&model, 0, -1);
    /* Make each domain reach ACTIVE as soon as it is written. */
    for (unsigned i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        model.domains[i].value = NTASI_ANS_PMGR_ACTUAL_ACTIVE;
    /* ACTUAL is active but TARGET is not, so a corrective write is required. */
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x_soc(), &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "cold sequence powers on all four domains");
    check(failed == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "successful sequence reports past-the-end step");
    check(model.touch_count == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "every domain touched exactly once");
    check(model.touched[0] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST &&
              model.touched[1] == NTASI_ANS_PMGR_DOMAIN_ANS2 &&
              model.touched[2] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS &&
              model.touched[3] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS,
          "domains touched in APCIE_ST -> ANS2 -> APCIE_ST_SYS -> "
          "APCIE_ST1_SYS order");
    check(model.begin_count == NTASI_ANS_PMGR_DOMAIN_COUNT &&
              model.begun[0] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST &&
              model.begun[1] == NTASI_ANS_PMGR_DOMAIN_ANS2 &&
              model.begun[2] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS &&
              model.begun[3] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS,
          "telemetry begin hook fires in the same pinned order");
}

static void test_pmgr_sequence_already_active_is_a_noop(void)
{
    struct pmgr_sequence_model model;
    unsigned int failed = 99;
    unsigned i;

    /*
     * The measured J414s state: ACTUAL=0xf TARGET=0xf, no stale control bits.
     * Expect zero writes to every domain.
     */
    init_sequence_model(&model,
                        NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                            NTASI_ANS_PMGR_TARGET_ACTIVE,
                        -1);
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x_soc(), &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "already-active sequence succeeds");
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i) {
        check(model.domains[i].writes == 0,
              "already-active domain is never written");
        check(model.domains[i].stalls == 0,
              "already-active domain adds no stall latency");
    }
    check(model.touch_count == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "already-active domains are still each read once");
}

static void test_pmgr_sequence_stale_control_still_corrected(void)
{
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    /*
     * ACTUAL=0xf but DEV_DISABLE latched: must NOT be treated as a no-op,
     * because the stale bit would block the later ANS2 reset transaction.
     */
    init_sequence_model(&model,
                        NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                            NTASI_ANS_PMGR_TARGET_ACTIVE |
                            NTASI_ANS_PMGR_DEV_DISABLE,
                        -1);
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x_soc(), &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "stale-control domains are corrected");
    check(model.domains[0].writes > 0,
          "domain with latched DEV_DISABLE is written");
    check((model.domains[0].value & NTASI_ANS_PMGR_DEV_DISABLE) == 0,
          "latched DEV_DISABLE is cleared");
}

static void test_pmgr_sequence_fails_closed_midway(void)
{
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    /*
     * ANS2 (step 1) refuses to go ACTIVE.  The sequence must stop there and
     * never touch APCIE_ST_SYS or APCIE_ST1_SYS, whose bring-up depends on
     * it -- that is the fail-closed property that keeps us off an unpowered
     * domain's MMIO.
     */
    init_sequence_model(&model, 0, NTASI_ANS_PMGR_DOMAIN_ANS2);
    model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST].value =
        NTASI_ANS_PMGR_ACTUAL_ACTIVE;
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x_soc(), &model, 3, &failed) ==
              NTASI_ANS_PMGR_POWER_ERR_TIMEOUT,
          "sequence reports the failing domain's timeout");
    check(failed == 1, "failed step is ANS2 at index 1");
    check(model.touch_count == 2,
          "sequence stops after the failing domain");
    check(model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS].writes == 0 &&
              model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS].stalls == 0,
          "APCIE_ST_SYS never touched after ANS2 failure");
    check(model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS].writes == 0 &&
              model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS].stalls == 0,
          "APCIE_ST1_SYS never touched after ANS2 failure");
}

static void test_pmgr_sequence_missing_resource_fails_closed(void)
{
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    init_sequence_model(&model, NTASI_ANS_PMGR_ACTUAL_ACTIVE, -1);
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x_soc(), NULL, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_ERR_ARGUMENT,
          "NULL context fails closed");
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x_soc(), &model, 0, &failed) ==
              NTASI_ANS_PMGR_POWER_ERR_ARGUMENT,
          "zero poll limit fails closed");
}

/*
 * The layout guard exists because a wrong PMGR base is actively dangerous:
 * on T602x, Mu's PcdAppleAnsPmgr*Base used the 0x28e080000 `pmgr` base, where
 * +0x1a0/+0x1a8 are ps_dcs_09/ps_dcs_10 -- always-on DRAM controller
 * power-state words.  Those addresses pass every relative/offset/alignment
 * check, so only an explicit block check catches them.  T600x places its ANS
 * domains in that same block, with different offsets, which is why the guard
 * is keyed to the SoC fingerprint rather than to the base alone.
 */
static void test_pmgr_layout_validation(void)
{
    uint64_t good[NTASI_ANS_PMGR_DOMAIN_COUNT];
    uint64_t bad[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned int failed = 99;
    unsigned i;

    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i) {
        const struct ntasi_ans_pmgr_domain_step *step =
            &ntasi_ans_pmgr_power_sequence[i];
        good[step->domain] =
            NTASI_ANS_PMGR_T602X_EAST_BASE + step->block_offset;
    }
    check(ntasi_ans_pmgr_validate_layout(good, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x_soc(),
                                         &failed) ==
              NTASI_ANS_PMGR_LAYOUT_OK,
          "live-measured J414s PMGR addresses validate");
    check(failed == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "successful validation reports past-the-end step");

    /* Exactly the four addresses Mu emits today. */
    memcpy(bad, good, sizeof(bad));
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        bad[i] = good[i] - NTASI_ANS_PMGR_T602X_EAST_BASE +
                 UINT64_C(0x28e080000);
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x_soc(),
                                         &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK,
          "wrong pmgr block base (ps_dcs_09/10 aliases) is rejected");

    memcpy(bad, good, sizeof(bad));
    bad[NTASI_ANS_PMGR_DOMAIN_ANS2] += 1u;
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x_soc(),
                                         &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_ALIGNMENT,
          "misaligned PMGR word is rejected");

    memcpy(bad, good, sizeof(bad));
    bad[NTASI_ANS_PMGR_DOMAIN_ANS2] =
        good[NTASI_ANS_PMGR_DOMAIN_APCIE_ST];
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x_soc(),
                                         &failed) !=
              NTASI_ANS_PMGR_LAYOUT_OK,
          "duplicate/swapped PMGR addresses are rejected");

    memcpy(bad, good, sizeof(bad));
    bad[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
        NTASI_ANS_PMGR_T602X_EAST_BASE + UINT64_C(0x418);
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x_soc(),
                                         &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_OFFSET,
          "right block but wrong offset (ps_apcie_gp_sys) is rejected");
    check(failed == 3, "offset failure reports the APCIE_ST1_SYS step");

    check(ntasi_ans_pmgr_validate_layout(NULL, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x_soc(),
                                         &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_ARGUMENT,
          "NULL address array fails closed");
    check(ntasi_ans_pmgr_validate_layout(good, 3, t602x_soc(), &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_ARGUMENT,
          "short address array fails closed");
}

static void test_pmgr_t600x_layout(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t600x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T600X_ASC_BASE);
    uint64_t addresses[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned int failed = 99;
    unsigned int index;

    check(t600x != NULL && t600x->block_base == UINT64_C(0x28e080000),
          "T6000/T6001 ASC fingerprint selects the pmgr block at 0x28e080000");
    check(t600x->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] == 0x148u &&
              t600x->offset[NTASI_ANS_PMGR_DOMAIN_ANS2] == 0x3b8u &&
              t600x->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] == 0x2e8u &&
              t600x->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] == 0x2f0u,
          "T600x ps-group offsets match Asahi t600x-pmgr.dtsi");
    check(ntasi_ans_pmgr_domain_address(t600x, NTASI_ANS_PMGR_DOMAIN_ANS2) ==
              UINT64_C(0x28e5803b8),
          "T600x ps_ans2 resolves into pmgr_east at 0x28e5803b8");
    for (index = 0; index < NTASI_ANS_PMGR_DOMAIN_COUNT; ++index)
        addresses[index] = ntasi_ans_pmgr_domain_address(
            t600x, (enum ntasi_ans_pmgr_domain_id)index);
    check(ntasi_ans_pmgr_validate_layout(
              addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t600x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_OK,
          "T600x PMGR addresses validate under their own fingerprint");
    check(ntasi_ans_pmgr_validate_layout(
              addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t602x_soc(), &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK,
          "T600x addresses are rejected under the T602x fingerprint");
    check(t602x_soc() != NULL && t602x_soc() != t600x,
          "T600x and T602x resolve different layouts");
}

static void test_pmgr_new_soc_layouts(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t604x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T604X_ASC_BASE);
    const struct ntasi_ans_pmgr_soc_layout *t6050 =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T6050_ASC_BASE);
    const struct ntasi_ans_pmgr_soc_layout *t8142 =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T8142_ASC_BASE);
    uint64_t addresses[NTASI_ANS_PMGR_DOMAIN_COUNT];
    struct pmgr_sequence_model model;
    unsigned int failed = 99;
    unsigned int index;

    check(t6050 != NULL && t6050->block_base == UINT64_C(0x280900000) &&
              t6050->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] == 0x128u &&
              t6050->offset[NTASI_ANS_PMGR_DOMAIN_ANS2] == 0x140u &&
              t6050->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] == 0x150u,
          "T6050/J714s ASC fingerprint selects live PMGR ps-group[1] offsets");
    for (index = 0; index < NTASI_ANS_PMGR_DOMAIN_COUNT; ++index)
        addresses[index] = t6050->offset[index]
                               ? t6050->block_base + t6050->offset[index]
                               : 0u;
    check(ntasi_ans_pmgr_validate_layout(
              addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t6050, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_OK,
          "live T6050/J714s PMGR addresses validate");

    check(t604x != NULL && t604x->block_base == UINT64_C(0x502280000),
          "T6040/T6041 ASC fingerprint selects the production PMGR block");
    check(t604x->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] == 0x108u &&
              t604x->offset[NTASI_ANS_PMGR_DOMAIN_ANS2] == 0x370u &&
              t604x->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] == 0x380u &&
              t604x->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] == 0x388u,
          "J614s/J616s ps-groups offsets match Apple 25G83 ADT");
    for (index = 0; index < NTASI_ANS_PMGR_DOMAIN_COUNT; ++index)
        addresses[index] = t604x->block_base + t604x->offset[index];
    check(ntasi_ans_pmgr_validate_layout(
              addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t604x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_OK,
          "production T6040/T6041 PMGR addresses validate");
    check(ntasi_ans_pmgr_validate_layout(
              addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t602x_soc(), &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK,
          "T6040 addresses are rejected under the T602x fingerprint");

    check(t8142 != NULL &&
              t8142->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] ==
                  NTASI_ANS_PMGR_POLICY_ADVISORY &&
              t8142->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] ==
                  NTASI_ANS_PMGR_POLICY_ABSENT,
          "M5 layout preserves advisory and absent domain policy");
    for (index = 0; index < NTASI_ANS_PMGR_DOMAIN_COUNT; ++index)
        addresses[index] =
            t8142->policy[index] == NTASI_ANS_PMGR_POLICY_ABSENT ? 0 :
                t8142->block_base + t8142->offset[index];
    check(ntasi_ans_pmgr_validate_layout(
              addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t8142, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_OK,
          "M5 layout accepts a truly absent fourth domain");

    init_sequence_model(&model,
                        NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                            NTASI_ANS_PMGR_TARGET_ACTIVE,
                        -1);
    check(ntasi_ans_pmgr_power_on_sequence(
              &sequence_ops, &sequence_seq_ops, t8142, &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "M5 power sequence skips non-required domains");
    check(model.touch_count == 2 && model.begin_count == 2,
          "M5 sequence touches only APCIE_ST and ANS");

    {
        const struct ntasi_ans_pmgr_soc_layout *t8132 =
            ntasi_ans_pmgr_soc_for_asc_and_chip(NTASI_ANS_T8132_ASC_BASE,
                                                0x8132u);
        const struct ntasi_ans_pmgr_soc_layout *t8142_chip =
            ntasi_ans_pmgr_soc_for_asc_and_chip(NTASI_ANS_T8142_ASC_BASE,
                                                0x8142u);
        const struct ntasi_ans_pmgr_soc_layout *t8132_crs;

        check(t8132 != NULL && t8142_chip == t8142 && t8132 != t8142,
              "chip ID disambiguates T8132 and T8142 sharing ASC base 0x481600000");
        check(t8132->block_base == UINT64_C(0x380700000) &&
                  t8132->offset[NTASI_ANS_PMGR_DOMAIN_ANS2] == 0x538u &&
                  t8132->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] == 0x540u &&
                  t8132->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] == 0x548u &&
                  t8132->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] ==
                      NTASI_ANS_PMGR_POLICY_ABSENT,
              "T8132 PMGR layout matches live ADT / t8132-pmgr.dtsi");
        for (index = 0; index < NTASI_ANS_PMGR_DOMAIN_COUNT; ++index)
            addresses[index] =
                t8132->policy[index] == NTASI_ANS_PMGR_POLICY_ABSENT
                    ? 0
                    : t8132->block_base + t8132->offset[index];
        check(ntasi_ans_pmgr_validate_layout(
                  addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t8132, &failed) ==
                  NTASI_ANS_PMGR_LAYOUT_OK,
              "T8132 PMGR addresses validate");
        t8132_crs = ntasi_ans_pmgr_soc_for_crs(
            NTASI_ANS_T8132_ASC_BASE, addresses, NTASI_ANS_PMGR_DOMAIN_COUNT);
        check(t8132_crs == t8132,
              "CRS PMGR addresses disambiguate T8132 from T8142");
        init_sequence_model(&model,
                            NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                                NTASI_ANS_PMGR_TARGET_ACTIVE,
                            -1);
        check(ntasi_ans_pmgr_power_on_sequence(
                  &sequence_ops, &sequence_seq_ops, t8132, &model, 4,
                  &failed) == NTASI_ANS_PMGR_POWER_OK &&
                  model.touch_count == 3,
              "T8132 sequence touches APCIE_ST, ANS, and APCIE_SYS_ST");
    }

    {
        const struct ntasi_ans_pmgr_soc_layout *t8122 =
            ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T8122_ASC_BASE);

        check(t8122 != NULL &&
                  ntasi_ans_pmgr_domain_address(
                      t8122, NTASI_ANS_PMGR_DOMAIN_ANS2) ==
                      UINT64_C(0x2d07003f8) &&
                  ntasi_ans_pmgr_domain_address(
                      t8122, NTASI_ANS_PMGR_DOMAIN_APCIE_ST) ==
                      UINT64_C(0x2d0700448),
              "M3 ASC fingerprint selects the J613 ADT's ANS and APCIE_ST words");
        check(t8122->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] ==
                      NTASI_ANS_PMGR_POLICY_ABSENT &&
                  t8122->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] ==
                      NTASI_ANS_PMGR_POLICY_ABSENT,
              "M3 has neither system-storage domain");
        for (index = 0; index < NTASI_ANS_PMGR_DOMAIN_COUNT; ++index)
            addresses[index] =
                t8122->policy[index] == NTASI_ANS_PMGR_POLICY_ABSENT ? 0 :
                    t8122->block_base + t8122->offset[index];
        check(ntasi_ans_pmgr_validate_layout(
                  addresses, NTASI_ANS_PMGR_DOMAIN_COUNT, t8122, &failed) ==
                  NTASI_ANS_PMGR_LAYOUT_OK,
              "M3 layout accepts two absent domains");
        init_sequence_model(&model,
                            NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                                NTASI_ANS_PMGR_TARGET_ACTIVE,
                            -1);
        check(ntasi_ans_pmgr_power_on_sequence(
                  &sequence_ops, &sequence_seq_ops, t8122, &model, 4,
                  &failed) == NTASI_ANS_PMGR_POWER_OK &&
                  model.touch_count == 2 && model.begin_count == 2,
              "M3 power sequence touches only APCIE_ST and ANS");
    }

    check(ntasi_ans_pmgr_domain_is_active(UINT32_C(0x1000030f)),
          "Linux auto-PM predicate accepts the measured M5 advisory word");
    check(!ntasi_ans_pmgr_domain_is_active(UINT32_C(0x0000030f)),
          "ACTIVE target without auto-PM does not open the MMIO gate");
    check(ntasi_ans_pmgr_soc_for_asc_base(UINT64_C(0xdeadbeef)) == NULL,
          "unknown ASC fingerprint resolves no PMGR layout");
}

int main(void)
{
    test_sqe_layout();
    test_cqe_layout();
    test_tcb_layout();
    test_register_offsets_golden_table();
    test_register_math();
    test_doorbell_offsets();
    test_cmd_create_iocq();
    test_cmd_create_iosq();
    test_cmd_delete_q();
    test_cmd_flush();
    test_cmd_rw();
    test_tcb_fill();
    test_tcb_fill_no_data_command_has_no_direction();
    test_secure_bar_hardware_contract();
    test_cqe_ready_and_code();
    test_cq_state_init();
    test_cq_advance();
    test_pmgr_rmw_values();
    test_pmgr_power_on_clears_stale_control();
    test_pmgr_power_on_contract();
    test_pmgr_reset_cycle_and_second_boot();
    test_pmgr_fail_closed_and_timeout();
    test_pmgr_sequence_order_is_pinned();
    test_pmgr_sequence_executes_in_table_order();
    test_pmgr_sequence_already_active_is_a_noop();
    test_pmgr_sequence_stale_control_still_corrected();
    test_pmgr_sequence_fails_closed_midway();
    test_pmgr_sequence_missing_resource_fails_closed();
    test_pmgr_layout_validation();
    test_pmgr_t600x_layout();
    test_pmgr_new_soc_layouts();

    printf("apple-nvme: ANS2 SQE/CQE/TCB + linear-SQ + NVMMU contract passed\n");
    return 0;
}
