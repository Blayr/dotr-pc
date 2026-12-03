# Native graphics (branch native-gfx)

Goal: draw the game with ordinary GPU calls instead of emulating the PS2's graphics hardware (VU1 microcode, GIF
packets, the GS rasterizer), for speed on weak PCs and so other platforms can be added later. Order agreed: the flat
2D first (what every player sees), then the 3D models behind the menus and on the board, the battles last (they are
optional: Monster Battle "abbreviate").

## What the game draws (survey, 1 December 2026)

Measured with `DOTR_GS_CENSUS=60` (one line per distinct GS drawing mode, now also the source path, texture uploads
and frame-buffer-as-texture) and `DOTR_VU1_STATS=600` (now per microprogram entry), summarised by
`gfx/tools/census_sum.py <log> name:from-to ...`. Runs: `map_pad.txt` (boot, title, menu, new game: story intro,
Simon's dialogue, name entry), `scenarios/full_board.txt` (duel board, ten monsters with models) and
`tests/padscripts/continue_to_duel.txt` with a copy of a save (Continue: campaign map, then into a duel). The title
takes Start only after its fade-in, which waits for the sound (thousands of fields under `--fast`): the script
presses Start until the menu is up.

| screen | primitives / frame | from VU1 | VU1 pairs / frame | the 2D (EE) part |
|---|---|---|---|---|
| logos | 1 | 0% | 0 | a sprite |
| title (before the menu) | small | 0% | 0 | ~100 textured strips (the logo art), sprites |
| main menu | 7,500 | 89% | 380,000 | ~800 strips (title art), ~50 sprites/strips |
| story intro (clouds, portraits) | 6,000 | 95% | 580,000 | ~300 |
| dialogue, name entry | 3,400 | 96% | 300,000 | ~130 (window, text, portrait) |
| duel board, full (scenario) | 21,500 | 99% | 1,040,000 | ~250 (UI, cursor lines) |
| campaign map (save, Continue) | 5,900 | 99% | 650,000 | ~60 |
| duel board, real duel | 6,000 | 98% | 660,000 | ~130 |

Findings:

- **The "2D" screens are not 2D underneath.** From the main menu on, every screen has a 3D scene behind it (the
  cloud backdrop of the story, the stone circle behind the dialogue and the name entry), drawn by VU1 as fogged,
  bilinear, z-buffered textured strips: thousands per frame. The flat part (text, windows, portraits, buttons) is
  ~100-300 primitives per frame.
- **One VU1 program.** Every VU1 run starts at micro address 0: the game has a single renderer microprogram with a
  dispatcher, fed by RhModel/SzModel (render/rhmodel.c, battle/szmodel.c). Replacing it once covers menus, campaign,
  board and battles.
- **Six variants, two that matter.** The dispatcher jumps to the draw method the game writes into VU memory word 0
  (`RhVu1Mac_ChangeDrawMethod`, pair indices): 0x030 and 0x1A4 (no lighting; 0x1A4 clips), 0x0E8 and 0x274 (lit:
  flag 0x40), 0x580 and 0x6D4 (the special mode, flag 2 with `D_00325E2C`). Measured (`DOTR_VU1_STATS` lists the
  methods): the duel board, the campaign map and the menu, dialogue and name entry use **only 0x030 and 0x1A4** (unlit: transform,
  texture, fog, clipping); the story intro adds 0x580/0x6D4 (~20% of its VU1 work). Lighting (0x0E8/0x274) has not
  shown up yet (battles to be measured).
- **Textures ride inside the models**: a model's data holds ready-made texture upload packets
  (`lRhModel_SetupTexture` points them at the loaded images), sent again with every draw: hence the many uploads.
- **The 2D never touches VU1.** It is the EE primitive library (render/exprim.c: ExSortPrim and friends, the text in
  system/sztext.c and game/szmsg.c, windows in campaign/taku_ui.c and duel/szduel_window.c): ordered tables of GS
  primitives sent on PATH2/3. Modes seen: sprites and strips, textures 4- and 8-bit palettized (CT16/CT32 palettes)
  and CT16, alpha blend (Cs-Cd)*As+Cd, alpha test, z test off/always, gouraud and flat fills, antialiased lines (board).
- **No frame-buffer feedback** on these screens (no draw samples a frame buffer). The blur / soft-focus / frame-to-
  texture effects of exprim exist but did not show up here.
- **Textures are uploaded again and again**: 30-140 uploads of 64x32 CT32 and 5-35 of 16x16 CT16 (palettes) per frame.
  A native renderer must cache textures by content, not decode per upload or per draw.

## Method 0x030, read (gfx/tools/vudis.py <iso> 0x30 0xe7)

What the plain draw method computes; the native vertex shader has to do the same. VU data memory (qword addresses):
60 `vf21` (ambient colour, xyz; w becomes the fog scale), 61 `vf22` (diffuse colour scale, w = GIF/prim word), 62
`vf23` (colour maximum), 63-65 the light-direction matrix (3 rows), 68-71 (a second matrix, loaded with each new
object), 82-83 constants from the init routine (fog near 1600 / far 1800, 255, the XYZ clamp 1.28 / 3000 / 1.1).

Each batch (at VIF's double buffer, `xtop`): a header qword: x = vertex count (bit 15 set: more batches follow, loop),
z < 0 = the skinned loop, w = the object's matrix block address (0x7FFF: same as the batch before). Matrix block:
qwords 0-3 the local-to-screen matrix, 4-6 the normal matrix (multiplied by the light-direction matrix on load).
Then the GIF tag, copied to the output, and per vertex 3 qwords in: ST (12.4 fixed, `itof12`), normal (integers),
position (integers). Per vertex out (3 qwords, then one `xgkick` per batch):

- position: p = M * (x, y, z, 1); q = 1 / p.w; XYZ = (p.xyz * q) to 12.4 fixed (`ftoi4`), clamped against the w row;
- colour: c = max(0, Lmat * Nmat * n) * diffuse + ambient, clamped to the maximum, to integers (`ftoi0`);
- fog: f = clamp(fogscale - k * p.w) into XYZF's F;
- texture: STQ = (s, t, 1) * q.

The skinned loop (0x09D-0x0E0) reads a weight pair per vertex and blends two matrices' results.

## Method 0x1A4, read

The same transform, colour, fog and texture as 0x030, plus:

- a clip test per vertex: p2 = M2 * (x, y, z, 1) with the second matrix (qwords 68-71), `clipw` against two w bounds
  (the constant at 82 and one derived from p2.z), the last three vertices' flags combined (`fcand 0x40f`); when a
  triangle of the strip fails, its third vertex gets the ADC bit (0x8000) in XYZF, so the GS does not draw that
  triangle. **The PS2 drops whole triangles, it does not clip them**: a native renderer must drop the same ones (a
  per-triangle test), not let the GPU clip, or the screen edges differ;
- the transformed positions are written back over the input (the skinned path too);
- after the batch, word 90 of VU memory: when not 0, a second pass at that address (`jr`), e.g. 0x35C.

The skinned loop (0x211-0x26F) is 0x09D's with the clip test.

## The clipper (0x35C-0x57C), read

Entered after 0x1A4 (vi11 = 0) and 0x274 (vi11 = 1) when VU word 90 is set, from the state the main loop leaves
(vi12 = the packet, vf21/vf22/vf23, the clip register). Per batch of the packet:

- the packet's vertices are rewritten from the main loop's write-backs (STQ.w = the next vertex's input address):
  STQ <- (s, t as floats, the raw z, address), RGBA <- ITOF0 of it, XYZF <- p2 with p3.w;
- each vertex with ADC in its F word (a culled triangle) starts a polygon of its triangle's three vertices, copied
  to a buffer at 0x16B / 0x32B (double-buffered by the packet's address), and the polygon goes through six
  Sutherland-Hodgman stages, one per plane: z against vf24 = mem82 (0x39C, 0x3DC), then x and y against 1.28 * w
  (vf24.x / vf24.y: 0x41C, 0x45E, 0x4A0, 0x4E2). Each stage walks the edges with CLIPW + FCAND / FCSET / FCOR on the
  clip register and cuts an edge with Q = 1 / (d0 - d1) (MULAw / MSUBw, MULq), keeping the vertex count in vi07;
- the result is transformed and emitted at 0x510-0x575: clip matrix vf16-19 (vi11 = 0: reloaded from 68-71) or,
  on the lit path (vi11 = 1, 0x548), the height-fog matrix 86-89 too; fog, XYZ (FTOI4), colour; the GIF tag is
  word 81 + 8 in PRIM (a fan), its NLOOP the vertex count with EOP (ISW at 0x540 / 0x56F), XGKICKed from 0x51.

Tried (December 2026): its packet rewrite loop in C with the per-triangle clipping handed to the translation from
0x382 to 0x576 (`hle_clipper`, committed: exact, little faster: the clipping is the cost); and a timing-free "lean"
executor for the clipping (same exact arithmetic, no stalls or flag queue; every FCAND/FCOR there is at least 4
pairs after the last CLIP/FCSET, every Q read 7 or more after its DIV): exact, but no faster than the translation
(its cost is the arithmetic, not the timing), so dropped. A speed-up needs the stages written by hand in vector C as
the main loops are. Measured need: in battles the VU1 worker is ~82% busy (the bottleneck) and ~86% of it is the
translated clipper. Plan: a build-time generator (gfx/vu1x/gen_vu1clip.py) turning 0x382-0x575 into straight C:
one statement per instruction on local registers (both units read before either writes; branches with delay
slots; clip flags and Q immediate, valid by the check above; MAC/status not kept), fast SSE arithmetic with a cheap
overflow mark; per triangle, registers and the buffer area snapshotted and kicks deferred, so a triangle with an
overflow is put back and clipped by the translation instead. Ported to C bit-exactly it would end the microprogram's use on the board and in battles (with 0x0E8 and the skinned
loops of 0x1A4/0x274, which are rare): the open item after the GPU step's groundwork.

## Design

Layers, from the game down; only the last one knows a graphics API:

1. **Game hooks** (gen/rules.json `mod_hooks`-style patches, or runtime replacements of the library functions) at the
   level where the game still knows what it draws: `ExSortPrim*` and the text/window calls for 2D, the model draw
   entry (RhModel/SzModel) for 3D. A hook records into the draw list instead of building GS packets; with the native
   path off the game is untouched (the exact renderer stays the reference and the fallback).
2. **Draw list** (`render/`, plain C, no platform types): a frame's ordered commands: set render state (blend, alpha
   test, depth test/write, fog, scissor, filter), bind texture (a handle from the texture cache), draw quads/triangles
   (screen-space 2D, or model vertices + matrices for 3D), render-to-texture passes for the screen effects. The
   states mirror what the census found, nothing more.
3. **Texture cache** (plain C): the game's images and palettes, decoded once from the PS2 formats (T4/T8 + CLUT,
   CT16/CT32) to RGBA, keyed by content hash, so per-frame re-uploads cost a hash, not a decode.
4. **Backend** (one file per API): executes a draw list. First `render/backend_d3d11.c` (the window and device we have).
   Later backends (OpenGL/GLES, Vulkan, Metal) implement the same small interface; nothing above changes.

Checking: every step compares pictures against the exact renderer (the survey scripts and scenarios with `--shots`,
pixel difference per screen), as the fusion tint was checked.

## Done so far

- `gfx/vu1hle.h`: methods 0x030 and 0x1A4 in C, bit-identical to the microprogram (the 0x1A4 clipper at 0x35C still
  runs in the microprogram, handed the state the main loop leaves). Checked with `DOTR_VU1HLE=verify` (every batch,
  board scenario: 0 differences) and `verify:200` over `tests/padscripts/continue_to_duel.txt` (title, menus,
  Continue, campaign map, a duel: ~3,100 batches, 0 differences, 0 declined); screenshots bit-identical. Board: VU1
  instructions still emulated per field 1.8 M -> 0.22 M, VU1 time 7.2 -> 4.0 ms per field.
- The GS worker's per-primitive work (perf per thread on the board, `toolchain/perfthreads.py`): no state copies
  per primitive in fast.c, no buffer-table lookups for GPU-drawn primitives, texture ranges once per state, and
  runs of ST/RGBAQ/XYZF2 vertices taken whole by the parser (`gs_packed_412`): the worker's share 33% -> 26%,
  pictures bit-identical.
- Board, uncapped (`--fast`), everything above in both: VU1 draw methods in C off / on: 104.9 / 132.6 fields per
  second, total CPU 25.8 / 21.7 ms per field (all threads, task-clock). No thread is saturated any more on the Deck
  (GS worker ~85%, VU1 worker ~73%, game ~55% busy; GPU ~60%): on a 2-core PC the total is what counts.
- Tried and dropped: skipping uploads that change nothing in GS memory (DOTR_UPLOAD_STATS showed ~75% of the
  board's upload chunks do change it: the game streams different textures through the same small texture area of
  GS memory for each model, so an address-keyed cache cannot keep them). What would help: a texture cache keyed by
  content (decoded copies found again by the data's hash), as PS2 emulators do.
- More CPU work off the board (all bit-identical): a GIF run's triangles to the fast renderer in one go
  (gs_fast_tris: each vertex converted once, one state resolve, one dirty box: 129 -> 138 fields/s), the VU0
  interpreter inlined into the generated VU0 functions, and 0x030 sped up (a per-run cache of each bone's prepared
  matrices for the skinned loop, one overflow test per vertex, direct output writes: ~2.3 us per run against the
  microprogram's ~8). Board CPU now 20.7 ms per field (from 25.8 before the C draw methods).
- Where the board's time is now (perf, uncapped): VU1 worker: VIF unpacking ~25%, the C draw methods ~25%, the 0x1A4
  clipper still in the microprogram ~18% (it nearly always has work: the "phantom" first test marks the first two
  vertices of most runs, since vi02 is the last F word after a clipper run); GS worker: texture uploads ~22%, the
  fast renderer's triangles ~13%, the GIF runs ~8%, driver/D3D calls ~24%.
- Battles use only the lit pair, 0x0E8 and 0x274 (0x274 is 90-97% of their VU1 work). 0x274 is 0x1A4 plus a
  height fog (h = M(86-89) * p3 with p3.w; fog = max(min(depth fog, vf06.w) + min(c83.y - h.y * c83.x, 0), 0)), the
  clip matrix reloaded from memory with every vertex, vf31.xy = c83.xy, and the same clipper entered with vi11 = 1
  (its lit path). Done in C as hle_m1a4(lit): verify over three battle animations 503,808 runs, 0 differences;
  12-animation sweep, mean frame 21.9 -> 17.6 ms. Its skinned loop (few runs) and 0x0E8 (3-10%) still run in the
  microprogram.
- The clipper's per-triangle part as generated C (gfx/vu1x/vu1clip.py, the plan above; DOTR_VU1HLE_CLIPX=0 turns it
  off): battle sweep 1-12 mean frame 17.6 -> 12.2 ms. Verify: battles 1-3 in full (503,808 runs), 4-60 one run in 7
  (974,848 checked), the play path one in 50 (12,288): 0 differences. Board: ~3% fewer instructions per field; at
  60 Hz 1-2% less CPU, but uncapped ~3% fewer fields/s, with the cores at a lower clock (power limit suspected, not
  shown). vf0 is read through a volatile: the compiler folded x * 1.0 and denormals were not flushed.
  Still in the microprogram: 0x0E8, 0x580/0x6D4, the skinned loops of 0x1A4 and 0x274.
- All of the above is still the PS2 pipeline on the CPU, made cheaper. What follows is the native renderer.

## The native renderer (renderer=native, or DOTR_NATIVE=1; off by default)

A renderer of its own: the emulating GPU renderers (`gfx/gpu/`) are not started. `render/` is the portable part: `nr.h`
(what to draw: textured triangles in a small drawing state, models with their matrices, light and fog; textures by content;
targets; the TV picture), `nr.c` (batches, the texture store) and one backend, `nr_d3d11.c` with `nr.hlsl`. Another graphics
API means another backend file. It needs what Direct3D 10 hardware has (feature level 10.0, shader model 4;
`DOTR_NATIVE_LEVEL=10` asks for just that), where the emulating ones need rasterizer ordered views and double-precision shaders.

- **2D** (`gfx/native2d.c`): the game's two 2D writers put a marker in front of their registers (gen/rules.json `mod_hooks`
  "native": A+D register 0x7F, which nothing else uses). It travels through the game's draw lists, so the order against
  the 3D is the game's. The registers after it are taken together as a shape (sprites, strips, fans, lines, points). What
  comes without a marker (the library's clears) is taken a primitive at a time.
- **Models** (`gfx/native3d.c`): a VU1 run of any of its six draw methods is not computed. Its raw vertices and VU
  memory 0-89 (matrices, light, fog) are copied into a record and a marker takes its place in the stream; the GPU
  transforms, lights, fogs and clips. Always smooth-shaded strips, 16-bit values, at most 8 bones, up to 7 influences a
  vertex. 0x0E8 and 0x274 add the height fog, 0x580 and 0x6D4 a point light (the stone circle's flash). Nothing of the VU1
  program runs any more after its start-up (`DOTR_VU1_STATS`). Fog is per pixel: the PS2's clipper works it out again where
  it cuts a triangle; interpolated from behind the camera it tinted the battles' light shafts.
- **Memory** (`gfx/native_mem.c`): the game says where it draws and what it samples by address in the GS's 4 MB. That memory
  is `gs_vram`, plain CPU memory, where uploads go; what is drawn goes into targets of the renderer's own, one for each
  buffer the game uses. For every 256-byte block one of them has the newest contents, and a version says whether a target's
  pixels there still count. Pixels cross over only when the other side needs them: a target is loaded where it is drawn
  into or sampled out of date (not under the game's clears), `gs_vram` is read back where it is read. In the steady state
  of every screen neither happens, and in the battles almost never.
- **Textures** are decoded from `gs_vram` and kept by content hash (per block, hashed again only when written), up to 128 MB
  or what the last two frames used. Pictures drawn before are sampled from their target, past the right edge too (the PS2's
  memory goes on in the next page row: the shaking and zooming effects sample a little beside the picture).
- **The TV picture** is one draw that lays the displayed targets over each other.
- **What it has no word for** goes to the exact CPU renderer, into `gs_vram` (`nat_cpu_draw`): destination alpha tests, alpha
  tests that keep some writes, real mipmaps, masks of part of a channel, blends by the target's alpha. Nothing in the 681
  battle animations, menus, campaign or duels tried needs it.

Tools: `DOTR_NATIVE_STATS=<fields>` (what was drawn, the loads and read-backs, each kind of state not handled),
`DOTR_NATIVE_TRACE=1` (each crossing and who needed it), `DOTR_NATIVE_DUMP=<from>-<to>` (every 2D shape of those fields).

Checked by running the same input with it off and on and comparing pictures:

| screens | pixels that differ | by |
|---|---|---|
| logos, title, menu, story | 0-0.1% | one 5-bit step |
| campaign, dialogue | 2-3% | one step |
| duel board | 0.5-1.5% | one step; antialiased lines' edge pixels more (sampled on the line, not up to half a pixel off) |
| slot machine | 9% (45% in its fade) | one step |
| battles | 20-55% | one step (fog and light rounding; mean under 1 of 255) |

Speed (Steam Deck, uncapped): board scenario about 127 fields/s emulated, 245 native; CPU over all threads 21.8 -> 11.4 ms a
field. All 681 battle animations: median frame 7.3 ms (the emulating renderer's sweep: 22 ms).

## Effects that were wrong in every renderer (found by this one's checks)

The battle modules' effects build their packets on the stack, and some are declared smaller than what is stored in them:
the library puts blend, texture (two words) and clamp behind the vertices. The PS2's stack had the room.

- `gen/stackslack.py` pads such locals, but skipped those whose name a macro of the file uses: 428 packets in 110 modules.
  Their blend mode was whatever another local left there (Larvae Moth's silk: lines in random blends, most of them slow).
  Now renamed by a macro of their own, and the padding is 32 bytes (a clamp fell past 16: Robotic Knight).
- 14 modules have the packet's texture words as two separate locals in the decompiled C, right behind the packet on the
  PS2 and elsewhere on the PC: the effect drew a left-over texture instead of the picture of the screen (Robotic Knight turning
  to glass). `gen/rules.json` source_patches.

The battle sweep's defender has no model, so what asks for its picture gets none (TEX0 0): the sweep's doing, not the game's.

## Steps

1. Draw list + texture cache + D3D11 backend, empty hooks; switch `DOTR_NATIVE=1` (off by default).
2. 2D: note that the game writes its 2D primitives as GS register lists itself (exprim's sources are GIF-tagged
   register data; textures are GS memory addresses), so native 2D means reading those lists plus the texture cache
   keyed by the game's uploads. exprim sprites/strips/fills, text, windows: title art, menu, dialogue, name entry, board UI. Compare per screen.
3. Models: methods 0x030 and 0x1A4 first (everything up to and including the board), checked against the
   interpreter batch by batch (same GS vertices out for the same VU memory in), then 0x580/0x6D4, the lit ones last
   (battles). The RhModel/SzModel draw: vertices to GPU buffers once, transform and fog in a vertex shader: the menu and
   dialogue backdrops first, then the board, then the battles.
4. Screen effects (blur, soft focus, frame to texture) as render-to-texture passes, when a screen uses them.
5. Retire the VU1 and GS emulation for what the native path covers.

## Where it stands (2 December 2026), and later ideas

All steps are done behind `renderer=native`, off by default. Put off for another day:

1. Higher internal resolution, as a setting: the picture is still 640x448, scaled up. The targets are the renderer's own now; what is
   left is a scale in `nr.h`'s targets, the shaders' places and offsets, and scaled copies where pixels cross to `gs_vram`.
2. 60 fps or more at the same game speed: the game steps once per frame, so draw pictures between two steps by
   interpolating the models' matrices and the camera (about one game step of delay; match models between steps, do not
   blend across camera cuts). Not tried.
3. HD textures: not looked into; textures are already kept by a hash of their content, which could name replacements.
4. Vertices are still unpacked into VU memory first; the model files' data is referenced in place and could stay on the GPU.

Open: Rhaimundos of the Red Sword's battle (39 ms average on the Deck: about 140 million blended pixels a frame, the GPU's limit);
the half-second frame in Gaia The Fierce Knight's battle; play testing by hand before native becomes the default; weak PCs
not tried.
