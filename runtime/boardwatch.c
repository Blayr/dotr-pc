/*
 * BUG-2 (a deck leader missing from the board): two watches, on in every build, silent until they see something.
 *
 *  - The board's consistency, once a field during a duel: every square's unit pointer (boardSquares[7][7].unit) must
 *    point at a live unit record standing on that square, and every live unit on the board must be pointed at by its
 *    square. SzDuel_MoveUnit removes whatever unit the destination square names, so a square left naming a unit that
 *    stands elsewhere would delete that unit when another card moves onto it (the reported symptom: a card moved
 *    without touching the leader, and the leader vanished). The first disagreement is logged with the board.
 *  - The deck leaders' records: a hardware write watch (debug registers DR2/DR3, the game thread) on each side's
 *    leader slot byte (unit record 0 +0x45, 11 or more = no unit). When a write removes a leader during a duel, the
 *    writing instruction and the call path are logged and a report is made at the next vblank.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "runtime.h"
#include "hle_rt.h"

#define UNITS   0x00318280u          /* duelUnits: 0x3F4 bytes a side, 11 records of 0x5C (record 0 = the leader) */
#define BOARD   0x00318E60u          /* boardSquares[7][7]: [row][column], 0x1C bytes, unit pointer first */
#define DUEL    0x00317490u
#define U8(a)   (*(volatile uint8_t *)(uintptr_t)(a))
#define U32(a)  (*(volatile uint32_t *)(uintptr_t)(a))
#define REC(s, i) (UNITS + 0x3F4u * (s) + 0x5Cu * (i))
#define SQ(r, c)  (BOARD + 0x1Cu * (7u * (r) + (c)))

void crash_where(uintptr_t a, char *out, int n);              /* runtime/crash.c */
void report_event(const char *kind, const char *why, const char *callpath);   /* runtime/report.c */
void issue_note(const char *fmt, ...);                         /* runtime/report.c: Logs\DotR-PC-issues.txt */
const char *rc_current_module(void);

static volatile int g_arm, g_armed;
static char g_hit_path[4096], g_hit_why[200];
static volatile int g_hit_pending;

/* the board, one line a row: side.unit (card number) or -- */
static int board_text(char *out, int cap)
{
    int r, c, n = 0;
    for (r = 0; r < 7 && n < cap - 1; r++) {
        n += snprintf(out + n, cap - n, "    row %d:", r);
        for (c = 0; c < 7 && n < cap - 1; c++) {
            uint32_t p = U32(SQ(r, c));
            if (!p) n += snprintf(out + n, cap - n, "      --     ");
            else if (p >= UNITS && p < UNITS + 2 * 0x3F4u && ((p - UNITS) % 0x3F4u) % 0x5Cu == 0)
                n += snprintf(out + n, cap - n, "  %u.%-2u(%4u)", (p - UNITS) / 0x3F4u, ((p - UNITS) % 0x3F4u) / 0x5Cu,
                              *(volatile uint16_t *)(uintptr_t)(p + 0x3C));
            else n += snprintf(out + n, cap - n, " ?%08X ", p);
        }
        n += snprintf(out + n, cap - n, "\n");
    }
    return n;
}

static int units_text(char *out, int cap)
{
    int s, i, n = 0;
    for (s = 0; s < 2; s++)
        for (i = 0; i < 11 && n < cap - 1; i++) {
            uint32_t a = REC(s, i);
            if (U8(a + 0x45) >= 11) continue;
            n += snprintf(out + n, cap - n, "    unit %d.%-2d card %4u at column %u row %u (slot byte %u, team %u)\n", s, i,
                          *(volatile uint16_t *)(uintptr_t)(a + 0x3C), U8(a + 0x40), U8(a + 0x41), U8(a + 0x45), U8(a + 0x44));
        }
    return n;
}

/* one line per disagreement between the squares and the records; 0 when they agree */
static int check_board(char *out, int cap)
{
    int r, c, s, i, n = 0;
    for (r = 0; r < 7; r++)
        for (c = 0; c < 7; c++) {
            uint32_t p = U32(SQ(r, c));
            if (!p) continue;
            if (p < UNITS || p >= UNITS + 2 * 0x3F4u || ((p - UNITS) % 0x3F4u) % 0x5Cu) {
                n += snprintf(out + n, cap - n, "  square column %d row %d points at %08X, not a unit record\n", c, r, p);
                continue;
            }
            s = (int)((p - UNITS) / 0x3F4u); i = (int)(((p - UNITS) % 0x3F4u) / 0x5Cu);
            if (i >= 11) n += snprintf(out + n, cap - n, "  square column %d row %d points past side %d's records\n", c, r, s);
            else if (U8(p + 0x45) >= 11)
                n += snprintf(out + n, cap - n, "  square column %d row %d names unit %d.%d, which is removed\n", c, r, s, i);
            else if (U8(p + 0x40) != c || U8(p + 0x41) != r)
                n += snprintf(out + n, cap - n, "  square column %d row %d names unit %d.%d, which stands at column %u row %u%s\n",
                              c, r, s, i, U8(p + 0x40), U8(p + 0x41), i == 0 ? " (A DECK LEADER)" : "");
            if (n >= cap - 200) return n;
        }
    for (s = 0; s < 2; s++)
        for (i = 0; i < 11; i++) {
            uint32_t a = REC(s, i);
            uint8_t col = U8(a + 0x40), row = U8(a + 0x41);
            if (U8(a + 0x45) >= 11 || col >= 7 || row >= 7) continue;
            if (U32(SQ(row, col)) != a)
                n += snprintf(out + n, cap - n, "  unit %d.%d%s stands at column %u row %u, but that square names %08X\n", s, i,
                              i == 0 ? " (a deck leader)" : "", col, row, U32(SQ(row, col)));
            if (n >= cap - 200) return n;
        }
    return n;
}

