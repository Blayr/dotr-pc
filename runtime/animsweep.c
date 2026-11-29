/*
 * The animation sweep: every monster's battle animation, one after another, measured.
 *
 *   set DOTR_ANIM_SWEEP=<from>-<to>      (or a list, <n>,<n>,...: those entries, in that order)
 *   DotR.exe --boot --headless --fast --shots 100000000 --iso <disc>      (DOTR_RENDERER=gpu: as the window draws)
 *
 * The game boots into its 3D battle preview (mode 5, as the developer menu's "3D battle" sets it up: both deck
 * leaders on a battle field, registered as the battle's two entries; runtime/dotr_main.c rt_first_mode). For each
 * card list entry n from..to that is a monster, side 0's attacker gets card n's model the way the game's own debug
 * tool loads one (SzDebug_Act: the unit's card, SzModel_Preset, SzModel_Load, SzBattle_Entry), then attacks the other
 * leader the way a duel starts a battle (SzDuel_Act state 3: point lights, the defender facing it,
 * SzModel_BattleSeq), which runs card n's battle overlay, its b### module. Every game frame until the camera request
 * and the battle effects are done is measured: frame time (with --fast: what the frame costs, waits for the GS
 * worker included), VU1, float traps and the instruction that traps most, VU1 programs the interpreter ran.
 *
 * One line per card in Logs\DotR-PC-animsweep-<time>.csv; an animation with a frame over 25 ms, or over 1,500 float
 * traps in 30 frames, goes to the issues log too (Logs\DotR-PC-issues.txt). The run exits when it is done.
 * Called from hle/botduel.c rt_bot_tick (Main_LoopProc, every game frame, before SzGame_ModeAct).
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "runtime.h"
#include "hle_rt.h"

#ifdef DOTR_NO_GAME
void animsweep_tick(void) {}
#else

/* the game's functions (gen/out), called as the debug tool and the duel call them */
extern int SzDuel_Xax2New(int number);
extern void *SzDuel_GetCardConstInfo(int card);
extern void *SzDuel_GetCardInfo(int group, int index);
extern int SzDuel_GetUnitModelID(int side, int unit);
extern int SzModel_Preset(int index, int kind, int number);
extern int SzModel_Load(int slot, int kind, int number, int packed);
extern int SzModel_IsModelLoading(int index);
extern int SzModel_IsModelReady(int index);
extern void SzBattle_Entry(int side, int unitId);
extern int SzDuel_SetBusyFlag(int side, int unit, int on);
extern int SzDuel_SetUnitCtlModeM(int side, int unit, signed char mode);
extern int SzDuel_SetUnitCtlRateM(int side, int unit, int direction, int speed);
extern void SzEffect_SetPointLightForMonster(int value);
extern void SzEffect_SetPointLightForBattle(int value);
extern int SzModel_SetAnimDirect(int index, int anim);
extern int SzModel_SetAnimDir(int index, long long dir);
extern int SzText_SleepRequest(int category, int id, int enabled);
extern int SzModel_BattleSeq(int side, int start, int close);
extern void *SzView_InqRequest(int owner, int target);
extern int SzEffect_IsUse2(int kind, int card);
extern long long SzGame_GetMode(int which);
extern int SzModel_IsModelStandby(int index);

/* the runtime's */
void *rt_open_logfile(const char *prefix, const char *ext);         /* runtime/report.c */
const char *rt_card_name(int card, char *out, int cap);              /* runtime/report.c */
void issue_note(const char *fmt, ...);                               /* runtime/report.c */
uintptr_t ee_fp_top_site(unsigned *n);                               /* runtime/eefloat.c */
void crash_where(uintptr_t a, char *out, int n);                     /* runtime/crash.c */
const char *rc_current_module(void);
extern volatile unsigned ee_fp_traps_game, ee_fp_traps_other;
extern double gfx_t_vu1, gfx_t_gif_in_vu1;
extern volatile unsigned vu1_interp_runs;

/* unit record (duelUnits, 0x5C bytes) and card constant record fields used here */
#define U_CONST(u) (*(void **)((uint8_t *)(u) + 0x00))
#define U_CARD(u)  (*(uint16_t *)((uint8_t *)(u) + 0x3C))
#define U_KIND(u)  (*(uint8_t *)((uint8_t *)(u) + 0x3E))
#define U_ATTR(u)  (*(uint8_t *)((uint8_t *)(u) + 0x3F))
#define U_TEAM(u)  (*(uint8_t *)((uint8_t *)(u) + 0x44))
#define U_SLOT(u)  (*(uint8_t *)((uint8_t *)(u) + 0x45))
#define C_KIND(c)  (*(uint8_t *)((uint8_t *)(c) + 0x00))
#define C_LVATTR(c) (*(uint8_t *)((uint8_t *)(c) + 0x02))

