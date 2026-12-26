# vkprobe — minimal headless Vulkan enumeration probe

A single-file, pure-C99 diagnostic that answers one question: **is the Vulkan
stack on this machine actually working, and what does it see?**

It creates no window and no surface, links only against `kernel32` + the UCRT,
and resolves every Vulkan entry point dynamically via
`LoadLibraryA("vulkan-1.dll")` + `GetProcAddress`. It therefore exercises
exactly the path that matters for bringup — loader init, ICD discovery,
instance creation, physical-device enumeration, queue-family and memory-heap
reporting — and *nothing else*.

## Why this exists

`vulkaninfo` is a large C++ program. When it fails you cannot tell whether the
fault is in the Vulkan stack or in `vulkaninfo` itself. That is not
hypothetical — it is exactly what happened here.

On the x64 validation box (`windows-build-host`), our cross-built `vulkaninfo.exe`:

- prints its full usage text for `--help` (so it loads and runs `main` fine), but
- dies with `0xC0000005` (ACCESS_VIOLATION) on `--summary`, and
- dies **identically against the official Microsoft/AMD System32 loader
  1.4.309**, not just against our own build.

That last point is what makes the probe worth having: it proved the crash was
*vulkaninfo's own defect*, not a defect in the loader we shipped. Without an
independent minimal probe, a crashing `vulkaninfo` on the M1 would have been
indistinguishable from a broken ICD — and would have sent debugging in entirely
the wrong direction.

## Observed result (x64, real hardware)

Run on `windows-build-host` (Windows 11 26200, AMD Radeon integrated, AMDVLK ICD), with
**our own cross-built `vulkan-1.dll`** sitting next to the binary so it is the
one that gets loaded:

```
loader: C:\build\gpu\bin\vulkan-1.dll
instance: created
physical devices: 1

device 0: AMD Radeon(TM) Graphics
  type       : IntegratedGpu
  apiVersion : 1.4.315
  driverVer  : 0x00800161
  vendorID   : 0x1002  deviceID: 0x1681
  queue families: 5
    [0] count=8 flags=0xf GRAPHICS COMPUTE TRANSFER
    [1] count=4 flags=0xe COMPUTE TRANSFER
    [2] count=1 flags=0xc TRANSFER
    [3] count=1 flags=0x40
    [4] count=1 flags=0x20
  memory heaps: 2
    [0] 2693.81 MiB flags=0x0
    [1] 5387.75 MiB flags=0x3 DEVICE_LOCAL
```

Exit code 0.

**What this establishes**, by execution rather than by inspection: our
cross-built x86-64 Vulkan loader correctly performs instance creation, ICD
discovery through the **PnP/adapter registry path** (note that
`HKLM\SOFTWARE\Khronos\Vulkan\Drivers` does *not* exist on this machine — the
AMD ICD is registered via the display adapter's software key, which is the
modern mechanism), physical-device enumeration, and device-level command
dispatch into a real vendor ICD. The `-DUSE_GAS=ON` loader build is sound.

The ARM64 binary is byte-for-byte the same source and build recipe, but
**cannot be executed on an x64 host** and is therefore unverified-by-execution
until the M1 arrives.

## Building

```
make          # both arches
make check    # assert machine type + system-DLL-only imports
```

`make check` is not ceremony. The equivalent audit has caught three real
packaging bugs in this project that a green build hid. It also asserts the
*absence* of a static `vulkan-1.dll` import — the probe must start even when no
Vulkan runtime is installed, so it can report that fact rather than failing to
load with an opaque loader error.

Two build details worth not rediscovering:

- Use `-mconsole`, **not** `-municode`. This program defines `main()`;
  `-municode` selects the GUI CRT startup object and the link then fails with
  `undefined symbol: wWinMain`.
- The Vulkan structures are declared locally rather than pulled from the Vulkan
  SDK headers, so the probe has no build-time dependency on an installed SDK.
  Only the leading fields of `VkPhysicalDeviceProperties` are read; `limits` and
  `sparseProperties` are generously padded rather than transcribed, because the
  driver must be able to write them safely even though we never read them.

## Usage on the target

```
vkprobe-arm64.exe
```

To point it at a specific ICD without touching the registry (useful when the
SSH user is non-admin, as on `windows-build-host`):

```
set VK_DRIVER_FILES=C:\path\to\asahi_icd.json
set VK_LOADER_DEBUG=all
vkprobe-arm64.exe
```

