#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Encode the common26 (GPU firmware 26B123) G17 object graph as sparse words.

Input is the output directory of the Linux m5 initdata encoder run for
J813_26B123 (cluster.bin, region_c.bin, roots.bin, aon.bin, bundle.bin and
windows.txt). Public initialization DATA only, never firmware machine code.
"""
import argparse, pathlib, re, struct

BASE = 0xfffffc2000000000
PAGE = 0x4000
LOWER_VIEW = 0x7201838000
LOWER_COMPLETION = 0x7201848000
STRIDE = 0x28000
SENTINEL = BASE + 0xc07e0000

# (name, va, size, class, source, source offset); class 6 is GPU+firmware shared.
OBJECTS = [
    ('PRIMARY_INITDATA', BASE + 0x1a8000, 0x8000, 0, 'roots', 0x0),
    ('SECONDARY_INITDATA', BASE + 0x1b0000, 0x4000, 0, 'roots', 0x8000),
    ('PRIVATE', BASE + 0x20000, 0x178000, 1, 'cluster', 0),
    ('BUNDLE', BASE + 0xc0788000, 0x28000, 2, 'bundle', 0),
    ('REGION_A', BASE + 0x1b8000, 0x4000, 0, None, 0),
    ('REGION_C', BASE + 0x1a0000, 0x4000, 0, 'region_c', 0),
    ('FWCTL', BASE + 0x1c0000, 0x4000, 1, None, 0),
    ('PB', BASE + 0x15e0000, 0x4000, 1, None, 0),
    ('UMA', BASE + 0x15e8000, 0x4000, 1, None, 0),
    ('QOS', BASE + 0x1c8000, 0x4000, 1, None, 0),
    ('AON', BASE + 0xc07b8000, 0x4000, 2, 'aon', 0),
] + [(f'COMPLETION_{k}', BASE + 0xc07e8000 + k * STRIDE, 0x20000, 1, None, 0) for k in range(4)] + [
    ('KICK_SHARED', BASE + 0x1d8000, 0x4000, 6, None, 0),
    ('FW_LOG_GFX', BASE + 0xc0898000, 0x8000, 2, None, 0),
    ('FW_LOG_GFX1', BASE + 0xc0888000, 0x8000, 2, None, 0),
]
ALIASES = [(7, LOWER_VIEW), (8, LOWER_VIEW + 0x8000)] + [(11 + k, LOWER_COMPLETION + k * STRIDE) for k in range(4)]
WINDOW = re.compile(r'^(\d+) slot=\d+ count=(\d+) va=(0x[0-9a-f]+) size=(0x[0-9a-f]+) flag=0x[0-9a-f]+ instances=\[([0-9a-f, ]+)\]$')


def up(v):
    return (v + PAGE - 1) & ~(PAGE - 1)


def windows(root):
    out = []
    for line in (root / 'windows.txt').read_text().splitlines():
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
    # Contiguous instances (one VA run onto one physical run) merge into one mapping.
    merged = []
    for va, pa, pages in out:
        if merged and merged[-1][0] + merged[-1][2] * PAGE == va and merged[-1][1] + merged[-1][2] * PAGE == pa:
            merged[-1] = (merged[-1][0], merged[-1][1], merged[-1][2] + pages)
        else:
            merged.append((va, pa, pages))
    return merged


def render(directory):
    root = pathlib.Path(directory)
    src = {n: (root / f'{n}.bin').read_bytes() for n in ('roots', 'cluster', 'bundle', 'region_c', 'aon')}
    assert len(src['roots']) == 0xc000 and len(src['cluster']) == 0x178000 and len(src['bundle']) == 0x28000
    out = ['/* SPDX-License-Identifier: MIT */',
           '/* Generated public initialization DATA, not firmware machine code.',
           ' * Linux n1neon a49602ec49c2, g17/initdata/m5.rs encode_m5 for J813_26B123',
           ' * (GPL-2.0-only OR MIT, MIT option), run with this machine\'s GPU operating points.',
           ' * Reproduce with integration/agx-wddm-g17/generate_common26.py. Do not edit. */',
           'static const struct agxw_g17_object_info g17c_objects[] = {']
    out += [f'    {{UINT64_C(0x{va:x}), 0x{size:x}u, {c}u}}, /* {n} */' for n, va, size, c, _, _ in OBJECTS]
    out += ['};', 'static const struct g17_word_run g17c_words[] = {']
    for i, (n, va, size, c, s, off) in enumerate(OBJECTS):
        if s is None:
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
    out += ['};', 'static const struct g17_mapping g17c_mappings[] = {']
    spans = []
    for i, (n, va, size, c, _, _) in enumerate(OBJECTS):
        out.append(f'    {{UINT64_C(0x{va:x}), 0, {i}u, {size // PAGE}u, {c}u}},')
        spans.append((va, size // PAGE))
    for i, va in ALIASES:
        out.append(f'    {{UINT64_C(0x{va:x}), 0, {i}u, {OBJECTS[i][2] // PAGE}u, 3u}},')
        spans.append((va, OBJECTS[i][2] // PAGE))
    for va, pa, pages in windows(root):
        out.append(f'    {{UINT64_C(0x{va:x}), UINT64_C(0x{pa:x}), UINT32_MAX, {pages}u, 5u}},')
        spans.append((va, pages))
    spans.sort()
    for (a, n), (b, _) in zip(spans, spans[1:]):
        assert a + n * PAGE <= b, hex(a)
    assert all(not (a <= SENTINEL < a + n * PAGE) for a, n in spans)
    out += ['};', '']
    return '\n'.join(out)


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('reference')
    p.add_argument('output')
    a = p.parse_args()
    pathlib.Path(a.output).write_text(render(a.reference))
