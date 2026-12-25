#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate Glass/drivers/AppleAgxWddm/core/agxw_g18_generated.h from the
unchanged upstream Linux G18G initdata Rust encoder (26A428 & 26B123).

Public initialization DATA only, never firmware machine code.
"""
import argparse, pathlib, re, shutil, struct, subprocess, tempfile

K = 0xfffffc2000000000
PAGE = 0x4000
SENTINEL = K + 0xc07e0000

# (name, va, size, class):
# class: 0=FW_SHARED_RO, 1=FW_SHARED_RW, 2=FW_PRIV_RW, 3=GPU_SHARED_RW (low alias),
#        4=FW_MMIO_RO, 5=FW_MMIO_RW
OBJECTS = [
    ("PRIMARY_INITDATA",   K + 0x1a8000,   0x4000,   0),
    ("SECONDARY_INITDATA", K + 0x1b0000,   0x4000,   0),
    ("PRIVATE",            K + 0x20000,    0x178000, 1),
    ("SHARED",             K + 0xc0788000, 0x28000,  2),
    ("REGION_A",           K + 0x1b8000,   0x4000,   0),
    ("REGION_C",           K + 0x1a0000,   0x4000,   0),
    ("FWCTL",              K + 0x1c0000,   0x4000,   1),
    ("PB",                 K + 0x15e0000,  0x4000,   1),
    ("UMA",                K + 0x15e8000,  0x8000,   1),
    ("QOS",                K + 0x1680000,  0x4000,   1),
    ("AON",                K + 0x1684000,  0x4000,   2),
    ("COMPLETION_0",       K + 0xc07e8000, 0x20000,  2),
    ("COMPLETION_1",       K + 0xc0810000, 0x20000,  2),
    ("COMPLETION_2",       K + 0xc0838000, 0x20000,  2),
    ("COMPLETION_3",       K + 0xc0860000, 0x20000,  2),
]

ALIASES = [
    (7,  0x7001838000),  # PB low alias (0x4000)
    (8,  0x7001840000),  # UMA low alias (0x8000 — 2 pages on G18G)
    (11, 0x7001848000),  # COMPLETION_0
    (12, 0x7001870000),  # COMPLETION_1
    (13, 0x7001898000),  # COMPLETION_2
    (14, 0x70018c0000),  # COMPLETION_3
]

WIN_RE = re.compile(r"^slot=(\d+) phys=0x([0-9a-f]+) va=0x([0-9a-f]+) span=0x([0-9a-f]+) flag=(\d+)$")


def pack_word_runs(profile_dir: pathlib.Path):
    runs = []
    for i, (name, va, size, cls) in enumerate(OBJECTS):
        data = (profile_dir / f"obj_{i}.bin").read_bytes()
        assert len(data) == size, (name, len(data), size)
        words = struct.unpack("<" + str(size // 4) + "I", data)
        k = 0
        while k < len(words):
            if words[k] == 0:
                k += 1
                continue
            end = k + 1
            while end < len(words) and words[end] == words[k]:
                end += 1
            runs.append((i, k * 4, end - k, words[k]))
            k = end
    return runs


def parse_windows(profile_dir: pathlib.Path):
    wins = []
    for line in (profile_dir / "windows.txt").read_text().splitlines():
        m = WIN_RE.match(line.strip())
        assert m, line
        slot, phys, va, span, flag = int(m[1]), int(m[2], 16), int(m[3], 16), int(m[4], 16), int(m[5])
        assert phys % PAGE == 0 and va % PAGE == 0 and span % PAGE == 0
        assert flag in (0, 2), (slot, flag)
        cls = 4 if flag == 0 else 5
        wins.append((slot, va, phys, span // PAGE, cls))
    return wins


def parse_layout(profile_dir: pathlib.Path):
    kv = {}
    for line in (profile_dir / "layout.txt").read_text().splitlines():
        k, v = line.strip().split("=", 1)
        kv[k] = int(v, 16)
    return kv


def render_header(work_dir: pathlib.Path, linux_commit: str) -> str:
    runs_26a = pack_word_runs(work_dir / "26a428")
    runs_26b = pack_word_runs(work_dir / "26b123")
    lay_26a = parse_layout(work_dir / "26a428")
    lay_26b = parse_layout(work_dir / "26b123")
    wins = parse_windows(work_dir / "26b123")
    assert wins == parse_windows(work_dir / "26a428")

    # Verify non-overlapping mappings and unmapped sentinel.
    spans = []
    for i, (name, va, size, cls) in enumerate(OBJECTS):
        spans.append((va, size // PAGE, name))
    for i, va in ALIASES:
        spans.append((va, OBJECTS[i][2] // PAGE, f"ALIAS_{OBJECTS[i][0]}"))
    for slot, va, phys, pages, cls in wins:
        spans.append((va, pages, f"MMIO_SLOT_{slot}"))
    spans.sort()
    for (a, na, name_a), (b, nb, name_b) in zip(spans, spans[1:]):
        assert a + na * PAGE <= b, f"overlap {name_a} {hex(a)}+{hex(na*PAGE)} vs {name_b} {hex(b)}"
    assert all(not (a <= SENTINEL < a + n * PAGE) for a, n, _ in spans)

    lines = [
        "/* SPDX-License-Identifier: MIT */",
        "/* Generated public initialization DATA for T8152 / G18G (26A428 & 26B123),",
        f" * from aurora-silicon/linux ({linux_commit}) drivers/gpu/drm/asahi/g18/fw/initdata.rs",
        " * (GPL-2.0-only OR MIT, MIT option). No firmware machine code.",
        " * Reproduce with integration/agx-wddm-g18/generate_g18.py. Do not edit. */",
        "#ifndef AGXW_G18_GENERATED_H",
        "#define AGXW_G18_GENERATED_H",
        "",
        "#include <stdint.h>",
        "",
        "#define AGXW_G18_OBJECT_COUNT 15u",
        "#define AGXW_G18_OBJ_PRIMARY_ROOT 0u",
        "#define AGXW_G18_OBJ_SECONDARY_ROOT 1u",
        "#define AGXW_G18_OBJ_PRIVATE 2u",
        "#define AGXW_G18_OBJ_SHARED 3u",
        "#define AGXW_G18_OBJ_REGION_A 4u",
        "#define AGXW_G18_OBJ_REGION_C 5u",
        "#define AGXW_G18_OBJ_FWCTL 6u",
        "#define AGXW_G18_OBJ_PB 7u",
        "#define AGXW_G18_OBJ_UMA 8u",
        "#define AGXW_G18_OBJ_QOS 9u",
        "#define AGXW_G18_OBJ_AON 10u",
        "#define AGXW_G18_OBJ_COMPLETION_0 11u",
        "",
        "struct agxw_g18_object_desc {",
        "    uint64_t va;",
        "    uint32_t size;",
        "    uint32_t mem_class;",
        "};",
        "",
        "struct agxw_g18_word_run {",
        "    uint32_t object;",
        "    uint32_t offset;",
        "    uint32_t count;",
        "    uint32_t value;",
        "};",
        "",
        "struct agxw_g18_mapping_desc {",
        "    uint64_t va;",
        "    uint64_t phys;",
        "    uint32_t object;",
        "    uint32_t pages;",
        "    uint32_t mem_class;",
        "    uint32_t reserved;",
        "};",
        "",
        "struct agxw_g18_profile_layout {",
        "    uint64_t version_word;",
        "    uint32_t shared_control[2];",
        "    uint32_t shared_work_cl2;",
        "    uint32_t shared_block_68;",
        "    uint32_t shared_block_800;",
        "    uint32_t shared_boot_ts;",
        "    uint32_t priv_status_b;",
        "    uint32_t priv_status_a[2];",
        "    uint32_t priv_grid[2];",
        "    uint32_t grid_control;",
        "    uint32_t grid_cl2;",
        "    uint32_t report_cursor[2];",
        "    uint32_t report_ring[2];",
        "    uint32_t stats_cursor;",
        "    uint32_t stats_ring;",
        "};",
        "",
        "static const struct agxw_g18_profile_layout g18_layout_26a428 = {",
        f"    UINT64_C(0x{lay_26a['version_word']:x}),",
        f"    {{0x{lay_26a['shared_control_0']:x}u, 0x{lay_26a['shared_control_1']:x}u}},",
        f"    0x{lay_26a['shared_work_cl2']:x}u,",
        f"    0x{lay_26a['shared_block_68']:x}u,",
        f"    0x{lay_26a['shared_block_800']:x}u,",
        f"    0x{lay_26a['shared_boot_ts']:x}u,",
        f"    0x{lay_26a['priv_status_b']:x}u,",
        f"    {{0x{lay_26a['priv_status_a_0']:x}u, 0x{lay_26a['priv_status_a_1']:x}u}},",
        f"    {{0x{lay_26a['priv_grid_0']:x}u, 0x{lay_26a['priv_grid_1']:x}u}},",
        f"    0x{lay_26a['grid_control']:x}u,",
        f"    0x{lay_26a['grid_cl2']:x}u,",
        f"    {{0x{lay_26a['report_cursor_0']:x}u, 0x{lay_26a['report_cursor_1']:x}u}},",
        f"    {{0x{lay_26a['report_ring_0']:x}u, 0x{lay_26a['report_ring_1']:x}u}},",
        f"    0x{lay_26a['stats_cursor']:x}u,",
        f"    0x{lay_26a['stats_ring']:x}u,",
        "};",
        "",
        "static const struct agxw_g18_profile_layout g18_layout_26b123 = {",
        f"    UINT64_C(0x{lay_26b['version_word']:x}),",
        f"    {{0x{lay_26b['shared_control_0']:x}u, 0x{lay_26b['shared_control_1']:x}u}},",
        f"    0x{lay_26b['shared_work_cl2']:x}u,",
        f"    0x{lay_26b['shared_block_68']:x}u,",
        f"    0x{lay_26b['shared_block_800']:x}u,",
        f"    0x{lay_26b['shared_boot_ts']:x}u,",
        f"    0x{lay_26b['priv_status_b']:x}u,",
        f"    {{0x{lay_26b['priv_status_a_0']:x}u, 0x{lay_26b['priv_status_a_1']:x}u}},",
        f"    {{0x{lay_26b['priv_grid_0']:x}u, 0x{lay_26b['priv_grid_1']:x}u}},",
        f"    0x{lay_26b['grid_control']:x}u,",
        f"    0x{lay_26b['grid_cl2']:x}u,",
        f"    {{0x{lay_26b['report_cursor_0']:x}u, 0x{lay_26b['report_cursor_1']:x}u}},",
        f"    {{0x{lay_26b['report_ring_0']:x}u, 0x{lay_26b['report_ring_1']:x}u}},",
        f"    0x{lay_26b['stats_cursor']:x}u,",
        f"    0x{lay_26b['stats_ring']:x}u,",
        "};",
        "",
        "static const struct agxw_g18_object_desc g18_objects[AGXW_G18_OBJECT_COUNT] = {",
    ]
    for name, va, size, cls in OBJECTS:
        lines.append(f"    {{UINT64_C(0x{va:x}), 0x{size:x}u, {cls}u}}, /* {name} */")
    lines += [
        "};",
        "",
        "static const struct agxw_g18_mapping_desc g18_mappings[] = {",
    ]
    for i, (name, va, size, cls) in enumerate(OBJECTS):
        lines.append(f"    {{UINT64_C(0x{va:x}), UINT64_C(0), {i}u, {size // PAGE}u, {cls}u, 0u}}, /* {name} */")
    for i, va in ALIASES:
        lines.append(f"    {{UINT64_C(0x{va:x}), UINT64_C(0), {i}u, {OBJECTS[i][2] // PAGE}u, 3u, 0u}}, /* ALIAS {OBJECTS[i][0]} */")
    for slot, va, phys, pages, cls in wins:
        lines.append(f"    {{UINT64_C(0x{va:x}), UINT64_C(0x{phys:x}), UINT32_MAX, {pages}u, {cls}u, {slot}u}}, /* MMIO slot {slot} */")
    lines += [
        "};",
        "",
        "static const struct agxw_g18_word_run g18_26a428_words[] = {",
    ]
    for obj, off, cnt, val in runs_26a:
        lines.append(f"    {{{obj}u, 0x{off:x}u, {cnt}u, UINT32_C(0x{val:08x})}},")
    lines += [
        "};",
        "",
        "static const struct agxw_g18_word_run g18_26b123_words[] = {",
    ]
    for obj, off, cnt, val in runs_26b:
        lines.append(f"    {{{obj}u, 0x{off:x}u, {cnt}u, UINT32_C(0x{val:08x})}},")
    lines += [
        "};",
        "",
        "#endif",
        "",
    ]
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--linux-initdata", required=True, help="Path to drivers/gpu/drm/asahi/g18/fw/initdata.rs")
    ap.add_argument("--linux-commit", default="b9286da0")
    ap.add_argument("--output", required=True)
    args = ap.parse_args()

    here = pathlib.Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as td:
        td_path = pathlib.Path(td)
        shutil.copy(here / "reference.rs", td_path / "reference.rs")
        (td_path / "g18" / "fw").mkdir(parents=True, exist_ok=True)
        shutil.copy(args.linux_initdata, td_path / "g18" / "fw" / "public_g18_initdata.rs")
        bin_path = td_path / "ref_gen"
        subprocess.run(
            ["rustc", "--edition=2021", "-O", str(td_path / "reference.rs"), "-o", str(bin_path)],
            check=True,
        )
        out_dir = td_path / "out"
        subprocess.run([str(bin_path), str(out_dir), "0"], check=True)
        header = render_header(out_dir, args.linux_commit)
        pathlib.Path(args.output).write_text(header)
        print(f"wrote {args.output} ({len(header)} bytes)")


if __name__ == "__main__":
    main()
