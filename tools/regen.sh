#!/bin/sh
# Regenerates the main image (FlatOut2.exe at its own base) into build/recomp/all.
cd "$(dirname "$(readlink -f "$0")")/.." || exit 1
mkdir -p build/recomp/all
python3 -I third_party/recompkit/recomp/recomp.py --functions all --split 400 --out build/recomp/all > build/recomp_all.log 2>&1 || echo FAILED
tail -3 build/recomp_all.log
