# Failure Modes: Multi-GPU Unified Backend Expansion (M1–M5 & A18 Pro)

Written BEFORE code per `AGENTS.md` workspace rules. Covers all 17 newly added
Apple Silicon GPUs across Waves 1–4 (`T8112`, `T6000`, `T6001`, `T6002`,
`T6020`, `T6021`, `T6022`, `T8122`, `T6030`, `T8132`, `T6040`, `T6041`,
`T8140`, `T8142`/J704, `T6050` G17S/C/D) alongside existing `T8103` (J313),
`T6031` (J516c), `T8142` (J813), and `T8152` (J804/J873), and explicitly
documents `T6032` (M3 Ultra) refusal.

## Wave 1 & Wave 3 — `agxw_g14_v27_2` (M1 Pro/Max/Ultra, M2 / Pro/Max/Ultra)

- **MG1 (UAT OAS 40-bit vs 42-bit truncation):** `T8103` and `T8112` use 39-bit
  IAS / 40-bit OAS (`PA_MASK = 0x0000_00ff_ffff_c000`), whereas `T6000`,
  `T6001`, `T6002`, `T6020`, `T6021`, and `T6022` use 39-bit IAS / **42-bit
  OAS** (`PA_MASK = 0x0000_03ff_ffff_c000`). Truncating PAs at bit 40 corrupts
  all DMA allocations above 1 TiB (`0x100_0000_0000+`).
  *Mitigation:* Parameterize `uat_oas` and `pa_mask` from the chip config table
  and profile `uat` geometry; verify 42-bit PAs in E2E.

- **MG2 (Dual-die Ultra MMIO stride & cluster topology):** `T6002` (M1 Ultra,
  G13D, 2 dies / 8×8) and `T6022` (M2 Ultra, G14D, 2 dies / 8×10) replicate
  die-1 MMIO/SGX windows at `+0x20_0000_0000` (`DIE_STRIDE_V27_2`), require
  `num_dies = 2`, `num_clusters = 8`, and populate `die1_words`
  (`[0x2280, 0x3338, 0x4bc0]` on `LAYOUT_G14X`) in the controller table.
  *Mitigation:* Carry explicit `num_dies`, `die_stride`, and `die1_words` in
  `struct agxw_g14v27_chip_spec`; map die-1 windows contiguously in FW VA when
  `die_stride != 0`.

- **MG3 (`LAYOUT_G14X` vs `LAYOUT_G14G` ABI mismatch on M2 Pro/Max/Ultra):**
  `T6020`/`T6021`/`T6022` (family `6`, G14S/C/D) run firmware layout
  `LAYOUT_G14X` (`0x0c8a_836f_0494_04b8`) with different object sizes
  (`hardware=0x2790`, `controller=0x9c68`, `globals=0x1250`, `control=0xede0`,
  `ids=0x1800`), SRAM window `(0xd60000, 0x20000)`, wide 64-bit core masks,
  `COMPUTE_G14X` (`0x8e0` bytes with register list at `+0x20`, helper config
  `+0x758`, split start slot), and `RENDER_G14X` (`0x960` vertex / `0xca0`
  fragment with register lists at `+0x40`/`+0x80`, `0x58`-byte scene with
  control words `[0x0, 0x8]`, `wait_for_idle = 1`). Submitting `LAYOUT_G14G`
  (`0x0c8a_8342_8392_04c8`, `0x358` compute, `0x648`/`0x9b0` render) to
  family-6 silicon crashes RTKit immediately.
  *Mitigation:* Encode both `LAYOUT_G14G` and `LAYOUT_G14X` tables and compute /
  render command layouts explicitly, selected by `chip->is_g14x`.

- **MG4 (Mesa D3DKMT runtime-bridge refusal of `gpu_generation == 14`):**
  `mesa/src/asahi/lib/agx_device_d3dkmt.c:6216` only permitted
  `is_agx3_42bit || params->gpu_generation == 13u` in unified v6 bridge mode,
  rejecting all M2-family GPUs (`T8112`, `T6020`, `T6021`, `T6022`).
  *Mitigation:* Admit `params->gpu_generation == 14u` alongside `13u` for
  unified v6 adapters and verify via Mesa's `agx_chip_from_params()` in E2E.

