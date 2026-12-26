# AppleAgxWddm J715 render-only adapter (the M4 GPU port, phases B and C, Vulkan and Direct3D)

Glass's GPU driver, `AppleAgxWddm`, as a WDDM 2.1 render-only adapter on the MacBook Air 15" M4: the start mode
`G17R` on the J715 profile (23). It boots the GPU firmware with the agx16 session, as the
[boot probe](../agxw-j715-probe/README.md) did, then stays up and runs work from user mode through WDDM 2:
D3DKMT devices, GPU virtual memory in Windows' page tables, `SubmitCommand` and monitored fences, on the G16G job
backend (`drivers/AppleAgxWddm/core/agxw_g16_job.c`).

`AppleAgxWddmJ715.inf` installs it as a root device, `ROOT\AGXWJ715R`, class System like Microsoft's Basic
Render Driver, with one memory segment. Installed like that it touches no hardware: every start needs a one-shot arm.

The package also carries a Vulkan driver, `vulkan_aurora.dll` with its manifest `aurora_d3dkmt_icd.json`: Glass's
Mesa (aurora-silicon Mesa `unified-windows`, `src/aurora`) over the D3DKMT winsys, which reaches this adapter only
(it recognises the adapter by its identity blob, not by a hardware ID). Windows' Khronos loader finds it through the
device's `VulkanDriverName` and the `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` list, as in `AppleAgxWddmG17Render.inx`. It
is named `vulkan_aurora.dll` because the everyday driver (agx16kmd) ships a `vulkan_asahi.dll`. It is ARM64 only.

Since package 0.2.715.7 (step G5) the Direct3D slots name drivers too, as `AppleAgxWddmG17Render.inx` does for the
J815: `AuroraD3D11Triton.dll` (Glass's D3D11 user-mode driver, `umd/`) in the DX10 and DX11 slots, with the
UMD-safe DXVK 3.0.2 pair `dxvk_d3d11.dll` and `dxvk_dxgi.dll` (`gpu/dxvk-port/build-d3d11-windows.sh arm64 umd`)
that it loads from its own driver-store folder, and `AuroraD3D12.dll` (Mesa's native D3D12 driver, built on the
Mesa side of G5) in the DX12 slot; DX9 keeps the `AgxwNoUmd` placeholder. All of them are ARM64 only. D3D11 runs
as Triton → DXVK → Windows' `vulkan-1.dll` (System32; DXVK asks for it by name, so a `vulkan-1.dll` beside the
program would win) → this package's `vulkan_aurora.dll`, found by the loader as above, which then submits on the
D3D runtime's own device (Mesa's runtime-device bridge: Triton sets `HONEYKRISP_RT_DEVICE=1` for an admitted
process, and Mesa finds Triton by its module name). That bridge needs submit private v6, which this start offers
for offscreen work (AppleAgxWddm G5). Since package 0.2.715.11 (G5b) it takes every well-formed v6 record, its write
vector included: Mesa declares there every write the CPU or another process may read, and G5's refusal of any such
write was what failed session 190 (`drivers/AppleAgxWddm/FAILURE-MODES-g16g-25g83.md` section H,
`research/g5b-v6-diagnosis.md` in the windows-boot-air tree). Mesa decides v6 from the adapter identity alone, so the
Vulkan driver sends v6 on this adapter too. The driver-key DWORD `AgxwJ715OffscreenV6` (the package writes 1) set to
0 before a start turns the offer off: the adapter then reports submit private v5 as before G5, Vulkan and D3D12 send
v3 as in session 188, and D3D11 gets no device. A session can set it next to `AgxwRenderArm` to compare the two.

Triton admits a process only through its first-draw switches in this device's driver key, which it finds through
the service's `Enum` key: `AgxwFirstDrawAll` = 0x4631334A ('J13F', any process but dwm.exe) or `AgxwFirstDrawTest`
= 0x4631334A (only `aurora-offscreen-test.exe` and `aurora-gears-test.exe`); `AgxwFirstDrawLog` (REG_SZ) names its
log file. The package sets none of them: a session sets what it needs next to `AgxwRenderArm`, and without one
every Direct3D 11 device on this adapter is refused. The D3D12 driver (in Mesa `unified-windows` f2c104e4d46) has
no such gate.

