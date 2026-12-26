/* SPDX-License-Identifier: MIT */
/*
 * AppleMcaAudio hardware layer: MMIO accessors, pmgr_east power sequencing,
 * pinctrl_ap GPIO, and PASEMI I2C transfers.
 *
 * The I2C command-word encoding is not reimplemented here: it comes from
 * ../AppleI2c/AppleI2cCore.c, which is already host-tested against m1n1's
 * src/i2c.c.  This file is only the transport loop around it.
 */

#include "AppleMcaAudio.h"
#include "../AppleI2c/AppleI2cCore.h"

ULONG AppleMcaRead32(PVOID Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset));
}

VOID AppleMcaWrite32(PVOID Base, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset), Value);
}

VOID AppleMcaModify32(PVOID Base, ULONG Offset, ULONG Mask, ULONG Value)
{
    ULONG current = AppleMcaRead32(Base, Offset);

    AppleMcaWrite32(Base, Offset, (current & ~Mask) | (Value & Mask));
}

/* -------------------------------------------------------------- PMGR ---- */

static BOOLEAN AppleMcaPmgrTranslateOffset(PNTASI_MCA_ADAPTER Adapter, ULONG Offset,
                                           ULONG *WindowOffset)
{
    ULONG base;
    ULONG rel;

    base = Adapter->IsT8103 ? 0u : Adapter->PmgrWindowBaseOffset;
    if (Offset < base)
        return FALSE;
    rel = Offset - base;
    if (rel + sizeof(ULONG) > Adapter->MappedLength[NTASI_MCA_RES_PMGR_EAST])
        return FALSE;
    *WindowOffset = rel;
    return TRUE;
}

/*
 * Raise one pmgr_east power domain to PS_ACTIVE and wait for ACTUAL_PS to
 * follow.  Note the ordering constraint documented in
 * drivers/AppleMcaAudio/README.md section 2: ps_mca0..3 carry
 * apple,externally-clocked, so their NCO must already be running or this poll
 * will never settle.  AppleMcaPowerUpChain() therefore does NOT raise them --
 * AppleMcaClusterEnableClocks() does, after the clock is up.
 */
static PVOID AppleMcaPmgrBase(PNTASI_MCA_ADAPTER Adapter, ULONG WindowOffset)
{
    ULONG length;

    if (!Adapter->HardwareResourcesReady)
        return NULL;
    length = Adapter->MappedLength[NTASI_MCA_RES_PMGR_EAST];
    if (WindowOffset > length || length - WindowOffset < sizeof(ULONG))
        return NULL;
    return Adapter->Mapped[NTASI_MCA_RES_PMGR_EAST];
}

BOOLEAN AppleMcaPmgrIsActive(PNTASI_MCA_ADAPTER Adapter, ULONG Offset)
{
    PVOID pmgr;
    ULONG window_offset = 0;
    ULONG value;

    if (!Adapter->IsT8103 && Offset < Adapter->PmgrWindowBaseOffset)
        return TRUE;

    if (!AppleMcaPmgrTranslateOffset(Adapter, Offset, &window_offset))
        return FALSE;

    pmgr = AppleMcaPmgrBase(Adapter, window_offset);
    if (pmgr == NULL)
        return FALSE;

    value = AppleMcaRead32(pmgr, window_offset);
    return (((value & NTASI_MCA_PMGR_ACTUAL_PS_MASK) >> NTASI_MCA_PMGR_ACTUAL_PS_SHIFT) ==
            NTASI_MCA_PMGR_PS_ACTIVE)
               ? TRUE
               : FALSE;
}

