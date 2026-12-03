/* native.h - the native renderer (DOTR_RENDERER=native) between the game's GS stream and render/nr.h: native2d.c takes the
 * shapes, native3d.c the models, native_mem.c has the targets and the PS2's graphics memory. */
#ifndef DOTR_NATIVE_H
#define DOTR_NATIVE_H
#include "gfx_internal.h"
#include "gpu/fast.h"
#include "../render/nr.h"

/* register 0x7F's values: a 2D shape follows (| how many registers), or a model record (number in the high word) */
#define NR_MARK 0x4E520000u
#define NR_MODEL_MARK 0x4E530000u

extern int gs_nat;                                /* it is the one drawing */
const fast_state *gs_native_state(void);          /* gs_draw.c: the drawing state as the registers have it; NULL: do not draw natively */

/* native2d.c */
int  gs_native_state_of(const fast_state *s, u64 tex0, float *uv, u32 *box, nr_state *o, int model);
void gs_native_count(int old, const char *why);   /* a model: drawn, or not (why NULL: gs_native_state_of's reason) */
int  gs_native_prim(const gs_vertex *v);          /* a primitive nothing marked: 1 drawn */
void gs_native_field(void);
/* native3d.c */
void gs_native_model(u32 n);
extern unsigned gs_native_methods[3];             /* models drawn: with height fog, with a point light, plain */

/* native_mem.c */
typedef struct ntarget ntarget;
typedef struct nat_dest { ntarget *c, *z; } nat_dest;
typedef struct nat_counts {
    unsigned stores, store_blocks, loads, load_blocks, crossed, part_uploads, copies, cpu_prims, targets;
} nat_counts;
extern nat_counts nat_n;
extern u32 nat_own_gen, nat_draw_gen;
int   nat_init(void);
void  nat_shutdown(void);
void  nat_reset(void);
void *nat_device(void);
int   nat_begin(const fast_state *s, int depth, nat_dest *d, nr_target *t, float *zscale, u32 *zmax);
void  nat_draws(const nat_dest *d, const nr_state *st, int x0, int y0, int x1, int y1, int cover, int zcover);
int   nat_source(const fast_state *s, const u32 *box, nr_state *st);
void  nat_cpu_read(const u16 *blk, int n);
void  nat_cpu_read_range(u32 lo, u32 hi);
int   nat_cpu_read_timeout(unsigned ms);
void  nat_cpu_wrote(const u16 *blk, int n);
void  nat_cpu_draw(u32 rlo, u32 rhi, const u32 *lo, const u32 *hi, int n);
int   nat_owned(const u16 *blk, int n);           /* how many of them a target has newer than gs_vram */
void  nat_upload(const u16 *blk, int n, const u16 *quarts, int nq, int whole);
int   nat_copy(u32 sbp, u32 sbw, u32 spsm, u32 sx, u32 sy, u32 dbp, u32 dbw, u32 dpsm, u32 dx, u32 dy, u32 w, u32 h);
void *nat_picture(int w, int h);
int   nat_picture_read(u32 *rgba, int w, int h);
#endif
