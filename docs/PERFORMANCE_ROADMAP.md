# Performance roadmap

## The goal

Duelists of the Roses is a 2001 PS2 game. The port should run at the game's own speed (30 pictures a second in
3D scenes, 60 fields a second) on **old, low-end PCs**, not only on recent hardware. The Steam Deck is the first
target because it is a fixed, measurable machine, but "fast enough on the Deck" is a starting point, not the bar.
A fix that only works because the Deck has spare cores or a strong GPU is a stopgap and is marked as one below.

Working target for "low-end" (to be confirmed with real machines):

- CPU: 2 cores / 4 threads, ~2012 laptop class (e.g. Core i5-3xxxU, ~1.8-2.6 GHz), 32-bit build
- GPU: integrated, Direct3D 11 feature level 11_0 (Intel HD 4000 class)
- RAM: 4 GB

Rule of thumb for every change: measure what it costs per frame in **CPU cycles** (not milliseconds on one
machine), and note how many threads it needs to be fast.

## Where the time goes (Steam Deck, November 2026)

| Scene | Status on the Deck | Main cost |
|---|---|---|
| Intro | 30 fps | GPU drawing (fast renderer) |
| Title | 30 fps | small |
| Overworld | 60 fps | small |
| Duel board | 30 fps | GS drawing; antialiased lines now batched |
| 3D battle animations | 30 fps average (was 15) | **VU1 programs: ~4 million instruction pairs per picture** |

Battle animations, per picture (Mystical Elf's attack, replayed capture):

- VU1: ~3.96 M instruction pairs, ~63 M CPU cycles (~16 cycles per pair, ~43 host instructions per pair).
  On a real PS2 the same work is ~4.4 M VU1 cycles (~15 ms at 295 MHz).
- The game's own EE code: ~11 ms per picture on the Deck.
- GIF/GS processing: ~6 ms per picture.

## Done, and what it depends on

- **VIF1 and VU1 on their own worker thread** (`gfx/vif_thread.c`). This is how the PS2 itself works: the frame's
  DMA runs while the EE builds the next frame. It took battles from 15 to 30 fps on the Deck. **Stopgap for
  low-end:** it needs a free core. With the game thread, the VIF1 worker and the GS worker, the game wants 3 busy
  threads; on a 2-core machine they share cores and the gain shrinks. The VU1 work itself is still ~63 M cycles a
  picture, which alone is ~25-35 ms on a 2 GHz laptop core.
- Fast GPU renderer (`renderer=fast`): hardware rasterization with caches, falling back to the exact path. Its GPU
  cost on the Deck is a few ms a picture; not yet measured on an integrated Intel GPU.
- **VU1 translation, first round** (~15% fewer cycles, bit-exact): the run's pair counter is kept per block, MAX/MINI
  skip the exact clamping when no operand is a denormal, Inf or NaN, the flag queue is inlined and lands with a
  lookup table, one dispatch table. Battle picture: ~64 -> ~55 M cycles of VU1.
- **Lines and points as a point list** (`gs_fast_pix`): the pixels of lines (silk, webs, the duel's antialiased lines)
  were each a full primitive (state checks, two triangles, 456 bytes of vertices). Now the state is checked once per
  line and each pixel is one point (76 bytes). Larvae Moth's picture: 89 -> 27 ms of GS work on the CPU, same pixels.
- **Any GS blend in the fast renderer** (F_PROG): blends the hardware cannot split (destination alpha as the factor,
  PABE, ...) are worked out exactly in the shader from a copy of the target under the primitive, instead of sending the
  target back to GS memory for the exact path. Plain D3D11 (no ROV), so it runs on low-end GPUs too. Petit Moth:
  51 -> 28 ms a frame, Jirai Gumo 47 -> 26.

## Battle animation survey (Steam Deck, `--fast`, all 681 monster animations, 30 November 2026)

Median frame cost 22 ms (budget 33); every animation finishes. Still over budget after the fixes above: Rhaimundos of
the Red Sword (46 ms; GPU-bound, ~140 million blended sprite pixels a picture, ~58 ms even on a real PS2's GS),
Larvae Moth and Hunter Spider (~38 ms; hundreds of thousands of line pixels walked on the CPU, plus ~5 M VU1 pairs),
Fiend's Hand (33 ms, VU1-bound). One-off spikes of ~290 ms in Gaia The Fierce Knight's (same frame every run: game
work, not drawing). Card list entry 389 stops the sweep (the game thread stops in module b389; also before these
changes): not investigated yet.

## Duel board, full (30 November 2026)

Test case: `--scenario scenarios/full_board.txt` (ten face-up monsters with their 3D models, ten face-down magic/traps;
capture `captures/board/full_board_models.gcap`). One frame replayed on one thread: ~2,300 VU1 programs, 4.95 M
instruction pairs, ~50,000 primitives.

- The picture froze for seconds under this load: sceGsSyncPath waited for VIF1 only, so the GS worker fell ever
  further behind. Now at most one frame is queued ahead of it, and a frame the vblank missed is read out at the sync.
- Per-primitive set-up only when a state register changes (gs_state_gen), no batch-state compare for the cached state.
- VU1: register writes as one 128-bit store, broadcasts and permutations from whole-register loads (store-to-load
  forwarding: a stall on every dependent pair before). 6.0 -> 4.3 ns per pair.
- Result: ~202 -> ~136 M CPU cycles per frame (one thread); in the game 30 pictures a second on the Deck (was frozen,
  then 19, 28).

## To do, in order of value for low-end PCs

1. **Cheaper VU1 translation** (`gfx/vu1x/gen_vu1x.py`). Today each instruction pair runs the interpreter's
   generic step specialized by the compiler, with stall bookkeeping, a flag-latency queue and Q/P timing kept
   dynamically. Goal: ~4-5 cycles per pair (3-4x), so a battle picture's VU1 work fits in ~10 ms on one slow core,
   thread or no thread. Ideas: compute stalls and flag/Q timing statically per block where entry state allows,
   keep VF registers in host registers within a block, drop the per-pair guard/pc stores, inline the flag queue,
   chain blocks without the dispatch table. Keep the lockstep check (`DOTR_VU1X_VERIFY=1`) bit-exact.
2. **Measure on a real low-end machine** (or a Deck with cores disabled and clocks capped): battle sweep
   (`DOTR_ANIM_SWEEP`), bot duel, intro. Record cycles per frame per stage.
3. GPU cost on integrated graphics: the fast renderer's exact-path fallbacks and texture decodes.
4. Hitches: worst frames of 40-60 ms in battles (model loads, first-use pipeline creation).
5. Programmable blend (F_PROG) copies the target under each such primitive (one draw each). Fine for a few hundred a
   picture; a scene with thousands would want batching of non-overlapping primitives.
6. Line-heavy effects: a compact vertex for points (76 -> ~32 bytes), writing vertices straight into the mapped
   buffer, a cheaper line walk (draw_line, floor()).

## How to measure

- `DOTR_ANIM_SWEEP=<from>-<to>`: every monster's battle animation, CSV in `Logs\` (see DEVELOPING.md).
- `gfxreplay` on a capture prints VU1 ns per pair and the time per stage; under Linux, `perf record -e cycles:u`
  on the replay gives clock-independent cycle counts per object file.
- Run one game instance at a time; other GPU or CPU load makes the worst frames many times too long.
