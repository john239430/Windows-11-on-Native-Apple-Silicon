/* SPDX-License-Identifier: MIT */
/*
 * AppleMcaAudio MCA + NCO layer.
 *
 * Register values all come from AppleMcaCore / AppleNcoCore, which are
 * host-tested.  This file owns only the *ordering*, which is the part that
 * cannot be unit-tested without hardware and is documented step by step in
 * drivers/AppleMcaAudio/README.md sections 3, 4 and 6.
 */

#include "AppleMcaAudio.h"

/*
 * m1n1's clk_set_mca_muxes() equivalent.  It is only reachable if the optional
 * ninth _CRS window is present; see docs section 3 for why its address cannot
 * be guessed and why absence is fail-open rather than fail-closed.
 */
NTSTATUS AppleMcaProgramClkMuxes(PNTASI_MCA_ADAPTER Adapter)
{
    PVOID base = Adapter->Mapped[NTASI_MCA_RES_CLK_MUX];
    ULONG length = Adapter->MappedLength[NTASI_MCA_RES_CLK_MUX];
    ULONG words;
    ULONG i;

    if (base == NULL || length < sizeof(ULONG)) {
        Adapter->Telemetry.ClkMuxWindowPresent = FALSE;
        return STATUS_NOT_FOUND;
    }

    Adapter->Telemetry.ClkMuxWindowPresent = TRUE;
    words = length / sizeof(ULONG);

    for (i = 0; i < words; i++) {
        ULONG offset = i * sizeof(ULONG);
        ULONG current = AppleMcaRead32(base, offset);

        AppleMcaWrite32(base, offset, ntasi_mca_clk_mux_write_value(current, i));
    }

    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaNcoSetRate(PNTASI_MCA_ADAPTER Adapter, ULONG Channel, ULONG64 Rate)
{
    PVOID nco = Adapter->Mapped[NTASI_MCA_RES_NCO];
    struct ntasi_nco_rate_regs regs;
    ULONG chan_off;
    ULONG ctrl;
    BOOLEAN was_enabled;
    int rc;

    if (nco == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (Channel >= NTASI_NCO_T6020_CHANNELS)
        return STATUS_INVALID_PARAMETER;

    chan_off = ntasi_nco_channel_offset(Channel);
    if (chan_off + NTASI_NCO_CHANNEL_REGSIZE > Adapter->MappedLength[NTASI_MCA_RES_NCO])
        return STATUS_INVALID_PARAMETER;

    {
        ULONG64 ref_hz = Adapter->IsT8103
                             ? NTASI_NCO_T8103_REF_HZ
                             : ((Adapter->NcoRefHz != 0u) ? Adapter->NcoRefHz
                                                          : NTASI_NCO_J414S_REF_HZ);

        rc = ntasi_nco_compute_rate_regs(&Adapter->NcoTables, ref_hz, Rate, &regs);
    }
    if (rc != NTASI_NCO_OK)
        return STATUS_NOT_SUPPORTED;

    /* clk-apple-nco.c disables the channel before touching DIV/INC. */
    ctrl = AppleMcaRead32(nco, chan_off + NTASI_NCO_REG_CTRL);
    was_enabled = (ctrl & NTASI_NCO_CTRL_ENABLE) != 0;
    AppleMcaWrite32(nco, chan_off + NTASI_NCO_REG_CTRL, ctrl & ~NTASI_NCO_CTRL_ENABLE);

    AppleMcaWrite32(nco, chan_off + NTASI_NCO_REG_DIV, regs.div);
    AppleMcaWrite32(nco, chan_off + NTASI_NCO_REG_INC1, regs.inc1);
    AppleMcaWrite32(nco, chan_off + NTASI_NCO_REG_INC2, regs.inc2);
    AppleMcaWrite32(nco, chan_off + NTASI_NCO_REG_ACCINIT, regs.accinit);

    /*
     * Enable unconditionally rather than only restoring the previous state:
     * ps_mcaN is apple,externally-clocked, so the clock must be running before
     * that domain will settle, and this is the only place that starts it.
     */
    (VOID)was_enabled;
    AppleMcaWrite32(nco, chan_off + NTASI_NCO_REG_CTRL,
                    AppleMcaRead32(nco, chan_off + NTASI_NCO_REG_CTRL) |
                        NTASI_NCO_CTRL_ENABLE);

    if (Channel < NTASI_MCA_MAX_CLUSTERS) {
        Adapter->Telemetry.NcoCtrl[Channel] =
            AppleMcaRead32(nco, chan_off + NTASI_NCO_REG_CTRL);
    }

    return STATUS_SUCCESS;
}

VOID AppleMcaNcoDisable(PNTASI_MCA_ADAPTER Adapter, ULONG Channel)
{
    PVOID nco = Adapter->Mapped[NTASI_MCA_RES_NCO];
    ULONG chan_off;

    if (nco == NULL || Channel >= NTASI_NCO_T6020_CHANNELS)
        return;

    chan_off = ntasi_nco_channel_offset(Channel);
    if (chan_off + NTASI_NCO_CHANNEL_REGSIZE > Adapter->MappedLength[NTASI_MCA_RES_NCO])
        return;

    AppleMcaModify32(nco, chan_off + NTASI_NCO_REG_CTRL, NTASI_NCO_CTRL_ENABLE, 0);
}

static ULONG AppleMcaPsForCluster(PNTASI_MCA_ADAPTER Adapter, ULONG Cluster)
{
    if (Adapter->IsT8103) {
        switch (Cluster) {
        case 0: return NTASI_MCA_T8103_PS_MCA0;
        case 1: return NTASI_MCA_T8103_PS_MCA1;
        case 2: return NTASI_MCA_T8103_PS_MCA2;
        case 3: return NTASI_MCA_T8103_PS_MCA3;
        default: return 0;
        }
    }
    if (Adapter->J316s)
        return Cluster < 3u ? NTASI_MCA_J316S_PS_MCA0 + Cluster * 8u : 0;
    if (Adapter->IsT6031) {
        switch (Cluster) {
        case 0: return NTASI_MCA_T6031_PS_MCA0;
        case 1: return NTASI_MCA_T6031_PS_MCA1;
        case 2: return NTASI_MCA_T6031_PS_MCA2;
        default: return 0;
        }
    }
    if (Adapter->IsT6030) {
        switch (Cluster) {
        case 0: return NTASI_MCA_T6030_PS_MCA0;
        case 1: return NTASI_MCA_T6030_PS_MCA1;
        case 2: return NTASI_MCA_T6030_PS_MCA2;
        default: return 0;
        }
    }
    switch (Cluster) {
    case 0: return NTASI_MCA_PS_MCA0;
    case 1: return NTASI_MCA_PS_MCA1;
    case 2: return NTASI_MCA_PS_MCA2;
    default: return 0;
    }
}

/*
 * Bring up one cluster's clock tree, in the only order that works:
 *
 *   1. program and enable the cluster's NCO channel
 *   2. raise ps_mca<cluster>            (needs 1: apple,externally-clocked)
 *   3. SYNCGEN_MCLK_SEL = cluster + 1
 *   4. SYNCGEN_STATUS.EN
 *   5. STATUS.MCLK_EN
 *
 * Steps 3-5 mirror mca_fe_enable_clocks().  Reversing 1 and 2 gives a power
 * domain that never reports ACTIVE, which is the failure this ordering exists
 * to avoid (docs section 2).
 */
NTSTATUS AppleMcaClusterEnableClocks(PNTASI_MCA_ADAPTER Adapter, ULONG Cluster,
                                     ULONG BclkRatio, ULONG SampleRate)
{
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    ULONG cl_off;
    ULONG ps_offset;
    uint32_t mclk_sel = 0;
    uint32_t hi = 0, lo = 0;
    uint64_t nco_rate = 0;
    NTSTATUS status;

    if (clusters == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (Cluster >= Adapter->ClusterCount)
        return STATUS_INVALID_PARAMETER;

    ps_offset = AppleMcaPsForCluster(Adapter, Cluster);
    if (ps_offset == 0)
        return STATUS_INVALID_PARAMETER;

    if (ntasi_mca_nco_rate(BclkRatio, SampleRate, &nco_rate) != NTASI_MCA_OK)
        return STATUS_NOT_SUPPORTED;
    if (ntasi_mca_syncgen_mclk_sel_provider(Cluster, &mclk_sel) != NTASI_MCA_OK)
        return STATUS_INVALID_PARAMETER;
    if (ntasi_mca_syncgen_periods(BclkRatio, &hi, &lo) != NTASI_MCA_OK)
        return STATUS_NOT_SUPPORTED;

    /*
     * Writing SYNCGEN_HI_PERIOD/LO_PERIOD or MCLK_CONF while SYNCGEN_STATUS.EN
     * or STATUS.MCLK_EN is set (or gating an externally-clocked cluster's NCO
     * while ps_mca<Cluster> is ACTIVE) triggers a hardware fabric SError
     * (L2C ACCESS_FAULT on SYNCGEN_HI_PERIOD) on T6030.  If this cluster is
     * already powered, cleanly quiesce SYNCGEN/MCLK, lower ps_mca<Cluster>,
     * and disable its NCO before reprogramming.
     */
    if (AppleMcaPmgrIsActive(Adapter, ps_offset)) {
        AppleMcaClusterDisableClocks(Adapter, Cluster);
    }

    /* 1 */
    status = AppleMcaNcoSetRate(Adapter, Cluster, nco_rate);
    if (!NT_SUCCESS(status))
        return status;

    /* 2 */
    status = AppleMcaPmgrRaise(Adapter, ps_offset);
    if (!NT_SUCCESS(status)) {
        AppleMcaNcoDisable(Adapter, Cluster);
        return status;
    }

    cl_off = ntasi_mca_cluster_offset(Cluster);

    /* Ensure SYNCGEN and MCLK are disabled before updating period/divider regs. */
    if ((AppleMcaRead32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_STATUS) &
         NTASI_MCA_SYNCGEN_STATUS_EN) != 0u) {
        AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_STATUS,
                         NTASI_MCA_SYNCGEN_STATUS_EN, 0);
    }
    if ((AppleMcaRead32(clusters, cl_off + NTASI_MCA_REG_STATUS) &
         NTASI_MCA_STATUS_MCLK_EN) != 0u) {
        AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_STATUS,
                         NTASI_MCA_STATUS_MCLK_EN, 0);
    }

    /* FSYNC duty cycle and MCLK divider (mca_fe_hw_params). */
    AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_HI_PERIOD, hi);
    AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_LO_PERIOD, lo);
    AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_MCLK_CONF,
                    ntasi_mca_mclk_conf_value(1));

    /* 3, 4, 5 */
    AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_MCLK_SEL, mclk_sel);
    AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_STATUS,
                     NTASI_MCA_SYNCGEN_STATUS_EN, NTASI_MCA_SYNCGEN_STATUS_EN);
    AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_STATUS, NTASI_MCA_STATUS_MCLK_EN,
                     NTASI_MCA_STATUS_MCLK_EN);

    if (Cluster < NTASI_MCA_MAX_CLUSTERS) {
        Adapter->Telemetry.ClusterStatus[Cluster] =
            AppleMcaRead32(clusters, cl_off + NTASI_MCA_REG_STATUS);
        Adapter->Telemetry.SyncgenStatus[Cluster] =
            AppleMcaRead32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_STATUS);
    }

    return STATUS_SUCCESS;
}

