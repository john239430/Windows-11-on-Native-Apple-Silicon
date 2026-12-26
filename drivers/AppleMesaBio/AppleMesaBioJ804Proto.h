/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804Proto.h — Portable J804 (T8152 / Apple M6) SEP, SBIO, SKS,
 * SCRD, and Mesa V3 sensor wire codecs and EL2 handoff definitions.
 *
 * Self-contained C11 (zero OS/WDF headers, zero heap allocation, zero FP) so
 * both the ARM64 KMDF driver and host unit tests compile the exact same code.
 */
#ifndef APPLE_MESA_BIO_J804_PROTO_H
#define APPLE_MESA_BIO_J804_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Extended negative status codes for J804 hardware/transport errors */
#define MESA_BIO_EIO                    (-7)
#define MESA_BIO_ETIMEDOUT              (-8)

/* ------------------------------------------------------------------ */
/* J804 EL2 handoff & HVC contract                                     */
/* ------------------------------------------------------------------ */

#define MESA_J804_HANDOFF_MAGIC         0x4D4553414A383034ULL /* "MESAJ804" */
#define MESA_J804_HANDOFF_VERSION       1U

#define MESA_J804_FLAG_LPOL_VALID       (1U << 0)
#define MESA_J804_FLAG_IBOT_VALID       (1U << 1)
#define MESA_J804_FLAG_OS_UUID_VALID    (1U << 2)
#define MESA_J804_FLAG_DART_MAPPED      (1U << 3)
#define MESA_J804_FLAG_XART_FOUND       (1U << 4)
#define MESA_J804_FLAG_XART_WRITE_OK    (1U << 5)
#define MESA_J804_FLAG_XART_NATIVE_WINDOW (1U << 6)
#define MESA_J804_FLAG_SENSOR_R3        (1U << 7)
#define MESA_J804_FLAG_SPI_MODE2        (1U << 8)
#define MESA_J804_FLAG_COLD_BOOT        (1U << 9)
#define MESA_J804_FLAG_SEPOS13          (1U << 10)

#define MESA_J804_SEPFW_DVA             0x1000000ULL

/*
 * Native xART write window (aura hv_sep_j804.c, struct j804_mesa_xart_window): published at
 * this offset of the read-only handoff region when Windows' AppleNvme owns the SSD. The guest
 * writes the .gl store itself through its disk stack, only inside this window; EL2 never
 * writes the SSD and only keeps its copy coherent (WRITE_BLOCK after ARM_NATIVE_MAGIC).
 */
#define MESA_J804_XART_WINDOW_OFFSET    0xFC00U
#define MESA_J804_XART_WINDOW_MAGIC     0x314E495754524158ULL /* "XARTWIN1" */
#define MESA_J804_XART_WINDOW_VERSION   1U

#define MESA_J804_HVC_CALL              0x4A38584152540000ULL /* "J8XART\0\0" */
#define MESA_J804_HVC_ACK               0x4A3858414F4B0000ULL /* "J8XAOK\0\0" */

#define MESA_J804_HVC_OP_INFO           0ULL
#define MESA_J804_HVC_OP_READ_BLOCK     1ULL
#define MESA_J804_HVC_OP_WRITE_BLOCK    2ULL
#define MESA_J804_HVC_OP_ARM_WRITES     3ULL
#define MESA_J804_HVC_ARM_MAGIC         0x57494E5841525431ULL /* "WINXART1" */
#define MESA_J804_HVC_ARM_NATIVE_MAGIC  0x57494E5841525432ULL /* "WINXART2" */

#define MESA_J804_HVC_INFO_DISCOVERED   (1ULL << 0)
#define MESA_J804_HVC_INFO_WRITE_OK     (1ULL << 1)
#define MESA_J804_HVC_INFO_WRITES_ARMED (1ULL << 2)
#define MESA_J804_HVC_INFO_SHMEM_SENT   (1ULL << 3)
#define MESA_J804_HVC_INFO_NATIVE_WINDOW (1ULL << 4)

#define MESA_J804_EXPECTED_RES_COUNT    5U
#define MESA_J804_MIN_ARENA_SIZE        0x400000ULL /* 4 MiB */
#define MESA_J804_EXPECTED_XART_BLOCKS  1536U       /* 6 MiB / 4 KiB */
#define MESA_J804_DEFAULT_SPI_CLK_HZ    24000000U
#define MESA_J804_SENSOR_SPI_HZ         8000000U
#define MESA_J804_SENSOR_CS_NS          20U
#define MESA_J804_SENSOR_ID_R3          0x3352U
#define MESA_J804_SENSOR_ID_V3          0x3356U
#define MESA_J804_BOARD_NAME_MAX        16U

