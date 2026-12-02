/* native3d.c - the game's models to the native renderer (render/nr.h nr_draw_model) instead of through VU1.
 *
 * The game has one VU1 program (docs/NATIVE_GFX.md). Its draw methods (0x030, 0x1A4, 0x0E8, 0x274, 0x580, 0x6D4) take batches of raw strip
 * vertices (places and normals in bones' spaces) and the matrices, light and fog in VU memory 0-89, and write GS
 * vertices. With DOTR_NATIVE=1 such a run is not computed: here, on the thread that runs VU1, its raw vertices and
 * constants are copied into a model record (runs with the same constants and nothing between them share one), and a
 * marker goes into the GIF stream in its place: A+D register 0x7F, NR_MODEL_MARK, with the record's number. The order
 * against the rest of the drawing stays the game's. The thread that processes the GS takes the record at the marker
 * and draws it in the state the registers describe; the GPU transforms, lights, fogs and clips (the method's own
 * clipper at 0x35C is the GPU's clipping there). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "gfx_internal.h"
#include "gs_fast.h"
#include "gpu/fast.h"
#include "gpu/gs_gpu.h"
#include "native.h"
#include "../render/nr.h"

#define CONST_QW 90                /* VU memory the runs share: 0 method, 4- matrices, 60-65 light, 68-71 view, 82-89 fog */
#define NREC 1024
#define MAXV 60000

typedef struct record {
    volatile LONG busy;            /* filled and not drawn yet */
    u32 prim;
    int method, ninf, nv, ni, capv, capi;     /* capv: bytes */
    s16 smin, smax, tmin, tmax;
    float fog_max;
    u8 mem[CONST_QW * 16];
    u8 *v;
    u16 *idx;
} record;

unsigned gs_native_methods[3];
static record rec[NREC];
static unsigned next_rec;
static record *cur;                /* being filled (the VU1 thread's) */
static u32 last_mat = 4;           /* a batch header of 0x7FFF: the matrices of the one before */

static int room(record *r, int bytes, int ni)
{
    if (r->nv * NR_MODEL_STRIDE(r->ninf) + bytes > r->capv) {
        int c = (r->nv * NR_MODEL_STRIDE(r->ninf) + bytes) * 2 + 4096;
        u8 *p = (u8 *)realloc(r->v, (size_t)c);
        if (!p) return 0;
        r->v = p; r->capv = c;
    }
    if (r->ni + ni > r->capi) {
        int c = (r->ni + ni) * 2 + 1024;
        u16 *p = (u16 *)realloc(r->idx, (size_t)c * 2);
        if (!p) return 0;
        r->idx = p; r->capi = c;
    }
    return 1;
}

/* The record being filled is complete: its marker goes into the stream. Called before anything else does. */
void gs_native_model_close(void)
{
    qword q[3];
    record *r = cur;
    if (!r) return;
    cur = NULL;
    r->busy = 1;
    memset(q, 0, sizeof q);
    q[0].w[0] = 2 | 0x8000;        /* two A+D writes, end of packet */
    q[0].w[1] = 1u << 28;
    q[0].w[2] = 0xE;
    q[1].w[0] = r->prim; q[1].w[2] = 0x00;
    q[2].w[0] = NR_MODEL_MARK; q[2].w[1] = (u32)(r - rec); q[2].w[2] = 0x7F;
    gif_write(GIF_PATH1, q, 3);
}

static __forceinline const s32 *qw(u32 a) { return (const s32 *)(vu1.mem + ((a * 16u) & (VU1_MEM_BYTES - 1))); }

/* the methods: those that clip leave it to the clipper at 0x35C (the GPU here) */
static int method(u32 m, int *clips, int *height, int *point)
{
    *clips = m == 0x1A4 || m == 0x274 || m == 0x6D4;
    *height = m == 0x0E8 || m == 0x274;
    *point = m == 0x580 || m == 0x6D4;
    return m == 0x030 || m == 0x0E8 || m == 0x580 || *clips;
}

