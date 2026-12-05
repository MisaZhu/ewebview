/*
 * js_glsl_jit_a64.c - baseline native JIT for the GLSL bytecode VM (aarch64).
 *
 * Design (correctness first):
 *   - Every bytecode instruction gets a native body. HOT instructions
 *     (push/load/store/pop/dup/swap, scalar+vec4 add/sub/mul, neg/not,
 *     swizzle, jumps, tob, halt/discard) are emitted as inline machine code
 *     operating directly on the shared bc_state frame. Everything else
 *     (texture2D / builtins, constructors, calls, dynamic indexing, swizzle
 *     stores, matrix math, ...) calls glsl_bc_fallback, which executes the
 *     VERY SAME bc_op_* helper the reference interpreter uses - one semantic
 *     source, two engines.
 *   - Native bodies keep sp in w23, pc in w22 and &vs[sp] in x24; both are
 *     spilled to bc_state before every fallback call and reloaded after, so
 *     native and fallback instructions interleave freely.
 *   - Value copies move the 28-byte header+c[4] (plus m[0], never read when
 *     mat==0) with two ldp/stp pairs; mat!=0 branches to a full 92-byte copy
 *     subroutine. This mirrors the C invariant "m[] is read only when
 *     mat>=2" (vzero itself leaves m[] untouched).
 *   - Executable memory: MAP_JIT + pthread_jit_write_protect_np on Apple
 *     Silicon, plain RW->RX mprotect elsewhere. Compiled once per shader.
 *
 * Register convention inside generated code:
 *   x19 = bc_state* st          x20 = run_t* r        x21 = glsl_bc* b
 *   w22 = pc (live)             w23 = sp (live)       x24 = &vs[sp]
 *   x25 = code base             x26 = glsl_bc_fallback
 *   x27 = dispatch table (uint64 absolute addresses, indexed by pc)
 *   x28 = st + offsetof(bc_state, sp)  (small-offset access to sp/pc/guard)
 *   x16/x17, x0-x15, v0-v7, v16-v31 = scratch (caller-saved only)
 *   v8-v15 and x19-x28 belong to the C caller: the prologue saves the GPRs
 *   it uses, but no FP callee-saved regs, so a body must never write v8-v15.
 *
 * Entry: int entry(bc_state*, run_t*, glsl_bc*, void* base,
 *                  void* fallback, uint64_t* table)
 * Returns 1 on normal completion / halt, 0 on discard (bc_run contract).
 */
#include "js_glsl_jit.h"

#if defined(__aarch64__)

#include "a64_emit.h"
#include <stdio.h>
#include <stddef.h>
#include <math.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <pthread.h>
#endif

/* ---- layout facts the emitted code relies on (checked at compile time) ---- */
_Static_assert(sizeof(glsl_val) == 92, "glsl_val layout changed");
_Static_assert(offsetof(glsl_val, n) == 0, "glsl_val.n offset");
_Static_assert(offsetof(glsl_val, c) == 4, "glsl_val.c offset");
_Static_assert(offsetof(glsl_val, mat) == 20, "glsl_val.mat offset");
_Static_assert(offsetof(glsl_val, samp) == 24, "glsl_val.samp offset");

#define VALSZ   92
#define OFF_N   0
#define OFF_C   4
#define OFF_MAT 20
#define OFF_SAMP 24

/* calibrated NEON .4s samples (llvm-mc cross-checked in easm jit_a64.c) */
#define NEON_FADD_S 0x4E31D610u
#define NEON_FSUB_S 0x4EB1D610u
#define NEON_FMUL_S 0x6E31DE10u

typedef struct {
    void* exec; size_t exec_size;
    uint64_t* table; int ncode;
} glsl_jit;

/* ---- extra emitters (encodings cross-checked against clang+otool) ---- */
/* ldr Xt, [Xn, Xm, lsl #3] */
static inline void j_ldr64_lsl3(Em* e, uint32_t rt, uint32_t rn, uint32_t rm) {
    em_word(e, 0xF8607800u | (rm << 16) | (rn << 5) | rt);
}
/* bl to an instruction index (same imm26 fixup layout as em_b_label) */
static void j_bl_label(Em* e, uint32_t target) {
    em_word(e, 0x94000000);
    if (e->nfix == e->capfix) {
        e->capfix = e->capfix ? e->capfix * 2 : 16;
        e->fix = realloc(e->fix, e->capfix * sizeof(*e->fix));
    }
    e->fix[e->nfix].at = (uint32_t)e->len - 1;
    e->fix[e->nfix].target = target;
    e->fix[e->nfix].is_cond = false;
    e->nfix++;
}

/* ---- pc-relative branch fixups (targets are bytecode pcs, resolved after
 * all instruction bodies have been emitted and labels[] is complete) ---- */
typedef struct { uint32_t at; int pc; int is_cond; } PcFix;
typedef struct {
    Em em;
    glsl_bc* b;
    uint32_t* labels;
    PcFix* pf; size_t npf, cpf;
    uint32_t fullcopy_idx, halt_idx, disc_idx;
    int vs_off, st_off, guard_rel, consts_off;
} JCtx;

static void j_b_pc(JCtx* c, int pc) {
    em_word(&c->em, 0x14000000);
    if(c->npf == c->cpf) { c->cpf = c->cpf ? c->cpf * 2 : 64; c->pf = realloc(c->pf, c->cpf * sizeof(PcFix)); }
    c->pf[c->npf].at = (uint32_t)c->em.len - 1; c->pf[c->npf].pc = pc; c->pf[c->npf].is_cond = 0; c->npf++;
}
static void j_bcond_pc(JCtx* c, int pc, uint32_t cond) {
    em_word(&c->em, 0x54000000 | cond);
    if(c->npf == c->cpf) { c->cpf = c->cpf ? c->cpf * 2 : 64; c->pf = realloc(c->pf, c->cpf * sizeof(PcFix)); }
    c->pf[c->npf].at = (uint32_t)c->em.len - 1; c->pf[c->npf].pc = pc; c->pf[c->npf].is_cond = 1; c->npf++;
}
/* patch a local (already-known) branch target into a placeholder word */
static void patch_b(Em* e, uint32_t at, uint32_t target) {
    int64_t off = (int64_t)target - (int64_t)at;
    e->buf[at] |= (uint32_t)off & 0x3FFFFFF;
}
static void patch_bcond(Em* e, uint32_t at, uint32_t target) {
    int64_t off = (int64_t)target - (int64_t)at;
    e->buf[at] |= ((uint32_t)off & 0x7FFFF) << 5;
}

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* fmov Sd, #0.0 / #1.0. easm's a64_fmov_imm emits imm8=0, which the FMOV-
 * immediate decode expands to 2.0, not 0.0. 0.0 uses `fmov Sd, wzr`
 * (0x1E2703E0, clang-verified); 1.0 uses imm8=0x70 (0x1E2E1000). */
static void j_fmov0(Em* e, uint32_t rd) { em_word(e, 0x1E2703E0u | rd); }
static void j_fmov1(Em* e, uint32_t rd) { em_word(e, 0x1E2E1000u | rd); }

/* FP load/store with correct unscaled (imm9) encodings for negative offsets.
 * a64_fldr/a64_fstr's imm9 fallback uses 0xBD800000 for 4-byte accesses, which
 * is not a valid LDUR S/STR S encoding (0xBC400000/0xBC000000 are); value
 * addresses sit at negative offsets from x24, so every scalar access here
 * goes through these wrappers. 16-byte Q forms use the same bases as easm. */
static void j_fldr(Em* e, uint32_t vd, uint32_t rn, int64_t off, int bytes) {
    if(off >= 0 && (off & (bytes - 1)) == 0) { a64_fldr(e, vd, rn, off, bytes); return; }
    uint32_t base = bytes == 4 ? 0xBC400000u : bytes == 8 ? 0xFC400000u : 0x3CC00000u;
    em_word(e, base | ((uint32_t)(off & 0x1FF) << 12) | (rn << 5) | vd);
}
static void j_fstr(Em* e, uint32_t vd, uint32_t rn, int64_t off, int bytes) {
    if(off >= 0 && (off & (bytes - 1)) == 0) { a64_fstr(e, vd, rn, off, bytes); return; }
    uint32_t base = bytes == 4 ? 0xBC000000u : bytes == 8 ? 0xFC000000u : 0x3C800000u;
    em_word(e, base | ((uint32_t)(off & 0x1FF) << 12) | (rn << 5) | vd);
}

/* ---- shared building blocks ---- */

/* halt if sp >= BC_MAXSTACK (mirrors the push guards in bc_op_*) */
static void emit_bounds(JCtx* c) {
    a64_cmp_imm32(&c->em, 23, BC_MAXSTACK);
    em_bcond_label(&c->em, c->halt_idx, CC_HS);
}

/* copy one glsl_val: dst/src are address registers. Fast path moves 32 bytes
 * (header + c[4] + m[0]); mat!=0 takes the full 92-byte subroutine. Uses
 * x0/x1/x16/x17 as scratch - callers must not hold live values there.
 * NOTE: glsl_val is 92 bytes, so value addresses are only 4-aligned; LDP/STP
 * would fault on odd slots. Single-register LDR/STR handle unaligned (A=0),
 * exactly like the C struct assignments they mirror. */
