#!/bin/bash
# Install what a DotR-PC build needs, into one folder (no root needed for this part):
#   <prefix>/home/decomp/toolchain   the decomp's toolchain as its scripts expect it (~/decomp/toolchain, HOME=<prefix>/home):
#                                   GNU binutils for mipsel, Metrowerks CodeWarrior for PS2 2.3.3 and the EE GCC builds
#                                   (decomp.me's releases) under wibo, splat, mwccgap
#   <prefix>/winsdk                 the Windows SDK and CRT for x86, fetched by xwin from Microsoft (licence: below)
# Used by the build container (tools/build/Containerfile, prefix /opt) and by tools/dotr_build.py --engine native.
# usage: setup-toolchain.sh <prefix> [--accept-microsoft-license]
# System packages it needs (Debian 13 / Ubuntu 24.04 names; dotr_build.py lists the missing ones):
#   build-essential texinfo bison flex libc6-i386 zlib1g-dev python3 python3-venv git curl xz-utils make rsync
#   cmake ninja-build, and clang/lld/llvm 23 (apt.llvm.org: Ubuntu's clang 18 cannot build the port's SSE2 code)
set -euo pipefail
P=${1:?prefix}
ACCEPT=${2:-}
BINUTILS_VERSION=2.45
WIBO_VERSION=1.2.0
XWIN_VERSION=0.10.0
TC=$P/home/decomp/toolchain
say() { echo "--- $*"; }
mkdir -p "$TC/bin" "$TC/ee-gcc" "$TC/mwcps2" "$TC/src"

if [ ! -x "$TC/bin/mipsel-none-elf-ld" ]; then
    say "GNU binutils $BINUTILS_VERSION for mipsel (compiling, a few minutes)"
    w=$(mktemp -d)
    curl -fsSL "https://ftp.gnu.org/gnu/binutils/binutils-$BINUTILS_VERSION.tar.xz" | tar xJ -C "$w"
    mkdir "$w/b"
    (cd "$w/b" && "../binutils-$BINUTILS_VERSION/configure" --target=mipsel-none-elf --prefix="$TC" --disable-nls \
        --disable-werror --disable-gdb --disable-gdbserver --disable-sim --disable-gprofng >/dev/null &&
     make -j"$(nproc)" >/dev/null && make install >/dev/null)
    rm -rf "$w"
fi

base=https://github.com/decompme/compilers/releases/download/compilers
if [ ! -d "$TC/mwcps2/2.3.3-000906" ]; then
    say "Metrowerks CodeWarrior for PS2 2.3.3"
    mkdir -p "$TC/mwcps2/2.3.3-000906.tmp"
    curl -fsSL "$base/mwcps2-2.3.3-000906.tar.gz" | tar xz -C "$TC/mwcps2/2.3.3-000906.tmp"
    mv "$TC/mwcps2/2.3.3-000906.tmp" "$TC/mwcps2/2.3.3-000906"
fi
for v in 2.96 2.9-991111 2.9-991111-01; do
    [ -d "$TC/ee-gcc/$v" ] && continue
    say "EE GCC $v"
    t=$(mktemp)
    curl -fsSL "$base/ee-gcc$v.tar.xz" -o "$t" || curl -fsSL "$base/ee-gcc$v.tar.gz" -o "$t"
    mkdir -p "$TC/ee-gcc/$v.tmp" && tar xf "$t" -C "$TC/ee-gcc/$v.tmp" && mv "$TC/ee-gcc/$v.tmp" "$TC/ee-gcc/$v"
    rm -f "$t"
done
if [ ! -x "$TC/bin/wibo" ]; then
    say "wibo $WIBO_VERSION"
    curl -fsSL -o "$TC/bin/wibo" "https://github.com/decompals/wibo/releases/download/$WIBO_VERSION/wibo-x86_64"
    chmod +x "$TC/bin/wibo"
fi
if [ ! -x "$TC/venv/bin/splat" ] && [ ! -d "$TC/venv/lib" ]; then
    say "splat (Python)"
    python3 -m venv "$TC/venv"
    "$TC/venv/bin/pip" install -q --no-cache-dir "splat64[mips]==0.50.1" pycparser toml
fi
if [ ! -d "$TC/src/mwccgap/.git" ]; then
    say "mwccgap"
    git clone -q https://github.com/mkst/mwccgap.git "$TC/src/mwccgap"
    git -C "$TC/src/mwccgap" checkout -q a133b41
    # a j/jal to a local label in a function without rodata crashes it (decomp-kit applies the same fix)
    sed -i 's/if relocation_record.sh_info == rodata_section_indices\[0\]:/if rodata_section_indices and relocation_record.sh_info == rodata_section_indices[0]:/' \
        "$TC/src/mwccgap/mwccgap/mwccgap.py"
fi
printf 'export DK_TOOLCHAIN="%s"\nexport PATH="%s/bin:%s/venv/bin:$PATH"\n' "$TC" "$TC" "$TC" > "$TC/env.sh"

if [ ! -f "$P/winsdk/.done" ]; then
    if [ "$ACCEPT" != --accept-microsoft-license ]; then
        echo "The Windows SDK comes from Microsoft's servers: pass --accept-microsoft-license to accept the Visual Studio /"
        echo "Windows SDK licence terms (https://go.microsoft.com/fwlink/?LinkId=2086102)"
        exit 3
    fi
    say "Windows SDK for x86 (xwin $XWIN_VERSION, about 800 MB)"
    w=$(mktemp -d)
    curl -fsSL "https://github.com/Jake-Shadle/xwin/releases/download/$XWIN_VERSION/xwin-$XWIN_VERSION-x86_64-unknown-linux-musl.tar.gz" \
        | tar xz -C "$w"
    rm -rf "$P/winsdk"
    "$w/xwin-$XWIN_VERSION-x86_64-unknown-linux-musl/xwin" --accept-license --arch x86 --cache-dir "$w/cache" \
        splat --output "$P/winsdk"
    rm -rf "$w"
    touch "$P/winsdk/.done"
fi
say "toolchain ready in $P"
