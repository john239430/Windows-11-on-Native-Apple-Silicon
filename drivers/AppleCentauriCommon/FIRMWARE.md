# Centauri firmware container (FTAB) — characterization

The firmware payload for the J813 wireless part (`centauri`, Apple `t2026`):
where it lives, how the container is laid out, what its 81 sub-images are, and
the policy this project applies to the bytes.

**Verdict, up front:** all 34 `Wireless1,*` firmware components the J813 restore
declares resolve to **one file**, `Firmware/t2026macG1/Release/ftab.bin`, which
is a direct zip entry in the IPSW — no DMG mount, no restore expansion, ~32 MB
out of an 18.4 GiB archive. It is an Apple FTAB container holding 81 sub-images
plus a chip-side load map. Extraction and parsing are automated; no firmware
bytes enter the repository.

## 1. Scope, and how to read the evidence labels

| Label | Means |
|---|---|
| **MEASURED** | Read out of the J813 IPSW or the extracted payload on the build host. |
| **DERIVED** | Inference from the above, with the inputs shown. |
| **UNKNOWN** | Not established. Named so it stays named. |

Sources:

- `OS Images/apple/UniversalMac_26.6.1_25G76_Restore.ipsw` — macOS 26.6.1 /
  25G76, `BuildManifest.plist`, j813ap identity (127 components).
- The extracted payload, pinned below.

Tooling: `tools/extract-j813-centauri-firmware.py`.

```sh
python3 tools/extract-j813-centauri-firmware.py manifest \
    --ipsw "OS Images/apple/UniversalMac_26.6.1_25G76_Restore.ipsw" \
    --out-dir build/j813-centauri \
    --manifest build/j813-centauri/ftab-manifest.json
```

## 2. Policy on the bytes

Identical to the rule `tools/stage-j414s-wireless-firmware.py` already applies:
**Apple firmware bytes stay under `build/`, which is gitignored; only tags,
sizes and hashes are ever printed or committed.** MEASURED: `.gitignore:9`
(`/build/`) covers both the payload and the manifest.

Nothing in this project decrypts, re-signs or redistributes Centauri firmware.
The container is described so a driver can be written against it; the bytes
themselves must come from the user's own machine, exactly as with the Broadcom
path.

## 3. Provenance

MEASURED. In the j813ap build identity, these 34 manifest components all carry
`Info.Path = Firmware/t2026macG1/Release/ftab.bin`:

```
Wireless1,ACIBT           Wireless1,ACIBTLPEM        Wireless1,ACIBTManuf
Wireless1,ACIWIFI         Wireless1,ACIWiFiTxManuf   Wireless1,BTSecondary
Wireless1,BTSecondaryManuf                           Wireless1,CoexRealTimeArbiter
Wireless1,CCPUApplicationFirmware                    Wireless1,PhyBlueTooth
Wireless1,PhyBlueTooth5G  Wireless1,PhyBlueTooth5GManuf
Wireless1,PhyBlueToothLPM Wireless1,PhyBlueToothManuf
Wireless1,PhyBluetooth5GTrim                         Wireless1,PhyBluetoothTrim
Wireless1,RTKitOS         Wireless1,RTKitOSLPEM      Wireless1,ScanBTLPEM
Wireless1,ScanBTManuf     Wireless1,ScanBluetooth    Wireless1,ScanWifi
Wireless1,ScanWifiManuf   Wireless1,WiFiRx           Wireless1,WiFiRxManuf
Wireless1,WiFiTx          Wireless1,WiFiTxManuf      Wireless1,WifiRegData
Wireless1,Wifi2GLMAC      Wireless1,Wifi2GLMACManuf  Wireless1,Wifi2GLPhy
Wireless1,Wifi2GLPhyManuf Wireless1,Wifi2GLPhyTrim   Wireless1,Wifi5GLMAC
Wireless1,Wifi5GLMACManuf Wireless1,Wifi5GLPhy       Wireless1,Wifi5GLPhyManuf
Wireless1,Wifi5GLPhyTrim
```

The `Wireless1,` prefix, and the absence of any `Wireless0,`, is DERIVED to mean
a single wireless die. Contrast J704 (Mac17,2) — the **same T8142 SoC** — which
has a Broadcom BCM4388 instead (PCI `14E4:4434` Wi-Fi, `14E4:5F72` Bluetooth).