static void emit_copy(JCtx* c, uint32_t src, uint32_t dst) {
    Em* e = &c->em;
    a64_mov_reg64(e, 0, dst);
    a64_mov_reg64(e, 1, src);
    a64_ldr_imm32(e, 16, 1, OFF_MAT);
    a64_cmp_imm32(e, 16, 0);
    uint32_t at_eq = (uint32_t)e->len;
    em_bcond_label(e, 0, CC_EQ);            /* -> fast */
    j_bl_label(e, c->fullcopy_idx);
    uint32_t at_done = (uint32_t)e->len;
    em_b_label(e, 0);                       /* -> done */
    uint32_t fast = (uint32_t)e->len;
    a64_ldr_imm64(e, 16, 1, 0);
    a64_ldr_imm64(e, 17, 1, 8);
    a64_str_imm64(e, 16, 0, 0);
    a64_str_imm64(e, 17, 0, 8);
    a64_ldr_imm64(e, 16, 1, 16);
    a64_ldr_imm64(e, 17, 1, 24);
    a64_str_imm64(e, 16, 0, 16);
    a64_str_imm64(e, 17, 0, 24);
    uint32_t done = (uint32_t)e->len;
    patch_bcond(e, at_eq, fast);
    patch_b(e, at_done, done);
}

/* advance to the next instruction (pc+1); the terminal HALT guards the end */
static void emit_next(JCtx* c, int pc) {
    a64_add_imm32(&c->em, 22, 22, 1);
    if(pc + 1 < c->b->ncode) j_b_pc(c, pc + 1);
    else em_b_label(&c->em, c->halt_idx);
}

/* call glsl_bc_fallback(b, r, pc) for this instruction, then dispatch on the
 * resulting st->pc (or exit). Never falls through. */
static void emit_fallback(JCtx* c, int pc) {
    Em* e = &c->em;
    a64_str_imm32(e, 23, 28, 0);            /* st->sp = sp */
    a64_str_imm32(e, 22, 28, 4);            /* st->pc = pc */
    a64_mov_reg64(e, 0, 21);                /* b */
    a64_mov_reg64(e, 1, 20);                /* r */
    a64_mov32_imm(e, 2, (uint32_t)pc);
    a64_blr(e, 26);
    a64_cmp_imm32(e, 0, 0);
    uint32_t at_ne = (uint32_t)e->len;
    em_bcond_label(e, 0, CC_NE);            /* -> exit check */
    a64_ldr_imm32(e, 23, 28, 0);            /* sp = st->sp */
    a64_ldr_imm32(e, 22, 28, 4);            /* pc = st->pc */
    a64_mov32_imm(e, 16, VALSZ);
    a64_madd64(e, 24, 23, 16, 19);          /* x24 = st + sp*92 */
    a64_mov64_imm(e, 16, (uint64_t)c->vs_off);
    a64_add_reg64(e, 24, 24, 16);          /* x24 = &vs[sp] */
    j_ldr64_lsl3(e, 16, 27, 22);            /* x16 = table[pc] */
    a64_br_reg(e, 16);
    uint32_t chk = (uint32_t)e->len;
    patch_bcond(e, at_ne, chk);
    a64_cmp_imm32(e, 0, 2);
    em_bcond_label(e, c->disc_idx, CC_EQ);
    em_b_label(e, c->halt_idx);
}

/* write a scalar bool result (s0) over the top: n=1, c0=s0, c1..3=0, mat/samp=0.
 * Single-register stores only (value addresses are 4-aligned, not 8). */
static void emit_scalar_bool_top(JCtx* c) {
    Em* e = &c->em;
    a64_str_imm64(e, 31, 24, OFF_C - VALSZ);          /* c0,c1 = 0 */
    a64_str_imm64(e, 31, 24, OFF_C + 8 - VALSZ);      /* c2,c3 = 0 */
    a64_str_imm64(e, 31, 24, OFF_MAT - VALSZ);        /* mat,samp = 0 */
    a64_mov32_imm(e, 16, 1);
    a64_str_imm32(e, 16, 24, OFF_N - VALSZ);
    j_fstr(e, 0, 24, OFF_C - VALSZ, 4);
}

/* backward-jump budget: if target <= pc, --st->guard and halt when <= 0 */
static void emit_guard(JCtx* c, int pc, int target) {
    Em* e = &c->em;
    if(target > pc) return;
    a64_ldr_imm32(e, 16, 28, c->guard_rel);
    a64_sub_imm32(e, 16, 16, 1);
    a64_str_imm32(e, 16, 28, c->guard_rel);
    a64_cmp_imm32(e, 16, 0);
    em_bcond_label(e, c->halt_idx, CC_LE);
}

/* ---- native math builtins (P2) ---- */
/* The hot fragment-shader builtins (abs/sign/floor/sqrt/min/max/clamp/mix/
 * dot/length/normalize/smoothstep/step/...) used to cross glsl_bc_fallback
 * per call - ~25ns of call+dispatch+92-byte copies each, dominating the post
 * pass. These bodies evaluate them inline with scalar FP instructions,
 * bit-identical to js_glsl.c's builtin_vals:
 *   - comp() broadcast: n==1 -> c0, i<n -> c[i], else 0 (j_load_comp)
 *   - min/max are fmin2/fmax2 = (a<b?a:b)/(a>b?a:b): FCMP+FSEL, NOT FMIN/FMAX
 *     (those return the non-NaN operand; the C ternary returns b on NaN)
 *   - mix keeps x*(1-a)+y*a order; smoothstep keeps (x-e0)/(e1-e0) with the
 *     denom!=0 guard and t*t*(3-2t); dot/length accumulate sequentially
 *   - matrix args take the fallback (m[] algebra is not component-wise)
 * Register use: w17 = result n (live), v7 = original arg0.c0 (live),
 * w16/x0-x15/v0-v6 scratch (v8-v15 are off limits, see ABI below).
 * ABI: generated code is a callee - it may ONLY touch caller-saved regs
 * (x0-x18, v0-v7, v16-v31). The prologue saves x19-x28/FP/LR but no FP
 * callee-saved regs, so a body must never write v8-v15: the C caller keeps
 * live floats there across the call and shader outputs would stay correct
 * while the surrounding draw loop silently corrupts. */

/* materialize a float constant into Sd (fbits + mov32 + fmov) */
static void j_fconst(Em* e, uint32_t vd, float f) {
    a64_mov32_imm(e, 16, fbits(f));
    a64_fmov_gpr_fpr(e, vd, 16, 1, 4);
}
/* comp(arg, i) -> Sd. x15 = &arg0 (result slot); arg k at x15 + k*VALSZ.
 * All offsets are small and positive -> scaled LDR S, no imm9 pitfalls.
 * v7 holds the ORIGINAL arg0.c0: the body writes results into arg0's slot,
 * so a scalar arg0 (n==1) would otherwise broadcast the already-computed
 * component instead of the input. C's map2/mix/... write a separate out. */
static void j_load_comp(JCtx* c, int na, int k, int i, uint32_t vd) {
    Em* e = &c->em;
    int64_t off = (int64_t)k * VALSZ;
    (void)na;
    a64_ldr_imm32(e, 16, 15, off + OFF_N);
    if(i > 0) {
        /* scalar broadcast block first, so the general path can fall through
         * to `done` without re-entering it (done and scalar must NOT alias). */
        a64_cmp_imm32(e, 16, 1);
        uint32_t at_gen = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);                 /* n!=1 -> general */
        if(k == 0) a64_fmov_reg(e, vd, 7, 4);        /* saved original c0 */
        else j_fldr(e, vd, 15, off + OFF_C, 4);
        uint32_t at_done = (uint32_t)e->len;
        em_b_label(e, 0);
        uint32_t gen = (uint32_t)e->len;
        patch_bcond(e, at_gen, gen);
        a64_cmp_imm32(e, 16, (uint32_t)(i + 1));
        uint32_t at_zero = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_LO);                 /* n <= i -> 0 */
        j_fldr(e, vd, 15, off + OFF_C + 4 * i, 4);
        uint32_t at_done2 = (uint32_t)e->len;
        em_b_label(e, 0);
        uint32_t zero = (uint32_t)e->len;
        patch_bcond(e, at_zero, zero);
        j_fmov0(e, vd);
        uint32_t done = (uint32_t)e->len;
        patch_b(e, at_done, done);
        patch_b(e, at_done2, done);
    } else {
        /* comp(v,0) is c0 for every n>=1 (n==1 broadcasts c0 as well) */
        a64_cmp_imm32(e, 16, 0);
        uint32_t at_zero = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_EQ);                 /* n==0 -> 0 */
        j_fldr(e, vd, 15, off + OFF_C, 4);
        uint32_t at_done = (uint32_t)e->len;
        em_b_label(e, 0);
        uint32_t zero = (uint32_t)e->len;
        patch_bcond(e, at_zero, zero);
        j_fmov0(e, vd);
        uint32_t done = (uint32_t)e->len;
        patch_b(e, at_done, done);
    }
}
/* store result component i (result slot = arg0 slot = x15) */
static void j_store_comp(JCtx* c, int na, int i, uint32_t vs) {
    (void)na;
    j_fstr(&c->em, vs, 15, OFF_C + 4 * i, 4);
}
/* after component i: if result n <= i+1, jump to the epilogue. The target is
 * only known after the whole unrolled loop, so this emits a placeholder and
 * returns its position for a later patch_bcond. */
static uint32_t j_comp_exit(JCtx* c, int i) {
    a64_cmp_imm32(&c->em, 17, (uint32_t)(i + 1));
    em_bcond_label(&c->em, 0, CC_LS);
    return (uint32_t)c->em.len - 1;
}
/* fmin2(a,b) = a<b?a:b -> Sd (NaN -> b, matching the C ternary).
 * MI (N==1) is ordered-less only; LT would also fire on unordered (NaN). */
static void j_fmin2(Em* e, uint32_t rd, uint32_t ra, uint32_t rb) {
    a64_fcmp(e, ra, rb, 4);
    a64_fsel(e, rd, ra, rb, CC_MI, 4);
}
/* fmax2(a,b) = a>b?a:b -> Sd (NaN -> b). GT already excludes unordered. */
static void j_fmax2(Em* e, uint32_t rd, uint32_t ra, uint32_t rb) {
    a64_fcmp(e, ra, rb, 4);
    a64_fsel(e, rd, ra, rb, CC_GT, 4);
}
/* result header for a vzero(n) shape: n=w17, mat/samp=0, c[i>=n]=0.
 * The unrolled loop only wrote c[0..n-1]; every higher component must be
 * zeroed exactly like vzero (stale slot data is NOT acceptable). */