typedef struct mesa_j804_handoff {
    uint64_t magic;
    uint32_t version;
    uint32_t flags;
    uint64_t sepfw_pa;
    uint64_t sepfw_size;
    uint64_t arena_ipa;
    uint64_t arena_dva;
    uint64_t arena_size;
    uint32_t lpol_offset;
    uint32_t lpol_size;
    uint32_t ibot_offset;
    uint32_t ibot_size;
    uint32_t xart_gl_blocks;
    uint32_t spi_clk_hz;
    uint64_t xart_gl_byte_off;
    uint8_t  win_os_uuid[16];
    uint32_t sid1_tcr_before;
    uint32_t sid1_ttbr_before;
    uint32_t sid2_tcr_before;
    uint32_t sid2_ttbr_before;
    uint32_t sid1_tcr_after;
    uint32_t sid1_ttbr_after;
    uint32_t sid2_tcr_after;
    uint32_t sid2_ttbr_after;
    uint32_t sid0_tcr_after;
    uint32_t sid0_ttbr_after;
    uint32_t dart_enable_after;
    uint32_t board_tag; /* 4 lowercase ASCII bytes from EL2 ADT target-type (e.g. "j815"), 0 = j804 */
} mesa_j804_handoff_t;

typedef struct mesa_j804_xart_window {
    uint64_t magic;
    uint32_t version;
    uint32_t block_size;     /* 4096: one xART block is one disk LBA */
    uint64_t first_lba;      /* disk LBA of .gl block 0 */
    uint32_t blocks;         /* 1536 */
    uint32_t reserved0;
    uint8_t  disk_guid[16];  /* GPT header DiskGUID of the SSD */
    uint64_t disk_blocks;    /* namespace size in LBAs */
    uint8_t  part_guid[16];  /* unique GUID of the iBoot System Container partition */
    uint64_t part_first_lba; /* its GPT range; the window lies inside it */
    uint64_t part_last_lba;
} mesa_j804_xart_window_t;

/* ------------------------------------------------------------------ */
/* 4 MiB SEP DMA arena layout (16 KiB aligned slices)                  */
/* ------------------------------------------------------------------ */

#define MESA_J804_ARENA_SHMEM_OFF       0x000000U
#define MESA_J804_ARENA_SHMEM_SIZE      0x040000U /* 256 KiB (warm attach / CINP) */
#define MESA_J804_ARENA_SHMEM_SIZE_SEPOS13 0x030000U /* 192 KiB (cold boot / CNIP) */

#define MESA_J804_ARENA_XARM_IN_OFF     0x040000U
#define MESA_J804_ARENA_XARM_IN_SIZE    0x008000U /* 32 KiB */
#define MESA_J804_ARENA_XARM_OUT_OFF    0x048000U
#define MESA_J804_ARENA_XARM_OUT_SIZE   0x008000U /* 32 KiB */

#define MESA_J804_ARENA_SBIO_IN_OFF     0x050000U
#define MESA_J804_ARENA_SBIO_IN_SIZE    0x004000U /* 16 KiB */
#define MESA_J804_ARENA_SBIO_OUT_OFF    0x054000U
#define MESA_J804_ARENA_SBIO_OUT_SIZE   0x004000U /* 16 KiB */

#define MESA_J804_ARENA_SKS_IN_OFF      0x058000U
#define MESA_J804_ARENA_SKS_IN_SIZE     0x008000U /* 32 KiB */
#define MESA_J804_ARENA_SKS_OUT_OFF     0x060000U
#define MESA_J804_ARENA_SKS_OUT_SIZE    0x004000U /* 16 KiB */

#define MESA_J804_ARENA_SCRD_IN_OFF     0x064000U
#define MESA_J804_ARENA_SCRD_IN_SIZE    0x004000U /* 16 KiB */
#define MESA_J804_ARENA_SCRD_OUT_OFF    0x068000U
#define MESA_J804_ARENA_SCRD_OUT_SIZE   0x004000U /* 16 KiB */

#define MESA_J804_ARENA_XART_STAGE_OFF  0x06C000U
#define MESA_J804_ARENA_XART_STAGE_SIZE 0x010000U /* 64 KiB (16 x 4 KiB blocks) */

#define MESA_J804_ARENA_USED_END        0x07C000U

/* ------------------------------------------------------------------ */
/* SEP endpoints & mailbox constants                                   */
/* ------------------------------------------------------------------ */

#define MESA_SEP_EP_CONTROL             0x00U
#define MESA_SEP_EP_SBIO                0x08U
#define MESA_SEP_EP_SCRD                0x0AU
#define MESA_SEP_EP_SKS                 0x12U
#define MESA_SEP_EP_XARM                0x13U
#define MESA_SEP_EP_DISCOVER            0xFDU
#define MESA_SEP_EP_SHMEM               0xFEU
#define MESA_SEP_EP_BOOT                0xFFU

#define MESA_SEP_IOVA_SHIFT             12U

#define MESA_SEP_CTRL_OP_NOP            0x00U
#define MESA_SEP_CTRL_REPLY_TYPE        0x01U
#define MESA_SEP_CTRL_OP_OOL_IN_ADDR    0x02U
#define MESA_SEP_CTRL_OP_OOL_OUT_ADDR   0x03U
#define MESA_SEP_CTRL_OP_OOL_IN_SIZE    0x04U
#define MESA_SEP_CTRL_OP_OOL_OUT_SIZE   0x05U
#define MESA_SEP_CTRL_OP_SECMODE        0x14U

#define MESA_SEP_DISCOVER_DESCRIPTOR    0x00U
#define MESA_SEP_DISCOVER_CONFIG        0x01U

