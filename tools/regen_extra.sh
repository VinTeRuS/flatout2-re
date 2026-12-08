#!/bin/sh
# Regenerates the extra image (d3dx9_30 at 0x10000000). Unchanged files keep their mtime.
cd "$(dirname "$(readlink -f "$0")")/.." || exit 1
one() {
  i=${1%:*}; b=${1#*:}
  mkdir -p build/recomp/$i
  T=${TMPDIR:-/tmp}/fo2_${i}_old; rm -rf "$T"; cp -a build/recomp/$i "$T"; rm -f build/recomp/$i/*.c
  python3 -I third_party/recompkit/recomp/recomp.py --config tools/recomp/$i.py --functions all --split 400 --base $b --out build/recomp/$i > build/recomp_$i.log 2>&1 || echo "FAILED $i"
  n=0; for f in build/recomp/$i/*.c; do x=$(basename $f); if cmp -s $f $T/$x; then touch -r $T/$x $f; else n=$((n+1)); fi; done
  echo "$i: changed $n of $(ls build/recomp/$i/*.c | wc -l)"; rm -rf "$T"
}
one d3dx9_30:0x10000000
echo extras-done
