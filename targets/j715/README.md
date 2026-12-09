# J715: MacBook Air 15" (M4)

**SoC:** T8132 · **GPU:** G16G (one cluster, 10 cores), firmware 25G83 · **CPU:** 4 P + 6 E cores

This fork brings up Windows 11 ARM64 on the M4 MacBook Air 15". The Windows side runs under
an EL2 hypervisor derived from `aura` and a Project Mu build derived from `mu`, both with the
M4 changes: [john239430/aura](https://github.com/john239430/aura/tree/m4-windows) and [john239430/mu](https://github.com/john239430/mu/tree/m4-windows), branch `m4-windows`. The Wi-Fi and
Bluetooth drivers are in [windows/](windows/README.md). The display-only and render-only GPU drivers
are still in a companion tree, **not yet in this repository**. The table says where each piece lives.
The same stack has test builds for the other M4 Macs: [targets/m4](../m4/README.md).

## Status

| Subsystem | State | How |
| :--- | :--- | :--- |
| **Boot & internal SSD** | ✅ | Windows boots from its own partition on the internal SSD. The hypervisor presents ANS as an emulated PCI NVMe controller. Its interrupt now goes to the core Windows routes it to: before, a raise on another core was lost and the request waited up to 100 ms, so Task Manager showed the SSD about 98% busy while idle (fixed in aura; first run on the Air pending). *(aura, Mu)* |
| **Boot without a host Mac** | 🟡 | Windows has started on the Air with no Mac attached: a one-time trial of the standalone Stage 2 from the Air's own EFI partition (2026-12-07), loading Mu, the loader and the trackpad firmware from Windows' ESP. Making it the default start is the owner's step. *(aura)* |
| **CPU / SMP & interrupts** | ✅ | 10 cores; the hypervisor's vGIC. No `AicHal`, no kernel patches (PatchGuard stays intact). *(aura)* |
| **CPU frequency** | 🟡 | P and E clusters set at launch, plus a hypervisor load governor. No PEP yet. *(aura, Mu)* |
| **Memory** | ✅ | Windows sees 32 GB at 7500 MT/s with part number "LPDDR5X-7500". SMBIOS has no LPDDR5X type, so the type reads LPDDR5, as on PCs with LPDDR5X. *(Mu)* |
| **Display** | 🟡 | A display-only WDDM driver, "Apple M4 Metal Graphics", on the iBoot framebuffer, which the hypervisor copies to the panel (2880 × 1864). Since 2026-12-08 it binds Mu's ACPI display device (`ACPI\NTAS0070`, whose resources hold the boot framebuffer), so Windows treats it as the boot display and no longer starts the Microsoft Basic Display Adapter. Windows still composes the desktop with its software renderer ("Microsoft Basic Render Driver") until the GPU driver drives the panel; its display mode commits the panel's mode (EDID timing, 59.998 Hz) but does not yet put frames on the panel. No DCP driver yet. *(companion)* |
| **3D GPU** | 🟡 | The M4 GPU is a WDDM adapter, "Apple M4 Metal Graphics", that runs Vulkan and OpenGL 4.6 apps with Mesa's asahi drivers. Since driver 1.0.0.36 Windows reports the Mac's 32 GB of unified memory as the GPU's dedicated memory (dxdiag: 32768 MB dedicated, plus Windows' 15 GB shared budget), as unified-memory GPUs report it; a registry switch turns it off. On 2026-12-08 the desktop compositor (DWM) ran on the M4 for the first time, and Windows now commits the panel's mode on the GPU driver. Fixed along the way: shared allocations (dxgkrnl's rule on CPU-visible memory outside the aperture), dxgkrnl's device information, and multi-context support for DWM. In tests Windows now runs the M4 as its only display (Basic Display off) with DWM on the GPU; DWM now runs on the M4 without crashing: it calls the driver on a 128 KB stack, so the Direct3D driver's entry points switch to a 16 MB fiber stack of the same thread when they run low. On 2026-12-09 the M4 drew the Windows sign-in screen: DWM composed it on the GPU and the driver put its frames on the panel (1,169 frames). It ran for about a minute before a GPU memory leak stopped DWM (closed buffers stayed mapped, and the Direct3D driver made a new scratch buffer per frame); both are fixed and under test, so everyday use stays on the display-only driver until the GPU desktop holds. The last fixes on the way: the driver now describes the display's surfaces with the panel's exact timing (59.998 Hz), which ended DWM's swap-chain rebuild loop. Task Manager lists only WDDM 2.0+ GPUs; the driver is WDDM 1.2. The `AppleAgxWddm` G16G port (below) is the long-term driver; its boot probe is queued. *(companion; port in this repo)* |
| **Keyboard & trackpad** | ✅ | The hypervisor presents the MTP keyboard and trackpad as USB HID: a keyboard and a Precision Touchpad, fitted to the trackpad's own size (asked at start-up; the J715 keeps its measured one). *(aura)* |
| **Wi-Fi** | ✅ | Broadcom BCM4388 (WiFiCx, native 802.11 data path, WPA2), [`bcm4388wcx`](windows/drivers/bcm4388wcx) 1.0.0.22. 1.0.0.23 picks the board file by the chip's OTP as macOS does, for every M4 module; built and queued for its first run. *(this repo)* |
| **Bluetooth** | ✅ | Broadcom BCM4388 HCI, [`bcm4388bt`](windows/drivers/bcm4388bt) 1.0.0.6. *(this repo)* |
| **USB-C** | 🟡 | The left port works as a USB 2 host (USB Ethernet works). No USB 3, Thunderbolt or right port yet. *(aura, Mu)* |
| **Battery** | 🟡 | The hypervisor reads the SMC battery keys and Mu publishes an ACPI battery. *(aura, Mu)* |
| **Audio** | ❌ | Not yet. J715 audio is AOP-managed (no MCA node). Upstream's M6 (J804) `AppleAopAudio` has the same CS42L84 codec and SN012776 amps; the M4's addresses for it are worked out and a read-only survey of the AOP is queued ([`aop_survey.py`](../m4/tools/aop_survey.py)). |
| **Camera, sleep** | ❌ | Not yet. |
| **Secure Boot (no test signing)** | ❌ | Test Signing required. |