/* A VU1 run of method m: 1 taken, 0 to be run as ever (nothing done) */
int gs_native_model_run(u32 m)
{
    u32 in = vif1.top & 0x3FF, a, w90, prim, i;
    int nv = 0, ninf = 1, nb = 0, k, j, stride, clips, height, point;
    record *r;
    u8 *out;
    if (!method(m, &clips, &height, &point)) return 0;
    if (!gs_native_on() || !nr_on() || !gs_gpu_only || !gs_fast_on || gfx_no_draw) return 0;
    memcpy(&w90, vu1.mem + 90 * 16, 4);
    if (clips && !(w90 & 0xFFFF)) return 0;              /* without its clipper it drops the triangles instead */
    prim = ((u32)qw(in)[1] >> 15) & 0x7FF;
    if ((prim & 0xF) != 0xC) return 0;                         /* smooth-shaded strips: all there are */
    /* the shape of the run */
    for (a = in;;) {
        const u16 *h = (const u16 *)qw(a);
        int cnt = h[0] & 0x7FFF;
        if (cnt < 1 || ++nb > 256 || ((u32)qw(a)[1] >> 15 & 0x7FF) != prim) return 0;
        if (h[6] != 0x7FFF && (h[6] + 7 > 64)) return 0;
        a++;
        nv += cnt;
        if ((s16)h[4] < 0) {
            for (k = 0; k < cnt; k++) {
                int ni = (s16)((const u16 *)qw(a))[4];
                if (ni < 1 || ni > NR_MAX_INF) return 0;
                if (ni > ninf) ninf = ni;
                a++;
                for (j = 0; j < ni; j++, a += 3) if (*(const u16 *)qw(a) + 7 > 64) return 0;
            }
        } else a += 3 * (u32)cnt;
        if (h[0] & 0x8000) break;
        if (a - in > 1023) return 0;
    }
    if (ninf > 2) ninf = NR_MAX_INF;
    /* the record: go on with the open one, or a new one */
    r = cur;
    if (r && (r->prim != prim || r->method != (int)m || r->ninf != ninf || r->nv + nv > MAXV || memcmp(r->mem, vu1.mem, CONST_QW * 16))) {
        gs_native_model_close();
        r = NULL;
    }
    if (!r) {
        r = &rec[next_rec];
        while (r->busy) {                                    /* all of them queued: the GS thread draws the oldest */
            if (!gs_thread_on) return 0;
            Sleep(0);
        }
        next_rec = (next_rec + 1) % NREC;
        r->prim = prim; r->method = (int)m; r->ninf = ninf; r->nv = r->ni = 0;
        r->smin = r->tmin = 32767; r->smax = r->tmax = -32768;
        r->fog_max = vu1.vf[6].f[3];
        memcpy(r->mem, vu1.mem, CONST_QW * 16);
    }
    stride = NR_MODEL_STRIDE(ninf);
    if (!room(r, nv * stride, 3 * nv)) return 0;
    cur = r;
    out = r->v + r->nv * stride;
    for (a = in;;) {
        const u16 *h = (const u16 *)qw(a);
        int cnt = h[0] & 0x7FFF, skinned = (s16)h[4] < 0, last = h[0] & 0x8000;
        if (!skinned && h[6] != 0x7FFF) last_mat = h[6];
        a++;
        for (k = 0; k < cnt; k++, out += stride) {
            const s32 *st = qw(a);
            s16 s = (s16)st[0], t = (s16)st[1];
            nr_influence *f = (nr_influence *)(out + 4);
            ((s16 *)out)[0] = s; ((s16 *)out)[1] = t;
            if (s < r->smin) r->smin = s;
            if (s > r->smax) r->smax = s;
            if (t < r->tmin) r->tmin = t;
            if (t > r->tmax) r->tmax = t;
            if (!skinned) {
                const s32 *n = qw(a + 1), *p = qw(a + 2);
                for (j = 0; j < 3; j++) { f->p[j] = (s16)p[j]; f->n[j] = (s16)n[j]; }
                f->bone = (s16)last_mat; f->weight = 4096;
                a += 3;
                if (ninf > 1) memset(f + 1, 0, sizeof *f * (size_t)(ninf - 1));
            } else {
                int ni = (s16)((const u16 *)st)[4], e;
                a++;
                for (e = 0; e < ni; e++, f++, a += 3) {
                    const s32 *w = qw(a), *n = qw(a + 1), *p = qw(a + 2);
                    for (j = 0; j < 3; j++) { f->p[j] = (s16)p[j]; f->n[j] = (s16)n[j]; }
                    f->bone = (s16)w[0]; f->weight = (s16)w[1];
                }
                if (ni < ninf) memset(f, 0, sizeof *f * (size_t)(ninf - ni));
            }
        }
        for (i = 2; i < (u32)cnt; i++) {
            u16 *x = r->idx + r->ni;
            x[0] = (u16)(r->nv + (int)i - 2); x[1] = (u16)(r->nv + (int)i - 1); x[2] = (u16)(r->nv + (int)i);
            r->ni += 3;
        }
        r->nv += cnt;
        if (last) break;
    }
    /* what a later run of another method finds: the matrices a header of 0x7FFF keeps, the end pc */
    memcpy(&vu1.vf[24], vu1.mem + last_mat * 16, 64);
    memcpy(&vu1.vf[16], vu1.mem + 68 * 16, 64);
    vu1.vi[2] = 0;
    vu1.tpc = clips ? 0x57E : 0x09C;
    return 1;
}

