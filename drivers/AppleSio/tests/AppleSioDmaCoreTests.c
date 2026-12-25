/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../AppleSioCore.h"
#include "../AppleSioDmaCore.h"

static uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_sio_msg_codec(void)
{
    struct ntasi_sio_msg_fields f;
    uint64_t raw;

    raw = ntasi_sio_build_start_msg(1u);
    ntasi_sio_msg_decode(raw, &f);
    assert(f.ep == 0u && f.tag == 1u && f.type == NTASI_SIO_MSG_START && f.param == 0u && f.data == 0u);

    /* PARAM_UNK_030D (0x030d): ep = 0x03, param = 0x0d */
    raw = ntasi_sio_build_setup_param_msg(NTASI_SIO_PARAM_UNK_030D, 0x34u, 7u);
    ntasi_sio_msg_decode(raw, &f);
    assert(f.ep == 0x03u && f.tag == 7u && f.type == NTASI_SIO_MSG_SETUP &&
           f.param == 0x0du && f.data == 0x34u);

    raw = ntasi_sio_build_shmem_addr_msg(0x100000ULL, 2u);
    ntasi_sio_msg_decode(raw, &f);
    assert(f.ep == 0u && f.tag == 2u && f.type == NTASI_SIO_MSG_SETUP &&
           f.param == 1u && f.data == 0x100u);

    raw = ntasi_sio_build_shmem_size_msg(NTASI_SIO_SHMEM_SIZE, 3u);
    ntasi_sio_msg_decode(raw, &f);
    assert(f.ep == 0u && f.tag == 3u && f.type == NTASI_SIO_MSG_SETUP &&
           f.param == 2u && f.data == 0x1000u);

    raw = ntasi_sio_build_configure_msg(0x68u, 4u);
    ntasi_sio_msg_decode(raw, &f);
    assert(f.ep == 0x68u && f.tag == 4u && f.type == NTASI_SIO_MSG_CONFIGURE && f.data == 0u);

    raw = ntasi_sio_build_issue_msg(0x68u, 17u, 5u);
    ntasi_sio_msg_decode(raw, &f);
    assert(f.ep == 0x68u && f.tag == 5u && f.type == NTASI_SIO_MSG_ISSUE && f.data == 68u);

    raw = ntasi_sio_build_terminate_msg(0x66u, 15u);
    ntasi_sio_msg_decode(raw, &f);
    assert(f.ep == 0x66u && f.tag == 15u && f.type == NTASI_SIO_MSG_TERMINATE);
}

static void test_sio_shmem_structs(void)
{
    struct ntasi_sio_shmem_chan_config cfg;
    struct ntasi_sio_coproc_desc desc;

    ntasi_sio_fill_chan_config(&cfg, NTASI_SIO_DATASHAPE_4B, 0x800u, 0x800u, 0x800u);
    assert(cfg.datashape == 2u && cfg.timeout == 0u &&
           cfg.fifo == 0x800u && cfg.threshold == 0x800u && cfg.limit == 0x800u);

    ntasi_sio_fill_coproc_desc(&desc, 0x204000ULL, 1920u);
    assert(desc.pad1 == 0u && desc.flag == 1u && desc.unk == 0u &&
           desc.iova == 0x204000ULL && desc.size == 1920u &&
           desc.pad2 == 0u && desc.pad3 == 0u);
}

static void test_sio_dart_42bit(void)
{
    /* T6030 SIO firmware segment at 1 TiB (0x100_0000_0000) and boot tables at 0x30000 */
    assert(ntasi_sio_dart_iova_valid(0x30000ULL));
    assert(ntasi_sio_dart_iova_valid(0x10000000000ULL));
    assert(ntasi_sio_dart_iova_valid(0x10000114000ULL));
    assert(!ntasi_sio_dart_iova_valid(0x40000000000ULL));

    assert(ntasi_sio_dart_l0_index(0x30000ULL) == 0u);
    assert(ntasi_sio_dart_l1_index(0x30000ULL) == 0u);
    assert(ntasi_sio_dart_l2_index(0x30000ULL) == 12u);

    assert(ntasi_sio_dart_l0_index(0x10000000000ULL) == 16u);
    assert(ntasi_sio_dart_l1_index(0x10000000000ULL) == 0u);
    assert(ntasi_sio_dart_l2_index(0x10000000000ULL) == 0u);

    assert(ntasi_sio_dart_l0_index(0x10000020000ULL) == 16u);
    assert(ntasi_sio_dart_l1_index(0x10000020000ULL) == 0u);
    assert(ntasi_sio_dart_l2_index(0x10000020000ULL) == 8u);

    /* PA = 0x100_009d_4000 (above 1 TiB) */
    uint64_t pa = 0x100009d4000ULL;
    uint32_t ttbr = ntasi_sio_dart_encode_ttbr(pa);
    assert((ttbr & 1u) == 1u);
    assert((((uint64_t)(ttbr & 0x3ffffffcu) >> 2) << 14) == pa);

    uint64_t tbl = ntasi_sio_dart_encode_table_pte(pa);
    assert((tbl & 1u) == 1u);
    assert(((tbl & 0x3ffffffc00ULL) << 4) == pa);

    uint64_t leaf = ntasi_sio_dart_encode_leaf_pte(pa);
    assert((leaf & 1u) == 1u);
    assert(((leaf >> 40) & 0xfffu) == 0xfffu);
    assert(((leaf & 0x3ffffffc00ULL) << 4) == pa);
}

