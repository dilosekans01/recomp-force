/* pica_vsjit4.h (pica_sw.c, on the Switch): the game's vertex shaders four vertices at a time.
 *
 * pica_vsjit.h's code shades one vertex, each of the PICA's registers in a NEON register: a third to half of what the
 * game's programs run are moves and swizzles, and a dot product adds up across one register. Here a NEON register holds
 * one component of one register for four vertices: moves, swizzles and write masks are only names and cost nothing, a dot
 * product is multiplies and adds of whole registers.
 *
 * A program is run once symbolically with its bool and int uniforms as they are (the game's one big program chooses its
 * parts by them; each choice gets code of its own): IFU, CALLU, JMPU and LOOP come out as straight code, both sides of an
 * IFC or CALLC are run and the values chosen by the condition. What is left is a graph of single values (equal ones made
 * once, those no output needs left out), written out in the program's order with the registers given to the values needed
 * soonest. Not for this code (pica_vsjit.h's then): EX2, LG2, LITP, and jumps, BREAKC or END under a vertex's condition.
 *
 * The results are pica_vsjit.h's with these differences: a zero may have the other sign, and "0 times infinity is 0" is
 * seen to only where one side comes from RCP or RSQ. Four vertices with an infinity or a NaN in an output, or a relative
 * uniform outside the 96, are left to pica_vsjit.h's code (the function returns nonzero).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* the block: 16 inputs, then 16 outputs, each 4 components of 4 vertices; d8-d15; values without a register. 0: shaded */
typedef int (*V4Fn)(void *blk, const void *cf);
#define V4_OUT 1024
#define V4_SAVE 2048
#define V4_SPILL 2112
#define V4_MAXSPILL 400
#define V4_BLOCK (V4_SPILL + 16 * V4_MAXSPILL)

enum { O4_IN, O4_UNIF, O4_ZERO, O4_ONE, O4_REL, O4_LEAVES,
       O4_ADD = O4_LEAVES, O4_SUB, O4_CLEAN, O4_MUL, O4_MULZ, O4_MULX, O4_NEG, O4_MAX, O4_MIN, O4_GE, O4_GT, O4_EQ, O4_AND, O4_BIC, O4_ORR,
       O4_NOT, O4_SEL, O4_FLR, O4_DIV, O4_SQRT, O4_F2I };
#define V4_MAXN 6000
#define V4_HASH 16384
typedef struct { uint8_t op, comp, inf; uint8_t idx; int16_t a, b, c; } N4;   /* inf: it may be an infinity (from RCP, RSQ) */
typedef struct { int16_t r[16][4], o[16][4]; int16_t a0x, a0y, cx, cy; int aL; } V4S;   /* the machine: each component's value */
typedef struct {
    N4 n[V4_MAXN]; int nn; int16_t hash[V4_HASH];
    const uint32_t *pw, *sw; uint32_t bools, ints[4];
    uint32_t bmask, imask;             /* the bools and ints it looked at */
    uint32_t inmask;                   /* the inputs it reads */
    int steps, bad; const char *why;
    /* the code */
    uint32_t *c; uint32_t nc, cap;
    int16_t ord[V4_MAXN]; int nord;
    uint8_t live[V4_MAXN]; int8_t reg[V4_MAXN]; int16_t slot[V4_MAXN];
    int8_t row[96];
    int16_t has[32]; uint8_t kind[32]; /* what each NEON register holds: 0 nothing, 1 a value, 2 a uniform (all four components) */
    int nslot;
    int8_t agrp[V4_MAXN]; int ngrp;    /* the values that are a0: their four addresses' registers */
    uint8_t hi[V4_MAXN];               /* the last of the 96 asked for from it */
    uint32_t bail[32]; int nbail;
} V4C;

static void v4_no(V4C *c, const char *why) { if (!c->bad) c->why = why; c->bad = 1; }

