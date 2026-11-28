/*
 * The slow-field profiler (DOTR_PROFILE=1, or "profile=1" in DotR-PC.ini): what the game thread does in fields that
 * take too long, for a whole play session.
 *
 * A sampler thread stops the game thread about once a millisecond and records where it is: the instruction and the
 * first three return addresses found on its stack (a scan for words that point just after a call instruction in
 * dotr.dll: no frame pointers needed, now and then a stale one). At each vblank the game thread files
 * the field's samples under "slow" (the field took more than 20 ms of wall time: the picture came late) or "normal".
 * Every 30 s and at shutdown Logs\DotR-PC-prof-<time>.txt is rewritten from the sampler thread: the counts of each
 * (instruction, return 1-3) tuple and the loaded modules' addresses; a script on the developer's side names them
 * with dotr.pdb. Costs the game thread about 1-3%.
 */
#include <windows.h>
#include <psapi.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime.h"
#include "hle_rt.h"
#pragma comment(lib, "winmm.lib")

#define SLOW_MS   20.0
#define PEND_N    512             /* samples of one field (a field of seconds still fits most of them) */
#define TAB_N     (1u << 16)      /* distinct tuples per class */
#define SCAN_WORDS 512

typedef struct { uint32_t a[4]; } tuple;
typedef struct { tuple t; uint32_t n; } entry;

static HANDLE g_game, g_thread;
static volatile LONG g_quit;
static CRITICAL_SECTION g_cs;
static tuple g_pend[PEND_N];
static unsigned g_npend, g_lost;
static entry *g_tab[2];           /* 0 normal, 1 slow */
static unsigned g_used[2], g_full[2], g_fields[2];
static uintptr_t g_lo[2], g_hi[2];   /* code ranges: dotr.dll only (the exe's image also spans the PS2 memory) */
static char g_path[MAX_PATH];

static int in_code(uint32_t a)
{
    return (a >= g_lo[0] && a < g_hi[0]) || (a >= g_lo[1] && a < g_hi[1]);
}

/* a return address: in our code, and the bytes before it are a call (E8 rel32, FF /2 with any operand form) */
static int is_return(uint32_t r)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)r;
    if (!in_code(r) || !in_code(r - 7)) return 0;
    if (p[-5] == 0xE8) return 1;
    if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10 && (p[-1] >> 6) == 3) return 1;          /* call reg */
    if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10 && (p[-2] >> 6) == 1) return 1;          /* call [reg+d8] */
    if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10 && ((p[-5] >> 6) == 2 || (p[-5] & 0xC7) == 5)) return 1;
    if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10 && (p[-1] >> 6) == 0) return 1;          /* call [reg] */
    if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10 && (p[-6] >> 6) == 2 && (p[-6] & 7) == 4) return 1;
    if (p[-4] == 0xFF && (p[-3] & 0x38) == 0x10 && (p[-3] >> 6) == 1 && (p[-3] & 7) == 4) return 1;
    return 0;
}

static void add(int cls, const tuple *t)
{
    entry *tab = g_tab[cls];
    uint32_t h = (t->a[0] >> 2) * 2654435761u ^ t->a[1] * 40503u ^ t->a[2] * 2246822519u ^ t->a[3];
    unsigned i, k;
    for (k = 0; k < 64; k++) {
        i = (h + k) & (TAB_N - 1);
        if (!tab[i].n) { tab[i].t = *t; tab[i].n = 1; g_used[cls]++; return; }
        if (!memcmp(&tab[i].t, t, sizeof *t)) { tab[i].n++; return; }
    }
    g_full[cls]++;
}

static void dump(void)
{
    static entry snap[2][TAB_N];
    unsigned used[2], full[2], fields[2], lost, c, i;
    HMODULE mods[256];
    DWORD need = 0;
    FILE *f;
    EnterCriticalSection(&g_cs);
    memcpy(snap, g_tab[0], sizeof snap[0]);
    memcpy(snap[1], g_tab[1], sizeof snap[1]);
    memcpy(used, g_used, sizeof used); memcpy(full, g_full, sizeof full); memcpy(fields, g_fields, sizeof fields);
    lost = g_lost;
    LeaveCriticalSection(&g_cs);
    if (!(f = fopen(g_path, "w"))) return;
    fprintf(f, "dotr profile 1: normal fields %u, slow fields %u (over %.0f ms wall), tuples %u/%u, dropped %u/%u, lost %u\n",
            fields[0], fields[1], SLOW_MS, used[0], used[1], full[0], full[1], lost);
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) {
        for (i = 0; i < need / sizeof mods[0] && i < 256; i++) {
            MODULEINFO mi;
            char name[MAX_PATH];
            if (GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi) &&
                GetModuleFileNameA(mods[i], name, sizeof name))
                fprintf(f, "module %08x %08x %s\n", (unsigned)(uintptr_t)mi.lpBaseOfDll, (unsigned)mi.SizeOfImage, name);
        }
    }
    for (c = 0; c < 2; c++)
        for (i = 0; i < TAB_N; i++)
            if (snap[c][i].n)
                fprintf(f, "%c %u %08x %08x %08x %08x\n", c ? 'S' : 'N', snap[c][i].n, snap[c][i].t.a[0],
                        snap[c][i].t.a[1], snap[c][i].t.a[2], snap[c][i].t.a[3]);
    fclose(f);
}

