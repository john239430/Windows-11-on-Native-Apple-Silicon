#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate public M5/common26 G17 object graphs for J700/J704/J714/J716C/J775D.

Compiles Linux's dual-licensed (GPL-2.0-only OR MIT, MIT option)
drivers/gpu/drm/asahi/g17/fw/m5/initdata.rs unchanged via a small Rust driver
and encodes sparse 32-bit word runs and UAT mappings for each board's 26B123
(macOS 27.2) layout. Public initialization DATA only, never firmware machine
code.
"""
import argparse, pathlib, re, struct, subprocess, tempfile

BASE = 0xfffffc2000000000
PAGE = 0x4000
MAX_MAP_PAGES = 94  # <= AGXW_G17_MAX_OBJECT_PAGES (bounds kernel stack scratch)
SENTINEL = BASE + 0xc07e0000

RUST_DRIVER = r'''
// SPDX-License-Identifier: MIT
#![allow(dead_code, unused_imports, non_snake_case)]

mod g17 {
    pub(crate) mod pairs {
        pub(crate) const COMPUTE_CHANNELS_MAX: usize = 3;
    }
    pub(crate) mod buffer {
        pub(crate) mod compact {
            pub(crate) const COMPACT_START: u64 = 0x10_0000_0000;
            pub(crate) const COMPACT_SIZE: u64 = 0x1_0000_0000;
        }
        pub(crate) struct BlockGeometry;
    }
    pub(crate) mod fw {
        pub(crate) mod variant {
            #[derive(Copy, Clone, Debug, PartialEq, Eq)]
            pub(crate) enum M5Layouts {
                V26A428,
                V26B123,
                V26C5035,
            }
        }
        pub(crate) mod kick {
            pub(crate) const KICK_SLOTS: usize = 256;
            #[derive(Copy, Clone, Debug, PartialEq, Eq)]
            pub(crate) struct KickTimestamp(pub(crate) u64);
            impl KickTimestamp {
                pub(crate) const FIRST: Self = Self(1);
                pub(crate) const fn get(self) -> u64 { self.0 }
            }
        }
        pub(crate) mod m5 {
            pub(crate) mod power {
                pub(crate) const POWER_ASSERT_TALLY: usize = 0x1c99;
            }
            pub(crate) mod target {
                pub(crate) const fn min_parameter_buffer_pages(clusters: u32) -> u64 {
                    32 + 16 * clusters as u64
                }
            }
            #[path = "__INITDATA_RS__"]
            pub(crate) mod initdata;
        }
    }
}

use g17::fw::m5::initdata as m;
use g17::fw::variant::M5Layouts;
use std::{env, fs, path::Path};

const BASE: u64 = 0xffff_fc20_0000_0000;
const PRIVATE: u64 = BASE + 0x2_0000;
const REGION_C: u64 = BASE + 0x1a_0000;
const ROOTS: u64 = BASE + 0x1a_8000;
const REGION_A: u64 = BASE + 0x1b_8000;
const FWCTL: u64 = BASE + 0x1c_0000;
const QOS: u64 = BASE + 0x1c_8000;
const AON: u64 = BASE + 0x1d_0000;
const COMMON26_AON: u64 = BASE + 0xc07b_8000;
const KICK_SHARED: u64 = BASE + 0x1d_8000;
const BUNDLE: u64 = BASE + 0xc078_8000;
const COMPLETION_HIGH: u64 = BASE + 0xc080_0000;
const COMPLETION_LOW: u64 = 0x70_0184_8000;
const COMMON26_COMPLETION_HIGH: u64 = BASE + 0xc07e_8000;
const COMMON26_COMPLETION_LOW: u64 = 0x72_0184_8000;
const COMPLETION_STRIDE: u64 = 0x2_8000;
const PB: u64 = BASE + 0x15e_0000;
const UMA: u64 = BASE + 0x15e_8000;

fn dump_board(out_root: &Path, name: &str, board: &m::Board, active_cores: u32) {
    let dir = out_root.join(name);
    fs::create_dir_all(&dir).unwrap();

    let layouts = M5Layouts::V26B123;
    let common26 = board.graph.profile.is_common26();
    let graph = if common26 { board.graph } else { m::m5_graph(layouts) };
    let profile = graph.profile;
    let layout = profile.m5_layout().unwrap_or(&m::M5_LAYOUT_26A428);
    let private = graph.private;
    let shared = graph.shared;

    let mut cluster = vec![0u8; private.total];
    let mut bundle = vec![0u8; shared.total];
    let mut region_c = vec![0u8; 0x4000];
    let mut roots = vec![0u8; 0xc000];
    let mut aon = vec![0u8; 0x4000];

    let aon_va = if board.graph.aon_ptd {
        m::encode_common26_aon_ptd(board, &mut aon[..m::M5_AON_PTD_SIZE]).unwrap();
        if common26 { COMMON26_AON } else { AON }
    } else {
        0
    };

    if common26 {
        m::encode_common26_board_region_c(board, &mut region_c[..m::REGION_C_SIZE]).unwrap();
        m::encode_common26_private_cluster(profile, PRIVATE, FWCTL, &mut cluster[..private.total]).unwrap();
    } else {
        m::encode_m5_region_c(&mut region_c).unwrap();
        m::encode_m5_private_cluster_for_profile(profile, PRIVATE, FWCTL, &mut cluster[..private.total]).unwrap();
    }

    let (comp_low, comp_high) = if common26 {
        (COMMON26_COMPLETION_LOW, COMMON26_COMPLETION_HIGH)
    } else {
        (COMPLETION_LOW, COMPLETION_HIGH)
    };
    let mut completions = [m::G17PKsmCompletionAliases { low: 0, high: 0 }; m::M5_25G76_COMPLETION_QUEUE_COUNT];
    for (i, pair) in completions.iter_mut().enumerate() {
        pair.low = comp_low + i as u64 * COMPLETION_STRIDE;
        pair.high = comp_high + i as u64 * COMPLETION_STRIDE;
    }

    let windows_arr = board.register_windows();
    let windows = &windows_arr[..board.register_window_count()];
    let perf = m::M5PerfRows::of_board(board);
    m::encode_m5_hw_data(layout, board, &perf, completions, QOS, windows, &mut bundle[..m::M5_HW_DATA_SIZE]).unwrap();
    m::set_m5_kick_shared(layout, board, &mut bundle[..m::M5_HW_DATA_SIZE], KICK_SHARED).unwrap();
    m::set_m5_core_counts(layout, board, &mut bundle[..m::M5_HW_DATA_SIZE], active_cores).unwrap();

    let bindings = m::M5PolicyBindings {
        state: PRIVATE + private.policy_state as u64,
        aon_ptd: aon_va,
        boot_timestamp: 0,
    };
    if common26 {
        m::encode_common26_bundle_policy(board, bindings, &mut bundle).unwrap();
    } else {
        m::encode_m5_bundle_policy_for_layout(layout, bindings, &mut bundle).unwrap();
    }
    if let Some(defaults) = board.controller_defaults {
        defaults(&mut bundle).unwrap();
        let off = shared.policy + m::M5_POLICY_MAXIMUM_POWER;
        let maximum = u32::from_le_bytes(bundle[off..off + 4].try_into().unwrap());
        m::set_m5_region_maximum_power(&mut region_c, maximum).unwrap();
    }
    if !common26 {
        let policy = m::m5_policy(layouts);
        let policy_end = shared.policy + policy.size;
        m::relayout_m5_policy(policy, board, board.controller_defaults.is_some(), &mut bundle[shared.policy..policy_end]).unwrap();
    }
    if let Some(us) = board.idle_standby_us {
        m::set_m5_region_idle_standby(&mut region_c, us).unwrap();
    }
    m::set_m5_region_words(&mut region_c, board.region_c_words).unwrap();

    let addresses = m::SharedAddresses {
        region_a: REGION_A,
        region_c: REGION_C,
        hw_data_bundle: BUNDLE,
        hw_data_bundle_alloc: shared.total,
    };
    let views = m::PrimaryRegionViews {
        sentinel_high: BASE + 0xc07e_0000,
        alias_high: [PB, UMA],
    };
    for (index, role) in [m::InstanceRole::Primary, m::InstanceRole::Secondary].into_iter().enumerate() {
        let instance = m::InstanceAddresses {
            root: ROOTS + index as u64 * 0x8000,
            main_config: BUNDLE + shared.main_config[index] as u64,
            status_a: PRIVATE + private.roles[index].status_a as u64,
            status_b: if index == 0 { PRIVATE + private.status_b as u64 } else { 0 },
            secondary_extras: if index == 0 {
                [0; 2]
            } else {
                [PRIVATE + private.status_config as u64, PRIVATE + private.secondary_extra_1 as u64]
            },
        };
        let channels = m::derive_channel_table_for_profile(
            profile,
            role,
            PRIVATE + graph.state_grids[index] as u64,
            instance.status_a,
            instance.main_config,
            BUNDLE,
        );
        let moff = shared.main_config[index];
        m::encode_main_config_for_profile(
            profile,
            role,
            &addresses,
            &instance,
            &channels,
            if index == 0 { Some(&views) } else { None },
            &mut bundle[moff..moff + m::MAIN_CONFIG_SIZE],
        ).unwrap();
        let roff = index * 0x8000;
        m::encode_root_for_profile(
            profile,
            role,
            &addresses,
            &instance,
            &mut roots[roff..roff + m::M5_ROOT_SIZE],
        ).unwrap();
    }

    fs::write(dir.join("cluster.bin"), &cluster).unwrap();
    fs::write(dir.join("bundle.bin"), &bundle).unwrap();
    fs::write(dir.join("region_c.bin"), &region_c).unwrap();
    fs::write(dir.join("roots.bin"), &roots).unwrap();
    fs::write(dir.join("aon.bin"), &aon).unwrap();

    let mut wtxt = String::new();
    for (index, w) in windows.iter().enumerate() {
        let spec = board.register_window_spec(index).unwrap();
        let phys: Vec<String> = spec.instances.iter().map(|p| format!("{p:x}")).collect();
        wtxt += &format!(
            "{index} slot={} count={} va=0x{:x} size=0x{:x} flag=0x{:x} instances=[{}]\n",
            w.slot, w.count, w.device_va, w.size, w.flag, phys.join(", ")
        );
    }
    fs::write(dir.join("windows.txt"), &wtxt).unwrap();

    let views_low = profile.region_view_low_addrs();
    let meta = format!(
        "common26={}\naon_ptd={}\nprivate_size=0x{:x}\nshared_size=0x{:x}\nstatus_a_0=0x{:x}\nstatus_a_1=0x{:x}\nstate_grid_0=0x{:x}\nstate_grid_1=0x{:x}\ncontrol_ring_0=0x{:x}\ncontrol_ring_1=0x{:x}\nwork_ring_8=0x{:x}\npower_assert_tally=0x{:x}\nview_low_0=0x{:x}\nview_low_1=0x{:x}\ncomp_high=0x{:x}\ncomp_low=0x{:x}\naon_va=0x{:x}\n",
        u32::from(common26),
        u32::from(board.graph.aon_ptd),
        private.total,
        shared.total,
        private.roles[0].status_a,
        private.roles[1].status_a,
        graph.state_grids[0],
        graph.state_grids[1],
        shared.control_ring[0],
        shared.control_ring[1],
        graph.work_ring_offsets[8],
        graph.power_assert_tally,
        views_low[0],
        views_low[1],
        comp_high,
        comp_low,
        aon_va,
    );
    fs::write(dir.join("meta.txt"), &meta).unwrap();
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let out = Path::new(&args[1]);
    dump_board(out, "j813", &m::J813_26B123, 10);
    dump_board(out, "j700", &m::J700_26B123, 6);
    dump_board(out, "j704", &m::J704_26B123, 10);
    dump_board(out, "j714", &m::J714, 20);
    dump_board(out, "j716c", &m::J716C, 40);
    dump_board(out, "j775d", &m::J775D, 80);
}
'''

WINDOW = re.compile(
    r'^(\d+) slot=\d+ count=(\d+) va=(0x[0-9a-f]+) size=(0x[0-9a-f]+) '
    r'flag=0x[0-9a-f]+ instances=\[([0-9a-f, ]+)\]$'
)


def up(v):
    return (v + PAGE - 1) & ~(PAGE - 1)


def parse_meta(path):
    meta = {}
    for line in path.read_text().splitlines():
        k, v = line.split('=', 1)
        meta[k] = int(v, 0)
    return meta


def parse_windows(path):
    out = []
    for line in path.read_text().splitlines():
        m = WINDOW.match(line.strip())
        assert m, line
        count, va, size = int(m[2]), int(m[3], 16), int(m[4], 16)
        phys = [int(x, 16) for x in m[5].split(',')]
        assert len(phys) == count
        stride = up(size)
        for i, pa in enumerate(phys):
            off = pa & (PAGE - 1)
            start = va - off + i * stride
            out.append((start, pa - off, up(off + size) // PAGE))
    merged = []
    for va, pa, pages in out:
        if merged and merged[-1][0] + merged[-1][2] * PAGE == va and merged[-1][1] + merged[-1][2] * PAGE == pa:
            merged[-1] = (merged[-1][0], merged[-1][1], merged[-1][2] + pages)
        else:
            merged.append((va, pa, pages))
    # Split any MMIO run exceeding MAX_MAP_PAGES so agxw_g17_graph_bind stays
    # within the fixed ARM64 kernel stack scratch budget.
    chunked = []
    for va, pa, pages in merged:
        rem = pages
        cva, cpa = va, pa
        while rem > 0:
            take = min(rem, MAX_MAP_PAGES)
            chunked.append((cva, cpa, take))
            cva += take * PAGE
            cpa += take * PAGE
            rem -= take
    return chunked


def emit_board(prefix, directory):
    root = pathlib.Path(directory)
    meta = parse_meta(root / 'meta.txt')
    common26 = meta['common26'] != 0
    has_aon = meta['aon_ptd'] != 0
    priv_sz = meta['private_size']
    sh_sz = meta['shared_size']
    comp_high = meta['comp_high']
    comp_low = meta['comp_low']
    aon_va = meta['aon_va']
    assert priv_sz <= MAX_MAP_PAGES * PAGE, f'{prefix}: priv_sz {hex(priv_sz)} exceeds MAX_MAP_PAGES'
    assert sh_sz <= MAX_MAP_PAGES * PAGE, f'{prefix}: sh_sz {hex(sh_sz)} exceeds MAX_MAP_PAGES'

    # Keep the 18-slot AGXW_G17_* object enum invariant across all boards;
    # absent objects (AON on J700, FW_LOG on M5_GRAPH) have size 0 and are skipped.
    objects = [
        ('PRIMARY_INITDATA', BASE + 0x1a8000, 0x8000, 0, 'roots', 0x0),
        ('SECONDARY_INITDATA', BASE + 0x1b0000, 0x4000, 0, 'roots', 0x8000),
        ('PRIVATE', BASE + 0x20000, priv_sz, 1, 'cluster', 0),
        ('BUNDLE', BASE + 0xc0788000, sh_sz, 2, 'bundle', 0),
        ('REGION_A', BASE + 0x1b8000, 0x4000, 0, None, 0),
        ('REGION_C', BASE + 0x1a0000, 0x4000, 0, 'region_c', 0),
        ('FWCTL', BASE + 0x1c0000, 0x4000, 1, None, 0),
        ('PB', BASE + 0x15e0000, 0x4000, 1, None, 0),
        ('UMA', BASE + 0x15e8000, 0x4000, 1, None, 0),
        ('QOS', BASE + 0x1c8000, 0x4000, 1, None, 0),
        ('AON', aon_va, 0x4000 if has_aon else 0, 2, 'aon' if has_aon else None, 0),
    ] + [
        (f'COMPLETION_{k}', comp_high + k * 0x28000, 0x20000, 1, None, 0)
        for k in range(4)
    ] + [
        ('KICK_SHARED', BASE + 0x1d8000, 0x4000, 6, None, 0),
        ('FW_LOG_GFX', BASE + 0xc0898000 if common26 else 0, 0x8000 if common26 else 0, 2, None, 0),
        ('FW_LOG_GFX1', BASE + 0xc0888000 if common26 else 0, 0x8000 if common26 else 0, 2, None, 0),
    ]
    aliases = [
        (7, meta['view_low_0']),
        (8, meta['view_low_1']),
    ] + [(11 + k, comp_low + k * 0x28000) for k in range(4)]

    src = {n: (root / f'{n}.bin').read_bytes() for n in ('roots', 'cluster', 'bundle', 'region_c', 'aon')}
    out = [f'/* {prefix}: private=0x{priv_sz:x} shared=0x{sh_sz:x} '
           f'status_a=[0x{meta["status_a_0"]:x}, 0x{meta["status_a_1"]:x}] '
           f'grids=[0x{meta["state_grid_0"]:x}, 0x{meta["state_grid_1"]:x}] '
           f'ctrl_ring=[0x{meta["control_ring_0"]:x}, 0x{meta["control_ring_1"]:x}] '
           f'work8=0x{meta["work_ring_8"]:x} tally=0x{meta["power_assert_tally"]:x} */']
    out.append(f'static const struct agxw_g17_object_info {prefix}_objects[] = {{')
    for n, va, size, c, _, _ in objects:
        out.append(f'    {{UINT64_C(0x{va:x}), 0x{size:x}u, {c}u}}, /* {n} */')
    out.append('};')
    out.append(f'static const struct g17_word_run {prefix}_words[] = {{')
    for i, (n, va, size, c, s, off) in enumerate(objects):
        if s is None or size == 0:
            continue
        data = src[s][off:off + size]
        data = data + bytes(size - len(data))
        words = struct.unpack('<' + str(size // 4) + 'I', data)
        k = 0
        while k < len(words):
            if not words[k]:
                k += 1
                continue
            end = k + 1
            while end < len(words) and words[end] == words[k]:
                end += 1
            out.append(f'    {{{i}u, 0x{k * 4:x}u, {end - k}u, UINT32_C(0x{words[k]:08x})}},')
            k = end
    out.append('};')
    out.append(f'static const struct g17_mapping {prefix}_mappings[] = {{')
    spans = []
    for i, (n, va, size, c, _, _) in enumerate(objects):
        if size == 0:
            continue
        out.append(f'    {{UINT64_C(0x{va:x}), 0, {i}u, {size // PAGE}u, {c}u}},')
        spans.append((va, size // PAGE))
    for i, va in aliases:
        out.append(f'    {{UINT64_C(0x{va:x}), 0, {i}u, {objects[i][2] // PAGE}u, 3u}},')
        spans.append((va, objects[i][2] // PAGE))
    for va, pa, pages in parse_windows(root / 'windows.txt'):
        out.append(f'    {{UINT64_C(0x{va:x}), UINT64_C(0x{pa:x}), UINT32_MAX, {pages}u, 5u}},')
        spans.append((va, pages))
    spans.sort()
    for (a, n), (b, _) in zip(spans, spans[1:]):
        assert a + n * PAGE <= b, f'{prefix}: overlap at {hex(a)} + {n} pages vs {hex(b)}'
    assert all(not (a <= SENTINEL < a + n * PAGE) for a, n in spans), f'{prefix}: sentinel overlap'
    out.append('};')
    return '\n'.join(out), meta


def main():
    p = argparse.ArgumentParser()
    p.add_argument('linux_initdata_rs', help='Path to Linux drivers/gpu/drm/asahi/g17/fw/m5/initdata.rs')
    p.add_argument('output', help='Path to output header agxw_agx3_generated_boards.h')
    p.add_argument('--rustc', default='rustc')
    a = p.parse_args()

    initdata_src = pathlib.Path(a.linux_initdata_rs).read_text()
    # Exclude kernel kunit_tests modules at the end of initdata.rs (requires Linux kernel crate).
    cut = initdata_src.find('#[kernel::macros::kunit_tests')
    if cut != -1:
        initdata_src = initdata_src[:cut]
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = pathlib.Path(tmp)
        initdata_copy = tmp_path / 'initdata_public.rs'
        initdata_copy.write_text(initdata_src)
        rs_path = tmp_path / 'driver.rs'
        bin_path = tmp_path / 'driver'
        out_dir = tmp_path / 'out'
        rs_path.write_text(RUST_DRIVER.replace('__INITDATA_RS__', str(initdata_copy)))
        subprocess.run([a.rustc, '--edition=2021', '-O', str(rs_path), '-o', str(bin_path)], check=True)
        subprocess.run([str(bin_path), str(out_dir)], check=True)

        lines = [
            '/* SPDX-License-Identifier: MIT */',
            '/* Generated public initialization DATA, not firmware machine code.',
            ' * Linux drivers/gpu/drm/asahi/g17/fw/m5/initdata.rs (GPL-2.0-only OR MIT,',
            ' * MIT option) for 26B123 (macOS 27.2): J700 (T8140 G17P), J704 (T8142 M5 MBP),',
            ' * J714 (T6050 M5 Pro G17S), J716C (T6050 M5 Max G17C), J775D (T6050 M5 Ultra G17D).',
            ' * Reproduce with integration/agx-wddm-g17/generate_boards.py. Do not edit. */',
            '',
        ]
        # Print J813 meta to stdout for verification, emit the 5 new boards into header.
        j813_meta = parse_meta(out_dir / 'j813' / 'meta.txt')
        print('J813 sanity:', {k: hex(v) for k, v in j813_meta.items()})
        for name, prefix in [
            ('j700', 'g17_j700'),
            ('j704', 'g17_j704'),
            ('j714', 'g17_j714'),
            ('j716c', 'g17_j716c'),
            ('j775d', 'g17_j775d'),
        ]:
            block, meta = emit_board(prefix, out_dir / name)
            print(f'{name}:', {k: hex(v) for k, v in meta.items()})
            lines.append(block)
            lines.append('')
        pathlib.Path(a.output).write_text('\n'.join(lines))
        print(f'Wrote {a.output} ({len(lines)} lines)')


if __name__ == '__main__':
    main()
