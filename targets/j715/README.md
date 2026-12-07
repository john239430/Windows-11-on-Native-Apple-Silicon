# J715: MacBook Air 15" (M4)

**SoC:** T8132 · **GPU:** G16G (one cluster, 10 cores), firmware 25G83 · **CPU:** 4 P + 6 E cores

This fork brings up Windows 11 ARM64 on the M4 MacBook Air 15". The Windows side runs under
an EL2 hypervisor derived from `aura` and a Project Mu build derived from `mu`, both carrying
J715 changes. Several J715 drivers are maintained in a companion tree and are **not yet in
this repository**; the table says where each piece lives.

## Status

| Subsystem | State | How |
| :--- | :--- | :--- |
| **Boot & internal SSD** | ✅ | Windows boots from its own partition on the internal SSD. The hypervisor presents ANS as an emulated PCI NVMe controller. *(companion)* |
| **Boot without a host Mac** | 🟡 | The hypervisor loads Mu, the loader and the trackpad firmware from Windows' own ESP (verified). The standalone Stage 2 that launches with no host attached is built but not installed yet. *(companion)* |
| **CPU / SMP & interrupts** | ✅ | 10 cores; the hypervisor's vGIC. No `AicHal`, no kernel patches (PatchGuard stays intact). *(companion)* |
| **CPU frequency** | 🟡 | P and E clusters set at launch, plus a hypervisor load governor. No PEP yet. *(companion)* |
| **Display** | 🟡 | A display-only WDDM driver on the iBoot framebuffer, which the hypervisor copies to the panel (2880 × 1864). No DCP driver yet. *(companion)* |
| **3D GPU** | 🟡 | A render-only WDDM adapter runs Vulkan and OpenGL 4.6 apps on the M4 GPU with Mesa's asahi drivers. DWM still composes on the CPU. The `AppleAgxWddm` G16G port (below) is what brings DWM, D3D11 and D3D12. *(companion; port in this repo)* |
| **Keyboard & trackpad** | ✅ | The hypervisor presents the MTP keyboard and trackpad as USB HID: a keyboard and a Precision Touchpad. *(companion)* |
| **Wi-Fi** | ✅ | Broadcom BCM4388 (WiFiCx, native 802.11 data path, WPA2). *(companion)* |
| **Bluetooth** | ✅ | Broadcom BCM4388 HCI. *(companion)* |
| **USB-C** | 🟡 | The left port works as a USB 2 host (USB Ethernet works). No USB 3, Thunderbolt or right port yet. *(companion)* |
| **Battery** | 🟡 | The hypervisor reads the SMC battery keys and Mu publishes an ACPI battery. *(companion)* |
| **Audio, camera, sleep** | ❌ | Not yet. J715 audio is AOP-managed (no MCA node), like the J804 work in `AppleAopAudio`. |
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
        agxw["AppleAgxWddm J715 (this repo): G16G port in progress"]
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
| A · Boot | 🟡 Profile, identity, KMD ranges, the agx3 boot glue and the KMD backend (`km/AppleAgxWddmJ715*.c`, a one-shot boot probe) build; the first run on hardware is next |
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
