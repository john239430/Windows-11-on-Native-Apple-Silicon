# Dynamic ntoskrnl symbol resolution

The AIC HAL extension patches unexported kernel internals. Until now every one
of those addresses was a pinned per-build RVA in `gKernelIdentities[]`, so a
Windows Update that replaced `ntoskrnl.exe` moved all of them at once and
`NtasiResolvePinnedKernel` returned `STATUS_NOT_SUPPORTED`. That is fail-safe
-- Windows keeps the m1n1 vGIC carrier and boots degraded -- but it costs a
full RE pass plus an offline WinPE redeploy per update.

This document records the dynamic resolver that recovers the same addresses
from the image bytes and from live kernel state. It is the authority for how
each symbol is found; `drivers/AppleAic/nt_kernel_resolve.c` is the
implementation and `tests/test_nt_kernel_resolve.c` plus `nt_resolve_check.c`
are the acceptance gates.

## Rules

- The pinned table stays and is still tried first. Dynamic resolution runs
  only when no pinned identity matches, so known-good builds never depend on
  a heuristic.
- Every resolver rejects ambiguity. Zero matches and two-or-more matches are
  both failures; there is no "first match wins" anywhere.
- Failure is closed. An unresolved symbol aborts the whole handoff and leaves
  the carrier GICv3 owner in place. A degraded boot is always preferable to a
  wrong write into kernel text.
- Scans touch only non-pageable executable sections (`.text` and `PAGELK`) and
  writable data sections. Windows decides pageability by the `PAGE` name
  prefix, so the resolver uses the same rule; `PAGELK` is locked and therefore
  safe. Faulting on a paged-out address at HAL-extension init would bugcheck.

## What each symbol is anchored on

Measured against the pinned 26200.8037 image; the counts below are what the
acceptance gate asserts. Every anchor held unchanged on 26200.9168, the build
a Windows Update installed after 8037 -- the shapes, registers and store
offsets were identical and only addresses and immediates moved.

| Symbol | Anchor | Measured |
| --- | --- | --- |
| Kernel base | Page-walk down from `VBAR_EL1` to the `MZ`/`PE` header; require ARM64 and `VBAR` inside `SizeOfImage` | exact |
| `TimeDateStamp`, `Checksum`, `SizeOfImage` | Read from the PE header instead of compared against it | exact |
| `MmGetPhysicalAddress` | Export directory by name | exact, `0x39cdc0` |
| `KeSweepIcacheRange` | Export directory by name | exact, `0x25bb40` |
| `HalpInterruptRegisterController`, `HalpInterruptRegisterLine`, registration-allowed gate | Joint constraint: the unique writable-data byte that is `ldrb`-ed within the first 12 instructions of exactly one function whose prologue matches the controller signature and exactly one whose prologue matches the line signature | 1 candidate of 25 bytes that have exactly two referencing functions |
| GICv3 registration template | The unique caller of `HalpInterruptRegisterController` that writes `KnownType` 5 into its initialization block | 1 of 3 callers |
| `Gic3InitializeLocalUnit`, GIC local hook site + original instructions | Inside that template, the unique `adrp`/`add` pair whose result is stored at block `+0x08` (function-table entry 0) | 1 of 3 pairs using `x10` |
| `Gic3SetLineState`, GIC line hook site + original instructions | Same, stored at block `+0x58` (entry 10) | 1 of 6 pairs using `x9` |
| `HalpStartProcessorPsci` | Unique function matching the PSCI prologue *shape* (`pacibsp`/`stp x29,x30`/`mov x29,sp`/`adrp x8`/`ldr w8`/`tbnz w8,#0`, immediates masked out) that also has exactly one `bl` xref | 2 shape matches, 1 with a caller |
| PSCI hook site + original `bl` | That single `bl` xref | 1 of 1 |
| `HalpInterruptController` | The unique writable-data QWORD, outside the registered-controller list head, whose live value equals the carrier controller record | runtime |
| `HalpInterruptIpiLines` | The unique writable-data QWORD whose live value equals the carrier IPI line record | runtime |

## Why the old signatures could not be used as finders

