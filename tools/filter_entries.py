#!/usr/bin/env python3
"""Drops extra function entries (data_entries.py output) that decode as junk: d3dx9_30 keeps constant tables in .text,
so many "code pointers" land in data. An entry stays if its first instructions, up to the first ret/jmp (at most 64),
decode without privileged or legacy opcodes that real 2006 compiler output never has.

Usage: filter_entries.py <image> <extra_functions.txt>   (rewrites the file in place, prints kept/dropped)
"""
import sys

import capstone
import pefile

BAD = {"in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd", "bound", "aam", "aad", "daa", "das", "aaa",
       "aas", "salc", "cli", "sti", "hlt", "retf", "lcall", "ljmp", "into", "arpl", "les", "lds", "iretd", "int1",
       "sldt", "lock", "wait", "pushal", "popal", "enter"}


def ok(md, pe, base, va):
    try:
        code = pe.get_data(va - base, 400)
    except Exception:
        return False
    n = 0
    end = va
    for i in md.disasm(code, va):
        # explicit es/cs/ss/ds override prefixes (fs: is SEH and stays; string ops print es: without a prefix byte)
        if i.mnemonic in BAD or i.bytes[0] in (0x26, 0x2E, 0x36, 0x3E):
            return False
        if i.mnemonic == "add" and i.op_str == "byte ptr [eax], al":  # zero bytes
            return False
        n += 1
        end = i.address + i.size
        if i.mnemonic in ("ret", "jmp") or n >= 64:
            return True
    return n >= 64 or end - va >= len(code) - 16  # decoding stopped early: bytes that are not instructions


def main():
    image, path = sys.argv[1], sys.argv[2]
    pe = pefile.PE(image)
    base = pe.OPTIONAL_HEADER.ImageBase
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    lines = open(path).read().splitlines()
    head = [x for x in lines if x.startswith("#")]
    vals = [x for x in lines if x and not x.startswith("#")]
    keep = [x for x in vals if ok(md, pe, base, int(x, 16))]
    with open(path, "w") as f:
        f.write("\n".join(head + keep) + "\n")
    print(f"{path}: kept {len(keep)}, dropped {len(vals) - len(keep)}")


if __name__ == "__main__":
    main()
