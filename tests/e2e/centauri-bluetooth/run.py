#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the production Bluetooth packet rules on this host. No radio or Windows driver runtime.

Failure model, one group of checks in hci.c per line:
- A stack command that is malformed, or one of the firmware's own forms, is sent: valid, size, private.
- Create Connection is not extended, writes past its 18 bytes, or overlaps another one, or its
  status is returned under the firmware's opcode so the stack waits for ever: create*.
- An extended link is reported with a type the stack rejects, or is not tracked, so data or voice
  for it is refused; a failed or closed link stays tracked: link*, disconnect*, request*, le-link.
- Voice setup on an extended link uses the standard form, keeps reserved packet bits, or touches
  an ordinary link: sync*, accept*.
- A scan uses the firmware's duplicate filter or accept list and reports nothing: duplicates, accept-list.
- The stack is told of buffers longer than a ring slot, or of commands the firmware refuses:
  buffers*, le-buffers, enhanced-sync.
- A malformed frame is delivered, or a good one with trailing firmware records dropped: event, acl*.
"""
import argparse, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
DRIVER = ROOT / 'drivers/AppleCentauriBluetooth'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--cc', default='cc')
    p.add_argument('--sanitize', action='store_true')
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    exe = out / 'hci.exe'
    flags = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wconversion', '-Wno-sign-conversion']
    if a.sanitize:
        flags += ['-fsanitize=undefined,bounds', '-fsanitize-trap=all']
    sources = [Path(__file__).with_name('hci.c'), DRIVER / 'CentauriBluetoothHci.c']
    subprocess.run([a.cc, *flags, '-I', str(DRIVER), *map(str, sources), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == '__main__':
    sys.exit(main())
