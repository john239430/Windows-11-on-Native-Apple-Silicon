# AuroraUasp — 64-Bit-DMA-Safe USB Attached SCSI (UAS) StorPort Virtual Miniport

## Why this driver exists

On Apple Silicon systems (e.g., M3 Max J514s), all physical RAM begins above
1 TiB (`0x0000_0100_xxxx_xxxx`) with zero physical RAM below 4 GiB.

Windows' inbox `uaspstor.sys` sets `PORT_CONFIGURATION_INFORMATION.VirtualDevice = TRUE`
without setting `Dma64BitAddresses`. In `storport.sys`, `RaidInitializeAdapter`
defaults `HighestAcceptableAddress` to `0xFFFFFFFF` (4 GiB - 1) and only raises
it to 64-bit (`0xFFFFFFFFFFFFFFFF`) if the miniport sets `Dma64BitAddresses` to
`SCSI_DMA64_MINIPORT_SUPPORTED` (2), `SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED` (3),
or `SCSI_DMA64_MINIPORT_64BIT_ONE_4GB_BOUNDARY` (4). Consequently, every StorPort
XRB/SRB-extension allocation for `uaspstor.sys` fails in
`MmAllocateContiguousNodeMemory` with `STATUS_NO_MEMORY` (`0xC0000017`, StorPort
Event 591), leaving UASP external SSDs with 0 enumerated LUNs.

`AuroraUasp` is a clean-room StorPort virtual miniport implementing USB-IF UAS
r1.0 over Windows' inbox USB 3.x (`USBD` / `USBXHCI`) stack with:

* `PortConfig->Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_NO_BOUNDARY_REQ_SUPPORTED` (`0x03`)
* Modern `STORAGE_REQUEST_BLOCK` (SRBEX) + `STOR_FEATURE_VIRTUAL_MINIPORT | STOR_FEATURE_FULL_PNP_DEVICE_CAPABILITIES`
* USB 3.x SuperSpeed/SuperSpeedPlus Static Streams (up to 31 concurrent tagged
  SCSI commands + 1 dedicated Task Management stream/tag)
* Automatic non-stream (USB 2.0 High-Speed `Read Ready` / `Write Ready` IU) fallback
* Zero-copy MDL / partial-MDL data transfers up to 512 KiB per SRB
* Full SCSI pass-through, `UNMAP` (TRIM), `SYNCHRONIZE CACHE`, Sense IU autosense,
  endpoint stall recovery, and clean surprise removal / hotplug teardown.

## Build and test

Host unit tests (no WDK required):

```sh
drivers/AuroraUasp/tests/run-host-tests.sh
```

ARM64 Windows kernel driver cross-build on macOS:

```sh
chmod +x drivers/AuroraUasp/build-macos.sh
AURORA_ASAHI_WORKSPACE=/path/to/workspace drivers/AuroraUasp/build-macos.sh
```
