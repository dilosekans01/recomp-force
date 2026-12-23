/* pica_vsjit.h (pica_sw.c, on the Switch): the game's vertex shaders as AArch64 code, made at run time.
 *
 * The Switch shades every vertex on its processor (its OpenGL runs no PICA vertex shaders, pica_gl.c): about 50,000 a frame
 * in a Federation Force mission. pica_sw.c's batches (vb_run) take each instruction apart once for eight or sixteen
 * vertices and move its sources through arrays, which was still a fifth of the GX thread's time and most of its two
 * helpers' (2026-12-20, in Eden). Here each program the game uploads becomes a function that shades one vertex.
 *
 * Its temporaries and outputs live in NEON registers for the whole program, and so do the inputs it reads more than
 * once, as many as there are registers for (21: v3, v8-v15, v18-v29), the most used first; the rest stay in the
 * vertex's block in memory (inputs, temporaries, outputs). A source with no swizzle and no minus sign is read where it
 * is; a write of one component is one instruction; an instruction writing all four of a register's components computes
 * into it. The program is compiled twice: once to count each register's uses, once with the registers given out. The
 * first version (2026-12-20) kept every register in memory, loading the sources and storing each result under its
 * mask: on the console (2026-12-21) the code itself was over a quarter of the GX thread's time in play, at about 13
 * of the processor's cycles for each PICA instruction. PWR_VS_JIT_MEM=1: every register in memory, as then.
 *
 * The temporaries and outputs the program uses start at 0 here (their registers are zeroed, those in memory too), so
 * the caller clears the block only once for a batch of vertices (the inputs a draw does not set stay 0 there).
 *
 * The results are vs_run's to the bit: the same operations in the same order (products where either side is 0 are 0, no
 * fused multiply-adds, dot products added up x, y, z, w), the same flow (CALL, IF, LOOP and BREAK as vs_run's nested
 * runs, jumps within one), the uniforms read as the vertex runs. PWR_VS_CHECK=1 shades every vertex with vs_run too
 * and counts the differences (DST, EX2, LG2 and LITP call vs_run's own C). A program with a jump into another block or
 * loops three deep is left to vb_run.
 *
 * Programs are kept by their entry point and the words they read (the game uploads one program over another some 40
 * times a frame: each upload looks the program up again by a hash of those words). The code goes to libnx's JIT buffer
 * (nx.c: rf_nx_jit_put). PWR_VS_NO_JIT=1: vb_run.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void (*VjFn)(void *st, const void *cf, const uint32_t *regs, const void *swz_tab, const void *dmask, const void *ones);

/* registers: x0 the vertex's block (inputs at 0, temporaries at 256, outputs at 512, the calls' at 768, d8-d15 kept at 832), x1 the float uniforms, x2 the PICA
   registers, x3 the swizzle patterns, x4 the write masks, x5 four 1.0s; w12 a0.x, w13 a0.y, w14 aL, w15 cmp.x, w6
   cmp.y, w7/w8 and w16/w17 two loops' counts and steps, w9-w11 scratch (all the caller's: nothing to save); v0-v2 the
   sources loaded or swizzled, v4 a result, v5-v7, v16, v17 scratch, v30 the 1.0s; the PICA's registers kept in v3,
   v8-v15 and v18-v29 (v8-v15's low halves are the caller's: saved on the stack when used) */
enum { VJ_ST = 0, VJ_CF = 1, VJ_RG = 2, VJ_SW = 3, VJ_MK = 4, VJ_ON = 5 };
enum { VJ_A0X = 12, VJ_A0Y = 13, VJ_AL = 14, VJ_CX = 15, VJ_CY = 6 };
/* the PICA's registers by number here: 0-15 the inputs, 16-31 the temporaries (as the instructions' sources name them),
   32-47 the outputs */
#define VJ_NP 48
static const uint8_t vj_pool[] = { 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 3, 8, 9, 10, 11, 12, 13, 14, 15 };

#define VJ_MAXLAB 8192
#define VJ_MAXFIX 16384
typedef struct {
    uint32_t *c; uint32_t n, cap; int bad;
    int32_t lab[VJ_MAXLAB]; int nlab;
    uint32_t fix_at[VJ_MAXFIX]; int32_t fix_lab[VJ_MAXFIX]; uint8_t fix_kind[VJ_MAXFIX]; int nfix;
    const uint32_t *pw, *sw;
    uint32_t used[(4096 + 128) / 32];   /* the words it read: program 0-4095, swizzles 4096- */
    int loops, exitl;
    const char *why;                    /* why it was left to vb_run */
    int pass;                           /* 0: counting each register's uses (every register in memory), 1: the code */
    uint32_t uses[VJ_NP];
    int8_t reg[VJ_NP];                  /* the NEON register holding it, -1: its place in the block */
    int saved;                          /* v8-v15 used: their low halves on the stack */
} VJ;

