# vktests — Vulkan execution tests for Windows-on-Apple-Silicon

Sibling of `gpu/vkprobe`. Where `vkprobe` answers *"is there a device?"*, these
answer *"does it compute, and does it rasterise?"*

| Binary | What it proves |
| --- | --- |
| `vkcompute-{arm64,x64}.exe` | Headless: runs a SPIR-V compute shader and verifies the results numerically. This is the compute answer. |
| `vkcube-{arm64,x64}.exe` | Windowed Win32 surface + swapchain + spinning cube. `--offscreen` renders without a swapchain and prints an ASCII picture of the cube; `--probe-surface` reports what WSI advertises. |
| `vkladder-{arm64,x64}.exe` | Compute readback ladder, one rung per run (`--step const|copybuf|copyimg|img2buf`), one dispatch per submit; PASS / WRONG / REFUSED / TIMEOUT per rung. |
| `wtrun-{arm64,x64}.exe` | Runs one program with its stdout/stderr on write-through files and reports its exit code as one JSON line; `--kill-after-ms` for the hard-kill test. |
| `vkg6-{arm64,x64}.exe` | Headless, step G6 of the M4 plan (session 191): a 6-layer cube map and a 2048-layer array in one layered pass, scenes that grow the parameter buffer, firmware timestamps against the CPU's span of each submit, out-of-bounds reads. Every picture is checked against an exact CPU reference; see below. |

`--offscreen` is the one to reach for first after compute: it answers "does the
Apple GPU rasterise correctly?" over SSH, which the windowed path cannot,
because a windowed swapchain needs an interactive session — see task #8's
report for why a headless swapchain smoke test is not meaningful.

## Offscreen oracle and the Linux build

The same `vkcube.c` and `vkladder.c` build for Linux AArch64 (`make linux` on an
AArch64 glibc host such as the j873-builder VM; `vkplat_posix.h` supplies the
few Win32 names, Vulkan comes from `dlopen("libvulkan.so.1")`, offscreen only).
The oracle options avoid `vkCmdCopyImageToBuffer`, which Honeykrisp runs as a
sampled compute job on G17G:

- `--dump-raw PATH`: the colour target's raw bytes from its own mapping. Run with
  `ASAHI_MESA_DEBUG=nocompress`; byte equality between Linux and Windows on one
  Mesa commit is the oracle.
- `--linear --dump-rgba PATH`: render into a LINEAR host-visible target, read it
  with the row pitch; fails cleanly (exit 15) when the format/tiling is unsupported.
- `--dump-via-copy --dump-rgba PATH`: the image-to-buffer copy, as a named variant.
- `--scene texquad|blit|texlinear`: sampled-draw probes checked against a CPU
  image (texquad: vkd3d's push-descriptor + immutable NEAREST sampler shape;
  blit: equal-size `vkCmdBlitImage`, LINEAR; texlinear: LINEAR+REPEAT at a 2.7
  tile factor, 1 LSB tolerance).

## A pinned ICD without the loader, and create-only

`vkcube --icd PATH --icd-sha256 HEX` runs without `vulkan-1.dll`. The ICD file
is hashed first; if it differs from `--icd-sha256` the program exits 17 before
loading it. Otherwise it is loaded by full path (`LoadLibraryExW` with
`LOAD_WITH_ALTERED_SEARCH_PATH`; `dlopen` of the real path on Linux), the
mapped module is hashed again, and the program calls
`vk_icdNegotiateLoaderICDInterfaceVersion` (offering 7, accepting 3..7, else
exit 18) and then takes every entry point from `vk_icdGetInstanceProcAddr`. No
registry, ICD manifest, System32 lookup or `VK_ICD_FILENAMES`/`VK_DRIVER_FILES`
is consulted. The log names the module path, its SHA-256, the negotiated
interface version and whether the loader is present in the process.

`vkcube --create-only` creates the instance (no layers, no extensions),
enumerates the physical devices, creates a device with one queue of the first
graphics family (no extensions, no features), gets the queue, then destroys the
device and the instance. There is no command buffer, no submit and no memory
allocation. Each step is logged as `CREATE_ONLY step=<call> result=<VkResult>`
(`void` for calls without one), and the run ends with `CREATE_ONLY_RESULT`;
it exits 0 only if every step succeeded. Both options combine.