## Boot chain without a host Mac

```mermaid
flowchart TB
    iboot["iBoot: custom boot object (hypervisor Stage 1)"]
    stage2["Hypervisor Stage 2 on the macOS-side ESP (standalone launch build)"]
    esp[("Windows ESP: AURA/MU.GZ · LOADER.GZ · TPFW.GZ")]
    hv["EL2 hypervisor: vGIC · emulated NVMe over ANS · USB HID keyboard + Precision Touchpad · CPU clocks · Wi-Fi/BT handoff · PMU clock"]
    mu["Mu UEFI (J715 ACPI)"]
    win["Windows 11 ARM64 (test-signed, no kernel patches)"]

    subgraph drv["Windows drivers on J715"]
        dod["Display-only driver (framebuffer)"]
        kmd["Render-only M4 GPU adapter + Mesa Vulkan/OpenGL"]
        wl["BCM4388 Wi-Fi + Bluetooth"]
        agxw["AppleAgxWddm J715 (this repo): boot probe built, queued"]
    end

    iboot --> stage2
    stage2 -- "reads" --> esp
    stage2 --> hv --> mu --> win
    win --- drv
```

## The AppleAgxWddm G16G port

The M4 follows the M3 Max path in `AppleAgxWddm`: one firmware processor, the same 31-object
InitData inventory, and the same native-AGX3 address-space holes in Mesa. What differs for J715:

- The GPU power domain is outside the SGX block: PMGR GFX at `0x380700250`, TVM gate at `0x380760800`.
- The firmware has two segments (`__TEXT` 0x60000, `__DATA` 0x13c000) and no `__DATA_SHARED_RO`.
- The SGX block is 0x4000000 long and gfx-asc 0x88000.
- GET_PARAMS: chip `0x8132`, HAL 200, USC 3.

The firmware session is the `agx16` core (`drivers/AppleAgxWddm/g16/`). It was proven on this
machine first inside the hypervisor, then from a Windows kernel driver: firmware READY,
compute and render jobs. `core/agxw_g16_boot.c` puts it behind the agx3 boot API.

```mermaid
flowchart LR
    a["A · Boot<br/>agx16 session behind the agx3 boot API<br/>(boot probe on hardware)"]
    b["B · Compute<br/>G16G compute submits per process VM"]
    c["C · Render<br/>TA/FS submits with agx16 encoders"]
    d["D · Display<br/>framebuffer scanout first, DCP later"]
    e["E · Mesa UMDs<br/>Vulkan · D3D12 · D3D11 (Triton + DXVK)"]
    a --> b --> c --> d --> e
```

| Phase | State |
| :--- | :--- |
| A · Boot | 🟡 Profile, identity, KMD ranges, the agx3 boot glue and the KMD backend (`km/AppleAgxWddmJ715*.c`, a one-shot boot probe) build; the probe is packaged as a test device ([`agxw-j715-probe`](windows/drivers/agxw-j715-probe/README.md)) and queued for its first run |
| B · Compute | ❌ |
| C · Render | ❌ |
| D · Display | ❌ |
| E · Mesa UMDs | ❌ (Glass's Mesa already treats G16G as a native AGX3 chip) |

## Hardware facts

| Item | Value |
| :--- | :--- |
| SGX | `0x300000000` + `0x4000000` |
| gfx-asc | `0x302600000` + `0x88000` |
| gfx-handoff | `0x107fff70000`, 16 KiB |
| gpu-region (TTBAT) | `0x107fffb8000`, 16 KiB |
| gfx-shared-region | `0x107fff78000`, 256 KiB |
| gfx-shared-l2-region | `0x107fff74000`, 16 KiB |
| `__TEXT` / `__DATA` | `0x10000cd0000` + `0x60000` / `0x10001e04000` + `0x13c000` |
| ID_VERSION | `0x0a021100` |