`gRegisterControllerSignature` and `gRegisterLineSignature` are 16-byte
prologues. Searched across the whole image they match **554** and **1088**
times respectively -- they are ordinary `pacibsp`/`stp` frame setups. They are
sound as verification of an address already known, which is all the pinned
path ever used them for, and they remain useful here as discriminators inside a
two-element candidate set. They are useless as global searches, and any future
matcher must be measured the same way before it is trusted.

## The GIC template cannot be read from a live record

The obvious anchor for the two GIC function pointers is the registered
controller record, which holds `InitializeLocalUnit` and `SetLineState` in its
function table. That does not work: the HAL extension installs its hooks
against a registration template that **has not run yet** -- the whole point is
to intercept the GICv3 registration before Windows commits to it -- so at hook
time `LookupController` returns nothing.

They therefore have to be recovered from the code that is about to store them.
The template builds an `INTERRUPT_INITIALIZATION_BLOCK` at `sp + <block>`,
where `<block>` is named by the `add x0, sp, #imm` immediately preceding the
`bl HalpInterruptRegisterController`, and the entry a pair belongs to is
determined by the offset its result is stored at, not by its destination
register. Several pairs in the same function use `x9` or `x10` for other
entries; only the store offset distinguishes them.

Anchoring on the store offset rather than the register also means the block
offsets are relative to the block, not to `sp`, so a future build that changes
the template's frame layout still resolves.

## Why hook sites are self-verifying

Each hook site encodes its own target. The pinned table stored both the site
RVA and the expected instruction words, and those two facts are redundant:

- `adrp x9, page` + `add x10, x9, #lo12` at the GIC local site decodes to
  exactly `Gic3InitializeLocalUnit`;
- `adrp x9, page` + `add x9, x9, #lo12` at the GIC line site decodes to
  exactly `Gic3SetLineState`;
- the `bl` at the PSCI site decodes to exactly `HalpStartProcessorPsci`.

So the resolver never needs a pinned instruction word: it searches for the
instruction pair that produces a target it already knows from live state, and
reads the original instructions out of the image at the site it found. The
saved originals used for unhooking are the bytes actually present, not a
constant that a future build could invalidate.

## Coverage limits

- The corpus gate covers two real builds: 26200.8037 and 26200.9168. Every
  anchor was *designed* against 8037 only; 9168 was then resolved blind and
  matched all eleven hand-derived RVAs, including the three original
  instruction words, on first run. That is the evidence that these anchors
  survive a real Windows Update rather than merely describing one image. It is
  still two samples. Run `nt_resolve_check` against every new `ntoskrnl.exe`
  before trusting a deployment:

  ```sh
  cc -std=c11 -O2 drivers/AppleAic/nt_kernel_resolve.c \
      drivers/AppleAic/nt_resolve_check.c -o /tmp/nt_resolve_check
  /tmp/nt_resolve_check /path/to/ntoskrnl.exe
  ```

  A known build asserts every field. An unknown build prints what it resolved
  and fails only if resolution was ambiguous or came up empty; compare those
  numbers against a disassembler once before shipping, then add the build to
  `kKnownBuilds` so it asserts from then on.
- `KnownType == 5` is still the weakest anchor: a single constant, and the only
  thing separating the GICv3 template from the other two registration
  templates that build a structurally identical block. It held across
  8037 -> 9168. If Microsoft renumbers it the resolver fails closed, which is
  correct but silent -- check this field first when a new build stops
  resolving.
- `HalpInterruptController` and `HalpInterruptIpiLines` are resolved from live
  pointer identity and cannot be checked offline at all. Their ambiguity
  rejection is the only guard, and it is a hard failure.
- Microsoft can restructure any of these functions. This converts "breaks on
  every kernel update" into "breaks when these specific shapes change"; it is
  not immunity, and the fail-closed path stays load-bearing.
- Hardware-proven on J416s (T6020): 26100.10248 booted to the desktop with its
  pinned entry removed. The first attempt failed at `FIN_DYNSLOT` for two
  reasons `nt_resolve_check` cannot see. The live slots are zero-initialised, so
  they lie past the file-backed part of `.data`. The registered-controller list
  head also holds the only controller's address in both links, so it has to be
  excluded.