NTSTATUS AppleMcaPmgrRaise(PNTASI_MCA_ADAPTER Adapter, ULONG Offset)
{
    PVOID pmgr;
    ULONG window_offset = 0;
    ULONG waited = 0;
    ULONG value;

    /*
     * When the PMGR _CRS window is sliced above ps_sio (e.g. J514s starts at
     * +0x1F8 to stay disjoint from KBL0 at +0x1B8/+0x1D8), ps_sio is already
     * permanently active via KBL0/UART/iBoot and outside our aperture.
     */
    if (!Adapter->IsT8103 && Offset < Adapter->PmgrWindowBaseOffset)
        return STATUS_SUCCESS;

    if (!AppleMcaPmgrTranslateOffset(Adapter, Offset, &window_offset)) {
        Adapter->Telemetry.PmgrFailedOffset = Offset;
        return STATUS_INVALID_PARAMETER;
    }

    pmgr = AppleMcaPmgrBase(Adapter, window_offset);
    if (pmgr == NULL)
        return STATUS_DEVICE_NOT_READY;

    value = AppleMcaRead32(pmgr, window_offset);
    if (((value & NTASI_MCA_PMGR_ACTUAL_PS_MASK) >> NTASI_MCA_PMGR_ACTUAL_PS_SHIFT) ==
        NTASI_MCA_PMGR_PS_ACTIVE) {
        return STATUS_SUCCESS; /* already up: iBoot or a previous start */
    }

    AppleMcaModify32(pmgr, window_offset,
                     NTASI_MCA_PMGR_AUTO_ENABLE | NTASI_MCA_PMGR_WAS_CLKGATED |
                         NTASI_MCA_PMGR_WAS_PWRGATED | NTASI_MCA_PMGR_TARGET_PS_MASK,
                     NTASI_MCA_PMGR_PS_ACTIVE);

    for (;;) {
        value = AppleMcaRead32(pmgr, window_offset);
        if (((value & NTASI_MCA_PMGR_ACTUAL_PS_MASK) >> NTASI_MCA_PMGR_ACTUAL_PS_SHIFT) ==
            NTASI_MCA_PMGR_PS_ACTIVE) {
            return STATUS_SUCCESS;
        }

        if (waited >= NTASI_MCA_PMGR_TIMEOUT_US) {
            Adapter->Telemetry.PmgrFailedOffset = Offset;
            return STATUS_IO_TIMEOUT;
        }

        KeStallExecutionProcessor(10);
        waited += 10;
    }
}

NTSTATUS AppleMcaPmgrLower(PNTASI_MCA_ADAPTER Adapter, ULONG Offset)
{
    PVOID pmgr;
    ULONG window_offset = 0;
    ULONG waited = 0;
    ULONG value;

    if (!Adapter->IsT8103 && Offset < Adapter->PmgrWindowBaseOffset)
        return STATUS_SUCCESS;

    if (!AppleMcaPmgrTranslateOffset(Adapter, Offset, &window_offset))
        return STATUS_INVALID_PARAMETER;

    pmgr = AppleMcaPmgrBase(Adapter, window_offset);
    if (pmgr == NULL)
        return STATUS_DEVICE_NOT_READY;

    value = AppleMcaRead32(pmgr, window_offset);
    if (((value & NTASI_MCA_PMGR_ACTUAL_PS_MASK) >> NTASI_MCA_PMGR_ACTUAL_PS_SHIFT) ==
        NTASI_MCA_PMGR_PS_PWRGATE) {
        return STATUS_SUCCESS;
    }

    AppleMcaModify32(pmgr, window_offset,
                     NTASI_MCA_PMGR_AUTO_ENABLE | NTASI_MCA_PMGR_WAS_CLKGATED |
                         NTASI_MCA_PMGR_WAS_PWRGATED | NTASI_MCA_PMGR_TARGET_PS_MASK,
                     NTASI_MCA_PMGR_PS_PWRGATE);

    /*
     * Poll for ACTUAL_PS to settle before returning so callers disabling an
     * apple,externally-clocked domain (ps_mca0..3) do not gate its NCO clock
     * while the PMGR transition is still in flight.
     */
    for (;;) {
        value = AppleMcaRead32(pmgr, window_offset);
        if (((value & NTASI_MCA_PMGR_ACTUAL_PS_MASK) >> NTASI_MCA_PMGR_ACTUAL_PS_SHIFT) ==
            NTASI_MCA_PMGR_PS_PWRGATE) {
            return STATUS_SUCCESS;
        }

        if (waited >= NTASI_MCA_PMGR_TIMEOUT_US) {
            Adapter->Telemetry.PmgrFailedOffset = Offset;
            return STATUS_IO_TIMEOUT;
        }

        KeStallExecutionProcessor(10);
        waited += 10;
    }
}

/*
 * The parent chain, in dependency order (docs section 2):
 *   ps_sio -> ps_audio_p -> ps_sio_adma, plus the two I2C buses.
 * ps_mca0..3 are deliberately excluded: see AppleMcaPmgrRaise's comment.
 */
