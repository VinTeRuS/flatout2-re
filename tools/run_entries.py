#!/usr/bin/env python3
"""Entries inside unrolled copy runs: hand-written memcpy code does `neg reg; add reg, END; jmp reg` to land k one-byte
instructions (movsb/movsd) before END. Every such landing point is a jump target the recompiler must know.

Usage: run_entries.py <image>   (prints one address per line; regen.sh appends them to the extra entries)
"""
import sys

import capstone
import pefile

pe = pefile.PE(sys.argv[1])
base = pe.OPTIONAL_HEADER.ImageBase
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
out = set()
for s in pe.sections:
    if not s.Characteristics & 0x20000000:
        continue
    data, va0 = s.get_data(), base + s.VirtualAddress
    for o in range(len(data) - 8):
        # add r32, imm32 (81 C0+r) followed by jmp r32 (FF E0+r), same register
        if data[o] != 0x81 or data[o + 1] & 0xF8 != 0xC0 or data[o + 6] != 0xFF or data[o + 7] != 0xE0 | (data[o + 1] & 7):
            continue
        end = int.from_bytes(data[o + 2:o + 6], "little")
        if not va0 <= end < va0 + len(data):
            continue
        out.add(end)
        k = end - va0 - 1
        while k >= 0 and data[k] in (0xA4, 0xA5):  # movsb / movsd run right before END
            out.add(va0 + k)
            k -= 1
for v in sorted(out):
    print(f"{v:08x}")
