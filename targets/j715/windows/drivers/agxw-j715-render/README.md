# AppleAgxWddm J715 render-only adapter (phase B of the M4 GPU port)

Glass's GPU driver, `AppleAgxWddm`, as a WDDM 2.1 render-only adapter on the MacBook Air 15" M4: the start mode
`G17R` on the J715 profile. It boots the GPU firmware with the agx16 session, as the
[boot probe](../agxw-j715-probe/README.md) did, then stays up and runs work from user mode through WDDM 2:
D3DKMT devices, GPU virtual memory in Windows' page tables, `SubmitCommand` and monitored fences, on the G16G job
backend (`drivers/AppleAgxWddm/core/agxw_g16_job.c`).

`AppleAgxWddmJ715.inf` installs it as a root device, `ROOT\AGXWJ715R`, class System like Microsoft's Basic
Render Driver, with one memory segment and no user-mode driver (a placeholder in every Direct3D slot, so no
runtime opens it yet). Installed like that it touches no hardware: every start needs a one-shot arm.

1. Install the package (test-signed). Its first start fails before any register access (not armed).
2. For the next boot only: no other driver may boot the GPU (the M4's GPU firmware boots once per power-on; for
   agx16kmd set its service value `GpuBoot` to 0), and the driver key gets `AgxwRenderArm = 0x47313752`
   ('G17R'), which the start deletes before its first register access.
3. Restart. The adapter starts with the GPU firmware running and reports no display. Run
   [`g16cc.exe`](../../../../gpu/g16-compute-client/README.md) to submit compute jobs through it.
4. The next start is un-armed again and fails closed; remove the device and turn the other driver's GPU boot
   back on.

On a lost job the driver stops the GPU firmware (the ASC) and reports the adapter lost; GFX power gating is not
used yet.

Status: built and reviewed; first hardware run (session 184) waits for the Air.