static void j_math_header(JCtx* c, int na) {
    Em* e = &c->em;
    (void)na;
    a64_str_imm32(e, 17, 15, OFF_N);
    a64_str_imm32(e, 31, 15, OFF_MAT);
    a64_str_imm32(e, 31, 15, OFF_SAMP);
    a64_cmp_imm32(e, 17, 4);
    uint32_t d4 = (uint32_t)e->len; em_bcond_label(e, 0, CC_EQ);
    a64_cmp_imm32(e, 17, 3);
    uint32_t d3 = (uint32_t)e->len; em_bcond_label(e, 0, CC_EQ);
    a64_cmp_imm32(e, 17, 2);
    uint32_t d2 = (uint32_t)e->len; em_bcond_label(e, 0, CC_EQ);
    /* n <= 1: zero c1,c2,c3 */
    a64_str_imm32(e, 31, 15, OFF_C + 4);
    a64_str_imm32(e, 31, 15, OFF_C + 8);
    a64_str_imm32(e, 31, 15, OFF_C + 12);
    a64_cmp_imm32(e, 17, 0);
    uint32_t d0 = (uint32_t)e->len; em_bcond_label(e, 0, CC_NE);
    a64_str_imm32(e, 31, 15, OFF_C);                 /* n==0: c0 = 0 too */
    uint32_t at_end = (uint32_t)e->len; em_b_label(e, 0);
    uint32_t z23 = (uint32_t)e->len;
    patch_bcond(e, d2, z23);
    a64_str_imm32(e, 31, 15, OFF_C + 8);             /* n==2: c2 = 0 */
    uint32_t z3 = (uint32_t)e->len;
    patch_bcond(e, d3, z3);
    a64_str_imm32(e, 31, 15, OFF_C + 12);            /* n<=3: c3 = 0 */
    uint32_t done = (uint32_t)e->len;
    patch_bcond(e, d0, done);
    patch_bcond(e, d4, done);
    patch_b(e, at_end, done);
}
/* sp -= na-1, x24 -= (na-1)*VALSZ, next instruction */
static void j_math_finish(JCtx* c, int pc, int na) {
    Em* e = &c->em;
    if(na > 1) {
        a64_sub_imm32(e, 23, 23, (uint32_t)(na - 1));
        a64_sub_imm64(e, 24, 24, (uint64_t)(na - 1) * VALSZ);
    }
    emit_next(c, pc);
}
/* scalar-result epilogue (length/dot): n=1, c0=S0, c1..3/mat/samp = 0 */
static void j_math_scalar_top(JCtx* c, int na) {
    Em* e = &c->em;
    (void)na;
    a64_str_imm32(e, 31, 15, OFF_C + 4);              /* c1 = 0 */
    a64_str_imm32(e, 31, 15, OFF_C + 8);              /* c2 = 0 */
    a64_str_imm32(e, 31, 15, OFF_C + 12);             /* c3 = 0 */
    a64_str_imm32(e, 31, 15, OFF_MAT);
    a64_str_imm32(e, 31, 15, OFF_SAMP);
    a64_mov32_imm(e, 16, 1);
    a64_str_imm32(e, 16, 15, OFF_N);
    j_fstr(e, 0, 15, OFF_C, 4);
}
/* acc += comp(a,i)*comp(b,i) for one fixed i, guarded by i < min(a.n,b.n).
 * same=1: both terms read arg ka (length squares). v0 = acc (live),
 * v1/v2 = terms, w16 scratch. Sequential FADD keeps the C sum order. */
static void j_acc_term(JCtx* c, int na, int ka, int kb, int i, int same) {
    Em* e = &c->em;
    int64_t ba = (int64_t)ka * VALSZ, bb = (int64_t)kb * VALSZ;
    (void)na;
    a64_ldr_imm32(e, 16, 15, ba + OFF_N);
    a64_cmp_imm32(e, 16, (uint32_t)(i + 1));
    uint32_t at_skip = (uint32_t)e->len;
    em_bcond_label(e, 0, CC_LO);                      /* a.n <= i -> skip */
    uint32_t at_skip2 = 0;
    if(!same) {
        a64_ldr_imm32(e, 16, 15, bb + OFF_N);
        a64_cmp_imm32(e, 16, (uint32_t)(i + 1));
        at_skip2 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_LO);                  /* b.n <= i -> skip */
        j_load_comp(c, na, kb, i, 2);
    }
    j_load_comp(c, na, ka, i, 1);
    if(same) a64_fmul(e, 1, 1, 1, 4);
    else a64_fmul(e, 1, 1, 2, 4);
    a64_fadd(e, 0, 0, 1, 4);
    /* both guards must skip the WHOLE term - jumping past only the b load
     * would multiply by whatever v2 still holds from the previous i. */
    uint32_t skip = (uint32_t)e->len;
    patch_bcond(e, at_skip, skip);
    if(!same) patch_bcond(e, at_skip2, skip);
}
/* dot/length accumulator: sum over i < bound, result in S0.
 * ka/kb are arg indices (same=1 squares arg ka). Unrolled i=0..3 with
 * per-term shape guards - no dynamic indexing, matches vdot's order. */
static void j_dot_acc(JCtx* c, int na, int ka, int kb, int same) {
    Em* e = &c->em;
    j_fmov0(e, 0);
    for(int i = 0; i < 4; ++i) j_acc_term(c, na, ka, kb, i, same);
}

/* Native body for one hot math builtin. Returns 1 when emitted, 0 when the
 * shape/arity is outside the native set (caller emits the fallback).
 * Result lands in the arg0 slot (vs[sp-na]); sp/x24 shrink by na-1. */
