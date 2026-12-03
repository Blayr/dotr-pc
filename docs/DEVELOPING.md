# Developing DotR-PC

## Runs without a window

    DotR.exe --boot --headless [--fast] [--frames N] [--shots K] [--wav out.wav] [--iso disc.iso] [switches below]

- `--headless`: no window; without `--shots` nothing is drawn (the GS state is kept, fast).
- `--fast`: no real-time pacing: fields (vblanks) come as fast as the game runs. Deterministic: the same run gives
  the same result on any PC (whole fields only; every local starts at zero in the generated code).
- `--frames N`: stop cleanly after N fields (exit 0).
- `--shots K`: draw, and save the displayed picture every K fields as `shots\frame_NNNNN.bmp` next to the exe.
- `--wav file`: record the sound.
- `--selftest`, `--rc-check`: the windowless checks (see BUILDING.md).
- `DotR-PC.ini` next to the exe: `renderer=fast|native|accurate|exact`, `gpu_stepping=direct|exact`, `iso=<path>`, `saves=<folder>`.

Exit codes: 0 fine, 1 a start-up problem, 3 crash, 4 hang (headless), 5-7 bot-duel stops (below), 8 a pad-script
timeout.

## Developer switches (developer builds; `build.cmd Package` leaves them out)

- `--debug-menu`: after the memory-card check the game opens its own developer menu ("PREVIEW": card duel, 3D battle,
  deck building, 3D view, trade, Custom Duel, title, campaign, slot machine, BGM/SE tests).
- `--bot-duel <seed>`: a computer-vs-computer duel straight from boot, deterministic per seed, with a log
  (`--bot-log file`): one line per turn (life points, a hash of the duel state), the result, and the game thread's CPU
  time per field. `--bot-decks a,b` (the three Custom Duel decks 0-2), `--bot-const a,b` (any built-in deck 0-50),
  `--bot-duelists x,y`, `--bot-map n`, `--bot-com id`, `--bot-pad0` (seat 0 played by pad 0), `--bot-trace`.
  Exit 5: no new turn for 20 game minutes; 6: an impossible state; 7: the duel never started.
- `--auto-duel [id]`: in every duel (campaign, Custom Duel, ...) each human seat is played by the game's own AI (the
  opponent's duelist, or AI `id`).
- `--pad-script file` (port 0), `--pad-script2 file` (port 1): scripted controllers. Lines (`#` = comment):

      <frame> <buttons>              hold buttons from that field on ("-" = none; names joined by '+')
      press <buttons> [n]            hold n fields (default 6), then let go 6
      hold <buttons> <n>             hold n fields
      wait <n>                       n fields
      wait mode <m>                  until the game mode is m (1 duel, 10 title, 11 campaign map, -1 developer menu)
      wait dialog | wait nodialog    until a dialog or story text window is (not) shown
      wait turn me                   until it is this port's side's turn in a duel
      press <buttons> until mode <m> press repeatedly until the mode is m
      log <text>                     a line in DotR-PC.log
      end                            stop the run (exit 0)

  Any wait takes `timeout <n>` (fields, default 3600); a timeout ends the run with exit 8 and a line naming the
  script, line and game mode. Buttons: cross circle square triangle up down left right l1 r1 l2 r2 l3 r3 start select.

Environment variables for digging (all `DOTR_*`; grep `getenv` for the full list), for example:
`DOTR_BOT_DUMP=1|2` (duel-state dump at the end / every turn), `DOTR_BOT_WATCH=<addr>` or `*<ptr>+<off>` (hardware
write watch on PS2 memory, logs each writer), `DOTR_REPORT_AT=<field>` / `DOTR_CRASH_AT=<field>` (test report /
crash), `DOTR_GAME_PROFILE`, `DOTR_GS_CENSUS`, `DOTR_TRACE_GFX`, `DOTR_SND_TRACE`, `DOTR_IOP_TRACE`, `DOTR_FP_TRACE`.

