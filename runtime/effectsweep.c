/*
 * The effect sweep: every card effect, one after another, run on a duel board and measured (as the animation
 * sweep, runtime/animsweep.c, does battle animations).
 *
 *   set DOTR_EFFECT_SWEEP=all            (or <from>-<to>, card numbers, or a list <n>,<n>,...)
 *   DotR.exe --boot --headless --fast --scenario scenarios\effect_board.txt
 *   (or DotR_GUI.exe --scenario scenarios\effect_board.txt with it set: watch them)
 *
 * The cards with an effect, from the game's own tables (the card's effect entries: SzDuel_InitCardInfo's source):
 *   monster  a flip effect (entry 3)           magic    entry 0          ritual   entry 0 (its tributes put out)
 *   power-up (equip) and traps are listed with result "not-run" for now.
 * For each one, on side 0's turn with the board calm: the board is set again (every unit but the leaders taken off,
 * then side 1's three monsters, side 0's two, the ritual's tributes), life points 8000 each, the card put face down in
 * front of side 0's leader, then opened as a player opens a card in place (its "open" bit, the duel's state 0x38:
 * SzDuel_Act calls Ta_Open, which starts the effect chain: the flip effect, Ta_Eff_101 and Ta_Do_Magic for magic,
 * the ritual summon). Every game frame until the chain and its visual effects are done is measured as the animation
 * sweep measures (frame time; with --fast what the frame costs), with what came of it: the units on the board and
 * the life points after.
 *
 * One line per card in Logs\DotR-PC-effectsweep-<time>.csv; an effect with a frame over 25 ms (paced: 50 ms), over 1,500 float traps in
 * 30 frames, or that did not finish goes to Logs\DotR-PC-issues.txt too. The run exits when it is done.
 * Called from hle/botduel.c rt_bot_tick (Main_LoopProc, every game frame, before SzGame_ModeAct).
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "runtime.h"
#include "hle_rt.h"

#ifdef DOTR_NO_GAME
void effectsweep_tick(void) {}
#else

extern void *SzDuel_GetCardConstInfo(int card);
extern void *SzDuel_AddUnit(int side, int x, int z, int card, int leader);
extern int SzDuel_DelUnit(int side, int unit);
extern int SzDuel_GetMapUnitID(int x, int z);
extern int SzDuel_GetUnit(int side, int unit);
extern int SzDuel_SetPlayerCur(int player, int x, int z);
extern void TaUtil_DoOpen(int side, int unit, int flip);
extern void Ta_GetCeremSacrifice(int *buf, int card);
extern void SzDuel_InitGrave(int player);
extern int SzDuel_AddGrave(int player, int card);
extern int SzModel_IsModelLoading(int index);
extern void *SzView_InqRequest(int owner, int target);
extern int SzEffect_IsUse2(int kind, int card);
extern long long SzGame_GetMode(int which);

void *rt_open_logfile(const char *prefix, const char *ext);         /* runtime/report.c */
const char *rt_card_name(int card, char *out, int cap);              /* runtime/report.c */
void issue_note(const char *fmt, ...);                               /* runtime/report.c */
uintptr_t ee_fp_top_site(unsigned *n);                               /* runtime/eefloat.c */
void crash_where(uintptr_t a, char *out, int n);                     /* runtime/crash.c */
const char *rc_current_module(void);
int rt_scn_ready(void);                                              /* runtime/scenario.c */
extern volatile unsigned ee_fp_traps_game, ee_fp_traps_other;
extern double gfx_t_vu1, gfx_t_gif_in_vu1;
extern volatile unsigned vu1_interp_runs;

#define DUEL        0x00317490u
#define D8(o)       (*(volatile uint8_t *)(uintptr_t)(DUEL + (o)))
#define D32(o)      (*(volatile uint32_t *)(uintptr_t)(DUEL + (o)))
#define SIDE(s)     (DUEL + (uint32_t)(s) * 0x350u)
#define LP(s)       (*(volatile uint16_t *)(uintptr_t)(SIDE(s) + 0x33A))
#define ACT         D8(0xD57)
#define TURN        D8(0xD54)
#define EFFECTS_LO  ((const uint32_t *)(uintptr_t)0x002C9DF0u)   /* cards below 0x2AB: [index][5] {code, param} */
#define EFFECTS_HI  ((const uint32_t *)(uintptr_t)0x002CC5F0u)   /* cards 0x2AB on: [index] {code, param} */
#define NCARDS      0x356

enum { K_NONE, K_FLIP, K_MAGIC, K_RITUAL, K_POWERUP, K_TRAP, K_FLIP_BATTLE, K_ATTACK, K_NATURAL, K_DESTROY, K_PASSIVE,
       K_CONTINUOUS, K_PROBE, K_ATTACK_BASE };
static const char *kname[] = { "-", "flip", "magic", "ritual", "power-up", "trap", "flip-battle", "attack", "nature",
                               "destroyed", "passive", "continuous", "continuous-probe", "attack-plain" };
/* the monster effect slot each kind tests (SzDuel_InitCardInfo's five entries): 0 in battle (Manage_AtkEfc), 1 passive
 * (trap-proof and the like), 2 every standby phase (Ta_Do_StandbyPhase), 3 when flipped (Ta_Open, Ta_FinishMove), 4
 * when destroyed (Ta_Manage_DestructionEfc) */
#define IS_ATTACK(k) ((k) == K_ATTACK || (k) == K_ATTACK_BASE)
static int slot_of(int k) { return k == K_FLIP || k == K_FLIP_BATTLE ? 3 : k == K_NATURAL || k == K_CONTINUOUS || k == K_PROBE ? 2 : k == K_DESTROY ? 4 : k == K_PASSIVE ? 1 : 0; }

/* the card's effect entry (code, param) in slot k; 0 when it has none */
static int card_effect(int card, int k, uint32_t *code, uint32_t *param)
{
    const uint8_t *ci = card >= 0 && card < NCARDS ? (const uint8_t *)SzDuel_GetCardConstInfo(card) : NULL;
    uint16_t idx;
    const uint32_t *e;
    if (!ci) return 0;
    idx = *(const uint16_t *)(ci + 4);
    if (idx == 0xFFFF) return 0;
    if (card >= 0x2AB) { if (k) return 0; e = EFFECTS_HI + idx * 2; }
    else e = EFFECTS_LO + (idx * 5 + k) * 2;
    if (e[0] == 0xFFFFFFFFu && e[1] == 0xFFFFFFFFu) return 0;
    *code = e[0]; *param = e[1];
    return 1;
}

/* the event a standing rule (slot-2 class = the key Ta_SearchUncTypeNaturalEffectUser looks it up by) is checked at,
 * staged with it face up: M magic opened (Ta_Open, Ta_Do_Magic, Ta_IsResistAll: Dark Hole), E a power-up equipped
 * (Ta_GetEnchantOfs: Legendary Sword onto it), T an attack into a trap (Chk_TrapA, Ta_GetActiveTrapBUnit: Mirror Force),
 * S the standby phase, X the end phase (not run: it ends the turn) */
static int probe_of(int cls)
{
    switch (cls) {
    case 0xB: case 0xE: case 0x11: case 0x39: case 0x4C: return 'M';
    case 0x34: return 'E';
    case 0xF: return 'T';
    case 0x47: case 0x55: return 'X';
    }
    return 'S';
}
static int probe;            /* this entry's (K_PROBE) */
static uint8_t *probe_unit;

static int card_kind_raw(int card)   /* the card's kind >> 5 (0 a monster), -1 none */
{
    const uint8_t *ci = card >= 0 && card < NCARDS ? (const uint8_t *)SzDuel_GetCardConstInfo(card) : NULL;
    return ci ? ci[0] >> 5 : -1;
}

static int card_kind(int card)
{
    const uint8_t *ci = card >= 0 && card < NCARDS && card != 0x29F ? (const uint8_t *)SzDuel_GetCardConstInfo(card) : NULL;
    uint32_t c, p;
    if (!ci) return K_NONE;
    switch (ci[0] >> 5) {
    case 0: return card_effect(card, 3, &c, &p) ? K_FLIP : K_NONE;
    case 1: return card_effect(card, 0, &c, &p) ? K_MAGIC : K_NONE;
    case 2: return K_POWERUP;
    case 3: case 4: return K_TRAP;
    case 5: return K_RITUAL;
    }
    return K_NONE;
}