Exit codes are distinct so a caller can tell failures apart: `0` ok, `2` no
`vulkan-1.dll`, `3` a required entry point was missing, `4` `vkCreateInstance`
failed, `5` enumeration failed, `6` zero physical devices. The `6` case is the
interesting one during bringup — it means the loader ran but rejected or never
found our ICD, and `VK_LOADER_DEBUG=all` will say why.

Each device also gets an `identity` line, and icdprobe prints the same line for
the ICD it was given:

```
  identity   : deviceID=0x8132 luid=HHHHHHHH:LLLLLLLL luidValid=1 nodeMask=1 driverID=35 driverName=[Borealis] driverInfo=[Mesa 27.0.0-devel, Borealis]
```

That is the adapter LUID (`VkPhysicalDeviceIDProperties`, high:low) and the
driver's ID, name and info string (`VkPhysicalDeviceDriverProperties`). When one
GPU has two WDDM adapters, each with its own Vulkan driver (the J715 runs
agx16kmd and AppleAgxWddm side by side), the device ID is the same for both;
the LUID and driver info tell which adapter and driver answered, and a device
the loader lists can be matched to a pinned ICD's. The probes ask for Vulkan 1.2
when the loader (or ICD) reports 1.2 or later, else 1.1 or 1.0; without 1.1
the line says `unavailable`. A `loader instance version` line (icdprobe: `icd
instance version`) comes before `instance: created`. The observed run above
predates both lines.

---

# d3dprobe — headless Direct3D probe (DXVK / vkd3d-proton)

Same philosophy applied one layer up. Our first attempt to validate the D3D
stack used `d3d11-triangle.exe`, which **hung indefinitely** over SSH — it is a
GUI program and an SSH session has no interactive desktop, so it told us nothing
about whether DXVK worked. Device creation, adapter enumeration and capability
queries need no desktop at all, so `d3dprobe` tests exactly those.

Every DLL is loaded **by explicit absolute path** resolved next to the
executable, never by name. `dxgi.dll` and `d3d11.dll` also exist in System32, so
loading by name risks silently validating Microsoft's implementation instead of
ours — precisely the confusion this program exists to prevent.

## Observed result (x64, real hardware)

```
=== DXGI ===
dxgi.dll     C:\build\d3d\dxgi.dll
  factory: created
  adapter 0: AMD Radeon(TM) Graphics
    vendor 0x1002 device 0x1681  vram 5388 MiB  flags 0x0

=== D3D11 (DXVK) ===
d3d11.dll    C:\build\d3d\d3d11.dll
  device: created, feature level 12_1
  threading: concurrent-creates=1 command-lists=1

=== D3D12 (vkd3d-proton) ===
d3d12.dll    C:\build\d3d\d3d12.dll
  device: created
  node count: 1
  max feature level: 12_1
  resource binding tier: 3
  tiled resources tier : 4
  conservative raster  : 2
  resource heap tier   : 2
  double precision     : 1
  UMA=0 cache-coherent-UMA=0 tile-based=0
  direct command queue: created

OK
```

Exit code 0. vkd3d-proton's own log additionally reported version 3.1.0 (build
`3dfc6f07d0953b1`), Shader Model **6.8**, **DXR 1.1** ray tracing enabled, and
that it took the fast paths for `VK_EXT_descriptor_buffer`,
`VK_EXT_mutable_descriptor_type` and `VK_EXT_dgc` ExecuteIndirect.

**What this establishes.** Our cross-built DXVK (`dxgi.dll`, `d3d11.dll`) and
vkd3d-proton (`d3d12.dll` + `d3d12core.dll`) are functionally correct against a
real Vulkan driver. That was the one remaining way the D3D layer could have been
silently broken, and it is now closed *before* the Asahi ICD enters the picture
— so when this stack is run on the M1, the ICD and the KMD beneath it are the
only unverified variables left, rather than one unknown among four.

Two benign log lines are worth recognising rather than re-investigating later:
`debug_vk_queue_flags: Unrecognized flag(s) 0x40` and `0x20` correspond to the
video-encode and video-decode queue families that `vkprobe` independently
reported as families `[3]` and `[4]`; vkd3d simply does not model them.

## Notes

`D3D11CreateDevice` is called with a NULL adapter and `DRIVER_TYPE_HARDWARE` —
passing an adapter would require `DRIVER_TYPE_UNKNOWN` and would couple the
D3D11 probe to the DXGI probe, which defeats the point of testing them
separately. The D3D12 probe creates a direct command queue as its last step
because that is the cheapest object that forces the layer to touch the Vulkan
queue it selected at device creation, catching queue-family mapping mistakes
that plain device creation would not surface.

