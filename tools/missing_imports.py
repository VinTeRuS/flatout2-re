#!/usr/bin/env python3
# missing_imports.py: imports of a PE (MISS_PE, default FlatOut2.exe) that no table in src/native provides.
# Run from the repo root. Understands {"dll", "name", fn} entries and per-file macros such as #define E(n) {"dll", #n, f_##n}.
import glob, os, re, pefile

have = set()
for f in glob.glob('src/native/*.cpp') + glob.glob('src/native/*.inc'):
    src = open(f, errors='ignore').read()
    for m in re.finditer(r'\{"([A-Za-z0-9_.]+\.dll)",\s*"([^"]+)"', src):
        have.add((m.group(1).lower(), m.group(2)))
    for m in re.finditer(r'#define (\w+)\(([^)]*)\)([^\n]*(?:\\\n[^\n]*)*)', src):
        mac, args, body = m.groups()
        dlls = re.findall(r'\{"([A-Za-z0-9_.]+\.dll)"', body)
        if not dlls:
            continue
        for u in re.finditer(r'\b' + mac + r'\(([^)]*)\)', src):
            a = [x.strip() for x in u.group(1).split(',')]
            if a and re.fullmatch(r'\w+', a[-1]):
                for d in dlls:
                    have.add((d.lower(), a[-1]))
    # E("dll", name) style: the dll is the first macro argument
    for m in re.finditer(r'\b[A-Z]\w*\("([A-Za-z0-9_.]+\.dll)",\s*(\w+)\)', src):
        have.add((m.group(1).lower(), m.group(2)))
    for m in re.finditer(r'\bO\((\d+),\s*(\w+)\)', src):  # misc.cpp ordinal macro
        have.add(('ws2_32.dll', '#' + m.group(1)))

pe = pefile.PE(os.path.expanduser(os.environ.get('MISS_PE', '~/.wine/drive_c/GOG Games/FlatOut 2/FlatOut2.exe')))
miss = {}
for d in pe.DIRECTORY_ENTRY_IMPORT:
    dll = d.dll.decode().lower()
    if dll == 'msvcrt.dll':
        dll = 'msvcr90.dll'  # loader.cpp aliases it
    for i in d.imports:
        n = i.name.decode() if i.name else f'#{i.ordinal}'
        if (dll, n) not in have:
            miss.setdefault(dll, []).append(n)
for k, v in miss.items():
    print(k, len(v), v)
