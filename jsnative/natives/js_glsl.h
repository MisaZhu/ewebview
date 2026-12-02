/*
 * js_glsl.h - a minimal GLSL ES 1.00 subset interpreter.
 *
 * This is PURE C: it knows nothing about mario, the DOM, or WebGL state. It
 * compiles a vertex or fragment shader source into a small AST and executes
 * main() once per vertex / fragment. All interaction with the surrounding GL
 * state (attribute buffers, uniforms, varying storage, gl_Position /
 * gl_FragColor outputs) happens through two callbacks the caller supplies, so
 * the interpreter never owns any GL state itself.
 *
 * Supported subset (enough for real WebGL fingerprint / demo shaders, and a
 * genuinely useful general core):
 *   - types: float, int, bool, vec2, vec3, vec4 (ints/bools are stored as
 *     float scalars; sufficient for arithmetic + comparison in this subset),
 *     mat2, mat3, mat4 (column-major), sampler2D (a texture-unit index)
 *   - qualifiers: attribute, varying, uniform, const (interface reflection),
 *     precision statements (parsed and ignored); global variables with
 *     initializers (`float c=4000.0;`, const or bare) are evaluated once per
 *     run before main() and readable from main() and user functions
 *   - constructors: float()/int()/bool()/vec2()/vec3()/vec4() with the standard
 *     GLSL "fill components left to right, scalar broadcasts" rule;
 *     matN() identity / scalar-diagonal / column-fill constructors
 *   - swizzles: .x .y .z .w and .r .g .b .a (read, and read-modify-write on
 *     assignment targets)
 *   - operators: + - * / unary- , == != < > <= >= && || ! , ternary ?:,
 *     compound assignment += -= *= /=
 *     (component-wise for vec-vec, broadcast for vec-scalar, per GLSL;
 *     matN*vecN / vecN*matN / matN*matN use real matrix algebra, column-major)
 *   - builtins: radians degrees sin cos tan asin acos atan sinh.. (trig),
 *     abs sign floor ceil fract mod sqrt pow exp log exp2 log2 inversesqrt,
 *     min max clamp mix step smoothstep length distance dot cross normalize,
 *     reflect (scalar + vector forms), matrixCompMult, texture2D (real sampling
 *     when the caller supplies a glsl_sample_fn; vec4(0,0,0,1) stub otherwise)
 *   - statements: declaration (with optional initializer), assignment,
 *     expression statement, block, if/else, for, while, return, discard,
 *     break, continue, prefix/postfix ++ -- (desugared to +=1 / -=1)
 *   - arrays: fixed-size declarations and indexing (constant or dynamic).
 *     Elements are desugared to per-element named variables "a[0]", "a[1]"...
 *     so interface reflection and the caller's name-based getv/setv plumbing
 *     carry them unchanged; whole-array arguments bind element-wise.
 *   - user-defined functions: parameter lists (incl. array parameters),
 *     return values, recursion (depth-capped); names may shadow builtins
 *   - preprocessor: #define (object-like and function-like with argument
 *     substitution), #if/#ifdef/#ifndef/#else/#elif/#endif
 *
 * Deliberately unsupported (compile fails honestly, GL reports COMPILE_STATUS
 * false): structs. A shader needing these simply does not compile - which is
 * the correct WebGL behaviour, not a crash.
 */

#ifndef MARIO_JS_GLSL_H
#define MARIO_JS_GLSL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shader stage passed to glsl_compile. */
#define GLSL_STAGE_VERTEX   0
#define GLSL_STAGE_FRAGMENT 1

/* Interface-variable kinds reflected out of a compiled shader. */
#define GLSL_VAR_ATTRIB   0
#define GLSL_VAR_VARYING  1
#define GLSL_VAR_UNIFORM  2

/* A GLSL value. Scalars/vectors use n (1..4) + c[]; matrices set mat (2/3/4)
 * and store mat*mat elements in m[] COLUMN-MAJOR (m[col*mat+row]); samplers
 * set samp and carry the texture-unit index in c[0]. Exactly one shape is
 * active per value; zero-initialise before filling. */
typedef struct {
    int   n;        /* component count: 1, 2, 3 or 4 (mat: dimension) */
    float c[4];     /* components (only the first n are meaningful) */
    int   mat;      /* 0 = scalar/vector; 2/3/4 = mat2/mat3/mat4 */
    int   samp;     /* 1 = sampler2D (c[0] = texture unit) */
    float m[16];    /* matrix elements, column-major */
} glsl_val;

/* Opaque compiled shader. */
typedef struct glsl_shader glsl_shader;

/* Read an input by name (attribute / uniform / varying-in / gl_FragCoord ...).
 * Return 1 and fill *out when the name is a known input; return 0 to let the
 * interpreter substitute a zero value of the appropriate shape. */
typedef int (*glsl_getvar_fn)(void* ud, const char* name, glsl_val* out);