## Duel scenarios

`--scenario <file>` boots straight into a duel set up from a text file (`scenarios/*.txt`; format at the top of
`runtime/scenario.c`): the board's units (face up/down, attack/defence, "fused"), the top of each deck (the first five:
the opening hand), life points, the human seat (`human 0|1|none`, pad 0: the controller in a window, or
`--pad-script`), the board cursor and camera. Cards by number or name (`Blue-Eyes_White_Dragon`; a `#` starts a
comment, so `#1` names need the number). The log lists what was put where, the hands, and the fusions possible among
side 0's scenario cards. Pacing is normal (no `--fast`), so a window shows it as played:

    DotR_GUI.exe --scenario scenarios\full_board.txt
    DotR.exe --boot --headless --scenario scenarios\fusion_hand.txt --pad-script my.txt --shots 60

On the board only the leaders and the unit under the cursor (picked up, moving) show their 3D models; the rest lie as
cards, as in the game.

`DOTR_SLOT_TEST=1` opens the Graveyard's slot machine (game mode 15) right after the boot, with 16 reel cards, for
checking its drawing without playing a campaign up to it (pair it with `DOTR_GFX_CAPTURE_AT` for captures).

## Measuring battle animations

`DOTR_ANIM_SWEEP=<from>-<to>` or `=<n>,<n>,...` with `DOTR_RENDERER=gpu` plays card list entries' battle animations
and writes `Logs\DotR-PC-animsweep-*.csv` (frame times, VU1, float traps). For frame times, run alone and at normal
pacing (`--boot --headless`, no `--fast`) with nothing else using the GPU (`nvidia-smi` near 0% beforehand): with
`--fast`, several runs at once, or a game or video on the same GPU, the worst frames come out many times too long.
`DOTR_PROFILE=1` keeps fields over 100 ms apart and samples the GS worker thread too; `DOTR_GPU_STATS=2` logs each
field's primitives and pixels (and GPU timestamps, which also count time the GPU waits for commands: compare frame
times, not those). For the GPU renderer's own speed, capture a frame (`DOTR_REPORT_AT=<field>` writes a report with
`gs-capture.gcap`) and replay it: `DOTR_RENDERER=gpu DOTR_REPLAY_LOOPS=15 gfxreplay <capture> out.bmp` (GPU time per
frame), `DOTR_GPU_CHECK=1 gfxreplay ...` (the GPU against the exact renderer).

November 2026, GTX 1660, quiet machine: every monster animation's worst frame is under about 105 ms and the averages
are 33-46 ms. The heaviest drawing (Rhaimundos of the Red Sword: ~2,000 blended sprites, ~140 million pixels in one
field) replays in 37 ms on the GPU renderer. The slowest averages (Fiend's Hand, Gear Golem, Aqua Dragon, Two-Headed
King Rex: 43-46 ms) are CPU-bound, mostly VU1 (up to 61 ms in a frame); the GPU is under 50% busy. Earlier reports of
0.2-1 s stalls on Space Megatron, Rhaimundos, Pumpking and Hoshiningen were other programs on the GPU.

## Measuring card effects

`DOTR_EFFECT_SWEEP=all` (or `<from>-<to>`, `<n>,<n>,...`: card numbers) with `--scenario scenarios\effect_board.txt`
runs every card effect on a duel board, one at a time, and writes `Logs\DotR-PC-effectsweep-*.csv`: per card its kind,
its effect entry, the effect messages that ran, frames, worst and average frame, VU1, float traps, and the board after
(units per side, life points). Slow or unfinished ones go to `Logs\DotR-PC-issues.txt` too.