Pinned payload:

| Field | Value |
|---|---|
| Member | `Firmware/t2026macG1/Release/ftab.bin` |
| Size | 34,108,536 bytes |
| SHA-256 | `97b6ad3fd20772f1193319957e5a10a4fd469e4921c2061abaacd8c7d90ce1f4` |
| Build banner (`bver`) | `256.2708120003000000.4385 \| 25.6.0.0 \| date:2026 7 11 \| chip_revision_b0` |

The banner names **chip revision B0**, which is the silicon J813 ships.

## 4. Container layout

MEASURED against the pinned payload.

```
0x00  u32     0x19006000       version-ish word
0x04  u32     1
0x08  16 B    zero
0x20  char[4] "rkos"           owner tag
0x24  char[4] "ftab"           magic
0x28  u32     81               entry count
0x2c  u32     zero
0x30  entry[] 16 bytes each:   char tag[4]; u32 offset; u32 size; u32 pad
```

Payload data begins immediately after the directory: `0x30 + 16 × 81 = 0x540`,
which equals the first entry's offset. The parser asserts this invariant rather
than assuming the header size.

## 5. Sub-images

81 entries. Grouped by role; sizes and hashes are in
`build/j813-centauri/ftab-manifest.json`.

### 5.1 Coprocessor OS and ACIPC firmware

| Tag | Size | Meaning |
|---|---|---|
| `rkos` | 0xDCD40 | RTKit OS — the Centauri coprocessor's operating system |
| `rkol` | 0xCDD20 | RTKit OS, LPEM (low-power engine) variant |
| `aciw` | 0x276CC0 | ACI Wi-Fi firmware |
| `acib` | 0x1E3220 | ACI Bluetooth firmware |
| `acim` | 0x1E3220 | ACI Bluetooth, manufacturing |
| `awma` | 0x276CC0 | ACI Wi-Fi Tx, manufacturing |

The `rkos` tag confirms the part runs Apple's RTKit, the same coprocessor OS
`drivers/AppleRtkit` already models for SMC, DCP, ANS and MTP — although the
host-facing transport here is ACIPC, not the RTKit mailbox.

### 5.2 Wi-Fi MAC and PHY

`w2lp`/`w5lp` (2 GHz / 5 GHz lower MAC PHY), `w2pp`/`w5pp` (PHY),
`wftp`/`wfrp` (Tx/Rx PHY), `scaw` (scan), each with a `*m` manufacturing twin
(`w2lm`, `w5lm`, `w2pm`, `w5pm`, `wftm`, `wfrm`, `swfm`) and `w2pt`/`w5pt` trim
variants.

### 5.3 Bluetooth PHY

`phyb` (PHY), `bt5p` (5 GHz PHY), `btse` (secondary), `scab` (scan), with
`pbtm`/`bt5m`/`btsm`/`sbtm` manufacturing twins, `pbtt`/`bt5t` trim variants,
and `lpbt`/`pbtl`/`sbtl` low-power variants.

### 5.4 Tables and metadata

| Tag(s) | Count | Meaning |
|---|---|---|
| `P002`–`P031` | 18 | ACI regulatory power tables. MEASURED: magic `0xCAFECAFE`, version string `9.0`, build tag `tags/ACIRegulatoryPowerTables-212.12-0-g6f15e76d-dirty`, built `Feb 15 2026`. |
| `W000`–`W004` | 5 | 248-byte regulatory descriptors, referenced by tag from `wfrd`. |
| `wfrd` | 1 | Wi-Fi regulatory data index (`Wireless1,WifiRegData`). |
| `R000`–`R004` | 5 | Binary tables, no embedded identity string. **UNKNOWN** purpose. |
| `S000`–`S003` | 4 | `__SRM_nn` descriptor tables. **UNKNOWN** purpose. |
| `C000`–`C004` | 5 | Binary calibration tables. **UNKNOWN** purpose. |
| `crta` | 1 | Coexistence real-time arbiter (`Wireless1,CoexRealTimeArbiter`). |
| `bver` | 1 | ASCII build banner (§3). |
| `ccaf` | 1 | 32 bytes of literal `CCAF_` filler — the `CCPUApplicationFirmware` slot, unpopulated on the Mac payload. |

