/*
 * Experiments (branch "experiments"): game changes tried out on top of the port, not part of the faithful game.
 *
 * Fusion monsters with a violet card body, like the Fusion frame of the modern card game. The game has no fusion
 * card type: a card counts as a fusion monster when it is the result of a recipe in the fusion table (FusionDat at
 * 0x0029E830, 0x67AC packed entries: material 1 bits 0-9, material 2 bits 10-19, result bits 20-29; 95 results).
 * Only a card a fusion made in this duel is violet (a Mavelus in the hand is a normal card; the one a fusion puts on
 * the board is not): Ta_Eff_100, where a fusion's result is put on the board (field and hand fusions alike), calls
 * rt_fusion_mark with that unit; SzDuel_DelUnit unmarks a unit leaving the board, a duel's start clears them all
 * (gen/rules.json source patches). SzDuel_SetupCard_Pipe asks rt_fusion_unit for each card face it draws and wraps
 * the body sprite of such a unit in two palette uploads (rt_fusion_clut_pipe, below).
 *
 *   DOTR_FUSION_TINT=0      off
 *   DOTR_FUSION_TINT_ALL=1  every monster drawn violet (to look at the colour)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define FUSION_TABLE ((const volatile uint32_t *)(uintptr_t)0x0029E830u)   /* the game's FusionDat, at its PS2 address */
#define FUSION_ENTRIES 0x67AC

static int fus_init, fus_on = 1, fus_all;
static unsigned char is_fusion[0x400];

static void fusion_setup(void)
{
    const char *e = getenv("DOTR_FUSION_TINT");
    int i;
    fus_init = 1;
    if (e && e[0] == '0' && e[1] == 0) { fus_on = 0; return; }
    for (i = 0; i < FUSION_ENTRIES; i++) is_fusion[(FUSION_TABLE[i] >> 20) & 0x3FF] = 1;
    fus_all = getenv("DOTR_FUSION_TINT_ALL") != NULL;
}

/* ---- the purple body as a recoloured palette (the look chosen from previews: a deeper violet, #8250A0) ----------
 *
 * The card bodies are 8-bit textures with a 256-colour CT16 palette, kept in TexSys.mrg, which the game loads whole
 * at 0x912000 (SzText_LoadMerge case 11). The palette of slot k is the k-th 16x16 image transfer in it (TRXREG 16x16,
 * IMAGE GIFtag of 32 quadwords). For a fusion monster's body the game's packet gets an upload of a purple copy of
 * that palette to the body texture's CBP just before the body sprite (its TEX0 has CLD 1: the GS reloads the CLUT
 * from memory at that TEX0), and of the original right after it. Built here from the disc's own palette: gold and
 * orange entries (saturation over 0.15, hue up to 72 degrees) moved toward the violet with half their hue spread
 * kept, saturation and value scaled from the gold body's average (hue 37, saturation 0.54, value 0.81); greys and the
 * cream boxes stay. */
#define TEXSYS_ADDR 0x00912000u
#define TEXSYS_SIZE 0x0011E800u
#define NSLOT 8

static int pal_init, pal_ok[NSLOT];
static uint16_t pal_orig[NSLOT][256], pal_purple[NSLOT][256], pal_ui[NSLOT][256];   /* ui: the lighter window violet */

static void hsv_of(double r, double g, double b, double *h, double *s, double *v)
{
    double mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b), d = mx - mn;
    *v = mx; *s = mx > 0 ? d / mx : 0;
    if (d <= 0) { *h = 0; return; }
    if (mx == r) *h = fmod((g - b) / d, 6.0); else if (mx == g) *h = (b - r) / d + 2.0; else *h = (r - g) / d + 4.0;
    *h /= 6.0; if (*h < 0) *h += 1.0;
}

