/*
 * mods/fusion_preview.c - mod "fusion_preview" (DotR-PC.ini: mod_fusion_preview=1): on the player's turn, what the
 * cards being combined will make, worked out step by step as the game does it, in a strip at the top of the picture.
 * Off unless turned on (mods/README.md). Hook points: gen/rules.json mod_hooks (mod "fusion_preview": rt_ui_note).
 *
 * Also the developer trace it was built on: DOTR_UI_TRACE=1 (or a file ui-trace.flag next to the game) logs what the
 * human player's duel UI does, mod or not.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mods.h"
void rt_on_vblank(void (*fn)(void));   /* runtime/threads.c */

/* ---- DOTR_UI_TRACE=1: what the human player's duel UI does (to build the fusion preview on) ---------------------
 * Each field: the hands with their pick tags, the cursors, the board cells reachable now (the movable map) and the
 * duel state's UI bytes 0xC80-0xD70, logged when they change; plus the calls rt_ui_note gets (gen/rules.json). */
void hw_log(int level, const char *fmt, ...);
unsigned char SzDuel_GetMapMovable(int x, int y);
#define DUEL_BASE 0x00317490u
static int ui_trace = -1;
static uint8_t ui_prev[0xD70];

static void ui_tick(void)
{
    const uint8_t *d = (const uint8_t *)(uintptr_t)DUEL_BASE;
    char line[600];
    int n = 0, s, i, x, y, reach = 0, minv = 0xFF, mx = -1, mz = -1;
    for (s = 0; s < 2; s++) {
        const uint16_t *h = (const uint16_t *)(d + s * 0x350 + 0x324);
        n += snprintf(line + n, sizeof line - n, "S%d hand", s);
        for (i = 0; i < 5; i++) n += snprintf(line + n, sizeof line - n, " %x:%03x", h[i] >> 12, h[i] & 0xFFF);
        n += snprintf(line + n, sizeof line - n, " cur %d,%d f346 %02x | ", d[s * 0x350 + 0x33D], d[s * 0x350 + 0x33E],
                      d[s * 0x350 + 0x346]);
    }
    for (y = 0; y < 7; y++)
        for (x = 0; x < 7; x++) {
            unsigned v = SzDuel_GetMapMovable(x, y);
            if (v < 0xFF) { reach++; if ((int)v < minv) { minv = (int)v; mx = x; mz = y; } }
        }
    n += snprintf(line + n, sizeof line - n, "movable %d (min %d at %d,%d)", reach, minv, mx, mz);
    {
        static char prev_line[600];
        if (strcmp(line, prev_line)) { hw_log(2, "ui: %s", line); strcpy(prev_line, line); }
    }
    {
        char dl[600]; int m = 0, k;
        for (k = 0xC80; k < 0xD70 && m < 560; k++)
            if (d[k] != ui_prev[k]) m += snprintf(dl + m, sizeof dl - m, " %03x:%02x>%02x", k, ui_prev[k], d[k]);
        if (m) hw_log(2, "ui: state%s", dl);
        memcpy(ui_prev + 0xC80, d + 0xC80, 0xD70 - 0xC80);
    }
}

static int pick_side = -1, pick_unit = -1;   /* the board unit last picked up (its movement range worked out) */
static void preview_tick(void);

void rt_ui_note(const char *what, int a, int b, int c, int dd)
{
    if (what && !strcmp(what, "CalcUnitMovable")) { pick_side = a; pick_unit = b; }
    if (ui_trace < 0) {
        if (mod_on("fusion_preview")) rt_on_vblank(preview_tick);
        FILE *flag = fopen("ui-trace.flag", "rb");   /* or a file of that name next to the game (Steam's start) */
        ui_trace = getenv("DOTR_UI_TRACE") != NULL || flag != NULL;
        if (flag) fclose(flag);
        if (ui_trace) rt_on_vblank(ui_tick);
    }
    if (ui_trace && what && strcmp(what, "init")) hw_log(2, "ui: call %s %d %d %d %d", what, a, b, c, dd);
}

