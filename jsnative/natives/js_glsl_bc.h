/*
 * js_glsl_bc.h - internal shared definitions for the GLSL bytecode VM.
 *
 * js_glsl.c owns the compiler and the reference interpreter; the optional
 * aarch64 JIT (js_glsl_jit_a64.c) reuses the exact same value layout, slot
 * frame and per-instruction helpers (glsl_bc_fallback), so both engines stay
 * semantically identical. Not a public header - only these two TUs include it.
 */
#ifndef JS_GLSL_BC_H
#define JS_GLSL_BC_H

#include "js_glsl.h"

/* ------------------------------------------------------------------ */
/* Bytecode program (compiled from the AST by bc_compile)              */
/* ------------------------------------------------------------------ */
enum {
    BC_PUSHC, BC_PUSHV, BC_PUSHZ, BC_LOADL, BC_STOREL, BC_LOADX, BC_LOADU,
    BC_STOREX, BC_BIN, BC_UN, BC_SWIZ, BC_CTOR, BC_BLT, BC_CALL, BC_RET,
    BC_JMP, BC_JZ, BC_JNZ, BC_POP, BC_DUP, BC_TOB, BC_HALT, BC_DISCARD,
    BC_SWSTL, BC_SWSTX, BC_IDXD, BC_IDXS, BC_SWAP
};

typedef struct { int op, a, b; float f; const char* name; } bc_insn;

/* Builtin ids the JIT pattern-matches for native bodies (texture sampling +
 * hot math). Must equal the BLT_* enum in js_glsl.c (static-asserted there). */
enum {
    GLSL_BLT_TEXTURE = 1,
    GLSL_BLT_M1_BASE = 6,   /* component-wise 1-arg: id - base (0..17) */
    GLSL_BLT_ATAN = 24,
    GLSL_BLT_MIN, GLSL_BLT_MAX, GLSL_BLT_MOD, GLSL_BLT_POW, GLSL_BLT_STEP,
    GLSL_BLT_LENGTH, GLSL_BLT_DISTANCE, GLSL_BLT_DOT, GLSL_BLT_NORMALIZE,
    GLSL_BLT_CROSS, GLSL_BLT_REFLECT, GLSL_BLT_MIX, GLSL_BLT_CLAMP,
    GLSL_BLT_SMOOTHSTEP
};
/* m1 offsets (id - GLSL_BLT_M1_BASE), same order as js_glsl.c's m1 table */
enum {
    GLSL_M1_RADIANS, GLSL_M1_DEGREES, GLSL_M1_SIN, GLSL_M1_COS, GLSL_M1_TAN,
    GLSL_M1_ASIN, GLSL_M1_ACOS, GLSL_M1_ABS, GLSL_M1_SIGN, GLSL_M1_FLOOR,
    GLSL_M1_CEIL, GLSL_M1_FRACT, GLSL_M1_SQRT, GLSL_M1_EXP, GLSL_M1_LOG,
    GLSL_M1_EXP2, GLSL_M1_LOG2, GLSL_M1_INVERSESQRT
};

/* Operator ids carried in bc_insn.a (BC_BIN / BC_UN) - shared with the JIT,
 * which pattern-matches on them to pick native vs fallback bodies. */
enum { OP_ADD, OP_SUB, OP_MUL, OP_DIV,
       OP_EQ, OP_NE, OP_LT, OP_GT, OP_LE, OP_GE,
       OP_LAND, OP_LOR,
       OP_ASSIGN, OP_ADD_A, OP_SUB_A, OP_MUL_A, OP_DIV_A };

enum { UN_NEG, UN_POS, UN_NOT };

typedef struct {
    bc_insn* code; int ncode;
    glsl_val* consts; int nconsts;
    int* entry;               /* code entry per function, main last */
    int* flo; int* fhi;       /* locals slot range per function (dynamic idx) */
    int* poff; int* pslots;   /* flattened callee param slots per function */
    const char** slotname;    /* name of every locals slot (interned) */
    int nlocals, nglobals, main, stackmax;
} glsl_bc;