static int emit_math_blt(JCtx* c, int pc, int bid, int na) {
    Em* e = &c->em;
    int m1 = (bid >= GLSL_BLT_M1_BASE && bid < GLSL_BLT_M1_BASE + 18)
             ? bid - GLSL_BLT_M1_BASE : -1;
    /* native set: pure-instruction m1 ops + min/max/mod/step/length/dot/
     * normalize/mix/clamp/smoothstep. libm ops (sin/cos/tan/asin/acos/exp/
     * log/exp2/log2/atan/pow) stay on the shared fallback. */
    int ok = 0;
    if(m1 >= 0) {
        switch(m1) {
        case GLSL_M1_RADIANS: case GLSL_M1_DEGREES: case GLSL_M1_ABS:
        case GLSL_M1_SIGN: case GLSL_M1_FLOOR: case GLSL_M1_CEIL:
        case GLSL_M1_FRACT: case GLSL_M1_SQRT: case GLSL_M1_INVERSESQRT:
            ok = (na == 1); break;
        default: break;
        }
    } else {
        switch(bid) {
        case GLSL_BLT_MIN: case GLSL_BLT_MAX: case GLSL_BLT_MOD:
        case GLSL_BLT_STEP: case GLSL_BLT_DOT:
            ok = (na == 2); break;
        case GLSL_BLT_LENGTH: case GLSL_BLT_NORMALIZE:
            ok = (na == 1); break;
        case GLSL_BLT_MIX: case GLSL_BLT_CLAMP: case GLSL_BLT_SMOOTHSTEP:
            ok = (na == 3); break;
        default: break;
        }
    }
    if(!ok) return 0;
    /* x15 = &arg0 = result slot; keeps every arg access a small positive
     * offset (na=3 would push arg0 past the imm9 range from x24). */
    a64_sub_imm64(e, 15, 24, (uint64_t)na * VALSZ);
    /* any matrix arg -> fallback (component-wise bodies ignore m[]) */
    uint32_t fb_at[3];
    for(int k = 0; k < na; ++k) {
        a64_ldr_imm32(e, 16, 15, (int64_t)k * VALSZ + OFF_MAT);
        a64_cmp_imm32(e, 16, 0);
        fb_at[k] = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);                  /* patched to fallback */
    }
    /* w17 = result n (C shape rules) */
    if(m1 >= 0 || bid == GLSL_BLT_NORMALIZE || bid == GLSL_BLT_CLAMP) {
        a64_ldr_imm32(e, 17, 15, OFF_N);
    } else if(bid == GLSL_BLT_SMOOTHSTEP) {
        a64_ldr_imm32(e, 17, 15, 2 * VALSZ + OFF_N);  /* A[2].n */
    } else if(bid == GLSL_BLT_LENGTH || bid == GLSL_BLT_DOT) {
        a64_mov32_imm(e, 17, 1);
    } else {
        a64_ldr_imm32(e, 16, 15, OFF_N);              /* max(a.n,b.n) */
        a64_ldr_imm32(e, 17, 15, VALSZ + OFF_N);
        a64_cmp_reg32(e, 16, 17);
        uint32_t at_max = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_HS);
        a64_mov_reg32(e, 16, 17);
        uint32_t mx = (uint32_t)e->len; patch_bcond(e, at_max, mx);
        a64_mov_reg32(e, 17, 16);
    }
    /* v7 = original arg0.c0 (see j_load_comp): the result overwrites arg0's
     * slot, so a scalar arg0 must broadcast the input, not the output.
     * v7 is caller-saved - v8-v15 belong to the C caller (see ABI note). */
    j_fldr(e, 7, 15, OFF_C, 4);
    if(m1 >= 0) {
        /* component-wise unary: x = comp(A0,i), y = f(x), unrolled i=0..3 */
        uint32_t exits[3];
        for(int i = 0; i < 4; ++i) {
            j_load_comp(c, na, 0, i, 0);
            switch(m1) {
            case GLSL_M1_ABS: a64_fabs(e, 0, 0, 4); break;
            case GLSL_M1_FLOOR: a64_frint(e, 0, 0, 4, A64_FRINTM); break;
            case GLSL_M1_CEIL: a64_frint(e, 0, 0, 4, A64_FRINTP); break;
            case GLSL_M1_SQRT: a64_fsqrt(e, 0, 0, 4); break;
            case GLSL_M1_INVERSESQRT:
                a64_fsqrt(e, 0, 0, 4);
                j_fmov1(e, 1);
                a64_fdiv(e, 0, 1, 0, 4);              /* 1.0f/sqrtf(x) */
                break;
            case GLSL_M1_FRACT:
                a64_fmov_reg(e, 1, 0, 4);
                a64_frint(e, 0, 0, 4, A64_FRINTM);
                a64_fsub(e, 0, 1, 0, 4);              /* x - floorf(x) */
                break;
            case GLSL_M1_SIGN: {
                /* (x>0)?1:((x<0)?-1:0) - NaN and -0.0 fall to 0 like the C
                 * ternary: GT/MI both exclude unordered, LT would not. */
                a64_fcmp_zero(e, 0, 4);
                uint32_t at_pos = (uint32_t)e->len;
                em_bcond_label(e, 0, CC_GT);
                uint32_t at_neg = (uint32_t)e->len;
                em_bcond_label(e, 0, CC_MI);
                j_fmov0(e, 0);
                uint32_t at_end = (uint32_t)e->len;
                em_b_label(e, 0);
                uint32_t pos = (uint32_t)e->len;
                patch_bcond(e, at_pos, pos);
                j_fmov1(e, 0);
                uint32_t at_end2 = (uint32_t)e->len;
                em_b_label(e, 0);
                uint32_t neg = (uint32_t)e->len;
                patch_bcond(e, at_neg, neg);
                j_fmov1(e, 0);
                a64_fneg(e, 0, 0, 4);
                uint32_t end = (uint32_t)e->len;
                patch_b(e, at_end, end);
                patch_b(e, at_end2, end);
                break;
            }
            case GLSL_M1_RADIANS:
                /* C: x*(float)M_PI/180.0f = (x*pi)/180, left-associative */
                j_fconst(e, 1, (float)M_PI);
                a64_fmul(e, 0, 0, 1, 4);
                j_fconst(e, 1, 180.0f);
                a64_fdiv(e, 0, 0, 1, 4);
                break;
            case GLSL_M1_DEGREES:
                j_fconst(e, 1, 180.0f);
                a64_fmul(e, 0, 0, 1, 4);
                j_fconst(e, 1, (float)M_PI);
                a64_fdiv(e, 0, 0, 1, 4);              /* x*180/(float)pi */
                break;
            default: break;
            }
            j_store_comp(c, na, i, 0);
            if(i < 3) exits[i] = j_comp_exit(c, i);
        }
        { uint32_t epi = (uint32_t)e->len;
          for(int i = 0; i < 3; ++i) patch_bcond(e, exits[i], epi); }
        j_math_header(c, na);
    } else if(bid == GLSL_BLT_MIN || bid == GLSL_BLT_MAX ||
              bid == GLSL_BLT_STEP || bid == GLSL_BLT_MOD) {
        /* map2: x = comp(A0,i), y = comp(A1,i), unrolled i=0..3 */
        uint32_t exits[3];
        for(int i = 0; i < 4; ++i) {
            j_load_comp(c, na, 0, i, 0);
            j_load_comp(c, na, 1, i, 1);
            if(bid == GLSL_BLT_MIN) j_fmin2(e, 0, 0, 1);
            else if(bid == GLSL_BLT_MAX) j_fmax2(e, 0, 0, 1);
            else if(bid == GLSL_BLT_STEP) {
                /* (y<x)?0:1 - NaN -> 1, matching the C ternary (MI = ordered) */
                a64_fcmp(e, 1, 0, 4);
                j_fmov1(e, 2);
                j_fmov0(e, 3);
                a64_fsel(e, 0, 3, 2, CC_MI, 4);
            } else {
                /* mod: x - y*floorf(x/(y!=0?y:1e-20f)). The guard applies to
                 * the DIVISOR only - the multiplier stays the original y, so
                 * y==0 yields x-0 == x (not x-1e-20*floor(...)). */
                a64_fcmp_zero(e, 1, 4);
                uint32_t at_nz = (uint32_t)e->len;
                em_bcond_label(e, 0, CC_NE);
                j_fconst(e, 2, 1e-20f);               /* y==0 -> divisor */
                uint32_t at_d = (uint32_t)e->len;
                em_b_label(e, 0);
                uint32_t nz = (uint32_t)e->len;
                patch_bcond(e, at_nz, nz);
                a64_fmov_reg(e, 2, 1, 4);
                uint32_t dd = (uint32_t)e->len;
                patch_b(e, at_d, dd);
                a64_fdiv(e, 3, 0, 2, 4);
                a64_frint(e, 3, 3, 4, A64_FRINTM);
                a64_fmul(e, 3, 1, 3, 4);              /* original y * floor */
                a64_fsub(e, 0, 0, 3, 4);
            }
            j_store_comp(c, na, i, 0);
            if(i < 3) exits[i] = j_comp_exit(c, i);
        }
        { uint32_t epi = (uint32_t)e->len;
          for(int i = 0; i < 3; ++i) patch_bcond(e, exits[i], epi); }
        j_math_header(c, na);
    } else if(bid == GLSL_BLT_DOT) {
        j_dot_acc(c, na, 0, 1, 0);
        j_math_scalar_top(c, na);
    } else if(bid == GLSL_BLT_LENGTH) {
        j_dot_acc(c, na, 0, 0, 1);
        a64_fsqrt(e, 0, 0, 4);
        j_math_scalar_top(c, na);
    } else if(bid == GLSL_BLT_NORMALIZE) {
        /* L = vlen(A0) first (reads the original components), then c[i]/=L
         * only when L != 0. C does *out = A[0] and the result slot IS A0's
         * slot, so n/mat/samp/c[i>=n] stay exactly as they were - no header. */
        j_dot_acc(c, na, 0, 0, 1);
        a64_fsqrt(e, 0, 0, 4);
        a64_fcmp_zero(e, 0, 4);
        uint32_t at_zero = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_EQ);                  /* L==0 -> keep A0 */
        a64_fmov_reg(e, 1, 0, 4);                     /* v1 = L */
        uint32_t exits[3];
        for(int i = 0; i < 4; ++i) {
            j_load_comp(c, na, 0, i, 0);
            a64_fdiv(e, 0, 0, 1, 4);
            j_store_comp(c, na, i, 0);
            if(i < 3) exits[i] = j_comp_exit(c, i);
        }
        uint32_t keep = (uint32_t)e->len;
        patch_bcond(e, at_zero, keep);
        for(int i = 0; i < 3; ++i) patch_bcond(e, exits[i], keep);
    } else if(bid == GLSL_BLT_MIX) {
        /* x*(1-a)+y*a, exact C evaluation order */
        uint32_t exits[3];
        for(int i = 0; i < 4; ++i) {
            j_load_comp(c, na, 0, i, 0);
            j_load_comp(c, na, 1, i, 1);
            j_load_comp(c, na, 2, i, 2);
            j_fmov1(e, 3);
            a64_fsub(e, 3, 3, 2, 4);                  /* 1-a */
            a64_fmul(e, 0, 0, 3, 4);                  /* x*(1-a) */
            a64_fmul(e, 1, 1, 2, 4);                  /* y*a */
            a64_fadd(e, 0, 0, 1, 4);
            j_store_comp(c, na, i, 0);
            if(i < 3) exits[i] = j_comp_exit(c, i);
        }
        { uint32_t epi = (uint32_t)e->len;
          for(int i = 0; i < 3; ++i) patch_bcond(e, exits[i], epi); }
        j_math_header(c, na);
    } else if(bid == GLSL_BLT_CLAMP) {
        /* fmin2(fmax2(x,lo),hi); *out = A[0] in place, no header needed */
        uint32_t exits[3];
        for(int i = 0; i < 4; ++i) {
            j_load_comp(c, na, 0, i, 0);
            j_load_comp(c, na, 1, i, 1);
            j_load_comp(c, na, 2, i, 2);
            j_fmax2(e, 0, 0, 1);
            j_fmin2(e, 0, 0, 2);
            j_store_comp(c, na, i, 0);
            if(i < 3) exits[i] = j_comp_exit(c, i);
        }
        { uint32_t epi = (uint32_t)e->len;
          for(int i = 0; i < 3; ++i) patch_bcond(e, exits[i], epi); }
    } else if(bid == GLSL_BLT_SMOOTHSTEP) {
        /* t = (denom!=0)?(x-e0)/denom:0; clamp(t,0,1); t*t*(3-2t) */
        uint32_t exits[3];
        for(int i = 0; i < 4; ++i) {
            j_load_comp(c, na, 0, i, 0);              /* e0 */
            j_load_comp(c, na, 1, i, 1);              /* e1 */
            j_load_comp(c, na, 2, i, 2);              /* x */
            a64_fsub(e, 3, 1, 0, 4);                  /* denom = e1-e0 */
            a64_fsub(e, 2, 2, 0, 4);                  /* x-e0 */
            a64_fcmp_zero(e, 3, 4);
            uint32_t at_nz = (uint32_t)e->len;
            em_bcond_label(e, 0, CC_NE);
            j_fmov0(e, 2);                            /* denom==0 -> t=0 */
            uint32_t at_t = (uint32_t)e->len;
            em_b_label(e, 0);
            uint32_t nz = (uint32_t)e->len;
            patch_bcond(e, at_nz, nz);
            a64_fdiv(e, 2, 2, 3, 4);
            uint32_t tt = (uint32_t)e->len; patch_b(e, at_t, tt);
            j_fmov0(e, 3);
            j_fmax2(e, 2, 2, 3);                      /* fmax2(t,0) */
            j_fmov1(e, 3);
            j_fmin2(e, 2, 2, 3);                      /* fmin2(...,1) */
            a64_fmul(e, 0, 2, 2, 4);                  /* t*t */
            j_fconst(e, 3, 3.0f);
            j_fconst(e, 4, 2.0f);
            a64_fmul(e, 4, 4, 2, 4);                  /* 2*t */
            a64_fsub(e, 3, 3, 4, 4);                  /* 3-2t */
            a64_fmul(e, 0, 0, 3, 4);                  /* t*t*(3-2t) */
            j_store_comp(c, na, i, 0);
            if(i < 3) exits[i] = j_comp_exit(c, i);
        }
        { uint32_t epi = (uint32_t)e->len;
          for(int i = 0; i < 3; ++i) patch_bcond(e, exits[i], epi); }
        j_math_header(c, na);
    }
    /* common tail: native body ends with sp/pc advance + dispatch; the
     * matrix guards branch past it straight into the shared fallback. */
    j_math_finish(c, pc, na);
    uint32_t fb = (uint32_t)e->len;
    for(int k = 0; k < na; ++k) patch_bcond(e, fb_at[k], fb);
    emit_fallback(c, pc);
    return 1;
}

