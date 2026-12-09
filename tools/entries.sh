#!/bin/sh
# Rebuilds the extra function entries of both images (run after a Ghidra export, before regen.sh / regen_extra.sh):
# recompkit data_entries (code pointers in data, EH/SEH), junk filter, then jump targets inside unrolled copy runs.
cd "$(dirname "$(readlink -f "$0")")/.." || exit 1
EXE="${FO2RE_EXE:-$HOME/.wine/drive_c/GOG Games/FlatOut 2/FlatOut2.exe}"
DLL="${FO2RE_D3DX9:-$HOME/flatout2-re-data/extra/d3dx9_30.dll}"
python3 -I third_party/recompkit/recomp/data_entries.py | tail -1
python3 -I tools/filter_entries.py "$EXE" re/extra_functions.txt
python3 -I tools/run_entries.py "$EXE" >> re/extra_functions.txt
RECOMP_CONFIG=tools/recomp/d3dx9_30.py python3 -I third_party/recompkit/recomp/data_entries.py | tail -1
python3 -I tools/filter_entries.py "$DLL" re/d3dx9_30/extra_functions.txt
python3 -I tools/run_entries.py "$DLL" >> re/d3dx9_30/extra_functions.txt