#define BC_MAXSLOTS 512
#define BC_MAXSTACK 512

/* ------------------------------------------------------------------ */
/* Run frame                                                           */
/* ------------------------------------------------------------------ */
/* Locals store INTERNED name pointers (parse-time pool), so lookup is a
 * pointer scan - no per-fragment strcmp, no 64-byte name copies. */
typedef struct { const char* name; glsl_val v; } local_t;

/* The bytecode value stack + locals frame. bc_run keeps one on its C stack;
 * the JIT keeps an identical frame and shares it with glsl_bc_fallback, so a
 * native instruction and a fallback instruction see the same slots. */
typedef struct bc_state {
    glsl_val locals[BC_MAXSLOTS];
    glsl_val vs[BC_MAXSTACK];
    int sp, pc, lo, hi;
    struct { int ret, lo, hi; } cs[33];
    int csp;
    int guard;                /* backward-jump budget (runaway loop guard) */
} bc_state;

typedef struct {
    glsl_shader* sh;
    void* ud; glsl_getvar_fn getv; glsl_setvar_fn setv;
    glsl_sample_fn sample;
    glsl_sample_fast_fn sample_fast;   /* tight-ABI interior sampler (JIT P2) */
    local_t locals[96]; int nlocals;
    /* Name-keyed direct-mapped local cache: the per-node lslot cache goes
     * stale whenever a user-function call shifts the local stack, and these
     * shaders call helpers per fragment - keying by the interned name pointer
     * stays valid across calls (validated against the slot on every hit). */
    struct { const char* name; int slot; } lcache[64];
    /* Uniform read cache: uniforms are constant for the whole draw, but the
     * search shaders re-read `resolution` dozens of times per fragment - each
     * read used to cross the getv callback and copy a full glsl_val. Only
     * declared uniforms are cached (varyings/attributes change per fragment,
     * gl_FragColor is read-modify-write). Entries carry the run generation so
     * the per-fragment run_t needs no memset of this table. */
    struct { unsigned long long gen; const char* name; glsl_val v; } ucache[32];
    unsigned long long ugen;
    int discarded, returned;
    int broke, continued;     /* loop control flags (break / continue) */
    glsl_val retval;          /* last return value (user-function calls) */
    int depth;                /* user-function call depth (recursion guard) */
    /* Bytecode run view: bc_run keeps locals in its own frame, so the
     * vector/matrix index fallback resolves bases through these (NULL on
     * the AST path, where r->locals is authoritative). */
    glsl_val* bc_locals; const char** bc_slotname;
    int bc_lo, bc_hi, bc_nglobals;
    /* Active bytecode frame (NULL on the AST path). The JIT spills its
     * register-held sp/pc here before every fallback call. */
    struct bc_state* bc_st;
} run_t;

/* Execute ONE bytecode instruction at `pc` through the reference helpers.
 * Returns 0 = continue, 1 = halt (run result 1), 2 = discard (run result 0).
 * The JIT emits a call to this for every instruction it does not compile
 * natively, so semantics are shared with bc_run by construction. */
int glsl_bc_fallback(glsl_bc* b, run_t* r, int pc);

/* Direct helpers for the instructions the JIT calls most (external reads and
 * writes, binary ops outside its inline shapes): the bodies of bc_op_loadx /
 * bc_op_loadu / bc_op_storex / do_binop without the per-instruction dispatch
 * and frame spill of glsl_bc_fallback. The native code owns sp/pc; `dst` is
 * the slot being pushed, `src` the top of stack, `a` receives the result. */
void glsl_jit_loadx(run_t* r, const char* name, glsl_val* dst);
void glsl_jit_loadu(run_t* r, const char* name, glsl_val* dst);
void glsl_jit_storex(run_t* r, const char* name, const glsl_val* src);
void glsl_jit_binop(int op, glsl_val* a, const glsl_val* b);

#endif /* JS_GLSL_BC_H */