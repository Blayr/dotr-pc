/* nr.c - the native renderer's drawing layer: the batch, and textures kept by content (nr.h). Plain C. */
#include <stdlib.h>
#include <string.h>
#include "nr.h"

#define MAX_VERTS (3 * 8192)
#define NTEX 512                 /* textures kept; the least recently used goes */

struct nr_texture { int used; nr_texkey key; void *obj; unsigned lru; };

static const nr_backend *be;
static nr_texture tex[NTEX];
static unsigned clock_;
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
int nr_pending(void) { return nv; }

void nr_shutdown(void)
{
    int i;
    if (!be) return;
    nv = 0;
    for (i = 0; i < NTEX; i++) if (tex[i].obj) be->tex_free(tex[i].obj);
    memset(tex, 0, sizeof tex);
    be->shutdown();
    be = NULL;
    free(vq); vq = NULL;
}

nr_texture *nr_tex_find(const nr_texkey *k)
{
    int i;
    for (i = 0; i < NTEX; i++)
        if (tex[i].used && tex[i].key.hash == k->hash && tex[i].key.w == k->w && tex[i].key.h == k->h) {
            tex[i].lru = ++clock_;
            nr_stats.tex_found++;
            return &tex[i];
        }
    return NULL;
}

int nr_tex_same(nr_texture *t, const nr_texkey *k)
{
    if (!t->used || t->key.hash != k->hash || t->key.w != k->w || t->key.h != k->h) return 0;
    t->lru = ++clock_;
    nr_stats.tex_found++;
    return 1;
}

nr_texture *nr_tex_make(const nr_texkey *k, const uint32_t *rgba)
{
    nr_texture *t = NULL;
    int i;
    if (!be) return NULL;
    for (i = 0; i < NTEX; i++) {
        if (!tex[i].used) { t = &tex[i]; break; }
        if (!t || tex[i].lru < t->lru) t = &tex[i];
    }
    if (t->used) {
        nr_flush();              /* the queue may still use it */
        be->tex_free(t->obj);
        memset(t, 0, sizeof *t);
    }
    if (!(t->obj = be->tex_create(k->w, k->h, rgba))) return NULL;
    t->used = 1; t->key = *k; t->lru = ++clock_;
    nr_stats.tex_made++;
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