/* ---- values ---- */
static int v4_mk(V4C *c, int op, int a, int b, int d, int comp, int idx, int inf) {
    uint32_t h = (uint32_t)op * 0x9E3779B1u ^ (uint32_t)(a + 1) * 0x85EBCA77u ^ (uint32_t)(b + 1) * 0xC2B2AE3Du ^ (uint32_t)(d + 1) * 0x27D4EB2Fu ^ (uint32_t)(comp * 131 + idx) * 0x165667B1u;
    h ^= h >> 15; h &= V4_HASH - 1;
    for (; c->hash[h] >= 0; h = (h + 1) & (V4_HASH - 1)) {
        const N4 *q = &c->n[c->hash[h]];
        if (q->op == op && q->a == a && q->b == b && q->c == d && q->comp == comp && q->idx == idx) return c->hash[h];
    }
    if (c->nn >= V4_MAXN) { v4_no(c, "too long"); return 0; }
    c->n[c->nn] = (N4){ (uint8_t)op, (uint8_t)comp, (uint8_t)inf, (uint8_t)idx, (int16_t)a, (int16_t)b, (int16_t)d };
    c->hash[h] = (int16_t)c->nn;
    return c->nn++;
}
enum { V4_Z = 0, V4_1 = 1 };   /* the first two values: 0.0 (as a mask: false), 1.0 */
static int v4_inf(const V4C *c, int a) { return c->n[a].inf; }
static int v4_neg(V4C *c, int a) { return a == V4_Z ? a : c->n[a].op == O4_NEG ? c->n[a].a : v4_mk(c, O4_NEG, a, -1, -1, 0, 0, v4_inf(c, a)); }
static int v4_add(V4C *c, int a, int b);
static int v4_sub(V4C *c, int a, int b) {
    if (b == V4_Z) return a;
    if (a == V4_Z) return v4_neg(c, b);
    if (c->n[b].op == O4_NEG) return v4_add(c, a, c->n[b].a);
    if (c->n[a].op == O4_NEG) return v4_neg(c, v4_add(c, c->n[a].a, b));
    return v4_mk(c, O4_SUB, a, b, -1, 0, 0, v4_inf(c, a) | v4_inf(c, b));
}
static int v4_add(V4C *c, int a, int b) {
    if (a == V4_Z) return b;
    if (b == V4_Z) return a;
    if (c->n[b].op == O4_NEG) return v4_sub(c, a, c->n[b].a);
    if (c->n[a].op == O4_NEG) return v4_sub(c, b, c->n[a].a);
    if (a > b) { const int t = a; a = b; b = t; }
    return v4_mk(c, O4_ADD, a, b, -1, 0, 0, v4_inf(c, a) | v4_inf(c, b));
}
static int v4_mul(V4C *c, int a, int b) {
    if (a == V4_Z || b == V4_Z) return V4_Z;
    if (a == V4_1) return b;
    if (b == V4_1) return a;
    if (c->n[a].op == O4_NEG) return v4_neg(c, v4_mul(c, c->n[a].a, b));
    if (c->n[b].op == O4_NEG) return v4_neg(c, v4_mul(c, a, c->n[b].a));
    const int ia = v4_inf(c, a), ib = v4_inf(c, b);
    if (ia != ib) return v4_mk(c, O4_MULZ, ia ? a : b, ia ? b : a, -1, 0, 0, 0);   /* (the second is the one looked at for zeros) */
    if (a > b) { const int t = a; a = b; b = t; }
    return v4_mk(c, ia ? O4_MULX : O4_MUL, a, b, -1, 0, 0, 0);
}
static int v4_two(V4C *c, int op, int a, int b) { return v4_mk(c, op, a, b, -1, 0, 0, (op == O4_MAX || op == O4_MIN) && (v4_inf(c, a) | v4_inf(c, b))); }
/* masks */
static int v4_true(const V4C *c, int m) { return c->n[m].op == O4_NOT && c->n[m].a == V4_Z; }
static int v4_not(V4C *c, int m) { return c->n[m].op == O4_NOT ? c->n[m].a : v4_mk(c, O4_NOT, m, -1, -1, 0, 0, 0); }
static int v4_and(V4C *c, int m, int a) { return m == V4_Z || a == V4_Z ? V4_Z : v4_true(c, m) ? a : v4_true(c, a) ? m : v4_mk(c, O4_AND, m, a, -1, 0, 0, v4_inf(c, a)); }
static int v4_orr(V4C *c, int m, int k) { return m == V4_Z || v4_true(c, k) ? k : k == V4_Z || v4_true(c, m) ? m : v4_mk(c, O4_ORR, m, k, -1, 0, 0, 0); }
static int v4_sel(V4C *c, int m, int a, int b) {
    if (a == b) return a;
    if (m == V4_Z) return b;
    if (v4_true(c, m)) return a;
    if (c->n[m].op == O4_NOT) return v4_sel(c, c->n[m].a, b, a);
    if (b == V4_Z) return v4_and(c, m, a);
    if (a == V4_Z) return v4_mk(c, O4_BIC, b, m, -1, 0, 0, v4_inf(c, b));
    return v4_mk(c, O4_SEL, m, a, b, 0, 0, v4_inf(c, a) | v4_inf(c, b));
}
static int v4_clean(V4C *c, int a) {   /* a zero with its sign as the PICA's products leave it, for 1/x */
    const int op = c->n[a].op;
    return op == O4_ADD || op == O4_SUB || op == O4_NEG || (op >= O4_MUL && op <= O4_MULX) ? v4_mk(c, O4_CLEAN, a, V4_Z, -1, 0, 0, v4_inf(c, a)) : a;
}

