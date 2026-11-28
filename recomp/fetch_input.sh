#!/bin/bash
# Make recomp/input (the module recompiler's read-only input, see README.md) from a split decomp copy (run in WSL).
# usage: fetch_input.sh <decomp_copy> <dest_dir>
#   <dest>/func/<module>/*.s  every module function (asm/matchings/mod + asm/nonmatchings/mod)
#   <dest>/data/*.s           the module data (asm/data/mod)
#   <dest>/COMMIT             the decomp commit it came from
# The copy must have run `make split-modules`. Nothing is written into it. The result is derived from the game: it is
# gitignored and never committed.
set -euo pipefail
SRC=${1:?decomp copy}
DST=${2:?dest}
cd "$SRC"
test -d asm/nonmatchings/mod || { echo "no asm/nonmatchings/mod in $SRC: run make split-modules there"; exit 1; }
rm -rf "$DST"; mkdir -p "$DST/func" "$DST/data"
for kind in matchings nonmatchings; do
  [ -d "asm/$kind/mod" ] || continue
  for d in asm/$kind/mod/*/; do
    m=$(basename "$d")
    mkdir -p "$DST/func/$m"
    cp "$d"*.s "$DST/func/$m/" 2>/dev/null || true
  done
done
cp asm/data/mod/*.s "$DST/data/"
git rev-parse HEAD > "$DST/COMMIT"
echo "recomp input from $(cat "$DST/COMMIT") -> $DST ($(ls "$DST/func" | wc -l) modules, $(find "$DST/func" -name '*.s' | wc -l) functions)"