enum { S_OFF, S_WAIT_MODE, S_PRESET, S_LOAD, S_READY, S_RUN, S_DONE };
#define SETTLE   30          /* frames after the model is ready before it attacks */
#define LOAD_MAX 900         /* frames to wait for a model */
#define RUN_MAX  1800        /* frames an attack may take */

static int list[1024], nlist, li;   /* DOTR_ANIM_SWEEP as a list (nlist 0: the range from-to) */
static int st = -1, from, to, n, wait, aslot, dslot, done_frames;
static FILE *csv;
static double t_last, worst, sum, vu1_0, vg0, vu1_max;
static unsigned frames, traps0, traps_peak, traps_window, win_frames, interp0, site_n, swept, flagged;
static uintptr_t site;

static unsigned traps_now(void) { return ee_fp_traps_game + ee_fp_traps_other; }

static void measure_reset(void)
{
    frames = 0; worst = sum = vu1_max = 0; done_frames = 0;
    traps0 = traps_window = traps_now(); win_frames = 0; traps_peak = 0;
    vu1_0 = gfx_t_vu1; vg0 = gfx_t_gif_in_vu1; interp0 = vu1_interp_runs;
    ee_fp_top_site(&site_n);   /* the trap table starts again */
    site = 0; site_n = 0;
}

static int is_monster(int number)
{
    int card = SzDuel_Xax2New(number);
    void *ci = card == 0x3E7 ? NULL : SzDuel_GetCardConstInfo(card);
    return ci && (C_KIND(ci) >> 5) == 0;   /* kinds 0x20 on are spells, traps, rituals, equips */
}

static void start_card(void)
{
    void *q;
    if (nlist) {
        while (li < nlist && !is_monster(list[li])) li++;
        if (li >= nlist) { st = S_DONE; return; }
        n = list[li];
    } else {
        while (n <= to && !is_monster(n)) n++;
        if (n > to) { st = S_DONE; return; }
    }
    q = SzDuel_GetCardInfo(-1, aslot);
    if (q) {
        U_CARD(q) = (uint16_t)SzDuel_Xax2New(n);
        U_CONST(q) = SzDuel_GetCardConstInfo(U_CARD(q));
        if (U_CONST(q)) { U_KIND(q) = C_KIND(U_CONST(q)); U_ATTR(q) = C_LVATTR(U_CONST(q)) & 0xF; }
    }
    SzModel_Preset(aslot, -1, n);
    wait = 0;
    st = S_LOAD;
}

static void finish_card(const char *how)
{
    char name[96], where[400] = "";
    int card = SzDuel_Xax2New(n), ok = !strcmp(how, "ok");
    double avg = frames ? sum / frames : 0.0;
    unsigned traps = traps_now() - traps0;
    rt_card_name(card, name, sizeof name);
    if (site) crash_where(site, where, sizeof where);
    if (csv) {
        fprintf(csv, "%d,%d,\"%s\",%s,%s,%u,%.2f,%.2f,%.2f,%u,%u,\"%s\",%u\n", n, card, name,
                rc_current_module() ? rc_current_module() : "-", how, frames, worst, avg, vu1_max, traps, traps_peak,
                where, vu1_interp_runs - interp0);
        fflush(csv);
    }
    swept++;
    if (!ok || worst > 25.0 || traps_peak > 1500) {
        flagged++;
        issue_note("ANIMATION n %d, %s (card %d): %s; %u frames, worst frame %.1f ms, average %.1f ms, VU1 up to %.1f ms "
                   "a frame, float traps %u (up to %u in 30 frames)%s%s", n, name, card, how, frames, worst, avg, vu1_max,
                   traps, traps_peak, where[0] ? ", most at " : "", where);
    }
    hw_log(2, "animsweep: n %d %s: %s, %u frames, worst %.1f ms, average %.1f ms, float traps %u", n, name, how, frames,
           worst, avg, traps);
    if (nlist) li++; else n++;
    st = S_PRESET;
}

