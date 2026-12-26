#!/usr/bin/env python3
"""Sanity checks on a built 350D AUTOEXEC.BIN before it goes on the card.

    python3 tools/check_binary.py [350d-folder]

Checks, using arm-none-eabi-nm/objdump on AUTOEXEC.arm.elf:
  - AUTOEXEC.BIN is at most 32,000 bytes (the COPY limit in init.c);
  - no undefined symbols;
  - no calls to C-library or libgcc helpers (memcpy, memset, __aeabi_*,
    division), which the camera firmware doesn't provide;
  - every linker trampoline ("veneer") is `ldr pc, [pc, #-4]` followed by
    the address that funclist.txt gives for that function (firmware 1.0.3).
Exits non-zero if any check fails.
"""

import re
import struct
import subprocess
import sys
from pathlib import Path

LOAD_ADDR = 0x7F0000
COPY_LIMIT = 32000
LDR_PC = 0xE51FF004
HELPERS = re.compile(r'<(__aeabi\w*|memset|memcpy|__udiv\w*|__div\w*|__mod\w*|__gnu\w*)>')


def run(*cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def main():
    folder = Path(sys.argv[1] if len(sys.argv) > 1 else '350d')
    binary = (folder / 'AUTOEXEC.BIN').read_bytes()
    elf = str(folder / 'AUTOEXEC.arm.elf')
    funcs = {m.group(1): int(m.group(2), 16) for m in re.finditer(
        r'DEF\((\w+),\s*(0x[0-9A-Fa-f]+)\)', (folder / 'funclist.txt').read_text())}
    failures = 0

    size_ok = len(binary) <= COPY_LIMIT
    print(f'size: {len(binary)} bytes (limit {COPY_LIMIT}) {"ok" if size_ok else "TOO BIG"}')
    failures += not size_ok

    undefined = run('arm-none-eabi-nm', '-u', elf).split()
    print(f'undefined symbols: {" ".join(undefined) or "none"}')
    failures += bool(undefined)

    helpers = sorted(set(HELPERS.findall(run('arm-none-eabi-objdump', '-d', elf))))
    print(f'library helper calls: {" ".join(helpers) or "none"}')
    failures += bool(helpers)

    bad = []
    count = 0
    for line in run('arm-none-eabi-nm', elf).splitlines():
        parts = line.split()
        if len(parts) != 3 or not parts[2].endswith('_veneer'):
            continue
        name = parts[2][2:-len('_veneer')]
        offset = int(parts[0], 16) - LOAD_ADDR
        insn, target = struct.unpack_from('<II', binary, offset)
        count += 1
        want = funcs.get(name)
        if insn != LDR_PC or (want is not None and target != want):
            bad.append(f'{name}: 0x{target:08X} (funclist {want and hex(want)})')
    print(f'veneers: {count} checked, {len(bad)} wrong')
    for entry in bad:
        print('  ' + entry)
    failures += bool(bad)

    print('PASSED' if not failures else f'FAILED ({failures} check(s))')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