The DLL is not in this repository. It is built with llvm-mingw from Mesa `unified-windows` f2c104e4d46 plus three
fixes from `aurora-wip` (b3cf148b56f, HAL200 rasterizer discard; 5a6c4f55189, AGX3B half signed-zero FADD;
9ddecbdf355, AGX3B branch on -abs(h)), configured with `-Dvulkan-drivers=aurora -Dplatforms=windows
-Dbuildtype=release -Db_ndebug=true` and the cross-file property `ntagx_wddm_contract_core` naming
`drivers/AppleAgxWddm/core` (that core also has to be on the compiler's include path). Before any hardware run,
`gpu/honeykrisp-port/tests/run-host-tests.sh` (suite `hk-j715-params`) feeds this adapter's GET_PARAMS reply
through that Mesa's winsys core and chip table.

1. Install the package (test-signed). Its first start fails before any register access (not armed).
2. For the next boot only: no other driver may boot the GPU (the M4's GPU firmware boots once per power-on; for
   agx16kmd set its service value `GpuBoot` to 0), and the driver key gets `AgxwRenderArm = 0x47313752`
   ('G17R'), which the start deletes before its first register access.
3. Restart. The adapter starts with the GPU firmware running and reports no display. Run
   [`g16cc.exe`](../../../../gpu/g16-compute-client/README.md) to submit compute jobs through it, Vulkan programs
   (`gpu/vkprobe`, `gpu/vktests`), or the Direct3D probes in `gpu/vkprobe` on this adapter by name or LUID
   (`--adapter AppleAgxWddm`): `d3dcompute --dxbc` and `d3dgolden --dxbc` (D3D12), `d3d11probe --system-hardware`
   and `d3d11clear` (D3D11; these need a first-draw switch). Each prints an `identity:` line naming the adapter's
   LUID, its kernel driver's identity (AppleAgxWddm's says `submit_max=6`, or 5 with `AgxwJ715OffscreenV6` = 0)
   and the user-mode driver the runtime loaded, so a run on agx16kmd's adapter cannot pass for this one.
4. The next start is un-armed again and fails closed; remove the device and turn the other driver's GPU boot
   back on. Removing the device does not remove the package's `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` value:
   delete it with the package, or every Vulkan program keeps loading `vulkan_aurora.dll` (which then finds no
   adapter).

A job whose GPU firmware halts for recovery (a GPU fault, or a pass the firmware kills for making no progress)
is answered in place since step G4: the firmware aborts the job, only its process loses its device (a context
fault), and the adapter runs the next job. On the Air (session 189, 2026-12-26) a GPU fault was answered in about 1 ms:
only the faulting process lost its device, a second process ran on (1,250 jobs in 40 s, every result exact) and
the next job ran. A shader that never ends is not recovered yet: Windows' 2 s timeout (TDR) came before the
firmware's own kill, reset the adapter, and the adapter then refused new devices (out of memory); being fixed. On any
other lost job, or a recovery that fails, the driver stops the GPU firmware (the ASC) and reports the adapter
lost; GFX power gating is not used yet.

Status:
- Session 184 (2026-12-25, the build from before the December 25 merge, profile 3, no user-mode driver): the
  adapter started, two processes ran 41 compute fences each with every result exact, and 10 renders of a 32x32
  triangle matched every pixel; 0 refusals, no GPU MMU fault.
- Package 0.2.715.5 (the merged build, profile 23, with the Vulkan driver), session 188 (2026-12-26): 21 of 21
  checks. Compute in two processes and the 10 renders exact again; `vulkan_aurora.dll` through Windows' Vulkan
  loader on this adapter (its LUID and driver checked): vkcompute 4096 of 4096, every vkladder step, vkcube's
  offscreen picture 969 of 969 known pixels right and byte for byte the everyday driver's; 0 refusals, no fault.
- Package 0.2.715.6 (0.2.715.5 plus same-boot recovery, step G4), session 189 (2026-12-26): the fault trigger
  passed (handshake 1 -> 2 -> 3 in 1,086 us, fault bank 0 read, the other process and the next job unharmed); the
  never-ending kernel failed (TDR at 2,078 ms, the recovery in the reset path failed at step 18, then CreateDevice
  returned 0xC0000017).
- Package 0.2.715.8 (G6 on 0.2.715.6: layered targets, parameter-buffer, TPC and tilemap growth, firmware
  timestamps and soft faults behind gates), session 191 (2026-12-26): 33 of 35 checks; cube map in one layered pass,
  the PB grown to its cap at 8192x8192 and a heavy scene's partial renders exact and byte for byte agx16kmd's;
  timestamps monotonic (firmware clock 25.994 MHz). Open: a 2048-layer array (same wrong words on agx16kmd) and
  out-of-bounds reads (12 words not zero; soft faults stay off).
- Package 0.2.715.12: G3, G4, G5 and G6 together (the j715 branch after the G6 merge).
- Package 0.2.715.7 (0.2.715.6 plus Direct3D, step G5: submit private v6 for offscreen work, the D3D11 and D3D12
  drivers registered), session 190 (2026-12-26): the D3D runtime loads AuroraD3D11Triton.dll and AuroraD3D12.dll
  for this adapter and DXGI lists it; the adapter stayed up and the GPU's own work was exact (the tiled cube, read
  back by the GPU, matches session 188 byte for byte); but every check that reads results back failed (16 of 30
  passed). The driver had refused every v6 submit that declared a write: 12 refused fences, which the session's
  journal check did not count. Those jobs never ran; Windows completed their fences anyway and put each device in
  error, so the CPU read memory the GPU never wrote and the next submit reported the device lost.
- Package 0.2.715.11 (0.2.715.7 plus step G5b: v6 records with writes taken, the switch `AgxwJ715OffscreenV6`;
  the same user-mode drivers), session 201 (2026-12-26): 31 of 31 checks; Direct3D 11 (clear/copy/map 4096 of 4096,
  compute and draw verified) and Direct3D 12 (compute exact, corpus 4 of 4) on this adapter, Vulkan exact under
  v6, 0 refusals, no fault.
- Package 0.2.715.13: G3 to G6 and G5b together (the j715 branch after the G5b merge).