NTSTATUS AppleMcaPowerUpChain(PNTASI_MCA_ADAPTER Adapter)
{
    static const ULONG j414s_chain[] = {
        NTASI_MCA_PS_SIO,
        NTASI_MCA_PS_AUDIO_P,
        NTASI_MCA_PS_SIO_ADMA,
        NTASI_MCA_PS_I2C1,
        NTASI_MCA_PS_I2C3,
    };
    static const ULONG t6030_chain[] = {
        NTASI_MCA_T6030_PS_SIO,
        NTASI_MCA_T6030_PS_AUDIO_P,
        NTASI_MCA_T6030_PS_SIO_ADMA,
        NTASI_MCA_T6030_PS_I2C1,
        NTASI_MCA_T6030_PS_I2C3,
    };
    static const ULONG t6031_chain[] = {
        NTASI_MCA_T6031_PS_SIO,
        NTASI_MCA_T6031_PS_AUDIO_P,
        NTASI_MCA_T6031_PS_SIO_ADMA,
        NTASI_MCA_T6031_PS_I2C1,
        NTASI_MCA_T6031_PS_I2C3,
    };
    static const ULONG t8103_chain[] = {
        NTASI_MCA_T8103_PS_SIO_BUSIF,
        NTASI_MCA_T8103_PS_SIO,
        NTASI_MCA_T8103_PS_AUDIO_P,
        NTASI_MCA_T8103_PS_SIO_ADMA,
        NTASI_MCA_T8103_PS_I2C1,
        NTASI_MCA_T8103_PS_I2C3,
    };
    static const ULONG j316s_chain[] = {
        NTASI_MCA_J316S_PS_SIO,
        NTASI_MCA_J316S_PS_AUDIO_P,
        NTASI_MCA_J316S_PS_SIO_ADMA,
        /* T600x SIO-DART is virtual. Both banks depend on SIO_CPU,
         * whose other parents are SIO, AUDIO_P, SPI_P and UART_P.
         * The old firmware property points at PMGR mini, not a gate. */
        NTASI_MCA_J316S_PS_SPI_P,
        NTASI_MCA_J316S_PS_UART_P,
        NTASI_MCA_J316S_PS_SIO_CPU,
    };
    const ULONG *chain = Adapter->J316s ? j316s_chain :
                         Adapter->IsT8103 ? t8103_chain :
                         Adapter->IsT6031 ? t6031_chain :
                         Adapter->IsT6030 ? t6030_chain : j414s_chain;
    const ULONG count = Adapter->J316s ? RTL_NUMBER_OF(j316s_chain) :
                        Adapter->IsT8103 ? RTL_NUMBER_OF(t8103_chain) :
                        Adapter->IsT6031 ? RTL_NUMBER_OF(t6031_chain) :
                        Adapter->IsT6030 ? RTL_NUMBER_OF(t6030_chain) :
                                           RTL_NUMBER_OF(j414s_chain);
    ULONG i;

    for (i = 0; i < count; i++) {
        ULONG window_offset = 0;

        if (!Adapter->IsT8103 && chain[i] < Adapter->PmgrWindowBaseOffset) {
            Adapter->Telemetry.PmgrBefore[i] = 0x000000FFu;
            continue;
        }
        if (AppleMcaPmgrTranslateOffset(Adapter, chain[i], &window_offset)) {
            PVOID pmgr = AppleMcaPmgrBase(Adapter, window_offset);
            if (pmgr == NULL)
                return STATUS_DEVICE_NOT_READY;
            Adapter->Telemetry.PmgrBefore[i] = AppleMcaRead32(pmgr, window_offset);
        } else {
            Adapter->Telemetry.PmgrBefore[i] = 0x000000FFu;
        }
    }

    for (i = 0; i < count; i++) {
        ULONG window_offset = 0;
        NTSTATUS status = AppleMcaPmgrRaise(Adapter, chain[i]);

        if (!Adapter->IsT8103 && chain[i] < Adapter->PmgrWindowBaseOffset) {
            Adapter->Telemetry.PmgrAfter[i] = 0x000000FFu;
        } else if (AppleMcaPmgrTranslateOffset(Adapter, chain[i], &window_offset)) {
            PVOID pmgr = AppleMcaPmgrBase(Adapter, window_offset);
            Adapter->Telemetry.PmgrAfter[i] =
                (pmgr != NULL) ? AppleMcaRead32(pmgr, window_offset) : 0x000000FFu;
        } else {
            Adapter->Telemetry.PmgrAfter[i] = 0x000000FFu;
        }
        if (!NT_SUCCESS(status))
            return status;
    }

    return STATUS_SUCCESS;
}

