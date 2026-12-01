/*
 * Duel scenarios: a bot duel set up from a text file, for testing one situation again and again (a full board,
 * a given fusion, a power-up, ...) instead of hoping a duel gets there.
 *
 *   DotR_GUI.exe --scenario <file>                     (a window: play it, or watch the computer)
 *   DotR.exe --boot --headless --scenario <file> --pad-script <script>
 *
 * The duel boots straight in as a bot duel does (runtime/botduel.c: no menus, fixed seed, a log). Side 0 is the
 * human seat (pad 0: the controller, or --pad-script) unless "side0 ai"; side 1 is the computer. Once the duel has
 * started (the first turn's hand screen or board), the file's units are put on the board and the life points set;
 * the "deck" lines go on top of the decks before the first draw, so the first hands are known.
 *
 * File (one command a line, '#' comment; a card is its number, 0x.. hex, or its name with '_' for spaces):
 *   seed <n>                      the duel's random seed (default 1)
 *   decks <a> <b>                 built-in decks 0..50 (default the Custom Duel decks from the seed)
 *   duelists <x> <y>              computer duelists (AI and portrait)
 *   map <n>                       the field (default 46)
 *   human 0|1|none                the side pad 0 plays (default 0; the campaign has the player on side 1); none: both
 *                                 sides are the computer ("side0 ai" is the same as "human none")
 *   lp <a> <b>                    life points
 *   unit <side> <card> <x> <z> [up|down] [atk|def] [fused]
 *                                 a monster (or magic/trap) on board cell x,z (0..6; side 0's leader starts at
 *                                 row 6 middle, side 1's at row 0); "fused": counts as a fusion's result (violet)
 *   cursor <x> <z>                side 0's board cursor (only the unit under the cursor shows its 3D model)
 *   camera <distance> <pitch>     the board camera around the cursor (the game starts at 200 0x2000)
 *   deck <side> <card> ...        the top of that side's deck, drawn first (the first five: the opening hand)
 *
 * State per side at 0x00317490 + side * 0x350 (gen/out/include/game.h DuelPlayer); SzDuel_AddUnit puts a unit as
 * the game does (slot, 3D model, card); its status byte 0x57: 0x04/0x10 face up, 0x08/0x20 defence; 0x54/0x55 the
 * open/defence animation rates (255 = done); 0x4F/0x51/0x53 the 3D model's control mode, goal and rate.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "runtime.h"
#include "hle_rt.h"

#define DUEL      0x00317490u
#define SIDE(s)   (DUEL + (uint32_t)(s) * 0x350u)
#define ACT       (*(volatile uint8_t *)(uintptr_t)(DUEL + 0xD57))

const char *rt_card_name(int card, char *out, int cap);   /* runtime/report.c */
void *SzDuel_AddUnit(int side, int x, int z, int card, int leader);
void rt_fusion_mark(void *unit, int card);                /* mods/fusion_tint.c (a scenario can place a fusion-made unit) */

typedef struct { int side, x, z, up, def, fused; char card[48]; } scn_unit;

static int s_on, s_placed, s_lp[2] = { -1, -1 }, s_cursor[2] = { -1, -1 }, s_cam[2] = { -1, -1 };
static scn_unit s_units[24];
static int s_nunits;
static char s_deck[2][40][48];
static int s_ndeck[2], s_deck_done[2];
static char s_path[MAX_PATH];
static unsigned s_placed_at, s_next_at;
static int s_next;
static uint8_t *s_made[24];
static int s_nmade;

int rt_scn_on(void) { return s_on; }
int rt_scn_ready(void) { return !s_on || s_placed == 2; }   /* the file's board is up (runtime/effectsweep.c) */

/* a card from the file: a number, or a name ('_' for spaces, case and punctuation ignored); -1 unknown */
static void squash(const char *in, char *out, int cap)
{
    int n = 0;
    for (; *in && n < cap - 1; in++) if (isalnum((unsigned char)*in)) out[n++] = (char)tolower((unsigned char)*in);
    out[n] = 0;
}