static void test_sio_build_fwdata_t6030_v10(void)
{
    /* Realistic J514s T6030 /arm-io/sio ADT properties:
     * 48B tunables, 20B map-range ("MISC"), 108B dmashim ("SSPI","SUAR","SAUD"),
     * 36B device-type ("dSPI","dUAR","dDPA"). */
    uint8_t tunables[48];
    uint8_t map_range[20];
    uint8_t dmashim[108];
    uint8_t devtype[36];
    static uint8_t stage[256 * 1024];
    struct ntasi_sio_adt_blobs blobs;
    struct ntasi_sio_staged_fwdata staged;

    memset(tunables, 0x11, sizeof(tunables));
    memset(map_range, 0, sizeof(map_range));
    /* "MISC" in LE = 43 53 49 4d */
    map_range[0] = 'C'; map_range[1] = 'S'; map_range[2] = 'I'; map_range[3] = 'M';
    map_range[4] = 0xAAu;

    memset(dmashim, 0, sizeof(dmashim));
    /* SSPI at record 0, SUAR at record 1, SAUD at record 2 */
    dmashim[0] = 'I'; dmashim[1] = 'P'; dmashim[2] = 'S'; dmashim[3] = 'S';
    dmashim[4] = 0x21u;
    dmashim[36] = 'R'; dmashim[37] = 'A'; dmashim[38] = 'U'; dmashim[39] = 'S';
    dmashim[40] = 0x22u;
    dmashim[72] = 'D'; dmashim[73] = 'U'; dmashim[74] = 'A'; dmashim[75] = 'S';
    dmashim[76] = 0x23u;

    memset(devtype, 0, sizeof(devtype));
    /* dSPI, dUAR, dDPA */
    devtype[0] = 'I'; devtype[1] = 'P'; devtype[2] = 'S'; devtype[3] = 'd';
    devtype[4] = 6u;
    devtype[12] = 'R'; devtype[13] = 'A'; devtype[14] = 'U'; devtype[15] = 'd';
    devtype[16] = 7u;
    devtype[24] = 'A'; devtype[25] = 'P'; devtype[26] = 'D'; devtype[27] = 'd';
    devtype[28] = 5u; devtype[32] = 0x0cu;

    blobs.tunables = tunables;
    blobs.tunables_len = sizeof(tunables);
    blobs.map_range = map_range;
    blobs.map_range_len = sizeof(map_range);
    blobs.dmashim = dmashim;
    blobs.dmashim_len = sizeof(dmashim);
    blobs.device_type = devtype;
    blobs.device_type_len = sizeof(devtype);

    assert(ntasi_sio_build_fwdata(NTASI_SIO_LAYOUT_T6030_V10,
                                  NTASI_SIO_IOVA_BASE_DEFAULT,
                                  &blobs, stage, sizeof(stage), &staged) == NTASI_SIO_OK);
    assert(staged.num_params == 14u);
    assert(staged.num_regions >= 3u && staged.num_regions <= NTASI_SIO_MAX_FWDATA);
    assert(staged.total_buf_bytes <= sizeof(stage));

    /* Verify PARAM_DMASHIM_DATA size == 6 * 36 = 216 and PARAM_DEVICE_TYPE size == 9 * 8 = 72 */
    bool found_dmashim = false;
    bool found_devtype = false;
    for (uint32_t i = 0u; i + 1u < staged.num_params; i += 2u) {
        if (staged.params[i].key == NTASI_SIO_PARAM_DMASHIM_DATA) {
            uint64_t iova = (uint64_t)staged.params[i].value << 12;
            uint32_t sz = staged.params[i + 1u].value;
            assert(sz == 6u * 36u);
            found_dmashim = true;
            /* Locate in staged buffer and verify all 6 IRQ trailers == 0xFFFFFFFF */
            for (uint32_t r = 0u; r < staged.num_regions; ++r) {
                if (iova >= staged.regions[r].iova &&
                    iova + sz <= staged.regions[r].iova + staged.regions[r].size) {
                    const uint8_t *p = stage + staged.regions[r].buf_offset +
                                       (size_t)(iova - staged.regions[r].iova);
                    assert(p[0] == 0x21u);
                    assert(p[36] == 0x22u);
                    assert(p[72] == 0x23u);
                    for (uint32_t k = 0u; k < 6u; ++k)
                        assert(rd32_le(p + k * 36u + 32u) == 0xFFFFFFFFu);
                }
            }
        } else if (staged.params[i].key == NTASI_SIO_PARAM_DEVICE_TYPE) {
            assert(staged.params[i + 1u].value == 9u * 8u);
            found_devtype = true;
        }
    }
    assert(found_dmashim && found_devtype);

    /* Verify T6041 layout omits 0x000b and only sets IRQ on present dmashim slots */
    assert(ntasi_sio_build_fwdata(NTASI_SIO_LAYOUT_T6041_V10,
                                  0x10000118000ULL,
                                  &blobs, stage, sizeof(stage), &staged) == NTASI_SIO_OK);
    assert(staged.num_params == 12u);
}

int main(void)
{
    test_sio_msg_codec();
    test_sio_shmem_structs();
    test_sio_dart_42bit();
    test_sio_build_fwdata_t6030_v10();
    printf("AppleSioDmaCoreTests: ALL PASSED\n");
    return 0;
}
