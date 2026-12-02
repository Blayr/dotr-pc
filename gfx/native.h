/* native.h - between native2d.c (the game's 2D shapes) and native3d.c (its models), which hand them to render/nr.h. */
#ifndef DOTR_NATIVE_H
#define DOTR_NATIVE_H
#include "gfx_internal.h"
#include "gpu/fast.h"
#include "../render/nr.h"

/* register 0x7F's values: a 2D shape follows (| how many registers), or a model record (number in the high word) */
#define NR_MARK 0x4E520000u
#define NR_MODEL_MARK 0x4E530000u

int  gs_native_state_of(const fast_state *s, u64 tex0, float *uv, u32 *box, nr_state *o, int *from_target, int model);
void gs_native_count(int old, const char *why);   /* a model: drawn, or not (why NULL: gs_native_state_of's reason) */
void gs_native_model(u32 n);
extern unsigned gs_native_methods[3];             /* models drawn: with height fog, with a point light, plain */
#endif