## Logs that survive a bugcheck: `wtrun` and vkcube's log

A bugcheck loses whatever is still in a pipe or in the file cache. Two pieces
keep the evidence on the disk:

- `wtrun-arm64.exe --stdout FILE --stderr FILE [--kill-after-ms N] -- PROGRAM [ARGS...]`
  opens both files itself with `FILE_FLAG_WRITE_THROUGH`, passes them to the
  child as its stdout/stderr (stdin is NUL) with a plain `CreateProcessW`,
  waits, and prints one JSON line with the child's exit code. With
  `--kill-after-ms` it `TerminateProcess`es the child after N ms. It starts
  the child in its own session, on its own token and the default desktop,
  with no token, desktop, session or window-station options.
- vkcube sets stderr unbuffered as its first statement (the ICD shares the
  process's UCRT and writes its fence/guard lines with plain
  `fprintf(stderr)`); stdout is unbuffered too. Its `--log` file is opened
  write-through and `FlushFileBuffers`ed after every line, and stdout/stderr
  get the same flush when they are disk files. Every call that can reach the
  kernel driver (instance, physical-device queries, device, queue, memory
  allocation, bind, image/buffer creation, map, submit, fence wait) is
  bracketed by `VKCALL> #n name` and `VKCALL< #n name result` lines, so the
  last line on the disk names the call in flight.
- `vkcube --log FILE --log-test N` writes N numbered lines to the log, stdout
  and stderr, then sleeps 60 s: under `wtrun --kill-after-ms 3000` all N lines
  must be in all three files afterwards.

## House rules (same as `gpu/vkprobe`)

- Pure C99, **no Vulkan SDK headers**. `vkmini.h` is the hand-declared ABI
  subset, with a compile-time `sizeof` assertion on every structure, so a wrong
  layout fails the build instead of corrupting a driver call at runtime.
- Every Vulkan entry point is resolved dynamically from `vulkan-1.dll` (or, for
  `vkcube --icd`, from the pinned ICD), so the programs start where no Vulkan
  runtime exists and can *report* that fact rather than failing to load.
- `-mconsole`, **not** `-municode`: these define `main()`, and `-municode`
  selects the GUI CRT startup object, which then fails to link with
  `undefined symbol: wWinMain`.
- GLSL sources are committed next to the generated SPIR-V headers, so
  `make shaders` regenerates them, but the build needs no glslang.

`vkmini.h` being shared by both programs is a deliberate departure from
vkprobe's strictly single-file style: ~45 hand-transcribed structures are too
many to duplicate, and centralising them means the size assertions are written
once.

## `make check`

The import audit is not ceremony — the equivalent one in `gpu/vkprobe` has
caught three real packaging bugs here. `vkcube` legitimately needs
`user32`/`gdi32`, so the audit uses an **explicit allow-list**
(`KERNEL32|USER32|GDI32|ucrt/api-ms-win-crt`) rather than being relaxed to
accept anything: any other import still fails the build, as does a static
`vulkan-1.dll` import.

```
make -C gpu/vktests check     # builds both arches and audits them
make -C gpu/vktests shaders   # regenerate SPIR-V from the GLSL (needs glslang)
make -C gpu/vktests sha
```

Binaries are not committed (`*.exe` is ignored repo-wide).

## Autonomous `.75` validation

`validate-vulkan-75.ps1` turns the existing probes into a bounded, auditable
Windows run. It records stdout, stderr, exit status, duration, and SHA-256 for
every executable; exercises loader/ICD enumeration, Vulkan 1.4 advertisement,
compute, meta image copy, offscreen render/readback, repeated one-frame process
exit, 120-frame present, and a longer present; then captures raw AGCF/AGAF and
`agx-submit-query` health before the first test and after every batch. Existing
AGCF/AGAF bytes form the baseline, so stale evidence from a previous driver
lifetime is not misreported as a new failure; any later change fails the run.
It never clears the first-failure registry values.