/* ---- per-opcode bodies ---- */
static unsigned g_native_mask = ~0u;   /* EWEB_GLSL_JITMASK: bit per opcode, 0=fallback */
static int g_tex_native = 1;           /* EWEB_GLSL_JIT_TEX=0: texture2D via fallback */
static int g_math_native = 1;          /* EWEB_GLSL_JIT_MATH=0: math builtins via fallback */
static int g_direct = 1;               /* EWEB_GLSL_JIT_DIRECT=0: LOADX/LOADU/STOREX and the
                                        * non-inline BIN shapes back through glsl_bc_fallback */

/* BIN outside the inline shapes: do_binop(op, a, b, a) called directly on the
 * two top slots (matrix algebra, vec∘scalar, ...), then pop. */
static void emit_bin_slow(JCtx* c, int pc) {
    Em* e = &c->em;
    if(!g_direct) { emit_fallback(c, pc); return; }
    a64_mov32_imm(e, 0, (uint32_t)c->b->code[pc].a);
    a64_sub_imm64(e, 1, 24, 2 * VALSZ);
    a64_sub_imm64(e, 2, 24, VALSZ);
    a64_mov64_imm(e, 16, (uint64_t)(uintptr_t)glsl_jit_binop);
    a64_blr(e, 16);
    a64_sub_imm32(e, 23, 23, 1);
    a64_sub_imm64(e, 24, 24, VALSZ);
    emit_next(c, pc);
}

/* scalar / scalar and scalar comparisons, bit-identical to do_binop:
 *   DIV: (y != 0) ? x / y : (x != 0 ? (x > 0 ? +INF : -INF) : +0)
 *   EQ/NE/LT/GT/LE/GE: IEEE compares, false on unordered except NE.
 * Any other shape (vector, matrix, n == 0) takes emit_bin_slow. */
static void emit_bin_scalar(JCtx* c, int pc, int op) {
    Em* e = &c->em;
    a64_ldr_imm32(e, 16, 24, OFF_MAT - 2 * VALSZ);       /* a.mat */
    a64_ldr_imm32(e, 17, 24, OFF_MAT - VALSZ);           /* b.mat */
    a64_orr_reg32(e, 16, 16, 17);
    a64_cmp_imm32(e, 16, 0);
    uint32_t at_s1 = (uint32_t)e->len;
    em_bcond_label(e, 0, CC_NE);
    a64_ldr_imm32(e, 16, 24, OFF_N - 2 * VALSZ);         /* a.n */
    a64_cmp_imm32(e, 16, 1);
    uint32_t at_s2 = (uint32_t)e->len;
    em_bcond_label(e, 0, CC_NE);
    a64_ldr_imm32(e, 17, 24, OFF_N - VALSZ);             /* b.n */
    a64_cmp_imm32(e, 17, 1);
    uint32_t at_s3 = (uint32_t)e->len;
    em_bcond_label(e, 0, CC_NE);
    j_fldr(e, 0, 24, OFF_C - 2 * VALSZ, 4);              /* x */
    j_fldr(e, 1, 24, OFF_C - VALSZ, 4);                  /* y */
    if(op == OP_DIV) {
        a64_fcmp_zero(e, 1, 4);
        uint32_t at_div = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);                     /* y != 0 (or NaN) -> x / y */
        a64_fcmp_zero(e, 0, 4);
        a64_mov32_imm(e, 16, 0x7F800000u);               /* +INF */
        a64_mov32_imm(e, 17, 0xFF800000u);               /* -INF */
        a64_csel64(e, 16, 16, 17, CC_GT);                /* x > 0 ? +INF : -INF (NaN -> -INF) */
        a64_csel64(e, 16, 31, 16, CC_EQ);                /* x == 0 -> +0 */
        a64_fmov_gpr_fpr(e, 0, 16, 1, 4);
        uint32_t at_wr = (uint32_t)e->len;
        em_b_label(e, 0);
        uint32_t l_div = (uint32_t)e->len;
        patch_bcond(e, at_div, l_div);
        a64_fdiv(e, 0, 0, 1, 4);
        uint32_t l_wr = (uint32_t)e->len;
        patch_b(e, at_wr, l_wr);
    } else {
        /* after fcmp: MI = less, GT = greater, LS = less-or-equal, GE =
         * greater-or-equal, EQ = equal - all false on unordered; NE true. */
        uint32_t cond = op == OP_EQ ? CC_EQ : op == OP_NE ? CC_NE : op == OP_LT ? CC_MI :
                        op == OP_GT ? CC_GT : op == OP_LE ? CC_LS : CC_GE;
        a64_fcmp(e, 0, 1, 4);
        a64_mov32_imm(e, 16, 0x3F800000u);               /* 1.0f */
        a64_csel64(e, 16, 16, 31, cond);
        a64_fmov_gpr_fpr(e, 0, 16, 1, 4);
    }
    a64_sub_imm32(e, 23, 23, 1);
    a64_sub_imm64(e, 24, 24, VALSZ);
    emit_scalar_bool_top(c);                             /* n=1, c0=s0, rest 0 */
    emit_next(c, pc);
    uint32_t slow = (uint32_t)e->len;
    patch_bcond(e, at_s1, slow);
    patch_bcond(e, at_s2, slow);
    patch_bcond(e, at_s3, slow);
    emit_bin_slow(c, pc);
}

/* push / store an external (varying, attribute, uniform, built-in) through
 * the direct helpers; the interned name pointer lives as long as the shader. */
static void emit_ext(JCtx* c, int pc) {
    Em* e = &c->em;
    bc_insn* in = &c->b->code[pc];
    if(!g_direct || in->name == NULL) { emit_fallback(c, pc); return; }
    if(in->op == BC_STOREX) {
        a64_mov_reg64(e, 0, 20);
        a64_mov64_imm(e, 1, (uint64_t)(uintptr_t)in->name);
        a64_sub_imm64(e, 2, 24, VALSZ);
        a64_mov64_imm(e, 16, (uint64_t)(uintptr_t)glsl_jit_storex);
        a64_blr(e, 16);
        emit_next(c, pc);
        return;
    }
    emit_bounds(c);
    a64_mov_reg64(e, 0, 20);
    a64_mov64_imm(e, 1, (uint64_t)(uintptr_t)in->name);
    a64_mov_reg64(e, 2, 24);
    a64_mov64_imm(e, 16, (uint64_t)(uintptr_t)(in->op == BC_LOADX ? glsl_jit_loadx : glsl_jit_loadu));
    a64_blr(e, 16);
    a64_add_imm32(e, 23, 23, 1);
    a64_add_imm64(e, 24, 24, VALSZ);
    emit_next(c, pc);
}