/* ---- the fusion / power-up preview: the whole chain at the top of the picture ----------------------------------
 * On a human player's turn (duelist id 100 and up), each field:
 *   - choosing hand cards (duel UI step 0xD57 = 0x43-0x46): the card of theirs on the cursor's cell (the chain goes
 *     onto it) and the picked hand cards in their pick order (tag bits 12-15);
 *   - moving a board card (step 0x1D): the card picked up (rt_ui_note CalcUnitMovable) onto the cursor's cell: one
 *     of theirs, or an opponent's power-up.
 * Each step as the game works the chain out (Ta_GetComboResult): two monsters fuse (Fusion) or the later one stays;
 * a monster and a power-up: Do_Chk_Enc says whether it applies (bit 30: the monster becomes another card); anything
 * else: the later card replaces. Drawn by the window (gfx_set_overlay), names from the disc (rt_card_name). */
long long SzGame_GetMode(int which);
unsigned int Fusion(int a, int b);
int Do_Chk_Enc(int monster, int powerup);
void *SzDuel_GetCardConstInfo(int card);
int SzDuel_GetMapUnitID(int x, int z);
int SzDuel_GetUnitCardNo(int side, int unit);
int SzDuel_GetUnit(int side, int unit);
const char *rt_card_name(int card, char *out, int cap);
void gfx_set_overlay(const char *utf8);
#define ARROW "\xE2\x86\x92"

static int card_kind(int card)
{
    const uint8_t *c = card >= 0 && card < 0x400 ? (const uint8_t *)SzDuel_GetCardConstInfo(card) : NULL;
    return c ? c[0] >> 5 : -1;
}

static const char *nm(int card, char *buf) { return rt_card_name(card, buf, 64); }

/* ---- power-ups, worked out without side effects --------------------------------------------------------------
 * Do_Chk_Enc can call the game's random generator (a power-up that turns a monster into a random card), so the
 * preview, asked every field, never calls it: the same tables read directly. EnchMatch (equipMatchTable, 0x29D580):
 * 7 bytes of bits per monster, one per power-up card from 0x2F0; the power-up's kind (D_0029D1F0) and value
 * (AnmPat_Bakura_used_for_EnchantScore, 0x29CF32): kind 0 with a value adds it to ATK and DEF (Enchant), kind 4
 * turns the monster into another card. */
#define ENC_MATCH ((const volatile uint8_t *)(uintptr_t)0x0029D580u)
#define ENC_KIND  ((const volatile uint8_t *)(uintptr_t)0x0029D1F0u)
#define ENC_VAL   ((const volatile uint16_t *)(uintptr_t)0x0029CF32u)
#define ENC_RANDOM (-2)

/* -1: does not apply; 0: applies (*bonus to ATK and DEF); a card: the monster becomes it; ENC_RANDOM: a random card */
static int enc_result(int mon, int pu, int *bonus)
{
    int bit = pu - 0x2F0, val, kind;
    *bonus = 0;
    if (mon < 0 || mon >= 0x356 || bit < 0 || bit >= 56 || !((ENC_MATCH[mon * 7 + (bit >> 3)] >> (bit % 8)) & 1)) return -1;
    kind = ENC_KIND[pu]; val = ENC_VAL[pu];
    if (kind == 4) {
        if (val == 6) return 0x111;
        if (val == 7) return 0x1AB;
        if (val == 8 && mon == 0x156) return 0x1E8;
        if (val == 8 && mon == 7) return 0x1F5;
        if (val == 9 && (mon == 0x10 || mon == 0x11 || mon == 0xA7 || mon == 0x14C || mon == 0x17B)) return ENC_RANDOM;
        return 0;
    }
    if (kind == 0 && val > 0) *bonus = val;
    return 0;
}

static void card_stats(int card, int *atk, int *def)
{
    const uint8_t *c = card >= 0 && card < 0x400 ? (const uint8_t *)SzDuel_GetCardConstInfo(card) : NULL;
    *atk = c ? (*(const uint16_t *)(c + 8) & 0x1FFF) : 0;
    *def = c ? (*(const uint16_t *)(c + 10) & 0x1FFF) : 0;
}

typedef struct chainres { int card, any, powered, bonus_atk, bonus_def, random; } chainres;