Pass `--d3d12-only` when the deployment contains the vkd3d-proton and DXGI
pair but not DXVK's D3D11 DLL. This skips the independent DXGI/D3D11 probes
and performs D3D12 device, feature, and command-queue validation only.

As with `vkprobe`, the ARM64 binary is the same source and recipe but **cannot
be executed on an x64 host**, so it stays unverified-by-execution until the M1
arrives.

---

# Which adapter answered: `--adapter`, `--luid` and the identity line (d3dcompute, d3dgolden, d3d11probe, d3d11clear)

On the MacBook Air 15" M4 (J715) one GPU has two WDDM adapters, agx16kmd's ("Apple M4 Metal Graphics", D3D
user-mode driver `agx16umd.dll`) and Glass's AppleAgxWddm render-only adapter (`ROOT\AGXWJ715R`, "Apple M4 GPU
(AppleAgxWddm WDDM 2, J715, test)"), and both can answer a Direct3D device. The four Direct3D probes take the same
two choices (`d3dident.h`):

```
--adapter NAME    the first DXGI adapter whose description contains NAME (ASCII case-insensitive)
--luid HIGH:LOW   the DXGI adapter with this LUID, in hex, as vkprobe's identity line prints it
```

and print, after device creation (or its failure), one line for the adapter they used and one for the driver
modules loaded in the process:

```
identity: luid=HHHHHHHH:LLLLLLLL desc=[...] vendor=0x.... device=0x.... wddm=2.1 adapterString=[Apple M4 G16G] kmd=[AppleAgxWddm chip=0x8132 G16G rev=0x.. contract=3 submit_max=6] umd=[C:\Windows\System32\DriverStore\...\AuroraD3D11Triton.dll] umdLoaded=1
modules: AuroraD3D11Triton.dll=[...] dxvk_d3d11.dll=[...] dxvk_dxgi.dll=[...] vulkan-1.dll=[...] vulkan_aurora.dll=[...]
```

`wddm`, `adapterString`, `kmd` and `umd` come from the kernel thunks for that LUID (`D3DKMTOpenAdapterFromLuid`,
`D3DKMTQueryAdapterInfo`: driver version, registry info, the 48-byte private identity, and the DX11 or DX12
user-mode driver name). AppleAgxWddm answers its `agxw_adapter_identity` (`submit_max` is the highest submit-private
version it takes; 6 on J715's render-only start since G5), agx16kmd its own record (`kmd=[agx16kmd chip=0x8132
gpu_ready=N]`). `umdLoaded` is 1 when a module with the registered path is in the process. A query that fails prints
its NTSTATUS (`?c00000bb`).

`d3dcompute` and `d3dgolden` are D3D12; with no signed DXIL at hand, `--dxbc` compiles the same HLSL to `cs_5_0`
with the system `d3dcompiler_47.dll` (`d3dgolden --dxbc` skips `03_cs_wave`, whose wave operations need SM 6, and
prints an `ORACLE` line for each shader with an exact answer: 01 `3i`, 02 `63-i`, 04 the atomics' counts and
permutation). `d3d11probe --system-hardware` and `d3d11clear` go through Microsoft's System32 D3D11 runtime, so the
adapter's registered user-mode driver is what answers.

## d3d11clear — the smallest D3D11 proof

```
d3d11clear-arm64.exe --adapter AppleAgxWddm      # or --luid HIGH:LOW; --warp for the control run
```

Creates a device on the chosen adapter through System32's `d3d11.dll` and `dxgi.dll` (never an app-local pair),
clears a 64×64 `R8G8B8A8_UNORM` target (4096 texels) to `k/255` channel values (bytes `10 80 e0 ff`, exact under
UNORM8 conversion), copies it to a `STAGING` texture with `CopyResource`, maps it and counts the texels equal to the
clear colour. A pass is `PASS d3d11clear 4096/4096`. Exit codes: 0 pass, 2 a DLL failed to load, 3 a missing
export, 4 a D3D11/DXGI call failed, 5 texels differ, 6 no adapter matched.

None of these has run on the Air yet (session 190 is the first). x64 builds come from the same sources (`make`);
an ARM64EC or x64 run on the Air would also need x64 builds of the user-mode drivers, which the J715 package does
not carry.
