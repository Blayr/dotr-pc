/*
 * mods/battle_flip.c - mod "battle_flip" (DotR-PC.ini: mod_battle_flip=1): Cross held on either controller as a battle
 * starts flips the saved Monster Battle setting (show / abbreviate) for that battle only. Blayr's
 * InvertMonsterBattleWithButtonPress for the DotR modding tool. Off unless turned on (mods/README.md).
 * Hook point: gen/rules.json mod_hooks (mod "battle_flip"), where the duel reads the setting as a battle starts.
 */
#include "mods.h"

int SzPad_Check(int port, int mode, int mask);

/* the setting the battle uses: the saved one, flipped while Cross is held when the mod is on */
int rt_mod_monster_battle(int saved)
{
    if (!mod_on("battle_flip")) return saved;
    return (saved != 0) ^ ((SzPad_Check(0, 1, 0x40) | SzPad_Check(1, 1, 0x40)) != 0);
}