/* a monster card that meets a ritual's tribute key (Ta_GetCeremSacrifice; how SearchUnitByRange reads it: the low 16
 * bits the test, the high 16 its value): 0-19 its type, 20-25 its attribute, 0x1C that card, 0x1D any monster,
 * 0x24/0x25 attack at least/most (TaUtil_GetUnitAP), 0x39/0x3A defence at least/most, 0x37 a type-0 monster with attack
 * at most */
static int tribute_for(int key)
{
    int test = key & 0xFFFF, val = (key >> 16) & 0xFFFF, c;
    if (test == 0x1C) return val < NCARDS ? val : -1;
    for (c = 1; c < 0x2AB; c++) {
        const uint8_t *ci = (const uint8_t *)SzDuel_GetCardConstInfo(c);
        int type, attr, ap, dp;
        if (!ci || (ci[0] >> 5) != 0 || c == 0x29F) continue;
        type = ci[0] & 0x1F; attr = ci[2] & 0xF;
        ap = *(const uint16_t *)(ci + 8) & 0x1FFF; dp = *(const uint16_t *)(ci + 10) & 0x1FFF;
        if ((test < 20 && type == test) || (test >= 20 && test < 26 && attr == test - 20) || test == 0x1D ||
            (test == 0x24 && ap >= val) || (test == 0x25 && ap <= val) || (test == 0x39 && dp >= val) ||
            (test == 0x3A && dp <= val) || (test == 0x37 && type == 0 && ap <= val))
            return c;
    }
    return -1;
}

/* the board each effect runs on: side 1's monsters (targets), side 0's (for power-ups, support magic) */
static const struct { int side, card, x, z; } board[] = {
    { 1, 35, 2, 2 }, { 1, 293, 3, 2 }, { 1, 157, 4, 2 },   /* side 1: Mystical Elf, Feral Imp, Karbonala Warrior */
    { 0, 21, 2, 4 }, { 0, 36, 4, 4 },                       /* side 0: Baby Dragon, Time Wizard */
    { 1, 690, 1, 1 },                                       /* side 1: a face-down card (for the magic that clears them) */
};
#define B_EQUIP_TARGET 3    /* board[] entries: the monster a power-up goes on (side 0's Baby Dragon) */
#define B_ATTACKER     3    /* the one that attacks for a trap (Baby Dragon) */
#define B_DEFENDER     1    /* the one it attacks (side 1's Feral Imp at 3,2) */
#define TRAP_X 3            /* side 1's trap: next to the defender (trap A: an enemy within one cell) */
#define TRAP_Z 1
#define NBOARD (int)(sizeof board / sizeof board[0])
#define TEST_X 3
#define TEST_Z 5

enum { S_OFF, S_WAIT, S_NEXT, S_CLEAR, S_PLACE, S_TEST, S_SETTLE, S_RUN, S_DONE };
#define PLACE_EVERY 20     /* game frames between units (their models load one at a time) */
#define SETTLE      30     /* calm frames before the card is opened */
#define RUN_MAX     1800   /* frames an effect may take */

static struct { short card, kind; } ent[NCARDS * 5];
static int nent;
static uint8_t terrain0[49];
static int terrain_need = -1;
static int kind_strong;
static int trib_near, trib_down, lead_card = -1, lead_type = -1, lead_saved, lead_card0, lead_kind0;
static int st = S_WAIT, cards[NCARDS], ncards, ci_, kind, place_i, wait, done_frames, tribute[3], trib_side[3], ntrib, retry_battle;
static uint8_t *test_unit, *made[16];
static int effects_seen[8], neffects, presses;
static char plain_changes[400], vs_col[440];   /* the battle without the effect (K_ATTACK_BASE), for the next row */   /* the effect messages that ran (duel+0x6E8's number) */
static FILE *csv;
static double t_last, worst, sum, vu1_0, vg0, vu1_max;
static unsigned frames, traps0, traps_peak, traps_window, win_frames, interp0, site_n, swept, flagged, not_run;
static uintptr_t site;

static unsigned traps_now(void) { return ee_fp_traps_game + ee_fp_traps_other; }

static void measure_reset(void)
{
    frames = 0; worst = sum = vu1_max = 0; done_frames = 0;
    traps0 = traps_window = traps_now(); win_frames = 0; traps_peak = 0;
    vu1_0 = gfx_t_vu1; vg0 = gfx_t_gif_in_vu1; interp0 = vu1_interp_runs;
    ee_fp_top_site(&site_n);
    site = 0; site_n = 0;
}

static int units_on_board(int side)
{
    int x, z, n = 0, id;
    for (x = 0; x < 7; x++)
        for (z = 0; z < 7; z++)
            if ((id = SzDuel_GetMapUnitID(x, z)) >= 0 && (id >> 8) == side && (id & 0xFF) != 0) n++;
    return n;
}

static int calm(void)   /* side 0's turn, nothing running: what the board looks like waiting for the player */
{
    return SzGame_GetMode(0) == 1 && TURN == 0 && ACT == 0x18 && !D32(0xC5C) && !D32(0xC60) && !D32(0xC64) &&
           !D32(0xC68) && !D32(0xC6C) && !D32(0xC70) && !D32(0xC74) && (D32(0xC78) == 0 || D32(0xC78) == 0xFFFFFFFFu) && SzEffect_IsUse2(-1, -1) == 0 &&
           SzView_InqRequest(-1, -1) == NULL;
}

static void board_changes(char *out, int cap);   /* below */

/* a standing rule (slot 2) the board does not show: the game's own question for that rule, asked with the rule on and
 * again with it blanked in the unit's copy (+0x18: slot 2, -1/-1 = none), the answers that differ written out. Each
 * class is asked what the game asks of it (the readers of Ta_SearchUncTypeNaturalEffectUser* and of slot 2) */