/* Cold-boot SEP endpoint (EP_BOOT 0xFF) & EP_SHMEM (0xFE) message types */
#define MESA_SEP_BOOT_MSG_TZ0           0x05U
#define MESA_SEP_BOOT_MSG_IMG4          0x06U
#define MESA_SEP_SHMEM_MSG_SET          0x18U
#define MESA_SEP_BOOT_MSG_TZ0_ACK1      0x69U
#define MESA_SEP_BOOT_MSG_IMG4_ACK      0x6AU
#define MESA_SEP_BOOT_MSG_TZ0_ACK2      0xD2U

/* Post-office mailbox alias registers (Window 0) */
#define MESA_J804_MBOX_RX_LO            0x00U
#define MESA_J804_MBOX_RX_HI            0x08U
#define MESA_J804_MBOX_TX_LO            0x10U
#define MESA_J804_MBOX_TX_HI            0x18U
#define MESA_J804_MBOX_STATUS           0x20U
#define MESA_J804_MBOX_RX_OCC_MASK      0x0000000FU
#define MESA_J804_MBOX_TX_FREE_SHIFT    8U
#define MESA_J804_MBOX_TX_FREE_MASK     0x0000000FU

/* GPIO/PMGR alias registers (Window 2) */
#define MESA_J804_ALIAS_NUB_GPIO37      0x00U /* RW: Mesa sensor power */
#define MESA_J804_ALIAS_AP_GPIO164      0x04U /* RO: Mesa data-ready */
#define MESA_J804_ALIAS_PMGR_SPI_P      0x08U /* RW: ps_spi_p */
#define MESA_J804_ALIAS_PMGR_SPI2       0x0CU /* RW: ps_spi2 */

typedef struct mesa_j804_msg {
    uint64_t msg0;
    uint64_t msg1;
} mesa_j804_msg_t;

typedef struct mesa_j804_msg_fields {
    uint8_t  ep;
    uint8_t  tag;
    uint8_t  ty;
    uint8_t  param;
    uint32_t data_lo;
} mesa_j804_msg_fields_t;

/* ------------------------------------------------------------------ */
/* xARM wire format (EP 0x13)                                          */
/* ------------------------------------------------------------------ */

#define MESA_XARM_OP_ROOT_READ          0x00U
#define MESA_XARM_OP_ROOT_WRITE         0x01U
#define MESA_XARM_OP_SESSION_READ       0x05U
#define MESA_XARM_OP_SESSION_WRITE      0x06U
#define MESA_XARM_OP_SESSION_DELETE     0x07U
#define MESA_XARM_OP_QUERY_PROTECTED    0x0EU
#define MESA_XARM_OP_GET_OS_UUID        0x13U
#define MESA_XARM_OP_NOTIFY_DIS_FIRST   0x1DU
#define MESA_XARM_OP_NOTIFY_DIS_LAST    0x1FU

#define MESA_XARM_STATUS_OK             0x00U
#define MESA_XARM_STATUS_UNAVAILABLE    0x02U
#define MESA_XARM_STATUS_FAILED         0x16U

#define MESA_XARM_ROOT_READ_PREFIX      17U
#define MESA_XARM_ROOT_WRITE_MAX        0x7FEFU

typedef struct mesa_j804_xarm_req {
    uint8_t  tag;
    uint8_t  opcode;
    uint16_t length;
    uint8_t  args[3];
} mesa_j804_xarm_req_t;

typedef struct mesa_j804_xarm_reply {
    uint8_t  tag;
    uint8_t  status;
    uint16_t length;
    uint8_t  args[3];
} mesa_j804_xarm_reply_t;

/* ------------------------------------------------------------------ */
/* SBIO GenericTransfer & opcodes (EP 0x08)                            */
/* ------------------------------------------------------------------ */

#define MESA_GT_MARKER_FIRST            0xFCU
#define MESA_GT_MARKER_NEXT             0xFDU
#define MESA_GT_MARKER_REQUEST          0xFEU
#define MESA_GT_MARKER_ERROR            0xFFU

#define MESA_GT_HEADER_WORDS            7U
#define MESA_GT_HEADER_LEN              28U
#define MESA_GT_VERSION                 1U
#define MESA_GT_MAX_TRANSACTION         0x4B000U

#define MESA_SBIO_POISON_IN             0xA5U
#define MESA_SBIO_POISON_OUT            0x5AU

#define MESA_SBIO_STATUS_OK             0x0000U
#define MESA_SBIO_STATUS_PREREQUISITE   0x0001U
#define MESA_SBIO_STATUS_REFUSED_16     0x0016U
#define MESA_SBIO_STATUS_ALREADY_ACTIVE 0x0101U
#define MESA_SBIO_STATUS_COLD_TRANS     0x8002U

/* SBIO unsolicited notification tags (< 0xFC) */
#define MESA_SBIO_NOTIFY_LOCK_STATE     0x01U
#define MESA_SBIO_NOTIFY_ENROLLED_CNT   0x02U
#define MESA_SBIO_NOTIFY_BG_OPS_READY   0x03U
#define MESA_SBIO_NOTIFY_DEVICE_LIST    0x04U

