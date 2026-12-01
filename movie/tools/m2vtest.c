/* m2vtest - check movie/mpeg2_sw.c against reference frames: decode an MPEG-2 elementary stream and compare each
 * frame's planes with a raw yuv420p file (from another decoder), print the PSNR, the worst frame and the speed.
 *   m2vtest <in.m2v> <ref.yuv> [frames] [out.yuv]
 * Reads only the files named; writes out.yuv if given. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mpeg2.h"


static FILE *ref, *out;
static int nframes, limit, worst_frame = -1, exact, skip;
static double worst = 1e9, sum_psnr;
static uint8_t *rbuf;

static void hook(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, int w, int h)
{
    size_t ys = (size_t)w * h, cs = ys / 4, i;
    int cw = ((w + 15) / 16) * 8, j;
    double se = 0, psnr;
    if (limit && nframes >= limit) return;
    if (nframes < skip) { nframes++; return; }   /* M2V_SKIP=n: the reference starts at frame n */
    if (!rbuf) rbuf = (uint8_t *)malloc(ys + 2 * cs);
    if (fread(rbuf, 1, ys + 2 * cs, ref) != ys + 2 * cs) { nframes++; return; }
    for (i = 0; i < ys; i++) { int e = (int)y[i] - rbuf[i]; se += e * e; }
    for (j = 0; j < h / 2; j++)
        for (i = 0; i < (size_t)w / 2; i++) {
            int e1 = (int)cb[j * cw + i] - rbuf[ys + j * (w / 2) + i], e2 = (int)cr[j * cw + i] - rbuf[ys + cs + j * (w / 2) + i];
            se += e1 * e1 + e2 * e2;
        }
    if (out) {
        fwrite(y, 1, ys, out);
        for (j = 0; j < h / 2; j++) fwrite(cb + j * cw, 1, (size_t)w / 2, out);
        for (j = 0; j < h / 2; j++) fwrite(cr + j * cw, 1, (size_t)w / 2, out);
    }
    se /= (double)(ys + 2 * cs);
    psnr = se > 0 ? 10 * log10(255.0 * 255.0 / se) : 99;
    if (se == 0) exact++;
    sum_psnr += psnr;
    if (psnr < worst) { worst = psnr; worst_frame = nframes; }
    if (nframes < 12 || psnr < 30) printf("frame %d: PSNR %.2f dB\n", nframes, psnr);
    nframes++;
}

static void on_frame(void *u, const uint32_t *rgba, int w, int h, int64_t pts) { (void)u; (void)rgba; (void)w; (void)h; (void)pts; }

int main(int argc, char **argv)
{
    FILE *in;
    static uint8_t chunk[65536];
    size_t n;
    mpeg2_dec *d;
    LARGE_INTEGER f, t0, t1;
    if (argc < 3) { fprintf(stderr, "usage: m2vtest <in.m2v> <ref.yuv> [frames] [out.yuv]\n"); return 1; }
    in = fopen(argv[1], "rb"); ref = fopen(argv[2], "rb");
    if (!in || !ref) { fprintf(stderr, "cannot open the files\n"); return 1; }
    limit = argc > 3 ? atoi(argv[3]) : 0;
    skip = getenv("M2V_SKIP") ? atoi(getenv("M2V_SKIP")) : 0;
    if (argc > 4) out = fopen(argv[4], "wb");
    mpeg2_sw_yuv_hook = hook;
    d = mpeg2_open(0, 0, 0, on_frame, NULL);
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    while ((n = fread(chunk, 1, sizeof chunk, in)) > 0 && !(limit && nframes >= limit)) mpeg2_feed(d, chunk, (uint32_t)n, -1);
    if (!(limit && nframes >= limit)) mpeg2_drain(d);
    QueryPerformanceCounter(&t1);
    printf("%d frames, %d bit-exact, mean PSNR %.2f dB, worst %.2f dB (frame %d), %d bitstream errors, %.2f ms per frame\n",
           nframes, exact, nframes > skip ? sum_psnr / (nframes - skip) : 0, worst, worst_frame, mpeg2_errors(d),
           nframes ? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart / nframes : 0);
    mpeg2_close(d);
    return 0;
}