Stage `vkprobe-arm64.exe`, `icdprobe-arm64.exe`, `vkcompute-arm64.exe`,
`vkcube-arm64.exe`, `vulkan_asahi.dll`, and an `agx-submit-query*.exe` under one
bundle root, then run from an interactive Windows desktop session:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\validate-vulkan-75.ps1 `
  -BinDir C:\NTASI\vulkan -OutDir C:\NTASI\results\vulkan-75 `
  -RepeatCount 20 -LongFrames 1200
```

Use `-SkipWindowed` only for a session-0/headless pass; it deliberately does
not count as WSI validation. Without that switch the harness compares its own
session ID with `WTSGetActiveConsoleSessionId` and refuses all windowed cases
unless they match and are nonzero. Thus invoking the full suite directly over
OpenSSH cannot accidentally become “WSI proof.” If `vulkaninfo.exe` or
`deqp-vk.exe` is staged the harness runs it too. `-RequireVulkanInfo` and
`-RequireCts` make absence a hard failure. Without CTS, the summary says it was
skipped and makes no conformance claim. Every native command is polled at
250 ms and has a deadline; no command can wait forever. A line beginning
with `FAIL:` in either redirected stream also fails that case even if a stale
probe returns zero or faults later during cleanup. The offscreen batch repeats
the draw with culling disabled, so a clear-only image can be separated from a
front-face/cull convention error without weakening the primary oracle.

## `vkg6`: render coverage, timestamps and out-of-bounds reads (step G6)

`vkg6 --test cube|array|pb|ts|oob` (all options are in the comment at the top of `vkg6.c`). The render tests draw
axis-aligned rectangles with integer pixel edges, flat RGBA8 colours and distinct constant depths (LESS against
1.0) at power-of-two sizes: every vertex is exact after the viewport transform and no pixel centre lies on an
edge, so the expected picture is exact on any conformant rasteriser. vkg6 computes it on the CPU
(`vkg6_scene.h`), compares colour and depth word for word (`EXPECT ... wrong=N`) and prints both pictures'
SHA-256 (`IMAGE ...`, `EXPECTED ...`), so a run on another driver can be compared byte for byte.

- `cube`: a CUBE_COMPATIBLE 6-layer image with a depth buffer, one layered pass (gl_Layer from the vertex shader,
  `shaderOutputLayer`), or with `--per-layer N` one one-layer pass per face, N passes per submit (no layered
  rendering needed: the form another driver can draw).
- `array`: `--layers` (2048) layers of `--size` (32) pixels, colour only, layered or `--per-layer N`.
- `pb`: one `--size` (4096) target of `--rects` rectangles with depth, in one pass, or with `--split T` in T x T
  passes of size/T whose viewports are offset (each pass stays small) and stitched; `--heavy` makes every
  rectangle cover at least 3/4 of the target, so the tiler's lists outgrow the parameter buffer.
- `ts`: a compute kernel calibrated to about 150 ms per submit and a small render, timestamps around both, for
  `--seconds`; the queries must be present, in order, monotonic across submits, every GPU span within its CPU span
  and the median GPU/CPU ratio in 0.95..1.002. With `VK_KHR_calibrated_timestamps` the queries are also placed
  against the device time (information).
- `oob`: `buffer_reference` reads of four unmapped addresses in the low 2^36 Mesa keeps for robustness, and
  `robustBufferAccess2` reads past a 256-byte buffer: all zeros; then the same dispatch with every address mapped
  (the device still works).

`--icd PATH --icd-sha256 HEX` pins the Vulkan driver as `vkcube` does; the `identity` line is `vkprobe`'s, for the
device used. `make g6-check VULKAN_INCLUDE=...` checks `vkmini_g6.h` (the extra ABI vkg6 needs, kept out of
`vkmini.h`) against a real `vulkan_core.h` member by member, and runs `vkg6_scene_check`: every scene session 191
draws, the expected picture against the painter's algorithm and against a rasteriser that draws what the vertex
shader emits (top-left rule, fp32 viewport transform, whole and split).
