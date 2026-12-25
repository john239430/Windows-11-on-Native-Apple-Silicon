/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC1_PLATFORM_H
#define NTASI_AIC1_PLATFORM_H

#include "aic1_csrt.h"

struct ntasi_aic1_csrt_v1 ntasi_aic1_t8103_m1_fixture(void);

/*
 * T8103 / J313 /arm-io/apcie0 MSI bank from t8103.dtsi:
 *   msi-ranges = <&aic AIC_IRQ 704 IRQ_TYPE_EDGE_RISING 32> -> AIC1 [704, 736)
 *   PORT_MSIADDR = 0xfffff000, PORT_MSIBASE = 0, PORT_MSICFG = (5 << 4) | 1
 *   AIC1 total lines nr_irq = 896.
 *   Carrier GICD_TYPER.ITLinesNumber = 20 -> Carrier StandardPin [32, 672),
 *   so the deferred handoff grafts [672, 704) + MSI [704, 736) + [736, 896).
 */
#define NTASI_AIC1_T8103_MSI_FIRST    UINT32_C(704)
#define NTASI_AIC1_T8103_MSI_LAST     UINT32_C(736)
#define NTASI_AIC1_T8103_MSI_COUNT                                       \
    (NTASI_AIC1_T8103_MSI_LAST - NTASI_AIC1_T8103_MSI_FIRST)
#define NTASI_AIC1_T8103_MSI_ADDRESS  UINT64_C(0xfffff000)
#define NTASI_AIC1_T8103_MSI_DATA     UINT32_C(0)
#define NTASI_AIC1_T8103_NR_IRQ       UINT32_C(896)
#define NTASI_AIC1_T8103_CARRIER_MAX  UINT32_C(672)

static inline int ntasi_aic1_is_t8103_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 1 && chip_id == UINT32_C(0x8103) &&
           nr_irq == NTASI_AIC1_T8103_NR_IRQ;
}

#endif