/* a source's four components */
static void v4_src(V4C *c, const V4S *s, uint32_t idx, uint32_t sel, uint32_t neg, uint32_t rel, int v[4]) {
    int all[4];
    if (idx < 0x10) for (int k = 0; k < 4; k++) all[k] = v4_mk(c, O4_IN, -1, -1, -1, k, (int)idx, 0);
    else if (idx < 0x20) for (int k = 0; k < 4; k++) all[k] = s->r[idx - 0x10][k];
    else {
        int at = (int)idx - 0x20, a0 = rel == 1 ? s->a0x : rel == 2 ? s->a0y : V4_Z;
        if (rel == 3) at += s->aL;
        if (a0 != V4_Z) for (int k = 0; k < 4; k++) all[k] = v4_mk(c, O4_REL, a0, -1, -1, k, at, 0);
        else if (at >= 0 && at < 96) for (int k = 0; k < 4; k++) all[k] = v4_mk(c, O4_UNIF, -1, -1, -1, k, at, 0);
        else for (int k = 0; k < 4; k++) all[k] = V4_1;
    }
    for (int k = 0; k < 4; k++) { v[k] = all[(sel >> (6 - 2 * k)) & 3]; if (neg) v[k] = v4_neg(c, v[k]); }
}
static void v4_put(V4S *s, uint32_t dest, uint32_t mask, const int v[4]) {
    int16_t *t = dest < 0x10 ? s->o[dest] : s->r[(dest - 0x10) & 15];
    for (int k = 0; k < 4; k++) if (mask & (8u >> k)) t[k] = (int16_t)v[k];
}
static int v4_cmp(V4C *c, int a, int b, uint32_t op) {
    switch (op) {
    case 0: return v4_two(c, O4_EQ, a, b);
    case 1: return v4_not(c, v4_two(c, O4_EQ, a, b));
    case 2: return v4_two(c, O4_GT, b, a);
    case 3: return v4_two(c, O4_GE, b, a);
    case 4: return v4_two(c, O4_GT, a, b);
    case 5: return v4_two(c, O4_GE, a, b);
    default: return V4_Z;
    }
}
static void v4_arith(V4C *c, V4S *s, uint32_t ins) {
    const uint32_t op = ins >> 26;
    int a[4], b[4], r[4];
    if (op >= 0x30) {   /* MAD, MADI */
        const int madi = op < 0x38; const uint32_t d = c->sw[ins & 0x1f], rel = (ins >> 22) & 3; int e[4];
        v4_src(c, s, (ins >> 17) & 0x1f, (d >> 5) & 0xff, (d >> 4) & 1, 0, a);
        v4_src(c, s, madi ? (ins >> 12) & 0x1f : (ins >> 10) & 0x7f, (d >> 14) & 0xff, (d >> 13) & 1, madi ? 0 : rel, b);
        v4_src(c, s, madi ? (ins >> 5) & 0x7f : (ins >> 5) & 0x1f, (d >> 23) & 0xff, (d >> 22) & 1, madi ? rel : 0, e);
        for (int k = 0; k < 4; k++) r[k] = d & (8u >> k) ? v4_add(c, v4_mul(c, a[k], b[k]), e[k]) : V4_Z;
        v4_put(s, (ins >> 24) & 0x1f, d & 0xf, r);
        return;
    }
    if (op < 0x20 && !(0x0f0cffffu >> op & 1)) return;   /* (vs_run does nothing for these) */
    if ((op >= 0x05 && op <= 0x07)) { v4_no(c, "EX2, LG2 or LITP"); return; }
    const uint32_t d = c->sw[ins & 0x7f], rel = (ins >> 19) & 3, dest = (ins >> 21) & 0x1f, mask = d & 0xf; const int inv = op >= 0x18 && op <= 0x1b;
    v4_src(c, s, inv ? (ins >> 14) & 0x1f : (ins >> 12) & 0x7f, (d >> 5) & 0xff, (d >> 4) & 1, inv ? 0 : rel, a);
    v4_src(c, s, inv ? (ins >> 7) & 0x7f : (ins >> 7) & 0x1f, (d >> 14) & 0xff, (d >> 13) & 1, inv ? rel : 0, b);
    int t;
    switch (op) {
    case 0x00: for (int k = 0; k < 4; k++) r[k] = v4_add(c, a[k], b[k]); break;
    case 0x01: case 0x02: case 0x03: case 0x18:
        t = v4_add(c, v4_add(c, v4_mul(c, a[0], b[0]), v4_mul(c, a[1], b[1])), v4_mul(c, a[2], b[2]));
        if (op == 0x02) t = v4_add(c, t, v4_mul(c, a[3], b[3])); else if (op != 0x01) t = v4_add(c, t, b[3]);
        r[0] = r[1] = r[2] = r[3] = t; break;
    case 0x04: case 0x19: r[0] = V4_1; r[1] = v4_mul(c, a[1], b[1]); r[2] = a[2]; r[3] = b[3]; break;
    case 0x08: for (int k = 0; k < 4; k++) r[k] = v4_mul(c, a[k], b[k]); break;
    case 0x09: case 0x1a: for (int k = 0; k < 4; k++) r[k] = v4_and(c, v4_two(c, O4_GE, a[k], b[k]), V4_1); break;
    case 0x0a: case 0x1b: for (int k = 0; k < 4; k++) r[k] = v4_and(c, v4_two(c, O4_GT, b[k], a[k]), V4_1); break;
    case 0x0b: for (int k = 0; k < 4; k++) r[k] = v4_mk(c, O4_FLR, a[k], -1, -1, 0, 0, v4_inf(c, a[k])); break;
    case 0x0c: for (int k = 0; k < 4; k++) r[k] = v4_two(c, O4_MAX, a[k], b[k]); break;
    case 0x0d: for (int k = 0; k < 4; k++) r[k] = v4_two(c, O4_MIN, a[k], b[k]); break;
    case 0x0e: r[0] = r[1] = r[2] = r[3] = v4_mk(c, O4_DIV, V4_1, v4_clean(c, a[0]), -1, 0, 0, 1); break;
    case 0x0f: r[0] = r[1] = r[2] = r[3] = v4_mk(c, O4_DIV, V4_1, v4_mk(c, O4_SQRT, v4_clean(c, a[0]), -1, -1, 0, 0, 1), -1, 0, 0, 1); break;
    case 0x12:
        if (mask & 8) s->a0x = (int16_t)v4_mk(c, O4_F2I, a[0], -1, -1, 0, 0, 0);
        if (mask & 4) s->a0y = (int16_t)v4_mk(c, O4_F2I, a[1], -1, -1, 0, 0, 0);
        return;
    case 0x13: memcpy(r, a, sizeof r); break;
    default:   /* CMP */
        s->cx = (int16_t)v4_cmp(c, a[0], b[0], (ins >> 24) & 7); s->cy = (int16_t)v4_cmp(c, a[1], b[1], (ins >> 21) & 7);
        return;
    }
    v4_put(s, dest, mask, r);
}
static int v4_cond(V4C *c, const V4S *s, uint32_t ins) {   /* cond_ok, as a mask */
    const uint32_t op = (ins >> 22) & 3;
    const int x = (ins >> 25) & 1 ? s->cx : v4_not(c, s->cx), y = (ins >> 24) & 1 ? s->cy : v4_not(c, s->cy);
    return op == 0 ? v4_orr(c, x, y) : op == 1 ? v4_and(c, x, y) : op == 2 ? x : y;
}
static void v4_merge(V4C *c, V4S *s, int m, const V4S *t, const V4S *e) {   /* s = m ? t : e */
    for (int i = 0; i < 16; i++) for (int k = 0; k < 4; k++) {
        s->r[i][k] = (int16_t)v4_sel(c, m, t->r[i][k], e->r[i][k]);
        s->o[i][k] = (int16_t)v4_sel(c, m, t->o[i][k], e->o[i][k]);
    }
    s->a0x = (int16_t)v4_sel(c, m, t->a0x, e->a0x); s->a0y = (int16_t)v4_sel(c, m, t->a0y, e->a0y);
    s->cx = (int16_t)v4_sel(c, m, t->cx, e->cx); s->cy = (int16_t)v4_sel(c, m, t->cy, e->cy);
    if (t->aL != e->aL) v4_no(c, "a LOOP under a condition");
    s->aL = t->aL;
}
/* vs_run, symbolically: 0, 1 (END) or 2 (BREAK) */
static int v4_run(V4C *c, V4S *s, uint32_t pc, uint32_t end, int depth) {
    if (depth > 8) return 1;
    while (pc < end && pc < 4096 && !c->bad) {
        const uint32_t ins = c->pw[pc], op = ins >> 26, dst = (ins >> 10) & 0xfff, num = ins & 0xff;
        if (++c->steps > 3000) { v4_no(c, "too many steps"); return 1; }
        if (op < 0x20 || op >= 0x2e) { v4_arith(c, s, ins); pc++; continue; }
        const uint32_t bit = (ins >> 22) & 15;
        if (op == 0x26 || op == 0x27 || op == 0x2d) c->bmask |= 1u << bit;
        const int on = (int)(c->bools >> bit & 1);
        int m = V4_Z, known = 1, take = 0;
        if (op == 0x23 || op == 0x25 || op == 0x28 || op == 0x2c) { m = v4_cond(c, s, ins); known = m == V4_Z || v4_true(c, m); take = m != V4_Z; }
        switch (op) {
        case 0x22: return 1;
        case 0x20: return 2;
        case 0x23: if (!known) { v4_no(c, "BREAKC"); return 1; } if (take) return 2; pc++; break;
        case 0x24: case 0x25: case 0x26:
            if (op == 0x25 && !known) {
                V4S t = *s, e = *s;
                if (v4_run(c, &t, dst, dst + num, depth + 1) == 1) { v4_no(c, "END under a condition"); return 1; }
                v4_merge(c, s, m, &t, &e);
            } else if (op == 0x24 || (op == 0x25 ? take : on)) { if (v4_run(c, s, dst, dst + num, depth + 1) == 1) return 1; }
            pc++; break;
        case 0x27: case 0x28:
            if (op == 0x28 && !known) {
                V4S t = *s, e = *s;
                if (v4_run(c, &t, pc + 1, dst, depth + 1) || v4_run(c, &e, dst, dst + num, depth + 1)) { v4_no(c, "END or BREAK under a condition"); return 1; }
                v4_merge(c, s, m, &t, &e);
            } else {
                const int r = (op == 0x27 ? on : take) ? v4_run(c, s, pc + 1, dst, depth + 1) : v4_run(c, s, dst, dst + num, depth + 1);
                if (r) return r;
            }
            pc = dst + num; break;
        case 0x29: {
            c->imask |= 1u << (bit & 3);
            const uint32_t iu = c->ints[bit & 3]; const int count = (int)(iu & 0xff), step = (int8_t)(iu >> 16);
            s->aL = (int)((iu >> 8) & 0xff);
            for (int i = 0; i <= count && !c->bad; i++) {
                const int r = v4_run(c, s, pc + 1, dst + 1, depth + 1);
                if (r == 1) return 1;
                if (r == 2) break;
                s->aL += step;
            }
            pc = dst + 1; break;
        }
        case 0x2c: if (!known) { v4_no(c, "JMPC"); return 1; } pc = take ? dst : pc + 1; break;
        case 0x2d: pc = on != (int)(num & 1) ? dst : pc + 1; break;
        default: pc++; break;
        }
    }
    return 0;
}