### 5.5 Nested containers

Three entries are themselves structured:

**`2ftb`** — a nested FTAB, 34 entries, whose `offset`/`size` fields are
**chip-side load addresses and region sizes**, not file offsets. This is the
firmware load map. Regions: `msww` (2 MiB), `mswb` (1.5 MiB), `mswc` (3 MiB),
`tbtm`, `tbts`, `tblp`, `tb2g`, `tb5g`, `twfm`, `twft`, `twfr`, `twfs`, `twf2`,
`twf5`, `twp2`, `twp5`, `w2lr`, `w2tr`, `w2os`, `w2rx`, `w2ma`, `w5lr`, `w5tr`,
`w5os`, `w5rx`, `w5ma`, `wusb`, `cras`, `p2rt`, `p5rt`, `pcmn`, `urrt`, `lsrt`,
`utrt`. The parser reports these as `load_address`/`region_size` specifically so
they are not mistaken for file offsets.

**`_osl`** — a nested FTAB holding one `rkos` entry: the RTKit OS log
format-string catalog, as consumed by `CoProcBinaryLogger`. MEASURED sample
strings: `CPU: 0x%x crashlog allocation virt: 0x%llx`, `RTKOS_prox…`.

**`_wfa` / `_wma`** — XML property lists (~3.2 MiB each): the Wi-Fi firmware's
**assert and log symbol catalog**, and the same for the manufacturing build.

### 5.6 What `_wfa` reveals

MEASURED. Eight sections, 6,926 entries total, keyed by address, each giving
source file, function, line and format string:

| Section | Entries |
|---|---|
| `UMAC` | 2462 |
| `LMAC2G` / `LMAC5G` | 1529 each |
| `TX` | 958 |
| `PHY5G` | 697 |
| `PHY2G` | 646 |
| `SCAN` | 637 |
| `RX` | 467 |

Example entry:

```
"0x100260" -> { file: "exception.c", function: "CrashLogSetBuffer",
                line: 205, title_size: 4,
                title_str: "ASSERT: Got crashlog buffer smaller than needed %d" }
```

This is the firmware's own module decomposition, for free. Source files named
include `exception.c`, `hal_mxwrap.c`, `hal_generic_queue.c`,
`core_infra_utils.c`, `core_infra_nvic_manager.c`, `efuse_manager_si.c`,
`efuse_manager_si_2g.c`, `lmac_phy_api_handler.c`, `error_handling.c`,
`phy_assert_mapping_translator.c`. Function prefixes include `HAL_MXWRAP_*`,
`HAL_GENERIC_QUEUE_*`, `CORE_INFRA_*`, `PHY_LMAC_API_*`, `LMAC_PHY_*`,
`ERROR_HANDLING_*`.

Two DERIVED observations worth carrying forward:

- `core_infra_nvic_manager.c` implies the PHY/MAC cores are **ARM Cortex-M
  class** (NVIC is the Cortex-M interrupt controller), distinct from the RTKit
  core running `rkos`.
- `ERROR_HANDLING_sart_error` ("ASSERT: SART error occured") means the part is
  behind a **SART** as well as a DART. `drivers/AppleDart` already implements
  SART (`AppleSartCore.c`, `AppleSartRuntimeCore.c`).

For a bring-up effort this catalog is the difference between a silent hang and a
named assert: any firmware crash can be decoded to file and line without owning
a symbol file.

## 6. Honest status summary

| Item | State |
|---|---|
| Location and provenance | **MEASURED.** One zip entry, 34 manifest components, pinned SHA-256. |
| Container layout | **MEASURED**, invariant-checked by the parser. |
| Entry table, sizes, hashes | **MEASURED.** All 81 entries parsed and hashed. |
| Tag meanings | 34 of 81 correlated to BuildManifest components or identified from payload bytes. `R`, `S`, `C` families (14 entries) remain **UNKNOWN**. |
| Load map | **MEASURED** as a structure; the address space it refers to is **UNKNOWN**. |
| Assert catalog | **MEASURED** and parseable; 6,926 entries. |
| Signing / verification chain | **UNKNOWN.** Whether the part verifies these images, and against what, has not been examined. |
| Loading the firmware | **Not attempted.** Requires a working PCIe link; see `../../docs/j813-apcie-blocker.md`. |
