/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_HARDWARE_H
#define APPLE_BCM_WIFI_HARDWARE_H

/*
 * ============================================================================
 * BCM4388 physical bring-up over PCIe: chip identity, reset, firmware
 * download, msgbuf ring construction, mailbox/doorbell, interrupts.
 * ============================================================================
 *
 * PROVENANCE, AND WHY IT IS UNUSUALLY IMPORTANT HERE.
 *
 * CORRECTED 2026-08-01. This header used to open with "Mainline brcmfmac does
 * not support BCM4388 at all. brcm_hw_ids.h stops at
 * BRCM_PCIE_4387_DEVICE_ID 0x4433; there is no 0x4434, no chip.c rambase
 * entry, and brcmf_pcie_read_otp()'s per-chip window table has no 4388 case."
 * That was an accurate statement about the wrong tree, and it cost real time:
 * it justified leaving the 4388 OTP window unread and the whole signed-boot
 * path unimplemented, and the 2026-08-01 boot failed on exactly those two
 * things.
 *
 * AsahiLinux/linux branch `asahi` (commit e8efe09) supports this part
 * directly, and is cloned read-only on this machine at
 *
 *     the Asahi brcmfmac reference tree
 *
 * It carries BRCM_CC_4388_CHIP_ID 0x4388 and BRCM_PCIE_4388_DEVICE_ID 0x4434
 * (brcm_hw_ids.h:60, :103), the 0x200000 RAM base (chip.c:715-716), the OTP
 * window GCI +0x115c / 0x150 words (pcie.c:2429-2433), the signed-firmware
 * rTLV trailer (pcie.c:1866-2043) and the fwseed/skip_reset_vector handling
 * that goes with it. Citations of the form "pcie.c:NNNN" throughout this
 * driver refer to THAT tree at THAT commit.
 *
 * The care taken below is still warranted -- the tree is a downstream branch,
 * not silicon -- so every constant is still labelled with where it came from:
 *
 *   [ARCH]  An architectural constant of the whole Broadcom bcma family, the
 *           same on every chip (e.g. the AI/AIDMP wrapper register offsets,
 *           SI_ENUM_BASE). Safe to reuse.
 *   [4388]  A BCM4388-specific value derived from m1n1's WLAN tracer, which
 *           was written by observing macOS's own driver on this silicon:
 *           the sibling m1n1 proxyclient/hv/trace_wlan.py, class
 *           WLANBackplane4388 at line 458. This is a hardware observation of
 *           the actual part, which makes it stronger evidence than a
 *           same-family Linux constant -- and where the Asahi tree agrees
 *           with it (as it does on the 0x200000 RAM base) the two are
 *           independent confirmations of each other.
 *   [4387]  Inherited from BCM4387 or from a rev-gated branch in brcmfmac,
 *           where the gate itself is evaluated against a [4388] fact. Marked
 *           explicitly wherever used.
 *
 * Nothing here is copied from a "related chip" silently. Where a value cannot
 * be established at all, the driver reads it from the device or fails closed
 * with a diagnostic that names the missing fact -- it does not guess.
 */

#include <ntddk.h>
#include <wdf.h>

#include "AppleBcmWifiCore.h"
#include "../AppleBcmCommon/AppleBcmDartClient.h"

/* ==========================================================================
 * Backplane geometry
 * ========================================================================== */

/*
 * [ARCH] The ChipCommon enumeration base, identical on every bcma part:
 * SI_ENUM_BASE_DEFAULT == 0x18000000
 * (linux .../brcm80211/include/soc.h:9, used by brcmf_chip_recognition()
 * which reads chipid at offset 0 from it -- chip.c:967,979).
 * [4388] Independently corroborated: m1n1's WLANBackplane4388 lists the "cc"
 * core at base 0x18000000 (trace_wlan.py:463).
 */
#define APPLE_BCM_WIFI_SI_ENUM_BASE 0x18000000u

/*
 * [ARCH] ChipCommon register offsets:
 *   chipid    +0x000  (BCMA_CC_ID)
 *   eromptr   +0x0fc  (BCMA_CC_EROM)
 *   watchdog  +0x080  (BCMA_CC_WATCHDOG)
 *   intstatus +0x020  (chipcregs intstatus)
 *
 * CORRECTED 2026-08-08: this comment used to say brcmf_pcie_reset_device()
 * performs the reset "via WRITECC32(watchdog, 4)". That is only its
 * ChipCommon rev < 65 branch. On rev >= 65 parts -- which is every chip in
 * the Apple 4377/4378/4387/4388 family, ChipCommon rev 75 here -- the
 * reference instead programs a SCOPED subsystem reset: it selects WHAT the
 * expiring counter resets via the watchdog register's top nibble
 * (CC_WD_ENABLE_MASK), arms counter = 4, waits 10 ms, and W1C-acks the
 * SSRESET-done bit in intstatus (pcie.c:767-788; constants
 * chipcommon.h:306-311). A bare watchdog=4 write on such a part clears the
 * enable nibble and resets nothing.
 */
#define APPLE_BCM_WIFI_CC_CHIPID 0x000u
#define APPLE_BCM_WIFI_CC_INTSTATUS 0x020u
#define APPLE_BCM_WIFI_CC_EROMPTR 0x0fcu
#define APPLE_BCM_WIFI_CC_WATCHDOG 0x080u

/*
 * [ARCH] The rev>=65 watchdog register's field layout, cited from
 * chipcommon.h:306-311. The top nibble selects the reset SCOPE; the low 28
 * bits are the counter.
 */
#define APPLE_BCM_WIFI_CC_WD_SSRESET_PCIE_F0_EN 0x10000000u
#define APPLE_BCM_WIFI_CC_WD_SSRESET_PCIE_ALL_FN_EN 0x80000000u
#define APPLE_BCM_WIFI_CC_WD_COUNTER_MASK 0x0fffffffu
#define APPLE_BCM_WIFI_CC_WD_ENABLE_MASK 0xf0000000u
/* brcmf_pcie_reset_device()'s two revision gates (pcie.c:767-772): the
 * SSRESET path exists from ChipCommon rev 65, and PCIe2 rev >= 66 drops the
 * ALL_FN bit so only function 0 is reset -- which on this die is also the
 * branch that leaves the Bluetooth function 1 alone. PCIe2 is rev 74 here. */
#define APPLE_BCM_WIFI_CC_SSRESET_MIN_REV 65u
#define APPLE_BCM_WIFI_PCIE2_SSRESET_F0_ONLY_REV 66u

/*
 * [ARCH] The AI/AIDMP agent (wrapper) registers -- APPLE_BCM_WIFI_AI_IOCTL,
 * _IOCTL_CLK, _IOCTL_FGC, _RESET_CTL and _RESET -- now live in
 * AppleBcmWifiCore.h, which this header includes.
 *
 * They moved because AppleBcmWifiPlanSysMemBringUp() decides, from an IOCTL
 * and a RESET_CTL value alone, whether the memory core may be brought up, and
 * that decision is the one thing in this file's reset path that is worth
 * host-testing. A planner that cannot see the bit it gates on would have had
 * to be handed a duplicate copy of these constants, and a duplicated register
 * definition that drifts is exactly how the PHYCLOCKEN/PHYRESET swap recorded
 * below happened. One definition, in the file the tests can compile.
 */

/*
 * [ARCH] ARM CR4/CA7 halt bit and the D11 PHY bits.
 *
 * These were previously described here as ungreppable and reproduced from
 * memory of "the long-standing bcma family values". They are NOT
 * ungreppable -- they are plain #defines at the top of brcmfmac's chip.c,
 * not in its private chip.h -- and reproducing them from memory got two of
 * the three EXACTLY BACKWARDS:
 *
 *   chip.c:78   ARMCR4_BCMA_IOCTL_CPUHALT   0x0020   (was correct)
 *   chip.c:81   D11_BCMA_IOCTL_PHYCLOCKEN   0x0004   <- was 0x0008 here
 *   chip.c:82   D11_BCMA_IOCTL_PHYRESET     0x0008   <- was 0x0004 here
 *
 * The swap was survivable in the prereset argument, which ORs both bits, but
 * fatal in the reset argument, which passes PHYCLOCKEN alone
 * (chip.c:1334-1336). With the old values that call wrote PHYRESET into the
 * in-reset IOCTL instead: every D11 core would have been left with PHY reset
 * asserted and its PHY clock gated OFF, so the radio could not have come up
 * even with firmware running.
 *
 * The lesson is recorded rather than the mistake quietly deleted: "the
 * header is not in the tree" was itself the error -- the definitions were
 * ten lines above the code that uses them.
 *
 * CPUHALT is additionally verified at runtime: AppleBcmWifiHwSetPassive()
 * reads the wrapper IOCTL back and refuses to download firmware if the halt
 * bit did not latch, because a wrong halt bit would corrupt silently.
 */
#define APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT 0x0020u
#define APPLE_BCM_WIFI_D11_IOCTL_PHYCLOCKEN 0x0004u
#define APPLE_BCM_WIFI_D11_IOCTL_PHYRESET 0x0008u

/*
 * [4378] ARM CR4 (0x83e) integrated TCM sizing registers, matching Linux
 * brcmfmac chip.c:brcmf_chip_tcm_ramsize().
 */
#define APPLE_BCM_WIFI_ARMCR4_CAP 0x04u
#define APPLE_BCM_WIFI_ARMCR4_BANKIDX 0x40u
#define APPLE_BCM_WIFI_ARMCR4_BANKINFO 0x44u
#define APPLE_BCM_WIFI_ARMCR4_TCBANB_MASK 0x0fu
#define APPLE_BCM_WIFI_ARMCR4_TCBANB_SHIFT 0u
#define APPLE_BCM_WIFI_ARMCR4_TCBBNB_MASK 0xf0u
#define APPLE_BCM_WIFI_ARMCR4_TCBBNB_SHIFT 4u
#define APPLE_BCM_WIFI_ARMCR4_BSZ_MASK 0x7fu
#define APPLE_BCM_WIFI_ARMCR4_BLK_1K_MASK 0x200u
#define APPLE_BCM_WIFI_ARMCR4_BSZ_MULT 8192u
#define APPLE_BCM_WIFI_ARMCR4_BSZ_MULT_1K 1024u

/*
 * [ARCH] Config-space register 0x80 windows a 4 KiB backplane page across
 * BAR0's first 4 KiB: BRCMF_PCIE_BAR0_WINDOW == 0x80 (pcie.c:122), applied by
 * brcmf_pcie_buscore_prep_addr() as `window = addr & ~0xfff; offset = addr &
 * 0xfff` (pcie.c:1840-1849). This matches the existing
 * APPLE_BCM_WIFI_PHYS_BAR0_BACKPLANE_WINDOW the driver already uses.
 */
/* Defined in AppleBcmWifiCore.h so the host-testable window planner and the
 * kernel accessors cannot disagree about the granule; kept under the old name
 * because every call site here spells it that way. */
#define APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE APPLE_BCM_WIFI_BAR0_WINDOW_BYTES

/*
 * [4388] BCM4388 memory core is BCMA_CORE_SYS_MEM (0x849), NOT
 * BCMA_CORE_INTERNAL_MEM (0x80E).
 *
 * This corrects a real defect: AppleBcmWifiCore.h defines
 * APPLE_BCM_WIFI_CORE_ID_SYSMEM as 0x80e and calls it "sysmem", but
 * linux/include/linux/bcma/bcma.h:111,159 is unambiguous --
 *   BCMA_CORE_INTERNAL_MEM 0x80E   (SOCRAM)
 *   BCMA_CORE_SYS_MEM      0x849
 * and m1n1's hardware-derived 4388 map lists the memory core as
 * (0x849, rev 12, base 0x18024000, wrapper 0x18124000, "sys_mem")
 * (trace_wlan.py:470). An EROM search for 0x80e on this part finds nothing,
 * so the old constant could only ever have produced a "core not found" path.
 */
/* Defined in AppleBcmWifiCore.h so the host tests and the kernel accessors
 * cannot disagree about it, and so the wrong 0x80e spelling is not the one
 * visible to a test. */

/*
 * [ARCH] sys_mem / socram core registers, as offsets into `struct
 * sbsocramregs` (chip.c:165-201). SYSMEMREGOFFS and SOCRAMREGOFFS are the
 * SAME macro over the SAME struct (chip.c:203-204), so the sys_mem core is
 * read with the socram layout:
 *
 *   coreinfo  +0x00
 *   bankidx   +0x10   (u32 coreinfo, bwalloc, extracoreinfo, biststat first)
 *   bankinfo  +0x40   (after standbyctrl, errlogstatus, errlogaddr, the six
 *                      cambank* registers and one PAD word)
 *
 * The three offsets are corroborated by Broadcom's own sys_mem header, which
 * spells two of them out as absolute values rather than struct offsets:
 * SYSMEM_BANKIDX_REG 0x10 and SYSMEM_BANKINFO_REG 0x40 (sbsysmem.h:166-167).
 * Two independent sources, same numbers.
 *
 * ONLY THE OFFSETS ARE HERE, and that separation is load-bearing rather than
 * tidy: sharing an offset with SOCRAM is exactly what fooled this driver into
 * decoding a sys_mem coreinfo with SOCRAM's field layout for two boots. The
 * DECODE -- which bits are the bank count, which revision selects which
 * layout, where the SRAM banks start, how a bankinfo becomes a size -- lives
 * in AppleBcmWifiCore.h next to the bring-up gate, so it can be host-tested
 * against the same constants this file uses. See
 * AppleBcmWifiDecodeSysMemGeometry() and AppleBcmWifiSysMemBankSize().
 *
 * There is deliberately no MEMTYPE constant here any more. SOCRAM selects a
 * memory type with bits [9:8] of bankidx; a sys_mem core does not -- it takes
 * a bare index (siutils.c:6976-6978) and uses bit 7 as a ROM selector
 * (SYSMEM_BANKIDX_ROM_MASK, sbsysmem.h:164). Keeping a SOCRAM-shaped constant
 * in reach of this walk is how the two get confused again.
 */
#define APPLE_BCM_WIFI_SYSMEM_COREINFO 0x00u
#define APPLE_BCM_WIFI_SYSMEM_BANKIDX 0x10u
#define APPLE_BCM_WIFI_SYSMEM_BANKINFO 0x40u

