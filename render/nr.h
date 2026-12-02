/* nr.h - the native renderer's drawing layer (docs/NATIVE_GFX.md): what to draw, in plain C. No graphics API and no
 * PS2 hardware types here: callers describe triangles, a small drawing state and textures; a backend (nr_d3d11.c
 * first) puts them on the GPU. A port to another API writes one more backend.
 *
 * Coordinates: target pixels, the sample point of pixel (x, y) at (x, y); depth 0 (far) to 1 (near). Colours 0-255
 * with 128 the neutral factor of a textured colour and alpha 128 = 1.0 (the game's own scale, kept). */
#ifndef DOTR_NR_H
#define DOTR_NR_H

#include <stdint.h>

typedef struct nr_texture nr_texture;

typedef struct nr_vertex {
    float x, y, z;
    float r, g, b, a;
    float u, v, q;          /* texels / q (q = 1: plain texel coordinates) */
} nr_vertex;

enum { NR_BLEND_NONE,       /* the source */
       NR_BLEND_ALPHA,      /* source * a + target * (1 - a) */
       NR_BLEND_ADD,        /* source * a + target */
       NR_BLEND_SCALE,      /* source * a */
       NR_BLEND_SUB };      /* target - source * a */
enum { NR_DEPTH_OFF, NR_DEPTH_ALWAYS, NR_DEPTH_GEQUAL, NR_DEPTH_GREATER };
enum { NR_WRAP_REPEAT, NR_WRAP_CLAMP, NR_WRAP_REGION_CLAMP, NR_WRAP_REGION_REPEAT };
enum { NR_TEX_MODULATE, NR_TEX_DECAL };
enum { NR_IMAGE_ALPHA,      /* an image's alpha: its own, */
       NR_IMAGE_ALPHA_BIT,  /* image_a1 where it is 128 or more and image_a0 elsewhere, */
       NR_IMAGE_ALPHA_NONE };   /* image_a0 everywhere */

typedef struct nr_state {       /* compared with memcmp: cleared before it is filled */
    nr_texture *tex;            /* NULL: colours only */
    int32_t blend, depth, depth_write;
    int32_t alpha_test;         /* 1: only pixels with alpha > alpha_ref */
    int32_t alpha_ref;
    void *image;                /* instead of tex: what was drawn into another target, the backend's own object */
    float image_offset, image_scale;           /* ... as nr_target's */
    int32_t image_five_bit, image_alpha, image_a0, image_a1, image_black0;   /* image_black0: black has alpha 0, not image_a0 */
    int32_t tex_w, tex_h;       /* the size coordinates wrap at (powers of 2) */
    int32_t keep_rgb, keep_alpha;              /* the target's channels left as they are */
    int32_t set_alpha;          /* alpha 128 or more is stored, whatever comes out */
    int32_t linear, tex_func, tex_alpha;   /* tex_alpha: the texture's alpha counts */
    int32_t wrap_u, wrap_v, min_u, max_u, min_v, max_v;
    int32_t x0, y0, x1, y1;     /* scissor, exclusive ends */
    int32_t fog;                /* models: mixed with the fog colour by the vertices' fog (255: none) */
    float fog_rgb[3];
    int32_t five_bit;           /* the target keeps 5 bits a channel */
    uint32_t dither[2];         /* 4x4 signed 4-bit offsets with five_bit, row by row (0: none) */
} nr_state;

typedef struct nr_target {      /* compared with memcmp */
    void *color, *depth;        /* the backend's own objects */
    int32_t w, h;
    float offset, scale;        /* the target holds (value + offset) / scale */
} nr_target;

/* A model's strips, transformed and lit on the GPU. A vertex: its texture coordinates (1 / 4096 of the texture), then
 * 1, 2 or NR_MAX_INF nr_influences: its place and normal in a bone's space and how much that bone counts. */
#define NR_MAX_INF 7             /* (with the texture coordinates 15 vertex attributes: every API has 16) */
#define NR_BONE_ROWS 64
typedef struct nr_influence { int16_t p[3], bone, n[3], weight; } nr_influence;    /* bone: its first row; weight: 4096 = 1 */
#define NR_MODEL_STRIDE(ninf) (4 + (int)sizeof(nr_influence) * (ninf))

typedef struct nr_model {       /* as the shader's constants (vectors of 4 floats) */
    float bone[NR_BONE_ROWS][4];        /* 7 rows a bone: the 4 columns that take a place, the 3 that take a normal */
    float light[3][4];                  /* light directions, by column */
    float ambient[4], diffuse[4], colour_max[4];   /* 0-255; diffuse's 4th: the alpha */
    float view[4][4];                   /* two_step: from where the bones put things to the screen */
    float height[4][4];                 /* height_fog: to the height */
    float height_k, height_b, depth_k, depth_b;
    float clip_z[2], origin[2];         /* two_step: nearest, farthest; the target's corner in screen coordinates */
    float zscale;                       /* the game's depth values to 0-1 */
    int32_t two_step, height_fog;
    float fog_max;
    float point_colour[4], point_place[4];   /* point_light: strength point_colour[3] - point_place[3] * distance */
    int32_t point_light, pad[3];
} nr_model;

typedef struct nr_backend {
    const char *name;
    void *(*tex_create)(int w, int h, const uint32_t *rgba);   /* r in the low byte */
    void (*tex_free)(void *tex);
    int (*draw)(const nr_target *t, const nr_state *s, void *tex, const nr_vertex *v, int n);   /* a triangle list */
    int (*model)(const nr_target *t, const nr_state *s, void *tex, const nr_model *m, int ninf, const void *v, int nv,
                 const uint16_t *idx, int ni);      /* indexed triangles */
    void (*shutdown)(void);
} nr_backend;

int  nr_init(const nr_backend *b);
void nr_shutdown(void);
int  nr_on(void);

/* A texture by its content: the same key gives the texture made before. nr_tex_find: NULL when there is none yet. */
typedef struct nr_texkey { uint64_t hash; int32_t w, h; } nr_texkey;
nr_texture *nr_tex_find(const nr_texkey *k);
int nr_tex_same(nr_texture *t, const nr_texkey *k);          /* 1: t is still that one (and counts as used) */
nr_texture *nr_tex_make(const nr_texkey *k, const uint32_t *rgba);

/* Queue triangles (n a multiple of 3); the same target and state go on with the batch. nr_flush draws the queue. */
void nr_triangles(const nr_target *t, const nr_state *s, const nr_vertex *v, int n);
int  nr_pending(void);
void nr_flush(void);

/* Draw a model's triangles now (what is queued first) */
void nr_draw_model(const nr_target *t, const nr_state *s, const nr_model *m, int ninf, const void *v, int nv,
                   const uint16_t *idx, int ni);

typedef struct nr_counts { unsigned long long models, model_tris, tris, draws, tex_made, tex_found; } nr_counts;
extern nr_counts nr_stats;

const nr_backend *nr_d3d11_backend(void *device, void *context);   /* nr_d3d11.c */

#endif