/* SBIO lock state bits */
#define MESA_SBIO_LOCK_PASSCODE         0x0002U
#define MESA_SBIO_LOCK_BIO              0x0004U
#define MESA_SBIO_LOCK_UNLOCK_TOKEN     0x0008U
#define MESA_SBIO_LOCK_BEFORE_UNLOCK    0x0010U
#define MESA_SBIO_LOCK_PASSCODE_VALID   0x0020U
#define MESA_SBIO_LOCK_IDENT_LOCKOUT    0x0040U
#define MESA_SBIO_LOCK_CATACOMB_CORRUPT 0x0080U
#define MESA_SBIO_LOCK_NEEDS_PASSWORD   (MESA_SBIO_LOCK_PASSCODE | \
                                         MESA_SBIO_LOCK_BIO | \
                                         MESA_SBIO_LOCK_BEFORE_UNLOCK | \
                                         MESA_SBIO_LOCK_IDENT_LOCKOUT)

/* SBIO opcodes */
#define MESA_SBIO_OP_COMPLETE_INIT      0x01U
#define MESA_SBIO_OP_BEGIN_ENROL        0x03U
#define MESA_SBIO_OP_CANCEL             0x05U
#define MESA_SBIO_OP_IMAGE_INIT         0x06U
#define MESA_SBIO_OP_ASSESSMENT         0x07U
#define MESA_SBIO_OP_ENROL_RESULT       0x08U
#define MESA_SBIO_OP_MATCH_RESULT       0x09U
#define MESA_SBIO_OP_MATCH_CANCEL       0x0BU
#define MESA_SBIO_OP_MATCH_RETRY_FIN    0x0CU
#define MESA_SBIO_OP_SESSION_SHARE      0x15U
#define MESA_SBIO_OP_COMMIT_SESSION     0x16U
#define MESA_SBIO_OP_REGISTER_SERIAL    0x17U
#define MESA_SBIO_OP_COMMIT_CHALLENGE   0x18U
#define MESA_SBIO_OP_CLEAR_STATE        0x19U
#define MESA_SBIO_OP_MATCH_POLICY       0x1FU
#define MESA_SBIO_OP_BG_OPS_RESULT      0x21U
#define MESA_SBIO_OP_IMAGE_CLEANUP      0x22U
#define MESA_SBIO_OP_PREPARE_IMAGE      0x23U
#define MESA_SBIO_OP_PROTECTED_CONFIG   0x2BU
#define MESA_SBIO_OP_SELECT_CONTEXT     0x2DU
#define MESA_SBIO_OP_MODULE_CHALLENGE   0x31U
#define MESA_SBIO_OP_MODULE_COMMIT      0x32U
#define MESA_SBIO_OP_CATACOMB_ID        0x33U
#define MESA_SBIO_OP_CATACOMB_HASH      0x36U
#define MESA_SBIO_OP_CONFIRM_SAVE       0x37U
#define MESA_SBIO_OP_FREE_ID_COUNT      0x38U
#define MESA_SBIO_OP_RETRY_CAPTURE_INFO 0x3EU
#define MESA_SBIO_OP_CHALLENGE          0x42U
#define MESA_SBIO_OP_PLATFORM_IDENTITY  0x48U
#define MESA_SBIO_OP_DELETE_IDENTITY    0x57U
#define MESA_SBIO_OP_LOAD_CALIBRATION   0x5BU
#define MESA_SBIO_OP_OPERATION_PARAMS   0x5CU
#define MESA_SBIO_OP_COVERAGE_PARAMS    0x5DU
#define MESA_SBIO_OP_FETCH_PATCH        0x5FU
#define MESA_SBIO_OP_DIAGNOSTICS        0x63U
#define MESA_SBIO_OP_RELAY_CAPTURE      0x65U
#define MESA_SBIO_OP_TRANSPARENT_CHAN   0x6AU
#define MESA_SBIO_OP_CONTEXT_STATE      0x6BU
#define MESA_SBIO_OP_SAVE_CATACOMB      0x6CU
#define MESA_SBIO_OP_LOAD_CATACOMB      0x6DU
#define MESA_SBIO_OP_SAVE_LOCKOUT       0x70U
#define MESA_SBIO_OP_LOAD_LOCKOUT       0x71U
#define MESA_SBIO_OP_INIT_COMM          0x73U
#define MESA_SBIO_OP_LIST_IDENTITIES    0x7AU
#define MESA_SBIO_OP_UPDATE_DEV_LIST    0x7BU
#define MESA_SBIO_OP_OP_DEV_LIST        0x7DU
#define MESA_SBIO_OP_REGISTER_SENSOR    0x80U
#define MESA_SBIO_OP_SENSOR_NONCE       0x81U
#define MESA_SBIO_OP_SENSOR_ROOT_KEY    0x86U