/*
 * [4388] Firmware RAM window inside BAR2 (the TCM aperture).
 *   SRAM_BASE = 0x200000, SRAM_SIZE = 0x2e0000
 * from m1n1's WLANBackplane4388 (trace_wlan.py:459-460), i.e. observed on
 * this exact part. For contrast, brcmfmac's table gives 4387 => 0x740000 and
 * 4378 => 0x352000 (chip.c:745-748), so 4388 is NOT simply 4387's value and
 * inheriting it would have been wrong.
 *
 * The driver still cross-checks these against the size it computes from the
 * sys_mem core and against BAR2's actual length, and refuses to download
 * firmware if the window does not fit -- the constant is a starting point,
 * the checks are what make it safe.
 */
/* APPLE_BCM_WIFI_4388_RAM_BASE / _SIZE are defined in AppleBcmWifiCore.h. */

/* ==========================================================================
 * PCIe2 core registers
 * ==========================================================================
 *
 * brcmfmac keeps two register layouts and selects between them purely on the
 * PCIe2 core revision:
 *     core = brcmf_chip_get_core(ci, BCMA_CORE_PCIE2);
 *     devinfo->reginfo = (core->rev >= 64) ? &brcmf_reginfo_64
 *                                          : &brcmf_reginfo_default;
 * (pcie.c:2473-2477).
 *
 * [4388] m1n1's 4388 map gives the PCIe2 core as (0x83c, rev 74, base
 * 0x18001000) (trace_wlan.py:464). 74 >= 64, so BCM4388 uses the *64-bit*
 * layout, and the legacy 0x24/0x48/0x4C/0x140/0x144 offsets do NOT apply.
 * Getting this backwards would mean writing the doorbell to a register the
 * chip does not decode -- a silent no-op. The driver re-derives the choice
 * from the revision it reads out of the live EROM rather than assuming 4388.
 *
 * Offsets [ARCH-for-rev>=64], cited from pcie.c:146-150:
 *   INTMASK        0xC14
 *   MAILBOXINT     0xC30
 *   MAILBOXMASK    0xC34
 *   H2D_MAILBOX_0  0xA20
 *   H2D_MAILBOX_1  0xA24
 * All are inside the 4 KiB windowed page, so they are reached by pointing
 * config-0x80 at the PCIe2 core base and reading BAR0 + offset.
 */
#define APPLE_BCM_WIFI_PCIE2_REV_64BIT_THRESHOLD 64u

#define APPLE_BCM_WIFI_PCIE2_64_INTMASK 0x0c14u
#define APPLE_BCM_WIFI_PCIE2_64_MAILBOXINT 0x0c30u
#define APPLE_BCM_WIFI_PCIE2_64_MAILBOXMASK 0x0c34u
#define APPLE_BCM_WIFI_PCIE2_64_H2D_MAILBOX_0 0x0a20u
#define APPLE_BCM_WIFI_PCIE2_64_H2D_MAILBOX_1 0x0a24u

#define APPLE_BCM_WIFI_PCIE2_LEGACY_INTMASK 0x0024u
#define APPLE_BCM_WIFI_PCIE2_LEGACY_MAILBOXINT 0x0048u
#define APPLE_BCM_WIFI_PCIE2_LEGACY_MAILBOXMASK 0x004cu
#define APPLE_BCM_WIFI_PCIE2_LEGACY_H2D_MAILBOX_0 0x0140u
#define APPLE_BCM_WIFI_PCIE2_LEGACY_H2D_MAILBOX_1 0x0144u

/*
 * D2H doorbell interrupt bits. For rev>=64 these are bits 0..15
 * (BRCMF_PCIE_64_MB_INT_D2H0_DB0 == 0x1 .. D2H7_DB1 == 0x8000, OR'd into
 * BRCMF_PCIE_64_MB_INT_D2H_DB, pcie.c:182-215) and int_fn0 is 0
 * (brcmf_reginfo_64, pcie.c:452-461). The legacy layout instead uses
 * 0x10000..0x800000 for the doorbells and 0x0100|0x0200 for FN0.
 */
#define APPLE_BCM_WIFI_MB_INT_64_D2H_DB 0x0000ffffu
#define APPLE_BCM_WIFI_MB_INT_64_FN0 0x00000000u
#define APPLE_BCM_WIFI_MB_INT_LEGACY_D2H_DB 0x00ff0000u
#define APPLE_BCM_WIFI_MB_INT_LEGACY_FN0 0x00000300u

/* ==========================================================================
 * Shared-info structure offsets inside TCM
 * ==========================================================================
 * [ARCH] Cited from pcie.c:229-241 (BRCMF_SHARED_*). The shared-info address
 * itself is read from the last 4 bytes of the firmware RAM window, which the
 * host zeroes before release and the firmware overwrites once it is running
 * (pcie.c:1713-1716, 1757-1766).
 */
#define APPLE_BCM_WIFI_SHARED_FLAGS_OFFSET 0u
#define APPLE_BCM_WIFI_SHARED_MAX_RXBUFPOST_OFFSET 34u
#define APPLE_BCM_WIFI_SHARED_RX_DATAOFFSET_OFFSET 36u
#define APPLE_BCM_WIFI_SHARED_HTOD_MB_DATA_ADDR_OFFSET 40u
#define APPLE_BCM_WIFI_SHARED_DTOH_MB_DATA_ADDR_OFFSET 44u
#define APPLE_BCM_WIFI_SHARED_RING_INFO_ADDR_OFFSET 48u
#define APPLE_BCM_WIFI_SHARED_DMA_SCRATCH_LEN_OFFSET 52u
#define APPLE_BCM_WIFI_SHARED_DMA_SCRATCH_ADDR_OFFSET 56u
#define APPLE_BCM_WIFI_SHARED_DMA_RINGUPD_LEN_OFFSET 64u
#define APPLE_BCM_WIFI_SHARED_DMA_RINGUPD_ADDR_OFFSET 68u
#define APPLE_BCM_WIFI_SHARED_CONSOLE_ADDR_OFFSET 20u

/*
 * [ARCH] The host capability words the HOST writes INTO the shared block for
 * a version >= 6 firmware, cited from brcmf_pcie_init_share_ram_info()
 * (pcie.c:1846-1861; offsets BRCMF_SHARED_HOST_CAP_OFFSET 84 and
 * BRCMF_SHARED_HOST_CAP2_OFFSET 112 at pcie.c:296-298, bit values at
 * pcie.c:258-280).
 *
 * host_cap is composed as: the negotiated shared version in the low byte
 * (BRCMF_HOSTCAP_PCIEAPI_VERSION_MASK), H2D_ENABLE_HOSTRDY iff the firmware
 * advertised HOSTRDY_DB1, H2D_DAR iff the firmware advertised DAR, plus
 * DS_NO_OOB_DW unconditionally ("Disable DS: this is not currently properly
 * supported"). host_cap2 is written as 0. A firmware that reads host_cap == 0
 * believes the host speaks PCIEAPI version 0 -- pre-msgbuf -- and may
 * legitimately never arm the engine the rings were built for.
 */
#define APPLE_BCM_WIFI_SHARED_HOST_CAP_OFFSET 84u
#define APPLE_BCM_WIFI_SHARED_HOST_CAP2_OFFSET 112u
#define APPLE_BCM_WIFI_HOSTCAP_H2D_ENABLE_HOSTRDY 0x00000400u
#define APPLE_BCM_WIFI_HOSTCAP_DS_NO_OOB_DW 0x00001000u
/* BRCMF_HOSTCAP_DS_INBAND_DW (pcie.c:264). NEVER set by the reference; only
 * reachable here through the HostCapDsInbandDw knob, and always recorded as
 * FORCED when it is. */
#define APPLE_BCM_WIFI_HOSTCAP_DS_INBAND_DW 0x00002000u
#define APPLE_BCM_WIFI_HOSTCAP_H2D_DAR 0x00010000u

/*
 * [ARCH] The firmware console descriptor, pointed at by the shared block's
 * console_addr word. Cited from pcie.c:253-255:
 *   BRCMF_CONSOLE_BUFADDR_OFFSET   8
 *   BRCMF_CONSOLE_BUFSIZE_OFFSET  12
 *   BRCMF_CONSOLE_WRITEIDX_OFFSET 16
 * consumed by brcmf_pcie_bus_console_init()/_read() (pcie.c:835-905).
 *
 * This was defined-and-unused. It is the single cheapest diagnostic in the
 * whole bring-up: when the firmware starts but never publishes a shared-info
 * address, the console is the ONLY thing that says why -- wrong image for
 * the chip revision, unparseable NVRAM, a bad RAM window -- and without it
 * those are indistinguishable and cost one hardware boot each to separate.
 * brcmfmac reads it unconditionally on every failure path (pcie.c:1556,
 * :2228).
 */
#define APPLE_BCM_WIFI_CONSOLE_BUFADDR_OFFSET 8u
#define APPLE_BCM_WIFI_CONSOLE_BUFSIZE_OFFSET 12u
#define APPLE_BCM_WIFI_CONSOLE_WRITEIDX_OFFSET 16u
/* Refuse an implausible console ring rather than reading the whole BAR2. */
#define APPLE_BCM_WIFI_CONSOLE_MAX_BUFSIZE (64u * 1024u)
/* One log line at a time, so a long console cannot blow the kernel stack. */
#define APPLE_BCM_WIFI_CONSOLE_LINE_MAX 192u

/* [ARCH] pcie.c:243-250. */
#define APPLE_BCM_WIFI_RING_MEM_BASE_ADDR_OFFSET 8u
#define APPLE_BCM_WIFI_RING_MAX_ITEM_OFFSET 4u
#define APPLE_BCM_WIFI_RING_LEN_ITEMS_OFFSET 6u
#define APPLE_BCM_WIFI_RING_MEM_SZ 16u
#define APPLE_BCM_WIFI_RING_STATE_SZ 8u

/*
 * [ARCH] struct brcmf_pcie_dhi_ringinfo (pcie.c:462-476), byte offsets of
 * the four hostaddr fields inside the TCM ring-info block: ringmem(4) +
 * four u32 idx ptrs(16) put h2d_w_idx_hostaddr at 20, then one 8-byte
 * msgbuf_buf_addr {low,high} each. Cross-checked against
 * AppleBcmWifiParseRingInfo()'s decode of the same block (Core.c) and the
 * 58-byte _Static_assert on APPLE_BCM_WIFI_RING_INFO. In DMA-index mode
 * brcmf_pcie_init_ringbuffers() writes the whole struct back with the
 * hostaddrs filled in (pcie.c:1440-1467); this driver writes exactly the
 * eight hostaddr words, which is the only part that changed.
 */
#define APPLE_BCM_WIFI_RINGINFO_H2D_W_HOSTADDR_OFFSET 20u
#define APPLE_BCM_WIFI_RINGINFO_H2D_R_HOSTADDR_OFFSET 28u
#define APPLE_BCM_WIFI_RINGINFO_D2H_W_HOSTADDR_OFFSET 36u
#define APPLE_BCM_WIFI_RINGINFO_D2H_R_HOSTADDR_OFFSET 44u

/* [ARCH] pcie.c:252,262-263. */
#define APPLE_BCM_WIFI_DEF_MAX_RXBUFPOST 255u
#define APPLE_BCM_WIFI_DMA_D2H_SCRATCH_BUF_LEN 8u
#define APPLE_BCM_WIFI_DMA_D2H_RINGUPD_BUF_LEN 1024u

/* [ARCH] Mailbox data bits, pcie.c:265-268 (D2H) and the H2D set. */
#define APPLE_BCM_WIFI_D2H_DEV_D3_ACK 0x00000001u
#define APPLE_BCM_WIFI_D2H_DEV_DS_ENTER_REQ 0x00000002u
#define APPLE_BCM_WIFI_D2H_DEV_DS_EXIT_NOTE 0x00000004u
#define APPLE_BCM_WIFI_D2H_DEV_FWHALT 0x10000000u
#define APPLE_BCM_WIFI_H2D_HOST_DS_ACK 0x00000002u

/*
 * [ARCH] The SB mailbox doorbell in PCI CONFIG space --
 * BRCMF_PCIE_REG_SBMBX 0x98 (pcie.c:138). In the TCM-mailbox transport this,
 * not the H2D_MAILBOX_1 register, is what notifies the firmware that a new
 * H2D mailbox word is waiting: brcmf_pcie_send_mb_data() writes the word to
 * htod_mb_data_addr and then pci_write_config_dword(SBMBX, 1)
 * (pcie.c:914-915). H2D_MAILBOX_1 is the HOST-READY doorbell and nothing
 * else; this driver used to ring it for the deep-sleep ack, which no
 * brcmfmac path ever does.
 */
#define APPLE_BCM_WIFI_PCI_CFG_SBMBX 0x98u

/*
 * [ARCH] msgbuf message types handled by the bring-up engine beyond
 * AppleBcmWifiCore.h's set, cited from msgbuf.c:30-75:
 *   GEN_STATUS  (0x1) / RING_STATUS (0x2) -- the firmware's own report of a
 *     general error or of a REJECTED RING CONFIGURATION; the message that
 *     names the ring a firmware objects to.
 *   H2D_MAILBOX_DATA (0x23) / D2H_MAILBOX_DATA (0x24) -- the mailbox-data
 *     transport used when the shared flags do NOT carry USE_MAILBOX
 *     (mb_via_ctl, pcie.c:1841-1843): H2D words travel as 0x23 messages on
 *     the control submit ring (msgbuf.c:1522-1550), D2H words arrive as 0x24
 *     on the control complete ring (msgbuf.c:1327-1334, 1379-1382).
 */
#define APPLE_BCM_WIFI_MSG_GEN_STATUS 0x01u
#define APPLE_BCM_WIFI_MSG_RING_STATUS 0x02u
#define APPLE_BCM_WIFI_MSG_H2D_MAILBOX_DATA 0x23u
#define APPLE_BCM_WIFI_MSG_D2H_MAILBOX_DATA 0x24u