VOID AppleMcaClusterDisableClocks(PNTASI_MCA_ADAPTER Adapter, ULONG Cluster)
{
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    ULONG cl_off;
    ULONG ps_offset;

    if (clusters == NULL || Cluster >= Adapter->ClusterCount)
        return;

    cl_off = ntasi_mca_cluster_offset(Cluster);
    ps_offset = AppleMcaPsForCluster(Adapter, Cluster);

    /*
     * Only touch cluster MMIO while its PMGR power domain is ACTIVE; touching a
     * power-gated cluster causes a fabric SError.  Lower ps_mca<Cluster> (and
     * wait for ACTUAL_PS to settle) BEFORE disabling the NCO channel, because
     * ps_mca0..3 are apple,externally-clocked.
     */
    if (ps_offset != 0 && AppleMcaPmgrIsActive(Adapter, ps_offset)) {
        AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_PORT_ENABLES,
                         NTASI_MCA_PORT_ENABLES_CLOCKS, 0);
        AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_SYNCGEN_STATUS,
                         NTASI_MCA_SYNCGEN_STATUS_EN, 0);
        AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_STATUS,
                         NTASI_MCA_STATUS_MCLK_EN, 0);
        (VOID)AppleMcaPmgrLower(Adapter, ps_offset);
    }

    AppleMcaNcoDisable(Adapter, Cluster);
}