#define MESA_SBIO_INIT_COMM_SEPOS13     1U
#define MESA_SBIO_INIT_COMM_NONCE_V3    6U
#define MESA_SBIO_CALIB_SOURCE_R3       3U
#define MESA_SBIO_CALIB_SOURCE_V3       6U
#define MESA_SBIO_SESSION_MODE_V3       1U
#define MESA_SBIO_PATCH_SUBTYPE_V3      2U
#define MESA_SBIO_MATCH_MODE_ACM        0x88U
#define MESA_SBIO_IMAGE_INIT_BASE_LEN   0x97U
#define MESA_SBIO_IMAGE_INIT_ACM_LEN    0xA7U
#define MESA_SBIO_BEGIN_ENROL_LEN       0x44U
#define MESA_SBIO_MATCH_RESULT_LEN      0xCA2U
#define MESA_SBIO_ENROL_RESULT_LEN      0xC98U
#define MESA_SBIO_ASSESS_MIN_LEN        0x89U
#define MESA_SBIO_IDENTITY_REC_LEN      40U
#define MESA_SBIO_IDENTITY_V1_LEN       20U
#define MESA_SBIO_SAVE_SELECTOR_LEN     24U
#define MESA_SBIO_USER_ID_DEFAULT       1000

#define MESA_SBIO_COMP_COLD             0x1U
#define MESA_SBIO_COMP_ACTIVE           0x2U
#define MESA_SBIO_COMP_SAVE_PENDING     0x4U

typedef struct mesa_j804_gt_packet {
    uint32_t version;
    uint32_t total;
    uint32_t offset;
    uint32_t flags;
    uint32_t err;
    uint32_t opcode;
    uint32_t chunk;
} mesa_j804_gt_packet_t;

typedef struct mesa_j804_assess_info {
    int      usable_for_match;
    int      usable_for_enrol;
    uint32_t feedback;
    uint32_t problem;
    uint8_t  dirt;
    uint8_t  wbdi_reject_detail;
} mesa_j804_assess_info_t;

typedef struct mesa_j804_match_result {
    int32_t user_id;
    uint8_t uuid[16];
} mesa_j804_match_result_t;

typedef struct mesa_j804_enrol_result {
    uint8_t  progress_raw;
    uint32_t progress_pct;
    int      has_template;
    int      complete;
} mesa_j804_enrol_result_t;

typedef struct mesa_j804_identity_v1 {
    int32_t user_id;
    uint8_t uuid[16];
} mesa_j804_identity_v1_t;

/* ------------------------------------------------------------------ */
/* SKS wire format (EP 0x12, Variant5)                                 */
/* ------------------------------------------------------------------ */

#define MESA_SKS_REPLY_BIT              0x80U
#define MESA_SKS_HEADER_SIZE            0x50U
#define MESA_SKS_HEADER_WIRE            0x54U
#define MESA_SKS_CLIENT_ID              0x57494E444F575331ULL /* "WINDOWS1" */
#define MESA_SKS_DESIGNATE_VARIANT_V5   1U
#define MESA_SKS_DESIGNATE_VARIANT_13   0U
#define MESA_SKS_CREATE_VARIANT_13      2U
#define MESA_SKS_CREATE_BAG_TYPE_13     0x400000U
#define MESA_SKS_SET_ENV_LEN            (12U + 0x400U)
#define MESA_SKS_SET_ENV_FALSE          4U
#define MESA_SKS_CPX_ENC_MODE_DEFAULT   2U
#define MESA_SKS_VERIFY_VARIANT         1U
#define MESA_SKS_VERIFY_PASSWORD_FLAG   0x200ULL

#define MESA_SKS_OP_CREATE_KEYBAG       0x01U
#define MESA_SKS_OP_COPY_KEYBAG         0x02U
#define MESA_SKS_OP_LOAD_KEYBAG         0x03U
#define MESA_SKS_OP_CHANGE_LOCK_STATE   0x04U
#define MESA_SKS_OP_UNLOAD_KEYBAG       0x05U
#define MESA_SKS_OP_COPY_UUID           0x06U
#define MESA_SKS_OP_DESIGNATE_KEYBAG    0x0DU
#define MESA_SKS_OP_DEVICE_STATE_TRANS  0x18U
#define MESA_SKS_OP_VERIFY_SECRET       0x21U
#define MESA_SKS_OP_SET_ENV             0x2AU
#define MESA_SKS_OP_GET_CAPABILITIES    0x4DU

typedef struct mesa_j804_sks_reply {
    uint8_t  selector;
    uint8_t  seq;
    int8_t   status;
    uint16_t response_size;
} mesa_j804_sks_reply_t;

/* ------------------------------------------------------------------ */
/* SCRD wire format (EP 0x0A, "DRCS")                                  */
/* ------------------------------------------------------------------ */

#define MESA_SCRD_REQUEST_CMD           0x01U
#define MESA_SCRD_ACM_HANDLE_LEN        16U
#define MESA_SCRD_TRACKED_REPLY_LEN     21U
#define MESA_SCRD_MAX_CMD_LEN           96U

#define MESA_SCRD_CMD_DELETE            0x02U
#define MESA_SCRD_CMD_VERIFY_POLICY     0x03U
#define MESA_SCRD_CMD_INITIALIZE        0x0AU
#define MESA_SCRD_CMD_EXTERNALIZE       0x13U
#define MESA_SCRD_CMD_CREATE_TRACKED    0x24U

#define MESA_SCRD_REQ_BIOMETRY_MATCHED  3U

typedef struct mesa_j804_scrd_reply {
    uint8_t  request;
    uint16_t response_size;
    int32_t  status;
} mesa_j804_scrd_reply_t;

typedef struct mesa_j804_scrd_policy_answer {
    int      satisfied;
    int      has_requirement;
    uint32_t req_type;
    uint32_t req_state;
    uint32_t req_flags;
} mesa_j804_scrd_policy_answer_t;

