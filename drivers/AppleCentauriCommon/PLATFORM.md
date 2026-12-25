# N1 Control and DART integration

This component implements the Control boot sequence and the shared DMA owner.
The accompanying `AppleCentauriBus` now supplies the Windows backend for an
exclusive ACPI-enumerated N1 controller, including resource acquisition,
firmware hash validation, MSI setup and the measured bridge transition.
It is not installed or hardware-qualified. Missing callbacks are errors;
there is no physical-address DMA fallback.
The existing radio drivers must keep their provider requirement.

The v2.2+ startup path now checks bounded exception bitmap words, acknowledges
only stale SID0 faults with ordered readback, and conditionally issues diagnostic
unlock (`0x400`, distinct from v2 SID0 flush `0x8100`). Foreign or persistent
faults stop admission without table publication. Every reported stream must have
zero TCR/TTBR before startup writes and again before controller-global unlock;
the driver never clears inherited translations. Interrupt masking remains
unchanged. See the
[failure model and production replay](../../docs/j813-n1-dart-v2.md).

## Reference and scope

Reference: Linux `78828af3d92757f15a2fae3eeac3ed1e31d17970` (Aurora Linux tree).
Relevant files are
`drivers/net/wireless/apple/centauri/{centauri_pci,centauri_ipc,centauri_port}.c`,
`arch/arm64/boot/dts/apple/t8142-j813-wifi.dts`, and
`drivers/iommu/{apple-dart,io-pgtable-dart}.c`.

The working DTS maps RIDs 0x100, 0x101 and 0x102 to **shared SID 0** at
`dart-apcie0`. Those identities must be confirmed by the bus owner; merely
reading the older architecture notes' dynamic-mapper inventory is insufficient.
The core uses an owned, initially disabled/unprotected T8110 domain, 16-KiB
pages, a bounded 256-MiB IOVA aperture below 4 GiB, and 42-bit physical memory.
This intentionally avoids adoption of another OS's live tables. DART versions
2.2 and later need the v2 invalidation bit; every invalidation waits for BUSY
both before and after issuing the command.

The boot sequence owns the full FTAB, ROM scatter descriptor, MSI mailbox,
expanded secondary FTAB, Control context, messages, memory-swap images and
CCHI buffers. The radios acquire leases only after Control/CCHI succeeds and
their execution/IPC registers read 2/0. Radio allocations are owned by the
provider, not the consuming driver's WDF object tree. A release must not reset
the sibling radio.

## Failure model (before implementation)

- Wrong board/profile, unconfirmed RID/SID mapping, locked/inherited DART,
  unsupported page geometry or out-of-range table PA must fail before active
  DART writes. No broad reset, unprotect or bypass path is permitted.
- Null callbacks, malformed allocation tokens, physical/virtual overlap,
  unaligned addresses, rounding overflow, exhausted slots/aperture or a PA
  above the reported width must not publish a DMA address.
  The existing consumers require both CPU VA and IOVA aligned to 16 KiB;
  alignment of the physical allocation alone is insufficient.
- PTEs must use the T8110 encoding, remain absent outside allocated ranges,
  and become visible before invalidation. BUSY-before, BUSY-after and failed
  barriers/writes must retain memory and stop admission; a failed flush must
  never turn into a successful free.
- Firmware authentication refusal, duplicate/missing FTAB tags, truncated
  tables, overlapping secondary regions and overflow must be rejected before
  triggering ROM DMA. Synthetic firmware is used only by the offline test.
- ROM response without stage 4, failed bridge transition, missing functions,
  OS stage 3, timeout, wrong IPC state, malformed CCHI response or a radio not
  at 2/0 must never produce an acquirable lease.
- Each lease owns only its allocations. Double acquisition, stale tokens,
  cross-radio frees, free-before-quiesce and release-with-live-buffers fail.
  Failed consumer preparation must quiesce an acquired lease even if it has
  not yet published its IPC context; otherwise its buffers cannot be freed.