/*
 * Configure the SERDES and DMA-adapter registers for the two speaker clusters.
 * This programs the data path but does NOT enable a SERDES and does NOT start
 * the DMA -- mca_fe_trigger's SERDES_STATUS.EN write and the ADMAC start bit are
 * the only things that make the link live, and they belong to the render path.
 */
NTSTATUS AppleMcaConfigureSpeakerLink(PNTASI_MCA_ADAPTER Adapter, ULONG SampleRate,
                                      ULONG SampleWidth)
{
    static const ULONG j414s_clusters[2] = {
        NTASI_MCA_J414S_SPEAKER_CLUSTER_LEFT,
        NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT,
    };
    static const ULONG j414s_masks[2] = {
        NTASI_MCA_J414S_TDM_MASK_LEFT,
        NTASI_MCA_J414S_TDM_MASK_RIGHT,
    };
    static const ULONG quad_masks[2] = {
        0x05u, /* slots 0, 2 */
        0x0au, /* slots 1, 3 */
    };
    static const ULONG t8103_clusters[1] = {
        NTASI_MCA_T8103_SPEAKER_CLUSTER,
    };
    static const ULONG t8103_masks[1] = {
        0x03u,
    };
    const ULONG amp_count = AppleMcaTas2764AmpCount(Adapter);
    const ULONG *clusters_used = Adapter->IsT8103 ? t8103_clusters : j414s_clusters;
    const ULONG *tdm_masks = Adapter->IsT8103 ? t8103_masks
                                              : (amp_count == 4u ? quad_masks : j414s_masks);
    const ULONG cluster_count = Adapter->IsT8103 ? 1u : 2u;
    const ULONG bclk_ratio = Adapter->IsT8103 ? NTASI_MCA_J414S_BCLK_RATIO_PRIMARY
                                              : NTASI_MCA_J414S_BCLK_RATIO_SECONDARY;
    const ULONG tdm_chans = Adapter->IsT8103 ? NTASI_TAS5770_J313_AMP_COUNT
                                             : (amp_count / 2u);
    const ULONG dma_chans = Adapter->IsT8103 ? NTASI_TAS5770_J313_AMP_COUNT
                                             : amp_count;
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    PVOID sw = Adapter->Mapped[NTASI_MCA_RES_MCA_SWITCH];
    ULONG i;

    if (clusters == NULL || sw == NULL)
        return STATUS_DEVICE_NOT_READY;

    for (i = 0; i < cluster_count; i++) {
        ULONG cl = clusters_used[i];
        ULONG cl_off = ntasi_mca_cluster_offset(cl);
        ULONG tx_base = cl_off + NTASI_MCA_CLUSTER_TX_OFF;
        uint32_t conf_mask = 0, conf_value = 0;
        uint32_t slotmask[4];
        uint32_t adapter_value = 0;
        uint32_t slots = 0, fe_mask = 0;
        uint32_t data_sel = 0, clock_sel = 0;
        NTSTATUS status;

        if (cl >= Adapter->ClusterCount)
            return STATUS_INVALID_DEVICE_STATE;

        status = AppleMcaClusterEnableClocks(Adapter, cl, bclk_ratio, SampleRate);
        if (!NT_SUCCESS(status))
            return status;

        if (ntasi_mca_fe_tdm_params(bclk_ratio, &slots, &fe_mask) != NTASI_MCA_OK)
            return STATUS_NOT_SUPPORTED;

        if (ntasi_mca_serdes_conf(cl, slots, NTASI_MCA_J414S_SLOT_WIDTH, true, &conf_mask,
                                  &conf_value) != NTASI_MCA_OK)
            return STATUS_NOT_SUPPORTED;

        AppleMcaModify32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_CONF, conf_mask,
                         conf_value);

        /* I2S: BITSTART = 1 (mca_fe_set_fmt). */
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_BITSTART, 1);

        /* Four slot-mask words, two of them inverted. */
        ntasi_mca_tx_slotmask_words(tdm_masks[i], tdm_chans, slotmask);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x0,
                        slotmask[0]);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x4,
                        slotmask[1]);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x8,
                        slotmask[2]);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0xc,
                        slotmask[3]);

        /* DMA adapter A, because this is the TXA (playback) unit. */
        if (ntasi_mca_dma_adapter_value(dma_chans, SampleWidth,
                                        &adapter_value) != NTASI_MCA_OK)
            return STATUS_NOT_SUPPORTED;
        AppleMcaWrite32(sw, ntasi_mca_dma_adapter_a_offset(cl), adapter_value);

        /*
         * Port routing: this cluster's port takes its data and clocks from
         * this cluster's frontend (mca_be_startup).
         *
         * PORT_ENABLES_TX_DATA IS NOT SET HERE, and that is a correction, not
         * a simplification.  This function runs during PrepareHardware, before
         * any opt-in has been read and before the thermal supervisor can
         * possibly be armed -- so setting the bit that connects the transmit
         * SERDES to the amplifier pins here left the pin path open from device
         * start, with nothing but "the SERDES is not enabled yet" between the
         * amplifiers and whatever the transmit unit would later carry.
         *
         * The reference sets it in mca_be_startup(), which ALSA only calls
         * when a stream is actually starting; hoisting it into device init was
         * this driver's own change and it undid the property the render path
         * is built around.  It now belongs to
         * ntasi_mca_render_build_port_connect(), which requires an
         * authorisation token and is compiled out entirely in bring-up phase 1.
         *
         * PORT_ENABLES_CLOCKS stays: the I/V sense capture runs on this link's
         * bit clock (mca0a carries internal-bclk-loopback) and needs it from
         * device start, and clocks alone carry no audio.
         */
        /*
         * Port routing (mca_be_startup): on T8103 (J313), use cluster `cl`
         * directly (`NTASI_MCA_T8103_SPEAKER_CLUSTER`). On MacBook Pro 14"
         * (J314/J414/J514), frontend cluster 0 (mca0 TXA0/RXA0) drives BOTH
         * backend ports (port 0 left 3 amps, port 1 right 3 amps).
         */
        {
            ULONG fe_cl = Adapter->IsT8103 ? cl : NTASI_MCA_J414S_SPEAKER_CLUSTER_LEFT;

            if (ntasi_mca_port_data_sel_txa(fe_cl, &data_sel) != NTASI_MCA_OK ||
                ntasi_mca_port_clock_sel(fe_cl, &clock_sel) != NTASI_MCA_OK)
                return STATUS_INVALID_PARAMETER;
        }

        {
            ntasi_mca_render_write disconnect;

            ntasi_mca_render_build_port_disable(&ntasi_mca_j414s_render,
                                                &disconnect);

            if (Adapter->IsT8103) {
                static const ULONG t8103_ports[2] = {
                    NTASI_MCA_T8103_SPEAKER_PORT_LEFT,
                    NTASI_MCA_T8103_SPEAKER_PORT_RIGHT,
                };
                ULONG p;

                /* Power & clock mca0 (Left speaker pin0); mca1 (Right speaker pin1) is already up. */
                status = AppleMcaClusterEnableClocks(Adapter, NTASI_MCA_T8103_SPEAKER_PORT_LEFT,
                                                     bclk_ratio, SampleRate);
                if (!NT_SUCCESS(status))
                    return status;

                for (p = 0; p < RTL_NUMBER_OF(t8103_ports); p++) {
                    ULONG port_off = ntasi_mca_cluster_offset(t8103_ports[p]);

                    AppleMcaWrite32(clusters, port_off + NTASI_MCA_REG_PORT_DATA_SEL, data_sel);
                    AppleMcaWrite32(clusters, port_off + NTASI_MCA_REG_PORT_CLOCK_SEL, clock_sel);
                    AppleMcaModify32(clusters, port_off + NTASI_MCA_REG_PORT_ENABLES,
                                     NTASI_MCA_PORT_ENABLES_CLOCKS, NTASI_MCA_PORT_ENABLES_CLOCKS);
                    AppleMcaModify32(clusters, port_off + disconnect.offset,
                                     disconnect.mask, disconnect.value);
                }
            } else {
                AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_PORT_DATA_SEL, data_sel);
                AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_PORT_CLOCK_SEL, clock_sel);
                AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_PORT_ENABLES,
                                 NTASI_MCA_PORT_ENABLES_CLOCKS, NTASI_MCA_PORT_ENABLES_CLOCKS);
                AppleMcaModify32(clusters, cl_off + disconnect.offset,
                                 disconnect.mask, disconnect.value);
            }
        }

        /* Mask every cluster interrupt: this driver runs without an AIC line.
         * See README.md "No interrupt by design". */
        AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_INTMASK, 0xFFFFFFFFu);
    }

    return STATUS_SUCCESS;
}