static int rule_answers(int cls, char *o, int cap)
{
    extern int GetMoveRange(int unit, int x, int z), Ta_IsResistAll(int side, int id), TaPerm_IsPermCurseActive(int side, int id);
    extern int Ta_GetEnchantOfs(void), Ta_SearchUncTypeNaturalEffectUserNum(int key), Ta_GetLPRevByNaturalEffect(int mode, int v);
    extern int Ta_IsVisualAttrAdv(int ns, int nid, int cs, int cid), Ta_GetSummonCalcRevision(int side);
    extern int Ta_Do_EndPhase(int phase, int *res), SzDuel_GetUnitCurseRest(int side, int unit);
    extern int SzDuel_SetUnitCurseRest(int side, int unit, signed char turns);
    int n = 0, sd, sl;
    o[0] = 0;
#define EACH_UNIT for (sd = 0; sd < 2; sd++) for (sl = 0; sl < 11; sl++) { \
        uint8_t *u = (uint8_t *)(uintptr_t)SzDuel_GetUnit(sd, sl); \
        if (!u || u[0x45] >= 11 || ((const uint8_t *)SzDuel_GetCardConstInfo(*(uint16_t *)(u + 0x3C)))[0] >> 5) continue;
    switch (cls) {
    case 0x06: case 0x43:   /* GetMoveRange: how far each monster may move */
        EACH_UNIT   /* on each terrain in turn (CheckLandAgreement: some move 2 on theirs) */
            uint8_t *f = (uint8_t *)(uintptr_t)(0x00318E60u + (uint32_t)(u[0x41] * 7 + u[0x40]) * 0x1C + 0x16), f0 = *f, t;
            n += snprintf(o + n, cap - n, "|move %d.%d by terrain ", sd, sl);
            for (t = 0; t < 10 && n < cap - 2; t++) { *f = t; n += snprintf(o + n, cap - n, "%d", GetMoveRange((int)(uintptr_t)u, u[0x40], u[0x41]) & 0xF); }
            *f = f0;
            if (n > cap - 30) return n; }
        break;
    case 0x0B:              /* Ta_IsResistAll: monsters effects cannot touch (traps, targeted magic, battle effects) */
        EACH_UNIT n += snprintf(o + n, cap - n, "|resists %d.%d=%d", sd, sl, Ta_IsResistAll(sd, sl)); }
        break;
    case 0x17:              /* TaPerm_IsPermCurseActive: monsters held in place (their spellbinding kept at the end phase) */
        EACH_UNIT n += snprintf(o + n, cap - n, "|bound %d.%d=%d", sd, sl, TaPerm_IsPermCurseActive(sd, sl)); }
        break;
    case 0x34:              /* Ta_GetEnchantOfs: what every power-up adds on top */
        n += snprintf(o + n, cap - n, "|power-up extra %d", Ta_GetEnchantOfs());
        break;
    case 0x39:              /* checked by the take-control effects (class 0x1F: Ta_Do_Magic, Ta_Manage_ActEfc): they fail */
        n += snprintf(o + n, cap - n, "|take-control blocked %d", Ta_SearchUncTypeNaturalEffectUserNum(0x39) > 0);
        break;
    case 0x3B:              /* Ta_GetLPRevByNaturalEffect: life points gained (0x2B) and lost to effects (0x2C), of 1000 */
        n += snprintf(o + n, cap - n, "|heal 1000->%d burn 1000->%d", Ta_GetLPRevByNaturalEffect(0x2B, 1000), Ta_GetLPRevByNaturalEffect(0x2C, 1000));
        break;
    case 0x3D:              /* Ta_IsVisualAttrAdv: the attribute match-up shown against face-down enemies */
        {
            int a, b;
            for (a = 1; a < 6; a++) {
                const uint8_t *ua = (const uint8_t *)(uintptr_t)SzDuel_GetUnit(0, a);
                if (!ua || ua[0x45] >= 11) continue;
                for (b = 1; b < 6; b++) {
                    uint8_t *ub = (uint8_t *)(uintptr_t)SzDuel_GetUnit(1, b), st;
                    if (!ub || ub[0x45] >= 11) continue;
                    st = ub[0x57]; ub[0x57] = (uint8_t)(st & ~0x10);   /* as if face down */
                    n += snprintf(o + n, cap - n, "|shown 0.%d-1.%d=%d", a, b, Ta_IsVisualAttrAdv(0, a, 1, b));
                    ub[0x57] = st;
                    if (n > cap - 40) return n;
                }
            }
        }
        break;
    case 0x47: case 0x55:   /* the end phase's spellbinding countdown (Ta_Do_EndPhase step 3): a monster bound for 5 turns */
        {
            int res[4] = { 0 }, k;
            for (k = 1; k < 6; k++) {
                const uint8_t *u = (const uint8_t *)(uintptr_t)SzDuel_GetUnit(0, k);
                if (u && u[0x45] < 11 && (const uint8_t *)u != test_unit) break;
            }
            if (k < 6) {
                SzDuel_SetUnitCurseRest(0, k, 5);
                Ta_Do_EndPhase(3, res);
                n += snprintf(o + n, cap - n, "|spellbound 5 turns, after one end phase %d", SzDuel_GetUnitCurseRest(0, k));
                SzDuel_SetUnitCurseRest(0, k, 0);
            }
        }
        break;
    case 0x0E: case 0x0F: case 0x11: case 0x4C:   /* checked as a card opens (Ta_Open: 0xE magic, 0x11, 0x4C) or a trap
                                                  * springs (Chk_TrapA: 0xF): it is stopped */
        n += snprintf(o + n, cap - n, "|%s stopped %d", cls == 0xF ? "traps" : "opening", Ta_SearchUncTypeNaturalEffectUserNum(cls) > 0);
        break;
    case 0x56:              /* Ta_GetSummonCalcRevision: the summon power each side gains a turn, changed by */
        n += snprintf(o + n, cap - n, "|summon power side0 %+d side1 %+d", Ta_GetSummonCalcRevision(0), Ta_GetSummonCalcRevision(1));
        break;
    default:
        return -1;
    }
#undef EACH_UNIT
    return n;
}

static void rule_probe(int card, char *out, int cap)
{
    uint32_t code = 0, param = 0, save[2];
    char on[300], off[300];
    int cls;
    out[0] = 0;
    if (!test_unit || !card_effect(card, 2, &code, &param)) return;
    cls = (int)(code >> 8);
    if (card == 0x2A3) {   /* Shapesnatch: its stats are the leaders' (Ta_GetParamOfs, by card number, not by the rule) */
        extern int TaUtil_GetUnitAP(int side, int id, int x, int z), TaUtil_GetUnitDP(int side, int id, int x, int z);
        extern int SzDuel_GetUnitAP(int side, int id, int k), SzDuel_GetUnitDP(int side, int id, int k);
        const uint8_t *ci = (const uint8_t *)SzDuel_GetCardConstInfo(card);
        int sl = test_unit[0x45], x = test_unit[0x40], z = test_unit[0x41], ad, dd, aa, da;
        uint8_t st = test_unit[0x57];
        ad = TaUtil_GetUnitAP(0, sl, x, z); dd = TaUtil_GetUnitDP(0, sl, x, z);
        test_unit[0x57] = (uint8_t)(st & ~0x28);   /* in attack position */
        aa = TaUtil_GetUnitAP(0, sl, x, z); da = TaUtil_GetUnitDP(0, sl, x, z);
        test_unit[0x57] = st;
        snprintf(out, cap, "stats: card %d/%d; attack position %d/%d, defence position %d/%d; leaders: own %d/%d, enemy %d/%d",
                 *(const uint16_t *)(ci + 8) & 0x1FFF, *(const uint16_t *)(ci + 10) & 0x1FFF, aa, da, ad, dd,
                 SzDuel_GetUnitAP(0, 0, 1), SzDuel_GetUnitDP(0, 0, 1), SzDuel_GetUnitAP(1, 0, 1), SzDuel_GetUnitDP(1, 0, 1));
        return;
    }
    if (rule_answers(cls, on, sizeof on) < 0) {
        snprintf(out, cap, cls == 0x52 ? "rule: class 0x52, which no game code reads" : "rule: class 0x%x, no question for it", cls);
        return;
    }
    memcpy(save, test_unit + 0x18, 8);
    memset(test_unit + 0x18, 0xFF, 8);
    rule_answers(cls, off, sizeof off);
    memcpy(test_unit + 0x18, save, 8);
    if (!strcmp(on, off)) snprintf(out, cap, "rule: same either way: %s", on + (on[0] == '|'));
    else {   /* only the answers that differ */
        char *a = on, *b = off;
        int n = snprintf(out, cap, "rule:");
        while (*a && *b && n < cap - 1) {   /* items start with '|' */
            char *ae = strchr(a + 1, '|'), *be = strchr(b + 1, '|');
            int al = ae ? (int)(ae - a) : (int)strlen(a), bl = be ? (int)(be - b) : (int)strlen(b);
            if (al != bl || memcmp(a, b, al)) n += snprintf(out + n, cap - n, " %.*s (without: %.*s);", al - 1, a + 1, bl - 1, b + 1);
            a += al; b += bl;
        }
    }
}