static void vj_w(VJ *j, uint32_t w) { if (j->n < j->cap) j->c[j->n++] = w; else { j->bad = 1; j->why = "too long"; } }
static void vj_no(VJ *j, const char *why) { if (!j->bad) j->why = why; j->bad = 1; }
static int vj_label(VJ *j) { if (j->nlab >= VJ_MAXLAB) { vj_no(j, "labels"); return 0; } j->lab[j->nlab] = -1; return j->nlab++; }
static void vj_bind(VJ *j, int l) { j->lab[l] = (int32_t)j->n; }
static int vj_label_at(VJ *j, uint32_t at) { const int l = vj_label(j); j->lab[l] = (int32_t)at; return l; }
static void vj_fix(VJ *j, int l, int kind) {
    if (j->nfix >= VJ_MAXFIX) { vj_no(j, "branches"); return; }
    j->fix_at[j->nfix] = j->n; j->fix_lab[j->nfix] = l; j->fix_kind[j->nfix++] = (uint8_t)kind;
}
static void vj_b(VJ *j, int l) { vj_fix(j, l, 0); vj_w(j, 0x14000000u); }   /* B label */
static int vj_resolve(VJ *j) {
    for (int i = 0; i < j->nfix; i++) {
        const int32_t t = j->lab[j->fix_lab[i]];
        if (t < 0) return -1;
        const int32_t off = t - (int32_t)j->fix_at[i];
        j->c[j->fix_at[i]] |= (uint32_t)off & 0x3ffffffu;
    }
    return 0;
}
static void vj_use(VJ *j, uint32_t w) { j->used[w >> 5] |= 1u << (w & 31); }

/* ---- instructions ---- */
static void vj_ldrq(VJ *j, int vt, int xn, uint32_t off) { vj_w(j, 0x3DC00000u | (off / 16) << 10 | (uint32_t)xn << 5 | (uint32_t)vt); }
static void vj_strq(VJ *j, int vt, int xn, uint32_t off) { vj_w(j, 0x3D800000u | (off / 16) << 10 | (uint32_t)xn << 5 | (uint32_t)vt); }
static void vj_3(VJ *j, uint32_t op, int d, int n, int m) { vj_w(j, op | (uint32_t)m << 16 | (uint32_t)n << 5 | (uint32_t)d); }
static void vj_2(VJ *j, uint32_t op, int d, int n) { vj_w(j, op | (uint32_t)n << 5 | (uint32_t)d); }
#define VJ_FADD   0x4E20D400u   /* .4s */
#define VJ_FMUL   0x6E20DC00u
#define VJ_FCMGE  0x6E20E400u
#define VJ_FCMGT  0x6EA0E400u
#define VJ_AND    0x4E201C00u   /* .16b */
#define VJ_BIC    0x4E601C00u
#define VJ_ORR    0x4EA01C00u
#define VJ_BSL    0x6E601C00u
#define VJ_BIT    0x6EA01C00u
#define VJ_TBL    0x4E000000u
#define VJ_FNEG   0x6EA0F800u
#define VJ_FRINTM 0x4E219800u
#define VJ_FCMEQZ 0x4EA0D800u
#define VJ_SFADD  0x1E202800u   /* scalar s */
#define VJ_SFDIV  0x1E201800u
#define VJ_SFSQRT 0x1E21C000u
#define VJ_FCMP   0x1E202000u
#define VJ_FCVTZS 0x1E380000u   /* w <- s */
static void vj_dupv(VJ *j, int d, int n, int k) { vj_w(j, 0x4E000400u | (uint32_t)(k << 3 | 4) << 16 | (uint32_t)n << 5 | (uint32_t)d); }   /* DUP vd.4s, vn.s[k] */
static void vj_dups(VJ *j, int d, int n, int k) { vj_w(j, 0x5E000400u | (uint32_t)(k << 3 | 4) << 16 | (uint32_t)n << 5 | (uint32_t)d); }   /* DUP sd, vn.s[k] */
static void vj_ldrw(VJ *j, int wt, int xn, uint32_t off) { vj_w(j, 0xB9400000u | (off / 4) << 10 | (uint32_t)xn << 5 | (uint32_t)wt); }
static void vj_movw(VJ *j, int d, int m) { vj_w(j, 0x2A0003E0u | (uint32_t)m << 16 | (uint32_t)d); }        /* MOV wd, wm */
static void vj_movz(VJ *j, int d, uint32_t imm) { vj_w(j, 0x52800000u | imm << 5 | (uint32_t)d); }        /* MOV wd, #imm */
static void vj_not1(VJ *j, int d, int n) { vj_w(j, 0x52000000u | (uint32_t)n << 5 | (uint32_t)d); }      /* EOR wd, wn, #1 */
static void vj_cset(VJ *j, int d, int cond) { vj_w(j, 0x1A9F07E0u | (uint32_t)(cond ^ 1) << 12 | (uint32_t)d); }
static void vj_skip_cbz(VJ *j, int nz, int rt) { vj_w(j, (nz ? 0x35000000u : 0x34000000u) | 2u << 5 | (uint32_t)rt); }   /* CB(N)Z wt, past the next */
static void vj_skip_tbz(VJ *j, int nz, int rt, uint32_t bit) { vj_w(j, (nz ? 0x37000000u : 0x36000000u) | bit << 19 | 2u << 5 | (uint32_t)rt); }