/* from crash.c's vectored handler, before the EE float handler: 1 = this exception was ours */
int boardwatch_exception(EXCEPTION_POINTERS *e)
{
    CONTEXT *c = e->ContextRecord;
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_BREAKPOINT && g_arm && *(uint8_t *)c->Eip == 0xCC) {
        c->Dr2 = REC(0, 0) + 0x45;
        c->Dr3 = REC(1, 0) + 0x45;
        /* L2, L3; RW2 = RW3 = 01 (data writes); LEN2 = LEN3 = 00 (one byte) */
        c->Dr7 = (c->Dr7 & ~0xFF000050u) | 0x10u | 0x40u | (1u << 24) | (1u << 28);
        c->Eip += 1;
        g_arm = 0;
        g_armed = 1;
        return 1;
    }
    if (code == EXCEPTION_SINGLE_STEP && (c->Dr6 & 0xC)) {
        int side = (c->Dr6 & 4) ? 0 : 1;
        uint8_t now = U8(REC(side, 0) + 0x45);
        c->Dr6 &= ~0xFu;
        /* during a duel's turns only: setting a duel up clears and fills the records (turn 0) */
        if (now >= 11 && !g_hit_pending && U8(DUEL + 0xD53) > 0) {
            char w[400];
            int i, shown = 0, n;
            crash_where(c->Eip, w, sizeof w);
            snprintf(g_hit_why, sizeof g_hit_why, "Side %d's deck leader was removed (frame %u, turn %u, module %s)", side,
                     rt_vblanks(), U8(DUEL + 0xD53), rc_current_module() ? rc_current_module() : "none");
            n = snprintf(g_hit_path, sizeof g_hit_path, "the write that removed it (slot byte now %u):\n  at %s\n", now, w);
            for (i = 0; i < 512 && shown < 24; i++) {   /* return-address-looking stack words, as crash reports do */
                uintptr_t v;
                MEMORY_BASIC_INFORMATION mbi;
                if (IsBadReadPtr((void *)(c->Esp + 4 * i), 4)) break;
                v = *(uintptr_t *)(c->Esp + 4 * i);
                if (v < 0x10000 || !VirtualQuery((void *)v, &mbi, sizeof mbi) || mbi.Type != MEM_IMAGE ||
                    !(mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE | PAGE_EXECUTE_READWRITE)))
                    continue;
                crash_where(v, w, sizeof w);
                if (!strncmp(w, "Sym", 3)) continue;
                if (n < (int)sizeof g_hit_path - 1) n += snprintf(g_hit_path + n, sizeof g_hit_path - n, "  from %s\n", w);
                shown++;
            }
            if (n < (int)sizeof g_hit_path - 1) n += snprintf(g_hit_path + n, sizeof g_hit_path - n, "the board then:\n");
            if (n < (int)sizeof g_hit_path - 1) n += board_text(g_hit_path + n, (int)sizeof g_hit_path - n);
            if (n < (int)sizeof g_hit_path - 1) n += snprintf(g_hit_path + n, sizeof g_hit_path - n, "the units then:\n");
            if (n < (int)sizeof g_hit_path - 1) units_text(g_hit_path + n, (int)sizeof g_hit_path - n);
            g_hit_pending = 1;
        }
        return 1;
    }
    return 0;
}

/* once a field on the game thread (runtime/report.c), with the game mode (1 = a duel) */
void boardwatch_field(int mode)
{
    static int last_bad, logged;
    static char msg[6000];
    if (!g_armed && !g_arm) { g_arm = 1; __debugbreak(); }   /* boardwatch_exception arms DR2/DR3 on this thread */
    if (g_hit_pending) {
        char *line = g_hit_path, *nl;
        hw_log(0, "boardwatch: %s", g_hit_why);
        while (*line) {   /* a line each: one long log line is cut off */
            nl = strchr(line, '\n');
            if (nl) *nl = 0;
            hw_log(0, "boardwatch:   %s", line);
            if (!nl) break;
            *nl = '\n';
            line = nl + 1;
        }
        report_event("leader", g_hit_why, g_hit_path);
        g_hit_pending = 0;
    }
    if (mode != 1 || U8(DUEL + 0xD53) == 0) { last_bad = 0; return; }
    {
        int n = check_board(msg, 3000);
        if (n && !last_bad && logged < 20) {
            logged++;
            n += snprintf(msg + n, sizeof msg - n, "  the board:\n");
            n += board_text(msg + n, (int)sizeof msg - n);
            n += snprintf(msg + n, sizeof msg - n, "  the units:\n");
            units_text(msg + n, (int)sizeof msg - n);
            char *line = msg, *nl;
            hw_log(0, "boardwatch: the board disagrees with the units at frame %u (turn %u, module %s):", rt_vblanks(),
                   U8(DUEL + 0xD53), rc_current_module() ? rc_current_module() : "none");
            nl = strchr(msg, '\n');
            issue_note("BOARD WATCH: the board disagrees with the units (turn %u, module %s):%.*s (the full board: DotR-PC.log)",
                       U8(DUEL + 0xD53), rc_current_module() ? rc_current_module() : "none",
                       nl ? (int)(nl - msg) : (int)strlen(msg), msg);
            while (*line) {
                nl = strchr(line, '\n');
                if (nl) *nl = 0;
                hw_log(0, "boardwatch: %s", line);
                if (!nl) break;
                line = nl + 1;
            }
        } else if (!n && last_bad && logged < 40) {
            logged++;
            hw_log(2, "boardwatch: the board agrees with the units again at frame %u", rt_vblanks());
        }
        last_bad = n != 0;
    }
}
