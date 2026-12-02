/* vu0.c - VU0 macro mode: COP2 instructions executed one at a time with immediate results (the EE interlocks,
 * so no pipeline is visible to macro-mode code). Same float semantics as VU1 (vu_math.h). */
#include <math.h>
#include <float.h>
#include "vu0.h"
#include "../vu_math.h"

vu0_state vu0;
ee_regs ee;
__declspec(align(16)) u8 vu0_stack[0x10000];
int vu0_depth;
unsigned int vu0_host_csr;

void vu0_reset(void)
{
    memset(&vu0, 0, sizeof vu0);
    vu0.vf[0].f[3] = 1.0f;
    vu0.q = 0x3F800000u;
    vu0.r = 0x3F800000u;
}

#include "vu0_impl.h"

void vu0_cop2(u32 w) { vu0_cop2_k(w); }

u32 vu0_cfc2(u32 reg)
{
    switch (reg) {
    case 16: return vu0.status;
    case 17: return vu0.mac;
    case 18: return vu0.clip;
    case 20: return vu0.r;
    case 21: return vu0.i;
    case 22: return vu0.q;
    case 29: return 0;     /* VPU-STAT: VU0 and VU1 idle */
    default: return reg < 16 ? vu0.vi[reg] : 0;
    }
}

void vu0_ctc2(u32 reg, u32 v)
{
    switch (reg) {
    case 16: vu0.status = (vu0.status & 0x3F) | (v & 0xFC0); break;  /* only the sticky bits are writable */
    case 18: vu0.clip = v & 0xFFFFFF; break;
    case 20: vu0.r = (v & 0x7FFFFF) | 0x3F800000u; break;
    case 21: vu0.i = v; break;
    case 22: vu0.q = v; break;
    case 28: if (v & 2) { /* reset VU0 */ } break;
    default: if (reg >= 1 && reg < 16) vu0.vi[reg] = (u16)v; break;
    }
}