/* what adding card nx to a result ret does: 'F' fusion, 'P' a power-up that applies, 0 nothing */
static char pair_kind(int ret, int nx)
{
    int k0, k1, b;
    if (ret == 999 || nx == 999) return 0;
    k0 = card_kind(ret); k1 = card_kind(nx);
    if (k0 == 0 && k1 == 0) return Fusion(ret, nx) != 999 ? 'F' : 0;
    if (k0 == 0 && k1 == 2) return enc_result(ret, nx, &b) != -1 ? 'P' : 0;
    if (k0 == 2 && k1 == 0) return enc_result(nx, ret, &b) != -1 ? 'P' : 0;
    return 0;
}

/* the chain c[0..n-1] as Ta_GetComboResult works it out (c[0] 999: nothing on the field, else bonus0 is the field
 * unit's bonus), with a line per step in steps (when not NULL) */
static void chain_eval(const int *c, int n, int bonus0_atk, int bonus0_def, chainres *r, char *steps, int cap)
{
    char a[64], b[64], x[64];
    int i, len = 0;
    memset(r, 0, sizeof *r);
    r->card = c[0]; r->bonus_atk = bonus0_atk; r->bonus_def = bonus0_def;
    if (steps) steps[0] = 0;
    for (i = 1; i < n; i++) {
        int nx = c[i], ret = r->card, k0, k1, bonus;
        if (ret == 999) { r->card = nx; r->bonus_atk = r->bonus_def = 0; continue; }
        k0 = card_kind(ret); k1 = card_kind(nx);
        if (k0 == 0 && k1 == 0) {
            unsigned f = Fusion(ret, nx);
            if (steps && len < cap)
                len += f != 999 ? snprintf(steps + len, cap - len, "%s + %s " ARROW " %s\n", nm(ret, a), nm(nx, b), nm((int)f, x))
                                : snprintf(steps + len, cap - len, "%s + %s " ARROW " no fusion, %s stays\n", nm(ret, a), nm(nx, b), nm(nx, x));
            if (f != 999) { r->card = (int)f; r->any = 1; } else r->card = nx;
            r->bonus_atk = r->bonus_def = 0; r->powered = 0;
        } else if ((k0 == 2 && k1 == 0) || (k0 == 0 && k1 == 2)) {
            int mon = k0 == 0 ? ret : nx, pu = k0 == 0 ? nx : ret, e = enc_result(mon, pu, &bonus);
            int keep = mon == ret;   /* the monster was already the result: it keeps its bonus */
            if (e == -1) {
                if (steps && len < cap) len += snprintf(steps + len, cap - len, "%s does not power up %s\n", nm(pu, a), nm(mon, b));
                r->card = nx; r->bonus_atk = r->bonus_def = 0; r->powered = 0;
            } else if (e == 0) {
                if (steps && len < cap) len += snprintf(steps + len, cap - len, "%s powers up %s\n", nm(pu, a), nm(mon, b));
                if (!keep) r->bonus_atk = r->bonus_def = 0;
                r->card = mon; r->any = 1; r->powered = 1; r->bonus_atk += bonus; r->bonus_def += bonus;
            } else {
                if (steps && len < cap)
                    len += snprintf(steps + len, cap - len, "%s + %s " ARROW " %s\n", nm(ret, a), nm(nx, b), e == ENC_RANDOM ? "a random card" : nm(e, x));
                r->card = e == ENC_RANDOM ? mon : e; r->random = e == ENC_RANDOM; r->any = 1;
                r->bonus_atk = r->bonus_def = 0; r->powered = 0;
            }
        } else {
            if (steps && len < cap) len += snprintf(steps + len, cap - len, "%s " ARROW " replaced by %s\n", nm(ret, a), nm(nx, b));
            r->card = nx; r->bonus_atk = r->bonus_def = 0; r->powered = 0;
        }
    }
}

