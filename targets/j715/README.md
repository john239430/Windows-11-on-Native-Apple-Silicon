# J715: MacBook Air 15" (M4)

**SoC:** T8132 · **GPU:** G16G (one cluster, 10 cores), firmware 25G83 · **CPU:** 4 P + 6 E cores

This fork brings up Windows 11 ARM64 on the M4 MacBook Air 15". The Windows side runs under
an EL2 hypervisor derived from `aura` and a Project Mu build derived from `mu`, both with the
M4 changes: [john239430/aura](https://github.com/john239430/aura/tree/m4-windows) and [john239430/mu](https://github.com/john239430/mu/tree/m4-windows), branch `m4-windows`. The Wi-Fi and
Bluetooth drivers are in [windows/](windows/README.md). The display-only and render-only GPU drivers
are still in a companion tree, **not yet in this repository**. The table says where each piece lives.
The same stack has test builds for the other M4 Macs: [targets/m4](../m4/README.md).
Linux now runs on this Mac too, with almost everything Windows still lacks: see
[what Aurora Silicon has for the M4](upstream-2026-12-24.md) (December 24, 2026) and
[what's new upstream](upstream-2026-12-25.md) (December 25).

## Status

| Subsystem | State | How |
| :--- | :--- | :--- |
| **Boot & internal SSD** | ✅ | Windows boots from its own partition on the internal SSD. The hypervisor presents ANS as an emulated PCI NVMe controller. Its interrupt now goes to the core Windows routes it to: before, a raise on another core was lost and the request waited up to 100 ms, so Task Manager showed the SSD about 98% busy while idle (fixed in aura; first run on the Air pending). *(aura, Mu)* |
| **Boot without a host Mac** | 🟡 | Windows has started on the Air with no Mac attached: a one-time trial of the standalone Stage 2 from the Air's own EFI partition (2026-12-07), loading Mu, the loader and the trackpad firmware from Windows' ESP. Making it the default start is the owner's step. *(aura)* |
| **CPU / SMP & interrupts** | ✅ | 10 cores; the hypervisor's vGIC. No `AicHal`, no kernel patches (PatchGuard stays intact). *(aura)* |
| **CPU frequency** | 🟡 | P and E clusters set at launch, plus a hypervisor load governor. No PEP yet. *(aura, Mu)* |
| **Memory** | ✅ | Windows sees 32 GB at 7500 MT/s with part number "LPDDR5X-7500". SMBIOS has no LPDDR5X type, so the type reads LPDDR5, as on PCs with LPDDR5X. *(Mu)* |
| **Display** | 🟢 | The GPU driver, "Apple M4 Metal Graphics", is the boot display. It binds Mu's ACPI display device (`ACPI\NTAS0070`), so Windows starts no Microsoft Basic Display Adapter, and DWM composes the desktop on the M4. The driver puts DWM's frames on the iBoot framebuffer, which the hypervisor copies to the panel (2880 × 1864, 59.998 Hz). The everyday setup since 2026-12-09. No DCP driver yet. *(companion)* |
| **3D GPU** | 🟡 | The M4 GPU is a WDDM 1.2 adapter with Mesa's asahi drivers. It runs the desktop (DWM), Direct3D 10/11 apps at feature level 10_1 with 4x MSAA on colour and depth targets, Vulkan 1.4 and OpenGL 4.6. Chrome and Edge render on the M4 through ANGLE on Vulkan, with WebGL 2, when started with `--use-angle=vulkan --disable-direct-composition` (2026-12-11). A Direct3D texture test passes all 289 of its checks on the M4, alpha-only (A8) textures and 4x MSAA included. Still open: windowed Direct3D apps show what is behind them; window shadows are drawn wrong, so they stay off; feature level 11 needs DXVK, app by app. Task Manager lists only WDDM 2.0+ GPUs; the `AppleAgxWddm` G16G port (below) is the long-term driver. *(companion; port in this repo)* Windows lists one GPU: an older render-only copy of the same driver (`ROOT\AGX16RENDER`) had come back on through fallbacks and shared the GPU's reserved memory; session 187 turned it off again (2026-12-25), with Direct3D 11 (feature level 10_1), OpenGL and Vulkan checked on the one that's left. GPU clock: the driver (1.0.0.65) starts the GPU at S1, 338 MHz; session 185 ran it at S5 (1,056 MHz) and S9 (1,470 MHz), the GPU's own state register following each step, every frame exact. Raising it by itself waits for a temperature reading (the Air has no fan). |
| **Keyboard & trackpad** | ✅ | The hypervisor presents the MTP keyboard and trackpad as USB HID: a keyboard and a Precision Touchpad, fitted to the trackpad's own size (asked at start-up; the J715 keeps its measured one). *(aura)* |
| **Keyboard backlight** | 🟡 | Mu publishes the backlight (`ACPI\NTAS0051`: the fixed-PWM block `fpwm1` and its two PMGR power states, resolved by name from the ADT), and upstream's `AppleKbdBacklight` drives it: brightness set to full, off and half and read back on the Air (2026-12-10). This Mac has no keyboard-backlight keys; Windows sets the level. *(Mu; [drivers/AppleKbdBacklight](../../drivers/AppleKbdBacklight))* |
| **Wi-Fi** | ✅ | Broadcom BCM4388 (WiFiCx, native 802.11 data path, WPA2), [`bcm4388wcx`](windows/drivers/bcm4388wcx) 1.0.0.22. 1.0.0.23 picks the board file by the chip's OTP as macOS does, for every M4 module. 1.0.0.24 adds upstream Glass's throughput fix for this chip (authorizing the access point after the key install, and aggregation settings; 19× faster downloads upstream). Both are built and queued for their first run. *(this repo)* |
| **Bluetooth** | ✅ | Broadcom BCM4388 HCI, [`bcm4388bt`](windows/drivers/bcm4388bt) 1.0.0.6. *(this repo)* |
| **USB-C** | 🟡 | The left port works as a USB 2 host (USB Ethernet works). No USB 3, Thunderbolt or right port yet. *(aura, Mu)* |
| **Battery** | 🟡 | The hypervisor reads the SMC battery keys, and Mu publishes them as an ACPI battery (`PNP0C0A`) and power adapter (`ACPI0003`). Windows' own battery driver shows the charge level, the adapter and the remaining capacity (97 % on power, 74.6 Wh, 2026-12-11). Running on battery and the time estimate are not yet tested. Since Mu `4481228`, Device Manager no longer shows a failed `ACPI0012` (the loader ramdisk, which Mu used to report as NVDIMM memory) or a second `BAT0`. *(aura, Mu)* |
| **Audio** | ❌ | Not yet. J715 audio is AOP-managed (no MCA node). The AOP's RTKit firmware boots from the hypervisor's proxy with the boot arguments and DART layout Aurora Linux uses for the M4 (EC0p at 2^40, firmware segments and the AOP's MMIO windows mapped before the start); next is starting its audio service and the headphone path (CS42L84 at I2C1 0x4B, `cout` on ADMAC channel 4), then the speakers behind a thermal model. Upstream's M6 (J804) `AppleAopAudio` has the same codec and SN012776 amps. *(aura proxy tools)* |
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
        agxw["AppleAgxWddm J715 (this repo): boots the GPU firmware (probe)"]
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
| A · Boot | ✅ On 2026-12-11 the one-shot boot probe ([`agxw-j715-probe`](windows/drivers/agxw-j715-probe/README.md)) booted the M4's GPU firmware through `AppleAgxWddm` on the Air: power on, firmware READY, a context registered, the render objects allocated and one compute job retired, in 467 ms, with no GPU MMU fault (RTKit 12). The probe then fails its start on purpose, so the GPU stays with the everyday driver. |
| B · Compute | ✅ On 2026-12-25 (session 184), on the Air: `AppleAgxWddm` started as a WDDM 2.1 render-only adapter (`ROOT\AGXWJ715R`, start mode `G17R`), booted the GPU firmware and ran compute jobs from user mode through D3DKMT on its G16G job backend ([`core/agxw_g16_job.c`](../../drivers/AppleAgxWddm/core/agxw_g16_job.c)): two processes, 41 fences each, every shader result exact, including queued bursts of 8 and jobs after 30 s idle. 0 refusals, no GPU MMU fault. The merged build (J715 profile 23) ran the same jobs on 2026-12-26 (session 188): every result exact. Same-boot recovery (session 189): a GPU fault costs only the faulting process (answered in about 1 ms; a second process ran 1,250 jobs on, every result exact); after Windows' 2 s timeout the adapter does not come back yet. |
| C · Render | 🟡 Renders through `AppleAgxWddm` on the Air: 10 of 10 exact in sessions 184 and 188 (a 32×32 triangle, every pixel right), and Vulkan's cube scene drawn offscreen in session 188: 969 of 969 checked pixels right, byte for byte what the everyday driver draws. Session 191 (2026-12-26, step G6, 33 of 35 checks): a cube map drawn in one layered pass, scenes that grow the parameter buffer to its cap (8192×8192) and a heavy scene split into partial renders, each exact and byte for byte the everyday driver's; firmware timestamps monotonic over 232 timed jobs (the firmware clock runs at 25.994 MHz). Still open: a 2048-layer array (the same 218,805 words wrong on both drivers) and out-of-bounds reads (soft faults stay off). |
| D · Display | ❌ |
| E · Mesa UMDs | 🟡 Vulkan runs on the Air (session 188, 2026-12-26, 21 of 21 checks): `vulkan_aurora.dll` (Glass's Mesa `unified-windows` over the D3DKMT winsys, in the render package [`agxw-j715-render`](windows/drivers/agxw-j715-render/README.md) 0.2.715.5) through Windows' own Vulkan loader on the Glass adapter: compute 4,096 of 4,096 right, the copy and image steps exact, the cube 969 of 969 pixels right, no refusals and no GPU faults. Direct3D (G5): package 0.2.715.7 registers `AuroraD3D11Triton.dll` (over the UMD-safe DXVK 3.0.2 pair) and Mesa's `AuroraD3D12.dll`, and the adapter offers submit private v6 for offscreen work; session 190 (2026-12-26): Windows loads both drivers for this root-enumerated adapter and DXGI lists it; the GPU's own work stays exact (the tiled cube, read back by the GPU, matches session 188 byte for byte), but every check that reads results back failed (14 of 30): the driver refused every v6 submit that declared a write (12 of them), so those jobs never ran. Package 0.2.715.11 (G5b) takes those submits and adds a switch back to the pre-v6 rules. Session 201 (2026-12-26): 31 of 31 checks: Direct3D 11 (clear, copy and map 4,096 of 4,096; compute and draw verified, through DXVK) and Direct3D 12 (compute exact; a four-shader corpus with no oracle failure), Vulkan exact under v6, no refusal and no fault. ARM64 apps so far; x64 apps need an ARM64EC build. |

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
