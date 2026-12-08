#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read-only survey of the M4's audio path as aura's proxy finds it (step 0 of AUDIO-PLAN.md).

    AURADEVICE=/dev/cu.usbmodemXXXX python3 aop_survey.py --proxyclient PATH/TO/aura/proxyclient [--out FILE]

On T8132 the AOP (Always-On Processor) owns the audio fabric: its power domains are the AOP's (no_ps in the
AP's PMGR), the serializers are its firmware's, and the ADMAC answers only with the fabric powered. This tool
starts nothing and writes nothing. It reads:
- the AOP-managed power states (the second PMGR window, always readable);
- the AOP coprocessor's run/status and mailbox control registers (never the mailbox data, which pops it);
- dart-aop's parameters, enabled streams and each enabled stream's TCR/TTBR;
- admac-base-ns's enable and interrupt-state registers, only if AUDIO_BASE_NS_A is fully on;
- the ADT facts the handoff needs (AOP segments, iop-audio-controller children, codec and amp nodes).
"""
import argparse
import os
import struct
import sys


AUDIO_PS = ["AUDIO_A", "AUDIO_FR", "AUDIO_P", "AUDIO_BASE_S_A", "AUDIO_BASE_NS_A", "AUDIO_LEAP_A", "AUDIO_LEAP_C",
            "AUDIO_LEAP_NS_A", "AUDIO_LEAP_MCA", "AUDIO_SENSE_PDMC", "AUDIO_MCA0_M", "AUDIO_MCA1_M", "AUDIO_MCA2_M",
            "AUDIO_MCA3_M", "AUDIO_MCA4_M", "AUDIO_MCA5_M", "I2C1", "I2C3", "SIO"]
PS_ON = 0xF


def text(v):
    return bytes(v).split(b"\0")[0].decode("latin-1") if isinstance(v, (bytes, bytearray)) else str(v)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", default="aop-survey.txt")
    ap.add_argument("--proxyclient", default=os.environ.get("AURA_PROXYCLIENT",
                    os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "aura", "proxyclient")),
                    help="aura's proxyclient folder (or set AURA_PROXYCLIENT)")
    args = ap.parse_args()
    sys.path.insert(0, os.path.abspath(args.proxyclient))
    from aura.setup import p, u  # noqa: E402
    adt = u.adt
    out = []
    say = out.append

    chosen = adt["/chosen"]
    say(f"chip {chosen.chip_id:#x} board {chosen.board_id:#x} model {text(adt._properties.get('model', b'?'))}")

    # 1. power states of the AOP-managed audio devices (and the AP-managed I2C/SIO ones)
    pm = adt[adt._pmgr_path]
    byname = {d.name: d for d in pm.devices}
    say("\npower states (ACTUAL/DESIRED, 0xf = on):")
    states = {}
    for name in AUDIO_PS:
        d = byname.get(name)
        if d is None:
            say(f"  {name:18s} not in this PMGR")
            continue
        addr = adt.pmgr_dev_get_addr(d)
        if d.flags.no_ps and d.psreg == 0 and d.psidx == 0:
            say(f"  {name:18s} no state register")
            continue
        v = p.read32(addr)
        states[name] = (v >> 4) & 0xF
        say(f"  {name:18s} {addr:#x} = {v:#010x}: actual {(v >> 4) & 0xF:#x}, desired {v & 0xF:#x}"
            f"{' (reset)' if v >> 31 else ''}")

    # 2. the AOP coprocessor
    aop = adt["/arm-io/aop"]
    base = aop.get_reg(0)[0]
    ctl, st = p.read32(base + 0x44), p.read32(base + 0x48)
    ibox, obox = p.read32(base + 0x8110), p.read32(base + 0x8114)
    say(f"\nAOP @ {base:#x}: CPU_CONTROL {ctl:#x} ({'RUN' if ctl & 0x10 else 'halted'}), CPU_STATUS {st:#x} "
        f"({'running' if st & 1 else ''}{' stopped' if st & 2 else ''}{' idle' if st & 0x20 else ''})")
    say(f"  inbox ctrl {ibox:#x} (fifo {(ibox >> 20) & 0xF}, empty {(ibox >> 17) & 1}, enabled {ibox & 1}); "
        f"outbox ctrl {obox:#x} (fifo {(obox >> 20) & 0xF}, empty {(obox >> 17) & 1}, enabled {obox & 1})")
    for k in ("firmware-name", "segment-names", "role"):
        if k in aop._properties:
            say(f"  {k}: {text(aop._properties[k])}")
    seg = aop._properties.get("segment-ranges")
    if isinstance(seg, (bytes, bytearray)) and len(seg) % 32 == 0:
        for i in range(len(seg) // 32):
            phys, iova, remap, size = struct.unpack_from("<QQQQ", seg, i * 32)
            say(f"  segment {i}: phys {phys:#x} iova {iova:#x} remap {remap:#x} size {size:#x}")

    # 3. dart-aop
    dart = adt["/arm-io/dart-aop"]
    dbase = dart.get_reg(0)[0]
    params = [p.read32(dbase + o) for o in (0, 4, 8, 0xC)]
    enabled = 0
    for i in range(8):
        enabled |= p.read32(dbase + 0xC00 + 4 * i) << (32 * i)
    say(f"\ndart-aop @ {dbase:#x}: params {' '.join(f'{x:#x}' for x in params)}, error {p.read32(dbase + 0x100):#x}")
    say(f"  enabled streams: {[s for s in range(256) if enabled >> s & 1]}")
    for s in range(256):
        if enabled >> s & 1:
            tcr, ttbr = p.read32(dbase + 0x1000 + 4 * s), p.read32(dbase + 0x1400 + 4 * s)
            say(f"  stream {s:3d}: TCR {tcr:#x} TTBR {ttbr:#x} (table at {(ttbr & ~1 & 0xFFFFFFF) << 14:#x}"
                f"{', valid' if ttbr & 1 else ''})")

    # 4. admac-base-ns, only with its fabric fully powered
    adm = adt["/arm-io/admac-base-ns"]
    abase = adm.get_reg(0)[0]
    if states.get("AUDIO_BASE_NS_A") == PS_ON:
        say(f"\nadmac-base-ns @ {abase:#x}: TX_EN {p.read32(abase):#x} RX_EN {p.read32(abase + 8):#x} "
            f"UNK_CTL {p.read32(abase + 0x10):#x} TX_INTSTATE {[hex(p.read32(abase + 0x30 + 4 * i)) for i in range(4)]}")
    else:
        say(f"\nadmac-base-ns @ {abase:#x}: not read (AUDIO_BASE_NS_A is not on)")

    # 5. ADT facts for the handoff
    say("\nADT:")
    try:
        ctl_node = adt["/arm-io/iop-audio-controller"]
        say(f"  iop-audio-controller children: {sorted(c.name for c in ctl_node)}")
    except Exception:
        say("  no iop-audio-controller")
    for path in ("/arm-io/i2c1/audio-codec-output", "/arm-io/i2c3"):
        try:
            n = adt[path]
            say(f"  {path}: {getattr(n, 'compatible', ['-'])[0] if getattr(n, 'compatible', None) else '-'}, "
                f"children {sorted(c.name for c in n)}")
        except Exception:
            say(f"  {path}: missing")

    report = "\n".join(out) + "\n"
    print(report)
    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    open(args.out, "w").write(report)
    print(f"written to {args.out}")


if __name__ == "__main__":
    main()