#pragma pack(push, 1)
/* struct msgbuf_h2d_mailbox_data (msgbuf.c:247-251): the common header, the
 * 32-bit mailbox word, and reserved padding out to the control submit ring's
 * 40-byte item. */
typedef struct _APPLE_BCM_WIFI_H2D_MAILBOX_DATA_MSG {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    uint32_t Data;
    uint32_t Reserved0[7];
} APPLE_BCM_WIFI_H2D_MAILBOX_DATA_MSG;

/* struct msgbuf_d2h_mailbox_data (msgbuf.c:253-258). */
typedef struct _APPLE_BCM_WIFI_D2H_MAILBOX_DATA_MSG {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    APPLE_BCM_WIFI_COMPLETION_HEADER Completion;
    uint32_t Data;
    uint32_t Reserved0[2];
} APPLE_BCM_WIFI_D2H_MAILBOX_DATA_MSG;

/* msgbuf_gen_status / msgbuf_ring_status share this decoded prefix
 * (msgbuf.c:156-169); only the completion header is consumed
 * (msgbuf.c:1243-1269 reads compl_hdr.status / compl_hdr.flow_ring_id). */
typedef struct _APPLE_BCM_WIFI_STATUS_REPORT {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    APPLE_BCM_WIFI_COMPLETION_HEADER Completion;
    uint16_t WriteIndex;
} APPLE_BCM_WIFI_STATUS_REPORT;
#pragma pack(pop)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(APPLE_BCM_WIFI_H2D_MAILBOX_DATA_MSG) == 40u,
               "H2D mailbox data message must fill the 40-byte control "
               "submit item");
_Static_assert(sizeof(APPLE_BCM_WIFI_D2H_MAILBOX_DATA_MSG) == 24u,
               "D2H mailbox data message is 24 bytes (msgbuf.c:253-258)");
#endif

/*
 * The largest rx_dataoffset this driver will honour. The reference applies
 * the firmware-published offset blindly (msgbuf.c:1404-1405); on this
 * platform a wild value would walk every D2H decode off its ring item, so a
 * value at or beyond the smallest D2H item (16 bytes, the pre-v7 TX status)
 * is refused as a protocol error at shared-info time instead of being
 * dereferenced. Every PCIe msgbuf firmware observed publishes 0.
 */
#define APPLE_BCM_WIFI_RX_DATAOFFSET_LIMIT 16u

/* [ARCH] pcie.c:117 -- firmware-up timeout in milliseconds. */
#define APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS 5000u

/*
 * [ARCH] PCI config-space registers brcmfmac touches during reset:
 *   BRCMF_PCIE_REG_LINK_STATUS_CTRL      0xBC  (pcie.c:136)
 *   BRCMF_PCIE_LINK_STATUS_CTRL_ASPM_ENAB   3  (pcie.c:283)
 * ASPM is disabled across the reset so a link-power transition cannot land in
 * the middle of it.
 *
 * MEASURED: the WiFi function's capability chain on the target is
 * PM @0x48, MSI @0x58, vendor-specific (0x09) @0x68, PCIe @0xac. 0xBC is
 * therefore inside the PCI Express capability that starts at 0xac -- offset
 * 0x10 into it, which is the Link Control/Status register. That is exactly
 * what brcmfmac means by this constant, and the measured capability layout
 * confirms 0xBC is a real, decoded register on this part rather than a value
 * inherited from a differently-laid-out chip.
 */
#define APPLE_BCM_WIFI_CFGREG_LINK_STATUS_CTRL 0x00bcu

/*
 * Architectural PCI/PCIe config-space offsets used by the post-CA7-release
 * liveness gate. These are PCI-SIG constants, not Broadcom or Apple ones.
 * BAR2 sits at 0x18 because BAR0 is a 64-bit BAR occupying 0x10/0x14 -- the
 * same reason PCI resource index 2 is the TCM aperture.
 */
/*
 * ==========================================================================
 * THE BROADCOM VENDOR CONFIG WINDOWS -- AND WHY BAR2 CAN VANISH WHOLE.
 * ==========================================================================
 *
 * MEASURED 2026-08-01, driver 0.14/0.15, at the hold after the signed CA7
 * release:
 *
 *   BAR0 0x5c20f3000 = 0x10044388  ChipCommon chipid -- backplane ALIVE
 *   BAR0 0x5c20f2c30 = 0x00000000  PCIe2 MAILBOXINT  -- nothing signalled
 *   BAR2 0x5c1000000 = FAULT       TCM offset 0
 *   BAR2 0x5c1200000 = FAULT       RamBase
 *   BAR2 0x5c14dfffc = FAULT       top of RAM
 *
 * The ENTIRE BAR2 aperture, with NO boundary: offset 0 is as dead as the top
 * word. That rules out "the ROM unmapped the regions we did not declare" and
 * "SRAM was re-partitioned" -- both of those would leave a boundary. A whole
 * aperture dying at once, while BAR0 and config space stay perfectly healthy,
 * is the signature of a lost WINDOW, not of unmapped memory.
 *
 * And BAR2 on these parts is a window. hci_bcm4377.c's bcm4377_init_cfg()
 * programs a set of Broadcom vendor registers in CONFIG space that steer what
 * the BARs decode -- this project already ported them for the Bluetooth
 * function, where they are written unconditionally on every start:
 *
 *   0x70  BAR0_WINDOW2         0x74  BAR0_CORE2_WINDOW1
 *   0x78  BAR0_CORE2_WINDOW2   0x80  BAR0_WINDOW1 (the backplane window this
 *                                    driver already uses)
 *   0x84  BAR2_WINDOW          0x88  subsystem control
 *
 * See drivers/AppleBcmBluetooth/AppleBcmBluetoothCore.c
 * AppleBcmBt4388GetConfigWindows() and its struct at
 * AppleBcmBluetoothCore.h:412-427 ("config offset 0x84, always written").
 *
 * So the working hypothesis this build tests is: something in the signed
 * release path -- the ROM, or the CA7 coming out of reset -- resets or
 * repoints the PCIe core's BAR2 window, and the host's TCM aperture stops
 * decoding as a whole.
 *
 * THE DRIVER DOES NOT GUESS A VALUE. It SNAPSHOTS these registers while the
 * device is provably healthy (the entire firmware download just went through
 * BAR2 with them), and after the release compares and restores what it saw.
 * The Bluetooth function's defaults are deliberately NOT reused here: 0x84's
 * correct value for fn0 is whatever made this boot's download work, and that
 * is a measurement, not a constant.
 */
/*
 * ==========================================================================
 * THE TCM APERTURE SIZING QUIRK -- "BAR1 window may not be sized properly".
 * ==========================================================================
 *
 * The PCIe2 core carries its own INTERNAL config space, reached indirectly
 * through two registers in the core's normal register block: write a register
 * index to CONFIGADDR, then read/write its value at CONFIGDATA
 * (pcie.c:145-146). Index 0x4e0 is REG_BAR2_CONFIG (pcie.c:343) -- the
 * register that sizes the TCM aperture. Note "BAR2" here is the PCI resource
 * index 2 that brcmfmac's own variables call "BAR1"; it is the TCM.
 *
 * brcmf_pcie_attach() (pcie.c:812-824) does exactly this at probe, and its
 * comment is the whole diagnosis:
 *
 *     static void brcmf_pcie_attach(struct brcmf_pciedev_info *devinfo)
 *     {
 *             u32 config;
 *
 *             / * BAR1 window may not be sized properly * /
 *             brcmf_pcie_select_core(devinfo, BCMA_CORE_PCIE2);
 *             brcmf_pcie_write_pcie32(devinfo, ..CONFIGADDR, 0x4e0);
 *             config = brcmf_pcie_read_pcie32(devinfo, ..CONFIGDATA);
 *             brcmf_pcie_write_pcie32(devinfo, ..CONFIGDATA, config);
 *
 * A read-modify-WRITE-BACK of the same value: it does not change the setting,
 * it re-triggers the core's BAR sizing logic. Upstream considers this
 * mandatory on every part, at every probe, and this driver never did it.
 *
 * MEASURED 2026-08-01 on fn0: the TCM aperture decodes [0, 0x1fffff] -- 2 MB
 * of a 16 MB BAR -- and dies at 0x200000, which is exactly RamBase.
 *
 * ==========================================================================
 * CORRECTION, 2026-08-01, LATE: "BOTH fn0 AND fn1 SHOW THE IDENTICAL CLIFF,
 * SO IT IS NOT A PER-FUNCTION MISCONFIGURATION" WAS WRONG.
 * ==========================================================================
 *
 * That sentence stood here for several boots and it was load-bearing IN THE
 * WRONG DIRECTION: it said the 2 MB decode is a property of the silicon, so
 * no amount of per-function programming could fix it, so the only remedy was
 * the sizing quirk. It is falsified.
 *
 * THE FALSIFYING MEASUREMENT, read live from this machine's own registry:
 * AppleBcmBluetooth's record at
 *   HKLM\SYSTEM\CurrentControlSet\Control\Class\{e0cbf06c-...}\0000\
 *       StartTelemetry
 * carries magic "ABBT" with stage = 21 = AppleBcmBtStageTransportReady and a
 * zero status. 21 is the LAST stage in APPLE_BCM_BT_TELEMETRY_STAGE, and it
 * sits downstream of FirmwareBooted (13), RtiState1/2 (14/15),
 * CoreRingsReady (16), ExtendedRingsReady (17), CalibrationSent (18),
 * PtbSent (19) and BdAddrChecked (20). Every one of those requires reads of
 * BCM4377_BAR2_BOOTSTAGE / RTI_STATUS at bar2 + bar2_offset + reg, and on
 * BCM4388 bar2_offset is 0x200000 (hci_bcm4377.c:2515) on top of a constant
 * that already embeds 0x200000 -- so BOOTSTAGE is BAR2 + 0x400454.
 *
 * fn1 therefore READ ITS OWN BAR2 FOUR MEGABYTES IN, on this endpoint, on
 * this machine, and completed transport bring-up doing it. BAR2 above
 * RamBase is reachable. The aperture goes wherever config 0x84 points it,
 * and fn0's 0x84 reads ZERO because nothing in this boot chain writes it --
 * not m1n1, not Mu, not Windows' PCI driver, and not us.
 *
 * WHAT THIS DOES NOT LICENCE. It does not make 0x19000000 the right value for
 * fn0 -- that is fn1's window, and writing it to fn0 was measured to produce
 * a decode ending exactly at RamBase. See
 * APPLE_BCM_WIFI_FN1_BAR2_WINDOW_REFERENCE in AppleBcmWifiCore.h.
 *
 * AND A CAUTION THAT CUTS BOTH WAYS -- DO NOT INFER APERTURE DEPTH FROM AN
 * ABORT ADDRESS. The Bluetooth fault seen later the same night was at
 * FAR 0x5c20f0408. If fn1's BAR2 base is 0x5c2000000 that is offset
 * 0xf0408 -- BELOW 0x200000, not above it. So the same function both aborts
 * LOW today and reached bootstage DEEP in an earlier boot. A single abort
 * address is evidence about DEVICE STATE at the moment of access -- rails,
 * reset, whether the window was still programmed -- and not about a fixed
 * aperture depth. Reasoning of the form "it aborted at X, therefore the
 * aperture ends before X" has now been wrong in both directions and should
 * not be attempted a third time.
 *
 * m1n1's tracer, written by watching macOS on this silicon, places the SRAM
 * end at tcm_base + SRAM_BASE + SRAM_SIZE - 8 (trace_wlan.py:692), i.e. TCM
 * offset 0x4dfff8 -- so macOS reaches an aperture this driver has never
 * programmed.
 */
/*
 * Service Parameters values. DWORDs under
 * HKLM\SYSTEM\CurrentControlSet\Services\AppleBcmWifi\Parameters.
 *
 *   TcmApertureSizingQuirk  THE DEFAULT IS 0 AND MUST STAY 0 until the
 *                           controlled test below has been run.
 *
 *                           REPORTED by the operator, 2026-08-05: this quirk
 *                           was turned off because it had caused A FAULT AT
 *                           DRIVER LOAD TIME. This project holds a matching
 *                           fault in its host archive -- 13 synchronous
 *                           external aborts, AppleBcmWifi.sys RVA 0x11084,
 *                           FAR 0x5c20f0000 (BAR0 + 0, the dynamic window's
 *                           page offset 0), ESR 0x92000010, all one image
 *                           (0x7e000), 2026-08-03 20:50 to 2026-08-04 22:03
 *                           -- but NOTHING on the host records which knob was
 *                           armed at the time, so the attribution is
 *                           REPORTED, NOT MEASURED. The 0 is a deliberate
 *                           consequence of a real event, not an untested
 *                           default, and an earlier version of this comment
 *                           read it the other way and was wrong.
 *
 *                           It is now STAGED, so one boot can locate the
 *                           fault instead of merely reproducing it:
 *                             0  off (default). Nothing is issued.
 *                             1  PROBE ONLY: select the register and read it.
 *                                Strictly a SUBSET of the eight writes and
 *                                eight reads AppleBcmWifiHwReadBar2Config-
 *                                ReadOnly() already performs unconditionally
 *                                on every start, so if 1 faults, the fault
 *                                cannot be the quirk's doing and the whole
 *                                fixed aperture is implicated.
 *                             2  FULL: additionally write the value back.
 *                                The write-back is the ONLY access in this
 *                                quirk that the driver does not already
 *                                perform, and therefore the only candidate
 *                                for a fault that 1 does not reproduce.
 *   TcmApertureSizingQuirkRan  written by the driver, not the operator: 1
 *                           means the quirk executed during some previous
 *                           start. Read back at the next start so an abort in
 *                           HwIdentify is attributable to it across the
 *                           restart boundary, which is where the damage
 *                           actually surfaces.
 */