VOID AppleMcaPowerDownChain(PNTASI_MCA_ADAPTER Adapter)
{
    /* J316s may have inherited a SIO owner even when its DART refuses us. */
    if (Adapter->J316s)
        return;
    /* Reverse order of the raise, and only the leaves we own. */
    if (Adapter->IsT8103) {
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T8103_PS_I2C3);
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T8103_PS_I2C1);
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T8103_PS_SIO_ADMA);
        return;
    }
    if (Adapter->IsT6031) {
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T6031_PS_I2C3);
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T6031_PS_I2C1);
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T6031_PS_SIO_ADMA);
        return;
    }
    if (Adapter->IsT6030) {
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T6030_PS_I2C3);
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T6030_PS_I2C1);
        (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_T6030_PS_SIO_ADMA);
        return;
    }
    (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_PS_I2C3);
    (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_PS_I2C1);
    (VOID)AppleMcaPmgrLower(Adapter, NTASI_MCA_PS_SIO_ADMA);
    /*
     * ps_audio_p and ps_sio are shared with UART/SPI/FPWM consumers
     * (t602x-pmgr.dtsi: ps_sio_cpu lists ps_uart_p, ps_spi_p, ps_audio_p), so
     * this driver must not gate them: doing so would take the debug UART and
     * the keyboard backlight down with it.
     */
}

/* -------------------------------------------------------------- GPIO ---- */

/*
 * There are TWO pin controllers in play.  The speaker shutdown line is
 * pinctrl_ap pin 57; the CS42L84's reset line is pinctrl_NUB pin 8.  They have
 * identical register models and completely different address spaces, so a call
 * that names the wrong block writes a real pin on the wrong controller.  The
 * block is therefore an explicit argument rather than an implicit default.
 */