static int card_of(const char *t)
{
    char want[64], name[96], have[96];
    int c;
    if (isdigit((unsigned char)t[0])) return (int)strtol(t, NULL, 0);
    squash(t, want, sizeof want);
    for (c = 0; c < 854; c++) {
        if (!rt_card_name(c, name, sizeof name)) continue;
        squash(name, have, sizeof have);
        if (!strcmp(have, want)) return c;
    }
    hw_log(1, "scenario: no card named %s", t);
    return -1;
}

/* --scenario <file>: read it; the bot duel's settings come back (decks/duelists -1 = default) */
int rt_scn_load(const wchar_t *path, unsigned long long *seed, int deck[2], int duelist[2], int *map, int *human)
{
    FILE *f = _wfopen(path, L"r");
    char line[512];
    int ln = 0;
    if (!f) { con_printf("DotR-PC: cannot read scenario %ls\n", path); return 0; }
    snprintf(s_path, sizeof s_path, "%ls", path);
    *human = 0;
    while (fgets(line, sizeof line, f)) {
        char *tok[48], *p = line, *h = strchr(line, '#');
        int n = 0;
        ln++;
        if (h) *h = 0;
        while (n < 48 && (p = strtok(n ? NULL : line, " \t\r\n")) != NULL) tok[n++] = p;
        if (!n) continue;
        if (!_stricmp(tok[0], "seed") && n > 1) *seed = _strtoui64(tok[1], NULL, 0);
        else if (!_stricmp(tok[0], "decks") && n > 2) { deck[0] = atoi(tok[1]); deck[1] = atoi(tok[2]); }
        else if (!_stricmp(tok[0], "duelists") && n > 2) { duelist[0] = atoi(tok[1]); duelist[1] = atoi(tok[2]); }
        else if (!_stricmp(tok[0], "map") && n > 1) *map = atoi(tok[1]);
        else if (!_stricmp(tok[0], "side0") && n > 1) *human = _stricmp(tok[1], "ai") ? 0 : -1;
        else if (!_stricmp(tok[0], "human") && n > 1) *human = !_stricmp(tok[1], "none") ? -1 : atoi(tok[1]) & 1;
        else if (!_stricmp(tok[0], "lp") && n > 2) { s_lp[0] = atoi(tok[1]); s_lp[1] = atoi(tok[2]); }
        else if (!_stricmp(tok[0], "camera") && n > 2) { s_cam[0] = (int)strtol(tok[1], NULL, 0); s_cam[1] = (int)strtol(tok[2], NULL, 0); }
        else if (!_stricmp(tok[0], "cursor") && n > 2) { s_cursor[0] = atoi(tok[1]); s_cursor[1] = atoi(tok[2]); }
        else if (!_stricmp(tok[0], "unit") && n > 4 && s_nunits < 24) {
            scn_unit *u = &s_units[s_nunits++];
            int i;
            memset(u, 0, sizeof *u);
            u->side = atoi(tok[1]) & 1;
            snprintf(u->card, sizeof u->card, "%s", tok[2]);
            u->x = atoi(tok[3]); u->z = atoi(tok[4]); u->up = 1;
            for (i = 5; i < n; i++) {
                if (!_stricmp(tok[i], "down")) u->up = 0;
                else if (!_stricmp(tok[i], "up")) u->up = 1;
                else if (!_stricmp(tok[i], "def")) u->def = 1;
                else if (!_stricmp(tok[i], "atk")) u->def = 0;
                else if (!_stricmp(tok[i], "fused")) u->fused = 1;
            }
        } else if (!_stricmp(tok[0], "deck") && n > 2) {
            int s = atoi(tok[1]) & 1, i;
            for (i = 2; i < n && s_ndeck[s] < 40; i++) snprintf(s_deck[s][s_ndeck[s]++], 48, "%s", tok[i]);
        } else {
            con_printf("DotR-PC: scenario %ls line %d not understood: %s\n", path, ln, tok[0]);
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    s_on = 1;
    hw_log(2, "scenario: %s (%d units, decks topped with %d and %d cards)", s_path, s_nunits, s_ndeck[0], s_ndeck[1]);
    return 1;
}

/* a card the profiles know ("seen" and "passed", both sides): with no save loaded (a bot duel) every card is unknown
 * and the hand shows it as '?' (in memory only: bot duels never save) */
static void known(int c)
{
    int SzData_SetLookFlag(int side, int card, int on), SzData_SetPassFlag(int player, int card, int on);
    int k;
    for (k = 0; k < 2; k++) { SzData_SetLookFlag(k, c, 1); SzData_SetPassFlag(k, c, 1); }
}

/* hle/botduel.c, right after SzData_SetupFromConstDeck(side, ...): the scenario's cards go into the deck the duel is
 * built from (the duel loads the pictures of its 40 deck cards at the start: a card put in later shows the wrong art
 * or none), each in place of one from the end of the list (SzData_PullDeck slot, SzData_AddBag to the trunk,
 * SzData_PushDeck) */
void rt_scn_profile_deck(int side)
{
    int SzData_PullDeck(int player, int deck, int slot), SzData_PushDeck(int player, int deck, int card);
    int SzData_AddBag(int side, int owner, int card);
    int i;
    if (!s_on || side < 0 || side > 1) return;
    for (i = 0; i < s_ndeck[side]; i++) {
        int c = card_of(s_deck[side][i]);
        if (c < 0 || c >= 0x356) continue;
        known(c);
        SzData_PullDeck(side, 0, 39 - i);
        SzData_AddBag(side, 0, c);
        if (!SzData_PushDeck(side, 0, c)) hw_log(1, "scenario: side %d's deck did not take %s (at most 3 of a card)", side, s_deck[side][i]);
    }
}

/* SzDuel_DrawDeck (rules.json), before its first draw for a side: the scenario's cards (in the deck since
 * rt_scn_profile_deck) are moved to its top, in the file's order */
void rt_scn_deck(int player)
{
    volatile uint16_t *cards = (volatile uint16_t *)(uintptr_t)(SIDE(player) + 0x1E0);
    int i, j, moved = 0;
    if (!s_on || player < 0 || player > 1 || s_deck_done[player]) return;
    s_deck_done[player] = 1;
    for (i = 0; i < s_ndeck[player] && i < 40; i++) {
        int c = card_of(s_deck[player][i]);
        for (j = i; j < 40; j++)
            if (cards[j] == c) { uint16_t t = cards[i]; cards[i] = cards[j]; cards[j] = t; moved++; break; }
        if (j == 40) hw_log(1, "scenario: %s is not in side %d's deck", s_deck[player][i], player);
    }
    if (s_ndeck[player]) hw_log(2, "scenario: side %d's deck: %d cards moved to the top", player, moved);
}

/* every field once the duel has started (runtime/botduel.c): put the board up at the first calm moment (the first
 * turn's hand screen or board), as a list of what went where */
void rt_scn_tick(void)
{
    int i, act = ACT;
    char name[96];
    if (s_on && s_placed == 2 && rt_vblanks() == s_placed_at) {   /* what came of the units' 3D models */
        int SzModel_IsModelDisp(int index), SzModel_IsModelStandby(int index), SzModel_IsModelLoading(int index);
        for (i = 0; i < s_nmade; i++) {
            const uint8_t *r = s_made[i];
            hw_log(2, "scenario: unit %d.%u model %u: standby %d, loading %d, shown %d, status %02x, ctl %02x %02x %02x %02x %02x %02x",
                   r[0x44], r[0x45], r[0x46], SzModel_IsModelStandby(r[0x46]), SzModel_IsModelLoading(r[0x46]),
                   SzModel_IsModelDisp(r[0x46]), r[0x57], r[0x4E], r[0x4F], r[0x50], r[0x51], r[0x52], r[0x53]);
        }
    }
    {   /* DOTR_SCN_DUMP=<field>[,<field>]: the model slots of the board units (20..31) to the log (comparing ours with
         * a summoned unit's) */
        static const char *e = (const char *)1;
        extern void *ps2_gSzModel_ahModel[];   /* modelSlots (gen/out/renames.txt) */
        if (e == (const char *)1) e = getenv("DOTR_SCN_DUMP");
        if (e) {
            const char *q = e;
            while (q && *q) {
                if ((unsigned)atoi(q) == rt_vblanks()) {
                    int m, k;
                    for (m = 20; m < 32; m++) {
                        const uint8_t *o = (const uint8_t *)ps2_gSzModel_ahModel[m];
                        char line[2 * 0x40 + 1];
                        int b;
                        if (!o) continue;
                        for (b = 0; b < 0x240; b += 0x40) {
                            for (k = 0; k < 0x40; k++) sprintf(line + 2 * k, "%02x", o[b + k]);
                            hw_log(2, "scenario: model %d +%03x %s", m, b, line);
                        }
                    }
                }
                q = strchr(q, ','); if (q) q++;
            }
        }
    }
    {   /* the hands once the first hand screen is up */
        static int told;
        if (s_on && !told && act >= 0x43 && act <= 0x46) {
            int k, sd;
            told = 1;
            for (sd = 0; sd < 2; sd++) {
                const volatile uint16_t *h = (const volatile uint16_t *)(uintptr_t)(SIDE(sd) + 0x324);
                char line[400];
                int len = 0;
                for (k = 0; k < 5; k++) {
                    int c = h[k] & 0xFFF;
                    len += snprintf(line + len, sizeof line - len, "%s%s (%d)", k ? ", " : "",
                                    c < 0x356 && rt_card_name(c, name, sizeof name) ? name : "-", c);
                }
                hw_log(2, "scenario: hand screen: side %d holds %s", sd, line);
            }
        }
    }
    if (!s_on || s_placed == 2) return;
    if (!s_placed) {   /* the first calm moment (the first turn's hand screen or board): life points, view, then units */
        if (!((act >= 0x43 && act <= 0x46) || act == 0x18)) return;
        s_placed = 1;
        s_placed_at = rt_vblanks();
        s_next = 0;
        s_next_at = rt_vblanks() + 30;
        for (i = 0; i < 2; i++)
            if (s_lp[i] >= 0) *(volatile uint16_t *)(uintptr_t)(SIDE(i) + 0x33A) = (uint16_t)(s_lp[i] > 9999 ? 9999 : s_lp[i]);
        {   /* side 0's camera (orbit around the cursor: cameraOrbit +0x1D0 distance, +0x1D8 pitch; the game starts at
             * 200, 0x2000) and board cursor; SzDuel_SetPlayerCur puts both into the view */
            int SzDuel_SetPlayerCur(int player, int x, int z);
            int cx = s_cursor[0] >= 0 ? s_cursor[0] : *(volatile uint8_t *)(uintptr_t)(SIDE(0) + 0x33D);
            int cz = s_cursor[0] >= 0 ? s_cursor[1] : *(volatile uint8_t *)(uintptr_t)(SIDE(0) + 0x33E);
            if (s_cam[0] >= 0) {
                *(volatile int32_t *)(uintptr_t)(SIDE(0) + 0x1D0) = s_cam[0];
                *(volatile int32_t *)(uintptr_t)(SIDE(0) + 0x1D8) = s_cam[1];
            }
            if (s_cam[0] >= 0 || s_cursor[0] >= 0) SzDuel_SetPlayerCur(0, cx, cz);
        }
        return;
    }
    /* one unit at a time, as summons come (all at once, the game loaded every 3D model in one field and the picture
     * stood still for seconds): the next once the last one's model has loaded and 40 fields have passed. Each is
     * added (SzDuel_AddUnit) and, face up, opened (TaUtil_DoOpen). Not Ta_UnitFade: at the end of its fade the
     * board sets the model's display mode from a global that is not 1 here, and the model stays hidden */
    if (s_next < s_nunits) {
        int SzModel_IsModelLoading(int index);
        void TaUtil_DoOpen(int side, int unit, int flip);
        scn_unit *u = &s_units[s_next];
        int c;
        uint8_t *r;
        if (rt_vblanks() < s_next_at) return;
        if (s_nmade && SzModel_IsModelLoading(s_made[s_nmade - 1][0x46])) return;
        s_next++;
        s_next_at = rt_vblanks() + 40;
        if ((c = card_of(u->card)) < 0) return;
        r = (uint8_t *)SzDuel_AddUnit(u->side, u->x, u->z, c, 0);
        if (!r) { hw_log(1, "scenario: could not put %s (%d) at %d,%d for side %d", u->card, c, u->x, u->z, u->side); return; }
        r[0x42] = (uint8_t)u->x; r[0x43] = (uint8_t)u->z;   /* where it moves to: here (AddUnit leaves 7,7) */
        known(c);
        if (u->up) {   /* opened the game's way (the 3D model fades in); the card's flip animated from face down
                        * (openRate 0 -> 255 by nOpenFlip = +1, bits 4-5 of 0x56) */
            TaUtil_DoOpen(u->side, r[0x45], 1);
            r[0x54] = 0;
            r[0x56] = (uint8_t)((r[0x56] & ~0x30) | 0x10);
        }
        if (u->def) { r[0x57] |= 0x28; r[0x55] = 255; }
        if (u->fused) rt_fusion_mark(r, c);
        if (s_nmade < 24) s_made[s_nmade++] = r;
        hw_log(2, "scenario: side %d slot %u: %s (%d) at %d,%d%s%s%s", u->side, r[0x45], rt_card_name(c, name, sizeof name) ? name : "?", c,
               u->x, u->z, u->up ? " face up" : " face down", u->def ? " defence" : "", u->fused ? " fused" : "");
        return;
    }
    s_placed = 2;
    {   /* the fusions among side 0's scenario deck cards (writing fusion tests): the game's own table */
        unsigned int Fusion(int a, int b);
        int a, b, ca, cb;
        char na[96], nb[96], nf[96];
        for (a = 0; a < s_ndeck[0]; a++)
            for (b = a + 1; b < s_ndeck[0]; b++) {
                unsigned f;
                ca = card_of(s_deck[0][a]); cb = card_of(s_deck[0][b]);
                if (ca < 0 || cb < 0 || ca >= 683 || cb >= 683) continue;
                f = Fusion(ca, cb);
                if (f != 999)
                    hw_log(2, "scenario: fusion %s + %s -> %s (%u)", rt_card_name(ca, na, sizeof na) ? na : "?",
                           rt_card_name(cb, nb, sizeof nb) ? nb : "?", rt_card_name((int)f, nf, sizeof nf) ? nf : "?", f);
            }
    }
    for (i = 0; i < 2; i++) {   /* the hands as they are now (the first draw comes from the topped decks) */
        const volatile uint16_t *h = (const volatile uint16_t *)(uintptr_t)(SIDE(i) + 0x324);
        char line[400];
        int k, len = 0;
        for (k = 0; k < 5; k++) {
            int c = h[k] & 0xFFF;
            len += snprintf(line + len, sizeof line - len, "%s%s", k ? ", " : "",
                            c < 0x356 && rt_card_name(c, name, sizeof name) ? name : "-");
        }
        hw_log(2, "scenario: side %d's hand: %s", i, line);
    }
    hw_log(2, "scenario: board set (frame %u, duel step %02x)", rt_vblanks(), act);
    s_placed_at = rt_vblanks() + 150;   /* the units' model states to the log then */
}
