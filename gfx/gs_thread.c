/* gs_thread.c - GIF/GS processing on a worker thread (renderer=gpu).
 *
 * The game thread runs VIF1 and the VU1 programs; what they and PATH3 send to the GIF is queued here and drawn by a
 * worker, so drawing a frame overlaps the VU1 work that makes the next batches instead of following it. The game
 * thread still walks the GIFtags itself (gif.c, "front" state): it knows how much each write takes and where a packet
 * ends (XGKICK's wrap needs it), and it handles SIGNAL, FINISH and LABEL at the same point of the stream as before, so
 * the interrupts the game sees and the registers it reads are unchanged. Everything that reads what was drawn (the
 * vblank's picture, GS -> EE transfers, captures, reports) waits for the worker first (gs_thread_sync).
 *
 * The queue is one ring of entries: a GIF write (path, qwords) or a DMA bracket (gs_in_dma++ / --, so a DMA transfer
 * is still batched as one, as on the game thread). The worker owns the GS, the GIF parser's drawing state and the
 * GPU context between syncs; after a sync the game thread may touch them until it queues again.
 *
 * On by default with the GPU renderer in the game; DOTR_GS_THREAD=0 turns it off. Off in the tools and tests, with
 * the exact renderer and with DOTR_VU1X_VERIFY (its lockstep check snapshots the GIF state).
 */
#include <windows.h>
#include <xmmintrin.h>
#include "gfx_internal.h"

#define RING_BYTES (32u << 20)
#define CHUNK_QW   (1u << 16)          /* a longer write is queued in pieces of 1 MB */

enum { E_GIF = 1, E_DMA_BEGIN, E_DMA_END, E_PAD };
typedef struct entry { u32 type, path, nq, csr; } entry;   /* followed by nq qwords */

/* The SSE mode the game thread had when it queued an entry (rounding, flush-to-zero, denormals-are-zero; traps
 * masked): the worker draws under it, so float results match the game thread's exactly. XGKICKs come from inside a
 * VU1 program, under its round-toward-zero mode; PATH2/3 under the game thread's own (flush-to-zero). */
#define CSR_MODE(c) (((c) & 0xE040u) | 0x1F80u)

int gs_thread_on;
double gfx_t_gs_wait;
static __declspec(thread) int t_worker;
static u8 *ring;
static volatile LONGLONG wpos, rpos;   /* bytes written / consumed (never wrap) */
static volatile LONG busy, quitting;
static volatile LONG hold_req, paused;   /* gs_thread_hold: the worker waits between two entries */
#define MARKS 64
static LONGLONG mark_pos[MARKS];         /* the queue's end at each of the game's last sceGsSyncPath calls */
static unsigned mark_n, reached_n;       /* marks so far; the newest one the worker had drawn up to at a hold */
static int held;                         /* the game thread holds it (gs_thread_sync returns at once meanwhile) */
static volatile LONGLONG wait_pos = -1;  /* gs_thread_wait_mark: the worker wakes the game thread once it is past this */
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE cv_work = CONDITION_VARIABLE_INIT, cv_done = CONDITION_VARIABLE_INIT;
static HANDLE worker;

int gs_on_worker(void) { return t_worker; }
void *gs_thread_handle(void) { return worker; }   /* runtime/prof.c samples it too */

u32 gif_write_back(int path, const qword *q, u32 nq);   /* gif.c: the worker's side of a write */

static DWORD WINAPI worker_main(LPVOID arg)
{
    (void)arg;
    t_worker = 1;
    unsigned cur = 0x1F80u;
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
            const entry *e = (const entry *)(ring + (r % RING_BYTES));
            if (hold_req) {   /* the game thread reads the picture out: wait here until it is done */   /* the game thread reads the picture out: wait here until it is done */
                InterlockedExchange64(&rpos, r);
                AcquireSRWLockExclusive(&lock);
                paused = 1;
                WakeAllConditionVariable(&cv_done);
                while (hold_req) SleepConditionVariableSRW(&cv_work, &lock, INFINITE, 0);
                paused = 0;
                ReleaseSRWLockExclusive(&lock);
            }
            if (e->type == E_PAD) {
                r += (LONGLONG)(RING_BYTES - (u32)(r % RING_BYTES));
            } else {
                if (e->csr != cur) { cur = e->csr; _mm_setcsr(cur); }
                switch (e->type) {
                case E_GIF: {
                    double t0 = gfx_ms_now();
                    gif_write_back((int)e->path, (const qword *)(e + 1), e->nq);
                    gfx_t_gif += gfx_ms_now() - t0;
                    break;
                }
                case E_DMA_BEGIN: gs_in_dma++; break;
                case E_DMA_END: gs_in_dma--; gs_flush_async(); break;
                default: break;
                }
                r += (LONGLONG)(sizeof(entry) + (size_t)e->nq * 16);
            }
            InterlockedExchange64(&rpos, r);   /* the game thread waiting for room polls this */
            if (wait_pos >= 0 && r >= wait_pos) {   /* gs_thread_wait_mark */
                AcquireSRWLockExclusive(&lock);
                WakeAllConditionVariable(&cv_done);
                ReleaseSRWLockExclusive(&lock);
            }
        }
    }
    AcquireSRWLockExclusive(&lock);
    busy = 0;
    WakeAllConditionVariable(&cv_done);
    ReleaseSRWLockExclusive(&lock);
    return 0;
}