#define APPLE_BCM_WIFI_REG_SIZING_QUIRK L"TcmApertureSizingQuirk"
/*
 * ==========================================================================
 * REFUTED, ON HARDWARE, 2026-08-01: "A POSTED WRITE CANNOT FAULT, THEREFORE
 * IT IS A SAFE WAY TO PROVE THE APERTURE DECODES."
 * ==========================================================================
 *
 * THE KNOB BELOW IS INERT. It is still defined, and still read and recorded,
 * ONLY so that a hive which still carries the value is visibly ignored rather
 * than silently obeyed. Setting it to 1 does nothing. Do not re-implement the
 * technique behind it.
 *
 * WHAT WAS MEASURED, driver 0.24.0.0, two boots the same night, one variable:
 *
 *   TcmAperturePostedProbe absent -> the driver started, refused, and set the
 *       devnode to STATUS_DEVICE_NOT_READY (0xC00000A3). Desktop usable,
 *       machine answered a ping immediately after. Telemetry complete.
 *   TcmAperturePostedProbe = 1    -> THE MACHINE HUNG. AppleBcmWifi alone in
 *       StartPending, no fault code, no bugcheck, no progress, until a power
 *       cycle. Clearing the value and restarting the same devnode produced
 *       the clean 0xC00000A3 again, so the hang is the probe's and nothing
 *       else's.
 *
 * WHY THE ORIGINAL REASONING WAS WRONG, PRECISELY. "Posted writes cannot
 * fault" is a statement about ERROR REPORTING: there is no completion to
 * carry a status back, so no synchronous abort can be raised at the store.
 * It says nothing about FORWARD PROGRESS. On this fabric a posted write to an
 * address the endpoint does not claim does not retire, and the CPU that
 * issued it stops making progress behind it. The transaction has no error
 * path AND no completion path, which is the worst of both.
 *
 * A HANG IS STRICTLY WORSE THAN AN ABORT, and that is the part to internalise
 * rather than the mechanism. An abort is a status this driver can catch,
 * name, and write into the registry -- the whole telemetry design assumes the
 * failure survives long enough to be recorded. A hang destroys the boot AND
 * the evidence, so it costs a power cycle and returns nothing.
 *
 * CONSEQUENCE FOR ANY FUTURE DECODE TEST. The safety property required is not
 * "cannot fault", it is "cannot fail to complete". Only two transaction
 * classes on this path have that property, because both are terminated by the
 * root complex rather than by the endpoint's BAR decoder:
 *
 *   - PCI CONFIG space reads and writes (including extended config), and
 *   - reads of the FIXED BAR0 aperture, which has answered in every state
 *     ever observed on this part, including while BAR2 was entirely dead.
 *
 * Anything addressed into BAR2 -- read OR write, above OR below RamBase --
 * is outside that set. There is no measurement on this unit showing ANY BAR2
 * offset has ever been read successfully; the OTP that is sometimes cited as
 * proof was read through the BAR0 backplane window, not BAR2 (see
 * AppleBcmWifiReadWifiOtp() -> AppleBcmWifiReadBackplaneOtpWords16() in
 * AppleBcmWifi.c). "Below RamBase is probably live" is an assumption, not a
 * measurement, and it would be tested with exactly the transaction class that
 * just hung the machine.
 */
#define APPLE_BCM_WIFI_REG_APERTURE_PROBE L"TcmAperturePostedProbe"
#define APPLE_BCM_WIFI_REG_SIZING_QUIRK_RAN L"TcmApertureSizingQuirkRan"
/*
 * How far the quirk got, written BEFORE each access so it survives a
 * bugcheck. Read back at the next start into sizing_quirk_prior_step, which
 * is what names the killing access after a crash. See
 * enum apple_bcm_wifi_sizing_quirk_step.
 */
#define APPLE_BCM_WIFI_REG_SIZING_QUIRK_STEP L"TcmApertureSizingQuirkStep"

/*
 * ==========================================================================
 * THE BAR0 BACKPLANE ROUTE TO TCM (0.27.0.0). THE KNOBS, AND WHAT EACH ONE
 * COSTS IF IT IS WRONG.
 * ==========================================================================
 *
 * The design argument -- why the firmware RAM is reachable without BAR2 at
 * all, and what is corroborated versus what is assumed -- is on
 * enum apple_bcm_wifi_tcm_backend in AppleBcmWifiCore.h. This block is only
 * about the operator interface and the blast radius, because those are what
 * decide whether a boot is worth spending.
 *
 *   TcmBackplaneRoute   0 (default) = the route is planned, addressed and
 *                       RECORDED, and nothing is issued. 1 = run the
 *                       round-trip probe at both ends of the RAM window and,
 *                       if it passes, use the route for the download.
 *
 *   TcmBackplaneBase    The backplane address that TCM offset 0 maps to.
 *                       Default 0 -- the flat model both m1n1's tracer and
 *                       brcmfmac's SDIO path imply. It is a Parameter and not
 *                       a constant so an alternative costs ONE BOOT rather
 *                       than one build, which is the whole reason this driver
 *                       has knobs at all.
 *
 * WHY THE DEFAULT IS OFF, STATED AS A COST AND NOT AS TIMIDITY. The probe's
 * first access is a BAR0-windowed WRITE, which cannot wedge the host: BAR0 is
 * a fixed aperture the endpoint claims, so the store retires at the endpoint
 * whatever the backplane behind the window does. Its second access is a
 * BAR0-windowed READ, and that one CAN abort -- this project has measured it,
 * at BAR0 + 0x415c before the vendor windows were programmed, and twice at
 * the m1n1 proxy on the Wi-Fi GCI page. An abort in a driver thread is a
 * bugcheck: it costs a boot and a chkdsk.
 *
 * SO THE HONEST COMPARISON IS ABORT VERSUS WEDGE, NOT SAFE VERSUS UNSAFE.
 * A BAR2 store at RamBase does not retire at all and took the machine down
 * with no fault code and no record on 2026-08-01. A BAR0-windowed read at an
 * unbacked backplane address raises a synchronous external abort, which is a
 * named bugcheck with a faulting address, on a boot whose telemetry record
 * was published BEFORE the probe was armed. One of those is diagnosable and
 * the other destroys its own evidence.
 *
 * The record is what makes the OFF default cheap: with the route disabled the
 * driver still computes and publishes the backplane base, both probe
 * addresses, the planner's verdict for each, and the backend it WOULD have
 * selected. So the boot that turns the knob on is never the boot that
 * discovers the plan was malformed.
 */
#define APPLE_BCM_WIFI_REG_BACKPLANE_ROUTE L"TcmBackplaneRoute"
#define APPLE_BCM_WIFI_REG_BACKPLANE_BASE L"TcmBackplaneBase"
/*
 * How long the completion poll waits for the firmware to overwrite the
 * top-of-RAM word, in milliseconds. Default APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS
 * (5000, brcmfmac's BRCMF_PCIE_FW_UP_TIMEOUT), clamped to [1000, 60000].
 *
 * WHY A KNOB. MEASURED 2026-08-03 (0.29.0.0): the signed firmware DID come
 * up -- a later start found the top-of-RAM word changed to 0x00421800, a
 * plausible shared-info address inside the RAM window -- but the 5-second
 * poll of that boot never read the word (the liveness gate misclassified an
 * unimplemented DLLLA bit as a down link), so the publish LATENCY of this
 * part's signed boot has never actually been measured. If it exceeds 5
 * seconds, this knob is one registry write instead of a rebuild.
 */
#define APPLE_BCM_WIFI_REG_FW_UP_TIMEOUT L"FwUpTimeoutMs"

/*
 * THE SEED REPLAY KNOB (0.67.0.0). REG_BINARY, exactly 0x100 bytes, absent
 * by default. When present and well-formed, its bytes REPLACE the
 * BCryptGenRandom seed in the signed-boot trailer, and firmware_seed_state
 * records FORCED so the record can never pass the substitution off as an
 * organic boot. Wrong type or length is refused, recorded as
 * OVERRIDE_MALFORMED, and the boot proceeds on the RNG seed -- a malformed
 * knob must degrade to the default behaviour, not to a half-applied one.
 *
 * WHY A KNOB. Signed boot completes 2-in-7 with byte-identical recorded
 * inputs (the v39 five-boot diff); the seed is the one per-boot-varying
 * input. v44 records the seed of every boot; this knob replays a recorded
 * seed on demand. If the outcome follows the seed, the mechanism is
 * confirmed in two boots with no rebuild -- the same shape as FwUpTimeoutMs
 * and HostReadyForce, both of which earned their place.
 */
#define APPLE_BCM_WIFI_REG_FW_SEED_OVERRIDE L"FwSeedOverride"

/*
 * ==========================================================================
 * THE ARMING KNOB FOR THE DIRECT BAR2 ROUTE. DEFAULT 0. (0.40.0.0)
 * ==========================================================================
 *
 * MEASURED 2026-08-06: AppleBcmWifiHwProbeTcmAperture() sets
 * hw->TcmDecodeProven = TRUE from ARITHMETIC alone -- "resource 2 is the flat
 * TCM aperture on BCM4388, this is the native brcmfmac contract". That single
 * assignment re-opened the total gate 0.25.0.0 closed, and it is why the
 * driver takes an external abort inside HwRead32() on every boot and hangs the
 * guest at the hypervisor BEFORE SSH comes up. A driver that cannot be
 * inspected after it fails cannot be debugged, and it blocks every other
 * workstream on the machine.
 *
 * "brcmfmac says so" is inheritance, not measurement, and inheritance is
 * precisely what the aperture question has already falsified twice on this
 * part. So the assertion now needs an explicit, per-boot, human-set arming
 * value; without it the driver refuses the route, publishes a complete
 * record, and fails the start with a problem code.
 *
 * Set to 1 in
 *   HKLM\SYSTEM\CurrentControlSet\Services\AppleBcmWifi\Parameters
 * ONLY for a boot whose purpose is to reproduce the abort. Expect the guest
 * to die when you do.
 */
#define APPLE_BCM_WIFI_REG_TCM_DIRECT_ARMED L"TcmDirectArmed"

/*
 * ==========================================================================
 * THE DIRECT BULK-DOWNLOAD OPT-OUT. DEFAULT 1. (0.72.0.0)
 * ==========================================================================
 *
 * Selects whether the firmware download's TCM WRITES may take the direct
 * BAR2 bulk path (brcmfmac's memcpy_toio over the ioremapped BAR2 at
 * rambase, pcie.c:2064-2065) instead of ~750k individual stores through the
 * 4 KiB BAR0 backplane window -- the many-second boot stall 0.72 removes.
 *
 * Why it may default ON where TcmDirectArmed's history says BAR2 is lethal:
 * this knob governs WRITES ONLY, and it does not bypass a single proof --
 * the route arms only after (1) the sys_mem reset->up edge completed this
 * boot, (2) the two-ended posted-write gate PROVED both ends of the RAM
 * window store data, and (3) a one-word BAR2 posted write was confirmed via
 * PCI Status (config space, root-complex terminated, cannot fault) and read
 * back through the already-licensed backplane window. A PCIe memory write
 * is POSTED: an undecoded target drops it and latches Status; only a READ
 * can abort, and no read gate is relaxed anywhere. The 2026-08-01 lesson
 * ("cannot fault" is not "cannot wedge") is answered by the same
 * preconditions the 0.68 SSRESET boot path established -- and by this
 * being one registry write to turn off.
 *
 * Set to 0 to force the windowed backplane copy for a boot;
 * download_route/download_route_detail record whichever way it went.
 */
#define APPLE_BCM_WIFI_REG_TCM_DIRECT_DOWNLOAD L"TcmDirectDownload"

/*
 * ==========================================================================
 * THE BISECTION PROBE'S OWN KNOB. DEFAULT 0. (0.46.0.0)
 * ==========================================================================
 *
 * The three-point probe added in 0.43 rode on TcmDirectArmed, which defaults
 * to 1 -- so it fired on every armed start, including the AFTER_D0_EDGE slot
 * that runs inside EvtDeviceD0Entry, long before the TCM gate. That is a
 * BAR2 read at RamBase issued before anything has established the aperture,
 * and on a cold start it is an external abort that ends the boot at stage 9
 * with tcm_gate still NOT_REACHED.
 *
 * It was built to locate the closure and it did. Instrumentation that can
 * kill the machine gets to be default-on for exactly as long as it is the
 * primary question; after that it is a hazard sitting in the start path. So
 * it now has its own value and defaults OFF, and re-arming it is one
 * reg add away when a specific interval needs bisecting again.
 *
 * IT IS A BITMASK OF SLOTS, NOT A BOOLEAN (0.48.0.0), because the three
 * probes are not equally safe and we now know which one is not:
 *
 *   0x1  AFTER_D0_EDGE     inside EvtDeviceD0Entry
 *   0x2  DOWNLOAD_ENTRY    after the interrupt connect
 *   0x4  AFTER_REEDGE      after the pre-copy edge, just before the copy
 *
 * MEASURED 2026-08-06, driver 0.45, generations 49 (cold) and 51 (warm):
 * BOTH runs recorded tcm_probe_attempted 1 with tcm_probe_succeeded 0 -- they
 * died inside slot 0x1. So the D0Entry edge does NOT leave the aperture live,
 * warm or cold, and arming 0x1 costs a boot for an answer already in hand.
 * Arm 0x4 to bracket the interval that actually varies.
 */
#define APPLE_BCM_WIFI_REG_TCM_PROBE_ARMED L"TcmProbeArmed"

/*
 * Signal host-ready on H2DMailbox1 even when the firmware did not advertise
 * HOSTRDY_DB1. REG_DWORD, DEFAULT 0 -- measurement first, always.
 *
 * MEASURED 2026-08-06, 0.58 gen 109: the firmware is provably alive
 * (post_release_changed 0xE, signed_step 18, shared word moved) and consumes
 * NOTHING -- ten requests published to TCM, 266 doorbells to the correct
 * 0x0a20, every write returned, device read index zero throughout. The one
 * host action that tells msgbuf firmware to start is host-ready, and this
 * driver writes it only when the advertised bit is set.
 *
 * So: read firmware_shared_flags first. If HOSTRDY_DB1 (0x10000000) is
 * absent, this knob tests whether the firmware wants the doorbell anyway
 * without costing another build -- and host_ready_state records FORCED, so a
 * doorbell we chose to send can never be mistaken for one the firmware asked
 * for. That distinction is the whole reason this is a knob and not a change.
 */
#define APPLE_BCM_WIFI_REG_HOST_READY_FORCE L"HostReadyForce"

