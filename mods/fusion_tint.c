/*
 * mods/fusion_tint.c - mod "fusion_tint" (DotR-PC.ini: mod_fusion_tint=1): fusion monsters with a violet card body,
 * like the Fusion frame of the modern card game. Off unless turned on (mods/README.md).
 *
 * The game has no fusion card type: a card counts as a fusion monster when it is the result of a recipe in the fusion
 * table (FusionDat at 0x0029E830, 0x67AC packed entries: material 1 bits 0-9, material 2 bits 10-19, result bits
 * 20-29; 95 results). Only a card a fusion made in this duel is violet (a Mavelus in the hand is a normal card; the one
 * a fusion puts on the board is): Ta_Eff_100, where a fusion's result is put on the board (field and hand fusions
 * alike), calls rt_fusion_mark with that unit; SzDuel_DelUnit unmarks a unit leaving the board, a duel's start clears
 * them all. SzDuel_SetupCard_Pipe asks rt_fusion_unit for each card face it draws and wraps the body sprite of such a
 * unit in two palette uploads (rt_fusion_clut_pipe, below). The card detail window and its picture frame follow.
 * Hook points: gen/rules.json mod_hooks (mod "fusion_tint").
 *
 *   DOTR_FUSION_TINT_ALL=1  every monster drawn violet (to look at the colour)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mods.h"

#define FUSION_TABLE ((const volatile uint32_t *)(uintptr_t)0x0029E830u)   /* the game's FusionDat, at its PS2 address */
#define FUSION_ENTRIES 0x67AC

static int fus_init, fus_on = 1, fus_all;
static unsigned char is_fusion[0x400];

static void fusion_setup(void)
{
    int i;
    fus_init = 1;
    if (!mod_on("fusion_tint")) { fus_on = 0; return; }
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
    if (!fus_on) return packet;
    if (!pal_init || !pal_ok[0]) palettes_setup();
    if (slot < 0 || slot >= NSLOT || !pal_ok[slot] || ((tex0 >> 51) & 0xF) != 2) return packet;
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

unsigned int Fusion(int a, int b);
int SzDuel_GetUnitCardNo(int side, int unit);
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
