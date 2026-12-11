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

The kernel binary in the `.job` file and the render package are not part of this repository.

## Build (macOS host)

    LLVM_MINGW=<llvm-mingw>/bin ./build.sh [out-dir]

CRT-free ARM64 console program: kernel32 only; gdi32's D3DKMT thunks are loaded at run time.
It compiles against `AppleAgxWddm`'s own contract headers and the D3DKMT mirrors of
`gpu/g17-triangle-client`.