/*
 * OR APPLE_BCM_WIFI_HOSTCAP_DS_INBAND_DW (0x2000) into the host_cap word.
 * REG_DWORD, DEFAULT 0 -- the reference writes DS_NO_OOB_DW ONLY
 * (pcie.c:1856, "Disable DS: this is not currently properly supported"),
 * with the SAME firmware flags this part publishes, so parity with the
 * reference is the default and stays the default.
 *
 * WHY THE KNOB EXISTS. MEASURED gen 196 (0.68): firmware_shared_flags
 * 0x78010007 -- the firmware ADVERTISES INBAND_DS (bit30, 0x40000000,
 * BRCMF_PCIE_SHARED_INBAND_DS pcie.c:230) and NO_OOB_DW (bit29) -- and the
 * first control command timed out with the transport byte-identical to the
 * reference. If the next record shows the firmware consumed nothing while
 * doorbell+submit are proven, an in-band deep-sleep wake contract the
 * reference never exercises is one of two remaining candidates, and this
 * knob tests it in one boot without a rebuild (the HostReadyForce pattern).
 * host_cap_state records DS_INBAND_FORCED so a forced bit can never read as
 * an organic measurement.
 */
#define APPLE_BCM_WIFI_REG_HOST_CAP_DS_INBAND L"HostCapDsInbandDw"

/*
 * The word written and expected back by the round-trip probe, and its
 * complement for the second pass.
 *
 * TWO PASSES WITH DIFFERENT VALUES, because one pass cannot tell a working
 * memory from a bus that returns the last value it saw. A single write of
 * 0x4388a5a5 followed by a read of 0x4388a5a5 is equally consistent with
 * "the SRAM stored it" and with "the read was served from a write buffer or a
 * stale latch". Writing the complement and reading it back too costs one more
 * transaction and eliminates that entire class.
 *
 * The original contents are saved before the first write and restored after
 * the last read, so the probe leaves the RAM exactly as it found it -- which
 * matters because the very next thing the download does is checksum what it
 * wrote.
 */
#define APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN 0x4388a5a5u
#define APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2 0xbc775a5au

#define APPLE_BCM_WIFI_PCIE2_CONFIGADDR 0x0120u
#define APPLE_BCM_WIFI_PCIE2_CONFIGDATA 0x0124u
#define APPLE_BCM_WIFI_PCIE2_CFGREG_BAR2_CONFIG 0x04e0u
#define APPLE_BCM_WIFI_PCIE2_CFGREG_TLCNTRL_5 0x0814u

/*
 * ==========================================================================
 * THE CLOCK/POWER DOMAIN REGISTERS -- READ-ONLY, AND NEW IN 0.40.0.0.
 * ==========================================================================
 *
 * These live in the PCIe2 core's register page, not in config space, and
 * they are the one register bank in this part that reports whether the
 * domain BEHIND the BAR2 aperture is actually powered and clocked.
 *
 * Provenance is m1n1's hypervisor tracer regmap, which was written by
 * observing macOS's own driver on BCM4388 silicon -- so unlike almost
 * everything else in this driver, the NAMES here are measured from Apple
 * rather than inherited from brcmfmac (which has no clock/power management
 * for PCIe at all; verified: zero CLK_CTL/PWR_CTL/ForceHT hits in the Asahi
 * reference pcie.c and chip.c):
 *
 *   REG_CLK_CTL  @ 0x1e0  FORCEALP, FORCEHT, FORCEILP, ALPAVAIL, HTAVAIL,
 *                         HAVEALP, HAVEHT, BP_ON_ALP, BP_ON_HT
 *   REG_PWR_CTL  @ 0x1e8  PWRON_DMN0-4, ST_DMN0-4, BT_STATUS
 *     (m1n1/proxyclient/hv/trace_wlan.py:244-276, 408-409)
 *   CLK_CTL_ST   @ config 0xa8, the shadow of the same clock request/status
 *     (trace_wlan.py:37)
 *
 * READ ONLY. 0.40.0.0 samples them and writes nothing: the hypothesis
 * ("BAR2 decodes dead because its domain is gated") is confirmed or killed
 * by a difference between the Windows dead state and the m1n1 live state,
 * and a driver that starts requesting domains before that difference is
 * measured would be one more untested reset choreography.
 */
#define APPLE_BCM_WIFI_PCIE2_CLK_CTL 0x01e0u
#define APPLE_BCM_WIFI_PCIE2_PWR_CTL 0x01e8u
#define APPLE_BCM_WIFI_PCI_CFG_CLK_CTL_ST 0xa8u

#define APPLE_BCM_WIFI_PCI_CFG_INTMASK 0x94u
#define APPLE_BCM_WIFI_PCI_CFG_BAR0_WINDOW2 0x70u
#define APPLE_BCM_WIFI_PCI_CFG_BAR0_CORE2_WINDOW1 0x74u
#define APPLE_BCM_WIFI_PCI_CFG_BAR0_CORE2_WINDOW2 0x78u
#define APPLE_BCM_WIFI_PCI_CFG_BAR0_WINDOW1 0x80u
#define APPLE_BCM_WIFI_PCI_CFG_BAR2_WINDOW 0x84u
#define APPLE_BCM_WIFI_PCI_CFG_SUBSYSTEM_CONTROL 0x88u


/*
 * REG_BAR2_CONFIG, the endpoint's own description of what BAR2 decodes.
 *
 * 0x4E0 is an offset in the endpoint's EXTENDED PCI config space -- that is
 * how brcmfmac treats it: brcmf_pcie_reset_device() saves and restores it
 * alongside STATUS_CMD (0x04), PM_CSR (0x4C), the MSI block and
 * LINK_STATUS_CTRL2 (0xDC) through the indirect CONFIGADDR/CONFIGDATA path
 * (pcie.c:735-747, :795-808), and every other member of that list is a plain
 * config-space offset.
 *
 * That matters because it means there are TWO independent ways to read it,
 * and both are terminated by the root complex rather than by the endpoint's
 * BAR decoder, so neither can wedge:
 *
 *   1. the PCIe2 core's indirect path through the FIXED BAR0 aperture
 *      (AppleBcmWifiHwReadBar2ConfigReadOnly), and
 *   2. a direct extended-config read at 0x4E0.
 *
 * Both are taken, and both are recorded, precisely so they can be compared.
 * If they agree, the value is trustworthy; if they disagree, one of the two
 * paths is lying and that is itself the finding.
 */
#define APPLE_BCM_WIFI_PCI_CFG_EXT_BAR2_CONFIG 0x4e0u

/*
 * THE WHOLE BAR-CONFIG BLOCK, NOT ONE REGISTER (0.27.0.0).
 *
 * brcmfmac names two members of this block and no more:
 *
 *     #define BRCMF_PCIE_CFGREG_REG_BAR2_CONFIG   0x4E0
 *     #define BRCMF_PCIE_CFGREG_REG_BAR3_CONFIG   0x4F4
 *
 * (pcie.c:281-282; both appear in brcmf_pcie_reset_device()'s save/restore
 * list at pcie.c:668-669). The GAP between them is 0x14 -- five dwords -- so
 * "BAR2_CONFIG" is the FIRST dword of a five-dword per-BAR descriptor, not a
 * scalar. Reading only 0x4E0 and reasoning about it as if it were the whole
 * story is how nine boots produced a single number that explained nothing.
 *
 * WHY READ THE WHOLE BLOCK. The one hypothesis this driver cannot presently
 * distinguish is "the BAR2 aperture is internally sized to 2 MB while the BAR
 * claims 16 MB" -- which is precisely what brcmf_pcie_attach()'s comment
 * ("BAR1 window may not be sized properly") says this register exists to fix.
 * A size field lives SOMEWHERE in this block; one dword may or may not be it.
 * Eight dwords cost eight config reads and settle it by inspection instead of
 * by another boot.
 *
 * AND THE COST IS ZERO. Every one of them is a PCI config read: terminated by
 * the ROOT COMPLEX, not by the endpoint's BAR decoder, so none can abort and
 * -- the property that actually matters after the 2026-08-01 wedge -- none can
 * fail to complete. Both routes to them are taken (extended config directly,
 * and the PCIe2 core's own CONFIGADDR/CONFIGDATA indirection through the FIXED
 * BAR0 aperture) precisely so a disagreement between them is itself a finding.
 */
#define APPLE_BCM_WIFI_PCI_CFG_EXT_BAR3_CONFIG 0x4f4u
#define APPLE_BCM_WIFI_BAR_CONFIG_BLOCK_WORDS 8u

#define APPLE_BCM_WIFI_PCI_CFG_VENDOR_DEVICE 0x00u
#define APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS 0x04u
#define APPLE_BCM_WIFI_PCI_CFG_BAR2 0x18u
#define APPLE_BCM_WIFI_PCI_CFG_CAP_POINTER 0x34u
#define APPLE_BCM_WIFI_PCI_CAP_ID_EXPRESS 0x10u
/* Within the PCI Express capability: Link Control (low half) / Link Status
 * (high half) share the dword at capability + 0x10. */
#define APPLE_BCM_WIFI_PCIE_CAP_LINK_CONTROL_STATUS 0x10u
/* Link Capabilities, capability + 0x0C. Bit 20 is DLL Link Active Reporting
 * Capable, which gates whether Link Status bit 13 means anything at all. */
#define APPLE_BCM_WIFI_PCIE_CAP_LINK_CAPABILITIES 0x0cu
#define APPLE_BCM_WIFI_PCI_CAP_WALK_MAX 48u

/*
 * How long to let the chip settle after the CA7 is released before ANY BAR is
 * touched, and how often to re-check afterwards.
 *
 * brcmfmac has no equivalent: its poll loop simply does msleep(50) and reads
 * (pcie.c:2107-2112), because on the platforms it targets a read of a
 * non-responding endpoint returns 0xffffffff. On J414s that same read is a
 * synchronous external abort that no driver-side construct can catch, so the
 * settle is not a nicety here -- it is the difference between a diagnosable
 * failure and a dead machine. MEASURED 2026-08-01: after the signed release
 * the ENTIRE endpoint stopped answering, BAR0 and BAR2 alike.
 */
#define APPLE_BCM_WIFI_FW_SETTLE_MS 250u
#define APPLE_BCM_WIFI_FW_POLL_INTERVAL_MS 50u
#define APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK 0x00000003u

/* ==========================================================================
 * Arena budget
 * ==========================================================================
 *
 * One DART-mapped arena holds every device-visible buffer (see
 * AppleBcmDartClient.h for why there is exactly one). Sized from the ring
 * geometry in AppleBcmWifiGetCommonRingLayout() plus the bounce pools below,
 * with headroom; the WiFi partition is 24 MiB, so 4 MiB is comfortable and
 * still leaves the accounting obviously safe.
 */
#define APPLE_BCM_WIFI_ARENA_BYTES (4u * 1024u * 1024u)

/*
 * RX and TX bounce pools.
 *
 * NetAdapterCx hands the driver RX buffers it allocated itself
 * (NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED) and TX fragments in
 * ordinary system memory. None of that memory is inside the DART-mapped
 * arena, and it cannot be: the DART translates only what the provider mapped,
 * and mapping arbitrary per-packet pages would mean a page-table write and a
 * shared SID-1 TLB flush per packet.
 *
 * So the datapath bounces: RX buffers posted to the device come from the
 * arena and are copied into the OS's receive buffer on completion; TX payloads
 * are copied from the OS's fragments into an arena buffer before the flow-ring
 * descriptor is posted. This is a real memcpy per packet, and it is the
 * correct trade here -- a per-packet TLB flush on a domain shared with the
 * Bluetooth function would be far worse.
 */
#define APPLE_BCM_WIFI_RX_BUFFER_SIZE 2048u
#define APPLE_BCM_WIFI_RX_BUFFER_COUNT 1024u
#define APPLE_BCM_WIFI_TX_BUFFER_SIZE 2048u
#define APPLE_BCM_WIFI_TX_BUFFER_COUNT 512u
#define APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE 4096u
#define APPLE_BCM_WIFI_EVENT_BUFFER_SIZE 2048u
#define APPLE_BCM_WIFI_EVENT_BUFFER_COUNT 8u
/*
 * The IOCTL-RESPONSE pool (0.70.0.0).
 *
 * brcmfmac keeps the ioctl REQUEST buffer (msgbuf->ioctbuf, msgbuf.c:289,
 * allocated at msgbuf.c:1727-1732) SEPARATE from the ioctl RESPONSE buffers,
 * and posts a POOL of BRCMF_MSGBUF_MAX_IOCTLRESPBUF_POST == 8 response
 * buffers (msgbuf.c:85) on the control submit ring at attach
 * (brcmf_msgbuf_rxbuf_ioctlresp_post, msgbuf.c:1122-1128, via
 * brcmf_msgbuf_rxbuf_ctrl_post, msgbuf.c:1049-1119). This driver used to
 * post exactly ONE response buffer -- and it was the SAME DMA buffer the
 * IOCTL request names as its input (hw->IoctlIova), an aliasing the
 * reference never creates. The pool below removes both divergences: the
 * request keeps hw->IoctlIova to itself, responses land in their own
 * buffers, identified by the completion's request_id (the posted buffer's
 * id, msgbuf.c:905).
 *
 * Each pool buffer reuses APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE (4096). The
 * reference posts 8192-byte control packets (BRCMF_MSGBUF_MAX_CTL_PKT_SIZE,
 * msgbuf.c:83); 4096 still bounds every response this driver can request,
 * because output_buf_len <= APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE by the
 * AppleBcmWifiHwIoctl() parameter check. FLAGGED as a size divergence, not
 * a behavioural one.
 */
#define APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT 8u
/*
 * BRCMF_TX_IOCTL_MAX_MSG_SIZE == ETH_FRAME_LEN + ETH_FCS_LEN == 1518
 * (core.h:37): the bound the reference applies to the wire input_buf_len
 * (msgbuf.c:500).
 */
#define APPLE_BCM_WIFI_TX_IOCTL_MAX_MSG_SIZE 1518u

/* Bounded waits. Every one of these exists so that a missing interrupt or a
 * dead firmware produces a specific, logged timeout rather than a hang. */