static void rgb_of(double h, double s, double v, double *r, double *g, double *b)
{
    double hh = fmod(h, 1.0) * 6.0, c = v * s, x = c * (1 - fabs(fmod(hh, 2.0) - 1)), m = v - c;
    int k = (int)hh;
    double rr = 0, gg = 0, bb = 0;
    switch (k) { case 0: rr = c; gg = x; break; case 1: rr = x; gg = c; break; case 2: gg = c; bb = x; break;
                 case 3: gg = x; bb = c; break; case 4: rr = x; bb = c; break; default: rr = c; bb = x; break; }
    *r = rr + m; *g = gg + m; *b = bb + m;
}

/* the violets: the card body's (130, 80, 160) and the detail window's lighter one (165, 125, 205), black text on it */
static const int VIOLET_BODY[3] = { 130, 80, 160 }, VIOLET_UI[3] = { 165, 125, 205 };

static uint16_t purple_to(uint16_t c, const int *to)
{
    const double ref_h = 37.0 / 360.0, ref_s = 0.54, ref_v = 0.81;   /* the gold body's average */
    double r = ((c & 31) << 3) / 255.0, g = (((c >> 5) & 31) << 3) / 255.0, b = (((c >> 10) & 31) << 3) / 255.0;
    double h, s, v, th, ts, tv, nr, ng, nb;
    hsv_of(to[0] / 255.0, to[1] / 255.0, to[2] / 255.0, &th, &ts, &tv);
    hsv_of(r, g, b, &h, &s, &v);
    if (!(s > 0.15 && h <= 0.2)) return c;
    h = fmod(th + (h - ref_h) * 0.5 + 1.0, 1.0);
    s = s * ts / ref_s; if (s > 1) s = 1;
    v = v * tv / ref_v; if (v > 1) v = 1;
    rgb_of(h, s, v, &nr, &ng, &nb);
    return (uint16_t)((c & 0x8000) | ((int)(nr * 255 + 0.5) >> 3) | (((int)(ng * 255 + 0.5) >> 3) << 5) |
                      (((int)(nb * 255 + 0.5) >> 3) << 10));
}

static void palettes_setup(void)
{
    const uint8_t *t = (const uint8_t *)(uintptr_t)TEXSYS_ADDR;
    uint32_t o;
    int k = 0;
    pal_init = 1;
    if (memcmp(t, "RH2", 3) != 0) return;   /* TexSys.mrg is not there (yet): tried again next time */
    for (o = 0x40; o + 0x220 <= TEXSYS_SIZE && k < NSLOT; o += 16) {
        uint64_t tag, trxreg;
        memcpy(&tag, t + o, 8);
        memcpy(&trxreg, t + o - 0x20, 8);
        if (tag == 0x0800000000008020ull && trxreg == 0x0000001000000010ull) {   /* IMAGE x32 after TRXREG 16x16 */
            int i;
            memcpy(pal_orig[k], t + o + 16, 512);
            for (i = 0; i < 256; i++) {
                pal_purple[k][i] = purple_to(pal_orig[k][i], VIOLET_BODY);
                pal_ui[k][i] = purple_to(pal_orig[k][i], VIOLET_UI);
            }
            pal_ok[k] = 1;
            k++;
        }
    }
}

/* The packet for one CLUT upload (purple or the original) of card texture slot to the CBP in tex0, at packet:
 * DMA cnt, VIF FLUSH + DIRECTHL, GIF A+D (BITBLTBUF CT16, TRXPOS, TRXREG 16x16, TRXDIR), IMAGE of 32 quadwords.
 * Returns the packet's end (packet itself when there is nothing to upload). */