/* "Result: <name>   ATK a / DEF d (powered up)" */
static int result_text(const chainres *r, char *out, int cap)
{
    char a[64];
    int atk, def;
    if (cap <= 1) return 0;
    if (r->random) return snprintf(out, cap, "Result: a random card");
    if (card_kind(r->card) != 0) return snprintf(out, cap, "Result: %s", nm(r->card, a));
    card_stats(r->card, &atk, &def);
    atk += r->bonus_atk; def += r->bonus_def;
    if (atk < 0) atk = 0;
    if (def < 0) def = 0;
    if (atk > 9999) atk = 9999;
    if (def > 9999) def = 9999;
    return snprintf(out, cap, "Result: %s   ATK %d / DEF %d%s", nm(r->card, a), atk, def, r->powered ? " (powered up)" : "");
}

/* the hand cards' places in the hand screen (picture pixels): badge over each card's middle, by the pick tags */
static const int hand_x[5] = { 70, 198, 320, 447, 571 };
#define HAND_BADGE_Y 116

static void preview_tick(void)
{
    const uint8_t *d = (const uint8_t *)(uintptr_t)DUEL_BASE;
    static char shown[1600];
    char text[1600] = "";
    int owner = d[0xD54], step = d[0xD57], human, c[8], n = 0;
    if (SzGame_GetMode(0) == 1 && owner < 2 && d[owner * 0x350 + 0x33C] >= 100) {
        const uint8_t *me = d + owner * 0x350;
        int cur = SzDuel_GetMapUnitID(me[0x33D], me[0x33E]);
        human = owner;
        if (step >= 0x43 && step <= 0x46) {   /* choosing hand cards: badges over the cards, the result at the top */
            const uint16_t *h = (const uint16_t *)(me + 0x324);
            int tag, i, picked = 0, len = 0, b_atk = 0, b_def = 0;
            chainres r;
            if (cur >= 0 && (cur >> 8) == human && (cur & 0xFF) != 0) {
                const uint8_t *u = (const uint8_t *)(uintptr_t)(uint32_t)SzDuel_GetUnit(human, cur & 0xFF);
                c[n++] = SzDuel_GetUnitCardNo(human, cur & 0xFF);
                if (u) { b_atk = *(const int16_t *)(u + 0x38); b_def = *(const int16_t *)(u + 0x3A); }
            } else c[n++] = 999;
            for (tag = 1; tag <= 5; tag++)
                for (i = 0; i < 5; i++)
                    if ((h[i] >> 12) == tag && (h[i] & 0xFFF) < 0x400) { c[n++] = h[i] & 0xFFF; picked++; }
            chain_eval(c, n, b_atk, b_def, &r, NULL, 0);
            if (r.card != 999 && (picked >= 1 || c[0] != 999)) {
                for (i = 0; i < 5; i++) {
                    int card = h[i] & 0xFFF;
                    char k = (h[i] >> 12) == 0 && card < 0x400 ? pair_kind(r.card, card) : 0;
                    if (k) len += snprintf(text + len, sizeof text - len, "\x01" "B %d %d %c\n", hand_x[i], HAND_BADGE_Y, k);
                }
                if (r.any) len += result_text(&r, text + len, (int)sizeof text - len);
            }
            n = 0;   /* (no step list in the hand screen) */
        } else if (step == 0x1D && pick_side == human && cur >= 0) {   /* moving a board card */
            int ts = cur >> 8, tu = cur & 0xFF;
            if (!(ts == pick_side && tu == pick_unit) && tu != 0) {
                int mover = SzDuel_GetUnitCardNo(pick_side, pick_unit), target = SzDuel_GetUnitCardNo(ts, tu);
                if (ts == human) { c[0] = target; c[1] = mover; n = 2; }
                else if (card_kind(target) == 2) { c[0] = mover; c[1] = target; n = 2; }
            }
        }
        if (n >= 2) {
            chainres r;
            int len;
            chain_eval(c, n, 0, 0, &r, text, (int)sizeof text);
            len = (int)strlen(text);
            result_text(&r, text + len, (int)sizeof text - len);
        }
    }
    if (!text[0] && getenv("DOTR_OVERLAY_TEST")) snprintf(text, sizeof text, "%s", getenv("DOTR_OVERLAY_TEST"));   /* to look at the strip */
    if (strcmp(text, shown)) { strcpy(shown, text); gfx_set_overlay(text); }
}