static DWORD WINAPI sampler(LPVOID arg)
{
    DWORD last = GetTickCount();
    (void)arg;
    timeBeginPeriod(1);
    while (!g_quit) {
        CONTEXT c;
        tuple t;
        int ok = 0;
        Sleep(1);
        memset(&t, 0, sizeof t);
        if (SuspendThread(g_game) != (DWORD)-1) {
            c.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(g_game, &c)) {
                const uint32_t *sp = (const uint32_t *)(uintptr_t)c.Esp;
                MEMORY_BASIC_INFORMATION mb;
                int k = 1, i, words = SCAN_WORDS;
                t.a[0] = c.Eip;
                /* the scan stays inside the stack's committed region */
                if (VirtualQuery(sp, &mb, sizeof mb)) {
                    uintptr_t end = (uintptr_t)mb.BaseAddress + mb.RegionSize;
                    if ((end - (uintptr_t)sp) / 4 < (uintptr_t)words) words = (int)((end - (uintptr_t)sp) / 4);
                    for (i = 0; i < words && k < 4; i++)
                        if (is_return(sp[i])) t.a[k++] = sp[i];
                }
                ok = 1;
            }
            ResumeThread(g_game);
        }
        if (ok) {
            EnterCriticalSection(&g_cs);
            if (g_npend < PEND_N) g_pend[g_npend++] = t; else g_lost++;
            LeaveCriticalSection(&g_cs);
        }
        if (GetTickCount() - last >= 30000) { dump(); last = GetTickCount(); }
    }
    timeEndPeriod(1);
    return 0;
}

static void range_of(HMODULE m, int k)
{
    MODULEINFO mi;
    if (m && GetModuleInformation(GetCurrentProcess(), m, &mi, sizeof mi)) {
        g_lo[k] = (uintptr_t)mi.lpBaseOfDll;
        g_hi[k] = g_lo[k] + mi.SizeOfImage;
    }
}

static void prof_stop(void)
{
    if (!g_thread) return;
    g_quit = 1;
    WaitForSingleObject(g_thread, 2000);
    dump();
}

/* every field on the game thread (runtime/report.c), with the field's wall time */
void prof_field(double wall_ms)
{
    static int state = -1;
    unsigned i;
    if (state == 0) return;
    if (state < 0) {
        char v[8], exe[MAX_PATH], *s;
        HMODULE me = NULL;
        SYSTEMTIME st;
        state = 0;
        if (!GetEnvironmentVariableA("DOTR_PROFILE", v, sizeof v) || v[0] != '1') return;
        g_tab[0] = (entry *)calloc(TAB_N, sizeof(entry));
        g_tab[1] = (entry *)calloc(TAB_N, sizeof(entry));
        if (!g_tab[0] || !g_tab[1]) return;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(void *)prof_field, &me);
        range_of(me, 0);
        GetModuleFileNameA(NULL, exe, MAX_PATH);
        s = strrchr(exe, '\\');
        if (s) s[1] = 0;
        GetLocalTime(&st);
        snprintf(g_path, sizeof g_path, "%sLogs\\DotR-PC-prof-%04d-%02d-%02d_%02d-%02d-%02d.txt", exe, st.wYear,
                 st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        InitializeCriticalSection(&g_cs);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_game, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        g_thread = CreateThread(NULL, 0, sampler, NULL, 0, NULL);
        atexit(prof_stop);
        hw_log(2, "profile: slow-field profiler on (%s)", g_path);
        state = 1;
        return;
    }
    EnterCriticalSection(&g_cs);
    {
        int cls = wall_ms > SLOW_MS;
        g_fields[cls]++;
        for (i = 0; i < g_npend; i++) add(cls, &g_pend[i]);
        g_npend = 0;
    }
    LeaveCriticalSection(&g_cs);
}
