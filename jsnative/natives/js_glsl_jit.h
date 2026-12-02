/*
 * js_glsl_jit.h - internal API of the optional aarch64 GLSL bytecode JIT.
 *
 * js_glsl.c calls these unconditionally; on non-aarch64 builds (or when the
 * JIT declines a program) compile returns NULL and the bytecode interpreter
 * remains the only fast path. The JIT never changes shader semantics: every
 * instruction it does not emit natively runs through glsl_bc_fallback, the
 * very same helpers bc_run uses.
 */
#ifndef JS_GLSL_JIT_H
#define JS_GLSL_JIT_H

#include "js_glsl_bc.h"

/* Compile a bytecode program to native code. Returns an opaque handle, or
 * NULL when the JIT is unavailable / declines (caller falls back to BC). */
void* glsl_jit_compile(glsl_bc* b);

/* Execute main() once through native code. `r` must be initialised exactly
 * like the bc_run path in glsl_run_ex (sh/ud/getv/setv/sample/nlocals/ugen).
 * Returns 1 on normal completion, 0 on discard - same contract as bc_run. */
int glsl_jit_run(void* jit, glsl_bc* b, run_t* r);

/* Release a handle from glsl_jit_compile (NULL-safe). */
void glsl_jit_free(void* jit);

#endif /* JS_GLSL_JIT_H */