NTSTATUS AppleMcaGpioSetOutputOn(PNTASI_MCA_ADAPTER Adapter, ULONG ResourceIndex,
                                 ULONG Pin, BOOLEAN High)
{
    PVOID gpio;
    ULONG offset;
    ULONG value;

    if (ResourceIndex >= NTASI_MCA_RES_MAX)
        return STATUS_INVALID_PARAMETER;
    if (!Adapter->HardwareResourcesReady)
        return STATUS_DEVICE_NOT_READY;

    gpio = Adapter->Mapped[ResourceIndex];
    if (gpio == NULL)
        return STATUS_DEVICE_NOT_READY;

    if (Adapter->J316s) {
        /* Each shared mapping covers exactly one pin. AP178 can only
         * assert speaker shutdown. NUB4 resets the CS42L84. */
        if (!((ResourceIndex == NTASI_MCA_RES_GPIO_AP &&
               Pin == NTASI_MCA_J316S_GPIO_SPEAKER_SDZ && !High) ||
              (ResourceIndex == NTASI_MCA_RES_GPIO_NUB &&
               Pin == NTASI_MCA_J316S_GPIO_NUB_JACK_RESET)))
            return STATUS_INVALID_PARAMETER;
        if (Adapter->MappedLength[ResourceIndex] < sizeof(ULONG))
            return STATUS_INVALID_PARAMETER;
        offset = 0;
    } else {
        if (Adapter->MappedLength[ResourceIndex] < sizeof(ULONG) ||
            Pin > (Adapter->MappedLength[ResourceIndex] - sizeof(ULONG)) /
                      NTASI_MCA_GPIO_REG_STRIDE)
            return STATUS_INVALID_PARAMETER;
        offset = Pin * NTASI_MCA_GPIO_REG_STRIDE;
    }

    value = AppleMcaRead32(gpio, offset);

    /* Take the pin off any peripheral mux, drive it as a plain output. */
    value &= ~(NTASI_MCA_GPIO_MODE_MASK | NTASI_MCA_GPIO_PERIPH_MASK |
               NTASI_MCA_GPIO_DATA_MASK);
    value |= (NTASI_MCA_GPIO_MODE_OUTPUT << NTASI_MCA_GPIO_MODE_SHIFT) &
             NTASI_MCA_GPIO_MODE_MASK;
    if (High)
        value |= NTASI_MCA_GPIO_DATA_MASK;

    AppleMcaWrite32(gpio, offset, value);
    if (Adapter->J316s &&
        ((AppleMcaRead32(gpio, offset) ^ value) &
         (NTASI_MCA_GPIO_MODE_MASK | NTASI_MCA_GPIO_PERIPH_MASK |
          NTASI_MCA_GPIO_DATA_MASK)) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaGpioSetOutput(PNTASI_MCA_ADAPTER Adapter, ULONG Pin, BOOLEAN High)
{
    return AppleMcaGpioSetOutputOn(Adapter, NTASI_MCA_RES_GPIO_AP, Pin, High);
}

/* --------------------------------------------------------------- I2C ---- */

#define MCA_I2C_SMSTA_ERROR ((1u << 25) | (1u << 24) | (1u << 23) | \
                             (1u << 22) | (1u << 21) | (1u << 6))
#define MCA_I2C_CTL_UNJAM   (1u << 8)
#define MCA_I2C_CTL_ENABLE  (1u << 11)
#define MCA_I2C_REG_REV     0x28u
#define MCA_I2C_REG_IMASK   0x18u

VOID AppleMcaI2cInitializeJack(PVOID Bus)
{
    /* i2c2 uses the live arm-io 24 MHz clock. 24 MHz / (16 * 15) = 100 kHz. */
    ULONG ctl = NTASI_I2C_CTL_CLEAR_FIFOS | MCA_I2C_CTL_UNJAM | 15u;

    if (AppleMcaRead32(Bus, MCA_I2C_REG_REV) >= 6u)
        ctl |= MCA_I2C_CTL_ENABLE;
    AppleMcaWrite32(Bus, MCA_I2C_REG_IMASK, 0);
    AppleMcaWrite32(Bus, NTASI_I2C_REG_CTL, ctl);
    AppleMcaWrite32(Bus, NTASI_I2C_REG_SMSTA, NTASI_I2C_SMSTA_CLEAR_ALL);
}

static NTSTATUS AppleMcaI2cWaitIdle(PVOID base)
{
    ULONG waited = 0;

    for (;;) {
        ULONG status = AppleMcaRead32(base, NTASI_I2C_REG_SMSTA);

        if ((status & MCA_I2C_SMSTA_ERROR) != 0u) {
            AppleMcaWrite32(base, NTASI_I2C_REG_SMSTA, NTASI_I2C_SMSTA_CLEAR_ALL);
            return STATUS_IO_DEVICE_ERROR;
        }
        if (ntasi_i2c_status_xfer_ended(status)) {
            /* write-1-to-clear */
            AppleMcaWrite32(base, NTASI_I2C_REG_SMSTA, NTASI_I2C_SMSTA_CLEAR_ALL);
            return STATUS_SUCCESS;
        }

        if (waited >= 5000u)
            return STATUS_IO_TIMEOUT;

        KeStallExecutionProcessor(10);
        waited += 10;
    }
}

static VOID AppleMcaI2cReset(PVOID base)
{
    AppleMcaWrite32(base, NTASI_I2C_REG_SMSTA, NTASI_I2C_SMSTA_CLEAR_ALL);
    AppleMcaModify32(base, NTASI_I2C_REG_CTL, NTASI_I2C_CTL_CLEAR_FIFOS,
                     NTASI_I2C_CTL_CLEAR_FIFOS);
}

NTSTATUS AppleMcaI2cWrite(PVOID I2cBase, UCHAR Address, const UCHAR *Bytes, ULONG Count)
{
    uint32_t word;
    ULONG i;
    int rc;

    if (I2cBase == NULL || Bytes == NULL || Count == 0)
        return STATUS_INVALID_PARAMETER;

    AppleMcaI2cReset(I2cBase);

    rc = ntasi_i2c_mtxfifo_start_word(Address, false, &word);
    if (rc != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, word);

    for (i = 0; i < Count; i++) {
        word = ntasi_i2c_mtxfifo_data_word(Bytes[i], (i + 1 == Count));
        AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, word);
    }

    return AppleMcaI2cWaitIdle(I2cBase);
}

/*
 * Read `Count` bytes starting at an `AddressBytes`-wide register index.
 *
 * The TAS2764 has an 8-bit paged register index; the CS42L84 has a flat 16-bit
 * one, big-endian on the wire.  Both are the same transfer shape -- write the
 * index without a STOP, repeated START, read -- so they share this routine and
 * the two public wrappers below differ only in how wide the index is.  Getting
 * the width wrong on the CS42L84 addresses the wrong register and reads a
 * plausible value, which is exactly the class of bug this driver keeps hitting.
 */
