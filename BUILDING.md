# Building DotR-PC

You need your own USA disc of the game as a disc image (`Yu-Gi-Oh! The Duelists of the Roses (USA).iso`, the
executable `SLUS_205.15` inside has sha1 `bee9fc13d12ab2818822d905d820320fc6427f23`).

## The easy way: tools/dotr_build.py

One tool, in a window or on the command line, from your disc image to a game folder:

    python3 tools/dotr_build.py                       (the window: pick the .iso, it is checked; tick mods; Build)
    python3 tools/dotr_build.py --iso "your.iso" --out DotR-PC --mod fusion_tint --accept-microsoft-license
    python3 tools/dotr_build.py --out DotR-PC --mods-only --mod battle_flip      (change mods, no new build)
    python3 tools/dotr_build.py --help

It runs the whole chain below in a build container (`tools/build/Containerfile`, made on your machine the first time:
the decompilation's compilers, clang-cl 23 for 32-bit Windows, the Windows SDK fetched by xwin, which is why it asks
you to accept Microsoft's licence terms once), or with `--engine native` on Linux without a container (the same
toolchain in `~/.local/share/dotr-build`, set up by `tools/build/setup-toolchain.sh`; the tool lists the apt packages
it is missing). `tools/build/inside.sh` is the pipeline itself: check the disc, fetch the decompilation and
decomp-kit at their pinned commits, build the decompilation (it must rebuild `SLUS_205.15` byte-exact), snapshot it,
generate, compile, put the game folder together and write `DotR-PC.ini` (the disc and the mods).

- Needs: Python 3.8+ and Docker or Podman (Linux: `sudo apt install podman`; Windows: Docker Desktop or Podman
  Desktop), or on Linux the native packages. The window needs tkinter (Debian: `python3-tk`).
- The first build takes long (about 2 GB of downloads, the decompilation, the port generator); the working folder is
  kept (the `dotr-build-work` volume, or `~/.local/share/dotr-build/work`), so later builds redo only what changed.
- No fxc in the container: the GPU shaders come from `gfx/gpu/prebuilt/` (fxc's output, checked against the HLSL by
  `gfx/gpu/fxc_prebuilt.py`; after changing a shader, compile with fxc and run `fxc_prebuilt.py --update <dir>`).
- Not yet: a native Windows build without a container (the decomp's toolchain is Linux tools; WSL with Ubuntu can run
  the native mode). The steps below are the developer route on Windows.

## Prerequisites

- **Windows 10/11 (x64)** with the **Visual Studio 2022 Build Tools** (workload "Desktop development with C++",
  including "C++ Clang tools for Windows" and CMake/Ninja). `build.cmd` expects them in the default folder
  (`C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools`); edit the `VS=` line if yours differ.
- **Python 3.10+** for Windows (the generator and the checks).
- **WSL** with **Ubuntu 24.04**: the decompilation builds there.
- **The decompilation** (separate repository, CC0) at the commit in `gen/DECOMP_COMMIT`, built: follow its README
  (its toolchain is set up by **decomp-kit**: `setup/toolchain.sh` fetches binutils, the Metrowerks and EE-GCC
  compilers, splat and the rest from the public sources it lists, such as decomp.me). Put your `SLUS_205.15` in its
  `assets/`, tell it where your disc image is (its README says how), then `make split`, `make split-modules`,
  `make check`.

## Steps

1. Make a read-only copy of the decompilation at the pinned commit (the port never writes into it), e.g.
   `git clone <decomp> ~/decomp/port_pin_<commit> && cd ~/decomp/port_pin_<commit> && git checkout <commit>`, copy
   your `assets/` in, build it (`make check`).
2. If your copy is not at `~/decomp/port_pin_<commit>`, set `DOTR_DECOMP` to its WSL path first
   (`set DOTR_DECOMP=/home/you/dotr-decomp`). Other places that differ from the defaults: `DOTR_VS` (the Visual
   Studio folder, e.g. `C:\Program Files\Microsoft Visual Studio\2022\Community`), `DOTR_PY` (python.exe) and
   `DOTR_WSL` (the WSL distribution holding the decompilation, default `Ubuntu-24.04`).
3. From a Windows command prompt in this folder:

       full-build.cmd "D:\path\to\Yu-Gi-Oh! The Duelists of the Roses (USA).iso"

   It snapshots the decompilation into `gen\decomp` (`gen/fetch_decomp.sh`), runs the generator (`gen/porter.py` ->
   `gen\out`) and the struct-layout check (`gen/bflayout.py`), builds (`build.cmd` -> `build\Release\bin`) and runs
   the windowless checks.
4. The module recompiler: make its input first, in WSL:
   `bash recomp/fetch_input.sh ~/decomp/port_pin_<commit> <this folder's WSL path>/recomp/input` (the decomp's module
   asm, after its `make split-modules`; gitignored), then `recomp\build_rc.cmd` (see `recomp/README.md`);
   `full-build.cmd` and `build.cmd` pick up its output when it is there.
5. Run: `build\Release\bin\DotR.exe --iso "D:\path\to\your.iso"` (console) or `DotR_GUI.exe` (window build; it finds
   an `.iso` next to it or asks for one once).

Once `gen\out` exists, `build.cmd` alone rebuilds. `build.cmd Package` builds without the developer switches (what a
player gets).

## Program icon

The exes carry `loader/dotr.ico` (a rose drawn by `loader/make_icon.py`, CC0) unless you give them the game's own
crest. That one is game art, so it is never in this repository: make it from your disc, outside the repository, where
the build looks for it:

    py loader\game_icon.py "D:\path\to\your.iso"           (the Lancastrian red rose shield)
    py loader\game_icon.py "D:\path\to\your.iso" york      (or the Yorkist white rose medallion)

It needs Pillow (`py -m pip install pillow`) and writes `..\DotR-PC-private\dotr.ico` (next to this folder); the next
build uses it (the configure step prints `Program icon: ...`). For an icon kept elsewhere, `set DOTR_ICON=<path to an
.ico>` before building, or pass `-DDOTR_ICON=...`. To put an icon on an exe you already built, without rebuilding:
`py loader\set_icon.py build\Release\bin\DotR_GUI.exe <ico>`. Explorer may show an exe's old icon until its icon cache
refreshes (`ie4uinit.exe -show`).

## Checks

- `DotR.exe --selftest --iso <iso>`: memory layout, the disc, the game executable's checksum, game code reachable.
- `DotR.exe --rc-check --iso <iso>`: all 762 code modules load and run translated.
- `tools\gate.cmd build\Release\bin`: everything above, the unit tests, the picture replays and three
  computer-vs-computer duels compared with `tools/gate/m1g-baseline.txt` (results and speed). See docs/DEVELOPING.md.

The picture step of the gate needs reference captures made from your own build first (they are game pictures, so
they are not in this repository): see `tools/gate/pictures.cmd`.