/* ------------------------------------------------------------------ */
/* Mesa V3 SPI sensor protocol                                         */
/* ------------------------------------------------------------------ */

#define MESA_SENSOR_CMD_LEN             7U
#define MESA_SENSOR_READ_CMD_LEN        11U
#define MESA_SENSOR_STATUS_XFER_LEN     23U
#define MESA_SENSOR_STATUS_OFFSET       7U
#define MESA_SENSOR_STATUS_LEN          16U

#define MESA_SENSOR_STATE_IDLE          0U
#define MESA_SENSOR_STATE_DATA_READY    7U
#define MESA_SENSOR_STATE_NEEDS_PATCH   9U
#define MESA_SENSOR_STATE_ARMED         17U
#define MESA_SENSOR_STATE_READING       19U

#define MESA_SENSOR_PATCH_ACK_IDX       8U
#define MESA_SENSOR_PATCH_ACCEPTED      0x29U
#define MESA_SENSOR_FLAGS_IDX           11U
#define MESA_SENSOR_FLAG_FINGER         0x02U
#define MESA_SENSOR_IDENT_IDX           12U

#define MESA_SENSOR_FRAME_HDR_LEN       7U
#define MESA_SENSOR_CRC_LEN             2U
#define MESA_SENSOR_TYPE_ENCRYPTED      0x55U
#define MESA_SENSOR_TYPE_SESSION        0x72U
#define MESA_SENSOR_TYPE_SEQUENCE       0x73U

#define MESA_SENSOR_SERIAL_LEN          16U
#define MESA_SENSOR_SERIAL_REPLY_LEN    0x1BU
#define MESA_SENSOR_NONCE_LEN           32U
#define MESA_SENSOR_NONCE_REPLY_LEN     (9U + 32U + 2U)
#define MESA_SENSOR_SESSION_SHARE_LEN   40U
#define MESA_SENSOR_SESSION_REPLY_LEN   0x33U
#define MESA_SENSOR_CHALLENGE_LEN       64U
#define MESA_SENSOR_CHALLENGE_REPLY_LEN 0x4BU
#define MESA_SENSOR_REPLY_DATA_OFFSET   9U
#define MESA_SENSOR_MODULE_REPLY_LEN0   0x4BU
#define MESA_SENSOR_MODULE_REPLY_LEN1   0x4FU
#define MESA_SENSOR_MODULE_REPLY_ADJUST 11U
#define MESA_SENSOR_MAX_REPLY_LEN       0x4FU
#define MESA_SENSOR_MAX_CAPTURE_LEN     0x10000U

#define MESA_SENSOR_ENC_MAX_TRANSFER    0x12BU
#define MESA_SENSOR_ENC_OVERHEAD        9U /* 7B header + 2B CRC */

#define MESA_SENSOR_GEOM_COVERAGE_DEC   0x40U
#define MESA_SENSOR_GEOM_COVERAGE_XFER  0x40U
#define MESA_SENSOR_GEOM_OP_DEC         0x40U
#define MESA_SENSOR_GEOM_OP_XFER        0x40U
#define MESA_SENSOR_GEOM_MODCHAL_DEC    0x49U
#define MESA_SENSOR_GEOM_MODCHAL_XFER   0x49U
#define MESA_SENSOR_GEOM_TRANSP_DEC     0x4DU
#define MESA_SENSOR_GEOM_TRANSP_XFER    0x12BU

typedef struct mesa_j804_sensor_status {
    uint8_t  state;
    uint32_t offset12;
    uint8_t  raw[MESA_SENSOR_STATUS_LEN];
} mesa_j804_sensor_status_t;

/* Catacomb persistence blob framing */
#define MESA_CATACOMB_HEADER_LEN        16U
#define MESA_CATACOMB_MAX_LEN           (1U << 20)

/* ------------------------------------------------------------------ */
/* Functions                                                           */
/* ------------------------------------------------------------------ */

/* Little-endian helpers */
uint16_t mesa_le16_read(const uint8_t *p);
uint32_t mesa_le32_read(const uint8_t *p);
uint64_t mesa_le64_read(const uint8_t *p);
void     mesa_le16_write(uint8_t *p, uint16_t v);
void     mesa_le32_write(uint8_t *p, uint32_t v);
void     mesa_le64_write(uint8_t *p, uint64_t v);
void     mesa_secure_zero(void *ptr, size_t len);

/* Checksums & SHA-256 */
uint16_t mesa_crc16_ccitt_false(const uint8_t *data, size_t len);
uint16_t mesa_crc16_ansi(const uint8_t *data, size_t len);
uint32_t mesa_crc32_ieee(const uint8_t *data, size_t len);
void     mesa_sha256_two(const uint8_t *a, size_t alen,
                         const uint8_t *b, size_t blen,
                         uint8_t out[32]);

