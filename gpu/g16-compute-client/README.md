# g16-compute-client

`g16cc.exe` runs G16G compute jobs on the MacBook Air 15" M4 (J715) through the real WDDM 2 path
of `AppleAgxWddm`, with only the D3DKMT thunks a user-mode driver would use: adapter, device,
paging queue, GPU VA reservations, allocations mapped at fixed VAs, one virtual-addressing
context, an ADM1 DMA buffer holding one drm_asahi `CMD_COMPUTE`, and a monitored fence. No Mesa.

It selects the one adapter whose AGXW identity names chip `0x8132`, generation 16.

## What it runs

1. **Carrier.** The no-launch stream agx16 boots with (a CDM barrier, then terminate): the whole
   path without any GPU write to client memory. Ten submits one by one, then eight queued.
2. **Shader.** A `.job` file (`windows-boot-air/tools/agx16_make_job.py`: the USC base page, the
   Ioto program, the code container and the CDM stream, made for the USC window at 2^40) whose
   kernel writes `3 * tid + 7` for 64 threads at the GPU VA `0x41_0000_0000`. Ten one by one,
   eight queued, every result checked.
3. **Idle.** 30 seconds with nothing submitted (the driver's 16 ms poll services the firmware),
   then five more shader jobs.

Every step is a line on stdout and in `g16cc.log` next to the program. Exit 0: every result
exact. A fence must read exactly the value signalled: all ones means the device was removed or
reset (a TDR signals every fence to the maximum).

## Render mode

    g16cc.exe --render triangle.rpkg

One captured Borealis render (`windows-boot-air/tools/agx16_render_run.py` builds the package:
its maps, the buffers behind them, the 320-byte `drm_asahi_cmd_render` and its attachments): every
buffer becomes an allocation mapped at its captured GPU VA, and one ADM1 packet carries
`SET_*_ATTACHMENTS` and the `RENDER`. Ten renders, each checked pixel by pixel against the expected
32 x 32 triangle. It runs as its own process: the package maps the USC window's first page, which
the compute run maps too, and a process has one GPU VA space.

## Recovery modes (session 189)

AppleAgxWddm answers the M4 GPU firmware's halt in place since step G4 and reports a context fault, so only
the faulting process should lose its device while the adapter keeps serving (built and host-tested;
untested on the Air until session 189). These modes drive that. Each logs to its own file next to the
program, so two can run at once.

    g16cc.exe --quick [job]                tiers 1 and 2 only: the job after a trigger      g16cc-quick.log
    g16cc.exe --fault-usc [job]            a GMMU fault                                     g16cc-fault.log
    g16cc.exe --spin spin.job              a kernel that never ends                         g16cc-spin.log
    g16cc.exe --keepalive SECONDS [job]    the second process                               g16cc-keepalive.log

- `--fault-usc`: one carrier (the device works), then the shader job with its USC window mapped as plain data
  at `0x42_0000_0000` (no bit 40) and nothing at 2^40, the queue's USC base: the GPU reads an unmapped window,
  as in the 2026-12-03 fault that halted the firmware (FirmwareData phase 1).
- `--spin`: one carrier, then a kernel whose threads wait for a word nothing writes; the firmware kills a pass
  that makes no progress after two 1500 ms checks (about 3 s), unless dxgkrnl's TDR comes first (TdrDelay).
- Both triggers exit 0 when their device was lost, as it should be: the fence reads all ones, the wait is
  refused, or the device refuses the next submit within 30 s. The log gives the milliseconds from the
  submit to that. Exit 5: the job completed; 6: the device still takes work.
- `--keepalive`: one shader job after another for SECONDS (20 ms apart), each checked; exit 0 when every
  result was exact, so a trigger in another process did not cost this one its device.

The kernel binary in the `.job` file and the render package are not part of this repository. A kernel that
never ends: a Metal compute kernel `K` whose threads loop on a volatile load of a word they never see change,
compiled and packed like the others (windows-boot-air `tools/g16_compile_kernel.sh`, `tools/agx16_make_job.py`).

## Build (macOS host)

    LLVM_MINGW=<llvm-mingw>/bin ./build.sh [out-dir]

CRT-free ARM64 console program: kernel32 only; gdi32's D3DKMT thunks are loaded at run time.
It compiles against `AppleAgxWddm`'s own contract headers and the D3DKMT mirrors of
`gpu/g17-triangle-client`.