static void vj_ins(VJ *j, int d, int k, int n, int m) { vj_w(j, 0x6E000400u | (uint32_t)(k << 3 | 4) << 16 | (uint32_t)m << 13 | (uint32_t)n << 5 | (uint32_t)d); }   /* INS vd.s[k], vn.s[m] */
static void vj_faddp(VJ *j, int d, int n) { vj_w(j, 0x7E30D800u | (uint32_t)n << 5 | (uint32_t)d); }   /* FADDP sd, vn.2s: x + y */
static void vj_movi0(VJ *j, int d) { vj_w(j, 0x6F00E400u | (uint32_t)d); }                         /* MOVI vd.2d, #0 */
/* a register's place in the vertex's block, and a destination's number here */
static uint32_t vj_off(int p) { return p < 32 ? (uint32_t)p * 16 : 512 + (uint32_t)(p - 32) * 16; }
static int vj_dp(uint32_t dest) { return dest < 0x10 ? 32 + (int)dest : (int)(dest & 0x1f); }

/* a source: the NEON register it is in, or v[vd] it was loaded or swizzled into (the register or uniform; a0.x, a0.y or
   aL added for relative ones: four 1.0s outside the 96; swizzled, negated) */
static int vj_src(VJ *j, int vd, uint32_t idx, uint32_t sel, uint32_t neg, uint32_t rel) {
    int r = vd;
    if (idx < 0x20) {
        if (j->pass == 0) j->uses[idx]++;
        if (j->reg[idx] >= 0) r = j->reg[idx]; else vj_ldrq(j, vd, VJ_ST, idx * 16);
    } else if (!rel) vj_ldrq(j, vd, VJ_CF, (idx - 0x20) * 16);
    else {
        const uint32_t wr = rel == 1 ? VJ_A0X : rel == 2 ? VJ_A0Y : VJ_AL;
        vj_w(j, 0x11000000u | (idx - 0x20) << 10 | wr << 5 | 10u);          /* ADD w10, wr, #i */
        vj_w(j, 0x8B205000u | 10u << 16 | 1u << 5 | 11u);                   /* ADD x11, x1, w10, UXTW #4 */
        vj_w(j, 0x7100001Fu | 96u << 10 | 10u << 5);                        /* CMP w10, #96 */
        vj_w(j, 0x9A800000u | 5u << 16 | 3u << 12 | 11u << 5 | 11u);         /* CSEL x11, x11, x5, LO */
        vj_ldrq(j, vd, 11, 0);
    }
    if (sel != 0x1b) {
        if (sel == 0x00 || sel == 0x55 || sel == 0xaa || sel == 0xff) vj_dupv(j, vd, r, (int)(sel & 3));
        else { vj_ldrq(j, 16, VJ_SW, sel * 16); vj_3(j, VJ_TBL, vd, r, 16); }
        r = vd;
    }
    if (neg) { vj_2(j, VJ_FNEG, vd, r); r = vd; }
    return r;
}
/* vs_mul (d neither a nor b) */
static void vj_mul(VJ *j, int d, int a, int b) {
    vj_3(j, VJ_FMUL, d, a, b); vj_2(j, VJ_FCMEQZ, 5, a); vj_2(j, VJ_FCMEQZ, 6, b); vj_3(j, VJ_ORR, 5, 5, 6); vj_3(j, VJ_BIC, d, d, 5);
}
/* where an instruction's result is made: in the destination's own register when it writes all of it and reads it in
   none of its sources (a, b, c: the sources' registers, -1 for none), else in v4 for vj_put */
static int vj_target(VJ *j, uint32_t dest, uint32_t mask, int a, int b, int c) {
    const int r = j->reg[vj_dp(dest)];
    return mask == 0xf && r >= 0 && r != a && r != b && r != c ? r : 4;
}
/* vs_put: v[v] into the destination under the mask (a register's own one, or its place in the block) */
static void vj_put(VJ *j, uint32_t dest, uint32_t mask, int v) {
    if (!mask) return;
    const int p = vj_dp(dest), r = j->reg[p];
    if (j->pass == 0) j->uses[p]++;
    if (r >= 0) {
        if (mask == 0xf) { if (v != r) vj_3(j, VJ_ORR, r, v, v); }
        else if (!(mask & (mask - 1))) { const int k = mask == 8 ? 0 : mask == 4 ? 1 : mask == 2 ? 2 : 3; vj_ins(j, r, k, v, k); }
        else { vj_ldrq(j, 17, VJ_MK, mask * 16); vj_3(j, VJ_BIT, r, v, 17); }
        return;
    }
    const uint32_t off = vj_off(p);
    if (mask == 0xf) { vj_strq(j, v, VJ_ST, off); return; }
    vj_ldrq(j, 7, VJ_ST, off); vj_ldrq(j, 17, VJ_MK, mask * 16); vj_3(j, VJ_BIT, 7, v, 17); vj_strq(j, 7, VJ_ST, off);
}
/* lane 0 of v[s] into every component under the mask (a dot product's or reciprocal's one value) */
static void vj_put_s(VJ *j, uint32_t dest, uint32_t mask, int s) {
    if (!mask) return;
    const int r = j->reg[vj_dp(dest)];
    if (r >= 0 && !(mask & (mask - 1))) { vj_ins(j, r, mask == 8 ? 0 : mask == 4 ? 1 : mask == 2 ? 2 : 3, s, 0); return; }
    if (r >= 0 && mask == 0xf) { vj_dupv(j, r, s, 0); return; }
    vj_dupv(j, 4, s, 0); vj_put(j, dest, mask, 4);
}
/* DST, EX2, LG2 and LITP: vs_run's own C (the vertex's block from 768: a, b, the result, cmp.x and cmp.y), called with
   the code's registers kept on the stack */
