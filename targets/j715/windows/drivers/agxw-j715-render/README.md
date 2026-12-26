# AppleAgxWddm J715 render-only adapter (the M4 GPU port, phases B and C, and Vulkan)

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
is named `vulkan_aurora.dll` because the everyday driver (agx16kmd) ships a `vulkan_asahi.dll`. It is ARM64 only. The
Direct3D slots keep the `AgxwNoUmd` placeholder, so no Direct3D runtime opens the adapter yet.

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
   [`g16cc.exe`](../../../../gpu/g16-compute-client/README.md) to submit compute jobs through it, or Vulkan programs
   (`gpu/vkprobe`, `gpu/vktests`).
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