How each kind is set off (runtime/effectsweep.c): flip-effect monsters, magic and rituals are put face down in front of
side 0's leader and opened as a player opens a card in place (rituals get their three tributes on the board first);
power-ups are moved onto side 0's monster (the end of a move: equip); traps are put next to one of side 1's monsters,
which side 0's monster then attacks (the trap-A check, then the battle and the traps it sets off). A card whose effect
needs something the board lacks finishes with "none" in `effects_run`. Add `--fast` for unpaced frame costs (slow over
25 ms), leave it out to watch at the game's speed.

The first full run found Raigeki's strike never ending in the port (a variable the original read uninitialised;
rules.json).

December 2026, Steam Deck, `--fast`, every effect slot (512 runs, `captures/effectsweep/effectsweep-final-*.csv` locally):
all finish, none hangs. Seen doing something on the board: all 123 flip effects, magic (69), power-ups (49), rituals
(24), traps (29), standby nature effects (13) and destruction effects (39), and 15 of 36 continuous effects. Some need
their situation staged from the entry: Man Eater destroys monsters on terrain 0 (search range 20: terrain = range - 20),
Hinotama Soul destroys magic and traps around the square of the battle it lost, not its own.
Battle effects (45) act inside the battle's sums, so each is fought twice, the second time with its entry blanked
("attack-plain", column vs_without_effect): all 45 differ (class 5 against an opponent it loses to, terrain painters
on another terrain, class 1 against an opponent with bonuses to strip).
Continuous rules the board does not show are checked by asking the game's own question for that rule (`rule_answers`:
the function that reads it) with the rule on and again blanked, column vs_without_effect: all 20 that the game reads
change the answer (spellbinding chains, Lord of D.'s resistance, Celtic Guardian against take-control, the heal/burn
changes, movement range, summon power, Tainted Wisdom's attribute display, Timeater and Ancient Jar on the end-phase
countdown, Maha Vailo's power-up bonus, Temple of Skulls, Ancient Tree). Shapesnatch's rule class (0x52) is read by no
code; its stat copy is keyed on its card number instead (Ta_GetParamOfs, 0x2A3), checked directly: the enemy leader's
stats in attack position, its own leader's in defence position. Passive entries are
listed, not run. Median frame 15 ms; the worst single frames, 57-72 ms, come and go between runs. Cards are judged by
their effect entries in the game's tables, not their English text (Barrel Dragon's text does not match what it does).

## Logs and reports

- `DotR-PC.log` next to the exe (the current session) and `Logs\DotR-PC-<time>.log` (the last 20 sessions).
- `Reports\<time>-<kind>\` (the last 20): made by a crash, a hang, F12 in the window or L3 + R3 clicked together on the pad
  left. `REPORT.txt` starts with a plain sentence (what the game was doing, names read from the player's disc), then
  the game state, the call path for crashes and hangs, the last 60 seconds of events; plus `picture.png` and a GS
  capture (`gs-capture.gcap` / `gs-state.gcap`), which `gfxreplay` replays.

## The gate (run it before you send a change)

    tools\gate.cmd build\Release\bin

On a scratch copy: self-test, rc-check, the unit tests, the picture replays (`tools/gate/pictures.cmd`; they need
references made from your own disc), and three bot duels (seeds in `tools/gate/m1g-baseline.txt`) compared with the
baseline: winner, turns, life points, frames, state hash, and the game thread's CPU time per field (fails above
1.5x). Exit 0 OK, 2 duel results differ (allowed only with the reason, and where play changed, the oracle agreeing),
1 failed. The baseline was recorded on the maintainers' PC; record your own once if your timings differ.

## The oracle

`recomp/` can run the game's original MIPS code beside the native port function by function (`cmake -DDOTR_ORACLE=ON`
builds, `recomp/oracle_sweep.py`): every difference is a bug or known noise. See `recomp/README.md`.

## The generator

`gen/porter.py` reads the decompilation snapshot (`gen\decomp`) and writes `gen\out`. Its fixes to the decompiled C
live in `gen/rules.json` (each with its reason); EE struct layouts are checked against the PS2 compiler's by
`gen/bflayout.py`. Never edit `gen\out` by hand.