- A failed per-function drain retains that function's memory. A failed global
  drain or DART detach retains all tables and mappings. No destructor silently
  frees buffers still reachable by DMA.
- Host simulation and ARM64 compilation cannot establish physical hardware
  correctness. Receipts must report the pending Mu ownership handoff and the
  lack of device execution.

## Offline acceptance

Exercise the real Control/allocator code against a register-level endpoint
model which walks the generated DART tables to service each DMA operation.
The model independently checks the Linux wire constants and ordered ROM,
secondary, IPC, memory-swap and CCHI exchanges. Run failures at each boundary,
record the transcript and retained-allocation counts, and rebuild the same
code against the real ARM64 WDK. Never connect the model to J813 or ABG.

## Implemented component boundary

`CentauriPlatformCore.c` implements the above boot sequence, table encoding,
mapping lifetime and exclusive radio leases without OS-specific calls.
`CentauriPlatformWdf.c` adapts those leases to the existing
`CEN_PLATFORM_INTERFACE`. It validates the requesting radio's actual PDO and
keeps the owning WDF object referenced. These two files remain a library;
`AppleCentauriBus.sys` links it and supplies the hardware callbacks. See
[the bus backend contract](BUS.md). The driver binds only to the exclusive
`ACPI\AURA8130` handoff and does not filter or commandeer `pci.sys` resources.

The owner must perform these steps at PASSIVE_LEVEL:

1. Verify platform identity, firmware profile and the three RID-to-SID mappings;
   exclusively claim translated DART/Control resources and create its wait lock.
2. Provide every `cen_host` operation, including authenticated immutable firmware,
   16-KiB-aligned contiguous coherent/noncached allocations, ordered MMIO,
   MSI setup, proven DMA drains and the measured bridge transition.
3. Zero its embedded `CEN_PLATFORM_PROVIDER`, call
   `CenPlatformProviderInitialize`, then `CenPlatformProviderBoot`.
4. After re-enumeration, bind the actual Alpha and Beta PDOs using
   `CenPlatformProviderBindRadio`. Use `CenPlatformProviderDescribe` to register
   the interface on each radio's lower stack. A sibling Control FDO cannot
   answer those query-interface requests by itself.
5. On removal, stop publishing the interface, drain pending queries and let
   consumers quiesce/free/release their leases and references. Call
   `CenPlatformProviderStop` before releasing MMIO or DMA resources. A failed
   stop retains the owner reference and memory; a destructor must not free it.

This is a single boot epoch. A released radio cannot be reacquired, and a
quarantined epoch cannot be reused. General reset recovery, power transitions
and live Control event servicing remain unimplemented. The new PCIe engine
supports the boot transition, global PERST/link-down drain and advertised
per-function FLR; a missing FLR capability fails closed. The boot transition
runs on J815. The remaining lifecycle work is required before general
deployment.
The shared consumer now quiesces an acquired lease on failed preparation even
if it has not yet published an IPC context.

## Repeatable evidence

```sh
tools/driver test centauri-platform --out build/platform-model-new
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver test centauri-wireless --out build/platform-build-new
```

The first command retains a source snapshot, ASan/UBSan binary, JSONL register
transcripts and `platform-result.json`. It exercises 26 complete boot or
failure scenarios, including VA/PA alignment, shared-page-table walks across
L2 boundaries, stale/cross-radio tokens and failed quiescence/invalidation.
The second runs 12 real-WDK build/verification checks, including byte-identical
bus/radio drivers, INFs and platform libraries across independent output directories.
COFF timestamps and archive member names are deterministic.

`tools/driver build centauri-platform --out build/platform-arm64-new` builds
the library, bus and both consumers directly; `tools/driver verify centauri-platform
--out build/platform-arm64-new` checks their receipt. The WDF adapter is compiled
against actual WDK headers, but is not executed by the host model. Run
`python3 tests/e2e/centauri-pcie.py --out build/pcie-model-new` for the 13
PCIe reset/drain scenarios and retained register transcripts. None of
these results qualifies hardware, signing, PnP behavior or Windows WLAN support.