#define APPLE_BCM_WIFI_IOCTL_TIMEOUT_MS 2000u
#define APPLE_BCM_WIFI_RING_POLL_INTERVAL_MS 2u

/* One common ring's host-side state. */
typedef struct _APPLE_BCM_WIFI_RING {
    struct apple_bcm_wifi_ring_state State;
    PUCHAR Virtual;   /* arena VA of the ring buffer */
    uint64_t Iova;    /* device-visible address of the ring buffer */
    /*
     * Where this ring's write/read index slots live. The MEANING depends on
     * hw->DmaIndexMode (0.71.0.0):
     *   TCM mode  -- a TCM address, accessed with TcmRead16/TcmWrite16 at a
     *                sizeof(u32) stride (pcie.c:1422-1430).
     *   DMA mode  -- a byte offset into hw->IndexBufferVirtual, the
     *                host-memory index block the firmware DMAs, at a
     *                dma_idx_sz stride (pcie.c:1432-1470).
     * Only AppleBcmWifiRingIndexRead16/Write16 may dereference these; they
     * dispatch on the mode exactly as devinfo->read_ptr/write_ptr do.
     */
    uint32_t WriteIndexSlot;
    uint32_t ReadIndexSlot;
    uint16_t Id;
    BOOLEAN HostToDevice;
    BOOLEAN Live;
} APPLE_BCM_WIFI_RING, *PAPPLE_BCM_WIFI_RING;

/* Selected PCIe2 register layout, chosen from the live core revision. */
typedef struct _APPLE_BCM_WIFI_REGINFO {
    uint32_t IntMask;
    uint32_t MailboxInt;
    uint32_t MailboxMask;
    uint32_t H2DMailbox0;
    uint32_t H2DMailbox1;
    uint32_t IntD2HDoorbell;
    uint32_t IntFn0;
    uint8_t Revision;
    BOOLEAN Is64;
} APPLE_BCM_WIFI_REGINFO, *PAPPLE_BCM_WIFI_REGINFO;

typedef struct _APPLE_BCM_WIFI_HARDWARE {
    /* Discovered core geometry. */
    struct apple_bcm_wifi_core_info ChipCommon;
    struct apple_bcm_wifi_core_info Pcie2;
    struct apple_bcm_wifi_core_info ArmCore;
    struct apple_bcm_wifi_core_info SysMem;
    struct apple_bcm_wifi_core_info Gci;
    BOOLEAN ArmIsCa7;
    /* Whether the EROM walk actually found SysMem. Its absence used to be a
     * warning; it is now fatal, because it is the only source for the RAM
     * size that is not a guess. */
    BOOLEAN SysMemPresent;

    uint32_t RamBase;
    uint32_t RamSize;

    /*
     * The size the memory core's own bank registers reported, kept separately
     * from RamSize so a firmware image's ramsize override
     * (brcmf_pcie_adjust_ramsize(), pcie.c:1595-1614) does not erase the
     * measurement it overrode. Zero means the derivation never ran.
     */
    uint32_t RamSizeDerived;
    /*
     * TRUE only once RamBase/RamSize are derived AND the memory core has been
     * observed out of reset with its clock on. Until then
     * AppleBcmWifiPlanTcmAccess() refuses EVERY BAR2 access, because on this
     * platform an offset the aperture covers but the silicon does not back is
     * an Unsupported Request, which is a trapped external abort, which stops
     * the guest. See the measured fault in AppleBcmWifiCore.c.
     */
    BOOLEAN TcmWindowProven;
    /*
     * TRUE only once something that CANNOT FAULT has shown that the endpoint
     * actually claims [RamBase, RamBase + RamSize).
     *
     * TcmWindowProven above is a arithmetic fit against the length the PnP
     * arbiter granted, and this driver's own measurements say that is
     * NECESSARY AND NOT SUFFICIENT: on this unit BAR2 is granted 16 MB and
     * decodes [0, 0x1fffff], dying at 0x200000 -- which is exactly RamBase.
     * A READ of an address the silicon does not back is a synchronous
     * external abort, i.e. a bugcheck in a driver thread, so no TCM access
     * may reach the silicon on the strength of the fit check alone.
     *
     * The only proof available that cannot itself fault is the posted-write
     * probe (writes are posted; the endpoint records its refusal in PCI
     * Status, which is read back through config space). That probe is
     * default-OFF, so the shipped default is "never proven" and therefore
     * "no TCM access at all" -- which is exactly the intended behaviour.
     */
    BOOLEAN TcmDecodeProven;
    /*
     * WHICH ROUTE, IF ANY, TCM ACCESSES TAKE (0.27.0.0).
     *
     * enum apple_bcm_wifi_tcm_backend, kept as a ULONG so the header stays
     * free of the Core enum's include ordering. NONE is the shipped default
     * and means every TCM access is refused, exactly as 0.25/0.26 behaved.
     * BAR2 requires TcmDecodeProven, which nothing in this driver can set.
     * BACKPLANE requires TcmBackplaneProven, which only the round-trip probe
     * below can set, and only when the operator armed it.
     *
     * There is deliberately no "prefer" logic and no fallback: a route is
     * either proven this start or it is not used. A driver that silently
     * retried a failed BAR2 access through the backplane would make the two
     * routes' failure modes indistinguishable in the record, which is the one
     * thing this whole file exists to prevent.
     */
    ULONG TcmBackend;
    /* The backplane address TCM offset 0 maps to, from the Parameters key
     * (default 0 -- the flat model). Read once per start, recorded in
     * telemetry whether or not the route is used. */
    ULONG TcmBackplaneBase;
    /* TRUE only after a two-pattern write/read round trip at BOTH ends of the
     * RAM window came back correct through the BAR0 window. */
    BOOLEAN TcmBackplaneProven;
    /*
     * THE DOWNLOAD'S DIRECT-WRITE ARM (0.72.0.0). TRUE only for the span of
     * AppleBcmWifiHwDownloadFirmware(), and only once THIS boot has proven,
     * with no faultable step, that BAR2 stores a posted word at RamBase and
     * the licensed backplane window reads it back
     * (TcmDirectProveBar2Decode()). While set, TCM WRITES on the backplane
     * backend take the direct BAR2 bulk path -- posted stores, planner-
     * bounded per access -- instead of ~750k windowed per-word stores.
     * READS are untouched: every read keeps its two-ended decode gate.
     * Cleared unconditionally on every exit from the download, so
     * steady-state writes (host_cap, ring descriptors) keep the exact route
     * they have always used.
     */
    BOOLEAN TcmDirectWriteArmed;
    /* TRUE while the download's write primitives are being timed; cleared
     * with TcmDirectWriteArmed. Keeps KeQueryPerformanceCounter out of the
     * steady-state accessors. */
    BOOLEAN DownloadMeasureArmed;
    /* Accumulated QPC ticks / bytes across the download's TCM writes, and
     * the frequency they are converted with at finalize. */
    ULONG64 DownloadWriteTicks;
    ULONG64 DownloadWriteBytes;
    ULONG64 PerfFrequency;
    /* Broadcom vendor config windows, snapshotted while the device is
     * provably healthy (immediately before the CA7 release) so a lost BAR2
     * aperture can be restored to a MEASURED value rather than a guessed
     * one. See the block comment on APPLE_BCM_WIFI_PCI_CFG_BAR2_WINDOW. */
    ULONG Bar2Window;
    ULONG Bar0Window1;
    BOOLEAN VendorWindowsValid;

    APPLE_BCM_WIFI_REGINFO Reg;

    /*
     * TRUE once the BAR0 config-0x80 window has been pointed at the PCIe2 core
     * and left there. Every mailbox/doorbell access is a bare BAR0 + offset
     * read once this is set, which is what makes it legal from the ISR at
     * device IRQL. See the long comment in AppleBcmWifiHardware.c.
     */
    BOOLEAN Pcie2WindowLatched;

    /*
     * TRUE once the FIXED BAR0+0x2000 PCIe2 aperture has been cross-checked
     * against the windowed path on THIS boot (AppleBcmWifiHwVerifyFixedPcie2
     * Aperture()). The backplane TCM backend cannot latch the config-0x80
     * window -- latching would take the only route to TCM away -- so its
     * doorbell/mailbox accesses go through the fixed aperture instead, and
     * only after this verification. m1n1's tracer decodes BAR0+0x2000..0x2fff
     * as the PCIe2 core on this part (trace_wlan.py:547-560), and
     * AppleBcmWifiHwProbeMailbox() has read through it on every completion
     * poll since 0.15.0.0 without incident; this flag records that the
     * equality was MEASURED again on the boot that relies on it.
     */
    BOOLEAN FixedPcie2Verified;

    /*
     * How many times config 0x80 did not read back the value just written,
     * even after the rewrite brcmf_pcie_select_core() performs. Advisory --
     * see the long note on AppleBcmWifiSelectBackplaneWindow(). Reported in
     * start telemetry so a suspect window is a number rather than a theory.
     */
    ULONG WindowReadbackMismatches;

    /* Negotiated shared-info block. */
    APPLE_BCM_WIFI_SHARED_INFO Shared;
    APPLE_BCM_WIFI_RING_INFO RingInfo;
    uint32_t SharedAddress;
    uint16_t MaxRxBufPost;
    /* The FULL 32-bit rx_dataoffset word from shared+36. This was a uint16_t
     * decoded from the field's low half; brcmf_pcie_init_share_ram_info()
     * reads all 32 bits (pcie.c:1814-1815), and the D2H drain, the event
     * payload start and the RX fallback all apply it (msgbuf.c:1404-1405,
     * 1164-1165, 1210-1213). Bounded by APPLE_BCM_WIFI_RX_DATAOFFSET_LIMIT
     * at parse time. */
    uint32_t RxDataOffset;

    /*
     * Serialises every host-to-device submission ring operation.
     *
     * Reserving a slot, writing the descriptor into it and publishing the new
     * write index to TCM is one indivisible transaction: two producers that
     * interleave it either land two messages in the same slot or publish a
     * write index that has gone backwards, and neither is detectable
     * afterwards. This driver genuinely has concurrent producers --
     * AppleBcmWifiHwIoctl() runs at PASSIVE_LEVEL while the completion DPC
     * reposts event and RX buffers at DISPATCH_LEVEL, and both use the
     * control ring -- and it previously had no serialisation at all.
     *
     * brcmfmac has exactly this lock: brcmf_commonring_lock()/unlock()
     * (commonring.c:51-65) bracket every control-ring access in msgbuf.c
     * (:442, :611-612, :715, :1026).
     *
     * Acquired only around the short, upcall-free critical section inside
     * AppleBcmWifiRingSubmit(); nothing that can block or call back into the
     * network stack is ever done while it is held.
     */
    KSPIN_LOCK SubmitLock;

    /*
     * The submission lock for the BACKPLANE TCM backend, where publishing the
     * write index is a config-space window move and therefore PASSIVE_LEVEL
     * only. KeAcquireSpinLock raises to DISPATCH_LEVEL, which would make the
     * index publish refuse INSIDE the critical section -- so on that backend
     * the same critical section is guarded by this KMUTEX instead (mutex
     * acquisition leaves the thread at PASSIVE_LEVEL), and a submit attempted
     * above PASSIVE_LEVEL is refused as backpressure before any state is
     * touched. Only one of the two locks is ever in use on a given start,
     * selected once by the backend decision.
     */
    KMUTEX SubmitMutex;

    /* Rings. */
    APPLE_BCM_WIFI_RING CommonRings[APPLE_BCM_WIFI_COMMON_RING_COUNT];
    APPLE_BCM_WIFI_RING TxFlowRing;
    BOOLEAN TxFlowRingLive;
    uint16_t TxFlowRingId;
    APPLE_BCM_WIFI_RING TxUnicastFlowRing;
    volatile BOOLEAN TxUnicastFlowRingLive;
    volatile BOOLEAN TxUnicastFlowRingDeleted;
    BOOLEAN TxUnicastFlowRingCreated;
    uint16_t TxUnicastFlowRingId;
    UCHAR TxUnicastBssid[6];
    UCHAR TxUnicastSourceMac[6];

    /* Arena sub-allocations. */
    PUCHAR IoctlVirtual;
    uint64_t IoctlIova;
    /*
     * The IOCTL-RESPONSE pool (0.70.0.0): IOCTLRESP_BUFFER_COUNT buffers of
     * IOCTL_BUFFER_SIZE each, posted on the control submit ring at datapath
     * start, DISTINCT from the request buffer above -- see the pool comment
     * at APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT. IoctlRespLastBufferId is the
     * pool index the LAST IOCTL completion named in its request_id
     * (msgbuf.c:905 semantics); reset to the out-of-range sentinel
     * IOCTLRESP_BUFFER_COUNT before every submit so a stale id from a
     * previous command can never alias the next one's copy-out.
     */
    PUCHAR IoctlRespPoolVirtual;
    uint64_t IoctlRespPoolIova;
    ULONG IoctlRespLastBufferId;
    PUCHAR ScratchVirtual;
    uint64_t ScratchIova;
    PUCHAR RingUpdVirtual;
    uint64_t RingUpdIova;
    /*
     * HOST-MEMORY (DMA) RING INDICES (0.71.0.0). The firmware on this unit
     * advertises BRCMF_PCIE_SHARED_DMA_INDEX (shared flags bit16, measured
     * 0x78010007 every start gen 209-216), which means it reads its ring
     * indices out of HOST memory via DMA -- and the reference runs that mode
     * whenever advertised, dropping to TCM indices only when the coherent
     * alloc fails (pcie.c:1412-1430). 0.70 and earlier wrote TCM indices
     * unconditionally, so the firmware never saw the control-ring write
     * index move and GET_VERSION could never be answered.
     *
     * One arena block holds all four index arrays, laid out by
     * AppleBcmWifiComputeDmaIndexLayout() (== pcie.c:1437-1466); the four
     * hostaddr fields of the TCM ringinfo are programmed with its IOVAs.
     * DmaIndexMode selects the accessor backend; DmaIndexSize is the
     * EFFECTIVE per-slot size (0 in TCM mode; 2 or 4 in DMA mode -- this
     * firmware: 4, bit20 SHARED_DMA_2B_IDX clear).
     */
    PUCHAR IndexBufferVirtual;
    uint64_t IndexBufferIova;
    uint32_t IndexBufferSize;
    struct apple_bcm_wifi_dma_index_layout DmaIndexLayout;
    uint8_t DmaIndexSize;
    BOOLEAN DmaIndexMode;
    PUCHAR RxPoolVirtual;
    uint64_t RxPoolIova;
    PUCHAR TxPoolVirtual;
    uint64_t TxPoolIova;
    PUCHAR EventPoolVirtual;
    uint64_t EventPoolIova;

    /* Bounce-pool free lists, index-based so no pointer chasing at DISPATCH. */
    ULONG TxNextBuffer;
    uint8_t TxBufferIsDhcp[APPLE_BCM_WIFI_TX_BUFFER_COUNT];
    volatile LONG TxBufferIsEapol[APPLE_BCM_WIFI_TX_BUFFER_COUNT];
    volatile LONG PendingEapolTx;
    KEVENT EapolTxIdle;
    ULONG RxPostedCount;
    ULONG EventPostedCount;

    /* IOCTL channel. Serialized by IoctlMutex across concurrent PASSIVE WDI
     * work items so background maintenance (e.g. stray-roam DISASSOC or
     * SET_ADAPTER_CONFIGURATION MAC apply) never bounces DOT11_RESET / SCAN /
     * CONNECT / ADD_CIPHER_KEYS with STATUS_DEVICE_BUSY. */
    KMUTEX IoctlMutex;
    uint32_t NextRequestId;
    uint16_t NextTransactionId;
    volatile LONG IoctlPending;
    uint16_t IoctlStatus;
    uint16_t IoctlResponseLength;
    KEVENT IoctlComplete;

    /*
     * Interrupt accounting. These exist so "no interrupts ever arrived" is a
     * reportable fact rather than a mystery: MSI delivery is not yet proven on
     * this platform, so the driver must be able to say precisely whether it
     * ever saw one.
     */
    volatile LONG InterruptsClaimed;
    volatile LONG InterruptsSpurious;
    volatile LONG DpcRuns;
    volatile LONG LastMailboxStatus;
    /*
     * THE SINGLE-DRAINER TOKEN (0.32.0.0). 0 = free, 1 = a sweep is in
     * flight. Claimed with InterlockedCompareExchange by both the MSI DPC and
     * the poll timer; the loser returns rather than blocking, so neither path
     * can spin at DISPATCH_LEVEL and neither can enter AppleBcmWifiDrainRing()
     * concurrently with the other. It replaces the InterruptSeen gate, which
     * silenced the poll permanently after the first claimed interrupt -- see
     * AppleBcmWifiPollShouldDrain() in AppleBcmWifiCore.h.
     */
    volatile LONG DrainBusy;
    /* How many sweeps each source actually performed, and how many were
     * declined because the other source held the token. A poll count that
     * keeps rising with InterruptsClaimed at zero is this platform's measured
     * normal; a DpcDrains count that rises while PollDrains stays flat means
     * MSI finally works. */
    volatile LONG PollDrains;
    volatile LONG DpcDrains;
    volatile LONG DrainCollisions;
    /*
     * MSGBUF INSTRUMENTATION (0.53.0.0). Counters only -- nothing here alters
     * ring behaviour. They live as LONGs here and are Interlocked because
     * every one of them is incremented from paths that reach DISPATCH_LEVEL,
     * and are copied into the telemetry record at publish time (the same
     * shape as WindowReadbackMismatches). Copying at publish rather than
     * stamping in place is what keeps ServiceRings a pure stamper: it must
     * never publish, because it is reachable at DISPATCH_LEVEL and
     * AppleBcmWifiPublishTelemetry() does registry I/O.
     *
     * Passes counts ENTRIES into the sweep function; Sweeps counts the drains
     * that survived the single-drainer gate. The two differ by exactly the
     * refusals, and DrainCollisions above names the commonest cause -- so a
     * drain that is being starved by the other path is visible as such
     * instead of looking like an empty ring.
     */
    volatile LONG DoorbellWrites;
    /* Straddle the Pcie2Write32 that IS the doorbell: attempts is incremented
     * BEFORE it, completions AFTER it returns. attempts > completions means
     * the MMIO write did not come back -- which no single receipt bit can say,
     * and which gen 93 had no way to distinguish from never reaching it. */
    volatile LONG DoorbellAttempts;
    volatile LONG DoorbellCompletions;
    /* Every entry to the sample site in AppleBcmWifiRingSubmitLocked(), so a
     * retry storm is visible inside one record rather than only as a jump in
     * the cross-restart generation counter. */
    volatile LONG SubmitSiteEntries;
    volatile LONG ServiceRingsPasses;
    volatile LONG ServiceRingsSweeps;
    volatile LONG ServiceRingsMessages;
    volatile LONG PollServicePasses;
    volatile LONG PollServiceMessages;
    BOOLEAN InterruptSeen;
    BOOLEAN PolledFallbackActive;

    /*
     * The D11 chanspec io type, from BRCMF_C_GET_VERSION. 0 = never read.
     * brcmu_d11_attach() (brcmutil/d11.c) selects the D11N encoding when this
     * is 1 and the D11AC encoding otherwise; the two disagree about the same
     * bit patterns, so AppleBcmWifiDecodeChanspec() refuses to decode
     * anything while this is 0 rather than defaulting.
     */
    ULONG IoType;

    /*
     * NEGOTIATED FIRMWARE INTERFACE VERSIONS (0.74.0.0). One-time GETs
     * issued right after GET_VERSION proves the transport, ported from
     * brcmf_feat_attach()'s version block (Asahi reference,
     * feature.c:340-408):
     *
     *   JoinVersion   the "join" ext-join struct version: "join_ver"'s
     *                 major when the iovar exists (feature.c:363-366),
     *                 else the wlc_ver branch rule (14.2/14.4, 16.1+,
     *                 >= 17 => 1; feature.c:26-35,368-386), else 0. The
     *                 RAW major is stored -- the builders refuse > 1 at
     *                 use exactly as join_param.c:264-288 refuses it --
     *                 so a future firmware fails by name, not by layout.
     *   ScanVersion   "scan_ver"'s major, absent => 1 (feature.c:393-398).
     *                 Raw; ScanCore refuses > 2. 0 = never negotiated
     *                 (synthetic transport, or a start that died first):
     *                 consumers map 0 to the v1 default the legacy
     *                 builders always used.
     *   WlcVersion*   the "wlc_ver" majors, for the record and the rule.
     *   EventMsgsExtSupported  the "event_msgs_ext" int-GET probe
     *                 succeeded (feature.c:353): the 27-byte mask goes out
     *                 in the ext framing (fweh.c:526-533).
     */
    uint32_t JoinVersion;
    uint32_t ScanVersion;
    uint16_t WlcVersionMajor;
    uint16_t WlcVersionMinor;
    BOOLEAN EventMsgsExtSupported;
    BOOLEAN VersionsNegotiated;

    BOOLEAN ChipIdentified;
    BOOLEAN FirmwareRunning;
    BOOLEAN RingsLive;
    BOOLEAN HostReady;
} APPLE_BCM_WIFI_HARDWARE, *PAPPLE_BCM_WIFI_HARDWARE;

