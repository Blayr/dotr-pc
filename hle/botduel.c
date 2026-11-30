/*
 * Bot duels, game side (runtime/botduel.c has the rest): once the game has loaded (logos showing), the main loop
 * starts a duel the way the Custom Duel menu does (main_041.c): each side gets a built-in deck (by default one of
 * the three Custom Duel decks) and the computer duelist that belongs to it, then SzGame_Push(1, 1).
 */
#include "hle.h"

int rt_bot_choice(int *deck0, int *deck1, int *duel0, int *duel1, int *map);
int rt_bot_human_side(void);   /* --scenario: the side pad 0 plays, -1 none */
void rt_scn_profile_deck(int side);   /* --scenario: its cards into the deck (runtime/scenario.c) */

#define BOT_START_FRAME 400      /* the boot's file loads are done by then (the Konami logo is up) */

void animsweep_tick(void);   /* runtime/animsweep.c: DOTR_ANIM_SWEEP */

/* called by Main_LoopProc every frame before SzGame_ModeAct (gen/rules.json) */
void rt_bot_tick(void)
{
    static int started;
    int d0, d1, c0, c1, map;
    animsweep_tick();
    if (started || rt_vblank_count() < BOT_START_FRAME || !rt_bot_choice(&d0, &d1, &c0, &c1, &map)) return;
    started = 1;
    SzData_SetupFromConstDeck(0, d0);       /* built-in decks 0..50 (the Custom Duel decks are 48-50) ... */
    SzData_SetupFromConstDeck(1, d1);
    rt_scn_profile_deck(0);
    rt_scn_profile_deck(1);
    SzGame_SetMenuNum(2, 0);
    SzGame_SetMenuNum(1, map);
    SzGame_SetMenuNum(3, 1000 + c0);        /* ... and their computer duelists */
    SzGame_SetMenuNum(4, 1000 + c1);
    if (rt_bot_human_side() >= 0)           /* a human seat (--scenario): pad 0, as the menus enter a player */
        SzGame_SetMenuNum(3 + rt_bot_human_side(), 1100);
    /* per-side bits (the campaign sets both to 3, the Custom Duel menu takes them from its options): with them 0 the
     * hand screen shows every card as '?', as it does for a computer's hand */
    SzGame_SetMenuNum(28, rt_bot_human_side() >= 0 ? 3 : 0);
    SzGame_SetMenuNum(29, rt_bot_human_side() >= 0 ? 3 : 0);
    SzGame_Push(1, 1);
}