/* ---- the code: x0 the block, x1 the uniforms, x2-x17 the relative uniforms' addresses (four values of a0, four vertices
   each); v0-v5 scratch, v7 the outputs added up (an infinity or a NaN among them shows there), the rest the values ---- */
static void v4_w(V4C *c, uint32_t w) { if (c->nc < c->cap) c->c[c->nc++] = w; else v4_no(c, "too much code"); }
static void v4_3(V4C *c, uint32_t op, int d, int n, int m) { v4_w(c, op | (uint32_t)m << 16 | (uint32_t)n << 5 | (uint32_t)d); }
static void v4_2(V4C *c, uint32_t op, int d, int n) { v4_w(c, op | (uint32_t)n << 5 | (uint32_t)d); }
static void v4_ldr(V4C *c, int v, int x, uint32_t off) { v4_w(c, 0x3DC00000u | (off / 16) << 10 | (uint32_t)x << 5 | (uint32_t)v); }
static void v4_str(V4C *c, int v, int x, uint32_t off) { v4_w(c, 0x3D800000u | (off / 16) << 10 | (uint32_t)x << 5 | (uint32_t)v); }
#define V4_POOL 0xffffff40u   /* v6, v8-v31 */
#define V4_FAR 1000000
static int v4_next(const V4C *c, int kind, int id, int from) {   /* the next instruction that uses it */
    for (int p = from; p < c->nord; p++) {
        const N4 *q = &c->n[c->ord[p]]; const int16_t o[3] = { q->a, q->b, q->c };
        for (int k = 0; k < 3; k++) {
            if (o[k] < 0) continue;
            if (kind == 1 ? o[k] == id : c->n[o[k]].op == O4_UNIF && c->n[o[k]].idx == id) return p;
        }
    }
    return V4_FAR;
}
static void v4_free(V4C *c, int r) {
    if (c->kind[r] == 1) c->reg[c->has[r]] = -1; else if (c->kind[r] == 2) c->row[c->has[r]] = -1;
    c->kind[r] = 0;
}
static int v4_alloc(V4C *c, uint32_t pins, int p) {   /* a register: a free one, else the one whose value is needed last */
    int best = -1, far = -1;
    for (int r = 0; r < 32; r++) {
        if (!(V4_POOL >> r & 1) || (pins >> r & 1)) continue;
        if (!c->kind[r]) return r;
        const int u = v4_next(c, c->kind[r], c->has[r], p);
        const int cheap = c->kind[r] == 2 || c->n[c->has[r]].op < O4_REL || c->slot[c->has[r]] >= 0;
        const int score = u == V4_FAR ? V4_FAR * 2 : u * 2 + (cheap ? 12 : 0);
        if (score > far) { far = score; best = r; }
    }
    if (best < 0) { v4_no(c, "registers"); return 6; }
    if (c->kind[best] == 1) {
        const int id = c->has[best];
        if (c->n[id].op >= O4_REL && c->slot[id] < 0 && v4_next(c, 1, id, p) != V4_FAR) {
            if (c->nslot >= V4_MAXSPILL) v4_no(c, "spills");
            else { c->slot[id] = (int16_t)c->nslot++; v4_str(c, best, 0, V4_SPILL + 16u * (uint32_t)c->slot[id]); }
        }
    }
    v4_free(c, best);
    return best;
}
static void v4_hold(V4C *c, int r, int kind, int id) { c->kind[r] = (uint8_t)kind; c->has[r] = (int16_t)id; if (kind == 1) c->reg[id] = (int8_t)r; else c->row[id] = (int8_t)r; }
static int v4_row(V4C *c, int idx, uint32_t pins, int p) {
    if (c->row[idx] >= 0) return c->row[idx];
    const int r = v4_alloc(c, pins, p);
    v4_ldr(c, r, 1, (uint32_t)idx * 16); v4_hold(c, r, 2, idx);
    return r;
}
static int v4_get(V4C *c, int id, uint32_t pins, int p) {   /* the value in a register */
    if (c->reg[id] >= 0) return c->reg[id];
    const N4 *q = &c->n[id]; int r;
    if (c->slot[id] >= 0) { r = v4_alloc(c, pins, p); v4_ldr(c, r, 0, V4_SPILL + 16u * (uint32_t)c->slot[id]); v4_hold(c, r, 1, id); return r; }
    switch (q->op) {
    case O4_IN: r = v4_alloc(c, pins, p); v4_ldr(c, r, 0, (uint32_t)(q->idx * 64 + q->comp * 16)); break;
    case O4_ZERO: r = v4_alloc(c, pins, p); v4_w(c, 0x6F00E400u | (uint32_t)r); break;
    case O4_ONE: r = v4_alloc(c, pins, p); v4_w(c, 0x4F03F600u | (uint32_t)r); break;
    case O4_UNIF: { const int w = v4_row(c, q->idx, pins, p); r = v4_alloc(c, pins | 1u << w, p); v4_2(c, 0x4E000400u | (uint32_t)(q->comp << 3 | 4) << 16, r, w); break; }
    case O4_REL: {   /* the four vertices' uniforms turned over: the components needed from here on */
        const int g = 2 + 4 * c->agrp[q->a]; const uint32_t off = (uint32_t)q->idx * 16;
        if (c->agrp[q->a] < 0) { v4_no(c, "a0"); return 6; }
        for (int k = 0; k < 4; k++) v4_ldr(c, k, g + k, off);
        v4_3(c, 0x4E802800u, 4, 0, 1); v4_3(c, 0x4E806800u, 5, 0, 1); v4_3(c, 0x4E802800u, 0, 2, 3); v4_3(c, 0x4E806800u, 1, 2, 3);
        r = -1;
        const int a = q->a, idx = q->idx;
        for (int k = 0; k < 4; k++) {
            int id2 = -1;
            for (int i = 0; i < c->nn; i++) if (c->live[i] && c->n[i].op == O4_REL && c->n[i].a == a && c->n[i].idx == idx && c->n[i].comp == k) { id2 = i; break; }
            if (id2 < 0 || (id2 != id && (c->reg[id2] >= 0 || c->slot[id2] >= 0 || v4_next(c, 1, id2, p) == V4_FAR))) continue;
            const int t = v4_alloc(c, pins, p);
            v4_3(c, k & 2 ? 0x4EC07800u : 0x4EC03800u, t, k & 1 ? 5 : 4, k & 1 ? 1 : 0);
            v4_hold(c, t, 1, id2); pins |= 1u << t;
            if (id2 == id) r = t;
        }
        return r < 0 ? 6 : r;
    }
    default: v4_no(c, "a value lost"); return 6;
    }
    v4_hold(c, r, 1, id);
    return r;
}
static void v4_store(V4C *c, int id, int r, const V4S *s, uint64_t need) {   /* the outputs that are this value */
    for (int o = 0; o < 64; o++) if ((need >> o & 1) && s->o[o >> 2][o & 3] == id) { v4_str(c, r, 0, V4_OUT + (uint32_t)o * 16); }
    v4_3(c, 0x4E20D400u, 7, 7, r);
}
static void v4_code(V4C *c, const V4S *s, uint64_t need) {
    static uint8_t root[V4_MAXN];
    memset(root, 0, (size_t)c->nn); memset(c->live, 0, (size_t)c->nn);
    for (int o = 0; o < 64; o++) if (need >> o & 1) root[s->o[o >> 2][o & 3]] = c->live[s->o[o >> 2][o & 3]] = 1;
    for (int i = c->nn - 1; i >= 0; i--) if (c->live[i]) {   /* (a value's sources come before it) */
        const N4 *q = &c->n[i];
        if (q->a >= 0) c->live[q->a] = 1;
        if (q->b >= 0) c->live[q->b] = 1;
        if (q->c >= 0) c->live[q->c] = 1;
    }
    c->nord = 0; c->nslot = 0; c->ngrp = 0; c->nbail = 0; c->inmask = 0;
    memset(c->reg, -1, (size_t)c->nn); memset(c->slot, -1, (size_t)c->nn * sizeof c->slot[0]); memset(c->row, -1, sizeof c->row);
    memset(c->kind, 0, sizeof c->kind); memset(c->agrp, -1, (size_t)c->nn);
    for (int i = 0; i < c->nn; i++) if (c->live[i]) {
        const N4 *q = &c->n[i];
        if (q->op == O4_IN) c->inmask |= 1u << q->idx;
        if (q->op == O4_REL) {
            if (c->n[q->a].op < O4_LEAVES) { v4_no(c, "a0 from nowhere"); return; }
            if (c->agrp[q->a] < 0) { if (c->ngrp == 4) { v4_no(c, "five values of a0"); return; } c->agrp[q->a] = (int8_t)c->ngrp++; c->hi[q->a] = q->idx; }
            if (q->idx > c->hi[q->a]) c->hi[q->a] = q->idx;
        }
        if (q->op >= O4_LEAVES) c->ord[c->nord++] = (int16_t)i;
    }
    v4_w(c, 0x91000000u | V4_SAVE << 10 | 17u);   /* ADD x17, x0, #V4_SAVE; STP d8-d15 there */
    for (uint32_t i = 0; i < 8; i += 2) v4_w(c, 0x6D000000u | i << 15 | (9 + i) << 10 | 17u << 5 | (8 + i));
    v4_w(c, 0x6F00E400u | 7u);
    for (int p = 0; p < c->nord && !c->bad; p++) {
        const int id = c->ord[p]; const N4 q = c->n[id];
        uint32_t pins = 0; int r[3] = { -1, -1, -1 }, elem = -1;
        int src[3] = { q.a, q.b, q.c };
        if (q.op == O4_MUL) {   /* a uniform's component straight from its register */
            if (c->n[q.b].op != O4_UNIF && c->n[q.a].op == O4_UNIF) { src[0] = q.b; src[1] = q.a; }
            if (c->n[src[1]].op == O4_UNIF && c->reg[src[1]] < 0) elem = c->n[src[1]].comp;
        }
        for (int k = 0; k < 3; k++) if (src[k] >= 0) {
            r[k] = k == 1 && elem >= 0 ? v4_row(c, c->n[src[1]].idx, pins, p) : v4_get(c, src[k], pins, p);
            pins |= 1u << r[k];
        }
        if (c->bad) return;
        for (int k = 0; k < 3; k++) if (src[k] >= 0 && c->kind[r[k]] && v4_next(c, c->kind[r[k]], c->has[r[k]], p + 1) == V4_FAR) { v4_free(c, r[k]); pins &= ~(1u << r[k]); }
        const int d = v4_alloc(c, pins, p + 1), a = r[0], b = r[1], e = r[2];
        switch (q.op) {
        case O4_ADD: case O4_CLEAN: v4_3(c, 0x4E20D400u, d, a, b); break;
        case O4_SUB: v4_3(c, 0x4EA0D400u, d, a, b); break;
        case O4_MUL: if (elem >= 0) v4_3(c, 0x4F809000u | (uint32_t)(elem & 1) << 21 | (uint32_t)(elem >> 1) << 11, d, a, b); else v4_3(c, 0x6E20DC00u, d, a, b); break;
        case O4_MULZ: v4_3(c, 0x6E20DC00u, 0, a, b); v4_2(c, 0x4EA0D800u, 1, b); v4_3(c, 0x4E601C00u, d, 0, 1); break;
        case O4_MULX: v4_3(c, 0x6E20DC00u, 0, a, b); v4_2(c, 0x4EA0D800u, 1, a); v4_2(c, 0x4EA0D800u, 2, b); v4_3(c, 0x4EA01C00u, 1, 1, 2); v4_3(c, 0x4E601C00u, d, 0, 1); break;
        case O4_NEG: v4_2(c, 0x6EA0F800u, d, a); break;
        case O4_MAX: v4_3(c, 0x4E20F400u, d, a, b); break;
        case O4_MIN: v4_3(c, 0x4EA0F400u, d, a, b); break;
        case O4_GE: v4_3(c, 0x6E20E400u, d, a, b); break;
        case O4_GT: v4_3(c, 0x6EA0E400u, d, a, b); break;
        case O4_EQ: v4_3(c, 0x4E20E400u, d, a, b); break;
        case O4_AND: v4_3(c, 0x4E201C00u, d, a, b); break;
        case O4_BIC: v4_3(c, 0x4E601C00u, d, a, b); break;
        case O4_ORR: v4_3(c, 0x4EA01C00u, d, a, b); break;
        case O4_NOT: v4_2(c, 0x6E205800u, d, a); break;
        case O4_SEL:
            if (d == a) v4_3(c, 0x6E601C00u, d, b, e);          /* BSL */
            else if (d == e) v4_3(c, 0x6EA01C00u, d, b, a);     /* BIT */
            else if (d == b) v4_3(c, 0x6EE01C00u, d, e, a);     /* BIF */
            else { v4_3(c, 0x4EA01C00u, d, a, a); v4_3(c, 0x6E601C00u, d, b, e); }
            break;
        case O4_FLR: v4_2(c, 0x4E219800u, d, a); break;
        case O4_DIV: v4_3(c, 0x6E20FC00u, d, a, b); break;
        case O4_SQRT: v4_2(c, 0x6EA1F800u, d, a); break;
        case O4_F2I: v4_2(c, 0x4EA1B800u, d, a); break;
        default: v4_no(c, "?"); return;
        }
        v4_hold(c, d, 1, id);
        if (root[id]) v4_store(c, id, d, s, need);
        if (c->agrp[id] >= 0) {   /* a0: the four vertices' addresses, once all are known to stay in the 96 */
            const uint32_t g = 2 + 4u * (uint32_t)c->agrp[id];
            v4_2(c, 0x6EB0A800u, 0, d);                                                    /* UMAXV s0 (a negative one: huge) */
            v4_w(c, 0x0E043C00u | g);                                                      /* UMOV wg, v0.s[0] */
            v4_w(c, 0x7100001Fu | (95u - c->hi[id]) << 10 | g << 5);                       /* CMP wg, #95 - hi */
            if (c->nbail < 32) c->bail[c->nbail++] = c->nc;
            v4_w(c, 0x54000008u);                                                          /* B.HI out, 1 */
            for (uint32_t k = 0; k < 4; k++) v4_w(c, 0x0E003C00u | (k << 3 | 4) << 16 | (uint32_t)d << 5 | (g + k));
            for (uint32_t k = 0; k < 4; k++) v4_w(c, 0x8B205000u | (g + k) << 16 | 1u << 5 | (g + k));   /* ADD x, x1, w, UXTW #4 */
        }
        if (v4_next(c, 1, id, p + 1) == V4_FAR) v4_free(c, d);
    }
    for (int i = 0; i < c->nn && !c->bad; i++) if (root[i] && c->n[i].op < O4_LEAVES) v4_store(c, i, v4_get(c, i, 0, c->nord), s, need);
    v4_3(c, 0x4EA0D400u, 0, 7, 7); v4_2(c, 0x4EA0D800u, 0, 0); v4_2(c, 0x6EB1A800u, 0, 0);   /* the sum less itself is 0 */
    v4_w(c, 0x0E043C00u | 16u); v4_w(c, 0x2A2003E0u | 16u << 16 | 16u);                       /* UMOV w16, v0.s[0]; MVN w16, w16 */
    const uint32_t over = c->nc; v4_w(c, 0);
    for (int i = 0; i < c->nbail; i++) c->c[c->bail[i]] |= (c->nc - c->bail[i]) << 5;
    v4_w(c, 0x52800020u | 16u);                                                          /* MOV w16, #1 */
    if (!c->bad) c->c[over] = 0x14000000u | (c->nc - over);
    v4_w(c, 0x91000000u | V4_SAVE << 10 | 17u);
    for (uint32_t i = 0; i < 8; i += 2) v4_w(c, 0x6D400000u | i << 15 | (9 + i) << 10 | 17u << 5 | (8 + i));   /* LDP d8-d15 */
    v4_w(c, 0x2A1003E0u); v4_w(c, 0xD65F03C0u);                                          /* MOV w0, w16; RET */
}
/* the program at entry with these bools and ints, for the outputs in need (4 * register + component): 0, or -1 (c->why) */
static int v4_compile(V4C *c, const uint32_t *prog_words, const uint32_t *swz_words, uint32_t entry, uint32_t bools, const uint32_t ints[4], uint64_t need) {
    c->pw = prog_words; c->sw = swz_words; c->bools = bools; memcpy(c->ints, ints, sizeof c->ints);
    c->nn = 0; c->steps = 0; c->bad = 0; c->why = NULL; c->bmask = c->imask = 0; c->nc = 0;
    memset(c->hash, -1, sizeof c->hash);
    v4_mk(c, O4_ZERO, -1, -1, -1, 0, 0, 0); v4_mk(c, O4_ONE, -1, -1, -1, 0, 0, 0);
    static V4S s; memset(&s, 0, sizeof s);   /* (all 0: V4_Z) */
    v4_run(c, &s, entry, 4096, 0);
    if (!c->bad) v4_code(c, &s, need);
    return c->bad ? -1 : 0;
}

