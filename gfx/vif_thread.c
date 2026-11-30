/* vif_thread.c - VIF1 and the VU1 programs on a worker thread (with the GS worker, renderer=gpu, the game).
 *
 * The PS2 runs VIF1, VU1 and the GS beside the EE: RhBase_FlipBuffer starts the whole frame's VIF1 DMA chain right
 * after the buffer swap and the EE goes on to build the next frame while VU1 transforms this one; the next flip's
 * sceGsSyncPath waits for it. Done on the game thread, that DMA call took as long as all of the frame's VU1 work (a
 * 3D battle: ~36 ms on a Steam Deck), and the frame's own game work came on top of it. Here the game thread walks
 * the DMA chain as before (dma.c: the same tags, the capture sees the same stream) but only copies what it delivers
 * into a queue; this worker runs VIF1 on it (UNPACK, MPG, the VU1 programs, DIRECT, PATH3 in order) and hands the
 * GIF traffic to the GS worker (gs_thread.c), whose producer it then is. The copy is what the PS2's DMA would have
 * read at that moment, so whatever the game does to its packet buffers afterwards does not matter.
 *
 * What the game can see of the queued work waits for it (vif_thread_sync): sceGsSyncPath, the GS registers SIGNAL,
 * FINISH and LABEL change (CSR, SIGLBLID, IMR; their changes are made on the game thread when it syncs, never from
 * here, as are the interrupts they and VIF1's i-bit raise: interrupt handlers run on the thread that raises them),
 * GS -> EE transfers, captures and reports (gs_thread_sync syncs this first). VIF1/GIF status registers always read
 * idle (runtime/mmio.c), DMA ends at once as before. The vblank does not wait for it: the GS worker is only held
 * between two of its entries while the displayed picture (the front buffer, finished before the game's last swap)
 * is read out (gs_thread_hold).
 *
 * On with the GS worker; DOTR_VIF_THREAD=0 turns it off.
 */
#include <windows.h>
#include <xmmintrin.h>
#include "gfx_internal.h"

#define RING_BYTES (32u << 20)
#define CHUNK_W    (1u << 18)          /* a longer delivery is queued in pieces of 1 MB */
#define PEND_N     256

enum { V_DATA = 1, V_DMA_BEGIN, V_DMA_END, V_PAD };
typedef struct ventry { u32 type, channel, nw, csr; } ventry;   /* followed by nw words, padded to 16 bytes */

int vif_thread_on;
double gfx_t_vif_wait;
static __declspec(thread) int t_vif;
static u8 *ring;
static volatile LONGLONG wpos, rpos;
static volatile LONG busy, quitting;
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE cv_work = CONDITION_VARIABLE_INIT, cv_done = CONDITION_VARIABLE_INIT;
static HANDLE worker;

/* GS signal register writes (SIGNAL/FINISH/LABEL) and VIF1 interrupts met on the worker, made on the game thread */
typedef struct pend { u32 kind, reg; u64 v; } pend;   /* kind 1: gs_signal_reg(reg, v); 2: hw_raise_intc(reg) */
static pend pending[PEND_N];
static volatile LONG npend;
static SRWLOCK plock = SRWLOCK_INIT;

int vif_on_worker(void) { return t_vif; }
void *vif_thread_handle(void) { return worker; }

static void defer(u32 kind, u32 reg, u64 v)
{
    AcquireSRWLockExclusive(&plock);
    if (npend < PEND_N) { pending[npend].kind = kind; pending[npend].reg = reg; pending[npend].v = v; npend++; }
    else {   /* more than the game ever sends between two syncs: keep the latest state of each register */
        static int told;
        if (!told++) hw_log(1, "vif thread: more than %d GS signals between two syncs", PEND_N);
        pending[PEND_N - 1].kind = kind; pending[PEND_N - 1].reg = reg; pending[PEND_N - 1].v = v;
    }
    ReleaseSRWLockExclusive(&plock);
}

int vif_defer_signal(u32 reg, u64 v) { if (!t_vif) return 0; defer(1, reg, v); return 1; }
int vif_defer_intc(int source) { if (!t_vif) return 0; defer(2, (u32)source, 0); return 1; }

