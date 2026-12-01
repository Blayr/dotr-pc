# Mods

Optional changes to the game, built into DotR-PC but **off unless you turn them on**. With every mod off the game
plays exactly as the PS2 game (the gate's bot duels check that). Turn one on with a line in `DotR-PC.ini` next to the
program:

```ini
mod_fusion_tint=1
mod_fusion_preview=1
mod_battle_flip=1
```

(or the environment variable `DOTR_MOD_<NAME>=1`, e.g. `DOTR_MOD_FUSION_TINT=1`; `0` turns one off again).

| mod | what it does |
|---|---|
| `fusion_tint` | A monster a fusion made in this duel has a violet card body, like the Fusion frame of the modern card game; its card detail window (Triangle) and picture frame too. A fusion's result is violet from the moment it appears, through chains of fusions. |
| `fusion_preview` | On your turn, while you pick cards to combine (in the hand, or moving a card onto another), a strip at the top of the picture shows each step as the game will work it out and the result with its ATK/DEF. |
| `battle_flip` | Hold Cross as a battle starts to flip the Monster Battle setting (show / abbreviate) for that battle only. Blayr's idea from the DotR modding tool. |

## How a mod is made

- **Its code:** one file here, `mods/<name>.c`. Every entry point asks `mod_on("<name>")` (`mods/mods.h`) and does
  nothing when it is off.
- **Its hook points:** where the game's code calls into the mod, listed in `gen/rules.json` under `mod_hooks` (each
  with the mod's name and why). `gen/porter.py` applies them to its generated code last, each exactly once, so a full
  regeneration keeps them and stops with a message when the game code under one has changed. A hook must leave the
  game exactly as it was while its mod is off.
- **The switch:** `DotR-PC.ini` `mod_<name>=1`, read by `runtime/dotr_main.c` into `DOTR_MOD_<NAME>`.

Developer helpers that ride along: `DOTR_FUSION_TINT_ALL=1` draws every monster violet (with `fusion_tint` on), and
`DOTR_UI_TRACE=1` logs what the human player's duel UI does (the trace `fusion_preview` was built from).