/* ---- on the GS thread ------------------------------------------------------------------------------------------ */

#define MQ(n) ((const float *)(r->mem + (n) * 16))

/* the marker of record n: drawn in the state the registers describe */
void gs_native_model(u32 n)
{
    record *r = &rec[n & (NREC - 1)];
    const fast_state *s;
    const gs_ctx *c = &gs.ctx[(gs.prim >> 9) & 1];
    static nr_model mc;
    nr_state st;
    nr_target tg;
    float uv[4], zscale;
    u32 box[4], zmax;
    int from_target, clips, height, point;
    if (!r->busy) return;
    method((u32)r->method, &clips, &height, &point);
    s = gs_native_state();
    if (s && r->ni >= 3) {
        uv[0] = (float)r->smin / 4096.0f * (float)(1 << s->tw); uv[2] = (float)r->smax / 4096.0f * (float)(1 << s->tw);
        uv[1] = (float)r->tmin / 4096.0f * (float)(1 << s->th); uv[3] = (float)r->tmax / 4096.0f * (float)(1 << s->th);
        if (!gs_native_state_of(s, c->tex0, uv, box, &st, &from_target, 1)) gs_native_count(1, NULL);
        else if (!gs_fast_native_begin(s, st.depth != NR_DEPTH_OFF, &tg, &zscale, &zmax)) gs_native_count(1, "target");
        else if (from_target && !gs_fast_native_source(s, box, &st)) gs_native_count(1, "texture drawn by the GPU");
        else {
            if (st.x1 > tg.w) st.x1 = tg.w;
            if (st.y1 > tg.h) st.y1 = tg.h;
            memcpy(mc.bone, r->mem, sizeof mc.bone);
            memcpy(mc.light, MQ(63), sizeof mc.light);
            memcpy(mc.ambient, MQ(60), 16); memcpy(mc.diffuse, MQ(61), 16); memcpy(mc.colour_max, MQ(62), 16);
            memcpy(mc.view, MQ(68), sizeof mc.view);
            memcpy(mc.height, MQ(86), sizeof mc.height);
            mc.height_k = MQ(83)[0]; mc.height_b = MQ(83)[1]; mc.depth_k = MQ(83)[2]; mc.depth_b = MQ(83)[3];
            mc.clip_z[0] = MQ(82)[2]; mc.clip_z[1] = MQ(82)[3];
            mc.origin[0] = (float)(c->xyoffset & 0xFFFF) / 16.0f; mc.origin[1] = (float)((c->xyoffset >> 32) & 0xFFFF) / 16.0f;
            mc.zscale = zscale;
            mc.two_step = clips || point; mc.height_fog = height; mc.fog_max = r->fog_max;
            mc.point_light = point;
            memcpy(mc.point_colour, MQ(84), 16); memcpy(mc.point_place, MQ(85), 16);
            if (st.x0 < st.x1 && st.y0 < st.y1) {
                nr_draw_model(&tg, &st, &mc, r->ninf, r->v, r->nv, r->idx, r->ni);
                gs_fast_native_mark(st.x0, st.y0, st.x1, st.y1, st.depth_write);
            }
            gs_native_count(0, NULL);
            gs_native_methods[height ? 0 : point ? 1 : 2]++;
        }
    }
    InterlockedExchange(&r->busy, 0);
}