static void vj_h_dst(float *st) { st[200] = 1; st[201] = pmul(st[193], st[197]); st[202] = st[194]; st[203] = st[199]; }
static void vj_h_ex2(float *st) { const float t = exp2f(st[192]); st[200] = st[201] = st[202] = st[203] = t; }
static void vj_h_lg2(float *st) { const float t = log2f(st[192]); st[200] = st[201] = st[202] = st[203] = t; }
static void vj_h_litp(float *st) {
    const float ax = st[192], ay = st[193], az = st[194], aw = st[195];
    st[200] = fmaxf(ax, 0); st[201] = fmaxf(ay, 0); st[202] = az; st[203] = fminf(fmaxf(aw, -127.9961f), 127.9961f);
    int c[2] = { ax >= 0, ay >= 0 }; memcpy(st + 204, c, sizeof c);
}
static void vj_stp(VJ *j, uint32_t base, int t1, int t2, uint32_t off) { vj_w(j, base | (off / 8) << 15 | (uint32_t)t2 << 10 | 31u << 5 | (uint32_t)t1); }
/* the registers kept in NEON registers to their places in the block (temporaries and outputs: the inputs never
   change), or all of them back (around a call: the C may change any of them) */
static void vj_spill(VJ *j, int back) {
    for (int p = 0; p < VJ_NP; p++) {
        const int r = j->reg[p];
        if (r < 0) continue;
        if (back) vj_ldrq(j, r, VJ_ST, vj_off(p));
        else if (p >= 16) vj_strq(j, r, VJ_ST, vj_off(p));
    }
}
/* a and b: the sources' registers (b -1: none); the result in v4 after */
static void vj_call(VJ *j, void (*fn)(float *), int litp, int a, int b) {
    static const int keep[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 13, 14, 15, 16, 17, 30 };
    vj_strq(j, a, VJ_ST, 768); if (b >= 0) vj_strq(j, b, VJ_ST, 784);
    vj_spill(j, 0);
    vj_w(j, 0xD10203FFu);                                                        /* SUB sp, sp, #128 */
    for (int i = 0; i < 16; i += 2) vj_stp(j, 0xA9000000u, keep[i], keep[i + 1], (uint32_t)i * 8);   /* STP */
    const uint64_t at = (uint64_t)(uintptr_t)fn;
    vj_w(j, 0xD2800000u | (uint32_t)(at & 0xffff) << 5 | 9u);                        /* MOVZ x9 */
    for (uint32_t hw = 1; hw < 4; hw++) vj_w(j, 0xF2800000u | hw << 21 | (uint32_t)(at >> (16 * hw) & 0xffff) << 5 | 9u);   /* MOVK x9 */
    vj_w(j, 0xD63F0120u);                                                        /* BLR x9 (x0: the block) */
    for (int i = 0; i < 16; i += 2) vj_stp(j, 0xA9400000u, keep[i], keep[i + 1], (uint32_t)i * 8);   /* LDP */
    vj_w(j, 0x910203FFu);                                                        /* ADD sp, sp, #128 */
    vj_spill(j, 1);
    vj_ldrq(j, 30, VJ_ON, 0); vj_ldrq(j, 4, VJ_ST, 800);
    if (litp) { vj_ldrw(j, VJ_CX, VJ_ST, 816); vj_ldrw(j, VJ_CY, VJ_ST, 820); }
}
static void vj_arith(VJ *j, uint32_t pc) {
    const uint32_t ins = j->pw[pc], op = ins >> 26;
    if (op == 0x13) {   /* MOV (a third of the game's instructions, most swizzled into some components) */
        const uint32_t di = ins & 0x7f, d = j->sw[di], rel = (ins >> 19) & 3, dest = (ins >> 21) & 0x1f, mask = d & 0xf;
        const uint32_t idx = (ins >> 12) & 0x7f, sel = (d >> 5) & 0xff, neg = (d >> 4) & 1;
        vj_use(j, 4096 + di);
        if (!mask) return;
        const int p = vj_dp(dest), r = j->reg[p];
        if (mask != 0xf) {   /* each component it writes from its own lane of the source, as it is (negated first) */
            int s = vj_src(j, 0, idx, 0x1b, 0, rel);
            if (neg) { vj_2(j, VJ_FNEG, 0, s); s = 0; }
            else if (s == r && (mask & (mask - 1))) { vj_3(j, VJ_ORR, 0, s, s); s = 0; }   /* (its own register, two lanes or more: the lanes as they were) */
            int t = r;
            if (j->pass == 0) j->uses[p]++;
            if (r < 0) { t = 7; vj_ldrq(j, 7, VJ_ST, vj_off(p)); }
            for (int c = 0; c < 4; c++) if (mask & (8u >> c)) vj_ins(j, t, c, s, (int)(sel >> (6 - 2 * c)) & 3);
            if (r < 0) vj_strq(j, 7, VJ_ST, vj_off(p));
            return;
        }
        const int a = vj_src(j, r >= 0 ? r : 0, idx, sel, neg, rel);   /* all four: swizzled straight into its register */
        vj_put(j, dest, mask, a);
        return;
    }
    if (op >= 0x30) {   /* MAD, MADI */
        const int madi = op < 0x38; const uint32_t di = ins & 0x1f, d = j->sw[di], rel = (ins >> 22) & 3;
        vj_use(j, 4096 + di);
        const int a = vj_src(j, 0, (ins >> 17) & 0x1f, (d >> 5) & 0xff, (d >> 4) & 1, 0);
        const int b = vj_src(j, 1, madi ? (ins >> 12) & 0x1f : (ins >> 10) & 0x7f, (d >> 14) & 0xff, (d >> 13) & 1, madi ? 0 : rel);
        const int c = vj_src(j, 2, madi ? (ins >> 5) & 0x7f : (ins >> 5) & 0x1f, (d >> 23) & 0xff, (d >> 22) & 1, madi ? rel : 0);
        const uint32_t dest = (ins >> 24) & 0x1f, mask = d & 0xf;
        const int t = vj_target(j, dest, mask, a, b, c);
        vj_mul(j, t, a, b); vj_3(j, VJ_FADD, t, t, c);
        if (t == 4) vj_put(j, dest, mask, 4);
        return;
    }
    if (op < 0x20 && !(0x0f0cffffu >> op & 1)) return;   /* (vs_run does nothing for these) */
    const uint32_t di = ins & 0x7f, d = j->sw[di], rel = (ins >> 19) & 3; const int inv = op >= 0x18 && op <= 0x1b;
    vj_use(j, 4096 + di);
    const int a = vj_src(j, 0, inv ? (ins >> 14) & 0x1f : (ins >> 12) & 0x7f, (d >> 5) & 0xff, (d >> 4) & 1, inv ? 0 : rel);
    int b = -1;
    if (op != 0x0b && op != 0x0e && op != 0x0f && op != 0x12 && op != 0x13 && op != 0x05 && op != 0x06 && op != 0x07)
        b = vj_src(j, 1, inv ? (ins >> 7) & 0x7f : (ins >> 7) & 0x1f, (d >> 14) & 0xff, (d >> 13) & 1, inv ? rel : 0);
    const uint32_t dest = (ins >> 21) & 0x1f, mask = d & 0xf;
    int t = vj_target(j, dest, mask, a, b, -1);
    switch (op) {
    case 0x00: vj_3(j, VJ_FADD, t, a, b); break;
    case 0x01: case 0x02: case 0x03: case 0x18:   /* DP3, DP4, DPH, DPHI: x + y, + z, + w (DPH: b's w as it is) */
        vj_mul(j, 4, a, b);
        vj_faddp(j, 5, 4);
        vj_dups(j, 6, 4, 2); vj_3(j, VJ_SFADD, 5, 5, 6);
        if (op == 0x02) { vj_dups(j, 6, 4, 3); vj_3(j, VJ_SFADD, 5, 5, 6); }
        else if (op != 0x01) { vj_dups(j, 6, b, 3); vj_3(j, VJ_SFADD, 5, 5, 6); }
        vj_put_s(j, dest, mask, 5); return;
    case 0x08: vj_mul(j, t, a, b); break;
    case 0x09: case 0x1a: vj_3(j, VJ_FCMGE, 5, a, b); vj_3(j, VJ_AND, t, 5, 30); break;   /* SGE: a >= b */
    case 0x0a: case 0x1b: vj_3(j, VJ_FCMGT, 5, b, a); vj_3(j, VJ_AND, t, 5, 30); break;   /* SLT: b > a */
    case 0x0b: vj_2(j, VJ_FRINTM, t, a); break;
    case 0x0c: vj_3(j, VJ_FCMGT, 5, a, b); vj_3(j, VJ_BSL, 5, a, b); t = 5; break;      /* MAX: a > b ? a : b */
    case 0x0d: vj_3(j, VJ_FCMGT, 5, b, a); vj_3(j, VJ_BSL, 5, a, b); t = 5; break;      /* MIN: a < b ? a : b */
    case 0x0e: vj_3(j, VJ_SFDIV, 5, 30, a); vj_put_s(j, dest, mask, 5); return;        /* RCP: 1 / a.x */
    case 0x0f: vj_2(j, VJ_SFSQRT, 5, a); vj_3(j, VJ_SFDIV, 5, 30, 5); vj_put_s(j, dest, mask, 5); return;   /* RSQ: 1 / sqrt(a.x) */
    case 0x12:   /* MOVA: (int) a.x, a.y */
        if (mask & 8) vj_2(j, VJ_FCVTZS, VJ_A0X, a);
        if (mask & 4) { vj_dups(j, 5, a, 1); vj_2(j, VJ_FCVTZS, VJ_A0Y, 5); }
        return;
    case 0x13: t = a; break;   /* MOV */
    case 0x04: case 0x19: vj_call(j, vj_h_dst, 0, a, b); t = 4; break;
    case 0x05: vj_call(j, vj_h_ex2, 0, a, -1); t = 4; break;
    case 0x06: vj_call(j, vj_h_lg2, 0, a, -1); t = 4; break;
    case 0x07: vj_call(j, vj_h_litp, 1, a, -1); t = 4; break;
    default: {                 /* CMP: x and y as cmp_op */
        static const int cc[6] = { 0 /* EQ */, 1 /* NE */, 4 /* MI */, 9 /* LS */, 12 /* GT */, 10 /* GE */ };
        const uint32_t ox = (ins >> 24) & 7, oy = (ins >> 21) & 7;
        if (ox < 6) { vj_3(j, VJ_FCMP, 0, a, b); vj_cset(j, VJ_CX, cc[ox]); } else vj_movz(j, VJ_CX, 0);
        if (oy < 6) { vj_dups(j, 5, a, 1); vj_dups(j, 6, b, 1); vj_3(j, VJ_FCMP, 0, 5, 6); vj_cset(j, VJ_CY, cc[oy]); } else vj_movz(j, VJ_CY, 0);
        return; }
    }
    if (t == 4 || t == 5 || t == a) vj_put(j, dest, mask, t);   /* (else it was made in the destination's register) */
}
static void vj_cond(VJ *j, uint32_t ins) {   /* w9 = cond_ok */
    const uint32_t refx = (ins >> 25) & 1, refy = (ins >> 24) & 1, op = (ins >> 22) & 3;
    if (op != 3) { if (refx) vj_movw(j, 10, VJ_CX); else vj_not1(j, 10, VJ_CX); }
    if (op != 2) { if (refy) vj_movw(j, 11, VJ_CY); else vj_not1(j, 11, VJ_CY); }
    if (op == 0) vj_w(j, 0x2A000000u | 11u << 16 | 10u << 5 | 9u);        /* ORR w9, w10, w11 */
    else if (op == 1) vj_w(j, 0x0A000000u | 11u << 16 | 10u << 5 | 9u);   /* AND w9, w10, w11 */
    else vj_movw(j, 9, op == 2 ? 10 : 11);
}
static void vj_bool(VJ *j) { vj_ldrw(j, 9, VJ_RG, 0x2B0 * 4); }   /* w9 = the bool uniforms */