static void emit_op(JCtx* c, int pc) {
    Em* e = &c->em;
    glsl_bc* b = c->b;
    bc_insn* in = &b->code[pc];
    if(in->op < 28 && !(g_native_mask & (1u << in->op))) { emit_fallback(c, pc); return; }
    switch(in->op) {
    case BC_PUSHC: {
        emit_bounds(c);
        a64_mov32_imm(e, 16, 1);
        a64_str_imm32(e, 16, 24, OFF_N);                 /* n = 1 */
        a64_mov32_imm(e, 16, fbits(in->f));
        a64_fmov_gpr_fpr(e, 0, 16, 1, 4);
        j_fstr(e, 0, 24, OFF_C, 4);                    /* c[0] = f */
        a64_str_imm64(e, 31, 24, OFF_C + 4);             /* c1,c2 = 0 */
        a64_str_imm64(e, 31, 24, OFF_C + 12);            /* c3,mat = 0 */
        a64_str_imm32(e, 31, 24, OFF_SAMP);              /* samp = 0 */
        a64_add_imm32(e, 23, 23, 1);
        a64_add_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        break;
    }
    case BC_PUSHV: {
        emit_bounds(c);
        a64_ldr_imm64(e, 16, 21, c->consts_off);         /* b->consts */
        a64_mov64_imm(e, 17, (uint64_t)in->a * VALSZ);
        a64_add_reg64(e, 17, 17, 16);
        emit_copy(c, 17, 24);
        a64_add_imm32(e, 23, 23, 1);
        a64_add_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        break;
    }
    case BC_PUSHZ: {
        emit_bounds(c);
        a64_mov32_imm(e, 16, (uint32_t)in->a);
        a64_str_imm32(e, 16, 24, OFF_N);
        j_fmov0(e, 0);
        j_fstr(e, 0, 24, OFF_C, 4);                    /* c[0] = 0 */
        a64_str_imm64(e, 31, 24, OFF_C + 4);             /* c1,c2 = 0 */
        a64_str_imm64(e, 31, 24, OFF_C + 12);            /* c3,mat = 0 */
        a64_str_imm32(e, 31, 24, OFF_SAMP);
        a64_add_imm32(e, 23, 23, 1);
        a64_add_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        break;
    }
    case BC_LOADL: {
        emit_bounds(c);
        a64_mov64_imm(e, 16, (uint64_t)in->a * VALSZ);
        a64_add_reg64(e, 16, 16, 19);                    /* &locals[slot] */
        emit_copy(c, 16, 24);
        a64_add_imm32(e, 23, 23, 1);
        a64_add_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        break;
    }
    case BC_STOREL: {
        a64_mov64_imm(e, 16, (uint64_t)in->a * VALSZ);
        a64_add_reg64(e, 16, 16, 19);                    /* dst = &locals[slot] */
        a64_sub_imm64(e, 17, 24, VALSZ);                 /* src = top */
        emit_copy(c, 17, 16);
        emit_next(c, pc);
        break;
    }
    case BC_POP:
        a64_sub_imm32(e, 23, 23, 1);
        a64_sub_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        break;
    case BC_DUP: {
        emit_bounds(c);
        a64_sub_imm64(e, 16, 24, VALSZ);
        emit_copy(c, 16, 24);
        a64_add_imm32(e, 23, 23, 1);
        a64_add_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        break;
    }
    case BC_SWAP: {
        /* both operands must be non-matrix: a 32-byte swap leaves m[1..] in
         * place, which is only sound while mat==0 (m[] never read). */
        a64_ldr_imm32(e, 16, 24, OFF_MAT - VALSZ);
        a64_ldr_imm32(e, 17, 24, OFF_MAT - 2 * VALSZ);
        a64_orr_reg32(e, 16, 16, 17);
        a64_cmp_imm32(e, 16, 0);
        uint32_t at_ne = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);                     /* -> fallback */
        /* 32-byte swap with single-register ldr/str (4-aligned addresses) */
        for(int off = 0; off < 32; off += 8) {
            a64_ldr_imm64(e, 16, 24, -VALSZ + off);
            a64_ldr_imm64(e, 17, 24, -2 * VALSZ + off);
            a64_str_imm64(e, 16, 24, -2 * VALSZ + off);
            a64_str_imm64(e, 17, 24, -VALSZ + off);
        }
        emit_next(c, pc);
        uint32_t fb = (uint32_t)e->len;
        patch_bcond(e, at_ne, fb);
        emit_fallback(c, pc);
        break;
    }
    case BC_LOADX:
    case BC_LOADU:
    case BC_STOREX:
        emit_ext(c, pc);
        break;
    case BC_BIN: {
        int op = in->a;
        if(g_direct && (op == OP_DIV || (op >= OP_EQ && op <= OP_GE))) { emit_bin_scalar(c, pc, op); break; }
        if(op != OP_ADD && op != OP_SUB && op != OP_MUL) { emit_bin_slow(c, pc); break; }
        uint32_t neon = op == OP_ADD ? NEON_FADD_S : op == OP_SUB ? NEON_FSUB_S : NEON_FMUL_S;
        /* shape guard: any matrix -> fallback (do_binop matrix algebra) */
        a64_ldr_imm32(e, 16, 24, OFF_MAT - 2 * VALSZ);   /* a.mat */
        a64_ldr_imm32(e, 17, 24, OFF_MAT - VALSZ);       /* b.mat */
        a64_orr_reg32(e, 16, 16, 17);
        a64_cmp_imm32(e, 16, 0);
        uint32_t at_fb1 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);
        a64_ldr_imm32(e, 16, 24, OFF_N - 2 * VALSZ);     /* a.n */
        a64_ldr_imm32(e, 17, 24, OFF_N - VALSZ);         /* b.n */
        a64_cmp_imm32(e, 16, 1);
        uint32_t at_vec = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);                     /* a.n != 1 -> vec check */
        a64_cmp_imm32(e, 17, 1);
        uint32_t at_fb2 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);                     /* scalar x vec -> fallback */
        /* scalar x scalar */
        j_fldr(e, 0, 24, OFF_C - 2 * VALSZ, 4);
        j_fldr(e, 1, 24, OFF_C - VALSZ, 4);
        if(op == OP_ADD) a64_fadd(e, 0, 0, 1, 4);
        else if(op == OP_SUB) a64_fsub(e, 0, 0, 1, 4);
        else a64_fmul(e, 0, 0, 1, 4);
        a64_mov32_imm(e, 16, 1);
        a64_str_imm32(e, 16, 24, OFF_N - 2 * VALSZ);
        j_fstr(e, 0, 24, OFF_C - 2 * VALSZ, 4);
        a64_str_imm64(e, 31, 24, OFF_C + 4 - 2 * VALSZ); /* c1,c2 = 0 */
        a64_str_imm64(e, 31, 24, OFF_C + 12 - 2 * VALSZ);/* c3,mat = 0 */
        a64_str_imm32(e, 31, 24, OFF_SAMP - 2 * VALSZ);
        a64_sub_imm32(e, 23, 23, 1);
        a64_sub_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        /* vec x vec, equal n >= 2: NEON 4 lanes, zero the unused tail */
        uint32_t vec = (uint32_t)e->len;
        patch_bcond(e, at_vec, vec);
        a64_cmp_reg32(e, 16, 17);
        uint32_t at_fb3 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_NE);                     /* unequal n -> fallback */
        a64_cmp_imm32(e, 16, 2);
        uint32_t at_fb4 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_LO);
        j_fldr(e, 16, 24, OFF_C - 2 * VALSZ, 16);      /* a.c[0..3] */
        j_fldr(e, 17, 24, OFF_C - VALSZ, 16);          /* b.c[0..3] */
        /* samples are already .4s with Rm=17/Rn=16/Rd=16 (clang-verified).
         * Do NOT route through a64_neon_w: it clears bits 23:22, but FSUB
         * encodes its opcode in bit 23 (0x4EB1D610) and would become FADD. */
        em_word(e, neon);                                /* v16.4s op v17.4s */
        a64_str_imm32(e, 16, 24, OFF_N - 2 * VALSZ);     /* n = a.n */
        j_fstr(e, 16, 24, OFF_C - 2 * VALSZ, 16);
        a64_str_imm32(e, 31, 24, OFF_MAT - 2 * VALSZ);
        a64_str_imm32(e, 31, 24, OFF_SAMP - 2 * VALSZ);
        a64_cmp_imm32(e, 16, 4);
        uint32_t at_tdone = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_EQ);
        a64_cmp_imm32(e, 16, 3);
        uint32_t at_z3 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_EQ);
        a64_str_imm32(e, 31, 24, OFF_C + 8 - 2 * VALSZ); /* n==2: c2 = 0 */
        uint32_t z3 = (uint32_t)e->len;
        patch_bcond(e, at_z3, z3);
        a64_str_imm32(e, 31, 24, OFF_C + 12 - 2 * VALSZ);/* c3 = 0 */
        uint32_t tdone = (uint32_t)e->len;
        patch_bcond(e, at_tdone, tdone);
        a64_sub_imm32(e, 23, 23, 1);
        a64_sub_imm64(e, 24, 24, VALSZ);
        emit_next(c, pc);
        uint32_t fb = (uint32_t)e->len;
        patch_bcond(e, at_fb1, fb);
        patch_bcond(e, at_fb2, fb);
        patch_bcond(e, at_fb3, fb);
        patch_bcond(e, at_fb4, fb);
        emit_bin_slow(c, pc);
        break;
    }
    case BC_UN: {
        if(in->a == UN_NEG) {
            a64_ldr_imm32(e, 16, 24, OFF_MAT - VALSZ);
            a64_cmp_imm32(e, 16, 0);
            uint32_t at_fb = (uint32_t)e->len;
            em_bcond_label(e, 0, CC_NE);                 /* matrix -> fallback */
            a64_ldr_imm32(e, 16, 24, OFF_N - VALSZ);     /* n */
            uint32_t done[3];
            for(int i = 0; i < 4; ++i) {
                j_fldr(e, 0, 24, OFF_C + 4 * i - VALSZ, 4);
                a64_fneg(e, 0, 0, 4);
                j_fstr(e, 0, 24, OFF_C + 4 * i - VALSZ, 4);
                if(i < 3) {
                    a64_cmp_imm32(e, 16, (uint32_t)(i + 2));
                    done[i] = (uint32_t)e->len;
                    em_bcond_label(e, 0, CC_LT);         /* n < i+2 -> stop */
                }
            }
            uint32_t dn = (uint32_t)e->len;
            for(int i = 0; i < 3; ++i) patch_bcond(e, done[i], dn);
            emit_next(c, pc);
            uint32_t fb = (uint32_t)e->len;
            patch_bcond(e, at_fb, fb);
            emit_fallback(c, pc);
        } else if(in->a == UN_NOT) {
            a64_ldr_imm32(e, 16, 24, OFF_N - VALSZ);
            a64_cmp_imm32(e, 16, 1);
            uint32_t f1 = (uint32_t)e->len;
            em_bcond_label(e, 0, CC_LT);                 /* n < 1 -> falsy */
            j_fldr(e, 0, 24, OFF_C - VALSZ, 4);
            a64_fcmp_zero(e, 0, 4);
            uint32_t f2 = (uint32_t)e->len;
            em_bcond_label(e, 0, CC_EQ);                 /* c0 == 0 -> falsy */
            j_fmov0(e, 0);                               /* truthy -> !t = 0 */
            uint32_t at_w = (uint32_t)e->len;
            em_b_label(e, 0);
            uint32_t fl = (uint32_t)e->len;
            patch_bcond(e, f1, fl);
            patch_bcond(e, f2, fl);
            j_fmov1(e, 0);                               /* falsy -> !t = 1 */
            uint32_t wr = (uint32_t)e->len;
            patch_b(e, at_w, wr);
            emit_scalar_bool_top(c);
            emit_next(c, pc);
        } else {
            emit_fallback(c, pc);
        }
        break;
    }
    case BC_SWIZ: {
        int ncomp = in->a;
        if(ncomp < 1 || ncomp > 4) { emit_fallback(c, pc); break; }
        /* base = top; comp(base, sel): n==1 broadcasts c0, sel>=n gives 0 */
        a64_ldr_imm32(e, 16, 24, OFF_N - VALSZ);         /* base.n */
        j_fldr(e, 0, 24, OFF_C - VALSZ, 4);
        j_fldr(e, 1, 24, OFF_C + 4 - VALSZ, 4);
        j_fldr(e, 2, 24, OFF_C + 8 - VALSZ, 4);
        j_fldr(e, 3, 24, OFF_C + 12 - VALSZ, 4);
        for(int i = 0; i < ncomp; ++i) {
            int sel = (in->b >> (2 * i)) & 3;
            uint32_t out = 4 + (uint32_t)i;
            if(sel == 0) {
                a64_cmp_imm32(e, 16, 1);
                uint32_t a_c0 = (uint32_t)e->len;
                em_bcond_label(e, 0, CC_HS);             /* n >= 1 -> c0 */
                j_fmov0(e, out);                         /* n == 0 -> 0 */
                uint32_t a_st = (uint32_t)e->len;
                em_b_label(e, 0);
                uint32_t l_c0 = (uint32_t)e->len;
                patch_bcond(e, a_c0, l_c0);
                a64_fmov_reg(e, out, 0, 4);
                uint32_t l_st = (uint32_t)e->len;
                patch_b(e, a_st, l_st);
            } else {
                a64_cmp_imm32(e, 16, 1);
                uint32_t a_c0 = (uint32_t)e->len;
                em_bcond_label(e, 0, CC_EQ);             /* n==1 -> c0 */
                a64_cmp_imm32(e, 16, (uint32_t)(sel + 1));
                uint32_t a_cs = (uint32_t)e->len;
                em_bcond_label(e, 0, CC_HS);             /* n >= sel+1 -> c[sel] */
                j_fmov0(e, out);                         /* else 0 */
                uint32_t a_st = (uint32_t)e->len;
                em_b_label(e, 0);
                uint32_t l_c0 = (uint32_t)e->len;
                patch_bcond(e, a_c0, l_c0);
                a64_fmov_reg(e, out, 0, 4);
                uint32_t a_st2 = (uint32_t)e->len;
                em_b_label(e, 0);
                uint32_t l_cs = (uint32_t)e->len;
                patch_bcond(e, a_cs, l_cs);
                a64_fmov_reg(e, out, (uint32_t)sel, 4);
                uint32_t l_st = (uint32_t)e->len;
                patch_b(e, a_st, l_st);
                patch_b(e, a_st2, l_st);
            }
            j_fstr(e, out, 24, OFF_C + 4 * i - VALSZ, 4);
        }
        a64_mov32_imm(e, 17, (uint32_t)ncomp);
        a64_str_imm32(e, 17, 24, OFF_N - VALSZ);
        a64_str_imm64(e, 31, 24, OFF_MAT - VALSZ);       /* mat,samp = 0 */
        if(ncomp == 1) {
            a64_str_imm64(e, 31, 24, OFF_C + 4 - VALSZ); /* c1,c2 = 0 */
            a64_str_imm32(e, 31, 24, OFF_C + 12 - VALSZ);/* c3 = 0 */
        } else if(ncomp == 2) {
            a64_str_imm64(e, 31, 24, OFF_C + 8 - VALSZ); /* c2,c3 = 0 */
        } else if(ncomp == 3) {
            a64_str_imm32(e, 31, 24, OFF_C + 12 - VALSZ);
        }
        emit_next(c, pc);
        break;
    }
    case BC_JMP: {
        emit_guard(c, pc, in->a);
        a64_mov32_imm(e, 22, (uint32_t)in->a);
        j_b_pc(c, in->a);
        break;
    }
    case BC_JZ: case BC_JNZ: {
        int jz = in->op == BC_JZ;
        /* truthy test on top, then pop */
        a64_ldr_imm32(e, 16, 24, OFF_N - VALSZ);
        a64_cmp_imm32(e, 16, 1);
        uint32_t f1 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_LT);
        j_fldr(e, 0, 24, OFF_C - VALSZ, 4);
        a64_fcmp_zero(e, 0, 4);
        uint32_t f2 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_EQ);
        /* truthy path */
        a64_sub_imm32(e, 23, 23, 1);
        a64_sub_imm64(e, 24, 24, VALSZ);
        if(jz) {
            emit_next(c, pc);                            /* JZ: true -> fall through */
        } else {
            emit_guard(c, pc, in->a);                    /* JNZ: true -> jump */
            a64_mov32_imm(e, 22, (uint32_t)in->a);
            j_b_pc(c, in->a);
        }
        uint32_t fl = (uint32_t)e->len;
        patch_bcond(e, f1, fl);
        patch_bcond(e, f2, fl);
        /* falsy path */
        a64_sub_imm32(e, 23, 23, 1);
        a64_sub_imm64(e, 24, 24, VALSZ);
        if(jz) {
            emit_guard(c, pc, in->a);
            a64_mov32_imm(e, 22, (uint32_t)in->a);
            j_b_pc(c, in->a);
        } else {
            emit_next(c, pc);
        }
        break;
    }
    case BC_TOB: {
        a64_ldr_imm32(e, 16, 24, OFF_N - VALSZ);
        a64_cmp_imm32(e, 16, 1);
        uint32_t f1 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_LT);
        j_fldr(e, 0, 24, OFF_C - VALSZ, 4);
        a64_fcmp_zero(e, 0, 4);
        uint32_t f2 = (uint32_t)e->len;
        em_bcond_label(e, 0, CC_EQ);
        j_fmov1(e, 0);                                   /* truthy -> 1 */
        uint32_t at_w = (uint32_t)e->len;
        em_b_label(e, 0);
        uint32_t fl = (uint32_t)e->len;
        patch_bcond(e, f1, fl);
        patch_bcond(e, f2, fl);
        j_fmov0(e, 0);                                   /* falsy -> 0 */
        uint32_t wr = (uint32_t)e->len;
        patch_b(e, at_w, wr);
        emit_scalar_bool_top(c);
        emit_next(c, pc);
        break;
    }
    case BC_BLT: {
        /* texture2D(sampler, coord): one tight-ABI call to the interior
         * CLAMP+LINEAR sampler writing 4 floats straight into the result slot
         * (no glsl_val copy / builtin dispatch). Returns 0 -> general fallback. */
        if(in->a == GLSL_BLT_TEXTURE && in->b == 2 && g_tex_native) {
            a64_ldr_imm64(e, 16, 20, offsetof(run_t, sample_fast));
            a64_cmp_imm64(e, 16, 0);
            uint32_t at_null = (uint32_t)e->len;
            em_bcond_label(e, 0, CC_EQ);                 /* no fast fn -> fallback */
            a64_ldr_imm64(e, 0, 20, offsetof(run_t, ud)); /* x0 = ud */
            j_fldr(e, 0, 24, OFF_C - 2 * VALSZ, 4);       /* sampler.c0 */
            a64_fcvtzs(e, 1, 0, 4, 4);                    /* w1 = (int)unit */
            j_fldr(e, 0, 24, OFF_C - VALSZ, 4);           /* s0 = coord.c0 */
            j_fldr(e, 1, 24, OFF_C + 4 - VALSZ, 4);       /* s1 = coord.c1 */
            a64_sub_imm64(e, 2, 24, 2 * VALSZ);
            a64_add_imm64(e, 2, 2, OFF_C);                /* x2 = &result.c[0] */
            a64_blr(e, 16);
            a64_cmp_imm32(e, 0, 1);
            uint32_t at_ok = (uint32_t)e->len;
            em_bcond_label(e, 0, CC_EQ);
            uint32_t at_fb = (uint32_t)e->len;
            em_b_label(e, 0);                             /* ret!=1 -> fallback */
            uint32_t ok = (uint32_t)e->len;
            patch_bcond(e, at_ok, ok);
            a64_mov32_imm(e, 16, 4);
            a64_str_imm32(e, 16, 24, OFF_N - 2 * VALSZ);  /* n = 4 */
            a64_str_imm64(e, 31, 24, OFF_MAT - 2 * VALSZ);/* mat,samp = 0 */
            a64_sub_imm32(e, 23, 23, 1);
            a64_sub_imm64(e, 24, 24, VALSZ);
            emit_next(c, pc);
            uint32_t fb = (uint32_t)e->len;
            patch_bcond(e, at_null, fb);
            patch_b(e, at_fb, fb);
            emit_fallback(c, pc);
        } else if(g_math_native && emit_math_blt(c, pc, in->a, in->b)) {
            /* hot math builtin compiled inline (body emitted above) */
        } else {
            emit_fallback(c, pc);
        }
        break;
    }
    case BC_HALT:
        em_b_label(e, c->halt_idx);
        break;
    case BC_DISCARD:
        em_b_label(e, c->disc_idx);
        break;
    default:
        /* CTOR/CALL/RET/SWSTL/SWSTX/IDXD/IDXS and any unknown opcode: the
         * reference helper, semantics shared with bc_run. */
        emit_fallback(c, pc);
        break;
    }
}