static void write_line(const char *how)
{
    char name[96], where[400] = "";
    int card = ent[ci_].card;
    uint32_t code = 0, param = 0;
    double avg = frames ? sum / frames : 0.0;
    unsigned traps = traps_now() - traps0;
    rt_card_name(card, name, sizeof name);
    card_effect(card, slot_of(kind), &code, &param);
    if (site) crash_where(site, where, sizeof where);
    char eff[64] = "", chg[400];
    int k, el = 0;
    for (k = 0; k < neffects; k++) el += snprintf(eff + el, sizeof eff - el, "%s%x", k ? " " : "", effects_seen[k]);
    if (strcmp(how, "not-run") && strcmp(how, "not-placed")) board_changes(chg, sizeof chg); else chg[0] = 0;
    {
        char vs[440] = "";
        if (kind == K_ATTACK) snprintf(vs, sizeof vs, "%s%s", !strcmp(plain_changes, chg) ? "same" : "without: ", !strcmp(plain_changes, chg) ? "" : (plain_changes[0] ? plain_changes : "nothing"));
        if (kind == K_ATTACK_BASE) snprintf(plain_changes, sizeof plain_changes, "%s", chg);
        if (kind == K_CONTINUOUS && !strcmp(how, "ok")) rule_probe(card, vs, sizeof vs);
        snprintf(vs_col, sizeof vs_col, "%s", vs);
    }
    if (csv) {
        fprintf(csv, "%d,\"%s\",%s,%08x,%08x,%s,%s,%u,%.2f,%.2f,%.2f,%u,%u,\"%s\",%u,%d,%d,%u,%u,%s,%d,\"%s\",\"%s\"\n", card, name, kname[kind],
                code, param, rc_current_module() ? rc_current_module() : "-", how, frames, worst, avg, vu1_max, traps,
                traps_peak, where, vu1_interp_runs - interp0, units_on_board(0), units_on_board(1), LP(0), LP(1),
                el ? eff : "none", presses, chg, vs_col);
        fflush(csv);
    }
    if (!strcmp(how, "not-run")) { not_run++; return; }
    if (kind == K_FLIP && !strcmp(how, "ok") && !neffects) retry_battle = 1;   /* nothing opened in place: in a battle next */
    swept++;
    /* unpaced (--fast) a frame costs what it takes, so over 25 ms is slow; paced every frame lasts its 33 ms, and one
     * over 50 ms missed a picture */
    if (strcmp(how, "ok") || worst > (rt_fast ? 25.0 : 50.0) || traps_peak > 1500) {
        flagged++;
        issue_note("EFFECT card %d, %s (%s, effect %08x %08x): %s; %u frames, worst frame %.1f ms, average %.1f ms, VU1 up to "
                   "%.1f ms a frame, float traps %u (up to %u in 30 frames)%s%s", card, name, kname[kind], code, param, how,
                   frames, worst, avg, vu1_max, traps, traps_peak, where[0] ? ", most at " : "", where);
    }
    hw_log(2, "effectsweep: card %d %s (%s): %s, %u frames, worst %.1f ms, average %.1f ms, effects %s; changed: %s%s%s",
           card, name, kname[kind], how, frames, worst, avg, el ? eff : "none", chg[0] ? chg : "nothing", vs_col[0] ? "; vs plain: " : "", vs_col);
}

/* an effect that never ended: its chain dropped (the busy words, the effect-running flags F65 b1/b6), the duel back to
 * waiting for the player, so the next card can run */
static void unstick(void)
{
    static const uint32_t busy[] = { 0xC5C, 0xC60, 0xC64, 0xC68, 0xC6C, 0xC70, 0xC74 };
    int k;
    for (k = 0; k < (int)(sizeof busy / sizeof busy[0]); k++) D32(busy[k]) = 0;
    D8(0xD65) &= (uint8_t)~0x42;
    D8(0xD66) &= (uint8_t)~0x1C;
    D32(0x6C8) = 0;
    ACT = 0x18;
}

/* the board as the effects can change it: per unit slot its card, attack/defence bonus (0x38/0x3A), status bits (0x57),
 * square; the life points; the squares' terrain */
typedef struct { uint16_t card[2][11]; int16_t ap[2][11], dp[2][11]; int eap[2][11], edp[2][11];
                 uint8_t st[2][11], x[2][11], z[2][11]; uint16_t lp[2]; int grave[2];
                 uint8_t field[49]; } board_snap;
static board_snap before;

static void snap(board_snap *b)
{
    int sd, sl, i;
    memset(b, 0, sizeof *b);
    for (sd = 0; sd < 2; sd++) {
        for (sl = 0; sl < 11; sl++) {
            const uint8_t *u = (const uint8_t *)(uintptr_t)SzDuel_GetUnit(sd, sl);
            if (!u || u[0x45] >= 11) { b->card[sd][sl] = 0xFFFF; continue; }
            b->card[sd][sl] = *(const uint16_t *)(u + 0x3C);
            b->ap[sd][sl] = *(const int16_t *)(u + 0x38); b->dp[sd][sl] = *(const int16_t *)(u + 0x3A);
            b->st[sd][sl] = u[0x57]; b->x[sd][sl] = u[0x40]; b->z[sd][sl] = u[0x41];
            {   /* as battles and searches see it: with terrain and standing effects (TaUtil_GetUnitAP/DP) */
                extern int TaUtil_GetUnitAP(int side, int id, int x, int z), TaUtil_GetUnitDP(int side, int id, int x, int z);
                b->eap[sd][sl] = TaUtil_GetUnitAP(sd, sl, u[0x40], u[0x41]); b->edp[sd][sl] = TaUtil_GetUnitDP(sd, sl, u[0x40], u[0x41]);
            }
        }
        b->lp[sd] = LP(sd);
        { extern unsigned char SzDuel_GetGraveCount(int player); b->grave[sd] = SzDuel_GetGraveCount(sd); }
    }
    for (i = 0; i < 49; i++) b->field[i] = *(const uint8_t *)(uintptr_t)(0x00318E60u + (uint32_t)i * 0x1C + 0x16);
}

/* what changed since `before`, briefly: "0.3 ap+500; 1.2 gone; lp1-300; field 9" */
static void board_changes(char *out, int cap)
{
    board_snap now;
    int sd, sl, i, n = 0, f = 0;
    snap(&now);
    out[0] = 0;
    for (sd = 0; sd < 2; sd++)
        for (sl = 0; sl < 11 && n < cap - 40; sl++) {
            if (before.card[sd][sl] == now.card[sd][sl] && before.card[sd][sl] == 0xFFFF) continue;
            if (now.card[sd][sl] == 0xFFFF) { n += snprintf(out + n, cap - n, "%d.%d gone; ", sd, sl); continue; }
            if (before.card[sd][sl] == 0xFFFF) { n += snprintf(out + n, cap - n, "%d.%d new %u; ", sd, sl, now.card[sd][sl]); continue; }
            if (before.card[sd][sl] != now.card[sd][sl]) n += snprintf(out + n, cap - n, "%d.%d card %u; ", sd, sl, now.card[sd][sl]);
            if (before.ap[sd][sl] != now.ap[sd][sl]) n += snprintf(out + n, cap - n, "%d.%d ap%+d; ", sd, sl, now.ap[sd][sl] - before.ap[sd][sl]);
            if (before.dp[sd][sl] != now.dp[sd][sl]) n += snprintf(out + n, cap - n, "%d.%d dp%+d; ", sd, sl, now.dp[sd][sl] - before.dp[sd][sl]);
            if (before.eap[sd][sl] - before.ap[sd][sl] != now.eap[sd][sl] - now.ap[sd][sl])   /* not counted twice */
                n += snprintf(out + n, cap - n, "%d.%d attack %d->%d; ", sd, sl, before.eap[sd][sl], now.eap[sd][sl]);
            if (before.edp[sd][sl] - before.dp[sd][sl] != now.edp[sd][sl] - now.dp[sd][sl])
                n += snprintf(out + n, cap - n, "%d.%d defence %d->%d; ", sd, sl, before.edp[sd][sl], now.edp[sd][sl]);
            if (before.x[sd][sl] != now.x[sd][sl] || before.z[sd][sl] != now.z[sd][sl])
                n += snprintf(out + n, cap - n, "%d.%d moved; ", sd, sl);
            if ((before.st[sd][sl] ^ now.st[sd][sl]) & 0x3C) n += snprintf(out + n, cap - n, "%d.%d status %02x; ", sd, sl, now.st[sd][sl]);
        }
    for (sd = 0; sd < 2; sd++)
        if (before.lp[sd] != now.lp[sd] && n < cap - 20) n += snprintf(out + n, cap - n, "lp%d%+d; ", sd, (int)now.lp[sd] - before.lp[sd]);
    for (sd = 0; sd < 2; sd++)
        if (before.grave[sd] != now.grave[sd] && n < cap - 20) n += snprintf(out + n, cap - n, "grave%d%+d; ", sd, now.grave[sd] - before.grave[sd]);
    for (i = 0; i < 49; i++) f += before.field[i] != now.field[i];
    if (f && n < cap - 20) n += snprintf(out + n, cap - n, "field %d; ", f);
    if (n >= 2) out[n - 2] = 0;
}

static void parse_list(const char *e)
{
    int i, a, b;
    ncards = 0;
    if (!strcmp(e, "all")) { for (i = 0; i < NCARDS; i++) cards[ncards++] = i; return; }
    if (!strchr(e, ',') && sscanf(e, "%d-%d", &a, &b) == 2) {
        for (i = a; i <= b && i < NCARDS; i++) if (i >= 0) cards[ncards++] = i;
        return;
    }
    while (*e && ncards < NCARDS) {
        cards[ncards++] = atoi(e);
        e = strchr(e, ',');
        if (!e) break;
        e++;
    }
}