/* vs_run(pc, end, depth): a return of 0 falls through past the code, 1 (END) goes to exitl, 2 (BREAK) to brk */
static void vj_range(VJ *j, uint32_t pc, uint32_t end, int depth, int brk) {
    if (j->bad) return;
    if (depth > 8) { vj_b(j, j->exitl); return; }
    const int endl = vj_label(j);
    int32_t *pos = (int32_t *)malloc(4096 * sizeof *pos);   /* each instruction's code at this level */
    if (!pos) { vj_no(j, "memory"); return; }
    memset(pos, 0xff, 4096 * sizeof *pos);
    struct { uint32_t t; int lab, done; } fw[64]; int nfw = 0;   /* jumps ahead at this level */
    while (pc < end && pc < 4096 && !j->bad) {
        for (int k = 0; k < nfw; k++) if (!fw[k].done && fw[k].t == pc) { vj_bind(j, fw[k].lab); fw[k].done = 1; }
        pos[pc] = (int32_t)j->n;
        vj_use(j, pc);
        const uint32_t ins = j->pw[pc], op = ins >> 26;
        if (op < 0x20 || op >= 0x2e) { vj_arith(j, pc); pc++; continue; }
        const uint32_t dst = (ins >> 10) & 0xfff, num = ins & 0xff;
        switch (op) {
        case 0x22: case 0x20: {   /* END, BREAK: what follows is reached only by a jump */
            vj_b(j, op == 0x22 ? j->exitl : brk);
            int ahead = 0; for (int k = 0; k < nfw; k++) if (!fw[k].done) ahead = 1;
            if (!ahead) goto out;
            pc++; break;
        }
        case 0x23: vj_cond(j, ins); vj_skip_cbz(j, 0, 9); vj_b(j, brk); pc++; break;   /* BREAKC */
        case 0x24: case 0x25: case 0x26: {   /* CALL, CALLC, CALLU: a BREAK in it ends the call */
            const int after = vj_label(j);
            if (op == 0x25) { vj_cond(j, ins); vj_skip_cbz(j, 1, 9); vj_b(j, after); }
            else if (op == 0x26) { vj_bool(j); vj_skip_tbz(j, 1, 9, (ins >> 22) & 15); vj_b(j, after); }
            vj_range(j, dst, dst + num, depth + 1, after);
            vj_bind(j, after); pc++; break;
        }
        case 0x27: case 0x28: {   /* IFU, IFC */
            if (dst <= pc) { vj_no(j, "an IF backwards"); break; }
            const int els = vj_label(j), after = vj_label(j);
            if (op == 0x27) { vj_bool(j); vj_skip_tbz(j, 1, 9, (ins >> 22) & 15); vj_b(j, els); }
            else { vj_cond(j, ins); vj_skip_cbz(j, 1, 9); vj_b(j, els); }
            vj_range(j, pc + 1, dst, depth + 1, brk);
            vj_b(j, after);
            vj_bind(j, els);
            vj_range(j, dst, dst + num, depth + 1, brk);
            vj_bind(j, after);
            pc = dst + num; break;
        }
        case 0x29: {   /* LOOP: aL = init; count + 1 times [pc + 1, dst], aL += step after each */
            if (dst < pc) { vj_no(j, "a LOOP backwards"); break; }
            if (j->loops >= 2) { vj_no(j, "loops three deep"); break; }
            const uint32_t rc = j->loops ? 16 : 7, rs = j->loops ? 17 : 8; j->loops++;
            const int top = vj_label(j), done = vj_label(j);
            vj_ldrw(j, 9, VJ_RG, (0x2B1 + ((ins >> 22) & 3)) * 4);
            vj_w(j, 0x53000000u | 8u << 16 | 15u << 10 | 9u << 5 | VJ_AL);   /* UBFX w14, w9, #8, #8 */
            vj_w(j, 0x53000000u | 0u << 16 | 7u << 10 | 9u << 5 | rc);       /* UBFX wc, w9, #0, #8 */
            vj_w(j, 0x13000000u | 16u << 16 | 23u << 10 | 9u << 5 | rs);     /* SBFX ws, w9, #16, #8 */
            vj_bind(j, top);
            vj_range(j, pc + 1, dst + 1, depth + 1, done);
            vj_w(j, 0x0B000000u | rs << 16 | (uint32_t)VJ_AL << 5 | VJ_AL);   /* ADD w14, w14, ws */
            vj_skip_cbz(j, 1, (int)rc); vj_b(j, done);                       /* the last: out */
            vj_w(j, 0x51000000u | 1u << 10 | rc << 5 | rc);                  /* SUB wc, wc, #1 */
            vj_b(j, top);
            vj_bind(j, done);
            j->loops--;
            pc = dst + 1; break;
        }
        case 0x2c: case 0x2d: {   /* JMPC, JMPU: within this level */
            int l;
            if (dst >= end || dst >= 4096) l = endl;
            else if (dst <= pc) { if (pos[dst] < 0) { vj_no(j, "a jump back into a block"); break; } l = vj_label_at(j, (uint32_t)pos[dst]); }
            else {
                int k = 0; while (k < nfw && fw[k].t != dst) k++;
                if (k == nfw) { if (nfw == 64) { vj_no(j, "jumps"); break; } fw[k].t = dst; fw[k].lab = vj_label(j); fw[k].done = 0; nfw++; }
                l = fw[k].lab;
            }
            if (op == 0x2c) { vj_cond(j, ins); vj_skip_cbz(j, 0, 9); vj_b(j, l); }
            else { vj_bool(j); vj_skip_tbz(j, (int)(num & 1), 9, (ins >> 22) & 15); vj_b(j, l); }   /* (taken when the bool is not num's bit) */
            pc++; break;
        }
        default: pc++; break;   /* NOP, EMIT, SETEMIT */
        }
    }
out:
    for (int k = 0; k < nfw; k++) if (!fw[k].done) vj_no(j, "a jump into a block");
    vj_bind(j, endl);
    free(pos);
}
/* the registers given out after the first pass: the temporaries and outputs the program uses, the most used first, then
   the inputs it reads twice or more, while NEON registers are left */
