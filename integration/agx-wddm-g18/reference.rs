// SPDX-License-Identifier: MIT
// Calls the unchanged public Linux MIT-option G18G initdata encoders
// (drivers/gpu/drm/asahi/g18/fw/initdata.rs) for both 26A428 and 26B123.
// Public initialization DATA only, never firmware machine code.

#[allow(dead_code)]
mod g18 {
    pub mod params {
        pub struct Param;
        impl Param {
            pub fn value(&self) -> u32 {
                0
            }
        }
        #[allow(non_upper_case_globals)]
        pub static g17p_fw_log: Param = Param;
    }
    pub mod fw {
        pub mod config {
            pub const PROGRESS_WATCHDOG: u32 = 1;
            pub const IDLE_SELECTOR: u32 = 0;
        }
        #[path = "public_g18_initdata.rs"]
        pub mod initdata;
    }
}

use g18::fw::initdata::*;
use std::{env, fs, path::Path};

const K: u64 = 0xffff_fc20_0000_0000;

fn dump_profile(out: &Path, profile: RootProfile, timestamp: u64) {
    fs::create_dir_all(out).unwrap();
    let layouts = profile.g18g_layouts().unwrap();
    let layout = layouts.private;
    // Pin the 15 G18G objects at deterministic high VAs matching g18/initdata/mod.rs
    // (qos at DYNAMIC_START = K+0x1680000, aon at K+0x1684000).
    let objs: [(u64, usize); 15] = [
        (K + 0x1a8000, 0x4000),            // 0: PRIMARY_INITDATA
        (K + 0x1b0000, 0x4000),            // 1: SECONDARY_INITDATA
        (K + 0x20000, layout.total),       // 2: PRIVATE (0x178000)
        (K + 0xc0788000, layouts.shared.total), // 3: SHARED / BUNDLE (0x28000)
        (K + 0x1b8000, 0x4000),            // 4: REGION_A
        (K + 0x1a0000, 0x4000),            // 5: REGION_C
        (K + 0x1c0000, 0x4000),            // 6: FWCTL
        (K + 0x15e0000, 0x4000),           // 7: PB
        (K + 0x15e8000, 0x8000),           // 8: UMA (2 pages = 0x8000 on G18G!)
        (K + 0x1680000, 0x4000),           // 9: QOS
        (K + 0x1684000, 0x4000),           // 10: AON
        (K + 0xc07e8000, 0x20000),         // 11: COMPLETION_0
        (K + 0xc0810000, 0x20000),         // 12: COMPLETION_1
        (K + 0xc0838000, 0x20000),         // 13: COMPLETION_2
        (K + 0xc0860000, 0x20000),         // 14: COMPLETION_3
    ];
    let mut data: Vec<Vec<u8>> = objs.iter().map(|(_, n)| vec![0u8; *n]).collect();

    encode_g18g_26a428_aon_ptd(&mut data[10][..G18G_26A428_AON_PTD_SIZE]).unwrap();
    encode_region_c_for_profile(layouts.profile, &mut data[5][..REGION_C_SIZE]).unwrap();
    encode_g18g_26a428_private_cluster(layouts, objs[2].0, objs[6].0, &mut data[2]).unwrap();

    let addresses = SharedAddresses {
        region_a: objs[4].0,
        region_c: objs[5].0,
        hw_data_bundle: objs[3].0,
        hw_data_bundle_alloc: layouts.shared.total,
    };
    let primary = InstanceAddresses {
        root: objs[0].0,
        main_config: objs[3].0 + layouts.shared.main_config[0] as u64,
        status_a: objs[2].0 + G18G_26A428_PRIVATE_STATUS_A[0] as u64,
        status_b: objs[2].0 + layout.status_b as u64,
        secondary_extras: [0, 0],
    };
    let secondary = InstanceAddresses {
        root: objs[1].0,
        main_config: objs[3].0 + layouts.shared.main_config[1] as u64,
        status_a: objs[2].0 + G18G_26A428_PRIVATE_STATUS_A[1] as u64,
        status_b: 0,
        secondary_extras: [
            objs[2].0 + layout.status_config as u64,
            objs[2].0 + layout.secondary_extra_1 as u64,
        ],
    };
    validate_pair(&primary, &secondary).unwrap();

    let aliases = std::array::from_fn(|i| G17PKsmCompletionAliases {
        low: 0x70_0184_8000 + i as u64 * 0x28000,
        high: objs[11 + i].0,
    });
    encode_g18g_26a428_hw_data(
        aliases,
        objs[9].0,
        &mut data[3][..G18G_26A428_HW_DATA_SIZE],
    )
    .unwrap();
    encode_g18g_26a428_bundle_policy(
        layouts,
        M5PolicyBindings {
            state: objs[2].0 + layout.policy_state as u64,
            aon_ptd: objs[10].0,
            boot_timestamp: timestamp,
        },
        &mut data[3],
    )
    .unwrap();

    let views = PrimaryRegionViews {
        sentinel_high: K + 0xc07e0000,
        alias_high: [objs[7].0, objs[8].0],
    };
    for (role, instance, v) in [
        (InstanceRole::Primary, &primary, Some(&views)),
        (InstanceRole::Secondary, &secondary, None),
    ] {
        let grid = objs[2].0 + G18G_26A428_PRIVATE_STATE_GRIDS[role as usize] as u64;
        let channels = derive_channel_table_for_profile(
            layouts.profile,
            role,
            grid,
            instance.status_a,
            instance.main_config,
            objs[3].0,
        );
        let offset = (instance.main_config - objs[3].0) as usize;
        encode_main_config_for_profile(
            layouts.profile,
            role,
            &addresses,
            instance,
            &channels,
            v,
            &mut data[3][offset..offset + MAIN_CONFIG_SIZE],
        )
        .unwrap();
    }

    encode_root_for_profile(
        layouts.profile,
        InstanceRole::Primary,
        &addresses,
        &primary,
        &mut data[0][..G18G_26A428_ROOT_SIZE],
    )
    .unwrap();
    check_firmware_root_gates_for_profile(
        layouts.profile,
        &data[0][..G18G_26A428_ROOT_SIZE],
    )
    .unwrap();

    encode_root_for_profile(
        layouts.profile,
        InstanceRole::Secondary,
        &addresses,
        &secondary,
        &mut data[1][..G18G_26A428_ROOT_SIZE],
    )
    .unwrap();
    check_firmware_root_gates_for_profile(
        layouts.profile,
        &data[1][..G18G_26A428_ROOT_SIZE],
    )
    .unwrap();

    for (idx, bytes) in data.iter().enumerate() {
        fs::write(out.join(format!("obj_{idx}.bin")), bytes).unwrap();
    }
    let mut win_lines = String::new();
    for w in G18G_26A428_REGISTER_WINDOWS {
        let (phys, va, span) = w.mapped_pages().unwrap();
        win_lines.push_str(&format!(
            "slot={} phys=0x{:x} va=0x{:x} span=0x{:x} flag={}\n",
            w.slot, phys, va, span, w.flag
        ));
    }
    fs::write(out.join("windows.txt"), win_lines).unwrap();

    // Also compute exact boot_timestamp offset inside SHARED by diffing against sentinel ts.
    let mut shared_ts = data[3].clone();
    encode_g18g_26a428_bundle_policy(
        layouts,
        M5PolicyBindings {
            state: objs[2].0 + layout.policy_state as u64,
            aon_ptd: objs[10].0,
            boot_timestamp: 0x1122_3344_5566_7788,
        },
        &mut shared_ts,
    )
    .unwrap();
    let ts_off = shared_ts
        .windows(8)
        .position(|w| w == 0x1122_3344_5566_7788u64.to_le_bytes())
        .expect("boot_timestamp offset in SHARED");

    let layout_txt = format!(
        "version_word=0x{:x}\n\
         shared_control_0=0x{:x}\n\
         shared_control_1=0x{:x}\n\
         shared_work_cl2=0x{:x}\n\
         shared_block_68=0x{:x}\n\
         shared_block_800=0x{:x}\n\
         shared_boot_ts=0x{:x}\n\
         priv_status_b=0x{:x}\n\
         priv_status_a_0=0x{:x}\n\
         priv_status_a_1=0x{:x}\n\
         priv_grid_0=0x{:x}\n\
         priv_grid_1=0x{:x}\n\
         grid_control=0x{:x}\n\
         grid_cl2=0x{:x}\n\
         report_cursor_0=0x{:x}\n\
         report_ring_0=0x{:x}\n\
         report_cursor_1=0x{:x}\n\
         report_ring_1=0x{:x}\n\
         stats_cursor=0x{:x}\n\
         stats_ring=0x{:x}\n",
        layouts.version_word,
        layouts.shared.control_ring[0],
        layouts.shared.control_ring[1],
        layouts.work_rings[8],
        layouts.shared.block_68,
        layouts.shared.block_800,
        ts_off,
        layout.status_b,
        G18G_26A428_PRIVATE_STATUS_A[0],
        G18G_26A428_PRIVATE_STATUS_A[1],
        G18G_26A428_PRIVATE_STATE_GRIDS[0],
        G18G_26A428_PRIVATE_STATE_GRIDS[1],
        WORK_STATE_GRID_OFFSETS[CONTROL_CHANNEL_INDEX],
        WORK_STATE_GRID_OFFSETS[8],
        REPORT_STATE_STATUS_A_OFFSETS[0][0],
        REPORT_STATE_STATUS_A_OFFSETS[0][1],
        REPORT_STATE_STATUS_A_OFFSETS[1][0],
        REPORT_STATE_STATUS_A_OFFSETS[1][1],
        REPORT_STATE_STATUS_A_OFFSETS[1][2],
        REPORT_RING_STATUS_A_OFFSETS[1],
    );
    fs::write(out.join("layout.txt"), layout_txt).unwrap();
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let out = Path::new(&args[1]);
    let ts: u64 = args.get(2).map(|s| s.parse().unwrap()).unwrap_or(0);
    dump_profile(&out.join("26a428"), RootProfile::J873G18G26A428, ts);
    dump_profile(&out.join("26b123"), RootProfile::J873G18G26B123, ts);
}
