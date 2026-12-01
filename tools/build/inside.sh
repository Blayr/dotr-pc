#!/bin/bash
# The build pipeline, from your disc image to the game folder. Started by tools/dotr_build.py, in the build container
# (tools/build/Containerfile) or natively on Linux (--engine native). Folders (container defaults):
#   DOTR_SRC      /src           this repository (only read)
#   DOTR_ISO_PATH /iso/dotr.iso  your disc image (only read)
#   DOTR_WORK     /work          the working folder, kept between builds: later builds redo only what changed
#   DOTR_OUT      /out           the finished game folder
#   DOTR_PREFIX   /opt           where setup-toolchain.sh installed the toolchain
# Each step prints "=== [n/N] what" (dotr_build.py shows them as progress).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PREFIX=${DOTR_PREFIX:-/opt}
export HOME=$PREFIX/home DK_TOOLCHAIN=$PREFIX/home/decomp/toolchain DOTR_WINSDK=$PREFIX/winsdk
. "$DK_TOOLCHAIN/env.sh"
if ! command -v clang-cl >/dev/null; then   # Debian/Ubuntu keep clang-cl in /usr/lib/llvm-<n>/bin
    L=$(ls -d /usr/lib/llvm-*/bin 2>/dev/null | sort -V | tail -1)
    [ -n "$L" ] && export PATH=$L:$PATH
fi
if ! command -v clang-cl >/dev/null && command -v clang >/dev/null; then   # clang-cl is clang under another name
    mkdir -p "${DOTR_WORK:-/work}/bin" && ln -sfn "$(command -v clang)" "${DOTR_WORK:-/work}/bin/clang-cl"
    export PATH=${DOTR_WORK:-/work}/bin:$PATH
fi
SRC=${DOTR_SRC:-/src}
ISO=${DOTR_ISO_PATH:-/iso/dotr.iso}
W=${DOTR_WORK:-/work}
OUT=${DOTR_OUT:-/out}
mkdir -p "$W" "$OUT"
N=7
step() { echo "=== [$1/$N] $2"; }
SLUS_SHA=bee9fc13d12ab2818822d905d820320fc6427f23
DECOMP_URL=${DOTR_DECOMP_URL:-https://github.com/kira-502/dotr-decomp.git}
KIT_URL=${DOTR_KIT_URL:-https://github.com/kira-502/decomp-kit.git}
PIN=$(tr -d '\r\n ' < "$SRC/gen/DECOMP_COMMIT")
KIT_PIN=$(tr -d '\r\n ' < "$SRC/tools/build/KIT_COMMIT")
JOBS=${DOTR_JOBS:-$(nproc)}

step 1 "Checking the disc image"
python3 -I "$SRC/tools/iso_get.py" "$ISO" SLUS_205.15 $W/SLUS_205.15
echo "$SLUS_SHA  $W/SLUS_205.15" | sha1sum -c --quiet - || { echo "This is not the USA disc of the game (SLUS_205.15 differs)"; exit 2; }
echo "SLUS_205.15 matches the USA disc"

step 2 "Fetching the decompilation (${PIN:0:8}) and decomp-kit (${KIT_PIN:0:8})"
fetch() {  # url dir commit
    if [ ! -d "$2/.git" ]; then git clone -q "$1" "$2"; fi
    if [ "$(git -C "$2" rev-parse HEAD)" != "$3" ]; then
        git -C "$2" fetch -q origin "$3" 2>/dev/null || git -C "$2" fetch -q origin
        git -C "$2" checkout -q --force "$3"
        rm -f "$2/.dotr-built"
    fi
}
fetch "$KIT_URL" $W/decomp-kit "$KIT_PIN"
fetch "$DECOMP_URL" $W/decomp "$PIN"
export PATH=$W/decomp-kit:$PATH

step 3 "Building the decompilation (splits your SLUS_205.15 and the code modules, rebuilds the program)"
cd $W/decomp
if [ ! -f .dotr-built ]; then
    mkdir -p assets && cp $W/SLUS_205.15 assets/SLUS_205.15
    printf '{"disc": "%s"}\n' "$ISO" > dk.local.json
    make split
    make -j"$JOBS" build/SLUS_205.15
    echo "$SLUS_SHA  build/SLUS_205.15" | sha1sum -c --quiet - || { echo "the decompilation did not rebuild SLUS_205.15 exactly"; exit 1; }
    echo "OK: the rebuilt SLUS_205.15 matches the original"
    make split-modules
    touch .dotr-built
else
    echo "(already built at ${PIN:0:8})"
fi

step 4 "Taking the port's inputs from it"
mkdir -p $W/port
rsync -a --delete --exclude /build/ --exclude /gen/out/ --exclude /gen/decomp/ --exclude /recomp/input/ \
    --exclude /recomp/out/ --exclude '__pycache__/' --exclude '/.git/' "$SRC/" $W/port/
cd $W/port
if [ "$(cat $W/gen_decomp/COMMIT 2>/dev/null)" != "$PIN" ]; then
    bash $W/port/gen/fetch_decomp.sh $W/decomp $W/gen_decomp
    bash $W/port/recomp/fetch_input.sh $W/decomp $W/recomp_input
fi
ln -sfn $W/gen_decomp gen/decomp
ln -sfn $W/recomp_input recomp/input

step 5 "Generating the port's C (gen/porter.py, the longest step)"
# done again only when the generator, its rules or the decomp changed
key=$( (cat gen/DECOMP_COMMIT; cat gen/*.py gen/*.json) | sha1sum | cut -c1-40)
if [ "$(cat $W/gen_out.key 2>/dev/null)" != "$key" ] || [ ! -f $W/gen_out/report.json ]; then
    rm -f $W/gen_out.key
    python3 -I gen/porter.py --out $W/gen_out
    ln -sfn $W/gen_out gen/out
    python3 -I gen/bflayout.py $W/gen_out
    echo "$key" > $W/gen_out.key
else
    echo "(unchanged since the last build)"
fi
ln -sfn $W/gen_out gen/out

step 6 "Compiling DotR-PC (clang-cl for 32-bit Windows)"
B=$W/build
CC_NOW="$(command -v clang-cl) $(clang-cl --version | head -1)"
if [ "$(cat $B/.compiler 2>/dev/null)" != "$CC_NOW" ]; then rm -rf $B; fi   # another compiler: start afresh
if [ ! -f $B/build.ninja ]; then
    cmake -S $W/port -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release -DDOTR_DEV=${DOTR_DEV:-OFF} \
        -DCMAKE_TOOLCHAIN_FILE="$HERE/clangcl-x86.cmake" -DDOTR_FXC=prebuilt -DDOTR_ISO="$ISO"
fi
echo "$CC_NOW" > $B/.compiler
cmake --build $B -j "$JOBS"

step 7 "Putting the game folder together"
GAME="Yu-Gi-Oh! The Duelists of the Roses"
cp $B/bin/DotR_GUI.exe "$OUT/$GAME.exe"
cp $B/bin/DotR_GUI_Accurate.exe "$OUT/$GAME (Accurate).exe"
cp $B/bin/dotr.dll "$OUT/"
cp $W/port/tools/release/README.txt "$OUT/"
[ "${DOTR_DEV:-OFF}" = ON ] && cp $B/bin/DotR.exe "$OUT/"
mkdir -p "$OUT/Saves"/card1
echo "BUILD OK"
