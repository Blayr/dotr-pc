/* mpeg2.c - which MPEG-2 decoder plays the movies: the port's own (mpeg2_sw.c, everywhere) unless
 * DOTR_MOVIE_DECODER=mf asks for Windows' (mpeg2_mf.c: absent under Wine/Proton and some Windows editions; the own
 * one then). */
#include <stdlib.h>
#include <string.h>
#include "mpeg2.h"

typedef struct sw_dec sw_dec;
typedef struct mf_dec mf_dec;
sw_dec *sw_open(int width, int height, double fps, mpeg2_frame_fn fn, void *user);
int sw_feed(sw_dec *d, const uint8_t *data, uint32_t size, int64_t pts90);
void sw_drain(sw_dec *d);
void sw_close(sw_dec *d);
int sw_errors(const sw_dec *d);
const char *sw_error(void);
mf_dec *mf_open(int width, int height, double fps, mpeg2_frame_fn fn, void *user);
int mf_feed(mf_dec *d, const uint8_t *data, uint32_t size, int64_t pts90);
void mf_drain(mf_dec *d);
void mf_close(mf_dec *d);
const char *mf_error(void);

struct mpeg2_dec { int mf; void *p; };
static int last_mf;

mpeg2_dec *mpeg2_open(int width, int height, double fps, mpeg2_frame_fn fn, void *user)
{
    mpeg2_dec *d = (mpeg2_dec *)calloc(1, sizeof *d);
    const char *e = getenv("DOTR_MOVIE_DECODER");
    if (!d) return NULL;
    if (e && !strcmp(e, "mf")) { d->p = mf_open(width, height, fps, fn, user); d->mf = d->p != NULL; }
    if (!d->p) d->p = sw_open(width, height, fps, fn, user);
    last_mf = d->mf;
    if (!d->p) { free(d); return NULL; }
    return d;
}

int mpeg2_feed(mpeg2_dec *d, const uint8_t *data, uint32_t size, int64_t pts90)
{
    return d->mf ? mf_feed((mf_dec *)d->p, data, size, pts90) : sw_feed((sw_dec *)d->p, data, size, pts90);
}

void mpeg2_drain(mpeg2_dec *d) { if (d->mf) mf_drain((mf_dec *)d->p); else sw_drain((sw_dec *)d->p); }

void mpeg2_close(mpeg2_dec *d)
{
    if (!d) return;
    if (d->mf) mf_close((mf_dec *)d->p); else sw_close((sw_dec *)d->p);
    free(d);
}

const char *mpeg2_error(void) { return last_mf ? mf_error() : sw_error(); }
const char *mpeg2_decoder_name(const mpeg2_dec *d) { return d->mf ? "Windows' MPEG-2 decoder" : "the port's MPEG-2 decoder"; }
int mpeg2_errors(const mpeg2_dec *d) { return d->mf ? 0 : sw_errors((const sw_dec *)d->p); }