void effectsweep_tick(void)
{
    double now;
    if (st == S_OFF) return;
    if (st == S_WAIT) {
        static int init;
        if (!init) {
            const char *e = getenv("DOTR_EFFECT_SWEEP");
            init = 1;
            if (!e || !*e) { st = S_OFF; return; }
            parse_list(e);
            {   /* one entry per effect: a monster's each slot, other cards their one */
                static const int mslot[] = { 3, 0, 2, 4, 1 }, mkind[] = { K_FLIP, K_ATTACK, K_NATURAL, K_DESTROY, K_PASSIVE };
                int i, k;
                uint32_t c, q;
                nent = 0;
                for (i = 0; i < ncards; i++) {
                    int card = cards[i];
                    if (card_kind_raw(card) == 0 && card != 0x29F) {
                        for (k = 0; k < 5; k++)
                            if (card_effect(card, mslot[k], &c, &q)) {
                                int kk = mkind[k];
                                /* slot 2: the classes the standby phase runs (Ta_ManageNaturalEffectInStandbyPhase); the
                                 * others are standing rules the game looks up when something happens
                                 * (Ta_SearchUncTypeNaturalEffectUser) */
                                if (kk == K_NATURAL) {
                                    int cl = (int)(c >> 8);
                                    if (!(cl == 0xC || cl == 0xD || cl == 0x46 || cl == 0x4D || cl == 0x4E || cl == 0x53 || cl == 0x54))
                                        kk = K_CONTINUOUS;
                                }
                                if (kk == K_ATTACK) { ent[nent].card = (short)card; ent[nent++].kind = K_ATTACK_BASE; }   /* the same battle without it first */
                                ent[nent].card = (short)card; ent[nent++].kind = (short)kk;
                                if (kk == K_CONTINUOUS) { ent[nent].card = (short)card; ent[nent++].kind = K_PROBE; }   /* its event */
                            }
                    } else if ((k = card_kind(card)) != K_NONE) { ent[nent].card = (short)card; ent[nent++].kind = (short)k; }
                }
            }
            hw_log(2, "effectsweep: %d cards to look at, %d effects", ncards, nent);
        }
        if (!rt_scn_ready() || !calm()) {
            static unsigned last;
            if (rt_vblanks() - last >= 120) {   /* why it waits */
                last = rt_vblanks();
                hw_log(2, "effectsweep: waiting: ready %d mode %d turn %d act %02x busy %x %x %x %x %x %x %x %x effects %d view %p",
                       rt_scn_ready(), (int)SzGame_GetMode(0), TURN, ACT, D32(0xC5C), D32(0xC60), D32(0xC64), D32(0xC68),
                       D32(0xC6C), D32(0xC70), D32(0xC74), D32(0xC78), SzEffect_IsUse2(-1, -1), SzView_InqRequest(-1, -1));
            }
            wait = 0;
            return;
        }
        if (++wait < 60) return;
        csv = (FILE *)rt_open_logfile("DotR-PC-effectsweep", "csv");
        if (csv) {
            fprintf(csv, "card,name,kind,effect_code,effect_param,module,result,frames,worst_frame_ms,avg_frame_ms,"
                         "vu1_ms_max_frame,float_traps,traps_peak_30_frames,traps_most_at,vu1_interpreted_programs,"
                         "units_side0_after,units_side1_after,lp0_after,lp1_after,effects_run,circle_presses,board_changes,vs_without_effect\n");
            fflush(csv);
        }
        {   /* the map's own terrain, put back before each card (field magic changes it) */
            int i;
            for (i = 0; i < 49; i++) terrain0[i] = *(const uint8_t *)(uintptr_t)(0x00318E60u + (uint32_t)i * 0x1C + 0x16);
        }
        ci_ = -1;
        st = S_NEXT;
    }
    now = rt_seconds();
    switch (st) {
    case S_NEXT:
        if (retry_battle) { retry_battle = 0; kind = K_FLIP_BATTLE; }   /* the same card again, flipped in a battle */
        else for (;;) {
            if (++ci_ >= nent) { st = S_DONE; return; }
            kind = ent[ci_].kind;
            if (kind == K_PASSIVE) { measure_reset(); neffects = 0; write_line("not-run"); continue; }   /* nothing sets it off alone */
            if (kind == K_PROBE) {
                uint32_t c = 0, q = 0;
                card_effect(ent[ci_].card, 2, &c, &q);
                probe = probe_of((int)(c >> 8));
                if (probe == 'X') { measure_reset(); neffects = 0; write_line("not-run"); continue; }
            }
            break;
        }
        ntrib = 0;
        trib_near = trib_down = 0; lead_card = lead_type = -1; terrain_need = -1;
        if (kind == K_FLIP || kind == K_FLIP_BATTLE || IS_ATTACK(kind) || kind == K_NATURAL || kind == K_CONTINUOUS || kind == K_DESTROY) {
            /* what the effect looks for, on the board (Ta_Manage_ActEfc, Do_AtkEfc, the nature handlers): most classes
             * search for units passing the entry's test (its low 6 bits; the parameter's high half the value) on the
             * sides its bits 6-7 name (1 its own, 2 the other, 3 both): one such unit put out, next to the card (some
             * search only around it: class 4 with a range, 0x3C) */
            uint32_t code = 0, param = 0;
            int test, t = -1, cls;
            card_effect(ent[ci_].card, slot_of(kind), &code, &param);
            cls = (int)(code >> 8);
            test = (int)(code & 0x3F);
            if (IS_ATTACK(kind) && cls == 27) { test = (int)(param >> 16); param &= 0xFFFF; }   /* Match_AtkEfcObj(param) */
            if (cls == 0x35) {   /* the leader's card or type, or a count of a type on the board */
                if (test == 0x22) lead_card = (int)(param >> 16);
                else if (test == 0x38) lead_type = (int)(param >> 16);
                else if (test == 0x2E) { test = (int)(param >> 16); param &= 0xFFFF; }
            }
            {   /* searches over the units on one terrain (SearchUnitByRange ranges 22-24: SzDuel_GetField 2-4): class 4
                 * with that range, class 0x12 with 0x16 */
                int rg = (int)(param >> 16);
                if ((cls == 4 || cls == 0x12) && (rg == 20 || (rg >= 22 && rg <= 24) || rg == 29)) {   /* 20, 29: terrain 0, 9 (Man Eater) */
                    terrain_need = rg - 20;
                    if (test == 0x1F || test == 0x1D || test == 0x34) t = 35;   /* any monster: Mystical Elf */
                    param &= 0xFFFF;
                }
            }
            if (t >= 0) ;
            else if (cls == 0x3C) { t = (int)(param & 0xFFFF); if (t >= NCARDS || card_kind_raw(t) != 0) t = -1; }   /* that card, a square away */
            else if (test == 0x1A && (param >> 16) && (param >> 16) < 20) t = tribute_for((int)(param >> 16));   /* the enemy met: that type */
            else if (test == 0x1E) { t = 690; trib_down = 1; }   /* magic and traps: a face-down card */
            else if (test < 0x1A || test == 0x1C || test == 0x24 || test == 0x25 || test == 0x39 || test == 0x3A) {
                t = test == 0x1C ? ((int)(param >> 16) < NCARDS && card_kind_raw((int)(param >> 16)) == 0 ? (int)(param >> 16) : -1)
                                 : tribute_for((int)(((param >> 16) << 16) | (uint32_t)test));
            }
            if (t >= 0) {
                tribute[ntrib] = t; trib_near = 1; ntrib++;
                trib_side[ntrib - 1] = IS_ATTACK(kind) || test == 0x1A || ((code >> 6) & 3) != 1 ? 1 : 0;
            }
        }
        if (IS_ATTACK(kind)) {   /* class 5 (Kuriboh's: no damage to its owner when it loses): an opponent it loses to */
            uint32_t code = 0, param = 0;
            card_effect(ent[ci_].card, 0, &code, &param);
            if ((code >> 8) == 5) { ntrib = 0; trib_near = 0; kind_strong = 1; } else kind_strong = 0;
        }
        if (kind == K_DESTROY || (IS_ATTACK(kind) && kind_strong)) {   /* an opponent it loses to: the first monster with 4,000 attack or more, on side 1 */
            int t = tribute_for((4000 << 16) | 0x24);
            if (t >= 0 && ntrib < 3) { tribute[ntrib] = t; trib_side[ntrib] = 1; ntrib++; }
        }
        if (kind == K_RITUAL) {   /* the three monsters the ritual takes */
            int b[3] = { -1, -1, -1 }, k;
            uint32_t code = 0, param = 0;
            card_effect(ent[ci_].card, 0, &code, &param);   /* the effect's parameter: the monster it summons */
            Ta_GetCeremSacrifice(b, (int)param);
            for (k = 0; k < 3; k++) {
                int t = b[k] != -1 ? tribute_for(b[k]) : -1;
                if (t >= 0) { trib_side[ntrib] = 0; tribute[ntrib++] = t; }
            }
        }
        st = S_CLEAR;
        wait = 0;
        /* fall through */
    case S_CLEAR:
        if (!calm()) {
            if (++wait > 1800) { hw_log(1, "effectsweep: the board never came back to calm; stopping"); st = S_DONE; }
            return;
        }
        {   /* every unit but the leaders gone: by slot (1-5 monsters, 6-10 magic and traps), not by board cell, as some
             * effects take units off the board that still hold their slot (Shift, Dimensionhole) */
            int sd, sl, x, z;
            for (sd = 0; sd < 2; sd++)
                for (sl = 1; sl <= 10; sl++) {   /* a slot is in use while its unit number is below 11 */
                    const uint8_t *u = (const uint8_t *)(uintptr_t)SzDuel_GetUnit(sd, sl);
                    if (u && u[0x45] < 11) SzDuel_DelUnit(sd, sl);
                }
            for (x = 0; x < 7; x++)   /* squares still naming a unit that is gone or elsewhere (MapInfo +0: the unit) */
                for (z = 0; z < 7; z++) {
                    uint8_t **m = (uint8_t **)(uintptr_t)(0x00318E60u + (uint32_t)(z * 7 + x) * 0x1C);   /* boardSquares[row][col] */
                    const uint8_t *u = m ? *m : NULL;
                    if (u && (u[0x45] == 0 ? 0 : (u[0x45] >= 11 || u[0x40] != x || u[0x41] != z))) *m = NULL;
                }
        }
        LP(0) = LP(1) = 8000;
        {
            int i;
            for (i = 0; i < 49; i++) *(uint8_t *)(uintptr_t)(0x00318E60u + (uint32_t)i * 0x1C + 0x16) = terrain0[i];
        }
        {   /* graveyards with cards in them (effects count, return or revive from them): monsters, among them Dark
             * Magician and Dark Magician Girl, and magic and traps, on both sides */
            static const int grave[] = { 60, 87, 21, 35, 293, 157, 699, 700, 827 };
            int sd, k;
            for (sd = 0; sd < 2; sd++) {
                SzDuel_InitGrave(sd);
                for (k = 0; k < (int)(sizeof grave / sizeof grave[0]); k++) SzDuel_AddGrave(sd, grave[k]);
            }
        }
        if (lead_saved) {   /* side 0's leader back as it was */
            uint8_t *l = (uint8_t *)(uintptr_t)SzDuel_GetUnit(0, 0);
            if (l) { *(uint16_t *)(l + 0x3C) = (uint16_t)lead_card0; l[0x3E] = (uint8_t)lead_kind0; }
            lead_saved = 0;
        }
        place_i = 0;
        memset(made, 0, sizeof made);
        wait = 0;
        st = S_PLACE;
        return;
    case S_PLACE: {   /* the board, one unit at a time, then the ritual's tributes */
        int side, card, x, z;
        uint8_t *r;
        if (++wait < PLACE_EVERY) return;
        if (place_i < NBOARD) { side = board[place_i].side; card = board[place_i].card; x = board[place_i].x; z = board[place_i].z; }
        else if (place_i < NBOARD + ntrib) {
            side = trib_side[place_i - NBOARD]; card = tribute[place_i - NBOARD];
            x = side ? 5 : 1 + 2 * (place_i - NBOARD); z = side ? 2 : 3;   /* side 1's beside its row, side 0's on row 3 */
            if (trib_near && place_i == NBOARD) {   /* the square next to where the card goes (its terrain if asked) */
                x = TEST_X; z = TEST_Z - 1;
                if (kind == K_DESTROY && trib_down) { x = 5; z = 3; }   /* a destroyed effect searches around the battle's
                                                                         * square (the 4,000-attack opponent's, 5,2: Hinotama Soul) */
                if (terrain_need >= 0) *(uint8_t *)(uintptr_t)(0x00318E60u + (uint32_t)(z * 7 + x) * 0x1C + 0x16) = (uint8_t)terrain_need;
            }
        }
        else { st = S_TEST; wait = 0; return; }
        place_i++;
        wait = 0;
        r = (uint8_t *)SzDuel_AddUnit(side, x, z, card, 0);
        if (place_i - 1 < 16) made[place_i - 1] = r;
        if (!r) return;
        r[0x42] = (uint8_t)x; r[0x43] = (uint8_t)z;
        if (((const uint8_t *)SzDuel_GetCardConstInfo(card))[0] >> 5 == 0 && !(trib_down && place_i - 1 == NBOARD)) {   /* monsters face up */
            TaUtil_DoOpen(side, r[0x45], 1);
            r[0x54] = 0;
            r[0x56] = (uint8_t)((r[0x56] & ~0x30) | 0x10);
        }
        return;
    }
    case S_TEST:
        if (++wait < PLACE_EVERY) return;
        {
            int ts = kind == K_TRAP, tx = ts ? TRAP_X : TEST_X, tz = ts ? TRAP_Z : TEST_Z, k;
            /* its square, or the nearest free one (an effect may have moved a leader there: Dimensionhole) */
            static const int8_t nearby[][2] = { {0,0}, {-1,0}, {1,0}, {0,1}, {0,-1}, {-2,0}, {2,0}, {-1,1}, {1,1}, {-1,-1}, {1,-1} };
            for (k = 0; k < (int)(sizeof nearby / sizeof nearby[0]); k++) {
                int nx = tx + nearby[k][0], nz = tz + nearby[k][1];
                if (nx >= 0 && nx < 7 && nz >= 0 && nz < 7 && SzDuel_GetMapUnitID(nx, nz) < 0) { tx = nx; tz = nz; break; }
            }
            if (kind == K_CONTINUOUS) snap(&before);   /* a standing effect: the board without it, then with it */
            test_unit = (uint8_t *)SzDuel_AddUnit(ts, tx, tz, ent[ci_].card, 0);
            if (!test_unit) {   /* what holds side 0's slots then */
                int sl;
                char sb[300];
                int sn = 0;
                for (sl = 1; sl <= 10; sl++) {
                    const uint8_t *u = (const uint8_t *)(uintptr_t)SzDuel_GetUnit(ts, sl);
                    if (u) sn += snprintf(sb + sn, sizeof sb - sn, " %d:id%u/card%u/@%u,%u", sl, u[0x45], *(const uint16_t *)(u + 0x3C), u[0x40], u[0x41]);
                }
                hw_log(1, "effectsweep: card %d not placed at %d,%d (square %d); side %d slots%s", ent[ci_].card, tx, tz,
                       SzDuel_GetMapUnitID(tx, tz), ts, sb);
                measure_reset(); write_line("not-placed"); st = S_NEXT; return;
            }
            test_unit[0x42] = (uint8_t)tx; test_unit[0x43] = (uint8_t)tz;
            SzDuel_SetPlayerCur(0, tx, tz);
            if (IS_ATTACK(kind) || kind == K_NATURAL || kind == K_DESTROY || kind == K_CONTINUOUS || kind == K_PROBE) {   /* face up (slot 2: in defence too) */
                TaUtil_DoOpen(0, test_unit[0x45], 1);
                test_unit[0x54] = 0;
                test_unit[0x56] = (uint8_t)((test_unit[0x56] & ~0x30) | 0x10);
                if (kind == K_NATURAL || kind == K_CONTINUOUS || kind == K_PROBE) { test_unit[0x57] |= 0x28; test_unit[0x55] = 255; }
            }
            if (kind == K_ATTACK_BASE) {   /* its battle effect blanked in the unit's own copy (Ta_GetUnitEffect: -1, -1 = none) */
                *(uint32_t *)(test_unit + 0x08) = 0xFFFFFFFFu; *(uint32_t *)(test_unit + 0x0C) = 0xFFFFFFFFu;
            }
            probe_unit = NULL;
            if (kind == K_PROBE && (probe == 'M' || probe == 'E' || probe == 'T')) {   /* the probe's card */
                int pc = probe == 'M' ? 699 : probe == 'E' ? 752 : 827, ps = probe == 'T', px = probe == 'T' ? TRAP_X : 2, pz = probe == 'T' ? TRAP_Z : 5;
                if (SzDuel_GetMapUnitID(px, pz) >= 0) px = 1;
                probe_unit = (uint8_t *)SzDuel_AddUnit(ps, px, pz, pc, 0);
                if (probe_unit) { probe_unit[0x42] = (uint8_t)px; probe_unit[0x43] = (uint8_t)pz; }
            }
        }
        wait = 0;
        done_frames = 0;
        st = S_SETTLE;
        return;
    case S_SETTLE:
        if (++wait > 900) { measure_reset(); write_line("never-calm"); st = S_NEXT; return; }
        if (!calm() || SzModel_IsModelLoading(test_unit[0x46])) { done_frames = 0; return; }
        if (++done_frames < SETTLE) return;
        /* opened as a player confirms a card in place face up: the unit selected, its open bit (status 0x04), the
         * duel to state 0x38 (SzDuel_Act: Ta_Open, then the end of the move) */
        if (lead_card >= 0 || lead_type >= 0) {   /* the leader the effect asks for (class 0x35: its card or type) */
            uint8_t *l = (uint8_t *)(uintptr_t)SzDuel_GetUnit(0, 0);
            if (l) {
                lead_card0 = *(uint16_t *)(l + 0x3C); lead_kind0 = l[0x3E]; lead_saved = 1;
                if (lead_card >= 0 && lead_card < NCARDS) { *(uint16_t *)(l + 0x3C) = (uint16_t)lead_card; l[0x3E] = ((const uint8_t *)SzDuel_GetCardConstInfo(lead_card))[0]; }
                if (lead_type >= 0) l[0x3E] = (uint8_t)((l[0x3E] & 0xE0) | (lead_type & 0x1F));
            }
        }
        if (IS_ATTACK(kind)) {   /* class 1 battle effects strip the opponent's bonuses: give it some to strip (+500) */
            uint32_t code = 0, param = 0;
            card_effect(ent[ci_].card, 0, &code, &param);
            if ((code >> 8) == 2) {   /* terrain painters: the board's terrain set to another value first, so the change shows */
                int i, v = (int)(param & 0xFFFF) == 0 ? 1 : 0;
                for (i = 0; i < 49; i++) *(uint8_t *)(uintptr_t)(0x00318E60u + (uint32_t)i * 0x1C + 0x16) = (uint8_t)v;
            }
            if ((code >> 8) == 1) {
                uint8_t *o = ntrib && trib_side[0] == 1 && !trib_down && made[NBOARD] ? made[NBOARD] : made[B_DEFENDER];
                if (o) { *(int16_t *)(o + 0x38) += 500; *(int16_t *)(o + 0x3A) += 500; }
            }
        }
        if (kind != K_CONTINUOUS) snap(&before);
        D32(0x6E8) = 999;   /* no effect message yet (what runs replaces it) */
        neffects = 0;
        presses = 0;
        D8(0xD66) &= (uint8_t)~0x14;   /* F66 b2, b4 */
        if (kind == K_PROBE) {
            if (probe == 'S') D32(0xC60) = 32u << 16;   /* the standby phase, as nature effects */
            else if (probe == 'M' && probe_unit) {      /* Dark Hole opened in place, as a player does */
                D8(0xD55) = 0; D8(0xD56) = probe_unit[0x45];
                D32(0x6C8) = (uint32_t)(uintptr_t)probe_unit;
                probe_unit[0x57] |= 0x04;
                ACT = 0x38;
            } else if (probe == 'E' && probe_unit) {    /* Legendary Sword onto it: a move ending on it (state 0x3D) */
                D8(0xD55) = 0; D8(0xD56) = probe_unit[0x45];
                D32(0x6C8) = (uint32_t)(uintptr_t)probe_unit; D32(0x6CC) = (uint32_t)(uintptr_t)test_unit;
                D8(0xD5B) = 0; D8(0xD59) = 1; D8(0xCCB) = test_unit[0x40]; D8(0xCFC) = test_unit[0x41];
                ACT = 0x3D;
            } else if (probe == 'T' && made[B_ATTACKER] && made[B_DEFENDER]) {   /* side 0 attacks next to Mirror Force */
                extern int Chk_TrapA(int side, int id, int x, int z, void *info, int phase);
                extern int Ta_FinishMove(int side, int id, int x, int z, void *info, int phase);
                uint8_t *mv = made[B_ATTACKER], *tg = made[B_DEFENDER];
                uint32_t v;
                D8(0xD55) = 0; D8(0xD56) = mv[0x45];
                D32(0x6C8) = (uint32_t)(uintptr_t)mv; D32(0x6CC) = (uint32_t)(uintptr_t)tg;
                D8(0xD5B) = 0; D8(0xD59) = 1; D8(0xCCB) = tg[0x40]; D8(0xCFC) = tg[0x41];
                v = (uint32_t)Chk_TrapA(0, mv[0x45], tg[0x40], tg[0x41], (void *)(uintptr_t)(DUEL + 0x6E8), 0);
                if (v) D32(0xC70) = v;
                else D32(0xC64) = (uint32_t)Ta_FinishMove(0, mv[0x45], tg[0x40], tg[0x41], (void *)(uintptr_t)(DUEL + 0xC40), 0);
            }
        } else if (kind == K_CONTINUOUS) {
            /* nothing to set off: it stands while the card is face up; what it changed is measured as the board settles */
        } else if (kind == K_NATURAL) {
            /* the standby phase from its unit walk (Ta_Do_StandbyPhase step 32 on: the turn owner's face-up defence-mode
             * units' nature effects, Ta_ManageNaturalEffectInStandbyPhase), through the duel's busy word C60 */
            {   /* the delay classes (0x0C evolutions, 0x46) act when their count reaches 1: due now */
                extern int SzDuel_SetUnitDelayCount(int side, int unit, signed char n);
                uint32_t code = 0, param = 0;
                card_effect(ent[ci_].card, 2, &code, &param);
                if ((code >> 8) == 0xC || (code >> 8) == 0x46) SzDuel_SetUnitDelayCount(0, test_unit[0x45], 1);
            }
            D32(0xC60) = 32u << 16;
            {   /* what the standby phase checks (logged once per card) */
                extern int SzDuel_GetUnitStatus(int side, int unit, int k), SzDuel_GetTurnOwner(void);
                extern void *Ta_GetUnitEffect(int side, int unit, int k);
                int sl = test_unit[0x45];
                hw_log(2, "effectsweep: nature: turn owner %d, unit 0.%d status1 %d status4 %d status5 %d, entry %p, 0x57 %02x",
                       SzDuel_GetTurnOwner(), sl, SzDuel_GetUnitStatus(0, sl, 1), SzDuel_GetUnitStatus(0, sl, 4),
                       SzDuel_GetUnitStatus(0, sl, 5), Ta_GetUnitEffect(0, sl, 2), test_unit[0x57]);
            }
        } else if (kind == K_POWERUP || kind == K_TRAP || kind == K_FLIP_BATTLE || IS_ATTACK(kind) || kind == K_DESTROY) {
            /* a unit arriving where another stands, as the duel's move ends (state 0x3D: Ta_FinishMove with the
             * destination from the move's path, duel+0xCCB/0xCFC [step]): the power-up onto side 0's monster (equip),
             * or side 0's monster onto side 1's (an attack, from state 0x3C: first the check for an enemy trap within a
             * cell, Chk_TrapA, then the battle and the traps it sets off) */
            uint8_t *mover = kind == K_TRAP ? made[B_ATTACKER] : test_unit;   /* a battle flip: the face-down card attacks */
            uint8_t *target = kind == K_POWERUP ? made[B_EQUIP_TARGET] : made[B_DEFENDER];
            if ((kind == K_DESTROY || (IS_ATTACK(kind) && kind_strong)) && ntrib && made[NBOARD + ntrib - 1]) target = made[NBOARD + ntrib - 1];   /* the 4,000-attack one */
            else if ((IS_ATTACK(kind) || kind == K_FLIP_BATTLE) && ntrib && trib_side[0] == 1 && !trib_down && made[NBOARD])
                target = made[NBOARD];
            if (!mover || !target) { measure_reset(); write_line("no-board"); st = S_NEXT; return; }
            D8(0xD55) = 0; D8(0xD56) = mover[0x45];
            D32(0x6C8) = (uint32_t)(uintptr_t)mover;
            D32(0x6CC) = (uint32_t)(uintptr_t)target;
            D8(0xD5B) = 0; D8(0xD59) = 1;
            D8(0xCCB) = target[0x40]; D8(0xCFC) = target[0x41];
            if (kind == K_POWERUP) ACT = 0x3D;
            else {   /* what the attack's arrival asks (state 0x3C, then 0x3D), handed to the duel's busy words, which
                      * SzDuel_Act runs from the calm board as it runs them mid-move */
                extern int Chk_TrapA(int side, int id, int x, int z, void *info, int phase);
                extern int Ta_FinishMove(int side, int id, int x, int z, void *info, int phase);
                uint32_t v = (uint32_t)Chk_TrapA(0, mover[0x45], target[0x40], target[0x41], (void *)(uintptr_t)(DUEL + 0x6E8), 0);
                if (v) D32(0xC70) = v;
                else D32(0xC64) = (uint32_t)Ta_FinishMove(0, mover[0x45], target[0x40], target[0x41], (void *)(uintptr_t)(DUEL + 0xC40), 0);
            }
        } else {
            /* opened as a player confirms a card in place face up: the unit selected, its open bit (status 0x04), the
             * duel to state 0x38 (SzDuel_Act: Ta_Open, then the end of the move) */
            D8(0xD55) = 0; D8(0xD56) = test_unit[0x45];
            D32(0x6C8) = (uint32_t)(uintptr_t)test_unit;
            test_unit[0x57] |= 0x04;
            ACT = 0x38;
        }
        measure_reset();
        t_last = now;
        st = S_RUN;
        return;
    case S_RUN: {
        double ms = (now - t_last) * 1000.0, v = (gfx_t_vu1 - vu1_0) - (gfx_t_gif_in_vu1 - vg0);
        unsigned sn;
        uintptr_t s;
        t_last = now;
        frames++;
        sum += ms;
        if (ms > worst) worst = ms;
        if (v > vu1_max) vu1_max = v;
        vu1_0 = gfx_t_vu1; vg0 = gfx_t_gif_in_vu1;
        if (++win_frames >= 30) {
            unsigned t = traps_now();
            if (t - traps_window > traps_peak) traps_peak = t - traps_window;
            traps_window = t;
            win_frames = 0;
        }
        s = ee_fp_top_site(&sn);
        if (s && sn > site_n) { site = s; site_n = sn; }
        {
            int e = (int)(D32(0x6E8) & 0x7FFF);
            if (e != 999 && (!neffects || effects_seen[neffects - 1] != e) && neffects < 8) effects_seen[neffects++] = e;
        }
        if (SzGame_GetMode(0) != 1) { write_line("duel-ended"); st = S_DONE; return; }
        if (frames == 600 || frames == RUN_MAX) {   /* a slow one: what it waits on */
            int k;
            char ub[400];
            int len = 0;
            for (k = 0; k < 2; k++) {
                int x, z, id;
                for (x = 0; x < 7; x++) for (z = 0; z < 7; z++)
                    if ((id = SzDuel_GetMapUnitID(x, z)) >= 0 && (id >> 8) == k && len < 360) {
                        const uint8_t *u = (const uint8_t *)SzDuel_GetUnit(k, id & 0xFF);
                        extern int SzDuel_GetUnitCtlRateC(int side, int unit), SzDuel_GetUnitCtlRateM(int side, int unit);
                        len += snprintf(ub + len, sizeof ub - len, " %d.%d@%d,%d:%02x/m%d%s/c%d/m%d", k, id & 0xFF, x, z,
                                        u ? u[0x57] : 0, u ? u[0x46] : -1, u && SzModel_IsModelLoading(u[0x46]) ? "L" : "",
                                        SzDuel_GetUnitCtlRateC(k, id & 0xFF), SzDuel_GetUnitCtlRateM(k, id & 0xFF));
                    }
            }
            hw_log(2, "effectsweep: frame %u of card %d: act %02x d55 %d d56 %d busy %x %x %x %x %x %x %x %x f64-66 %02x %02x %02x "
                      "effects %d view %p eff %x %x %x %x; units%s", frames, ent[ci_].card, ACT, D8(0xD55), D8(0xD56), D32(0xC5C),
                   D32(0xC60), D32(0xC64), D32(0xC68), D32(0xC6C), D32(0xC70), D32(0xC74), D32(0xC78), D8(0xD64), D8(0xD65),
                   D8(0xD66), SzEffect_IsUse2(-1, -1), SzView_InqRequest(-1, -1), D32(0x6E8), D32(0x6EC), D32(0x6F0),
                   D32(0x6F4), ub);
            {   /* the running effect's visual modules (its work area duel+0x700: count at +0x80 bits 1-5, ids at +0x82) */
                extern int TaEffect_IsLoadModule(void *temp);
                extern uint8_t *SzEffect_GetModuleInfo(int kind, int id);
                const uint8_t *t = (const uint8_t *)(uintptr_t)(DUEL + 0x700);
                int cnt = (t[0x80] >> 1) & 0x1F, m;
                char mb[160];
                int ml = 0;
                for (m = 0; m < cnt && m < 8; m++) {
                    int id = *(const uint16_t *)(t + 0x82 + 2 * m);
                    const uint8_t *mi = SzEffect_GetModuleInfo(0, id);
                    ml += snprintf(mb + ml, sizeof mb - ml, " %03x:%d", id, mi ? mi[0] & 7 : -9);
                }
                hw_log(2, "effectsweep: modules ready %d, %d listed:%s", TaEffect_IsLoadModule((void *)t), cnt, mb);
                if (ACT == 0x3C) {   /* the attack's approach: the units turning to face each other, file loads */
                    extern int SzDuel_TrimUnitDir(int a, int b, int c, int d), SzFile_InqRequestEx(void);
                    const uint8_t *a6 = (const uint8_t *)(uintptr_t)D32(0x6C8), *c6 = (const uint8_t *)(uintptr_t)D32(0x6CC);
                    hw_log(2, "effectsweep: approach: turning %d, file requests %d, attacker %d.%d rot %d, defender %d.%d rot %d",
                           a6 && c6 ? SzDuel_TrimUnitDir(a6[0x44], a6[0x45], c6[0x44], c6[0x45]) : -1, SzFile_InqRequestEx(),
                           a6 ? a6[0x44] : -1, a6 ? a6[0x45] : -1, a6 ? *(const int32_t *)(a6 + 0x30) : 0,
                           c6 ? c6[0x44] : -1, c6 ? c6[0x45] : -1, c6 ? *(const int32_t *)(c6 + 0x30) : 0);
                }
            }
        }
        if (frames > 300 && frames % 40 == 0 && !calm()) {
            /* still going: an effect that asks the player (a card to pick: Monster Reborn, Change of Heart) gets
             * Circle, the controller again after (pad 0's script, runtime/pad.c) */
            int rt_pad_script_add(unsigned frame, const char *buttons);
            void rt_pad_script_release(void);
            rt_pad_script_add(rt_vblanks() + 1, "circle");
            rt_pad_script_add(rt_vblanks() + 7, "-");
            rt_pad_script_release();
            presses++;
        }
        if (frames > 10 && calm()) {
            if (++done_frames >= 4) { write_line("ok"); st = S_NEXT; }
        } else {
            done_frames = 0;
            if (frames > RUN_MAX) { write_line(TURN != 0 ? "turn-passed" : "timeout"); unstick(); wait = 0; st = S_NEXT; }
        }
        return;
    }
    case S_DONE:
        hw_log(2, "effectsweep: done, %u effects run, %u flagged (Logs\\DotR-PC-issues.txt), %u listed as not run", swept,
               flagged, not_run);
        if (csv) fclose(csv);
        csv = NULL;
        st = S_OFF;
        rt_exit(0);
        return;
    }
}
#endif