static void vj_alloc(VJ *j) {
    static int mem = -1; if (mem < 0) mem = getenv("PWR_VS_JIT_MEM") != NULL;
    memset(j->reg, -1, sizeof j->reg);
    if (mem) return;
    int ord[VJ_NP], n = 0, k = 0;
    for (int pass = 0; pass < 2; pass++) {
        n = 0;
        for (int p = pass ? 0 : 16; p < (pass ? 16 : VJ_NP); p++) if (j->uses[p] > (pass ? 1u : 0u)) ord[n++] = p;
        for (int a = 1; a < n; a++) for (int b = a; b > 0 && j->uses[ord[b]] > j->uses[ord[b - 1]]; b--) { const int t = ord[b]; ord[b] = ord[b - 1]; ord[b - 1] = t; }
        for (int i = 0; i < n && k < (int)sizeof vj_pool; i++) j->reg[ord[i]] = (int8_t)vj_pool[k++];
    }
}
static void vj_prologue(VJ *j) {
    j->saved = 0;
    for (int p = 0; p < VJ_NP; p++) if (j->reg[p] >= 8 && j->reg[p] <= 15) j->saved = 1;
    if (j->saved) {   /* d8-d15 into the block's last 64 bytes (832-895), not on the stack: Eden at times skips a new
                         program's first instructions (nx.c PWR_VS_JIT_RW), and a stack left moved by half of them crashed it */
        vj_w(j, 0x91000000u | 832u << 10 | 9u);   /* ADD x9, x0, #832; STP d8-d15 there */
        for (int i = 0; i < 8; i += 2) vj_w(j, 0x6D000000u | (uint32_t)(i) << 15 | (uint32_t)(9 + i) << 10 | 9u << 5 | (uint32_t)(8 + i));
    }
    vj_movz(j, VJ_A0X, 0); vj_movz(j, VJ_A0Y, 0); vj_movz(j, VJ_AL, 0); vj_movz(j, VJ_CX, 0); vj_movz(j, VJ_CY, 0);
    vj_ldrq(j, 30, VJ_ON, 0);
    int zero = 0;
    for (int p = 16; p < VJ_NP; p++) {   /* the temporaries and outputs it uses: 0 */
        if (!j->uses[p]) continue;
        if (j->reg[p] >= 0) vj_movi0(j, j->reg[p]);
        else { if (!zero) { vj_movi0(j, 7); zero = 1; } vj_strq(j, 7, VJ_ST, vj_off(p)); }
    }
    for (int p = 0; p < 16; p++) if (j->reg[p] >= 0) vj_ldrq(j, j->reg[p], VJ_ST, vj_off(p));
}
static void vj_epilogue(VJ *j) {
    for (int p = 32; p < VJ_NP; p++) if (j->reg[p] >= 0) vj_strq(j, j->reg[p], VJ_ST, vj_off(p));
    if (j->saved) {
        vj_w(j, 0x91000000u | 832u << 10 | 9u);   /* ADD x9, x0, #832; LDP d8-d15 */
        for (int i = 0; i < 8; i += 2) vj_w(j, 0x6D400000u | (uint32_t)(i) << 15 | (uint32_t)(9 + i) << 10 | 9u << 5 | (uint32_t)(8 + i));
    }
    vj_w(j, 0xD65F03C0u);   /* RET */
}
/* the program at entry: 0, or -1 (j->why) */
static int vj_compile(VJ *j, const uint32_t *prog_words, const uint32_t *swz_words, uint32_t entry) {
    j->pw = prog_words; j->sw = swz_words;
    for (j->pass = 0; j->pass < 2; j->pass++) {
        j->n = 0; j->bad = 0; j->nlab = 0; j->nfix = 0; j->loops = 0; j->why = NULL; memset(j->used, 0, sizeof j->used);
        if (j->pass == 0) { memset(j->uses, 0, sizeof j->uses); memset(j->reg, -1, sizeof j->reg); }
        else vj_alloc(j);
        vj_prologue(j);
        j->exitl = vj_label(j);
        vj_range(j, entry, 4096, 0, j->exitl);
        vj_bind(j, j->exitl);
        vj_epilogue(j);
        if (!j->bad && vj_resolve(j)) vj_no(j, "a label");
        if (j->bad) return -1;
    }
    return 0;
}