static void apply_pending(void)
{
    pend p[PEND_N];
    LONG n, i;
    if (!npend) return;
    AcquireSRWLockExclusive(&plock);
    n = npend;
    memcpy(p, pending, (size_t)n * sizeof p[0]);
    npend = 0;
    ReleaseSRWLockExclusive(&plock);
    for (i = 0; i < n; i++) {
        if (p[i].kind == 1) gs_signal_reg(p[i].reg, p[i].v);
        else hw_raise_intc((int)p[i].reg);
    }
}


static DWORD WINAPI worker_main(LPVOID arg)
{
    unsigned cur = 0x1F80u;
    (void)arg;
    t_vif = 1;
    _mm_setcsr(cur);
    for (;;) {
        LONGLONG r = rpos, w;
        AcquireSRWLockExclusive(&lock);
        while ((w = wpos) == r && !quitting) {
            busy = 0;
            WakeAllConditionVariable(&cv_done);
            SleepConditionVariableSRW(&cv_work, &lock, INFINITE, 0);
        }
        busy = 1;
        ReleaseSRWLockExclusive(&lock);
        if (w == r && quitting) break;
        while (r != w) {
            const ventry *e = (const ventry *)(ring + (r % RING_BYTES));
            if (e->type == V_PAD) {
                r += (LONGLONG)(RING_BYTES - (u32)(r % RING_BYTES));
                continue;
            }
            if (e->csr != cur) { cur = e->csr; _mm_setcsr(cur); }
            switch (e->type) {
            case V_DATA:
                if (e->channel == HW_DMA_VIF1) vif1_write((const u32 *)(e + 1), e->nw);
                else gif_write(GIF_PATH3, (const qword *)(e + 1), e->nw / 4);
                break;
            case V_DMA_BEGIN: gs_thread_put_dma(1); break;
            case V_DMA_END: gs_thread_put_dma(0); break;
            default: break;
            }
            r += (LONGLONG)(sizeof(ventry) + (((size_t)e->nw * 4 + 15) & ~(size_t)15));
            InterlockedExchange64(&rpos, r);   /* the game thread waiting for room polls this */
        }
    }
    AcquireSRWLockExclusive(&lock);
    busy = 0;
    WakeAllConditionVariable(&cv_done);
    ReleaseSRWLockExclusive(&lock);
    return 0;
}

static u8 *reserve(u32 need)
{
    LONGLONG w = wpos;
    u32 off = (u32)(w % RING_BYTES);
    double t0;
    if (off + need > RING_BYTES) {   /* pad to the end */
        u32 padn = RING_BYTES - off;
        t0 = gfx_ms_now();
        while (w + padn + need - rpos > RING_BYTES) {
            AcquireSRWLockExclusive(&lock);
            WakeConditionVariable(&cv_work);
            if (w + padn + need - rpos > RING_BYTES) SleepConditionVariableSRW(&cv_done, &lock, 1, 0);
            ReleaseSRWLockExclusive(&lock);
        }
        gfx_t_vif_wait += gfx_ms_now() - t0;
        if (padn >= sizeof(ventry)) { ventry *p = (ventry *)(ring + off); p->type = V_PAD; p->nw = 0; }
        w += padn;
        InterlockedExchange64(&wpos, w);
        off = 0;
    }
    if (w + need - rpos > RING_BYTES) {
        t0 = gfx_ms_now();
        while (w + need - rpos > RING_BYTES) {
            AcquireSRWLockExclusive(&lock);
            WakeConditionVariable(&cv_work);
            if (w + need - rpos > RING_BYTES) SleepConditionVariableSRW(&cv_done, &lock, 1, 0);
            ReleaseSRWLockExclusive(&lock);
        }
        gfx_t_vif_wait += gfx_ms_now() - t0;
    }
    return ring + off;
}

static void publish(u32 bytes)
{
    AcquireSRWLockExclusive(&lock);
    InterlockedExchange64(&wpos, wpos + bytes);
    WakeConditionVariable(&cv_work);
    ReleaseSRWLockExclusive(&lock);
}

/* the game's SSE mode at the delivery (rounding, flush-to-zero, denormals-are-zero), every trap masked */
#define CSR_MODE(c) (((c) & 0xE040u) | 0x1F80u)