/* ---- compile driver ---- */
void* glsl_jit_compile(glsl_bc* b) {
    if(b == NULL || b->ncode <= 0 || b->ncode > 200000) return NULL;
    { const char* m = getenv("EWEB_GLSL_JITMASK"); if(m) g_native_mask = (unsigned)strtoul(m, NULL, 0); }
    { const char* t = getenv("EWEB_GLSL_JIT_TEX"); if(t) g_tex_native = strcmp(t, "0") != 0; }
    { const char* m = getenv("EWEB_GLSL_JIT_MATH"); if(m) g_math_native = strcmp(m, "0") != 0; }
    { const char* d = getenv("EWEB_GLSL_JIT_DIRECT"); if(d) g_direct = strcmp(d, "0") != 0; }
    /* validate branch targets once; anything odd keeps the BC path */
    for(int i = 0; i < b->ncode; ++i) {
        bc_insn* in = &b->code[i];
        if(in->op == BC_JMP || in->op == BC_JZ || in->op == BC_JNZ)
            if(in->a < 0 || in->a >= b->ncode) return NULL;
    }
    JCtx c; memset(&c, 0, sizeof(c));
    c.b = b;
    c.vs_off = (int)offsetof(bc_state, vs);
    c.st_off = (int)offsetof(bc_state, sp);
    c.guard_rel = (int)offsetof(bc_state, guard) - c.st_off;
    c.consts_off = (int)offsetof(glsl_bc, consts);
    c.labels = (uint32_t*)calloc((size_t)b->ncode, sizeof(uint32_t));
    if(c.labels == NULL) return NULL;
    Em* e = &c.em;
    em_init(e);

    /* prologue: save callee-saved, load the convention registers */
    a64_stp_pre64(e, FP, LR, SP, -16);
    a64_mov_from_sp(e, FP);
    a64_stp_pre64(e, 19, 20, SP, -16);
    a64_stp_pre64(e, 21, 22, SP, -16);
    a64_stp_pre64(e, 23, 24, SP, -16);
    a64_stp_pre64(e, 25, 26, SP, -16);
    a64_stp_pre64(e, 27, 28, SP, -16);
    a64_mov_reg64(e, 19, 0);                 /* st */
    a64_mov_reg64(e, 20, 1);                 /* r */
    a64_mov_reg64(e, 21, 2);                 /* b */
    a64_mov_reg64(e, 25, 3);                 /* code base */
    a64_mov_reg64(e, 26, 4);                 /* fallback */
    a64_mov_reg64(e, 27, 5);                 /* table */
    a64_mov64_imm(e, 16, (uint64_t)c.st_off);
    a64_add_reg64(e, 28, 19, 16);            /* x28 = &st->sp */
    a64_ldr_imm32(e, 22, 28, 4);             /* pc */
    a64_ldr_imm32(e, 23, 28, 0);             /* sp */
    a64_mov32_imm(e, 16, VALSZ);
    a64_madd64(e, 24, 23, 16, 19);
    a64_mov64_imm(e, 16, (uint64_t)c.vs_off);
    a64_add_reg64(e, 24, 24, 16);            /* x24 = &vs[sp] */
    /* dispatch (falls through from the prologue) */
    j_ldr64_lsl3(e, 16, 27, 22);
    a64_br_reg(e, 16);
    /* full 92-byte copy subroutine: x0 = dst, x1 = src. Single-register
     * ldr/str only - value addresses are 4-aligned, LDP/STP would fault. */
    c.fullcopy_idx = (uint32_t)e->len;
    for(int off = 0; off < 88; off += 16) {
        a64_ldr_imm64(e, 2, 1, off);
        a64_ldr_imm64(e, 3, 1, off + 8);
        a64_str_imm64(e, 2, 0, off);
        a64_str_imm64(e, 3, 0, off + 8);
    }
    a64_ldr_imm32(e, 2, 1, 88);
    a64_str_imm32(e, 2, 0, 88);
    a64_ret(e);
    /* exits + epilogue */
    c.halt_idx = (uint32_t)e->len;
    a64_mov32_imm(e, 0, 1);
    uint32_t at_h = (uint32_t)e->len;
    em_b_label(e, 0);
    c.disc_idx = (uint32_t)e->len;
    a64_mov32_imm(e, 0, 0);
    uint32_t at_d = (uint32_t)e->len;
    em_b_label(e, 0);
    uint32_t epi = (uint32_t)e->len;
    patch_b(e, at_h, epi);
    patch_b(e, at_d, epi);
    a64_ldp_post64(e, 27, 28, SP, 16);
    a64_ldp_post64(e, 25, 26, SP, 16);
    a64_ldp_post64(e, 23, 24, SP, 16);
    a64_ldp_post64(e, 21, 22, SP, 16);
    a64_ldp_post64(e, 19, 20, SP, 16);
    a64_ldp_post64(e, FP, LR, SP, 16);
    a64_ret(e);
    /* instruction bodies */
    for(int pc = 0; pc < b->ncode; ++pc) {
        c.labels[pc] = (uint32_t)e->len;
        emit_op(&c, pc);
    }
    /* resolve pc branches now that every label is known */
    if(e->nfix + c.npf > e->capfix) {
        e->capfix = e->nfix + c.npf;
        e->fix = realloc(e->fix, e->capfix * sizeof(*e->fix));
    }
    for(size_t i = 0; i < c.npf; ++i) {
        e->fix[e->nfix].at = c.pf[i].at;
        e->fix[e->nfix].target = c.labels[c.pf[i].pc];
        e->fix[e->nfix].is_cond = c.pf[i].is_cond != 0;
        e->nfix++;
    }
    /* Drop placeholder fixups (target 0): those words were already patched
     * manually via patch_b/patch_bcond, and em_resolve would re-OR a stale
     * offset over them (target 0 = the prologue entry -> crash). No legitimate
     * branch targets index 0: every subroutine/label sits after the prologue. */
    {
        size_t kept = 0;
        for(size_t i = 0; i < e->nfix; ++i)
            if(e->fix[i].target != 0) e->fix[kept++] = e->fix[i];
        e->nfix = kept;
    }
    em_resolve(e);

    /* executable memory */
    size_t bytes = e->len * 4;
    size_t pg = (bytes + 4095) & ~(size_t)4095;
#ifdef __APPLE__
    void* p = mmap(NULL, pg, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT | MAP_NORESERVE, -1, 0);
    if(p == MAP_FAILED) { em_free(e); free(c.labels); free(c.pf); return NULL; }
    pthread_jit_write_protect_np(0);
    memcpy(p, e->buf, bytes);
    __builtin___clear_cache((char*)p, (char*)p + bytes);
    pthread_jit_write_protect_np(1);
#else
    void* p = mmap(NULL, pg, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if(p == MAP_FAILED) { em_free(e); free(c.labels); free(c.pf); return NULL; }
    memcpy(p, e->buf, bytes);
    if(mprotect(p, pg, PROT_READ | PROT_EXEC) != 0) {
        munmap(p, pg); em_free(e); free(c.labels); free(c.pf); return NULL;
    }
    __builtin___clear_cache((char*)p, (char*)p + bytes);
#endif
    glsl_jit* j = (glsl_jit*)malloc(sizeof(glsl_jit));
    if(j == NULL) { munmap(p, pg); em_free(e); free(c.labels); free(c.pf); return NULL; }
    j->exec = p; j->exec_size = pg; j->ncode = b->ncode;
    j->table = (uint64_t*)malloc((size_t)b->ncode * sizeof(uint64_t));
    if(j->table == NULL) { munmap(p, pg); free(j); em_free(e); free(c.labels); free(c.pf); return NULL; }
    for(int i = 0; i < b->ncode; ++i)
        j->table[i] = (uint64_t)(uintptr_t)p + (uint64_t)c.labels[i] * 4;
    if(getenv("EWEB_GLSL_JITDBG"))
        fprintf(stderr, "[glsljit] compiled ncode=%d bytes=%zu\n", b->ncode, bytes);
    if(getenv("EWEB_GLSL_JITDUMP")) {
        char path[64]; snprintf(path, sizeof(path), "/tmp/glsljit_%p.bin", (void*)j);
        FILE* fp = fopen(path, "wb");
        if(fp) { fwrite(e->buf, 4, e->len, fp); fclose(fp); fprintf(stderr, "[glsljit] dumped %s\n", path); }
    }
    em_free(e); free(c.labels); free(c.pf);
    return j;
}

int glsl_jit_run(void* jp, glsl_bc* b, run_t* r) {
    glsl_jit* j = (glsl_jit*)jp;
    bc_state st;
    st.sp = 0; st.pc = b->entry[b->main];
    st.lo = b->flo[b->main]; st.hi = b->fhi[b->main];
    st.csp = 0; st.guard = 2000000;
    r->bc_st = &st;
    r->bc_locals = st.locals; r->bc_slotname = b->slotname;
    r->bc_nglobals = b->nglobals; r->bc_lo = st.lo; r->bc_hi = st.hi;
    typedef int (*fn_t)(bc_state*, run_t*, glsl_bc*, void*, void*, uint64_t*);
    return ((fn_t)j->exec)(&st, r, b, j->exec, (void*)(uintptr_t)glsl_bc_fallback, j->table);
}

void glsl_jit_free(void* jp) {
    glsl_jit* j = (glsl_jit*)jp;
    if(j == NULL) return;
    munmap(j->exec, j->exec_size);
    free(j->table);
    free(j);
}

#else /* !__aarch64__: no JIT, the bytecode interpreter stays the fast path */

/* NULL is only reachable through <sys/mman.h> on aarch64, so the stub
 * branch needs its own declaration source. */
#include <stddef.h>

void* glsl_jit_compile(glsl_bc* b) { (void)b; return NULL; }
int glsl_jit_run(void* jp, glsl_bc* b, run_t* r) { (void)jp; (void)b; (void)r; return 1; }
void glsl_jit_free(void* jp) { (void)jp; }

#endif /* __aarch64__ */