/* Handoff & shmem (warm-attach CINP / cold-boot CNIP) */
int mesa_j804_validate_handoff(const mesa_j804_handoff_t *h, size_t region_size);
/* The window is self-consistent and names exactly the handoff's .gl store. */
int mesa_j804_validate_xart_window(const mesa_j804_xart_window_t *w, uint32_t gl_blocks);
int mesa_j804_handoff_spi_mode2(uint32_t flags);
int mesa_j804_handoff_shmem_cnip(uint32_t flags);
size_t mesa_j804_handoff_shmem_size(uint32_t flags);
uint32_t mesa_j804_handoff_default_xart_guard(uint32_t flags);
void mesa_j804_format_board_tag(uint32_t board_tag, char out_name[5]);
int mesa_j804_format_fw_filename(uint32_t board_tag, const char *kind,
                                 char *out, size_t out_cap);
int mesa_j804_format_fw_filename_for_board(const char *board_override,
                                           uint32_t board_tag,
                                           const char *kind,
                                           char *out, size_t out_cap);
int mesa_j804_parse_dsd_board(const uint8_t *args, size_t args_len,
                              uint32_t arg_count,
                              char *out, size_t out_cap);
int mesa_j804_build_shmem(uint8_t *buf, size_t capacity,
                          const uint8_t *lpol, size_t lpol_len,
                          const uint8_t *ibot, size_t ibot_len);
int mesa_j804_build_shmem_ex(uint8_t *buf, size_t capacity,
                             const uint8_t *lpol, size_t lpol_len,
                             const uint8_t *ibot, size_t ibot_len,
                             int use_cnip);

/* Mailbox codecs */
mesa_j804_msg_fields_t mesa_j804_msg_decode(mesa_j804_msg_t msg);
int mesa_j804_encode_shmem_reg(uint64_t dva, size_t size, mesa_j804_msg_t *out);
mesa_j804_msg_t mesa_j804_encode_boot_tz0(void);
int mesa_j804_encode_boot_img4(uint64_t sepfw_dva, mesa_j804_msg_t *out);
int mesa_j804_encode_boot_set_shmem(uint64_t shmem_dva, mesa_j804_msg_t *out);
mesa_j804_msg_t mesa_j804_encode_control(uint8_t tag, uint8_t ty,
                                         uint8_t param, uint32_t data);
int mesa_j804_encode_ool_in_size(uint8_t tag, uint8_t ep, uint32_t len,
                                 mesa_j804_msg_t *out);
int mesa_j804_encode_ool_in_addr(uint8_t tag, uint8_t ep, uint64_t dva,
                                 mesa_j804_msg_t *out);
int mesa_j804_encode_ool_out_size(uint8_t tag, uint8_t ep, uint32_t len,
                                  mesa_j804_msg_t *out);
int mesa_j804_encode_ool_out_addr(uint8_t tag, uint8_t ep, uint64_t dva,
                                  mesa_j804_msg_t *out);

/* xARM codecs */
mesa_j804_xarm_req_t mesa_j804_decode_xarm(mesa_j804_msg_t msg);
mesa_j804_msg_t      mesa_j804_encode_xarm_reply(const mesa_j804_xarm_reply_t *r);

/* SBIO GenericTransfer & op codecs */
mesa_j804_msg_t mesa_j804_encode_sbio(uint16_t opcode, uint8_t marker, uint16_t seq);
void mesa_j804_gt_encode(const mesa_j804_gt_packet_t *pkt, uint8_t out[MESA_GT_HEADER_LEN]);
void mesa_j804_gt_decode(const uint8_t in[MESA_GT_HEADER_LEN], mesa_j804_gt_packet_t *pkt);
int  mesa_j804_gt_header_landed(const uint8_t hdr[MESA_GT_HEADER_LEN],
                                uint8_t marker, uint8_t poison);

size_t mesa_j804_sbio_build_image_init(uint8_t *out, size_t out_cap,
                                       int for_enrolment,
                                       int first_image, int last_image,
                                       uint32_t capture_counter,
                                       int32_t user_id,
                                       uint64_t monotonic_ns,
                                       const uint8_t *acm_handle_16);
size_t mesa_j804_sbio_build_begin_enrol(uint8_t *out, size_t out_cap,
                                        int32_t user_id,
                                        uint32_t auth_type,
                                        const uint8_t token[16]);
void   mesa_j804_sbio_build_save_selector(uint8_t out[MESA_SBIO_SAVE_SELECTOR_LEN],
                                          int32_t catacomb_user);
void   mesa_j804_sbio_build_identity_v1(uint8_t out[MESA_SBIO_IDENTITY_V1_LEN],
                                        const mesa_j804_identity_v1_t *id);

int mesa_j804_sbio_parse_assessment(const uint8_t *buf, size_t len,
                                    mesa_j804_assess_info_t *out);
int mesa_j804_sbio_parse_match_result(const uint8_t *buf, size_t len,
                                      mesa_j804_match_result_t *out);
int mesa_j804_sbio_parse_enrol_result(const uint8_t *buf, size_t len,
                                      mesa_j804_enrol_result_t *out);
int mesa_j804_sbio_parse_op_device_count(const uint8_t *buf, size_t len,
                                         uint32_t *count_out);
int mesa_j804_sbio_parse_identities(const uint8_t *buf, size_t len,
                                    int32_t filter_user_id,
                                    mesa_j804_identity_v1_t *out,
                                    size_t max_out, size_t *count_out);
int mesa_j804_sbio_find_component_state(const uint8_t *buf, size_t len,
                                        int32_t component_id,
                                        uint32_t *state_out);