/* Write an output by name (gl_Position / gl_FragColor / gl_PointSize /
 * varying-out). Also used for read-modify-write of a swizzled interface var. */
typedef void (*glsl_setvar_fn)(void* ud, const char* name, const glsl_val* v);

/* Sample a 2D texture bound to `unit` at (s,t) in [0,1] texture space (the
 * caller applies wrap/filter). Return 1 and fill *out with a vec4 on success;
 * return 0 to fall back to the opaque-black stub. May be NULL (no sampling). */
typedef int (*glsl_sample_fn)(void* ud, int unit, float s, float t, glsl_val* out);

/* Tight-ABI texture fast path (native-JIT P2). Writes the four RGBA floats
 * (already scaled to [0,1]) to out4 and returns 1 when it handled the sample
 * itself (CLAMP_TO_EDGE + LINEAR, strictly interior texel block). Returns 0
 * to let the caller fall back to the general glsl_sample_fn. May be NULL.
 * Avoids the glsl_val copy / builtin dispatch of the general callback. */
typedef int (*glsl_sample_fast_fn)(void* ud, int unit, float s, float t, float* out4);

/* Compile GLSL `src` for `stage`. Returns an opaque shader, or NULL if the
 * source uses an unsupported construct / fails to parse (the honest "shader
 * did not compile" signal - the GL layer turns this into COMPILE_STATUS false).
 * `err` (optional, may be NULL) receives a mario_malloc'd message on failure. */
glsl_shader* glsl_compile(const char* src, int stage, char** err);

/* Free a compiled shader (NULL-safe). */
void glsl_free(glsl_shader* s);

/* Number of interface variables of `kind` (GLSL_VAR_*), and the name of the
 * i-th one. Used by the GL layer to hand out attribute / uniform locations. */
int         glsl_var_count(glsl_shader* s, int kind);
const char* glsl_var_name(glsl_shader* s, int kind, int i);
/* Shape of the i-th interface variable: matrix dimension (2/3/4, else 0) and
 * whether it is a sampler. Lets the GL layer size uniform storage correctly. */
int         glsl_var_mat(glsl_shader* s, int kind, int i);
int         glsl_var_sampler(glsl_shader* s, int kind, int i);
/* Scalar/vector component count of the i-th interface variable (1..4; 0 for
 * matrices/samplers or an out-of-range index). Lets the GL layer report the
 * exact GL type enum in getActiveAttrib / getActiveUniform. */
int         glsl_var_ncomp(glsl_shader* s, int kind, int i);

/* Solid-color fragment detection (performance fast path). When a fragment
 * shader's main() only assigns a vec4 UNIFORM to gl_FragColor (optionally
 * followed by one if-block that solely scales gl_FragColor.a, and any number
 * of side-effect-free local declarations), returns that uniform's name;
 * otherwise NULL. *has_alpha_if (optional) is set when the alpha-modulating
 * if is present: the caller must then prove the branch is dead (e.g. its
 * guard uniform makes the condition false) before skipping the interpreter. */
const char* glsl_solid_frag_uniform(glsl_shader* s, int* has_alpha_if);

/* Execute main() once. `ud`, `getv` and `setv` mediate every read/write of
 * interface variables and built-in inputs/outputs. Returns 1 on normal
 * completion, 0 if the shader executed `discard` (fragment stage). */
int glsl_run(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv);

/* glsl_run with a texture-sampling callback for texture2D() (NULL `sample`
 * behaves exactly like glsl_run). */
int glsl_run_ex(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv,
                glsl_sample_fn sample);

/* glsl_run_ex plus an optional tight-ABI texture fast path (see
 * glsl_sample_fast_fn). The native JIT uses it to inline interior
 * CLAMP+LINEAR bilinear sampling; the BC/AST paths ignore it. */
int glsl_run_ex2(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv,
                 glsl_sample_fn sample, glsl_sample_fast_fn sample_fast);

/* Per-thread run context for concurrent execution of one shader (the GL
 * layer's band rasterizer). Each running thread owns one, initialised once
 * with a distinct id; NULL means the single-threaded default context. */
typedef struct glsl_tctx { unsigned long long gen; } glsl_tctx;
void glsl_tctx_init(glsl_tctx* tc, unsigned id);

/* 1 when `s` may be run from several threads at once through glsl_run_ex3
 * (bytecode/JIT engine, no diagnostics armed). Call it on the launching
 * thread before the workers start: it also latches the env gates. */
int glsl_mt_safe(glsl_shader* s);

/* glsl_run_ex2 with an explicit thread context (see glsl_tctx). The callbacks
 * and `ud` must themselves be safe for the caller's threading. */
int glsl_run_ex3(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv,
                 glsl_sample_fn sample, glsl_sample_fast_fn sample_fast, glsl_tctx* tc);

#ifdef __cplusplus
}
#endif

#endif /* MARIO_JS_GLSL_H */