- **MG5 (Multi-cluster tiling & core-mask splitting):** `T6000`/`T6001`/`T6002`
  and `T6020`/`T6021`/`T6022` have 2, 4, or 8 clusters (up to 76 active cores on
  `T6022`). `split_core_masks` spans up to 3 × 32-bit `core_masks[]` words (96
  bits), and `tiling_control` / clustering metadata sizes scale per chip.
  *Mitigation:* Support full 96-bit core-mask splitting and per-chip
  `tiling_control` + clustering config in `agxw_g14_v27_2_job.c`.

## Wave 2 — `agxw_g15` (M3 G15G, M3 Pro G15S, M4 G16G)

- **MG6 (`T6030` G15S receive doorbell & RingHeader divergence):** `T6030` (M3
  Pro, `0x0703_xxxx`, 2 clusters) uses receive doorbell
  `0x0087_0000_0000_0010` instead of `0x0083_0000_0000_0010`, uses the
  `V26B123G15S` InitData layout with `RingHeader` and split scratch spans
  (`(0,0,0x14000)` + `(0x18000,0x14000,0xc000)`), has hardware `ID_COUNTS_1`
  reporting `9` cores/cluster (`0x00110209`) while Linux/Mesa expect `2`
  clusters with `num_cores_per_cluster = 10` (`14` or `18` active cores), and
  leaves `idle_power_off = false`.
  *Mitigation:* Parameterize `receive_doorbell`, `root_magic`, `power_offset`,
  `has_ring_header`, `idle_power_off`, and `reported_cores_per_cluster` in
  `struct agxw_g15_chip_spec`.

- **MG7 (`T8122` G15G feature contract & tile buffer ceiling):** `T8122` (M3,
  `0x0702_xxxx`, 1×10, `power_offset = 0x1e0`, `ROOT_MAGIC =
  0x0c8a_836f_0394_04b8`) has a 32 KiB max tile buffer (must NOT set
  `TILE_BUFFER_48K` or `FEW_PRIMITIVES`), requires `cross_engine_hold = true`,
  and Mesa `agx_chip.c:259` requires `VM_STATUS | PER_COMMAND_INPUT_SYNCS |
  EXACT_PRIOR_BARRIERS` to admit G15G on the native g16 contract.
  *Mitigation:* Emit exact per-chip feature flags matching `g16/params.rs` and
  verify against Mesa `agx_params_driver_supported()` +
  `agx_params_native_kernel_abi_supported()` in E2E.

- **MG8 (`T8132` G16G HAL200 generation, AXI2AF, and shader registers):**
  `T8132` (M4, `0x0a02_xxxx`, 1×10, `power_offset = 0x250`, `ROOT_MAGIC =
  0x0c8a_836f_0392_04b8`) requires `GFXCAXI2AF` enable writes (`+0x1000104`,
  `+0x1000108`) before 27.2 start, reports `gpu_generation = 16`,
  `gpu_variant = 'G'`, **`gpu_hal_generation = 200`**, `cross_engine_hold =
  false`, `TILE_BUFFER_48K`, `FEW_PRIMITIVES`, and HAL200 shader register list
  (`0x10061`/`0x10069`/`0x10071`).
  *Mitigation:* Add `axi2af` and `hal200_regs` flags to `agxw_g15_chip_spec`,
  emit `gpu_hal_generation = 200` in `agxw_agx3_params.c`, and test AXI2AF
  write ordering in simulated boot.

- **MG9 (Cluster-count & UMA pool sizing on 1/2/4-cluster G15/G16G):**
  Hardcoding `T6031`'s 4-cluster `CLUSTER_INDEX = 4`, `40` cores, and 432 MiB
  compute UMA pool on 1-cluster `T8122`/`T8132` corrupts TA cluster control and
  over-allocates contiguous DMA.
  *Mitigation:* Derive `cluster_count`, `active_cores`, `cluster_pb_pages =
  32 + 16 * clusters`, and UMA pool sizing from `boot->g15->chip`!

## Wave 3 & Wave 4 — `agxw_agx3` (A18 Pro, M5 J704, M5 Pro/Max/Ultra) & `agxw_g16x` (M4 Pro/Max)