/* SKS codecs */
uint8_t         mesa_j804_sks_seq_from_counter(uint8_t counter);
mesa_j804_msg_t mesa_j804_encode_sks(uint8_t selector, uint8_t seq, uint16_t len);
mesa_j804_sks_reply_t mesa_j804_decode_sks(mesa_j804_msg_t msg);
int mesa_j804_sks_build_request(uint32_t version, uint64_t timestamp_us,
                                const uint8_t *body, size_t body_len,
                                uint8_t *out, size_t out_cap, size_t *out_len);
int mesa_j804_sks_parse_response(const uint8_t *raw, size_t raw_len,
                                 const uint8_t **body_out, size_t *body_len_out);
int mesa_j804_sks_read_blob(const uint8_t *body, size_t body_len, size_t off,
                            const uint8_t **blob_out, size_t *blob_len_out,
                            size_t *next_off_out);
int mesa_j804_sks_body_put_u32(uint8_t *buf, size_t cap, size_t *pos, uint32_t v);
int mesa_j804_sks_body_put_i32(uint8_t *buf, size_t cap, size_t *pos, int32_t v);
int mesa_j804_sks_body_put_u64(uint8_t *buf, size_t cap, size_t *pos, uint64_t v);
int mesa_j804_sks_body_put_blob(uint8_t *buf, size_t cap, size_t *pos,
                                const uint8_t *blob, size_t blob_len);

/* SCRD codecs */
mesa_j804_msg_t        mesa_j804_encode_scrd(uint8_t request, uint16_t len);
mesa_j804_scrd_reply_t mesa_j804_decode_scrd(mesa_j804_msg_t msg);
size_t mesa_j804_scrd_build_init(uint8_t out[MESA_SCRD_MAX_CMD_LEN]);
size_t mesa_j804_scrd_build_create_tracked(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                           int32_t session_uid);
size_t mesa_j804_scrd_build_externalize(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                        const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN]);
size_t mesa_j804_scrd_build_delete(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                   const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN]);
size_t mesa_j804_scrd_build_verify_enrollment(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                              const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN]);
size_t mesa_j804_scrd_build_verify_unlock(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                          const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN],
                                          int32_t user_id, int preflight);
int mesa_j804_scrd_parse_tracked_create(const uint8_t *reply, size_t len,
                                        uint8_t handle_out[MESA_SCRD_ACM_HANDLE_LEN]);
int mesa_j804_scrd_parse_policy_answer(const uint8_t *reply, size_t len,
                                       mesa_j804_scrd_policy_answer_t *out);

/* Mesa V3 SPI sensor codecs */
void mesa_j804_sensor_cmd_get_status(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_idle(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_sleep(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_start_capture(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_pause_capture(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_setup_patch(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_get_serial(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_get_nonce(uint8_t out[MESA_SENSOR_CMD_LEN]);
void mesa_j804_sensor_cmd_read(uint8_t out[MESA_SENSOR_READ_CMD_LEN], uint32_t total);

void mesa_j804_sensor_parse_status(const uint8_t rx[MESA_SENSOR_STATUS_XFER_LEN],
                                   mesa_j804_sensor_status_t *out);
int  mesa_j804_sensor_status_is_silent(const mesa_j804_sensor_status_t *st);
int  mesa_j804_sensor_status_finger_present(const mesa_j804_sensor_status_t *st);
int  mesa_j804_sensor_status_get_ident(const mesa_j804_sensor_status_t *st,
                                       uint16_t *ident_out);
int  mesa_j804_sensor_status_get_available(const mesa_j804_sensor_status_t *st,
                                           uint32_t *avail_out);
uint8_t mesa_j804_sensor_status_patch_ack(const mesa_j804_sensor_status_t *st);

int mesa_j804_sensor_build_framed(uint8_t frame_type,
                                  const uint8_t *payload, size_t payload_len,
                                  uint8_t *out, size_t out_cap, size_t *out_len);
int mesa_j804_sensor_build_encrypted(const uint8_t *payload, size_t payload_len,
                                     size_t declared_len, size_t transfer_len,
                                     uint8_t *out, size_t out_cap);
int mesa_j804_sensor_verify_frame_crc(const uint8_t *frame, size_t frame_len);

/* Catacomb file framing */
int mesa_j804_catacomb_wrap(const uint8_t *blob, size_t blob_len,
                            uint8_t *out, size_t out_cap, size_t *out_len);
int mesa_j804_catacomb_unwrap(const uint8_t *file_bytes, size_t file_len,
                              const uint8_t **blob_out, size_t *blob_len_out);

/* SPI clock divider & CS timing helpers */
uint32_t mesa_j804_spi_calc_clkdiv(uint32_t ref_clk_hz, uint32_t target_hz);
uint32_t mesa_j804_spi_calc_cs_cycles(uint32_t ref_clk_hz, uint32_t ns);

/* SMBIOS RawSMBIOSData Type 1 System Serial parser (12-byte ASCII, zero-padded) */
int mesa_j804_parse_smbios_serial(const uint8_t *raw_smbios, size_t raw_len,
                                  uint8_t out_serial[12]);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_MESA_BIO_J804_PROTO_H */