/* ---- programs kept ---- */
#define VJ_NR 256
typedef struct { uint32_t entry, nr; uint64_t head, hash; VjFn fn; uint16_t r[VJ_NR][2]; } VjProg;
static uint64_t vj_mix(uint64_t h, uint32_t w) { h ^= w; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
static uint64_t vj_hash_ranges(const VjProg *p, const uint32_t *words) {
    uint64_t h = 0x243F6A8885A308D3ull;
    for (uint32_t i = 0; i < p->nr; i++) for (uint32_t w = p->r[i][0]; w < p->r[i][1]; w++) h = vj_mix(h, words[w]);
    return h;
}
static uint64_t vj_head(const uint32_t *words, uint32_t entry) { return vj_mix(entry, words[entry & 4095]); }

void *rf_nx_jit_put(const void *code, size_t bytes, int reset);   /* nx.c: the code's executable address, NULL without room */
static VJ vj_asm; static uint32_t vj_buf[65536];
static VjProg vj_progs[512]; static int vj_np, vj_dead;
static unsigned vj_made, vj_left, vj_epoch;   /* vj_epoch: how often the code buffer was started over (pica_vsjit4.h) */
/* the function for the program at entry (words: pica_vs_prog, its swizzles after it), NULL for vb_run */
static VjFn vj_get(const uint32_t *words, uint32_t entry) {
    if (vj_dead || entry >= 4096) return NULL;
    const uint64_t head = vj_head(words, entry);
    for (int i = vj_np - 1; i >= 0; i--) {
        const VjProg *p = &vj_progs[i];
        if (p->entry == entry && p->head == head && vj_hash_ranges(p, words) == p->hash) return p->fn;
    }
    VJ *j = &vj_asm; j->c = vj_buf; j->cap = sizeof vj_buf / sizeof vj_buf[0];
    const int ok = vj_compile(j, words, words + 4096, entry) == 0;
    static VjProg np; memset(&np, 0, sizeof np); np.entry = entry; np.head = head;
    for (uint32_t w = 0; w < 4096 + 128; w++) {   /* the words it read, as ranges */
        if (!(j->used[w >> 5] >> (w & 31) & 1)) continue;
        if (np.nr && np.r[np.nr - 1][1] == w) { np.r[np.nr - 1][1]++; continue; }
        if (np.nr == VJ_NR) return NULL;   /* (not kept: looked at again next time) */
        np.r[np.nr][0] = (uint16_t)w; np.r[np.nr][1] = (uint16_t)(w + 1); np.nr++;
    }
    np.hash = vj_hash_ranges(&np, words);
    if (vj_np == 512) { vj_np = 0; vj_epoch++; rf_nx_jit_put(NULL, 0, 1); }   /* (all made again as they come) */
    if (ok) {
        void *at = rf_nx_jit_put(j->c, j->n * 4u, 0);
        if (!at) { vj_np = 0; vj_epoch++; at = rf_nx_jit_put(j->c, j->n * 4u, 1); }   /* full: start over */
        if (!at) { vj_dead = 1; fprintf(stderr, "vsjit: no code buffer: the vertex shaders stay with vb_run\n"); return NULL; }
        np.fn = (VjFn)at;
        if (vj_made++ < 4 || !(vj_made & 63)) fprintf(stderr, "vsjit: program %u at %u: %u bytes of code\n", vj_made, entry, j->n * 4u);
    } else if (vj_left++ < 8) fprintf(stderr, "vsjit: the program at %u stays with vb_run: %s\n", entry, j->why ? j->why : "?");
    vj_progs[vj_np++] = np;
    return np.fn;
}
