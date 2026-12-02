/* fast.h - the fast GPU renderer (renderer=fast): GS primitives drawn by the GPU's own rasterizer, depth test and
 * blending into render targets that cache GS frame and z buffers, with textures decoded once into GPU textures.
 *
 * GS memory (gs_gpu.c's buffer) stays the reference: a render target is loaded from it when first drawn into and
 * written back when anything else reads or writes those blocks (transfers, CLUT loads, the TV read-out, the exact
 * GPU renderer drawing what this one cannot). Close to the GS but not bit-exact (the hardware's rasterization
 * rules, depth interpolation and blending rounding): renderer=gpu and renderer=exact stay the reference.
 * Built on gs_gpu.c's device; on only with renderer=fast (gs_fast_on). */
#ifndef DOTR_GPU_FAST_H
#define DOTR_GPU_FAST_H

#include "../gfx_internal.h"
#include "gs_gpu.h"

extern int gs_fast_on;
extern const char *gs_fast_writer;

/* The drawing state a fast primitive needs (filled by gs_draw.c from its draw_env) */
typedef struct fast_state {
    int tme, fge, abe, fst, iip;
    u32 fbp, fbw, fpsm, fbmsk;
    u32 zbp, zpsm, zmsk;
    int ate, atst, aref, afail, date, datm, zte, ztst;
    int scx0, scx1, scy0, scy1;
    int a, b, c, d, fix, pabe, fba, colclamp, dthe, scanmsk;
    u32 dimx_lo, dimx_hi;                       /* 4x4 dither matrix, 4 signed bits each, row-major */
    u32 tbp, tbw, tpsm, tw, th, tcc, tfx, cpsm, csa;
    int wms, wmt, minu, maxu, minv, maxv;
    int mmag, min_lin, mxl, lcm, lodk;
    u32 ta0, ta1, aem;
    u32 fogr, fogg, fogb;
} fast_state;

int  gs_fast_init(void);   /* after gs_gpu_init: 1 when the fast renderer can run */
void gs_fast_shutdown(void);

/* One GS primitive (type 3-5 a triangle, 6 a sprite; v as gs_draw_prim got it; gp the exact path's set-up of it,
 * whose sprite values give sprites the exact texture coordinates); tlo..thi the texture's blocks.
 * Returns 1 when drawn, 0 when the fast renderer cannot draw it (the caller hands it to the exact GPU path). */
int  gs_fast_prim(const fast_state *s, const gs_vertex *v, int type, const gpu_prim *gp, u32 tlo, u32 thi);

/* a run of triangles in one state (indices into v, three per triangle): 1 queued, 0 draw them one at a time */
int  gs_fast_tris(const fast_state *s, const gs_vertex *v, int nv, const u16 *idx, int ntri, u32 tlo, u32 thi);

/* a line's or point's pixels (gs_draw.c walks them): begin (0: the exact path draws it), one call per pixel, end */
int  gs_fast_pix_begin(const fast_state *s, u32 tlo, u32 thi, int bx0, int by0, int bx1, int by1);
void gs_fast_pix(int x, int y, int r, int g, int b, int a, u32 z, int f, float u, float v);
void gs_fast_pix_end(void);

/* the native renderer (native2d.c, render/nr.h) draws into the same targets: begin gives the one the state draws into
 * (0: it cannot, the caller takes the old path), mark says which pixels (exclusive ends) it drew */
struct nr_target;
int  gs_fast_native_begin(const fast_state *s, int depth, struct nr_target *t, float *zscale, u32 *zmax);
struct nr_state;
int  gs_fast_native_source(const fast_state *s, const u32 *box, struct nr_state *st);   /* the texture is a target: sampled directly */
void gs_fast_native_mark(int x0, int y0, int x1, int y1, int depth_write);
const fast_state *gs_native_state(void);    /* gs_draw.c */
int  gs_native_on(void);                    /* native2d.c: DOTR_NATIVE=1 */
int  gs_fast_holds_newer(const u16 *blk, int n);   /* a target holds pixels for those blocks GS memory lacks */

void gs_fast_flush(void);                  /* issue the queued draws */

/* GS memory is about to be read (blocks lo..hi) by something else: render targets holding newer pixels there are
 * written back first. fast_mem_write: it is about to be written: targets there are written back and reloaded
 * before they are drawn into again, textures decoded from there are dropped. */
void gs_fast_mem_read(u32 lo, u32 hi);
void gs_fast_mem_write(u32 lo, u32 hi);
void gs_fast_mem_reset(void);              /* all of GS memory was replaced (capture start): drop everything */
void gs_fast_report(char *buf, int size);  /* counters since the last call, one line */

#endif
