/* nr.c - the native renderer's drawing layer: the batch, and textures kept by content (nr.h). Plain C. */
#include <stdlib.h>
#include <string.h>
#include "nr.h"

#define MAX_VERTS (3 * 8192)
#define NTEX 4096                        /* textures kept at most, */
#define TEX_BYTES (128u << 20)           /* ... and how much they may take (more while the last frames use more) */
#define NHASH 4096

struct nr_texture { int used, next; nr_texkey key; void *obj; unsigned lru, frame; };

static const nr_backend *be;
static nr_texture tex[NTEX];
static int head[NHASH];                  /* chains by hash: index + 1 */
static int hi_tex;                       /* textures from here on were never used */
static unsigned clock_, frame_ = 2;
static nr_vertex *vq;
static int nv;
static nr_target cur_t;
static nr_state cur_s;
nr_counts nr_stats;

int nr_init(const nr_backend *b)
{
    if (!b) return 0;
    if (!vq && !(vq = (nr_vertex *)malloc(sizeof *vq * MAX_VERTS))) return 0;
    be = b;
    return 1;
}

int nr_on(void) { return be != NULL; }
const nr_backend *nr_be(void) { return be; }
void nr_frame(void) { frame_++; }

void nr_shutdown(void)
{
    int i;
    if (!be) return;
    nv = 0;
    for (i = 0; i < hi_tex; i++) if (tex[i].obj) be->tex_free(tex[i].obj);
    memset(tex, 0, sizeof tex); memset(head, 0, sizeof head);
    hi_tex = 0; nr_stats.tex_bytes = 0;
    be->shutdown();
    be = NULL;
    free(vq); vq = NULL;
}

static void touch(nr_texture *t) { t->lru = ++clock_; t->frame = frame_; nr_stats.tex_found++; }

nr_texture *nr_tex_find(const nr_texkey *k)
{
    int i;
    for (i = head[k->hash & (NHASH - 1)]; i; i = tex[i - 1].next) {
        nr_texture *t = &tex[i - 1];
        if (t->key.hash == k->hash && t->key.w == k->w && t->key.h == k->h) { touch(t); return t; }
    }
    return NULL;
}

int nr_tex_same(nr_texture *t, const nr_texkey *k)
{
    if (!t->used || t->key.hash != k->hash || t->key.w != k->w || t->key.h != k->h) return 0;
    touch(t);
    return 1;
}

static void drop(nr_texture *t)
{
    int *p = &head[t->key.hash & (NHASH - 1)];
    while (*p != (int)(t - tex) + 1) p = &tex[*p - 1].next;
    *p = t->next;
    be->tex_free(t->obj);
    nr_stats.tex_bytes -= (unsigned)t->key.w * (unsigned)t->key.h * 4u;
    memset(t, 0, sizeof *t);
}

nr_texture *nr_tex_make(const nr_texkey *k, const uint32_t *rgba)
{
    unsigned bytes = (unsigned)k->w * (unsigned)k->h * 4u;
    nr_texture *t;
    void *obj;
    int i;
    if (!be) return NULL;
    for (;;) {                           /* room: the least recently used go, but none of this frame's or the last's */
        nr_texture *old = NULL;
        t = NULL;
        for (i = 0; i < hi_tex; i++) {
            if (!tex[i].used) { if (!t) t = &tex[i]; }
            else if (!old || tex[i].lru < old->lru) old = &tex[i];
        }
        if (!t && hi_tex < NTEX) t = &tex[hi_tex];
        if (!old || (t && (nr_stats.tex_bytes + bytes <= TEX_BYTES || old->frame + 1 >= frame_))) break;
        nr_flush();                      /* the queue may still use it */
        drop(old);
    }
    if (!t || !(obj = be->tex_create(k->w, k->h, rgba))) return NULL;
    if (t == &tex[hi_tex]) hi_tex++;
    t->obj = obj; t->used = 1; t->key = *k;
    t->next = head[k->hash & (NHASH - 1)];
    head[k->hash & (NHASH - 1)] = (int)(t - tex) + 1;
    t->lru = ++clock_; t->frame = frame_;
    nr_stats.tex_made++; nr_stats.tex_bytes += bytes;
    return t;
}

void nr_triangles(const nr_target *t, const nr_state *s, const nr_vertex *v, int n)
{
    if (!be || n <= 0 || n > MAX_VERTS) return;
    if (nv && (nv + n > MAX_VERTS || memcmp(t, &cur_t, sizeof cur_t) || memcmp(s, &cur_s, sizeof cur_s))) nr_flush();
    if (!nv) { cur_t = *t; cur_s = *s; }
    memcpy(vq + nv, v, sizeof *v * (size_t)n);
    nv += n;
    nr_stats.tris += (unsigned)n / 3;
}

void nr_draw_model(const nr_target *t, const nr_state *s, const nr_model *m, int ninf, const void *v, int nv,
                   const uint16_t *idx, int ni)
{
    if (!be || nv <= 0 || ni < 3) return;
    nr_flush();
    be->model(t, s, s->tex ? s->tex->obj : NULL, m, ninf, v, nv, idx, ni);
    nr_stats.models++;
    nr_stats.model_tris += (unsigned)ni / 3;
}

void nr_flush(void)
{
    int n = nv;
    if (!n) return;
    nv = 0;                      /* first: the backend must not come back here with the queue full */
    be->draw(&cur_t, &cur_s, cur_s.tex ? cur_s.tex->obj : NULL, vq, n);
    nr_stats.draws++;
}