/* Forward declaration; the full device context lives in AppleBcmWifi.h. */
struct _APPLE_BCM_WIFI_DEVICE_CONTEXT;

/*
 * Stage 1: identify the chip through the dynamic backplane window and the
 * EROM. Reads ChipCommon's chipid and eromptr at SI_ENUM_BASE, walks the EROM,
 * locates ChipCommon/PCIe2/ARM/sys_mem/GCI, selects the PCIe2 register layout
 * from the live core revision, and establishes the firmware RAM window.
 *
 * Also cross-checks the project's own documented claim that ChipCommon is
 * additionally reachable at a fixed BAR0+0x3000: brcmfmac has no such fixed
 * window (only +0x1000 wrapbase-DMP and +0x2000 PCIe-enum are defined,
 * pcie.c:126-127), so that claim is unverified. Both reads are performed and
 * compared, and a disagreement is logged loudly -- one hardware run then
 * settles it for free, and nothing depends on the unverified path.
 */
NTSTATUS AppleBcmWifiHwIdentify(struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * Write the start record to the registry NOW, from wherever the caller is.
 *
 * WHY IT IS EXPORTED AT ALL (0.27.0.0). The backplane round-trip probe issues
 * three BAR0-windowed READS, and a windowed read of a backplane address
 * nothing answers is a synchronous external abort -- a bugcheck. Publishing
 * between the steps is the difference between a record that names the access
 * that killed the boot and a faulting address somebody has to reverse into a
 * hypothesis. It is exactly the discipline AppleBcmWifiSetTeardownStage()
 * already applies to the unwind path, and the probe has a better claim on it
 * than the unwind does.
 *
 * PASSIVE_LEVEL only; the implementation refuses and counts a call from
 * above it rather than bugchecking to prove the point.
 */
VOID AppleBcmWifiHwPublishTelemetryNow(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * The same publish, naming its own call site, and able to skip ZwFlushKey.
 *
 * THE SITE IS THE POINT (0.54.0.0). A publish placed mid-path leaves a record
 * whose later fields are all zero, and 0.53 proved that a reader cannot be
 * expected to reconstruct which flush produced the image they are holding:
 * gen 93's DOORBELL_ARMED read as "the doorbell failed" when it only meant
 * "the flush ran first". publish_last_site removes the guesswork permanently
 * -- everything stamped after the named site is unmeasured BY CONSTRUCTION.
 *
 * Flush = FALSE writes the value without forcing it through to the hive. Use
 * it for progress markers; reserve Flush = TRUE for records that may be this
 * machine's last words, because a synchronous hive flush inside a PnP start
 * callback is itself a hazard.
 *
 * PASSIVE_LEVEL only, enforced by the implementation.
 */
VOID AppleBcmWifiHwPublishTelemetryAtSite(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, uint32_t Site,
    BOOLEAN Flush);

/*
 * Sample the PCIe2 clock/power-domain registers into one v26 telemetry slot.
 *
 * READ-ONLY and abort-proof by construction:
 *   - 0x1e0/0x1e8 are PCIe2 register-page reads, taken through the fixed
 *     BAR0+0x2000 alias once it is armed and through the config-0x80 window
 *     otherwise. Both routes have been used for every register this driver
 *     has ever trusted; neither touches BAR2.
 *   - config 0xa8 is terminated by the root complex, so it cannot abort even
 *     if the endpoint has stopped claiming its apertures.
 * A route that is unavailable records a receipt and leaves the value zero;
 * it never fabricates a plausible register value.
 *
 * Slot is one of the APPLE_BCM_WIFI_POWER_SLOT_* values. PASSIVE_LEVEL is
 * not required for the fixed-alias route, but every caller today is PASSIVE.
 */
enum apple_bcm_wifi_power_slot {
    APPLE_BCM_WIFI_POWER_SLOT_PREPARE = 0,
    APPLE_BCM_WIFI_POWER_SLOT_D0_PRE = 1,
    APPLE_BCM_WIFI_POWER_SLOT_D0_POST = 2,
    APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD = 3,
};

VOID AppleBcmWifiHwSamplePowerDomain(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
    enum apple_bcm_wifi_power_slot Slot);

/*
 * Stage 2: quiesce the chip so firmware can be written into RAM. Disables
 * ASPM, issues the ChipCommon watchdog subsystem reset, restores ASPM, then
 * puts the ARM core and the D11 cores into the "passive" state
 * (brcmf_chip_set_passive -> ca7_set_passive, chip.c:1352-1364). Verifies the
 * CPU halt bit actually latched rather than trusting the write.
 */
NTSTATUS AppleBcmWifiHwSetPassive(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * Stage 3: copy the verified firmware image into the RAM window, build the
 * signed-boot rTLV trailer at the top of RAM, release the CA7 the way the
 * trailer demands, and wait for the firmware to publish its shared-info
 * address.
 *
 * `Firmware`/`Nvram`/`Signature` are the already-hash-verified blobs from the
 * manifest; this function never reads a file and never accepts an unverified
 * buffer.
 *
 * `Nvram` is the RAW staged file: the strip/pad/token step that
 * brcmf_fw_nvram_strip() performs (firmware.c:395-448) happens in here, not
 * in the caller, so that the length the trailer is laid out against and the
 * length actually pushed can never disagree.
 *
 * `Signature` may be NULL only on a part that does not require signed
 * firmware (AppleBcmWifiChipRequiresSignedFirmware()); on 4387/4388 a NULL
 * signature is a refusal, not a quieter unsigned boot. See
 * AppleBcmWifiSignedBoot.h for why that deviates from upstream.
 */
NTSTATUS AppleBcmWifiHwDownloadFirmware(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const UCHAR *Firmware,
    ULONG FirmwareLength, const UCHAR *Nvram, ULONG NvramLength,
    const UCHAR *Signature, ULONG SignatureLength);

/* Stage 4: parse the shared-info block and the ring-info block out of TCM. */
NTSTATUS AppleBcmWifiHwReadSharedInfo(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * Stage 5: build the five common rings in the arena, publish their base
 * addresses/geometry into the TCM ring-memory descriptors, and hand the
 * device the scratch and ring-update buffers.
 */
NTSTATUS AppleBcmWifiHwInitRings(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * Stage 6: post the initial IOCTL-response and event buffers, enable the
 * mailbox interrupt, and signal host-ready. After this the firmware may DMA.
 */
NTSTATUS AppleBcmWifiHwStartDatapath(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Stage 7: prove the firmware answers, by issuing GET_VERSION over msgbuf. */
NTSTATUS AppleBcmWifiHwQueryFirmwareVersion(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, char *Version,
    ULONG VersionSize);

/*
 * Stage 7b (0.74.0.0): negotiate the firmware interface versions the 0.73
 * builders are parameterized on -- "join_ver" / "wlc_ver" / "scan_ver" plus
 * the "event_msgs_ext" feature probe, ported from brcmf_feat_attach()'s
 * version block (feature.c:340-408). Fills the Hardware fields above and the
 * v50 telemetry receipts. Never fails the start: an absent iovar has a
 * defined default exactly as it does in the reference, so this returns
 * nothing -- the receipts are the result.
 *
 * PASSIVE_LEVEL, working transport required (call only after GET_VERSION
 * succeeded).
 */
VOID AppleBcmWifiHwNegotiateProtocolVersions(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * The measured radio capability set (0.74.0.0) -- everything the WiFiCx
 * band/PHY publication is allowed to say, each item read from the firmware
 * the way brcmf_setup_wiphybands() reads it (cfg80211.c:7474-7560), never
 * invented:
 *
 *   Chanspecs[]   the decoded "chanspecs" reply (cfg80211.c:6985, struct
 *                 brcmf_chanspec_list) under the GET_VERSION io type. Zero
 *                 entries = publish nothing; that is the fail-closed path.
 *   Nmode/Vhtmode/HeEnabled  the "nmode"/"vhtmode" int GETs and the "he"
 *                 xtlv ENABLE GET (cfg80211.c:7494-7517): which PHY
 *                 generations the firmware itself claims.
 *   RxStreams/TxStreams  popcount of "rxchain"/"txchain" (cfg80211.c:
 *                 7526-7550); 0 = the query failed, i.e. unmeasured.
 *   ProbeState    APPLE_BCM_WIFI_PHY_PROBE_* receipts for all of the above.
 */
#define APPLE_BCM_WIFI_MAX_CHANSPECS 256u

struct apple_bcm_wifi_radio_caps {
    NTSTATUS ChanspecsStatus;
    uint32_t ChanspecTotal; /* the count the firmware's reply claimed */
    uint32_t ChanspecCount; /* entries decoded into Chanspecs[] */
    struct apple_bcm_wifi_chanspec Chanspecs[APPLE_BCM_WIFI_MAX_CHANSPECS];
    uint32_t ProbeState;
    uint32_t Nmode;
    uint32_t Vhtmode;
    uint8_t HeEnabled;
    uint32_t RxStreams;
    uint32_t TxStreams;
};

/*
 * Fill *Caps from the firmware. PASSIVE_LEVEL; requires the transport up
 * (HostReady/FirmwareRunning) AND a read io type -- decoding chanspecs
 * under a guessed encoding is refused by construction. Individual probe
 * failures are recorded in ProbeState/ChanspecsStatus rather than failing
 * the call; the only error returns are "transport not up" and "io type
 * never read".
 */
NTSTATUS AppleBcmWifiHwQueryRadioCapabilities(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
    struct apple_bcm_wifi_radio_caps *Caps);

/*
 * Submit one IOCTL and wait for its completion. Bounded by
 * APPLE_BCM_WIFI_IOCTL_TIMEOUT_MS. If no interrupt has ever been observed the
 * wait additionally polls the completion ring, and says in the log that it is
 * doing so -- so a working-but-polled bring-up can never be mistaken for a
 * working interrupt path.
 */
NTSTATUS AppleBcmWifiHwIoctl(struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
                             uint32_t Command, const void *Input,
                             uint16_t InputLength, void *Output,
                             uint16_t OutputLength, uint16_t *ResponseLength);

/* Chunked CLM regulatory-blob download ("clmload"); without it the firmware has
 * no regulatory table and "chanspecs" is empty. BytesPushed may be NULL. */
NTSTATUS AppleBcmWifiHwDownloadBlob(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const char *LoadVar,
    const char *StatusVar, const UCHAR *Data, uint32_t Length,
    uint32_t *BytesPushed, uint32_t *FwStatusOut);

NTSTATUS AppleBcmWifiHwDownloadClm(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const UCHAR *Data,
    uint32_t Length, uint32_t *BytesPushed);

/* Query or apply the Broadcom "country" iovar (struct brcmf_fil_country_le).
 * Mirrors Linux brcmf_cfg80211_update_country with Apple's trivial ISO-3166
 * mapping (rev=0, falling back to rev=-1 if firmware requests default rev).
 * Non-fatal: callers keep firmware's existing regulatory table on refusal. */
NTSTATUS AppleBcmWifiHwGetCountry(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
    struct apple_bcm_wifi_country *Out);
NTSTATUS AppleBcmWifiHwSetCountry(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const char Alpha2[2]);

BOOLEAN AppleBcmWifiHwHasTxSpace(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

NTSTATUS AppleBcmWifiHwSetIovarU32(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const char *Name,
    uint32_t Value);

/* Activate firmware events (read-modify-write "event_msgs" at the firmware's own
 * mask length). Without it the chip emits no ESCAN_RESULT/LINK events. */
NTSTATUS AppleBcmWifiHwActivateEvents(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Runs one iovar op sequence (from AppleBcmWifiBuildConnectSequence etc.). */
NTSTATUS AppleBcmWifiHwRunIovarOps(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
    const struct apple_bcm_wifi_iovar_op *Ops, size_t OpCount);

/* Interrupt service: reads, masks and acknowledges the mailbox interrupt.
 * Returns TRUE only when this function's own interrupt was positively
 * identified. */
BOOLEAN AppleBcmWifiHwIsr(struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
                          BOOLEAN MessageSignaled);

/* Deferred processing: drains every D2H completion ring, then re-enables the
 * mailbox interrupt. */
VOID AppleBcmWifiHwDpc(struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Drains the D2H rings once without touching the interrupt mask; used by the
 * polled fallback and by the bounded IOCTL wait. */
VOID AppleBcmWifiHwServiceRings(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * One tick of the PASSIVE-LEVEL poll fallback (AppleBcmWifiEvtPollTimer):
 * drains the D2H rings and consumes any pending device-to-host mailbox data.
 * PASSIVE_LEVEL only -- on the backplane TCM backend every ring-index access
 * is a config-space window move. Returns the number of completions serviced
 * so the timer can self-demote on idleness exactly the way the measured
 * Bluetooth timer does.
 */
ULONG AppleBcmWifiHwPollService(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Returns the current single-queue TX slot in the DART arena.  The caller may
 * fill it and then call AppleBcmWifiHwSubmitPreparedTransmit(), avoiding an
 * intermediate full-frame copy.  TX capabilities expose one queue, so only
 * one producer can hold this pointer. */
PUCHAR AppleBcmWifiHwGetTxBuffer(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Submit the current TX slot after the caller has filled FrameLength bytes. */
BOOLEAN AppleBcmWifiHwSubmitPreparedTransmit(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG FrameLength);

BOOLEAN AppleBcmWifiHwSubmitPreparedTransmitEx(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG FrameLength,
    BOOLEAN RingDoorbell);

VOID AppleBcmWifiHwRingDoorbell(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Re-apply PM_OFF post-association and establish a dedicated unicast TX flow
 * ring targeting the associated AP BSSID. PASSIVE_LEVEL. */
VOID AppleBcmWifiHwConfigureConnectedLink(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const UCHAR Bssid[6]);

VOID AppleBcmWifiHwConfigureDonglePreUp(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
VOID AppleBcmWifiHwConfigureDongle(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
VOID AppleBcmWifiHwSetConnectedProfile(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, BOOLEAN Connected);

/* Immediately stop routing TX frames to the unicast flow ring (callable at
 * <= DISPATCH_LEVEL, e.g. from unsolicited disconnect/roam events). */
VOID AppleBcmWifiHwDetachUnicastFlowRing(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Detach and delete the unicast TX flow ring on firmware so disconnect/roam
 * never leaves a stale ring bound to an old AP BSSID or station MAC.
 * PASSIVE_LEVEL. */
VOID AppleBcmWifiHwTeardownUnicastFlowRing(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Wait up to TimeoutMs for any in-flight 802.1X/EAPOL TX frames (such as
 * 4-way handshake M4) to finish transmitting before installing pairwise/group
 * cipher keys (mirrors brcmfmac brcmf_netdev_wait_pend8021x). PASSIVE_LEVEL. */
VOID AppleBcmWifiHwWaitPendingEapolTx(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG TimeoutMs);

/* Clear pending EAPOL TX tracking on port reset or hardware stop. */
VOID AppleBcmWifiHwResetPendingEapolTx(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Create the single TX flow ring for the primary interface. */
NTSTATUS AppleBcmWifiHwCreateTxFlowRing(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
    const UCHAR SourceAddress[6], const UCHAR DestinationAddress[6]);

/* Quiesce: mask interrupts, mark the rings dead. Safe at any stage. */
VOID AppleBcmWifiHwStop(struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * The release-time F0-scoped quiesce reset (0.69.0.0): leave function 0 in
 * post-SSRESET reset on the way out, the brcmf_pcie_remove() /
 * brcmf_pcie_reset() discipline (pcie.c:2977, 1721) -- so the DART handback
 * never retracts mappings from under a still-mastering firmware and a warm
 * re-attach starts from a known state. Runs the IDENTICAL rev>=65 PCIe-F0
 * scoped SSRESET the attach path runs (Bluetooth's function 1 untouched by
 * construction); refuses fail-closed, with a recorded reason and zero device
 * accesses, when identify/BAR0/bus-interface preconditions are gone. Call
 * strictly AFTER AppleBcmWifiHwStop() and BEFORE the DART client release.
 * VOID: teardown must proceed whatever the outcome; the receipt is
 * release_quiesce_state / release_watchdog_state.
 *
 * 0.149.0.0: it must also run while the function is in D0 -- EvtDeviceD0Exit
 * for D3Final, or in place on a failed D0 entry -- because by the time
 * EvtDeviceReleaseHardware runs pci.sys has already moved the function to
 * D3hot. With the BAR gate closed it refuses (SKIPPED_NOT_D0); otherwise a
 * config-space proof of D0 + memory decode is taken first and a failed proof
 * refuses (SKIPPED_NOT_DECODING). Site is an APPLE_BCM_WIFI_QUIESCE_SITE_*.
 */
VOID AppleBcmWifiHwQuiesceForRelease(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG Site);

/*
 * The BAR access gate and the runtime rundown (0.149.0.0); the contract is
 * at HwBarGateClosed in AppleBcmWifi.h.
 *
 *   HwAccessBegin/End   bracket a runtime path that reaches the BARs. Begin
 *                       fails (and the caller must not touch the device)
 *                       once D0Exit has started or the gate is closed.
 *                       Callable at IRQL <= DISPATCH_LEVEL.
 *   HwClosing           D0Exit is draining: long loops stop early.
 *   HwDrainAccessors    PASSIVE_LEVEL. Marks the device closing and waits
 *                       for every holder to leave. Idempotent.
 *   HwCloseBarGate      no BAR access from here on (D0Exit, after its own
 *                       device steps). Idempotent.
 *   HwReopenBarGate     PrepareHardware and D0Entry: the function is in D0
 *                       again; the rundown is re-armed. Returns TRUE when it
 *                       actually reopened a closed gate.
 *   HwBarGateIsClosed   the current state, for planning.
 */
BOOLEAN AppleBcmWifiHwAccessBegin(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
VOID AppleBcmWifiHwAccessEnd(struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
BOOLEAN AppleBcmWifiHwClosing(struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
VOID AppleBcmWifiHwDrainAccessors(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
VOID AppleBcmWifiHwCloseBarGate(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
BOOLEAN AppleBcmWifiHwReopenBarGate(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
BOOLEAN AppleBcmWifiHwBarGateIsClosed(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * Config-space-only proof that function 0 is in D0 and decoding memory
 * (enum apple_bcm_wifi_function_decode); never touches a BAR. Fills the v76
 * release_decode_* receipt. PASSIVE_LEVEL (bus-interface config access).
 */
uint32_t AppleBcmWifiHwProveFunctionDecodes(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* ==========================================================================
 * Shared low-level accessors (config space, dynamic backplane window, TCM)
 * ==========================================================================
 * These live here rather than in AppleBcmWifi.c because both the bring-up
 * engine and the OTP reader need them, and having one implementation of the
 * config-0x80 windowing rule is the whole point.
 */
NTSTATUS AppleBcmWifiConfigRead32(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG Offset,
    PULONG Value);
NTSTATUS AppleBcmWifiConfigWrite32(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG Offset, ULONG Value);

/* Point the 4 KiB BAR0 window at `BackplaneAddress & ~0xfff` and verify the
 * readback. Leaves the window there; callers that care restore it.
 *
 * FAILS CLOSED. A non-success return means the window is NOT known to be
 * where it was asked to be, and the caller must not dereference BAR0: on this
 * platform a read the endpoint does not decode is an external abort that
 * m1n1 traps and the guest never returns from. */
NTSTATUS AppleBcmWifiSelectBackplaneWindow(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG BackplaneAddress,
    PULONG PageOffset);

/* Single windowed backplane register access. */
NTSTATUS AppleBcmWifiBackplaneRead32(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG BackplaneAddress,
    PULONG Value);
NTSTATUS AppleBcmWifiBackplaneWrite32(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG BackplaneAddress,
    ULONG Value);

/* Bulk windowed 32-bit read, split at 4 KiB boundaries. Used for the EROM
 * snapshot. */
NTSTATUS AppleBcmWifiReadBackplaneWords(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG BackplaneAddress,
    uint32_t *Buffer, ULONG WordCount);

/* The OTP shadow: 16-bit reads (brcmf_pcie_read_reg16, pcie.c:2115) of a
 * region that must fit inside ONE 4 KiB window. There is deliberately no
 * "read an arbitrary span of the backplane" primitive any more: the one that
 * existed read a whole page at a hard-coded address and froze the guest. */
NTSTATUS AppleBcmWifiReadBackplaneOtpWords16(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, ULONG BackplaneAddress,
    PUCHAR Buffer, ULONG ByteCount);

/* Called by the bring-up engine when a complete 802.3 frame has been received
 * and copied out of the arena. Implemented on the NDIS side
 * (AppleBcmWifi.c): stages the frame and notifies NetAdapterCx. */
VOID AppleBcmWifiIndicateReceive(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const UCHAR *Frame,
    ULONG FrameLength);

BOOLEAN AppleBcmWifiIndicateReceiveDeferred(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const UCHAR *Frame,
    ULONG FrameLength);

VOID AppleBcmWifiFlushRxNotification(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

VOID AppleBcmWifiNotifyTxSpaceAvailable(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* Called when a firmware event has been decoded; drives link state. */
VOID AppleBcmWifiIndicateEvent(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context,
    const struct apple_bcm_wifi_event *Event);

#endif