void vif_thread_put(int channel, const u32 *w, u32 nwords)
{
    while (nwords) {
        u32 n = nwords > CHUNK_W ? CHUNK_W : nwords, bytes;
        ventry *e;
        if (channel != HW_DMA_VIF1 && n < nwords) n &= ~3u;   /* GIF: whole quadwords per piece */
        bytes = (u32)sizeof(ventry) + ((n * 4 + 15) & ~15u);
        e = (ventry *)reserve(bytes);
        e->type = V_DATA; e->channel = (u32)channel; e->nw = n; e->csr = CSR_MODE(_mm_getcsr());
        memcpy(e + 1, w, (size_t)n * 4);
        publish(bytes);
        w += n;
        nwords -= n;
    }
}

void vif_thread_put_dma(int begin)
{
    ventry *e = (ventry *)reserve(sizeof(ventry));
    e->type = begin ? V_DMA_BEGIN : V_DMA_END; e->channel = 0; e->nw = 0; e->csr = CSR_MODE(_mm_getcsr());
    publish(sizeof(ventry));
}

/* wait until everything queued has gone through VIF1 (and into the GS worker's queue), then make the GS register
 * changes and interrupts it met; 0 when ms ran out first */
int vif_thread_sync_timeout(unsigned ms)
{
    DWORD t0 = GetTickCount();
    double c0;
    if (!vif_thread_on || t_vif) return 1;
    c0 = gfx_ms_now();
    AcquireSRWLockExclusive(&lock);
    while (rpos != wpos || busy) {
        if (GetTickCount() - t0 > ms) { ReleaseSRWLockExclusive(&lock); gfx_t_vif_wait += gfx_ms_now() - c0; return 0; }
        WakeConditionVariable(&cv_work);
        SleepConditionVariableSRW(&cv_done, &lock, 10, 0);
    }
    ReleaseSRWLockExclusive(&lock);
    gfx_t_vif_wait += gfx_ms_now() - c0;
    apply_pending();
    return 1;
}

void vif_thread_sync(void) { vif_thread_sync_timeout(INFINITE); }

/* sceGsSyncPath (hle/libc.c): the game waits for its drawing */
void gfx_sync_path(void)
{
    if (!vif_thread_on) return;
    vif_thread_sync();
    gs_thread_mark();   /* the frame's drawing is all queued for the GS worker */
    {   /* at most DOTR_GS_AHEAD frames (default 1) not yet drawn by the GS worker (gs_thread_wait_mark) */
        static int ahead = -1;
        if (ahead < 0) { const char *e = getenv("DOTR_GS_AHEAD"); ahead = e ? atoi(e) : 1; }
        if (ahead > 0 && gs_thread_marks() > (unsigned)ahead) gs_thread_wait_mark(gs_thread_marks() - (unsigned)ahead);
        if (ahead == 1 && gs_thread_marks() > 1) {   /* the displayed frame is finished now: on screen if missed */
            void gfx_sync_catchup(unsigned done);
            gfx_sync_catchup(gs_thread_marks() - 1);
        }
    }
}

void vif_thread_start(void)
{
    if (vif_thread_on || worker || !gs_thread_on) return;
    ring = (u8 *)VirtualAlloc(NULL, RING_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!ring) return;
    wpos = rpos = 0;
    busy = 0;
    quitting = 0;
    worker = CreateThread(NULL, 0, worker_main, NULL, 0, NULL);
    if (!worker) { VirtualFree(ring, 0, MEM_RELEASE); ring = NULL; return; }
    vif_thread_on = 1;
    hw_log(2, "gfx: VIF1 and the VU1 programs on a worker thread");
}

void vif_thread_stop(void)
{
    if (!vif_thread_on) return;
    vif_thread_sync_timeout(2000);
    AcquireSRWLockExclusive(&lock);
    quitting = 1;
    WakeAllConditionVariable(&cv_work);
    ReleaseSRWLockExclusive(&lock);
    WaitForSingleObject(worker, 2000);
    CloseHandle(worker);
    worker = NULL;
    vif_thread_on = 0;
}