int rt_fusion_clut_pipe(int packet, uint64_t tex0, int slot, int purple)
{
    uint64_t *c = (uint64_t *)(uintptr_t)(uint32_t)packet;
    uint32_t cbp = (uint32_t)((tex0 >> 37) & 0x3FFF);
    if (!fus_init) fusion_setup();
    if (!pal_init || !pal_ok[0]) palettes_setup();
    if (!fus_on || slot < 0 || slot >= NSLOT || !pal_ok[slot] || ((tex0 >> 51) & 0xF) != 2) return packet;
    c[0] = 0x10000000ull | 38;                                   /* DMA cnt, 38 quadwords */
    c[1] = 0x11000000ull | ((uint64_t)(0x51000000u | 38) << 32);  /* FLUSH, DIRECTHL 38 */
    c[2] = 0x1000000000000004ull; c[3] = 0xE;                    /* A+D x4 */
    c[4] = ((uint64_t)cbp << 32) | (1ull << 48) | (2ull << 56); c[5] = 0x50;   /* BITBLTBUF: CT16, width 64 */
    c[6] = 0; c[7] = 0x51;                                        /* TRXPOS */
    c[8] = 16ull | (16ull << 32); c[9] = 0x52;                    /* TRXREG 16x16 */
    c[10] = 0; c[11] = 0x53;                                      /* TRXDIR host -> local */
    c[12] = 0x0800000000008020ull; c[13] = 0;                     /* IMAGE x32, EOP */
    memcpy(c + 14, purple == 2 ? pal_ui[slot] : purple ? pal_purple[slot] : pal_orig[slot], 512);   /* 2: the window's */
    return packet + (14 + 64) * 8;
}

/* 1 when card is a fusion monster (and the purple body is on) */
int rt_fusion_is(int card)
{
    if (!fus_init) fusion_setup();
    return fus_on && card >= 0 && card < 0x400 && (is_fusion[card] || fus_all);
}

/* ---- the board units fusions made in this duel --------------------------------------------------------------- */
#define NMARK 32
static struct { void *unit; int card; } marks[NMARK];

static void shown_clear(void);
void rt_fusion_clear(void) { memset(marks, 0, sizeof marks); shown_clear(); }

void rt_fusion_unmark(void *unit)
{
    int i;
    for (i = 0; i < NMARK; i++) if (marks[i].unit == unit) marks[i].unit = NULL;
}

void rt_fusion_mark(void *unit, int card)
{
    int i;
    if (!unit) return;
    shown_clear();   /* the result is on the board now (in a chain the one before it was placed or used up) */
    rt_fusion_unmark(unit);
    for (i = 0; i < NMARK; i++)
        if (!marks[i].unit) { marks[i].unit = unit; marks[i].card = card; return; }
}

/* 1 when the card being drawn is a unit a fusion made (still holding that card), or with DOTR_FUSION_TINT_ALL any */
unsigned int rt_vblanks(void);   /* runtime/threads.c */
/* the fusion results shown while they play out, before they are placed: more than one in a chain of fusions
 * (A + B -> C, then C + D -> E: C stays violet while it fuses on); emptied when a result is placed */
#define NSHOWN 8
static struct { int card; unsigned at; } shown[NSHOWN];
static int nshown;

static void shown_clear(void) { nshown = 0; }

void rt_fusion_showing(int card)
{
    int i;
    if (card < 0 || card >= 0x400 || card == 999) return;
    for (i = 0; i < nshown; i++) if (shown[i].card == card) break;
    if (i == nshown) { if (nshown == NSHOWN) memmove(shown, shown + 1, sizeof shown[0] * --nshown); i = nshown++; }
    shown[i].card = card;
    shown[i].at = rt_vblanks();
}

int rt_fusion_unit(void *unit, int card)
{
    int i;
    if (!fus_init) fusion_setup();
    if (!fus_on || !unit) return 0;
    if (fus_all) return 1;
    for (i = 0; i < NMARK; i++) if (marks[i].unit == unit && marks[i].card == card) return 1;
    /* a fusion's result shown before it is on the board (the card the swirl ends on): the result card while the
     * fusion plays out, until it is placed and marked (rt_fusion_showing) */
    for (i = 0; i < nshown; i++)
        if (shown[i].card == card && rt_vblanks() - shown[i].at <= 1200) return 1;
    return 0;
}