/* room for need bytes at the write position (an entry never wraps: a pad entry skips to the start) */
static u8 *reserve(u32 need)
{
    LONGLONG w = wpos;
    u32 off = (u32)(w % RING_BYTES);
    if (off + need > RING_BYTES) {   /* pad to the end */
        u32 padn = RING_BYTES - off;
        double t0 = gfx_ms_now();
        while (w + padn + need - rpos > RING_BYTES) {
            AcquireSRWLockExclusive(&lock);
            if (w + padn + need - rpos > RING_BYTES) SleepConditionVariableSRW(&cv_done, &lock, 1, 0);
            ReleaseSRWLockExclusive(&lock);
        }
        gfx_t_gs_wait += gfx_ms_now() - t0;
        if (padn >= sizeof(entry)) { entry *p = (entry *)(ring + off); p->type = E_PAD; p->nq = 0; }
        w += padn;
        InterlockedExchange64(&wpos, w);   /* the worker may skip it now */
        off = 0;
    }
    if (w + need - rpos > RING_BYTES) {
        double t0 = gfx_ms_now();
        while (w + need - rpos > RING_BYTES) {
            AcquireSRWLockExclusive(&lock);
            WakeConditionVariable(&cv_work);
            if (w + need - rpos > RING_BYTES) SleepConditionVariableSRW(&cv_done, &lock, 1, 0);
            ReleaseSRWLockExclusive(&lock);
        }
        gfx_t_gs_wait += gfx_ms_now() - t0;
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

void gs_thread_put_gif(int path, const qword *q, u32 nq)
{
    while (nq) {
        u32 n = nq > CHUNK_QW ? CHUNK_QW : nq, bytes = (u32)sizeof(entry) + n * 16;
        entry *e = (entry *)reserve(bytes);
        e->type = E_GIF; e->path = (u32)path; e->nq = n; e->csr = CSR_MODE(_mm_getcsr());
        memcpy(e + 1, q, (size_t)n * 16);
        publish(bytes);
        q += n;
        nq -= n;
    }
}

void gs_thread_put_dma(int begin)
{
    gs_native_model_close();
    entry *e = (entry *)reserve(sizeof(entry));
    e->type = begin ? E_DMA_BEGIN : E_DMA_END; e->path = 0; e->nq = 0; e->csr = CSR_MODE(_mm_getcsr());
    publish(sizeof(entry));
}

/* wait until everything queued is drawn; 0 when ms ran out first (a crash report must not hang on a stuck worker) */
int gs_thread_sync_timeout(unsigned ms)
{
    DWORD t0 = GetTickCount();
    double c0;
    if (!gs_thread_on || t_worker) return 1;
    if (held) return 1;   /* held between two entries: the game thread owns the GS until it lets go */
    if (vif_thread_on && !vif_on_worker() && !vif_thread_sync_timeout(ms)) return 0;   /* what VIF1 still has first */
    c0 = gfx_ms_now();
    AcquireSRWLockExclusive(&lock);
    while (rpos != wpos || busy) {
        if (GetTickCount() - t0 > ms) { ReleaseSRWLockExclusive(&lock); gfx_t_gs_wait += gfx_ms_now() - c0; return 0; }
        WakeConditionVariable(&cv_work);
        SleepConditionVariableSRW(&cv_done, &lock, 10, 0);
    }
    ReleaseSRWLockExclusive(&lock);
    gfx_t_gs_wait += gfx_ms_now() - c0;
    return 1;
}

void gs_thread_sync(void) { gs_thread_sync_timeout(INFINITE); }

/* The vblank with VIF1 on its worker: instead of waiting for everything queued (the next frame's VU1 work may still be
 * on its way), the GS worker stops between two of its entries; the game thread then owns the GS and the GPU context
 * (the displayed buffer was finished before the game's last swap: sceGsSyncPath waits for it). */
unsigned gs_thread_hold(void)
{
    double c0;
    if (!gs_thread_on || t_worker || held) return reached_n;
    c0 = gfx_ms_now();
    AcquireSRWLockExclusive(&lock);
    InterlockedExchange(&hold_req, 1);
    while (busy && !paused) SleepConditionVariableSRW(&cv_done, &lock, 10, 0);
    ReleaseSRWLockExclusive(&lock);
    held = 1;
    {   /* the newest frame end it has drawn up to (64-bit reads: a 32-bit build) */
        LONGLONG r = InterlockedCompareExchange64(&rpos, 0, 0);
        unsigned n;
        for (n = mark_n; n > reached_n && n + MARKS > mark_n; n--)
            if (mark_pos[n % MARKS] <= r) { reached_n = n; break; }
    }
    gfx_t_gs_wait += gfx_ms_now() - c0;
    return reached_n;
}

/* sceGsSyncPath with VIF1 on its worker: everything the finished frame sent is in this queue now (vif_thread.c).
 * A hold reports this mark once the worker has drawn up to it: only then is the displayed buffer finished. */
unsigned gs_thread_marks(void) { return mark_n; }

void gs_thread_mark(void)
{
    mark_n++;
    mark_pos[mark_n % MARKS] = InterlockedCompareExchange64(&wpos, 0, 0);   /* the VIF1 worker, its producer, is idle */
}

/* sceGsSyncPath with VIF1 on its worker (vif_thread.c): wait until the worker has drawn up to mark n. The PS2's
 * sceGsSyncPath waits for all of the frame's drawing; here the game may run one frame ahead of the GS worker (the
 * overlap that makes the workers pay) but no more. Without the bound a frame slower to draw than the game is to build
 * left the worker ever further behind: the displayed frame was never finished when the vblank looked, and the picture
 * stood still for seconds (a full duel board, ten 3D models) instead of the game slowing down as on the PS2. */
void gs_thread_wait_mark(unsigned n)
{
    LONGLONG target;
    double c0;
    if (!gs_thread_on || t_worker || held || n == 0 || n > mark_n || n + MARKS <= mark_n) return;
    target = mark_pos[n % MARKS];
    if (InterlockedCompareExchange64(&rpos, 0, 0) >= target) return;
    c0 = gfx_ms_now();
    AcquireSRWLockExclusive(&lock);
    InterlockedExchange64(&wait_pos, target);
    while (InterlockedCompareExchange64(&rpos, 0, 0) < target) {
        WakeConditionVariable(&cv_work);
        SleepConditionVariableSRW(&cv_done, &lock, 5, 0);
    }
    InterlockedExchange64(&wait_pos, -1);
    ReleaseSRWLockExclusive(&lock);
    gfx_t_gs_wait += gfx_ms_now() - c0;
}

void gs_thread_release(void)
{
    if (!held) return;
    held = 0;
    AcquireSRWLockExclusive(&lock);
    InterlockedExchange(&hold_req, 0);
    WakeAllConditionVariable(&cv_work);
    ReleaseSRWLockExclusive(&lock);
}

void gs_thread_start(void)
{
    if (gs_thread_on || worker) return;
    ring = (u8 *)VirtualAlloc(NULL, RING_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!ring) return;
    wpos = rpos = 0;
    busy = 0;
    quitting = 0;
    worker = CreateThread(NULL, 0, worker_main, NULL, 0, NULL);
    if (!worker) { VirtualFree(ring, 0, MEM_RELEASE); ring = NULL; return; }
    gs_thread_on = 1;
    hw_log(2, "gfx: GIF/GS processing on a worker thread");
}

void gs_thread_stop(void)
{
    if (!gs_thread_on) return;
    gs_thread_sync_timeout(2000);
    AcquireSRWLockExclusive(&lock);
    quitting = 1;
    WakeAllConditionVariable(&cv_work);
    ReleaseSRWLockExclusive(&lock);
    WaitForSingleObject(worker, 2000);
    CloseHandle(worker);
    worker = NULL;
    gs_thread_on = 0;
}