- **MG10 (`T8140` A18 Pro / J700 Neo G17P HAL200 & fabric bridge):** `T8140`
  has `ID_VERSION` family `0xa`, variant `0` (`'P'`), 1×6 cores (5/6 active),
  `COMMON26B123` (`0x0c8b_6339_8398_04c0`), `gpu_generation = 17`,
  `gpu_variant = 'P'`, `gpu_hal_generation = 200`, `max_mesh_workgroups = 64`,
  `fabric_bridge = true`, and `g17p_regs = true` (HAL200 compute/render
  register offsets).
  *Mitigation:* Parameterize `agxw_agx3_{boot,job,render,params}` for
  `AGXW_PROFILE_T8140` (`g17p_regs`, `fabric_bridge`, `COMMON26B123`, HAL200).

- **MG11 (`T8142` J704 M5 MBP 14" 13-OPP board):** Shares `chip_id = 0x8142`
  and `G17G` HAL300 runtime with J813, but runs a 13-OPP perf ladder with
  higher top clock (10 active cores).
  *Mitigation:* Add `AGXW_PROFILE_J704` with board-accurate max frequency and
  13-OPP support while sharing the proven J813 G17G dual-ASC engine.

- **MG12 (`T6050` M5 Pro/Max/Ultra `M5_GRAPH`, host-port `0x4090/98`, KSM,
  and `+0x40_0000_0000` die-1 stride):** `T6050` shares `chip_id = 0x6050`
  across `G17S` (`0xb:3`, 1 die, 2×10), `G17C` (`0xb:4`, 1 die, 4×10), and
  `G17D` (`0xb:6`, 2 dies, 8×10, die-1 stride `+0x40_0000_0000`), uses
  `M5_GRAPH` (`0x0c8e_4339_8728_04c0`), SGX host-port registers
  (`0x4090`/`0x4098`), KSM multi-cluster `ContextStore`, and requires UAT
  `clean_poc` (`page_tlbi = false`).
  *Mitigation:* Add `AGXW_PROFILE_T6050_{S,C,D}` and `t6050_variant` config in
  `agxw_agx3_{boot,job,params}.c` with explicit variant/die validation,
  host-port `0x4090/98` setup, `clean_poc` on UAT writes, and die-1 stride
  `+0x40_0000_0000` for G17D.

- **MG13 (`T6040`/`T6041` M4 Pro/Max single-ASC merged-root + HAL200 DUAL):**
  `T6040` (`0x6040`, `0xa:3`, 2×10) and `T6041` (`0x6041`, `0xa:4`, 4×10) run a
  **single ASC** carrying both firmware roles on a **merged kernel UAT root**
  (no separate GFX1 coprocessor wrapper or `+0x40000` secondary root), while
  speaking the **HAL200 DUAL** submission protocol and reporting
  `(16, 'S'/'C', usc=3, hal=200)` so Mesa maps them to `AGX_CHIP_G17P`.
  *Mitigation:* Implement dedicated `agxw_g16x_{boot,job}.{h,c}` (single-ASC
  merged-root boot + HAL200 DUAL compute/render kick engine) dispatched cleanly
  when `config.is_g16x != 0`, and verify Mesa `agx_chip_from_params()` maps
  both to `AGX_CHIP_G17P` and admits them!

## Cross-Cutting Invariants

- **MG14 (Frozen `AGXW_ADAPTER` & `agxw_g17_boot_trace` ABI):** Zero field
  shifts before `TopoBlankTimer`; `sizeof(struct agxw_g17_boot_trace)`
  unchanged; all new `agxw_g17_boot_config` fields default-zero for existing
  J813 / J516c / J313 / J804 callers.
- **MG15 (ARM64 Kernel Stack Budget):** Every frame `<= 4 KiB`, direct call
  chain `<= 8 KiB`; chip tables are `static const` in `.rdata`.
- **MG16 (Explicit `T6032` M3 Ultra Refusal):** `0x0706xxxx` / `T6032` must
  return `AGXW_G17_PARAMS_ERR_NODEV` (matching Linux `ENODEV` and Mesa
  `AGX_CHIP_PATH_NONE`).