/* ---- the card detail window (Triangle) in violet ----------------------------------------------------------------
 * lSzDuel_DrawBuildDeck_Detail_Basic_Pipe colours its boxes, and its caller the window, from the side colour table
 * (gSzDuel_aaicolRgba at 0x002BE840: per index a top and a bottom BGRA) by card kind: 7 normal monster, 11 effect
 * monster. It knows the card number only, so the window turns violet while a unit a fusion made holds that card:
 * entries 7 and 11 get violet copies (the lighter window violet), put back when the window shows another card or
 * none of its tabs has been drawn for 10 fields (the other tabs keep it: rt_fusion_detail_alive). The picture frame
 * (window parts style 11, texture slot 7) gets the slot's palette swapped around each part (rt_fusion_frame). */
#define SIDE_COLORS ((uint8_t *)(uintptr_t)0x002BE840u)
void rt_on_vblank(void (*fn)(void));   /* runtime/threads.c */
static uint8_t col_saved[2][8];
static int col_on, col_idle, col_hooked;

static void col_put(int on)
{
    static const int idx[2] = { 7, 11 };
    int k, c;
    if (on == col_on) return;
    for (k = 0; k < 2; k++) {
        uint8_t *e = SIDE_COLORS + idx[k] * 8;
        if (on) {
            memcpy(col_saved[k], e, 8);
            for (c = 0; c < 2; c++) {   /* top, bottom: B G R A */
                uint8_t *p = e + c * 4;
                uint16_t v = purple_to((uint16_t)(0x8000 | (p[2] >> 3) | ((p[1] >> 3) << 5) | ((p[0] >> 3) << 10)), VIOLET_UI);
                p[2] = (uint8_t)((v & 31) << 3); p[1] = (uint8_t)(((v >> 5) & 31) << 3); p[0] = (uint8_t)(((v >> 10) & 31) << 3);
            }
        } else memcpy(e, col_saved[k], 8);
    }
    col_on = on;
}

static void col_tick(void) { if (col_on && ++col_idle > 10) col_put(0); }

void rt_fusion_detail(int card)
{
    int i, fused = 0;
    if (!fus_init) fusion_setup();
    if (!col_hooked) { col_hooked = 1; rt_on_vblank(col_tick); }
    for (i = 0; i < NMARK; i++) if (marks[i].unit && marks[i].card == card) fused = 1;
    if (fus_on && fus_all) fused = 1;
    col_idle = 0;
    col_put(fus_on && fused);
}

void rt_fusion_detail_alive(void) { col_idle = 0; }

static int frame_on;
void rt_fusion_frame(int on) { frame_on = on && col_on; }
int rt_fusion_frame_on(void) { return frame_on; }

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
        rt_on_vblank(preview_tick);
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

/* ---- a hand fusion's result: pending until the UI adds it (it removes the two units, then adds the result with
 * SzDuel_AddUnit, outside Ta_Eff_100). rt_fusion_pending at the effect's start, while both units are on the board;
 * rt_fusion_added from SzDuel_AddUnit2 for each new unit: one holding the pending card within 20 s is marked. */
unsigned int rt_vblanks(void);   /* runtime/threads.c */
static int pend_card = -1;
static unsigned pend_at;

void rt_fusion_pending(int unit1, int unit2)
{
    int c1 = SzDuel_GetUnitCardNo(unit1 >> 8, unit1 & 0xFF), c2 = SzDuel_GetUnitCardNo(unit2 >> 8, unit2 & 0xFF);
    unsigned f = (c1 >= 0 && c1 < 0x400 && c2 >= 0 && c2 < 0x400) ? Fusion(c1, c2) : 999;
    pend_card = f != 999 ? (int)f : -1;
    pend_at = rt_vblanks();
    rt_fusion_showing(pend_card);
}

void rt_fusion_added(void *unit)
{
    int card;
    if (pend_card < 0 || !unit) return;
    if (rt_vblanks() - pend_at > 1200) { pend_card = -1; return; }
    card = *(const uint16_t *)((const uint8_t *)unit + 0x3C);
    if (card == pend_card) { rt_fusion_mark(unit, card); pend_card = -1; }
}
