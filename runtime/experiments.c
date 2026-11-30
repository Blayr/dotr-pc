/*
 * Experiments (branch "experiments"): game changes tried out on top of the port, not part of the faithful game.
 *
 * Fusion monsters with a violet card body, like the Fusion frame of the modern card game. The game has no fusion
 * card type: a card counts as a fusion monster when it is the result of a recipe in the fusion table (FusionDat at
 * 0x0029E830, 0x67AC packed entries: material 1 bits 0-9, material 2 bits 10-19, result bits 20-29; 95 results).
 * SzDuel_SetupCard_Pipe (gen/rules.json source patch) asks rt_fusion_is for each card face it draws and wraps the
 * body sprite of a fusion monster in two palette uploads (rt_fusion_clut_pipe, below).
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
static uint16_t pal_orig[NSLOT][256], pal_purple[NSLOT][256];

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

static uint16_t purple_of(uint16_t c)
{
    const double ref_h = 37.0 / 360.0, ref_s = 0.54, ref_v = 0.81;   /* the gold body's average */
    double r = ((c & 31) << 3) / 255.0, g = (((c >> 5) & 31) << 3) / 255.0, b = (((c >> 10) & 31) << 3) / 255.0;
    double h, s, v, th, ts, tv, nr, ng, nb;
    hsv_of(130 / 255.0, 80 / 255.0, 160 / 255.0, &th, &ts, &tv);       /* the violet (130, 80, 160) */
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
            for (i = 0; i < 256; i++) pal_purple[k][i] = purple_of(pal_orig[k][i]);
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
    memcpy(c + 14, purple ? pal_purple[slot] : pal_orig[slot], 512);
    return packet + (14 + 64) * 8;
}

/* 1 when card is a fusion monster (and the purple body is on) */
int rt_fusion_is(int card)
{
    if (!fus_init) fusion_setup();
    return fus_on && card >= 0 && card < 0x400 && (is_fusion[card] || fus_all);
}