#ifndef V4_NO_CACHE
/* ---- kept: by the one-vertex code's function (one for each program), the bools and ints it looks at, the outputs ---- */
typedef struct { VjFn base; uint32_t bmask, bools, imask, ints[4], inmask; uint64_t need; V4Fn fn; } V4Prog;
static V4C v4_asm; static uint32_t v4_buf[32768];
static V4Prog v4_progs[1024]; static int v4_np, v4_full; static unsigned v4_epoch, v4_made, v4_left;
static V4Fn v4_get_fn(VjFn base, const uint32_t *words, uint32_t entry, uint32_t bools, const uint32_t ints[4], uint64_t need, uint32_t *inmask) {
    static int last;
    if (v4_epoch != vj_epoch || v4_np == 1024) { v4_np = 0; last = 0; v4_full = 0; v4_epoch = vj_epoch; }   /* (the code buffer was started over) */
    if (v4_full) return NULL;
    for (int k = 0; k < v4_np; k++) {
        const int i = k == 0 ? last : k <= last ? k - 1 : k; const V4Prog *p = &v4_progs[i];
        if (p->base != base || p->need != need || (bools & p->bmask) != p->bools) continue;
        int same = 1; for (int q = 0; q < 4; q++) if ((p->imask >> q & 1) && p->ints[q] != ints[q]) same = 0;
        if (same) { last = i; *inmask = p->inmask; return p->fn; }
    }
    V4C *c = &v4_asm; c->c = v4_buf; c->cap = sizeof v4_buf / sizeof v4_buf[0];
    V4Prog np; memset(&np, 0, sizeof np);
    if (v4_compile(c, words, words + 4096, entry, bools, ints, need) == 0) {
        void *at = rf_nx_jit_put(c->c, c->nc * 4u, 0);
        if (!at) { v4_full = 1; vj_np = 0; return NULL; }   /* (vj_get starts the buffer over at its next program: one vertex at a time until then) */
        np.fn = (V4Fn)at;
        if (v4_made++ < 4 || !(v4_made & 63)) fprintf(stderr, "vsjit4: program %u at %u, bools %04x: %d values, %u bytes of code\n", v4_made, entry, bools, c->nord, c->nc * 4u);
    } else if (v4_left++ < 8) fprintf(stderr, "vsjit4: the program at %u, bools %04x, one vertex at a time: %s\n", entry, bools, c->why ? c->why : "?");
    np.base = base; np.need = need; np.bmask = c->bmask; np.bools = bools & c->bmask; np.imask = c->imask; np.inmask = c->inmask; memcpy(np.ints, ints, sizeof np.ints);
    last = v4_np; v4_progs[v4_np++] = np;
    *inmask = np.inmask;
    return np.fn;
}
#endif