void animsweep_tick(void)
{
    double now;
    if (st == S_OFF) return;
    if (st < 0) {
        const char *e = getenv("DOTR_ANIM_SWEEP");
        if (e && strchr(e, ',')) {
            const char *c = e;
            while (*c && nlist < (int)(sizeof list / sizeof list[0])) {
                int v = atoi(c);
                if (v >= 0) list[nlist++] = v;
                c = strchr(c, ',');
                if (!c) break;
                c++;
            }
            if (!nlist) { st = S_OFF; return; }
            hw_log(2, "animsweep: the battle animations of %d listed card list entries", nlist);
        } else {
            if (!e || sscanf(e, "%d-%d", &from, &to) != 2 || from < 0 || to < from) { st = S_OFF; return; }
            n = from;
            hw_log(2, "animsweep: the battle animations of card list entries %d-%d", from, to);
        }
        st = S_WAIT_MODE;
    }
    now = rt_seconds();
    switch (st) {
    case S_WAIT_MODE:
        if (SzGame_GetMode(0) != 5) { wait = 0; break; }
        if (++wait < 120) break;   /* the preview's own setup: field, leaders, battle entries */
        aslot = SzDuel_GetUnitModelID(0, 0);
        dslot = SzDuel_GetUnitModelID(1, 0);
        csv = (FILE *)rt_open_logfile("DotR-PC-animsweep", "csv");
        if (csv) {
            fprintf(csv, "n,card,name,module,result,frames,worst_frame_ms,avg_frame_ms,vu1_ms_max_frame,float_traps,"
                         "traps_peak_30_frames,traps_most_at,vu1_interpreted_programs\n");
            fflush(csv);
        }
        hw_log(2, "animsweep: attacker model slot %d, defender model slot %d", aslot, dslot);
        st = S_PRESET;
        /* fall through */
    case S_PRESET:
        start_card();
        break;
    case S_LOAD:
        if (++wait > LOAD_MAX) { measure_reset(); finish_card("no-model"); break; }
        if (SzModel_IsModelLoading(aslot)) break;
        {
            void *q = SzDuel_GetCardInfo(-1, aslot);
            int ld = SzModel_Load(aslot, -1, n, 1);
            if (ld && q && U_CONST(q)) {   /* 1: from the disc's archive (0: a loose development file) */
                SzBattle_Entry(U_TEAM(q), (U_TEAM(q) << 8) | U_SLOT(q));
                SzDuel_SetBusyFlag(U_TEAM(q), U_SLOT(q), 0);
                SzDuel_SetUnitCtlModeM(-1, aslot, 7);
                SzDuel_SetUnitCtlRateM(-1, aslot, 1, 0);
            }
        }
        wait = 0;
        done_frames = 0;
        st = S_READY;
        break;
    case S_READY:
        if (++wait > LOAD_MAX) { measure_reset(); finish_card("not-ready"); break; }
        /* loaded and booked (SzModel_IsModelReady stays 0 for a model the preview loads) */
        if (SzModel_IsModelLoading(aslot) || !SzModel_IsModelStandby(aslot)) { done_frames = 0; break; }
        if (++done_frames < SETTLE) break;
        /* as SzDuel_Act starts side 0's battle (its state 3) */
        SzEffect_SetPointLightForMonster(0);
        SzEffect_SetPointLightForBattle(0);
        SzModel_SetAnimDirect(dslot, 0);
        SzModel_SetAnimDir(dslot, 1);
        SzText_SleepRequest(4, -1, 1);
        SzModel_BattleSeq(0, 1, 0);
        measure_reset();
        t_last = now;
        st = S_RUN;
        break;
    case S_RUN: {
        double ms = (now - t_last) * 1000.0, v = (gfx_t_vu1 - vu1_0) - (gfx_t_gif_in_vu1 - vg0);
        unsigned sn;
        uintptr_t s;
        t_last = now;
        frames++;
        sum += ms;
        if (ms > worst) worst = ms;
        if (v > vu1_max) vu1_max = v;
        vu1_0 = gfx_t_vu1; vg0 = gfx_t_gif_in_vu1;
        if (++win_frames >= 30) {
            unsigned t = traps_now();
            if (t - traps_window > traps_peak) traps_peak = t - traps_window;
            traps_window = t;
            win_frames = 0;
        }
        s = ee_fp_top_site(&sn);   /* the busiest place in the busiest frame */
        if (s && sn > site_n) { site = s; site_n = sn; }
        if (frames > 10 && SzView_InqRequest(0, 1) == NULL && SzEffect_IsUse2(1, -1) == 0) {
            if (++done_frames >= 2) finish_card("ok");
        } else {
            done_frames = 0;
            if (frames > RUN_MAX) finish_card("timeout");
        }
        break;
    }
    case S_DONE:
        hw_log(2, "animsweep: done, %u animations, %u flagged (Logs\\DotR-PC-issues.txt)", swept, flagged);
        if (csv) fclose(csv);
        csv = NULL;
        st = S_OFF;
        rt_exit(0);
        break;
    }
}
#endif