static NTSTATUS AppleMcaI2cReadIndexed(PVOID I2cBase, UCHAR Address, ULONG Reg,
                                       ULONG AddressBytes, UCHAR *Value, ULONG Count)
{
    uint32_t words[2];
    uint32_t word;
    NTSTATUS status;
    ULONG i;
    int rc;

    if (I2cBase == NULL || Value == NULL || Count == 0u || Count > 8u)
        return STATUS_INVALID_PARAMETER;
    if (AddressBytes == 0u || AddressBytes > 2u)
        return STATUS_INVALID_PARAMETER;

    AppleMcaI2cReset(I2cBase);
    rc = ntasi_i2c_mtxfifo_start_word(Address, false, &word);
    if (rc != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, word);

    for (i = 0; i < AddressBytes; i++) {
        ULONG shift = (AddressBytes - 1u - i) * 8u;

        AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO,
                        ntasi_i2c_mtxfifo_data_word((uint8_t)((Reg >> shift) & 0xFFu),
                                                    false));
    }

    rc = ntasi_i2c_build_read_request(Address, Count, words);
    if (rc != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, words[0]);
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, words[1]);

    status = AppleMcaI2cWaitIdle(I2cBase);
    if (!NT_SUCCESS(status))
        return status;

    for (i = 0; i < Count; i++) {
        uint8_t byte = 0;
        bool empty = true;
        ULONG waited = 0;

        for (;;) {
            ntasi_i2c_mrxfifo_decode(AppleMcaRead32(I2cBase, NTASI_I2C_REG_MRXFIFO),
                                     &byte, &empty);
            if (!empty)
                break;
            if (waited >= 10000u)
                return STATUS_IO_TIMEOUT;
            KeStallExecutionProcessor(10);
            waited += 10;
        }
        Value[i] = byte;
    }

    return STATUS_SUCCESS;
}

/* Flat 16-bit register index, big-endian on the wire: the CS42L84. */
NTSTATUS AppleMcaI2cWriteReg16(PVOID I2cBase, UCHAR Address, USHORT Reg, UCHAR Value)
{
    UCHAR payload[3];

    payload[0] = (UCHAR)((Reg >> 8) & 0xFFu);
    payload[1] = (UCHAR)(Reg & 0xFFu);
    payload[2] = Value;
    return AppleMcaI2cWrite(I2cBase, Address, payload, 3);
}

NTSTATUS AppleMcaI2cReadReg16(PVOID I2cBase, UCHAR Address, USHORT Reg, UCHAR *Value,
                              ULONG Count)
{
    return AppleMcaI2cReadIndexed(I2cBase, Address, Reg, 2u, Value, Count);
}

NTSTATUS AppleMcaI2cReadReg(PVOID I2cBase, UCHAR Address, UCHAR Reg, UCHAR *Value)
{
    uint32_t words[2];
    uint32_t word;
    NTSTATUS status;
    uint8_t byte = 0;
    bool empty = true;
    ULONG waited = 0;
    int rc;

    if (I2cBase == NULL || Value == NULL)
        return STATUS_INVALID_PARAMETER;

    /* Address phase: write the register index without a STOP. */
    AppleMcaI2cReset(I2cBase);
    rc = ntasi_i2c_mtxfifo_start_word(Address, false, &word);
    if (rc != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, word);
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO,
                    ntasi_i2c_mtxfifo_data_word(Reg, false));

    /* Read phase: repeated START, then a one-byte READ with STOP. */
    rc = ntasi_i2c_build_read_request(Address, 1, words);
    if (rc != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, words[0]);
    AppleMcaWrite32(I2cBase, NTASI_I2C_REG_MTXFIFO, words[1]);

    status = AppleMcaI2cWaitIdle(I2cBase);
    if (!NT_SUCCESS(status))
        return status;

    for (;;) {
        ntasi_i2c_mrxfifo_decode(AppleMcaRead32(I2cBase, NTASI_I2C_REG_MRXFIFO), &byte,
                                 &empty);
        if (!empty)
            break;
        if (waited >= 10000u)
            return STATUS_IO_TIMEOUT;
        KeStallExecutionProcessor(10);
        waited += 10;
    }

    *Value = byte;
    return STATUS_SUCCESS;
}
