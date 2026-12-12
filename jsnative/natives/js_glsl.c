/*
 * js_glsl.c - implementation of the GLSL ES 1.00 subset interpreter declared
 * in js_glsl.h. Pure C, no mario / DOM / GL dependency: it only parses a
 * shader into an AST and executes main() through caller-supplied get/set
 * callbacks. See js_glsl.h for the supported subset and the design rationale.
 */

#include "js_glsl.h"
#include "js_glsl_bc.h"
#include "js_glsl_jit.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <ctype.h>
#include <pthread.h>

/* The aarch64 JIT emits builtin math as separate FMUL/FADD/FSUB, so the C
 * reference must not contract them into FMADD/FMSUB: contraction is worth
 * ~1 ULP and would make JIT vs BC/AST differ bit-wise (and vary with the
 * optimization level). Pin it here rather than in the build flags so every
 * gate (-O2, -Oz, ASan) evaluates the builtins identically. */
#pragma STDC FP_CONTRACT OFF

/* ------------------------------------------------------------------ */
/* Small allocation helpers (zeroing). js_glsl.c is deliberately free of */
/* mario so it can be unit-tested with a plain host gcc build.           */
/* ------------------------------------------------------------------ */
static void* xz(size_t n) { void* p = malloc(n ? n : 1); if(p) memset(p, 0, n); return p; }
static char* xdup(const char* s) {
    if(s == NULL) return NULL;
    size_t n = strlen(s) + 1;
    char* p = (char*)malloc(n);
    if(p) memcpy(p, s, n);
    return p;
}

/* ------------------------------------------------------------------ */
/* AST                                                                 */
/* ------------------------------------------------------------------ */
enum { EXK_NUM, EXK_BOOL, EXK_VAR, EXK_CTOR, EXK_SWIZ, EXK_CALL,
       EXK_BIN, EXK_UN, EXK_TERN, EXK_ASSIGN, EXK_INDEX };

/* OP_* / UN_* operator ids live in js_glsl_bc.h (shared with the JIT). */

typedef struct glsl_ex {
    int   k;
    double num;               /* EXK_NUM */
    int    bval;              /* EXK_BOOL */
    char*  name;              /* EXK_VAR / EXK_CALL: interned in shader name_pool */
    int    op;                /* EXK_BIN / EXK_UN / EXK_ASSIGN */
    int    ncomp;             /* EXK_CTOR target size, EXK_SWIZ comp count */
    int    mat;               /* EXK_CTOR: matN target dimension (0 = vector) */
    int    swiz[4];           /* EXK_SWIZ component indices */
    /* PERF caches (filled lazily at run time; names are interned pointers so
     * a slot stays valid while locals[slot].name == name). */
    int    lslot;             /* EXK_VAR: local slot+1; 0 unclassified, -1 external, -2 uniform */
    int    fidx;              /* EXK_CALL: user-function index (-2 unresolved, -1 builtin) */
    int    bid;               /* EXK_CALL: pre-dispatched builtin id (BUILTIN_*) */
    struct glsl_ex* a;        /* unary operand / binary lhs / ternary cond / assign target / swiz base */
    struct glsl_ex* b;        /* binary rhs / ternary true */
    struct glsl_ex* c;        /* ternary false */
    struct glsl_ex** args;    /* EXK_CALL / EXK_CTOR arguments */
    int    nargs;
    /* EXK_VAR used as an array argument: lazily interned "name[k]" element
     * names (pool-owned pointers; only the pointer array is freed). */
    char** enames; int nenames;
} glsl_ex;

enum { STK_BLOCK, STK_DECL, STK_EXPR, STK_IF, STK_FOR, STK_WHILE, STK_RETURN, STK_DISCARD,
       STK_BREAK, STK_CONTINUE };

typedef struct glsl_st {
    int   k;
    int   nopop;              /* a declaration wrapper block: do NOT pop its
                               * locals at block end (they belong to the
                               * enclosing function scope, GLSL/C-like). */
    char* name;               /* STK_DECL variable name */
    int   type;               /* STK_DECL base component count */
    int   mat;                /* STK_DECL matN dimension (0 = not a matrix) */
    int   samp;               /* STK_DECL sampler2D flag */
    glsl_ex* init;            /* STK_DECL initializer / STK_RETURN value */
    glsl_ex* cond;            /* STK_IF / STK_WHILE / STK_FOR condition */
    glsl_ex* upd;             /* STK_FOR update expression */
    struct glsl_st* pre;      /* STK_FOR init statement */
    struct glsl_st** body;    /* STK_BLOCK children */
    int   nbody;
    struct glsl_st* s1;       /* STK_IF then / STK_FOR / STK_WHILE body */
    struct glsl_st* s2;       /* STK_IF else */
} glsl_st;

typedef struct { char* name; int kind; int base; int mat; int samp; } glsl_iface;

/* User-defined function: parameter names with array sizes (0 = scalar/vector;
 * array parameters are desugared to name[0..arr-1] locals at call time). */
typedef struct {
    char* name;
    /* elem: pre-interned "name[k]" locals for array parameters (arr entries) */
    struct { char* name; int arr; char** elem; }* params;
    int   nparams;
    glsl_st* body;
} glsl_func;

struct glsl_shader {
    int   stage;
    glsl_iface* iface; int niface, icap;
    glsl_st* main_body;       /* the block of void main() */
    glsl_func* funcs; int nfuncs, fcap;
    glsl_st* globals;         /* global decls with initializers (nopop block),
                               * evaluated once per run before main() */
    /* Interned lvalue names handed to the setv callback. The GL layer stores
     * the name POINTER in its per-vertex varying table (read later during
     * interpolation / fragment shading), so the string must outlive the
     * assignment's stack buffer. Names are owned here, freed in glsl_free. */
    /* Concurrent runs (glsl_run_ex3 from raster threads) read the pool without
     * a lock while a miss appends under g_intern_mtx: entries [0, npool) never
     * change, npool is published last, and an outgrown pointer array is kept
     * (chained through the hidden slot in front of it) until glsl_free. */
    char** name_pool; int npool, pcap;
    /* Optional bytecode program (compiled from the AST at glsl_compile time).
     * The stack VM runs it without per-node recursion / name lookups; NULL
     * means the AST interpreter is the only path. Opaque here, freed via
     * bc_free in glsl_free. */
    void* bc;
    /* Optional native JIT of the bytecode (aarch64 only). NULL when the JIT
     * is unavailable or declined the program; freed via glsl_jit_free. */
    void* jit;
    /* "base[k]" names elem_read / elem_write already split: interned name ->
     * interned base + index (2-way on the name pointer; see elem_split).
     * Slots hold immutable heap records published once (CAS from NULL, never
     * replaced), so concurrent runs can read them without a lock. */
    struct glsl_esplit { const char* name; const char* bn; int ix; }* esplit[32];
};

/* Bytecode compiler/VM (defined below the AST interpreter). */
static void* bc_compile(glsl_shader* sh);
static void bc_free(void* p);

/* Intern a name into the shader's pool, returning a stable pointer. All AST
 * identifier names are interned at parse time so the interpreter can compare
 * names by POINTER (no per-fragment strcmp). The pool owns every copy; AST
 * nodes and the local table only borrow the pointers. */
static pthread_mutex_t g_intern_mtx = PTHREAD_MUTEX_INITIALIZER;
/* Snapshot of the pool for a lock-free scan: count first, then the array (the
 * writer publishes a grown array before the count that needs it). */
static inline char** pool_snap(glsl_shader* s, int* n) {
    *n = __atomic_load_n(&s->npool, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&s->name_pool, __ATOMIC_ACQUIRE);
}
static const char* glsl_intern(glsl_shader* s, const char* nm) {
    if(s == NULL || nm == NULL) return nm;
    int n; char** pool = pool_snap(s, &n);
    for(int i = 0; i < n; ++i)
        if(!strcmp(pool[i], nm)) return pool[i];
    pthread_mutex_lock(&g_intern_mtx);
    const char* res = nm;   /* OOM: fall back (caller's transient name) */
    int n2 = s->npool; pool = s->name_pool;
    for(int i = n; i < n2; ++i)   /* appended by another thread meanwhile */
        if(!strcmp(pool[i], nm)) { res = pool[i]; goto out; }
    if(n2 >= s->pcap) {
        int nc = s->pcap ? s->pcap * 2 : 16;
        void** blk = (void**)malloc(((size_t)nc + 1) * sizeof(void*));
        if(blk == NULL) goto out;
        blk[0] = pool ? (void*)((void**)pool - 1) : NULL;   /* retired array chain */
        if(n2 > 0) memcpy(blk + 1, pool, (size_t)n2 * sizeof(char*));
        pool = (char**)(blk + 1);
        __atomic_store_n(&s->name_pool, pool, __ATOMIC_RELEASE);
        s->pcap = nc;
    }
    {
        char* copy = strdup(nm);
        if(copy == NULL) goto out;
        pool[n2] = copy;
        __atomic_store_n(&s->npool, n2 + 1, __ATOMIC_RELEASE);
        res = copy;
    }
out:
    pthread_mutex_unlock(&g_intern_mtx);
    return res;
}

/* ------------------------------------------------------------------ */
/* Lexer                                                               */
/* ------------------------------------------------------------------ */
enum { TK_EOF, TK_IDENT, TK_NUM, TK_PUNCT };
typedef struct { int k; char text[64]; double num; } tk;

static int is_ident_start(int c) { return (c=='_'||isalpha((unsigned char)c)); }
static int is_ident_char(int c)  { return (c=='_'||isalnum((unsigned char)c)); }

/* Tokenize the whole source into a NULL-terminated growable array. Comments
 * (// and block) and #-preprocessor lines are skipped; a malformed number is
 * still consumed so the lexer cannot stall. */
/* Resolve #if / #ifdef / #ifndef / #else / #elif / #endif and drop every
 * directive line, returning a malloc'd copy of the live source. The previous
 * lexer skipped only the '#' lines themselves and kept the bodies of FALSE
 * conditionals: amap's map fragment shaders end with
 *   #ifdef OVERDRAW_INSPECTOR
 *       gl_FragColor = vec4(1.0);
 *   #endif
 * so the unconditional white assignment survived and painted every map
 * fragment pure white (framebuffer 100% 0xffffffff, map invisible). */
/* Object-like and function-like #define macros. Bodies are expanded after
 * conditional resolution (baidu mapgl shaders use `#define A 8` in loop bounds
 * and `#define E(tex,coord,offset) texture2D(tex,coord+float(offset)*res,0.)`). */
typedef struct {
    char name[64];
    char params[8][64]; int nparams; int isfunc;
    char body[1024];
} glsl_macro;

typedef struct { char* b; size_t n, cap; } sbuf;
static int sb_add(sbuf* o, const char* s, size_t len) {
    if(o->n + len + 1 > o->cap) {
        size_t nc = (o->n + len + 1) * 2;
        char* nb = (char*)realloc(o->b, nc);
        if(nb == NULL) return 0;
        o->b = nb; o->cap = nc;
    }
    memcpy(o->b + o->n, s, len); o->n += len; o->b[o->n] = 0;
    return 1;
}
static void sb_str(sbuf* o, const char* s) { sb_add(o, s, strlen(s)); }

static void macro_expand_into(sbuf* o, const char* s, glsl_macro* ms, int nm, int depth);

/* Substitute function-like macro parameters in `body` at identifier level. */
static void macro_subst(sbuf* o, const char* body, glsl_macro* m, char args[8][512]) {
    const char* p = body;
    while(*p) {
        if(is_ident_start((unsigned char)*p)) {
            const char* st = p;
            while(is_ident_char((unsigned char)*p)) p++;
            size_t len = (size_t)(p - st);
            int hit = -1;
            for(int k = 0; k < m->nparams; ++k)
                if(strlen(m->params[k]) == len && !strncmp(m->params[k], st, len)) { hit = k; break; }
            if(hit >= 0) sb_str(o, args[hit]);
            else sb_add(o, st, len);
        } else { sb_add(o, p, 1); p++; }
    }
}

static void macro_expand_into(sbuf* o, const char* s, glsl_macro* ms, int nm, int depth) {
    const char* p = s;
    while(*p) {
        if(!is_ident_start((unsigned char)*p)) { sb_add(o, p, 1); p++; continue; }
        const char* st = p;
        while(is_ident_char((unsigned char)*p)) p++;
        size_t len = (size_t)(p - st);
        glsl_macro* m = NULL;
        if(depth < 32)
            for(int i = 0; i < nm; ++i)
                if(strlen(ms[i].name) == len && !strncmp(ms[i].name, st, len)) { m = &ms[i]; break; }
        if(m == NULL) { sb_add(o, st, len); continue; }
        if(!m->isfunc) {
            macro_expand_into(o, m->body, ms, nm, depth + 1);
            continue;
        }
        /* function-like: require '(' (whitespace allowed) then collect args */
        const char* q = p;
        while(*q == ' ' || *q == '\t' || *q == '\n') q++;
        if(*q != '(') { sb_add(o, st, len); continue; }
        q++;
        char args[8][512]; int na = 0; int dep = 0;
        const char* as = q;
        for(; *q; ++q) {
            if(*q == '(') dep++;
            else if(*q == ')') {
                if(dep == 0) {
                    if(na < 8 && (q > as || m->nparams > 0)) {
                        size_t al = (size_t)(q - as);
                        if(al > 511) al = 511;
                        memcpy(args[na], as, al); args[na][al] = 0; na++;
                    }
                    q++; break;
                }
                dep--;
            } else if(*q == ',' && dep == 0) {
                if(na < 8) {
                    size_t al = (size_t)(q - as);
                    if(al > 511) al = 511;
                    memcpy(args[na], as, al); args[na][al] = 0; na++;
                }
                as = q + 1;
            }
        }
        if(na != m->nparams) { sb_add(o, st, len); continue; }   /* arity mismatch: keep literal */
        sbuf tmp; memset(&tmp, 0, sizeof(tmp));
        macro_subst(&tmp, m->body, m, args);
        if(tmp.b) { macro_expand_into(o, tmp.b, ms, nm, depth + 1); free(tmp.b); }
        p = q;
    }
}

static char* glsl_preprocess(const char* s) {
    size_t cap = strlen(s) + 1, n = 0;
    char* out = (char*)malloc(cap);
    if(out == NULL) return NULL;
    glsl_macro macros[64]; int nmacro = 0;
    struct { int active, taken, parent; } st[32]; int ns = 0;
    int active = 1;
    const char* p = s;
    while(*p) {
        const char* nl = strchr(p, '\n');
        size_t linelen = nl ? (size_t)(nl - p) : strlen(p);
        const char* ls = p;
        while(ls < p + linelen && (*ls == ' ' || *ls == '\t')) ls++;
        if(ls < p + linelen && *ls == '#') {
            const char* d = ls + 1;
            while(d < p + linelen && (*d == ' ' || *d == '\t')) d++;
            char word[32]; int w = 0;
            while(d < p + linelen && is_ident_char((unsigned char)*d) && w < 31) word[w++] = *d++;
            word[w] = 0;
            if(!strcmp(word, "ifdef") || !strcmp(word, "ifndef")) {
                while(d < p + linelen && (*d == ' ' || *d == '\t')) d++;
                char nm[64]; int m = 0;
                while(d < p + linelen && is_ident_char((unsigned char)*d) && m < 63) nm[m++] = *d++;
                nm[m] = 0;
                int def = 0;
                for(int i = 0; i < nmacro; ++i) if(!strcmp(macros[i].name, nm)) def = 1;
                int want = !strcmp(word, "ifdef") ? def : !def;
                int parent = active;
                if(ns < 32) { st[ns].parent = parent; st[ns].taken = parent && want; st[ns].active = parent && want; ns++; }
                active = parent && want;
            } else if(!strcmp(word, "if")) {
                while(d < p + linelen && (*d == ' ' || *d == '\t')) d++;
                int val = 0;
                if(!strncmp(d, "defined", 7)) {
                    const char* q = d + 7;
                    while(q < p + linelen && (*q == ' ' || *q == '\t' || *q == '(')) q++;
                    char nm[64]; int m = 0;
                    while(q < p + linelen && is_ident_char((unsigned char)*q) && m < 63) nm[m++] = *q++;
                    nm[m] = 0;
                    for(int i = 0; i < nmacro; ++i) if(!strcmp(macros[i].name, nm)) val = 1;
                } else val = (int)strtol(d, NULL, 0);
                int parent = active;
                if(ns < 32) { st[ns].parent = parent; st[ns].taken = parent && val; st[ns].active = parent && val; ns++; }
                active = parent && val;
            } else if(!strcmp(word, "else") || !strcmp(word, "elif")) {
                if(ns > 0) {
                    int parent = st[ns-1].parent;
                    int a = parent && !st[ns-1].taken;
                    st[ns-1].active = a; st[ns-1].taken |= a; active = a;
                }
            } else if(!strcmp(word, "endif")) {
                if(ns > 0) { ns--; active = st[ns].parent; }
            } else if(!strcmp(word, "define")) {
                if(active && nmacro < 64) {
                    while(d < p + linelen && (*d == ' ' || *d == '\t')) d++;
                    glsl_macro* m = &macros[nmacro];
                    memset(m, 0, sizeof(*m));
                    int mi = 0;
                    while(d < p + linelen && is_ident_char((unsigned char)*d) && mi < 63) m->name[mi++] = *d++;
                    m->name[mi] = 0;
                    if(m->name[0]) {
                        if(d < p + linelen && *d == '(') {   /* function-like */
                            d++; m->isfunc = 1;
                            while(d < p + linelen && *d != ')') {
                                while(d < p + linelen && (*d == ' ' || *d == '\t' || *d == ',')) d++;
                                int pi = 0;
                                while(d < p + linelen && is_ident_char((unsigned char)*d) && pi < 63) {
                                    if(m->nparams < 8) m->params[m->nparams][pi++] = *d;
                                    d++;
                                }
                                if(m->nparams < 8 && pi > 0) { m->params[m->nparams][pi] = 0; m->nparams++; }
                                while(d < p + linelen && (*d == ' ' || *d == '\t')) d++;
                                if(d < p + linelen && *d == ',') d++;
                            }
                            if(d < p + linelen && *d == ')') d++;
                        }
                        while(d < p + linelen && (*d == ' ' || *d == '\t')) d++;
                        size_t bl = (size_t)(p + linelen - d);
                        if(bl > 1023) bl = 1023;
                        memcpy(m->body, d, bl); m->body[bl] = 0;
                        nmacro++;
                    }
                }
            }
            /* directive line itself is always dropped */
        } else if(active) {
            if(n + linelen + 1 >= cap) {
                cap = (n + linelen + 1) * 2;
                char* no = (char*)realloc(out, cap);
                if(no == NULL) { free(out); return NULL; }
                out = no;
            }
            memcpy(out + n, p, linelen); n += linelen; out[n++] = '\n';
        }
        if(nl == NULL) break;
        p = nl + 1;
    }
    out[n] = 0;
    if(nmacro > 0) {
        sbuf ex; memset(&ex, 0, sizeof(ex));
        macro_expand_into(&ex, out, macros, nmacro, 0);
        free(out);
        if(ex.b == NULL) return NULL;
        return ex.b;
    }
    return out;
}

static tk* lex(const char* s, int* out_n) {
    int cap = 64, n = 0;
    tk* a = (tk*)xz((size_t)cap * sizeof(tk));
    if(a == NULL) { *out_n = 0; return NULL; }
    char* clean = glsl_preprocess(s);
    if(clean != NULL) s = clean;
    while(*s) {
        unsigned char c = (unsigned char)*s;
        if(isspace(c)) { s++; continue; }
        if(c=='/' && s[1]=='/') { while(*s && *s!='\n') s++; continue; }
        if(c=='/' && s[1]=='*') { s+=2; while(*s && !(*s=='*'&&s[1]=='/')) s++; if(*s) s+=2; continue; }
        if(c=='#') { while(*s && *s!='\n') s++; continue; }   /* skip preprocessor line */
        if(n+1 >= cap) {
            cap *= 2;
            tk* na = (tk*)realloc(a, (size_t)cap * sizeof(tk));
            if(na == NULL) break;
            a = na;
            memset(a + n, 0, (size_t)(cap - n) * sizeof(tk));
        }
        tk* t = &a[n];
        if(is_ident_start(c)) {
            int j = 0;
            while(*s && is_ident_char((unsigned char)*s) && j < 62) t->text[j++] = *s++;
            t->text[j] = 0;
            if(*s && is_ident_char((unsigned char)*s)) while(*s && is_ident_char((unsigned char)*s)) s++;
            t->k = TK_IDENT; n++; continue;
        }
        if(isdigit(c) || (c=='.' && isdigit((unsigned char)s[1]))) {
            char* end = NULL;
            if(c=='0' && (s[1]=='x' || s[1]=='X')) {
                long v = strtol(s, &end, 16); t->num = (double)v;
            } else {
                t->num = strtod(s, &end);
            }
            if(end == s) end = (char*)s + 1;    /* never stall */
            s = end;
            if(*s=='f' || *s=='F') s++;          /* trailing float suffix */
            t->k = TK_NUM; snprintf(t->text, sizeof(t->text), "%g", t->num); n++; continue;
        }
        /* punctuators: longest match first */
        {
            static const char* p2[] = { "<<=", ">>=", "<=", ">=", "==", "!=", "&&", "||",
                                        "++", "--", "+=", "-=", "*=", "/=", NULL };
            int matched = 0;
            for(int i = 0; p2[i] != NULL; ++i) {
                size_t L = strlen(p2[i]);
                if(strncmp(s, p2[i], L) == 0) {
                    snprintf(t->text, sizeof(t->text), "%s", p2[i]);
                    s += L; matched = 1; break;
                }
            }
            if(!matched) { t->text[0] = (char)c; t->text[1] = 0; s++; }
            t->k = TK_PUNCT; n++;
        }
    }
    a[n].k = TK_EOF; a[n].text[0] = 0;
    *out_n = n;
    if(clean != NULL) free(clean);
    return a;
}

/* ------------------------------------------------------------------ */
/* Parser                                                              */
/* ------------------------------------------------------------------ */
/* Builtin call ids, resolved ONCE at parse time so the per-fragment
 * interpreter dispatches through a switch instead of a strcmp chain. */
enum {
    BLT_UNKNOWN = 0,
    BLT_TEXTURE, BLT_MATRIXCOMPMULT, BLT_FLOAT, BLT_INT, BLT_BOOL,
    BLT_M1_BASE,   /* component-wise 1-arg: map1 id = bid - BLT_M1_BASE (0..17) */
    BLT_ATAN = BLT_M1_BASE + 18,
    BLT_MIN, BLT_MAX, BLT_MOD, BLT_POW, BLT_STEP,
    BLT_LENGTH, BLT_DISTANCE, BLT_DOT, BLT_NORMALIZE, BLT_CROSS,
    BLT_REFLECT, BLT_MIX, BLT_CLAMP, BLT_SMOOTHSTEP
};
/* The JIT pattern-matches texture2D by this id (js_glsl_bc.h). */
_Static_assert(BLT_TEXTURE == GLSL_BLT_TEXTURE, "JIT texture builtin id");
/* The JIT also natives the hot math builtins by id - keep both enums in lockstep. */
_Static_assert(BLT_M1_BASE == GLSL_BLT_M1_BASE, "JIT m1 base id");
_Static_assert(BLT_ATAN == GLSL_BLT_ATAN, "JIT atan id");
_Static_assert(BLT_MIN == GLSL_BLT_MIN && BLT_MAX == GLSL_BLT_MAX, "JIT min/max id");
_Static_assert(BLT_MOD == GLSL_BLT_MOD && BLT_POW == GLSL_BLT_POW, "JIT mod/pow id");
_Static_assert(BLT_STEP == GLSL_BLT_STEP, "JIT step id");
_Static_assert(BLT_LENGTH == GLSL_BLT_LENGTH && BLT_DOT == GLSL_BLT_DOT, "JIT length/dot id");
_Static_assert(BLT_DISTANCE == GLSL_BLT_DISTANCE, "JIT distance id");
_Static_assert(BLT_NORMALIZE == GLSL_BLT_NORMALIZE && BLT_CROSS == GLSL_BLT_CROSS, "JIT normalize/cross id");
_Static_assert(BLT_REFLECT == GLSL_BLT_REFLECT && BLT_MIX == GLSL_BLT_MIX, "JIT reflect/mix id");
_Static_assert(BLT_CLAMP == GLSL_BLT_CLAMP && BLT_SMOOTHSTEP == GLSL_BLT_SMOOTHSTEP, "JIT clamp/smoothstep id");
static int builtin_id(const char* fn) {
    if(!strcmp(fn,"texture2D")||!strcmp(fn,"texture")) return BLT_TEXTURE;
    if(!strcmp(fn,"matrixCompMult")) return BLT_MATRIXCOMPMULT;
    if(!strcmp(fn,"float")) return BLT_FLOAT;
    if(!strcmp(fn,"int"))   return BLT_INT;
    if(!strcmp(fn,"bool"))  return BLT_BOOL;
    static const char* m1[] = {
        "radians","degrees","sin","cos","tan","asin","acos",
        "abs","sign","floor","ceil","fract","sqrt",
        "exp","log","exp2","log2","inversesqrt",NULL
    };
    for(int i=0;m1[i];++i) if(!strcmp(fn,m1[i])) return BLT_M1_BASE + i;
    if(!strcmp(fn,"atan")) return BLT_ATAN;
    if(!strcmp(fn,"min"))  return BLT_MIN;
    if(!strcmp(fn,"max"))  return BLT_MAX;
    if(!strcmp(fn,"mod"))  return BLT_MOD;
    if(!strcmp(fn,"pow"))  return BLT_POW;
    if(!strcmp(fn,"step")) return BLT_STEP;
    if(!strcmp(fn,"length"))    return BLT_LENGTH;
    if(!strcmp(fn,"distance"))  return BLT_DISTANCE;
    if(!strcmp(fn,"dot"))       return BLT_DOT;
    if(!strcmp(fn,"normalize")) return BLT_NORMALIZE;
    if(!strcmp(fn,"cross"))     return BLT_CROSS;
    if(!strcmp(fn,"reflect"))   return BLT_REFLECT;
    if(!strcmp(fn,"mix"))       return BLT_MIX;
    if(!strcmp(fn,"clamp"))     return BLT_CLAMP;
    if(!strcmp(fn,"smoothstep"))return BLT_SMOOTHSTEP;
    return BLT_UNKNOWN;
}

typedef struct {
    tk* a; int n, pos;
    int   stage;
    char* err;
    glsl_shader* sh;   /* name pool owner: every identifier is interned here */
} parser;

static tk* pk(parser* p)          { return &p->a[p->pos < p->n ? p->pos : p->n]; }
static tk* pk2(parser* p)         { int i = p->pos+1; return &p->a[i < p->n ? i : p->n]; }
static void adv(parser* p)        { if(p->pos < p->n) p->pos++; }
static int  is_punct(parser* p, const char* s) { tk* t = pk(p); return t->k==TK_PUNCT && strcmp(t->text,s)==0; }
static int  eat_punct(parser* p, const char* s){ if(is_punct(p,s)){ adv(p); return 1;} return 0; }
static int  is_ident(parser* p, const char* s) { tk* t = pk(p); return t->k==TK_IDENT && strcmp(t->text,s)==0; }
static int  eat_ident(parser* p, const char* s){ if(is_ident(p,s)){ adv(p); return 1;} return 0; }
static void perr(parser* p, const char* m) { if(p->err==NULL) p->err = xdup(m); }

static glsl_ex* new_ex(int k) { glsl_ex* e = (glsl_ex*)xz(sizeof(glsl_ex)); if(e) e->k = k; return e; }
static glsl_st* new_st(int k) { glsl_st* s = (glsl_st*)xz(sizeof(glsl_st)); if(s) s->k = k; return s; }

static int type_comps(const char* id) {
    if(!strcmp(id,"float")||!strcmp(id,"int")||!strcmp(id,"bool")) return 1;
    if(!strcmp(id,"vec2")||!strcmp(id,"ivec2")||!strcmp(id,"bvec2")) return 2;
    if(!strcmp(id,"vec3")||!strcmp(id,"ivec3")||!strcmp(id,"bvec3")) return 3;
    if(!strcmp(id,"vec4")||!strcmp(id,"ivec4")||!strcmp(id,"bvec4")) return 4;
    return 0;   /* not a scalar/vector type we support */
}
/* matN dimension (2/3/4), 0 for anything else. */
static int type_mat(const char* id) {
    if(!strcmp(id,"mat2")) return 2;
    if(!strcmp(id,"mat3")) return 3;
    if(!strcmp(id,"mat4")) return 4;
    return 0;
}
static int type_sampler(const char* id) {
    return !strcmp(id,"sampler2D");
}
static int is_type_ident(const char* id) {
    return type_comps(id) != 0 || type_mat(id) != 0 || type_sampler(id);
}

static glsl_ex* parse_expr(parser* p);
static glsl_st* parse_stmt(parser* p);
static glsl_st* parse_block(parser* p);
static void free_ex(glsl_ex* e);

/* Parse a comma-separated argument list after '(' has been consumed; eats ')'. */
static int parse_args(parser* p, glsl_ex*** out) {
    glsl_ex** args = NULL; int n = 0, cap = 0;
    if(!is_punct(p, ")")) {
        for(;;) {
            glsl_ex* e = parse_expr(p);
            if(e == NULL) { free(args); return -1; }
            if(n == cap) { cap = cap ? cap*2 : 4; args = (glsl_ex**)realloc(args, (size_t)cap*sizeof(glsl_ex*)); }
            args[n++] = e;
            if(eat_punct(p, ",")) continue;
            break;
        }
    }
    if(!eat_punct(p, ")")) { perr(p, "expected ')'"); }
    *out = args; return n;
}

static int swiz_index(char ch) {
    switch(ch) {
        case 'x': case 'r': case 's': return 0;
        case 'y': case 'g': case 't': return 1;
        case 'z': case 'b': case 'p': return 2;
        case 'w': case 'a': case 'q': return 3;
        default: return -1;
    }
}

static glsl_ex* parse_postfix(parser* p, glsl_ex* base) {
    for(;;) {
        if(is_punct(p, ".")) {
            adv(p);
            tk* t = pk(p);
            if(t->k != TK_IDENT) { perr(p, "bad swizzle"); return base; }
            int idx[4], cnt = 0, ok = 1;
            for(int i = 0; t->text[i] && cnt < 4; ++i) {
                int si = swiz_index(t->text[i]);
                if(si < 0) { ok = 0; break; }
                idx[cnt++] = si;
            }
            adv(p);
            if(!ok || cnt == 0) { perr(p, "bad swizzle"); return base; }
            glsl_ex* sw = new_ex(EXK_SWIZ);
            sw->a = base; sw->ncomp = cnt;
            for(int i = 0; i < cnt; ++i) sw->swiz[i] = idx[i];
            base = sw;
            continue;
        }
        if(is_punct(p, "(") && base->k == EXK_VAR) {
            /* function call */
            adv(p);
            glsl_ex** args = NULL;
            int n = parse_args(p, &args);
            if(n < 0) return base;
            base->k = EXK_CALL;
            base->args = args; base->nargs = n;
            base->bid = builtin_id(base->name ? base->name : "");
            continue;
        }
        if(is_punct(p, "[")) {
            /* array index: desugared to the name "base[i]" (arrays are stored
             * as per-element named variables). A CONSTANT index is folded at
             * parse time into an interned EXK_VAR "base[K]" so the hot path
             * needs no per-fragment name construction. */
            adv(p);
            glsl_ex* idx = parse_expr(p);
            eat_punct(p, "]");
            if(base->k == EXK_VAR && idx != NULL && idx->k == EXK_NUM &&
               idx->num >= 0 && idx->num < 64 && idx->num == (double)(int)idx->num) {
                char nm[80];
                snprintf(nm, sizeof(nm), "%s[%d]", base->name ? base->name : "", (int)idx->num);
                base->name = (char*)glsl_intern(p->sh, nm);
                free_ex(idx);
            } else {
                glsl_ex* ix = new_ex(EXK_INDEX);
                ix->a = base; ix->b = idx;
                base = ix;
            }
            continue;
        }
        if(is_punct(p, "++") || is_punct(p, "--")) {
            /* postfix ++/-- desugars to +=1 / -=1 (value semantics: new value;
             * shaders in the wild use it as a loop update, not as a value). */
            int op = is_punct(p, "++") ? OP_ADD_A : OP_SUB_A;
            adv(p);
            glsl_ex* one = new_ex(EXK_NUM); one->num = 1.0;
            glsl_ex* as = new_ex(EXK_ASSIGN); as->op = op; as->a = base; as->b = one;
            base = as;
            continue;
        }
        break;
    }
    return base;
}

static glsl_ex* parse_primary(parser* p) {
    tk* t = pk(p);
    if(t->k == TK_NUM) {
        adv(p);
        glsl_ex* e = new_ex(EXK_NUM); e->num = t->num; return e;
    }
    if(is_punct(p, "(")) {
        adv(p);
        glsl_ex* e = parse_expr(p);
        eat_punct(p, ")");
        return e;
    }
    if(is_punct(p, "-") || is_punct(p, "+") || is_punct(p, "!")) {
        int op = is_punct(p,"-") ? UN_NEG : (is_punct(p,"+") ? UN_POS : UN_NOT);
        adv(p);
        glsl_ex* operand = parse_primary(p);   /* unary binds tighter than postfix chain start */
        operand = parse_postfix(p, operand);
        glsl_ex* e = new_ex(EXK_UN); e->op = op; e->a = operand; return e;
    }
    if(is_punct(p, "++") || is_punct(p, "--")) {
        /* prefix ++/-- desugars to +=1 / -=1 (see postfix note above) */
        int op = is_punct(p, "++") ? OP_ADD_A : OP_SUB_A;
        adv(p);
        glsl_ex* operand = parse_primary(p);
        operand = parse_postfix(p, operand);
        glsl_ex* one = new_ex(EXK_NUM); one->num = 1.0;
        glsl_ex* e = new_ex(EXK_ASSIGN); e->op = op; e->a = operand; e->b = one;
        return e;
    }
    if(t->k == TK_IDENT) {
        if(!strcmp(t->text,"true")||!strcmp(t->text,"false")) {
            adv(p); glsl_ex* e = new_ex(EXK_BOOL); e->bval = (t->text[0]=='t'); return e;
        }
        if(is_type_ident(t->text) && pk2(p)->k==TK_PUNCT && !strcmp(pk2(p)->text,"(")) {
            int nc = type_comps(t->text);
            int mt = type_mat(t->text);
            adv(p);   /* type name */
            adv(p);   /* '(' */
            glsl_ex** args = NULL;
            int n = parse_args(p, &args);
            glsl_ex* e = new_ex(EXK_CTOR);
            e->ncomp = mt ? mt : nc; e->mat = mt;
            e->args = args; e->nargs = (n<0?0:n);
            return e;
        }
        adv(p);
        glsl_ex* e = new_ex(EXK_VAR); e->name = (char*)glsl_intern(p->sh, t->text);
        return parse_postfix(p, e);
    }
    perr(p, "unexpected token in expression");
    adv(p);   /* consume to avoid stall */
    return new_ex(EXK_NUM);
}

/* precedence levels (loosest first) */
static glsl_ex* parse_mul(parser* p) {
    glsl_ex* a = parse_primary(p);
    for(;;) {
        int op = -1;
        if(is_punct(p,"*")) op = OP_MUL; else if(is_punct(p,"/")) op = OP_DIV;
        if(op < 0) break;
        adv(p);
        glsl_ex* b = parse_primary(p);
        glsl_ex* e = new_ex(EXK_BIN); e->op = op; e->a = a; e->b = b; a = e;
    }
    return a;
}
static glsl_ex* parse_add(parser* p) {
    glsl_ex* a = parse_mul(p);
    for(;;) {
        int op = -1;
        if(is_punct(p,"+")) op = OP_ADD; else if(is_punct(p,"-")) op = OP_SUB;
        if(op < 0) break;
        adv(p);
        glsl_ex* b = parse_mul(p);
        glsl_ex* e = new_ex(EXK_BIN); e->op = op; e->a = a; e->b = b; a = e;
    }
    return a;
}
static glsl_ex* parse_rel(parser* p) {
    glsl_ex* a = parse_add(p);
    for(;;) {
        int op = -1;
        if(is_punct(p,"<=")) op = OP_LE; else if(is_punct(p,">=")) op = OP_GE;
        else if(is_punct(p,"<")) op = OP_LT; else if(is_punct(p,">")) op = OP_GT;
        if(op < 0) break;
        adv(p);
        glsl_ex* b = parse_add(p);
        glsl_ex* e = new_ex(EXK_BIN); e->op = op; e->a = a; e->b = b; a = e;
    }
    return a;
}
static glsl_ex* parse_eq(parser* p) {
    glsl_ex* a = parse_rel(p);
    for(;;) {
        int op = -1;
        if(is_punct(p,"==")) op = OP_EQ; else if(is_punct(p,"!=")) op = OP_NE;
        if(op < 0) break;
        adv(p);
        glsl_ex* b = parse_rel(p);
        glsl_ex* e = new_ex(EXK_BIN); e->op = op; e->a = a; e->b = b; a = e;
    }
    return a;
}
static glsl_ex* parse_land(parser* p) {
    glsl_ex* a = parse_eq(p);
    while(is_punct(p,"&&")) {
        adv(p); glsl_ex* b = parse_eq(p);
        glsl_ex* e = new_ex(EXK_BIN); e->op = OP_LAND; e->a = a; e->b = b; a = e;
    }
    return a;
}
static glsl_ex* parse_lor(parser* p) {
    glsl_ex* a = parse_land(p);
    while(is_punct(p,"||")) {
        adv(p); glsl_ex* b = parse_land(p);
        glsl_ex* e = new_ex(EXK_BIN); e->op = OP_LOR; e->a = a; e->b = b; a = e;
    }
    return a;
}
static glsl_ex* parse_ternary(parser* p) {
    glsl_ex* cond = parse_lor(p);
    if(eat_punct(p, "?")) {
        glsl_ex* t1 = parse_expr(p);
        eat_punct(p, ":");
        glsl_ex* f1 = parse_ternary(p);
        glsl_ex* e = new_ex(EXK_TERN); e->a = cond; e->b = t1; e->c = f1;
        return e;
    }
    return cond;
}
static int assign_op(parser* p) {
    if(is_punct(p,"="))  return OP_ASSIGN;
    if(is_punct(p,"+=")) return OP_ADD_A;
    if(is_punct(p,"-=")) return OP_SUB_A;
    if(is_punct(p,"*=")) return OP_MUL_A;
    if(is_punct(p,"/=")) return OP_DIV_A;
    return -1;
}
static glsl_ex* parse_expr(parser* p) {
    glsl_ex* lhs = parse_ternary(p);
    int op = assign_op(p);
    if(op >= 0) {
        adv(p);
        glsl_ex* rhs = parse_expr(p);   /* right associative */
        glsl_ex* e = new_ex(EXK_ASSIGN); e->op = op; e->a = lhs; e->b = rhs;
        return e;
    }
    return lhs;
}

/* A declaration statement: `typespec name [= expr] (, name [= expr])* ;`.
 * Returns a STK_BLOCK holding one STK_DECL per declarator. The leading type
 * token has NOT been consumed yet. */
static glsl_st* parse_decl_stmt(parser* p) {
    int base = type_comps(pk(p)->text);
    int mt = type_mat(pk(p)->text);
    int sp = type_sampler(pk(p)->text);
    adv(p);   /* type */
    glsl_st* blk = new_st(STK_BLOCK);
    glsl_st** items = NULL; int n = 0, cap = 0;
    for(;;) {
        tk* idt = pk(p);
        if(idt->k != TK_IDENT) { perr(p, "expected identifier in declaration"); break; }
        adv(p);
        /* array declarator `name[N]`: desugar to N element locals "name[k]" */
        int asz = 0;
        if(eat_punct(p, "[")) {
            if(pk(p)->k == TK_NUM) { asz = (int)pk(p)->num; adv(p); }
            eat_punct(p, "]");
            if(asz < 0) asz = 0;
            if(asz > 64) asz = 64;
        }
        glsl_ex* init = NULL;
        if(eat_punct(p, "=")) init = parse_expr(p);
        int cnt = asz > 0 ? asz : 1;
        for(int k = 0; k < cnt; ++k) {
            glsl_st* d = new_st(STK_DECL);
            if(asz > 0) {
                char nm[80]; snprintf(nm, sizeof(nm), "%s[%d]", idt->text, k);
                d->name = (char*)glsl_intern(p->sh, nm);
                d->init = (k == 0) ? init : NULL;   /* keep ownership; ES 1.00 has no array ctors */
            } else {
                d->name = (char*)glsl_intern(p->sh, idt->text);
                d->init = init;   /* single declarator owns the initializer */
            }
            d->type = base; d->mat = mt; d->samp = sp;
            if(n == cap) { cap = cap?cap*2:4; items = (glsl_st**)realloc(items, (size_t)cap*sizeof(glsl_st*)); }
            items[n++] = d;
        }
        if(eat_punct(p, ",")) continue;
        break;
    }
    eat_punct(p, ";");
    blk->body = items; blk->nbody = n;
    blk->nopop = 1;   /* declared locals live in the enclosing scope, not this
                       * synthetic wrapper block - do not pop them here. */
    return blk;
}

static glsl_st* parse_block(parser* p) {
    glsl_st* blk = new_st(STK_BLOCK);
    if(!eat_punct(p, "{")) { perr(p, "expected '{'"); return blk; }
    glsl_st** items = NULL; int n = 0, cap = 0;
    while(!is_punct(p, "}") && pk(p)->k != TK_EOF) {
        glsl_st* s = parse_stmt(p);
        if(s == NULL) break;
        if(n == cap) { cap = cap?cap*2:8; items = (glsl_st**)realloc(items, (size_t)cap*sizeof(glsl_st*)); }
        items[n++] = s;
    }
    eat_punct(p, "}");
    blk->body = items; blk->nbody = n;
    return blk;
}

static glsl_st* parse_stmt(parser* p) {
    tk* t = pk(p);
    if(t->k == TK_EOF) return NULL;
    if(is_punct(p, ";")) { adv(p); return new_st(STK_BLOCK); }
    if(is_punct(p, "{")) return parse_block(p);
    if(t->k == TK_IDENT) {
        if(is_type_ident(t->text)) return parse_decl_stmt(p);
        if(!strcmp(t->text,"if")) {
            adv(p); eat_punct(p,"(");
            glsl_st* s = new_st(STK_IF);
            s->cond = parse_expr(p); eat_punct(p,")");
            s->s1 = parse_stmt(p);
            if(eat_ident(p,"else")) s->s2 = parse_stmt(p);
            return s;
        }
        if(!strcmp(t->text,"while")) {
            adv(p); eat_punct(p,"(");
            glsl_st* s = new_st(STK_WHILE);
            s->cond = parse_expr(p); eat_punct(p,")");
            s->s1 = parse_stmt(p);
            return s;
        }
        if(!strcmp(t->text,"for")) {
            adv(p); eat_punct(p,"(");
            glsl_st* s = new_st(STK_FOR);
            if(!is_punct(p,";")) {
                if(is_type_ident(pk(p)->text)) s->pre = parse_decl_stmt(p);
                else { glsl_ex* e = parse_expr(p); eat_punct(p,";"); glsl_st* es = new_st(STK_EXPR); es->init = e; s->pre = es; }
            } else eat_punct(p,";");
            if(!is_punct(p,";")) s->cond = parse_expr(p);
            eat_punct(p,";");
            if(!is_punct(p,")")) s->upd = parse_expr(p);
            eat_punct(p,")");
            s->s1 = parse_stmt(p);
            return s;
        }
        if(!strcmp(t->text,"return")) {
            adv(p);
            glsl_st* s = new_st(STK_RETURN);
            if(!is_punct(p,";")) s->init = parse_expr(p);
            eat_punct(p,";");
            return s;
        }
        if(!strcmp(t->text,"discard")) {
            adv(p); eat_punct(p,";");
            return new_st(STK_DISCARD);
        }
        if(!strcmp(t->text,"break")) {
            adv(p); eat_punct(p,";");
            return new_st(STK_BREAK);
        }
        if(!strcmp(t->text,"continue")) {
            adv(p); eat_punct(p,";");
            return new_st(STK_CONTINUE);
        }
    }
    /* expression statement */
    {
        glsl_ex* e = parse_expr(p);
        eat_punct(p, ";");
        glsl_st* s = new_st(STK_EXPR); s->init = e; return s;
    }
}

/* Record an interface variable (attribute/varying/uniform) for reflection. */
static void iface_add(glsl_shader* sh, const char* name, int kind, int base, int mat, int samp) {
    for(int i = 0; i < sh->niface; ++i)
        if(!strcmp(sh->iface[i].name, name)) return;   /* dedupe across stages */
    if(sh->niface == sh->icap) {
        sh->icap = sh->icap ? sh->icap*2 : 8;
        sh->iface = (glsl_iface*)realloc(sh->iface, (size_t)sh->icap*sizeof(glsl_iface));
    }
    sh->iface[sh->niface].name = (char*)glsl_intern(sh, name);
    sh->iface[sh->niface].kind = kind;
    sh->iface[sh->niface].base = base;
    sh->iface[sh->niface].mat = mat;
    sh->iface[sh->niface].samp = samp;
    sh->niface++;
}

/* Parse one top-level declaration (qualifier* typespec name [, name]* ;).
 * `qual` is -1 for none, else GLSL_VAR_*. */
static void parse_top_decl(parser* p, int qual, glsl_shader* sh) {
    int base = type_comps(pk(p)->text);
    int mt = type_mat(pk(p)->text);
    int sp = type_sampler(pk(p)->text);
    if(base == 0 && mt == 0 && sp == 0) { perr(p, "unsupported top-level type"); while(pk(p)->k!=TK_EOF && !is_punct(p,";")) adv(p); eat_punct(p,";"); return; }
    adv(p);   /* type */
    for(;;) {
        tk* idt = pk(p);
        if(idt->k != TK_IDENT) { perr(p, "expected identifier"); break; }
        adv(p);
        /* array declarator `name[N]`: reflect each element as "name[k]" so the
         * GL layer's name-based varying/uniform plumbing carries them unchanged */
        int asz = 0;
        if(eat_punct(p, "[")) {
            if(pk(p)->k == TK_NUM) { asz = (int)pk(p)->num; adv(p); }
            eat_punct(p, "]");
            if(asz < 0) asz = 0;
            if(asz > 64) asz = 64;
        }
        if(qual >= 0) {
            if(asz > 0) {
                for(int k = 0; k < asz; ++k) {
                    char nm[80]; snprintf(nm, sizeof(nm), "%s[%d]", idt->text, k);
                    iface_add(sh, nm, qual, base, mt, sp);
                }
            } else iface_add(sh, idt->text, qual, base, mt, sp);
        }
        if(eat_punct(p,"=")) { glsl_ex* e = parse_expr(p); (void)e; }   /* const init: parsed, unused */
        if(eat_punct(p,",")) continue;
        break;
    }
    eat_punct(p,";");
}

/* Merge a parsed global declaration block into the shader's globals block.
 * Global variables with initializers (`float c=4000.0;` / `const float d=500.0;`)
 * are legal in shaders real browsers accept - baidu mapgl's tile fragment
 * shaders use them for the distance-fade constants. They are evaluated once
 * per run into the local table before main(), so main() and user functions
 * both read them through read_var. The merged block keeps nopop=1 so the
 * entries survive exec_block's scope pop. */
static void globals_add(glsl_shader* sh, glsl_st* blk) {
    if(blk == NULL) return;
    blk->nopop = 1;
    if(sh->globals == NULL) { sh->globals = blk; return; }
    glsl_st* g = sh->globals;
    g->body = (glsl_st**)realloc(g->body, (size_t)(g->nbody + blk->nbody)*sizeof(glsl_st*));
    for(int i = 0; i < blk->nbody; ++i) g->body[g->nbody++] = blk->body[i];
    free(blk->body);
    free(blk);
}

glsl_shader* glsl_compile(const char* src, int stage, char** err) {
    if(err) *err = NULL;
    if(src == NULL) { if(err) *err = xdup("null source"); return NULL; }
    int ntok = 0;
    tk* toks = lex(src, &ntok);
    if(toks == NULL) { if(err) *err = xdup("lex failed"); return NULL; }
    parser P; memset(&P, 0, sizeof(P));
    P.a = toks; P.n = ntok; P.pos = 0; P.stage = stage;

    glsl_shader* sh = (glsl_shader*)xz(sizeof(glsl_shader));
    sh->stage = stage;
    P.sh = sh;

    while(pk(&P)->k != TK_EOF) {
        tk* t = pk(&P);
        if(t->k == TK_IDENT && !strcmp(t->text,"precision")) {
            adv(&P);
            /* precisionqual type ; */
            while(pk(&P)->k==TK_IDENT && !is_type_ident(pk(&P)->text)) adv(&P);   /* lowp/mediump/highp */
            if(is_type_ident(pk(&P)->text)) adv(&P);
            eat_punct(&P,";");
            continue;
        }
        if(t->k == TK_IDENT && (!strcmp(t->text,"attribute")||!strcmp(t->text,"varying")||!strcmp(t->text,"uniform"))) {
            int qual = !strcmp(t->text,"attribute") ? GLSL_VAR_ATTRIB
                     : (!strcmp(t->text,"varying")  ? GLSL_VAR_VARYING : GLSL_VAR_UNIFORM);
            adv(&P);
            /* skip extra qualifiers (invariant, const, precision) */
            while(pk(&P)->k==TK_IDENT && !is_type_ident(pk(&P)->text) &&
                  strcmp(pk(&P)->text,"attribute")&&strcmp(pk(&P)->text,"varying")&&strcmp(pk(&P)->text,"uniform"))
                adv(&P);
            parse_top_decl(&P, qual, sh);
            continue;
        }
        if(t->k == TK_IDENT && (!strcmp(t->text,"const")||!strcmp(t->text,"invariant"))) {
            adv(&P);
            while(pk(&P)->k==TK_IDENT && !is_type_ident(pk(&P)->text)) adv(&P);
            /* const globals keep their initializer value (read_var resolves
             * them from the run's local table), not just reflection. */
            globals_add(sh, parse_decl_stmt(&P));
            continue;
        }
        /* function definition: [qual] rettype name '(' params ')' block */
        if(t->k == TK_IDENT) {
            /* return type: 'void' or a typespec */
            if(is_type_ident(t->text) || !strcmp(t->text,"void")) {
                /* `type name (` starts a function; `type name = / , / ;` is a
                 * global variable declaration. Peek two tokens ahead before
                 * committing to the function path - initialized globals like
                 * `float c=4000.0;` (baidu mapgl tile shaders) used to die here
                 * with "expected '('", leaving the program without a fragment
                 * stage and every tile draw a silent no-op. */
                if(strcmp(t->text,"void") != 0) {
                    tk* n1 = pk2(&P);
                    int i2 = P.pos + 2;
                    tk* n2 = &P.a[i2 < P.n ? i2 : P.n];
                    if(n1->k == TK_IDENT &&
                       !(n2->k == TK_PUNCT && !strcmp(n2->text,"("))) {
                        globals_add(sh, parse_decl_stmt(&P));
                        continue;
                    }
                }
                adv(&P);   /* return type */
                tk* nt = pk(&P);
                if(nt->k != TK_IDENT) { perr(&P, "expected function name"); break; }
                char* fname = (char*)glsl_intern(sh, nt->text);
                adv(&P);
                if(!eat_punct(&P,"(")) { perr(&P,"expected '('"); break; }
                /* parameter list: [qualifier]* type name ['[' N ']'] (, ...) */
                glsl_func f; memset(&f, 0, sizeof(f));
                f.name = fname;
                int pcap = 0;
                while(!is_punct(&P,")") && pk(&P)->k!=TK_EOF) {
                    /* skip parameter qualifiers (in/out/inout/const/precision) */
                    while(pk(&P)->k==TK_IDENT && !is_type_ident(pk(&P)->text) && !is_punct(&P,")")) adv(&P);
                    if(!is_type_ident(pk(&P)->text)) { perr(&P,"expected parameter type"); break; }
                    adv(&P);   /* type */
                    if(pk(&P)->k != TK_IDENT) { perr(&P,"expected parameter name"); break; }
                    if(f.nparams == pcap) {
                        pcap = pcap ? pcap*2 : 4;
                        f.params = realloc(f.params, (size_t)pcap*sizeof(*f.params));
                    }
                    f.params[f.nparams].name = (char*)glsl_intern(sh, pk(&P)->text);
                    f.params[f.nparams].arr = 0;
                    f.params[f.nparams].elem = NULL;
                    adv(&P);
                    if(eat_punct(&P,"[")) {
                        if(pk(&P)->k == TK_NUM) {
                            int asz = (int)pk(&P)->num; adv(&P);
                            if(asz < 0) asz = 0;
                            if(asz > 64) asz = 64;
                            f.params[f.nparams].arr = asz;
                        }
                        eat_punct(&P,"]");
                    }
                    /* Pre-intern the desugared "name[k]" element locals so
                     * array-parameter binding needs no per-call snprintf. */
                    if(f.params[f.nparams].arr > 0) {
                        int arr = f.params[f.nparams].arr;
                        char** el = (char**)malloc((size_t)arr*sizeof(char*));
                        for(int k = 0; k < arr; ++k) {
                            char nm[80];
                            snprintf(nm, sizeof(nm), "%s[%d]", f.params[f.nparams].name, k);
                            el[k] = (char*)glsl_intern(sh, nm);
                        }
                        f.params[f.nparams].elem = el;
                    }
                    f.nparams++;
                    if(eat_punct(&P,",")) continue;
                    break;
                }
                eat_punct(&P,")");
                glsl_st* body = is_punct(&P,"{") ? parse_block(&P) : parse_stmt(&P);
                if(!strcmp(fname,"main")) {
                    sh->main_body = body;
                    /* names are pool-owned; only the param table is freed */
                    for(int i = 0; i < f.nparams; ++i) free(f.params[i].elem);
                    free(f.params);
                } else {
                    f.body = body;
                    if(sh->nfuncs == sh->fcap) {
                        sh->fcap = sh->fcap ? sh->fcap*2 : 4;
                        sh->funcs = (glsl_func*)realloc(sh->funcs, (size_t)sh->fcap*sizeof(glsl_func));
                    }
                    sh->funcs[sh->nfuncs++] = f;
                }
                continue;
            }
        }
        perr(&P, "unexpected top-level token");
        adv(&P);
    }

    free(toks);
    if(P.err != NULL) {
        if(err) *err = P.err; else free(P.err);
        /* A parse error means the shader does not compile (honest GLSL behaviour). */
        glsl_free(sh);
        return NULL;
    }
    if(sh->main_body == NULL) {
        if(err) *err = xdup("no main()");
        glsl_free(sh);
        return NULL;
    }
    /* Optional fast path: compile the AST to bytecode once; NULL keeps the
     * AST interpreter as the only execution path. */
    sh->bc = bc_compile(sh);
    /* Optional native tier on top of the bytecode (aarch64 JIT). NULL on
     * other architectures or when the JIT declines - BC stays the fast path. */
    sh->jit = sh->bc ? glsl_jit_compile((glsl_bc*)sh->bc) : NULL;
    return sh;
}

void glsl_free(glsl_shader* s) {
    if(s == NULL) return;
    glsl_jit_free(s->jit);
    bc_free(s->bc);
    /* All identifier names are pool-owned (interned at parse time); the AST
     * and interface table only borrow pointers, so nothing here frees them
     * individually - the name_pool loop below releases every copy once. */
    free(s->iface);
    /* Free the statement/expression tree. */
    extern void glsl__free_st(glsl_st* st);
    glsl__free_st(s->main_body);
    glsl__free_st(s->globals);
    for(int i = 0; i < s->nfuncs; ++i) {
        glsl_func* f = &s->funcs[i];
        for(int j = 0; j < f->nparams; ++j) free(f->params[j].elem);
        free(f->params);
        glsl__free_st(f->body);
    }
    free(s->funcs);
    for(int i = 0; i < s->npool; ++i) free(s->name_pool[i]);
    for(void** blk = s->name_pool ? (void**)s->name_pool - 1 : NULL; blk != NULL; ) {
        void** prev = (void**)blk[0];
        free(blk);
        blk = prev;
    }
    for(int i = 0; i < (int)(sizeof(s->esplit) / sizeof(s->esplit[0])); ++i) free(s->esplit[i]);
    free(s);
}

/* Recursive AST free (declared here, referenced by glsl_free above). */
static void free_ex(glsl_ex* e);
static void free_st(glsl_st* st);
static void free_ex(glsl_ex* e) {
    if(e == NULL) return;
    /* e->name is pool-owned; enames holds borrowed pool pointers */
    free(e->enames);
    free_ex(e->a); free_ex(e->b); free_ex(e->c);
    for(int i = 0; i < e->nargs; ++i) free_ex(e->args[i]);
    free(e->args);
    free(e);
}
static void free_st(glsl_st* st) {
    if(st == NULL) return;
    /* st->name is pool-owned */
    free_ex(st->init); free_ex(st->cond); free_ex(st->upd);
    free_st(st->pre); free_st(st->s1); free_st(st->s2);
    for(int i = 0; i < st->nbody; ++i) free_st(st->body[i]);
    free(st->body);
    free(st);
}
void glsl__free_st(glsl_st* st) { free_st(st); }

int glsl_var_count(glsl_shader* s, int kind) {
    if(s == NULL) return 0;
    int c = 0;
    for(int i = 0; i < s->niface; ++i) if(s->iface[i].kind == kind) c++;
    return c;
}
const char* glsl_var_name(glsl_shader* s, int kind, int i) {
    if(s == NULL) return NULL;
    int c = 0;
    for(int j = 0; j < s->niface; ++j)
        if(s->iface[j].kind == kind) { if(c == i) return s->iface[j].name; c++; }
    return NULL;
}
int glsl_var_mat(glsl_shader* s, int kind, int i) {
    if(s == NULL) return 0;
    int c = 0;
    for(int j = 0; j < s->niface; ++j)
        if(s->iface[j].kind == kind) { if(c == i) return s->iface[j].mat; c++; }
    return 0;
}
int glsl_var_sampler(glsl_shader* s, int kind, int i) {
    if(s == NULL) return 0;
    int c = 0;
    for(int j = 0; j < s->niface; ++j)
        if(s->iface[j].kind == kind) { if(c == i) return s->iface[j].samp; c++; }
    return 0;
}
int glsl_var_ncomp(glsl_shader* s, int kind, int i) {
    if(s == NULL) return 0;
    int c = 0;
    for(int j = 0; j < s->niface; ++j)
        if(s->iface[j].kind == kind) { if(c == i) return s->iface[j].base; c++; }
    return 0;
}

/* Solid-color fragment fast path: recognise a main() whose whole effect is
 * `gl_FragColor = <uniform vec4>;` optionally followed by ONE if-block that
 * only scales gl_FragColor.a (AMap's fog: the block is guarded by
 * `u_skyHeight < 1.0`, so with the guard uniform >= 1 the output is exactly
 * the uniform color). Returns the uniform's name, or NULL when the shader
 * does anything else. The GL layer re-checks the guard uniform per draw and
 * falls back to the interpreter whenever the alpha branch can be live, so
 * the fast path never changes a rendered pixel. */
static int st_is_fragcolor_assign(glsl_st* st, const char** srcname) {
    if(st == NULL) return 0;
    if(st->k == STK_BLOCK && st->nbody == 1) return st_is_fragcolor_assign(st->body[0], srcname);
    if(st->k != STK_EXPR || st->init == NULL) return 0;
    glsl_ex* e = st->init;
    if(e->k != EXK_ASSIGN || e->op != OP_ASSIGN) return 0;
    glsl_ex* t = e->a;
    if(t == NULL || t->k != EXK_VAR || t->name == NULL || strcmp(t->name, "gl_FragColor")) return 0;
    glsl_ex* v = e->b;
    if(v == NULL || v->k != EXK_VAR || v->name == NULL) return 0;
    *srcname = v->name;
    return 1;
}
/* True when a statement is side-effect-free: a bare declaration or the
 * synthetic wrapper block parse_decl_stmt builds (nopop, all children DECL).
 * Declaration initializers are pure expressions in GLSL ES 1.00. */
static int st_is_decl(glsl_st* st) {
    if(st == NULL) return 0;
    if(st->k == STK_DECL) return 1;
    if(st->k != STK_BLOCK || !st->nopop) return 0;
    for(int i = 0; i < st->nbody; ++i)
        if(st->body[i] == NULL || st->body[i]->k != STK_DECL) return 0;
    return 1;
}
/* True when every statement in the (possibly nested) block is a compound
 * assignment to gl_FragColor.a / .w — an alpha-only modulation. */
static int st_alpha_only(glsl_st* st) {
    if(st == NULL) return 0;
    if(st_is_decl(st)) return 1;   /* local decls are side-effect-free */
    if(st->k == STK_BLOCK) {
        for(int i = 0; i < st->nbody; ++i) if(!st_alpha_only(st->body[i])) return 0;
        return 1;
    }
    if(st->k != STK_EXPR || st->init == NULL) return 0;
    glsl_ex* e = st->init;
    if(e->k != EXK_ASSIGN || e->op != OP_MUL_A) return 0;
    glsl_ex* t = e->a;
    if(t == NULL || t->k != EXK_SWIZ || t->ncomp != 1) return 0;
    if(t->swiz[0] != 3) return 0;
    glsl_ex* b = t->a;
    if(b == NULL || b->k != EXK_VAR || b->name == NULL || strcmp(b->name, "gl_FragColor")) return 0;
    return 1;
}
const char* glsl_solid_frag_uniform(glsl_shader* s, int* has_alpha_if) {
    if(has_alpha_if) *has_alpha_if = 0;
    if(s == NULL || s->stage != GLSL_STAGE_FRAGMENT || s->main_body == NULL) return NULL;
    glsl_st* m = s->main_body;
    if(m->k != STK_BLOCK) return NULL;
    /* Walk the top-level statements: local declarations are side-effect-free
     * and may be skipped; exactly one gl_FragColor = <uniform> assignment is
     * required, plus at most one trailing if whose body only modulates alpha.
     * Anything else (discard, return, loops, a second color write) fails. */
    const char* nm = NULL;
    int nassign = 0, nif = 0;
    for(int i = 0; i < m->nbody; ++i) {
        glsl_st* st = m->body[i];
        if(st == NULL) return NULL;
        if(st_is_decl(st)) continue;
        if(st->k == STK_BLOCK && st->nbody == 0) continue;   /* empty ';' */
        const char* anm = NULL;
        if(nassign == 0 && st_is_fragcolor_assign(st, &anm)) { nm = anm; nassign = 1; continue; }
        if(nassign == 1 && nif == 0 && st->k == STK_IF && st->s2 == NULL && st_alpha_only(st->s1)) { nif = 1; if(has_alpha_if) *has_alpha_if = 1; continue; }
        return NULL;
    }
    if(nassign == 0 || nm == NULL) return NULL;
    /* the source must be a declared vec4 uniform (not an attribute/varying) */
    for(int i = 0; i < s->niface; ++i)
        if(s->iface[i].kind == GLSL_VAR_UNIFORM && s->iface[i].base == 4 &&
           s->iface[i].mat == 0 && s->iface[i].samp == 0 &&
           !strcmp(s->iface[i].name, nm)) return nm;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Interpreter                                                         */
/* ------------------------------------------------------------------ */
/* local_t / run_t / bc_state live in js_glsl_bc.h (shared with the JIT). */

/* PERF: only the header + c[4] are zeroed; m[16] stays untouched because it
 * is read exclusively when mat >= 2 (every matrix path sets it first). This
 * drops 64 of the 100 memset bytes on an extremely hot helper. */
static glsl_val vzero(int n) {
    glsl_val v;
    v.n = n; v.mat = 0; v.samp = 0;
    v.c[0] = v.c[1] = v.c[2] = v.c[3] = 0.0f;
    return v;
}
/* Identity matN (column-major). m[] MUST be fully written: vzero leaves it
 * untouched (PERF), and a partially filled matrix reads stale stack bytes as
 * off-diagonal elements (amap label VS mat4(1.0) garbage clip root cause). */
static glsl_val videntity(int dim) {
    glsl_val v = vzero(dim);
    v.mat = dim;
    for(int i = 0; i < dim * dim; ++i) v.m[i] = 0.0f;
    for(int i = 0; i < dim; ++i) v.m[i * dim + i] = 1.0f;
    return v;
}
static int vtruthy(const glsl_val* v) { return (v->n >= 1) ? (v->c[0] != 0.0f) : 0; }

static local_t* find_local(run_t* r, const char* name) {
    unsigned h = ((unsigned long)(size_t)name >> 4) & 63u;
    int sl = r->lcache[h].slot;
    if(r->lcache[h].name == name) {
        if(sl >= 0 && sl < r->nlocals && r->locals[sl].name == name)
            return &r->locals[sl];
        if(sl < 0) return NULL;   /* cached miss: set_local refreshes on add */
    }
    for(int i = r->nlocals-1; i >= 0; --i)
        if(r->locals[i].name == name) {
            r->lcache[h].name = name; r->lcache[h].slot = i;
            return &r->locals[i];
        }
    r->lcache[h].name = name; r->lcache[h].slot = -1;
    return NULL;
}
static void set_local(run_t* r, const char* name, const glsl_val* v) {
    local_t* L = find_local(r, name);
    if(L) { L->v = *v; return; }
    if(r->nlocals < (int)(sizeof(r->locals)/sizeof(r->locals[0]))) {
        r->locals[r->nlocals].name = name;   /* interned pointer, pool-owned */
        r->locals[r->nlocals].v = *v;
        unsigned h = ((unsigned long)(size_t)name >> 4) & 63u;
        r->lcache[h].name = name; r->lcache[h].slot = r->nlocals;
        r->nlocals++;
    }
}

/* Read an interface/built-in input by name (locals take precedence). */
static glsl_val elem_read(run_t* r, const char* name);
static glsl_val read_var(run_t* r, const char* name) {
    local_t* L = find_local(r, name);
    if(L) return L->v;
    glsl_val out = vzero(1);
    if(r->getv && r->getv(r->ud, name, &out)) return out;
    if(strchr(name, '[') != NULL) return elem_read(r, name);   /* vec/mat index */
    return vzero(4);   /* unknown: zero vec4 (harmless, keeps component reads in range) */
}

/* Component accessor with clamping (swizzle indices may exceed a scalar's n). */
static float comp(const glsl_val* v, int i) {
    if(v->n == 1) return v->c[0];      /* scalar broadcasts */
    if(i < v->n) return v->c[i];
    return 0.0f;
}

/* Constant vector/matrix indexing desugars to "base[k]" names at parse time
 * (the array convention). Real arrays own per-element locals/interface names,
 * but vectors/matrices do not - when no such name exists, fall back to reading
 * the base value and taking component k (matrix: column k). Only runs on the
 * miss path, so genuine array element reads stay untouched. */
static int split_elem(const char* name, char* base, size_t cap, int* idx) {
    const char* lb = strchr(name, '[');
    if(lb == NULL || lb == name || name[strlen(name) - 1] != ']') return 0;
    size_t bl = (size_t)(lb - name);
    if(bl >= cap) return 0;
    memcpy(base, name, bl); base[bl] = 0;
    *idx = atoi(lb + 1);
    return 1;
}
/* split_elem + pool lookup of the base, memoized per shader: line / text
 * fragment shaders read `u_info[1]` / `v_uv[0]` on every pixel and the split
 * plus the pool's strcmp scan cost more than the read itself. Both are pure
 * functions of the name string, and a pool-owned name pointer identifies its
 * string for the shader's lifetime. Returns the interned base (`buf` itself
 * when the pool could not take it), or NULL when `name` is not "base[k]". */
static const char* elem_split(run_t* r, const char* name, char* buf, size_t cap, int* idx) {
    glsl_shader* s = r->sh;
    unsigned h = (unsigned)((size_t)name >> 4) & 31u;
    if(s != NULL)
        for(unsigned k = 0; k < 2; ++k) {
            struct glsl_esplit* e = __atomic_load_n(&s->esplit[h ^ k], __ATOMIC_ACQUIRE);
            if(e != NULL && e->name == name) { *idx = e->ix; return e->bn; }
        }
    if(!split_elem(name, buf, cap, idx)) return NULL;
    const char* bn = glsl_intern(s, buf);
    if(s != NULL && bn != buf) {
        int n; char** pool = pool_snap(s, &n);
        for(int i = 0; i < n; ++i)
            if(pool[i] == name) {   /* only pool-owned names are stable keys */
                struct glsl_esplit* e = (struct glsl_esplit*)malloc(sizeof(*e));
                if(e == NULL) break;
                e->name = name; e->bn = bn; e->ix = *idx;
                struct glsl_esplit* none = NULL;
                if(!__atomic_compare_exchange_n(&s->esplit[h], &none, e, 0,
                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                    none = NULL;
                    if(!__atomic_compare_exchange_n(&s->esplit[h ^ 1u], &none, e, 0,
                                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                        free(e);   /* both ways taken: this name stays uncached */
                }
                break;
            }
    }
    return bn;
}
/* Resolve a base name for vector/matrix index fallback: locals first, then
 * the getv callback; a bracketed base ("m[0]" of "m[0][1]") resolves through
 * read_var's own fallback. `bn` is the interned base from elem_split.
 * Returns 0 when nothing owns the name. */
static int elem_base(run_t* r, const char* bn, glsl_val* out) {
    if(r->bc_locals != NULL) {
        for(int i = 0; i < r->bc_nglobals; ++i)
            if(r->bc_slotname[i] == bn) { *out = r->bc_locals[i]; return 1; }
        for(int i = r->bc_lo; i < r->bc_hi; ++i)
            if(r->bc_slotname[i] == bn) { *out = r->bc_locals[i]; return 1; }
    }
    if(strchr(bn, '[') == NULL) {
        local_t* L = find_local(r, bn);
        if(L) { *out = L->v; return 1; }
        return (r->getv && r->getv(r->ud, bn, out)) ? 1 : 0;
    }
    local_t* L = find_local(r, bn);
    if(L) { *out = L->v; return 1; }
    glsl_val v = vzero(1);
    if(r->getv && r->getv(r->ud, bn, &v)) { *out = v; return 1; }
    glsl_val fb = elem_read(r, bn);
    /* read_var's unknown fallback is a zero vec4; treat it as not-found so a
     * missing nested element never fabricates a component. */
    if(fb.n == 4 && fb.mat == 0 && fb.c[0] == 0 && fb.c[1] == 0 &&
       fb.c[2] == 0 && fb.c[3] == 0) return 0;
    *out = fb;
    return 1;
}
static int g_elemdbg = -1;   /* EWEB_ELEMDBG=1: trace every element read */
/* Second index of a nested "base[i][j]" name (amap label VS scaleMat4 reads
 * mat4 elements this way). Returns -1 when the name has no second index. */
static int elem_second_ix(const char* name) {
    const char* lb = strchr(name, '[');
    if(lb == NULL) return -1;
    const char* rb = strchr(lb, ']');
    if(rb == NULL || rb[1] != '[') return -1;
    const char* rb2 = strchr(rb + 1, ']');
    if(rb2 == NULL || rb2[1] != 0) return -1;
    return atoi(rb + 2);
}
static glsl_val elem_read(run_t* r, const char* name) {
    char buf[80]; int ix;
    const char* base = elem_split(r, name, buf, sizeof(buf), &ix);
    if(base == NULL) return vzero(4);
    glsl_val v;
    /* Only when the base itself resolves: a missing array element must stay
     * zero, never degrade into a component read of the (nonexistent) base. */
    int ok = elem_base(r, base, &v);
    { if(g_elemdbg < 0) g_elemdbg = getenv("EWEB_ELEMDBG") != NULL;
      if(g_elemdbg) fprintf(stderr, "[elem] %s base=%s ok=%d n=%d mat=%d ix=%d\n",
                       name, base, ok, v.n, v.mat, ix); }
    if(!ok) return vzero(4);
    int jx = elem_second_ix(name);
    if(v.mat >= 2) {
        if(ix < 0 || ix >= v.mat) return vzero(v.mat);
        if(jx >= 0) {
            /* mat[i][j] is the SCALAR at column i, row j - returning the whole
             * column made scalar contexts read m[i*dim+0] for every j. */
            if(jx >= v.mat) return vzero(1);
            glsl_val o = vzero(1);
            o.c[0] = v.m[ix * v.mat + jx];
            return o;
        }
        glsl_val o = vzero(v.mat);
        for(int k = 0; k < v.mat; ++k) o.c[k] = v.m[ix * v.mat + k];
        return o;
    }
    glsl_val o = vzero(1);
    o.c[0] = comp(&v, jx >= 0 ? jx : ix);
    return o;
}
/* Counterpart of elem_read for stores: read-modify-write component k of the
 * base vector (or column k of a matrix) held in a local / interface var. */
static void elem_write(run_t* r, const char* name, const glsl_val* v) {
    char buf[80]; int ix;
    const char* bn = elem_split(r, name, buf, sizeof(buf), &ix);
    if(bn == NULL) {
        if(r->setv) r->setv(r->ud, name, v);
        return;
    }
    int jx = elem_second_ix(name);
    if(jx >= 0) {
        /* Nested "base[i][j] = x": read-modify-write ONE element, keeping the
         * base's full shape (a mat base must stay a mat, not collapse to the
         * column vector the single-index path produces). */
        glsl_val cur;
        if(!elem_base(r, bn, &cur)) {
            if(r->setv) r->setv(r->ud, name, v);
            return;
        }
        if(cur.mat >= 2) {
            if(ix < 0 || ix >= cur.mat || jx >= cur.mat) return;
            cur.m[ix * cur.mat + jx] = comp(v, 0);
        } else {
            if(jx < 0 || jx >= 4) return;
            if(cur.n < jx + 1) cur.n = jx + 1;
            cur.c[jx] = comp(v, 0);
        }
        local_t* L = find_local(r, bn);
        if(L) { L->v = cur; return; }
        if(r->bc_locals != NULL) {
            for(int i = 0; i < r->bc_nglobals; ++i)
                if(r->bc_slotname[i] == bn) { r->bc_locals[i] = cur; return; }
            for(int i = r->bc_lo; i < r->bc_hi; ++i)
                if(r->bc_slotname[i] == bn) { r->bc_locals[i] = cur; return; }
        }
        if(r->setv) r->setv(r->ud, bn, &cur);
        return;
    }
    glsl_val cur;
    if(!elem_base(r, bn, &cur)) {
        /* No base value owns this name: genuine array-element interface
         * (e.g. varying vec4 a[3]) - keep the name-based setv contract. */
        if(r->setv) r->setv(r->ud, name, v);
        return;
    }
    if(cur.mat >= 2) {
        if(ix < 0 || ix >= cur.mat) return;
        for(int k = 0; k < cur.mat && k < v->n; ++k) cur.m[ix * cur.mat + k] = v->c[k];
    } else {
        if(ix < 0 || ix >= 4) return;
        if(cur.n < ix + 1) cur.n = ix + 1;
        cur.c[ix] = comp(v, 0);
    }
    local_t* L = find_local(r, bn);
    if(L) { L->v = cur; return; }
    if(r->bc_locals != NULL) {
        for(int i = 0; i < r->bc_nglobals; ++i)
            if(r->bc_slotname[i] == bn) { r->bc_locals[i] = cur; return; }
        for(int i = r->bc_lo; i < r->bc_hi; ++i)
            if(r->bc_slotname[i] == bn) { r->bc_locals[i] = cur; return; }
    }
    if(r->setv) r->setv(r->ud, bn, &cur);
}

static void eval_ex(run_t* r, glsl_ex* e, glsl_val* out);
static void   exec_st(run_t* r, glsl_st* s);
static void   exec_block(run_t* r, glsl_st* blk);

/* PERF: the whole eval chain writes through an out pointer - glsl_val is
 * ~92 bytes and returning it by value chained stack temporaries through
 * every expression node of every fragment. */
static void do_ctor(glsl_ex* e, run_t* r, glsl_val* out) {
    int target = e->ncomp;
    /* matN constructors: identity (no args), scalar diagonal, matrix copy
     * (same or larger source -> upper-left submatrix), or column-major fill
     * from flattened scalar/vector arguments (GLSL ES 1.00 rules). */
    if(e->mat >= 2 && e->mat <= 4) {
        int dim = e->mat;
        *out = vzero(dim);
        out->mat = dim;
        for(int i = 0; i < dim * dim; ++i) out->m[i] = 0.0f;   /* vzero skips m[] */
        if(e->nargs == 0) {
            for(int i = 0; i < dim; ++i) out->m[i * dim + i] = 1.0f;
            return;
        }
        if(e->nargs == 1) {
            glsl_val a; eval_ex(r, e->args[0], &a);
            if(a.mat >= 2) {
                int src = a.mat;
                int cp = dim < src ? dim : src;
                for(int col = 0; col < cp; ++col)
                    for(int row = 0; row < cp; ++row)
                        out->m[col * dim + row] = a.m[col * src + row];
                return;
            }
            if(a.n == 1) {
                for(int i = 0; i < dim; ++i) out->m[i * dim + i] = a.c[0];
                return;
            }
            /* single vector shorter than dim*dim: fill leading elements */
            for(int i = 0; i < dim * dim && i < a.n; ++i) out->m[i] = a.c[i];
            return;
        }
        int fill = 0;
        for(int i = 0; i < e->nargs && fill < dim * dim; ++i) {
            glsl_val a; eval_ex(r, e->args[i], &a);
            if(a.mat >= 2) {
                for(int j = 0; j < a.mat * a.mat && fill < dim * dim; ++j)
                    out->m[fill++] = a.m[j];
            } else {
                for(int j = 0; j < a.n && fill < dim * dim; ++j)
                    out->m[fill++] = a.c[j];
            }
        }
        return;
    }
    *out = vzero(target);
    /* Single scalar argument broadcasts to all components (GLSL rule). */
    if(e->nargs == 1) {
        glsl_val a; eval_ex(r, e->args[0], &a);
        if(a.n == 1) { for(int i=0;i<target;++i) out->c[i]=a.c[0]; return; }
        for(int i=0;i<target && i<a.n;++i) out->c[i]=a.c[i];
        return;
    }
    int fill = 0;
    for(int i = 0; i < e->nargs && fill < target; ++i) {
        glsl_val a; eval_ex(r, e->args[i], &a);
        for(int j = 0; j < a.n && fill < target; ++j) out->c[fill++] = a.c[j];
    }
}

static float fmin2(float a, float b){ return a<b?a:b; }
static float fmax2(float a, float b){ return a>b?a:b; }

/* Apply a scalar unary math builtin to every component. */
static void map1(const glsl_val* a, int fn, glsl_val* r) {
    *r = vzero(a->n);
    for(int i=0;i<a->n;++i) {
        float x = a->c[i], y = 0;
        switch(fn) {
            case 0: y = x*(float)M_PI/180.0f; break;      /* radians */
            case 1: y = x*180.0f/(float)M_PI; break;      /* degrees */
            case 2: y = sinf(x); break;
            case 3: y = cosf(x); break;
            case 4: y = tanf(x); break;
            case 5: y = asinf(x); break;
            case 6: y = acosf(x); break;
            case 7: y = fabsf(x); break;
            case 8: y = (x>0)?1.0f:((x<0)?-1.0f:0.0f); break;  /* sign */
            case 9: y = floorf(x); break;
            case 10: y = ceilf(x); break;
            case 11: y = x - floorf(x); break;            /* fract */
            case 12: y = sqrtf(x); break;
            case 13: y = expf(x); break;
            case 14: y = logf(x); break;
            case 15: y = exp2f(x); break;
            case 16: y = log2f(x); break;
            case 17: y = 1.0f/sqrtf(x); break;            /* inversesqrt */
            case 18: y = -x; break;                        /* reserved */
            default: y = x; break;
        }
        r->c[i] = y;
    }
}

/* Component-wise binary with scalar broadcast (min/max/mod/pow/mix/step/...). */
static void map2(const glsl_val* a, const glsl_val* b, int fn, glsl_val* r) {
    *r = vzero((a->n > b->n) ? a->n : b->n);
    for(int i=0;i<r->n;++i) {
        float x = comp(a,i), y = comp(b,i), z = 0;
        switch(fn) {
            case 0: z = fmin2(x,y); break;                 /* min */
            case 1: z = fmax2(x,y); break;                 /* max */
            case 2: z = x - y*floorf(x/(y!=0?y:1e-20f)); break;  /* mod */
            case 3: z = powf(x,y); break;                  /* pow */
            case 4: z = (y<x)?0.0f:1.0f; break;            /* step(edge=x,x=y): 0 when y<edge */
            case 5: z = atan2f(x,y); break;                /* atan(y=x, x=y) */
            default: z = x; break;
        }
        r->c[i] = z;
    }
}

static float vdot(const glsl_val* a, const glsl_val* b) {
    int n = (a->n<b->n)?a->n:b->n;
    float s = 0; for(int i=0;i<n;++i) s += comp(a,i)*comp(b,i);
    return s;
}
static float vlen(const glsl_val* a) { return sqrtf(vdot(a,a)); }

/* Builtin dispatch on already-evaluated arguments (shared by the AST
 * interpreter and the bytecode VM). bid was resolved at parse time. */
static void builtin_vals(run_t* r, int bid, glsl_val* A, int na, glsl_val* out) {
    switch(bid) {
        case BLT_TEXTURE:
            /* Real sampling when the GL layer supplied a callback: A[0] is the
             * sampler (c[0] = texture unit), A[1] the (s,t) coordinate. Without a
             * callback keep the historical opaque-black stub. */
            *out = vzero(4);
            if(r->sample != NULL && na >= 2) {
                if(r->sample(r->ud, (int)comp(&A[0],0), comp(&A[1],0), comp(&A[1],1), out))
                    return;
            }
            out->c[3] = 1.0f;
            return;
        case BLT_MATRIXCOMPMULT:
            if(na >= 2 && A[0].mat >= 2 && A[0].mat == A[1].mat) {
                *out = vzero(A[0].mat); out->mat = A[0].mat;
                for(int i = 0; i < out->mat * out->mat; ++i) out->m[i] = A[0].m[i] * A[1].m[i];
                return;
            }
            *out = vzero(na ? A[0].n : 1);
            return;
        case BLT_FLOAT: *out = vzero(1); out->c[0] = na?comp(&A[0],0):0; return;
        case BLT_INT: case BLT_BOOL: *out = vzero(1); out->c[0] = na?(float)(int)comp(&A[0],0):0; return;
        default: break;
    }
    if(na == 0) { *out = vzero(1); return; }
    if(bid >= BLT_M1_BASE && bid < BLT_M1_BASE + 18) {
        map1(&A[0], bid - BLT_M1_BASE, out);
        return;
    }
    switch(bid) {
        case BLT_ATAN: if(na>=2) map2(&A[0],&A[1],5,out); else map1(&A[0],4,out); return;
        case BLT_MIN:  map2(&A[0],&A[1],0,out); return;
        case BLT_MAX:  map2(&A[0],&A[1],1,out); return;
        case BLT_MOD:  map2(&A[0],&A[1],2,out); return;
        case BLT_POW:  map2(&A[0],&A[1],3,out); return;
        case BLT_STEP: map2(&A[0],&A[1],4,out); return;
        case BLT_LENGTH:   *out = vzero(1); out->c[0]=vlen(&A[0]); return;
        case BLT_DISTANCE: { glsl_val d = vzero(A[0].n); for(int i=0;i<d.n;++i) d.c[i]=comp(&A[0],i)-comp(&A[1],i); *out = vzero(1); out->c[0]=vlen(&d); return; }
        case BLT_DOT:      *out = vzero(1); out->c[0]=vdot(&A[0],&A[1]); return;
        case BLT_NORMALIZE:{ float L=vlen(&A[0]); *out = A[0]; if(L!=0) for(int i=0;i<out->n;++i) out->c[i]/=L; return; }
        case BLT_CROSS: {
            *out = vzero(3);
            float x0=comp(&A[0],0),y0=comp(&A[0],1),z0=comp(&A[0],2);
            float x1=comp(&A[1],0),y1=comp(&A[1],1),z1=comp(&A[1],2);
            out->c[0]=y0*z1-z0*y1; out->c[1]=z0*x1-x0*z1; out->c[2]=x0*y1-y0*x1; return;
        }
        case BLT_REFLECT: {
            float d=vdot(&A[1],&A[0]); *out = A[0];
            for(int i=0;i<out->n;++i) out->c[i]=comp(&A[0],i)-2.0f*d*comp(&A[1],i);
            return;
        }
        case BLT_MIX: {
            *out = vzero((A[0].n>A[1].n)?A[0].n:A[1].n);
            for(int i=0;i<out->n;++i){ float x=comp(&A[0],i),y=comp(&A[1],i),a=comp(&A[2],i); out->c[i]=x*(1.0f-a)+y*a; }
            return;
        }
        case BLT_CLAMP: {
            *out = A[0];
            for(int i=0;i<out->n;++i){ float x=comp(&A[0],i); out->c[i]=fmin2(fmax2(x,comp(&A[1],i)),comp(&A[2],i)); }
            return;
        }
        case BLT_SMOOTHSTEP: {
            *out = vzero(A[2].n);
            for(int i=0;i<out->n;++i){
                float e0=comp(&A[0],i),e1=comp(&A[1],i),x=comp(&A[2],i);
                float denom=(e1-e0); float t=(denom!=0)?(x-e0)/denom:0.0f;
                t=fmin2(fmax2(t,0.0f),1.0f); out->c[i]=t*t*(3.0f-2.0f*t);
            }
            return;
        }
        default: break;
    }
    /* Unknown builtin: zero of the first arg's shape (never crash). */
    *out = vzero(A[0].n);
}

static void eval_call(run_t* r, glsl_ex* e, glsl_val* out) {
    const char* fn = e->name ? e->name : "";
    /* User-defined functions take precedence over builtins of the same name
     * (GLSL allows shadowing). The matching index is cached per call site;
     * names are interned so the scan compares pointers, not strings. */
    int fi;
    if(e->fidx > 0) fi = e->fidx - 1;
    else if(e->fidx < 0) fi = -1;
    else {
        fi = -1;
        for(int i = 0; i < r->sh->nfuncs; ++i)
            if(r->sh->funcs[i].name == fn) { fi = i; break; }
        e->fidx = (fi >= 0) ? fi + 1 : -1;
    }
    if(fi >= 0) {
        glsl_func* f = &r->sh->funcs[fi];
        if(r->depth >= 32) { *out = vzero(1); return; }   /* runaway recursion guard */
        int save = r->nlocals;
        int save_ret = r->returned;
        glsl_val save_val = r->retval;
        r->returned = 0;
        for(int i = 0; i < f->nparams; ++i) {
            glsl_ex* arg = (i < e->nargs) ? e->args[i] : NULL;
            if(f->params[i].arr > 0) {
                /* Array parameter: bind each element from the caller's
                 * "arg[k]". Both sides use interned names; the source element
                 * names are cached on the argument node after first use. */
                int arr = f->params[i].arr;
                if(arg != NULL && arg->k == EXK_VAR && arg->name != NULL) {
                    if(arg->nenames < arr) {
                        char** en = (char**)realloc(arg->enames, (size_t)arr*sizeof(char*));
                        if(en != NULL) {
                            arg->enames = en;
                            for(int k = arg->nenames; k < arr; ++k) {
                                char src[80];
                                snprintf(src, sizeof(src), "%s[%d]", arg->name, k);
                                en[k] = (char*)glsl_intern(r->sh, src);
                            }
                            arg->nenames = arr;
                        }
                    }
                    if(arg->nenames >= arr) {
                        for(int k = 0; k < arr; ++k) {
                            glsl_val v = read_var(r, arg->enames[k]);
                            set_local(r, f->params[i].elem[k], &v);
                        }
                        continue;
                    }
                }
                const char* base = (arg && arg->k == EXK_VAR && arg->name) ? arg->name : "";
                for(int k = 0; k < arr; ++k) {
                    char dst[80], src[80];
                    snprintf(dst, sizeof(dst), "%s[%d]", f->params[i].name, k);
                    snprintf(src, sizeof(src), "%s[%d]", base, k);
                    glsl_val v = read_var(r, glsl_intern(r->sh, src));
                    set_local(r, glsl_intern(r->sh, dst), &v);
                }
            } else {
                glsl_val v;
                if(arg) eval_ex(r, arg, &v); else v = vzero(1);
                set_local(r, f->params[i].name, &v);
            }
        }
        r->depth++;
        exec_block(r, f->body);
        r->depth--;
        r->broke = r->continued = 0;   /* stray loop flags must not leak to caller */
        *out = r->retval;
        r->returned = save_ret;
        r->retval = save_val;
        r->nlocals = save;
        return;
    }
    glsl_val A[4]; int na = e->nargs < 4 ? e->nargs : 4;
    for(int i=0;i<na;++i) eval_ex(r, e->args[i], &A[i]);
    builtin_vals(r, e->bid, A, na, out);
}

/* Matrix algebra helpers (column-major: element(row,col) = m[col*dim+row]). */
static glsl_val mat_mul_vec(const glsl_val* m, const glsl_val* v) {
    int dim = m->mat;
    glsl_val r = vzero(dim);
    for(int row = 0; row < dim; ++row) {
        float s = 0;
        for(int k = 0; k < dim; ++k) s += m->m[k * dim + row] * comp(v, k);
        r.c[row] = s;
    }
    return r;
}
static glsl_val vec_mul_mat(const glsl_val* v, const glsl_val* m) {
    int dim = m->mat;
    glsl_val r = vzero(dim);
    for(int col = 0; col < dim; ++col) {
        float s = 0;
        for(int k = 0; k < dim; ++k) s += comp(v, k) * m->m[col * dim + k];
        r.c[col] = s;
    }
    return r;
}
static glsl_val mat_mul_mat(const glsl_val* a, const glsl_val* b) {
    int dim = a->mat;   /* caller guarantees matching dimensions */
    glsl_val r = vzero(dim);
    r.mat = dim;
    for(int col = 0; col < dim; ++col)
        for(int row = 0; row < dim; ++row) {
            float s = 0;
            for(int k = 0; k < dim; ++k)
                s += a->m[k * dim + row] * b->m[col * dim + k];
            r.m[col * dim + row] = s;
        }
    return r;
}
/* Component-wise op of a matrix with a scalar or another same-dim matrix. */
static glsl_val mat_compwise(int op, const glsl_val* a, const glsl_val* b) {
    int dim = a->mat, ne = dim * dim;
    glsl_val r = vzero(dim);
    r.mat = dim;
    int bmat = (b->mat == dim);
    for(int i = 0; i < ne; ++i) {
        float x = a->m[i], y = bmat ? b->m[i] : comp(b, 0), z = 0;
        if(op==OP_ADD) z=x+y;
        else if(op==OP_SUB) z=x-y;
        else if(op==OP_MUL) z=x*y;
        else z = (y!=0)? x/y : (x!=0? (x>0?INFINITY:-INFINITY):0.0f);
        r.m[i] = z;
    }
    return r;
}

static void do_binop(int op, const glsl_val* a, const glsl_val* b, glsl_val* out) {
    /* GLSL matrix rules: mat*vec / vec*mat / mat*mat are linear algebra;
     * mat+mat, mat+-scalar, mat*scalar, mat/scalar are component-wise.
     * PERF: operands AND result passed by pointer (glsl_val is ~92 bytes;
     * by-value chaining copied hundreds of bytes per expression node).
     * The scalar path reads both operands fully before writing out, so out
     * may alias a or b (compound assignment reads the target first). */
    if(a->mat >= 2 || b->mat >= 2) {
        if(op == OP_MUL) {
            if(a->mat >= 2 && b->mat == 0 && b->n == a->mat) { *out = mat_mul_vec(a, b); return; }
            if(a->mat == 0 && b->mat >= 2 && a->n == b->mat) { *out = vec_mul_mat(a, b); return; }
            if(a->mat >= 2 && a->mat == b->mat) { *out = mat_mul_mat(a, b); return; }
            if(a->mat >= 2 && b->mat == 0 && b->n == 1) { *out = mat_compwise(OP_MUL, a, b); return; }
            if(b->mat >= 2 && a->mat == 0 && a->n == 1) {
                /* scalar * mat: component-wise, commute */
                *out = mat_compwise(OP_MUL, b, a);
                return;
            }
        }
        if(a->mat >= 2 && (op==OP_ADD || op==OP_SUB || op==OP_DIV) &&
           (b->mat == a->mat || (b->mat == 0 && b->n == 1))) {
            *out = mat_compwise(op, a, b);
            return;
        }
        if(b->mat >= 2 && (op==OP_ADD || op==OP_SUB) && a->mat == 0 && a->n == 1) {
            /* scalar + mat is component-wise; scalar - mat too */
            glsl_val am = vzero(b->mat); am.mat = b->mat;
            for(int i = 0; i < b->mat * b->mat; ++i) am.m[i] = a->c[0];
            *out = mat_compwise(op, &am, b);
            return;
        }
        if(op == OP_EQ || op == OP_NE) {
            int eq = (a->mat == b->mat);
            if(eq) for(int i = 0; i < a->mat * a->mat; ++i)
                if(a->m[i] != b->m[i]) { eq = 0; break; }
            *out = vzero(1);
            out->c[0] = (op==OP_EQ) ? (eq?1.0f:0.0f) : (eq?0.0f:1.0f);
            return;
        }
        /* Unsupported matrix combination: zero scalar (never crash). */
        *out = vzero(1);
        return;
    }
    switch(op) {
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: {
            int n = (a->n>b->n)?a->n:b->n;
            float c[4];
            for(int i=0;i<n;++i){
                float x=comp(a,i), y=comp(b,i), z=0;
                if(op==OP_ADD) z=x+y;
                else if(op==OP_SUB) z=x-y;
                else if(op==OP_MUL) z=x*y;
                else z = (y!=0)? x/y : (x!=0? (x>0?INFINITY:-INFINITY):0.0f);
                c[i]=z;
            }
            /* PERF: write header + c[4] in place; the old `*out = vzero(n)`
             * copied the whole ~92B glsl_val (incl. the never-read m[16]) on
             * every component-wise op, the hottest instruction in the VM. */
            out->n=n; out->mat=0; out->samp=0;
            out->c[0]=c[0]; out->c[1]=(n>1)?c[1]:0.0f;
            out->c[2]=(n>2)?c[2]:0.0f; out->c[3]=(n>3)?c[3]:0.0f;
            return;
        }
        case OP_EQ: case OP_NE: {
            int n=(a->n>b->n)?a->n:b->n; int eq=1;
            for(int i=0;i<n;++i) if(comp(a,i)!=comp(b,i)) { eq=0; break; }
            *out = vzero(1); out->c[0] = (op==OP_EQ)? (eq?1.0f:0.0f) : (eq?0.0f:1.0f); return;
        }
        case OP_LT: case OP_GT: case OP_LE: case OP_GE: {
            float x=comp(a,0), y=comp(b,0); int t=0;
            if(op==OP_LT) t=x<y; else if(op==OP_GT) t=x>y; else if(op==OP_LE) t=x<=y; else t=x>=y;
            *out = vzero(1); out->c[0]=t?1.0f:0.0f; return;
        }
        case OP_LAND: { int t=(vtruthy(a)&&vtruthy(b)); *out = vzero(1); out->c[0]=t?1.0f:0.0f; return; }
        case OP_LOR:  { int t=(vtruthy(a)||vtruthy(b)); *out = vzero(1); out->c[0]=t?1.0f:0.0f; return; }
        default: *out = vzero(1); return;
    }
}

/* Resolve an lvalue base (EXK_VAR or EXK_INDEX chain) to its desugared name:
 * arrays live as per-element variables "a[0]", "a[1]", ... so indexing is a
 * name construction, keeping the GL layer's name-based plumbing unchanged. */
static int resolve_name(run_t* r, glsl_ex* e, char* nm, size_t cap) {
    if(e == NULL) return 0;
    if(e->k == EXK_VAR) {
        snprintf(nm, cap, "%s", e->name ? e->name : "");
        return 1;
    }
    if(e->k == EXK_INDEX) {
        char base[80];
        if(!resolve_name(r, e->a, base, sizeof(base))) return 0;
        glsl_val ix; eval_ex(r, e->b, &ix);
        snprintf(nm, cap, "%s[%d]", base, (int)comp(&ix, 0));
        return 1;
    }
    return 0;
}

/* Write `v` into an assignment target expression (var / array element, with
 * optional swizzle read-modify-write). Names are interned pointers, so the
 * local lookup is a pointer scan and setv receives a stable pool pointer. */
static void write_target(run_t* r, glsl_ex* tgt, const glsl_val* v) {
    if(tgt == NULL) return;
    if(tgt->k == EXK_VAR || tgt->k == EXK_INDEX) {
        char nm[80];
        const char* name;
        if(tgt->k == EXK_VAR) name = tgt->name ? tgt->name : "";
        else {
            if(!resolve_name(r, tgt, nm, sizeof(nm))) return;
            name = glsl_intern(r->sh, nm);
        }
        local_t* L = find_local(r, name);
        if(L) L->v = *v;
        else if(strchr(name, '[') != NULL) elem_write(r, name, v);   /* vec/mat index */
        else if(r->setv) r->setv(r->ud, name, v);
        return;
    }
    if(tgt->k == EXK_SWIZ && tgt->a && (tgt->a->k == EXK_VAR || tgt->a->k == EXK_INDEX)) {
        char nm[80];
        const char* name;
        if(tgt->a->k == EXK_VAR) name = tgt->a->name ? tgt->a->name : "";
        else {
            if(!resolve_name(r, tgt->a, nm, sizeof(nm))) return;
            name = glsl_intern(r->sh, nm);
        }
        glsl_val cur;
        local_t* L = find_local(r, name);
        if(L) cur = L->v;
        else { cur = vzero(4); if(r->getv) r->getv(r->ud, name, &cur); }
        for(int i=0;i<tgt->ncomp;++i) {
            int ci = tgt->swiz[i];
            float src = comp(v, i);
            if(ci < 4) cur.c[ci] = src;
        }
        if(cur.n < tgt->ncomp) cur.n = tgt->ncomp;
        if(L) L->v = cur;
        else if(r->setv) r->setv(r->ud, name, &cur);
        return;
    }
    /* Unsupported target: evaluate and drop. */
}

static void eval_ex(run_t* r, glsl_ex* e, glsl_val* out) {
    if(e == NULL) { *out = vzero(1); return; }
    switch(e->k) {
        case EXK_NUM:  *out = vzero(1); out->c[0]=(float)e->num; return;
        case EXK_BOOL: *out = vzero(1); out->c[0]=e->bval?1.0f:0.0f; return;
        case EXK_VAR: {
            /* O(1) fast path: the cached slot is valid while it still holds
             * this interned name (scope pops / shadowing invalidate it). */
            const char* nm = e->name ? e->name : "";
            int sl = e->lslot;
            if(sl > 0 && sl <= r->nlocals && r->locals[sl-1].name == nm) {
                *out = r->locals[sl-1].v; return;
            }
            local_t* L = find_local(r, nm);
            if(L) { e->lslot = (int)(L - r->locals) + 1; *out = L->v; return; }
            if(sl == 0) {
                /* Classify once per node: declared uniforms are constant for
                 * the whole draw, so their reads can hit the per-run ucache.
                 * iface names are interned exactly like expression names. */
                int isU = 0;
                for(int i = 0; i < r->sh->niface; ++i)
                    if(r->sh->iface[i].kind == GLSL_VAR_UNIFORM && r->sh->iface[i].name == nm) { isU = 1; break; }
                sl = e->lslot = isU ? -2 : -1;
            }
            if(sl == -2) {
                unsigned uh = ((unsigned long)(size_t)nm >> 4) & 31u;
                if(r->ucache[uh].gen == r->ugen && r->ucache[uh].name == nm) {
                    *out = r->ucache[uh].v; return;
                }
                *out = vzero(1);
                if(r->getv && r->getv(r->ud, nm, out)) {
                    r->ucache[uh].gen = r->ugen; r->ucache[uh].name = nm; r->ucache[uh].v = *out;
                    return;
                }
                if(strchr(nm, '[') != NULL) { *out = elem_read(r, nm); return; }
                *out = vzero(4); return;
            }
            *out = vzero(1);
            if(r->getv && r->getv(r->ud, nm, out)) return;
            if(strchr(nm, '[') != NULL) { *out = elem_read(r, nm); return; }
            *out = vzero(4);   /* unknown: zero vec4 */
            return;
        }
        case EXK_INDEX: {
            char nm[80];
            if(!resolve_name(r, e, nm, sizeof(nm))) { *out = vzero(4); return; }
            *out = read_var(r, glsl_intern(r->sh, nm));
            return;
        }
        case EXK_CTOR: do_ctor(e, r, out); return;
        case EXK_CALL: eval_call(r, e, out); return;
        case EXK_SWIZ: {
            glsl_val base; eval_ex(r, e->a, &base);
            *out = vzero(e->ncomp);
            for(int i=0;i<e->ncomp;++i) out->c[i] = comp(&base, e->swiz[i]);
            return;
        }
        case EXK_UN: {
            glsl_val a; eval_ex(r, e->a, &a);
            if(e->op==UN_NOT){ *out = vzero(1); out->c[0]=vtruthy(&a)?0.0f:1.0f; return; }
            *out = a;
            if(e->op==UN_POS) return;
            if(a.mat >= 2) { for(int i=0;i<a.mat*a.mat;++i) out->m[i]=-a.m[i]; return; }
            for(int i=0;i<a.n;++i) out->c[i]=-a.c[i]; return;
        }
        case EXK_BIN: {
            glsl_val a; eval_ex(r, e->a, &a);
            /* short-circuit for logical ops */
            if(e->op==OP_LAND && !vtruthy(&a)) { *out = vzero(1); return; }
            if(e->op==OP_LOR && vtruthy(&a)) { *out = vzero(1); out->c[0]=1.0f; return; }
            glsl_val b; eval_ex(r, e->b, &b);
            do_binop(e->op, &a, &b, out);
            return;
        }
        case EXK_TERN: {
            glsl_val c; eval_ex(r, e->a, &c);
            eval_ex(r, vtruthy(&c) ? e->b : e->c, out);
            return;
        }
        case EXK_ASSIGN: {
            glsl_val rhs; eval_ex(r, e->b, &rhs);
            if(e->op != OP_ASSIGN) {
                glsl_val cur; eval_ex(r, e->a, &cur);
                int ao = (e->op==OP_ADD_A)?OP_ADD:(e->op==OP_SUB_A)?OP_SUB:(e->op==OP_MUL_A)?OP_MUL:OP_DIV;
                do_binop(ao, &cur, &rhs, &rhs);
            }
            write_target(r, e->a, &rhs);
            *out = rhs;
            return;
        }
        default: *out = vzero(1); return;
    }
}

static void exec_block(run_t* r, glsl_st* blk) {
    if(blk == NULL) return;
    int save = r->nlocals;
    for(int i=0;i<blk->nbody && !r->returned && !r->discarded && !r->broke && !r->continued;++i)
        exec_st(r, blk->body[i]);
    if(!blk->nopop) r->nlocals = save;   /* pop block-scoped locals (unless this
                                          * is a declaration wrapper block) */
}

static void exec_st(run_t* r, glsl_st* s) {
    if(s == NULL || r->returned || r->discarded || r->broke || r->continued) return;
    switch(s->k) {
        case STK_BLOCK: exec_block(r, s); return;
        case STK_DECL: {
            glsl_val v;
            if(s->init) eval_ex(r, s->init, &v);
            else if(s->mat >= 2) v = videntity(s->mat);
            else v = vzero(s->type ? s->type : 1);
            if(!s->init && s->mat == 0) v.n = s->type ? s->type : 1;
            set_local(r, s->name ? s->name : "", &v);
            return;
        }
        case STK_EXPR: { glsl_val drop; eval_ex(r, s->init, &drop); return; }
        case STK_IF: {
            glsl_val c; eval_ex(r, s->cond, &c);
            if(vtruthy(&c)) exec_st(r, s->s1);
            else if(s->s2) exec_st(r, s->s2);
            return;
        }
        case STK_WHILE: {
            int guard = 0;
            while(!r->returned && !r->discarded && !r->broke && !r->continued && guard++ < 100000) {
                glsl_val c; eval_ex(r, s->cond, &c);
                if(!vtruthy(&c)) break;
                exec_st(r, s->s1);
                if(r->broke) { r->broke = 0; break; }
                if(r->continued) r->continued = 0;
            }
            r->broke = r->continued = 0;
            return;
        }
        case STK_FOR: {
            int save = r->nlocals;
            /* The init statement may be a declaration block (`for(int i=0;..)`).
             * Execute its children DIRECTLY (not via exec_block, which would pop
             * the loop variable) so `i` lives in the for-statement's own scope,
             * popped only when the whole loop finishes. */
            if(s->pre != NULL) {
                if(s->pre->k == STK_BLOCK) {
                    for(int i=0;i<s->pre->nbody && !r->returned && !r->discarded && !r->broke && !r->continued;++i)
                        exec_st(r, s->pre->body[i]);
                } else exec_st(r, s->pre);
            }
            int guard = 0;
            while(!r->returned && !r->discarded && !r->broke && !r->continued && guard++ < 100000) {
                if(s->cond) { glsl_val c; eval_ex(r, s->cond, &c); if(!vtruthy(&c)) break; }
                exec_st(r, s->s1);
                if(r->broke) { r->broke = 0; break; }
                if(r->continued) r->continued = 0;   /* continue still runs the update */
                if(s->upd) { glsl_val drop; eval_ex(r, s->upd, &drop); }
            }
            r->broke = r->continued = 0;
            r->nlocals = save;
            return;
        }
        case STK_RETURN:
            if(s->init) eval_ex(r, s->init, &r->retval);
            r->returned = 1;
            return;
        case STK_BREAK: r->broke = 1; return;
        case STK_CONTINUE: r->continued = 1; return;
        case STK_DISCARD: r->discarded = 1; return;
        default: return;
    }
}

/* ------------------------------------------------------------------ */
/* Bytecode VM                                                         */
/* ------------------------------------------------------------------ */
/* The AST interpreter pays per expression node: recursive eval_ex dispatch,
 * name-keyed local lookup and 92-byte value plumbing. The map post passes
 * execute ~1500 nodes per fragment x ~1M fragments, so the whole evaluation
 * chain is compiled ONCE into a flat stack-machine program: locals become
 * fixed slots, control flow becomes jumps, and the run loop is a single
 * switch without recursion. The AST stays as the semantic reference and as
 * the fallback for anything the compiler declines (bc == NULL). */

/* BC opcode enum / bc_insn / glsl_bc / BC_MAXSLOTS / BC_MAXSTACK live in
 * js_glsl_bc.h (shared with the JIT fallback path). */

typedef struct {
    glsl_shader* sh;
    bc_insn* code; int ncode, ccap;
    glsl_val* consts; int nconsts, kcap;
    int fail;
    int nextslot;
    struct { const char* name; int slot; } sym[BC_MAXSLOTS]; int nsym;
    int scope[64]; int nscope;
    int loopbrk[32][128]; int nbrk[32];
    int loopcont[32][128]; int ncont[32];
    int nloop;
    int sp, spmax;
    int* entry; int* flo; int* fhi; int* poff;
    int* pslots; int npslots, pscap;
    const char** slotname;
    int main;
} bcc_t;

static int bc_emit(bcc_t* c, int op, int a, int b, float f, const char* name) {
    if(c->fail) return -1;
    if(c->ncode == c->ccap) {
        int nc = c->ccap ? c->ccap * 2 : 256;
        bc_insn* p = (bc_insn*)realloc(c->code, (size_t)nc * sizeof(bc_insn));
        if(p == NULL) { c->fail = 1; return -1; }
        c->code = p; c->ccap = nc;
    }
    int at = c->ncode++;
    c->code[at].op = op; c->code[at].a = a; c->code[at].b = b;
    c->code[at].f = f; c->code[at].name = name;
    return at;
}
static void bc_push(bcc_t* c, int n) { c->sp += n; if(c->sp > c->spmax) c->spmax = c->sp; }
static void bc_popn(bcc_t* c, int n) { c->sp -= n; if(c->sp < 0) c->sp = 0; }
static int bc_const(bcc_t* c, glsl_val v) {
    if(c->fail) return 0;
    if(c->nconsts == c->kcap) {
        int nc = c->kcap ? c->kcap * 2 : 32;
        glsl_val* p = (glsl_val*)realloc(c->consts, (size_t)nc * sizeof(glsl_val));
        if(p == NULL) { c->fail = 1; return 0; }
        c->consts = p; c->kcap = nc;
    }
    c->consts[c->nconsts] = v;
    return c->nconsts++;
}
static int bc_lookup(bcc_t* c, const char* nm) {
    for(int i = c->nsym - 1; i >= 0; --i)
        if(c->sym[i].name == nm) return c->sym[i].slot;
    return -1;
}
static int bc_decl(bcc_t* c, const char* nm) {
    if(c->fail) return -1;
    if(c->nsym >= BC_MAXSLOTS || c->nextslot >= BC_MAXSLOTS) { c->fail = 1; return -1; }
    int sl = c->nextslot++;
    c->sym[c->nsym].name = nm; c->sym[c->nsym].slot = sl; c->nsym++;
    c->slotname[sl] = nm;
    return sl;
}
static int bc_isuniform(glsl_shader* sh, const char* nm) {
    for(int i = 0; i < sh->niface; ++i)
        if(sh->iface[i].kind == GLSL_VAR_UNIFORM && sh->iface[i].name == nm) return 1;
    return 0;
}
static void bc_loadname(bcc_t* c, const char* nm) {
    int sl = bc_lookup(c, nm);
    if(sl >= 0) bc_emit(c, BC_LOADL, sl, 0, 0, NULL);
    else if(bc_isuniform(c->sh, nm)) bc_emit(c, BC_LOADU, 0, 0, 0, nm);
    else bc_emit(c, BC_LOADX, 0, 0, 0, nm);
    bc_push(c, 1);
}
static void bc_storename(bcc_t* c, const char* nm) {
    int sl = bc_lookup(c, nm);
    if(sl >= 0) bc_emit(c, BC_STOREL, sl, 0, 0, NULL);
    else bc_emit(c, BC_STOREX, 0, 0, 0, nm);
}
/* Compile-time scalar constant fold (kills the per-fragment recomputation of
 * macro constants like (1.0/vec2(...)) and literal arithmetic). */
static int bc_numval(glsl_ex* e, float* out) {
    if(e == NULL) return 0;
    if(e->k == EXK_NUM) { *out = (float)e->num; return 1; }
    if(e->k == EXK_BOOL) { *out = e->bval ? 1.0f : 0.0f; return 1; }
    if(e->k == EXK_UN && e->op == UN_NEG) {
        float x; if(bc_numval(e->a, &x)) { *out = -x; return 1; }
        return 0;
    }
    if(e->k == EXK_BIN) {
        float x, y;
        if(!bc_numval(e->a, &x) || !bc_numval(e->b, &y)) return 0;
        switch(e->op) {
            case OP_ADD: *out = x + y; return 1;
            case OP_SUB: *out = x - y; return 1;
            case OP_MUL: *out = x * y; return 1;
            case OP_DIV: *out = (y != 0) ? x / y : (x != 0 ? (x > 0 ? INFINITY : -INFINITY) : 0.0f); return 1;
            case OP_EQ: *out = (x == y) ? 1.0f : 0.0f; return 1;
            case OP_NE: *out = (x != y) ? 1.0f : 0.0f; return 1;
            case OP_LT: *out = (x < y) ? 1.0f : 0.0f; return 1;
            case OP_GT: *out = (x > y) ? 1.0f : 0.0f; return 1;
            case OP_LE: *out = (x <= y) ? 1.0f : 0.0f; return 1;
            case OP_GE: *out = (x >= y) ? 1.0f : 0.0f; return 1;
            default: return 0;
        }
    }
    return 0;
}
static int bc_swizpack(glsl_ex* e) {
    int pack = 0;
    for(int i = 0; i < e->ncomp && i < 4; ++i) pack |= (e->swiz[i] & 3) << (2 * i);
    return pack | (e->ncomp << 8);
}
/* Resolve a constant-index array element name; returns interned name or NULL
 * when the index is dynamic. */
static const char* bc_elemname(bcc_t* c, glsl_ex* idx) {
    if(idx == NULL || idx->a == NULL || idx->a->k != EXK_VAR) return NULL;
    float ix;
    if(!bc_numval(idx->b, &ix)) return NULL;
    char nm[80];
    snprintf(nm, sizeof(nm), "%s[%d]", idx->a->name ? idx->a->name : "", (int)ix);
    return glsl_intern(c->sh, nm);
}

static void bc_ex(bcc_t* c, glsl_ex* e);
static void bc_st(bcc_t* c, glsl_st* s);

static void bc_loadtarget(bcc_t* c, glsl_ex* t) {
    if(t == NULL) { c->fail = 1; return; }
    if(t->k == EXK_VAR) { bc_loadname(c, t->name ? t->name : ""); return; }
    if(t->k == EXK_INDEX) {
        const char* nm = bc_elemname(c, t);
        if(nm != NULL) { bc_loadname(c, nm); return; }
        if(t->a != NULL && t->a->k == EXK_VAR) {
            bc_ex(c, t->b);
            bc_emit(c, BC_IDXD, 0, 0, 0, t->a->name ? t->a->name : "");
            return;   /* pops idx, pushes value: net 0 */
        }
        c->fail = 1; return;
    }
    if(t->k == EXK_SWIZ && t->a != NULL) {
        bc_ex(c, t->a);
        bc_emit(c, BC_SWIZ, t->ncomp, bc_swizpack(t), 0, NULL);
        return;
    }
    c->fail = 1;
}
static void bc_storetarget(bcc_t* c, glsl_ex* t) {
    if(t == NULL) { c->fail = 1; return; }
    if(t->k == EXK_VAR) { bc_storename(c, t->name ? t->name : ""); return; }
    if(t->k == EXK_INDEX) {
        const char* nm = bc_elemname(c, t);
        if(nm != NULL) { bc_storename(c, nm); return; }
        if(t->a != NULL && t->a->k == EXK_VAR) {
            /* dynamic index store: expects [idx, value]; pops idx, keeps value */
            bc_emit(c, BC_IDXS, 0, 0, 0, t->a->name ? t->a->name : "");
            bc_popn(c, 1);
            return;
        }
        c->fail = 1; return;
    }
    if(t->k == EXK_SWIZ && t->a != NULL) {
        const char* nm = NULL;
        if(t->a->k == EXK_VAR) nm = t->a->name ? t->a->name : "";
        else if(t->a->k == EXK_INDEX) nm = bc_elemname(c, t->a);
        if(nm != NULL) {
            int pack = bc_swizpack(t);
            int sl = bc_lookup(c, nm);
            if(sl >= 0) bc_emit(c, BC_SWSTL, sl, pack, 0, NULL);
            else bc_emit(c, BC_SWSTX, 0, pack, 0, nm);
            return;
        }
    }
    c->fail = 1;
}

static void bc_ex(bcc_t* c, glsl_ex* e) {
    if(c->fail) return;
    if(e == NULL) { bc_emit(c, BC_PUSHZ, 1, 0, 0, NULL); bc_push(c, 1); return; }
    float fv;
    if(bc_numval(e, &fv)) { bc_emit(c, BC_PUSHC, 0, 0, fv, NULL); bc_push(c, 1); return; }
    switch(e->k) {
        case EXK_VAR: bc_loadname(c, e->name ? e->name : ""); return;
        case EXK_INDEX: {
            const char* nm = bc_elemname(c, e);
            if(nm != NULL) { bc_loadname(c, nm); return; }
            if(e->a != NULL && e->a->k == EXK_VAR) {
                bc_ex(c, e->b);
                bc_emit(c, BC_IDXD, 0, 0, 0, e->a->name ? e->a->name : "");
                return;
            }
            c->fail = 1; return;
        }
        case EXK_SWIZ: {
            bc_ex(c, e->a);
            bc_emit(c, BC_SWIZ, e->ncomp, bc_swizpack(e), 0, NULL);
            return;
        }
        case EXK_UN: {
            bc_ex(c, e->a);
            bc_emit(c, BC_UN, e->op, 0, 0, NULL);
            return;
        }
        case EXK_BIN: {
            if(e->op == OP_LAND || e->op == OP_LOR) {
                /* short-circuit: a; JZ/JNZ short; b; TOB; JMP end; short: 0/1 */
                bc_ex(c, e->a);
                int jshort = bc_emit(c, e->op == OP_LAND ? BC_JZ : BC_JNZ, -1, 0, 0, NULL);
                bc_popn(c, 1);
                bc_ex(c, e->b);
                bc_emit(c, BC_TOB, 0, 0, 0, NULL);
                int jend = bc_emit(c, BC_JMP, -1, 0, 0, NULL);
                if(jshort >= 0) c->code[jshort].a = c->ncode;
                bc_emit(c, BC_PUSHC, 0, 0, e->op == OP_LAND ? 0.0f : 1.0f, NULL);
                bc_push(c, 1);
                if(jend >= 0) c->code[jend].a = c->ncode;
                return;
            }
            bc_ex(c, e->a);
            bc_ex(c, e->b);
            bc_emit(c, BC_BIN, e->op, 0, 0, NULL);
            bc_popn(c, 1);
            return;
        }
        case EXK_TERN: {
            bc_ex(c, e->a);
            int jz = bc_emit(c, BC_JZ, -1, 0, 0, NULL);
            bc_popn(c, 1);
            bc_ex(c, e->b);
            int je = bc_emit(c, BC_JMP, -1, 0, 0, NULL);
            if(jz >= 0) c->code[jz].a = c->ncode;
            bc_ex(c, e->c);
            if(je >= 0) c->code[je].a = c->ncode;
            return;
        }
        case EXK_ASSIGN: {
            /* dynamic-index simple assign: evaluate idx BEFORE rhs so the
             * store sees [idx, value] (compound forms fall back to the AST) */
            if(e->op == OP_ASSIGN && e->a != NULL && e->a->k == EXK_INDEX &&
               bc_elemname(c, e->a) == NULL && e->a->a != NULL && e->a->a->k == EXK_VAR) {
                bc_ex(c, e->a->b);
                bc_ex(c, e->b);
                bc_emit(c, BC_IDXS, 0, 0, 0, e->a->a->name ? e->a->a->name : "");
                bc_popn(c, 1);
                return;
            }
            bc_ex(c, e->b);
            if(e->op != OP_ASSIGN) {
                if(e->a != NULL && e->a->k == EXK_INDEX && bc_elemname(c, e->a) == NULL) {
                    c->fail = 1; return;   /* compound dynamic-index: AST only */
                }
                bc_loadtarget(c, e->a);
                int ao = (e->op==OP_ADD_A)?OP_ADD:(e->op==OP_SUB_A)?OP_SUB:(e->op==OP_MUL_A)?OP_MUL:OP_DIV;
                /* stack is [rhs, cur]; the op must read cur OP rhs */
                bc_emit(c, BC_SWAP, 0, 0, 0, NULL);
                bc_emit(c, BC_BIN, ao, 0, 0, NULL);
                bc_popn(c, 1);
            }
            bc_storetarget(c, e->a);
            return;   /* assigned value stays on the stack */
        }
        case EXK_CTOR: {
            /* constant vector ctor fold (macro constants) */
            if(e->mat == 0 && e->nargs >= 1 && e->nargs <= 4) {
                float vv[4]; int allc = 1;
                for(int i = 0; i < e->nargs; ++i)
                    if(!bc_numval(e->args[i], &vv[i])) { allc = 0; break; }
                if(allc) {
                    glsl_val v = vzero(e->ncomp);
                    if(e->nargs == 1) { for(int i = 0; i < e->ncomp; ++i) v.c[i] = vv[0]; }
                    else { int fill = 0; for(int i = 0; i < e->nargs && fill < e->ncomp; ++i) v.c[fill++] = vv[i]; }
                    bc_emit(c, BC_PUSHV, bc_const(c, v), 0, 0, NULL);
                    bc_push(c, 1);
                    return;
                }
            }
            for(int i = 0; i < e->nargs; ++i) bc_ex(c, e->args[i]);
            bc_emit(c, BC_CTOR, e->ncomp, (e->mat << 8) | e->nargs, 0, NULL);
            bc_popn(c, e->nargs - 1);
            return;
        }
        case EXK_CALL: {
            int fi = -1;
            for(int i = 0; i < c->sh->nfuncs; ++i)
                if(c->sh->funcs[i].name == e->name) { fi = i; break; }
            if(fi >= 0) {
                glsl_func* f = &c->sh->funcs[fi];
                int pushed = 0;
                for(int i = 0; i < f->nparams; ++i) {
                    glsl_ex* arg = (i < e->nargs) ? e->args[i] : NULL;
                    int arr = f->params[i].arr;
                    if(arr > 0) {
                        /* array argument: load each caller element "name[k]" */
                        const char* base = (arg && arg->k == EXK_VAR && arg->name) ? arg->name : "";
                        for(int k = 0; k < arr; ++k) {
                            char nm[80];
                            snprintf(nm, sizeof(nm), "%s[%d]", base, k);
                            bc_loadname(c, glsl_intern(c->sh, nm));
                        }
                        pushed += arr;
                    } else {
                        if(arg) bc_ex(c, arg);
                        else { bc_emit(c, BC_PUSHZ, 1, 0, 0, NULL); bc_push(c, 1); }
                        pushed++;
                    }
                }
                bc_emit(c, BC_CALL, fi, pushed, 0, NULL);
                bc_popn(c, pushed - 1);
                return;
            }
            int na = e->nargs < 4 ? e->nargs : 4;
            for(int i = 0; i < na; ++i) bc_ex(c, e->args[i]);
            bc_emit(c, BC_BLT, e->bid, na, 0, NULL);
            bc_popn(c, na - 1);
            return;
        }
        default: c->fail = 1; return;
    }
}

static void bc_block(bcc_t* c, glsl_st* blk) {
    if(blk == NULL || c->fail) return;
    if(!blk->nopop) {
        if(c->nscope >= 64) { c->fail = 1; return; }
        c->scope[c->nscope++] = c->nsym;
    }
    for(int i = 0; i < blk->nbody && !c->fail; ++i) bc_st(c, blk->body[i]);
    if(!blk->nopop) c->nsym = c->scope[--c->nscope];
}

static void bc_st(bcc_t* c, glsl_st* s) {
    if(c->fail || s == NULL) return;
    switch(s->k) {
        case STK_BLOCK: bc_block(c, s); return;
        case STK_DECL: {
            /* AST set_local updates an existing same-name local instead of
             * shadowing; reuse the slot (globals are pre-declared so user
             * functions and the globals initializer code agree on it). */
            const char* dn = s->name ? s->name : "";
            int sl = bc_lookup(c, dn);
            if(sl < 0) sl = bc_decl(c, dn);
            if(c->fail) return;
            if(s->init) bc_ex(c, s->init);
            else if(s->mat >= 2) {
                bc_emit(c, BC_PUSHV, bc_const(c, videntity(s->mat)), 0, 0, NULL);
                bc_push(c, 1);
            } else {
                bc_emit(c, BC_PUSHZ, s->type ? s->type : 1, 0, 0, NULL);
                bc_push(c, 1);
            }
            bc_emit(c, BC_STOREL, sl, 0, 0, NULL);
            bc_emit(c, BC_POP, 0, 0, 0, NULL);
            bc_popn(c, 1);
            return;
        }
        case STK_EXPR: {
            bc_ex(c, s->init);
            bc_emit(c, BC_POP, 0, 0, 0, NULL);
            bc_popn(c, 1);
            return;
        }
        case STK_IF: {
            bc_ex(c, s->cond);
            int jz = bc_emit(c, BC_JZ, -1, 0, 0, NULL);
            bc_popn(c, 1);
            bc_st(c, s->s1);
            if(s->s2) {
                int je = bc_emit(c, BC_JMP, -1, 0, 0, NULL);
                if(jz >= 0) c->code[jz].a = c->ncode;
                bc_st(c, s->s2);
                if(je >= 0) c->code[je].a = c->ncode;
            } else if(jz >= 0) c->code[jz].a = c->ncode;
            return;
        }
        case STK_WHILE: case STK_FOR: {
            if(c->nloop >= 32) { c->fail = 1; return; }
            int lp = c->nloop++;
            c->nbrk[lp] = 0; c->ncont[lp] = 0;
            int scoped = 0;
            if(s->k == STK_FOR) {
                if(c->nscope >= 64) { c->fail = 1; c->nloop--; return; }
                c->scope[c->nscope++] = c->nsym; scoped = 1;
                if(s->pre != NULL) {
                    if(s->pre->k == STK_BLOCK) {
                        for(int i = 0; i < s->pre->nbody && !c->fail; ++i) bc_st(c, s->pre->body[i]);
                    } else bc_st(c, s->pre);
                }
            }
            int cond = c->ncode;
            int jz = -1;
            if(s->cond) {
                bc_ex(c, s->cond);
                jz = bc_emit(c, BC_JZ, -1, 0, 0, NULL);
                bc_popn(c, 1);
            }
            bc_st(c, s->s1);
            int cont = c->ncode;
            if(s->k == STK_FOR && s->upd) {
                bc_ex(c, s->upd);
                bc_emit(c, BC_POP, 0, 0, 0, NULL);
                bc_popn(c, 1);
            }
            bc_emit(c, BC_JMP, cond, 0, 0, NULL);
            int end = c->ncode;
            if(jz >= 0) c->code[jz].a = end;
            for(int i = 0; i < c->nbrk[lp]; ++i) c->code[c->loopbrk[lp][i]].a = end;
            for(int i = 0; i < c->ncont[lp]; ++i) c->code[c->loopcont[lp][i]].a = cont;
            c->nloop--;
            if(scoped) c->nsym = c->scope[--c->nscope];
            return;
        }
        case STK_RETURN: {
            if(s->init) bc_ex(c, s->init);
            else { bc_emit(c, BC_PUSHZ, 1, 0, 0, NULL); bc_push(c, 1); }
            bc_emit(c, BC_RET, 0, 0, 0, NULL);
            bc_popn(c, 1);
            return;
        }
        case STK_DISCARD: bc_emit(c, BC_DISCARD, 0, 0, 0, NULL); return;
        case STK_BREAK: {
            if(c->nloop == 0 || c->nbrk[c->nloop-1] >= 128) { c->fail = 1; return; }
            int at = bc_emit(c, BC_JMP, -1, 0, 0, NULL);
            if(at >= 0) c->loopbrk[c->nloop-1][c->nbrk[c->nloop-1]++] = at;
            return;
        }
        case STK_CONTINUE: {
            if(c->nloop == 0 || c->ncont[c->nloop-1] >= 128) { c->fail = 1; return; }
            int at = bc_emit(c, BC_JMP, -1, 0, 0, NULL);
            if(at >= 0) c->loopcont[c->nloop-1][c->ncont[c->nloop-1]++] = at;
            return;
        }
        default: c->fail = 1; return;
    }
}

static void bc_globalsyms(bcc_t* c, glsl_st* blk) {
    if(blk == NULL || c->fail) return;
    for(int i = 0; i < blk->nbody && !c->fail; ++i) {
        glsl_st* s = blk->body[i];
        if(s->k == STK_DECL) bc_decl(c, s->name ? s->name : "");
        else if(s->k == STK_BLOCK) bc_globalsyms(c, s);
        else { c->fail = 1; return; }
    }
}
static void bc_func(bcc_t* c, glsl_func* f, int fi) {
    int base = c->nextslot;
    int sv = c->nsym;
    c->flo[fi] = base;
    c->poff[fi] = c->npslots;
    for(int i = 0; i < f->nparams && !c->fail; ++i) {
        int arr = f->params[i].arr;
        if(arr > 0) {
            for(int k = 0; k < arr; ++k) {
                int sl = bc_decl(c, f->params[i].elem[k]);
                if(c->npslots == c->pscap) {
                    int nc = c->pscap ? c->pscap * 2 : 64;
                    int* p = (int*)realloc(c->pslots, (size_t)nc * sizeof(int));
                    if(p == NULL) { c->fail = 1; return; }
                    c->pslots = p; c->pscap = nc;
                }
                if(!c->fail) c->pslots[c->npslots++] = sl;
            }
        } else {
            int sl = bc_decl(c, f->params[i].name);
            if(c->npslots == c->pscap) {
                int nc = c->pscap ? c->pscap * 2 : 64;
                int* p = (int*)realloc(c->pslots, (size_t)nc * sizeof(int));
                if(p == NULL) { c->fail = 1; return; }
                c->pslots = p; c->pscap = nc;
            }
            if(!c->fail) c->pslots[c->npslots++] = sl;
        }
    }
    c->entry[fi] = c->ncode;
    bc_block(c, f->body);
    /* fallthrough end: zero result (void functions' value is dropped) */
    bc_emit(c, BC_PUSHZ, 1, 0, 0, NULL);
    bc_emit(c, BC_RET, 0, 0, 0, NULL);
    c->fhi[fi] = c->nextslot;
    c->nsym = sv;
}
static void bc_free(void* p) {
    glsl_bc* b = (glsl_bc*)p;
    if(b == NULL) return;
    free(b->code); free(b->consts); free(b->entry);
    free(b->flo); free(b->fhi); free(b->poff); free(b->pslots);
    free(b->slotname); free(b);
}
static void* bc_compile(glsl_shader* sh) {
    bcc_t c; memset(&c, 0, sizeof(c));
    c.sh = sh;
    int nfn = sh->nfuncs + 1;
    c.entry = (int*)xz((size_t)nfn * sizeof(int));
    c.flo = (int*)xz((size_t)nfn * sizeof(int));
    c.fhi = (int*)xz((size_t)nfn * sizeof(int));
    c.poff = (int*)xz((size_t)nfn * sizeof(int));
    c.slotname = (const char**)xz(BC_MAXSLOTS * sizeof(char*));
    if(c.entry == NULL || c.flo == NULL || c.fhi == NULL || c.poff == NULL || c.slotname == NULL)
        c.fail = 1;
    /* globals occupy the bottom slots, visible to every function */
    bc_globalsyms(&c, sh->globals);
    int ng = c.nextslot;
    for(int i = 0; i < sh->nfuncs && !c.fail; ++i) bc_func(&c, &sh->funcs[i], i);
    c.main = sh->nfuncs;
    c.entry[c.main] = c.ncode;
    c.flo[c.main] = c.nextslot;   /* main's own locals start after the functions */
    bc_block(&c, sh->globals);
    bc_block(&c, sh->main_body);
    bc_emit(&c, BC_HALT, 0, 0, 0, NULL);
    c.fhi[c.main] = c.nextslot;
    if(c.fail || c.spmax > BC_MAXSTACK - 64) {
        free(c.code); free(c.consts); free(c.entry); free(c.flo); free(c.fhi);
        free(c.poff); free(c.pslots); free(c.slotname);
        return NULL;
    }
    glsl_bc* b = (glsl_bc*)xz(sizeof(glsl_bc));
    if(b == NULL) {
        free(c.code); free(c.consts); free(c.entry); free(c.flo); free(c.fhi);
        free(c.poff); free(c.pslots); free(c.slotname);
        return NULL;
    }
    b->code = c.code; b->ncode = c.ncode;
    b->consts = c.consts; b->nconsts = c.nconsts;
    b->entry = c.entry; b->flo = c.flo; b->fhi = c.fhi;
    b->poff = c.poff; b->pslots = c.pslots;
    b->slotname = c.slotname;
    b->nlocals = c.nextslot; b->nglobals = ng;
    b->main = c.main; b->stackmax = c.spmax + 64;
    return b;
}

/* Constructor on already-evaluated args (mirrors do_ctor; out must NOT alias
 * the args - the VM computes into a temporary). */
static void bc_ctor_vals(int target, int mat, glsl_val* A, int na, glsl_val* out) {
    if(mat >= 2 && mat <= 4) {
        int dim = mat;
        *out = vzero(dim);
        out->mat = dim;
        for(int i = 0; i < dim * dim; ++i) out->m[i] = 0.0f;   /* vzero skips m[] */
        if(na == 0) { for(int i = 0; i < dim; ++i) out->m[i * dim + i] = 1.0f; return; }
        if(na == 1) {
            glsl_val* a = &A[0];
            if(a->mat >= 2) {
                int src = a->mat, cp = dim < src ? dim : src;
                for(int col = 0; col < cp; ++col)
                    for(int row = 0; row < cp; ++row)
                        out->m[col * dim + row] = a->m[col * src + row];
                return;
            }
            if(a->n == 1) { for(int i = 0; i < dim; ++i) out->m[i * dim + i] = a->c[0]; return; }
            for(int i = 0; i < dim * dim && i < a->n; ++i) out->m[i] = a->c[i];
            return;
        }
        int fill = 0;
        for(int i = 0; i < na && fill < dim * dim; ++i) {
            glsl_val* a = &A[i];
            if(a->mat >= 2) {
                for(int j = 0; j < a->mat * a->mat && fill < dim * dim; ++j) out->m[fill++] = a->m[j];
            } else {
                for(int j = 0; j < a->n && fill < dim * dim; ++j) out->m[fill++] = a->c[j];
            }
        }
        return;
    }
    *out = vzero(target);
    if(na == 1) {
        if(A[0].n == 1) { for(int i = 0; i < target; ++i) out->c[i] = A[0].c[0]; return; }
        for(int i = 0; i < target && i < A[0].n; ++i) out->c[i] = A[0].c[i];
        return;
    }
    int fill = 0;
    for(int i = 0; i < na && fill < target; ++i)
        for(int j = 0; j < A[i].n && fill < target; ++j) out->c[fill++] = A[i].c[j];
}

/* The run loop: one flat switch, no recursion, no name lookups on the hot
 * path (locals are fixed slots; only dynamic array indexing scans names).
 *
 * Each opcode body is a single-instruction helper below. bc_run inlines them
 * back into one flat switch (always_inline), keeping sp/pc in registers exactly
 * like the pre-refactor loop; glsl_bc_fallback dispatches the SAME helpers for
 * the JIT's non-native instructions, so both engines share one semantic source.
 * Helper contract: return the next pc (>= 0), -1 = halt (run result 1),
 * -2 = discard (run result 0). sp is updated through the pointer; the value
 * stack / locals / call stack live in r->bc_st. */
#define BC_OP static inline __attribute__((always_inline))

BC_OP int bc_op_pushc(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    if(*sp >= BC_MAXSTACK) return -1;
    st->vs[*sp] = vzero(1); st->vs[*sp].c[0] = in->f; (*sp)++; return pc + 1;
}
BC_OP int bc_op_pushv(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    if(*sp >= BC_MAXSTACK) return -1;
    st->vs[*sp] = b->consts[in->a]; (*sp)++; return pc + 1;
}
BC_OP int bc_op_pushz(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    if(*sp >= BC_MAXSTACK) return -1;
    st->vs[*sp] = vzero(in->a); (*sp)++; return pc + 1;
}
BC_OP int bc_op_loadl(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    if(*sp >= BC_MAXSTACK) return -1;
    st->vs[*sp] = st->locals[in->a]; (*sp)++; return pc + 1;
}
BC_OP int bc_op_storel(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    st->locals[in->a] = st->vs[*sp-1]; return pc + 1;
}
BC_OP int bc_op_loadx(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    if(*sp >= BC_MAXSTACK) return -1;
    glsl_val v = vzero(1);
    if(r->getv && r->getv(r->ud, in->name, &v)) st->vs[*sp] = v;
    else if(strchr(in->name, '[') != NULL) st->vs[*sp] = elem_read(r, in->name);
    else st->vs[*sp] = vzero(4);
    (*sp)++; return pc + 1;
}
BC_OP int bc_op_loadu(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    if(*sp >= BC_MAXSTACK) return -1;
    unsigned uh = ((unsigned long)(size_t)in->name >> 4) & 31u;
    if(r->ucache[uh].gen == r->ugen && r->ucache[uh].name == in->name) {
        st->vs[*sp] = r->ucache[uh].v; (*sp)++; return pc + 1;
    }
    glsl_val v = vzero(1);
    if(r->getv && r->getv(r->ud, in->name, &v)) {
        r->ucache[uh].gen = r->ugen; r->ucache[uh].name = in->name; r->ucache[uh].v = v;
        st->vs[*sp] = v;
    } else if(strchr(in->name, '[') != NULL) {
        st->vs[*sp] = elem_read(r, in->name);
    } else st->vs[*sp] = vzero(4);
    (*sp)++; return pc + 1;
}
BC_OP int bc_op_storex(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    if(strchr(in->name, '[') != NULL) elem_write(r, in->name, &st->vs[*sp-1]);
    else if(r->setv) r->setv(r->ud, in->name, &st->vs[*sp-1]);
    return pc + 1;
}
BC_OP int bc_op_bin(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    /* result lands on the NEW top (sp-2 after the pop); do_binop
     * tolerates out aliasing operand a. The GLSL operator lives
     * in in->a (in->op is the BC_BIN opcode itself). */
    do_binop(in->a, &st->vs[*sp-2], &st->vs[*sp-1], &st->vs[*sp-2]);
    (*sp)--; return pc + 1;
}
BC_OP int bc_op_un(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    glsl_val* a = &st->vs[*sp-1];
    if(in->a == UN_NOT) { float t = vtruthy(a) ? 0.0f : 1.0f; *a = vzero(1); a->c[0] = t; }
    else if(in->a == UN_NEG) {
        if(a->mat >= 2) { for(int i = 0; i < a->mat * a->mat; ++i) a->m[i] = -a->m[i]; }
        else for(int i = 0; i < a->n; ++i) a->c[i] = -a->c[i];
    }
    return pc + 1;
}
BC_OP int bc_op_swiz(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    glsl_val base = st->vs[*sp-1];
    glsl_val o = vzero(in->a);
    for(int i = 0; i < in->a && i < 4; ++i) o.c[i] = comp(&base, (in->b >> (2 * i)) & 3);
    st->vs[*sp-1] = o; return pc + 1;
}
BC_OP int bc_op_ctor(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    int na = in->b & 255, mat = in->b >> 8;
    glsl_val tmp;
    bc_ctor_vals(in->a, mat, &st->vs[*sp-na], na, &tmp);
    st->vs[*sp-na] = tmp;
    *sp -= na - 1; return pc + 1;
}
BC_OP int bc_op_blt(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    int na = in->b;
    glsl_val tmp;
    builtin_vals(r, in->a, &st->vs[*sp-na], na, &tmp);
    st->vs[*sp-na] = tmp;
    *sp -= na - 1; return pc + 1;
}
BC_OP int bc_op_call(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    int fi = in->a, pushed = in->b;
    if(st->csp >= 32) {   /* recursion guard: zero result, like the AST */
        st->vs[*sp-pushed] = vzero(1);
        *sp -= pushed - 1; return pc + 1;
    }
    int at = *sp - pushed;
    int po = b->poff[fi];
    for(int j = 0; j < pushed; ++j) st->locals[b->pslots[po+j]] = st->vs[at+j];
    *sp = at;
    st->cs[st->csp].ret = pc + 1; st->cs[st->csp].lo = st->lo; st->cs[st->csp].hi = st->hi; st->csp++;
    st->lo = b->flo[fi]; st->hi = b->fhi[fi];
    r->bc_lo = st->lo; r->bc_hi = st->hi;
    return b->entry[fi];
}
BC_OP int bc_op_ret(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st;
    (void)b; (void)pc;
    if(st->csp == 0) return -1;   /* return from main() */
    st->csp--; st->lo = st->cs[st->csp].lo; st->hi = st->cs[st->csp].hi;
    r->bc_lo = st->lo; r->bc_hi = st->hi;
    return st->cs[st->csp].ret;
}
BC_OP int bc_op_jmp(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    (void)sp;
    if(in->a <= pc && --st->guard <= 0) return -1;
    return in->a;
}
BC_OP int bc_op_jz(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    int t = vtruthy(&st->vs[*sp-1]); (*sp)--;
    if(!t && in->a <= pc && --st->guard <= 0) return -1;
    return t ? pc + 1 : in->a;
}
BC_OP int bc_op_jnz(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    int t = vtruthy(&st->vs[*sp-1]); (*sp)--;
    if(t && in->a <= pc && --st->guard <= 0) return -1;
    return t ? in->a : pc + 1;
}
BC_OP int bc_op_pop(glsl_bc* b, run_t* r, int* sp, int pc) {
    (void)b; (void)r;
    (*sp)--; return pc + 1;
}
BC_OP int bc_op_dup(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st;
    (void)b;
    if(*sp >= BC_MAXSTACK) return -1;
    st->vs[*sp] = st->vs[*sp-1]; (*sp)++; return pc + 1;
}
BC_OP int bc_op_swap(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st;
    (void)b;
    glsl_val t = st->vs[*sp-1]; st->vs[*sp-1] = st->vs[*sp-2]; st->vs[*sp-2] = t;
    return pc + 1;
}
BC_OP int bc_op_tob(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st;
    (void)b;
    float t = vtruthy(&st->vs[*sp-1]) ? 1.0f : 0.0f;
    st->vs[*sp-1] = vzero(1); st->vs[*sp-1].c[0] = t; return pc + 1;
}
BC_OP int bc_op_halt(glsl_bc* b, run_t* r, int* sp, int pc) {
    (void)b; (void)r; (void)sp; (void)pc;
    return -1;
}
BC_OP int bc_op_discard(glsl_bc* b, run_t* r, int* sp, int pc) {
    (void)b; (void)r; (void)sp; (void)pc;
    return -2;
}
BC_OP int bc_op_swstl(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    int ncomp = in->b >> 8;
    glsl_val* cur = &st->locals[in->a];
    glsl_val* v = &st->vs[*sp-1];
    for(int i = 0; i < ncomp && i < 4; ++i) {
        int ci = (in->b >> (2 * i)) & 3;
        if(ci < 4) cur->c[ci] = comp(v, i);
    }
    if(cur->n < ncomp) cur->n = ncomp;
    return pc + 1;
}
BC_OP int bc_op_swstx(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    int ncomp = in->b >> 8;
    glsl_val cur = vzero(4);
    if(r->getv) r->getv(r->ud, in->name, &cur);
    glsl_val* v = &st->vs[*sp-1];
    for(int i = 0; i < ncomp && i < 4; ++i) {
        int ci = (in->b >> (2 * i)) & 3;
        if(ci < 4) cur.c[ci] = comp(v, i);
    }
    if(cur.n < ncomp) cur.n = ncomp;
    if(r->setv) r->setv(r->ud, in->name, &cur);
    return pc + 1;
}
BC_OP int bc_op_idxd(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    char nm[80];
    snprintf(nm, sizeof(nm), "%s[%d]", in->name, (int)comp(&st->vs[*sp-1], 0));
    const char* p = glsl_intern(r->sh, nm);
    int found = -1;
    for(int i = 0; i < b->nglobals; ++i) if(b->slotname[i] == p) { found = i; break; }
    if(found < 0) for(int i = st->lo; i < st->hi; ++i) if(b->slotname[i] == p) { found = i; break; }
    if(found >= 0) st->vs[*sp-1] = st->locals[found];
    else {
        glsl_val v = vzero(1);
        if(r->getv && r->getv(r->ud, p, &v)) st->vs[*sp-1] = v;
        else st->vs[*sp-1] = elem_read(r, p);
    }
    return pc + 1;
}
BC_OP int bc_op_idxs(glsl_bc* b, run_t* r, int* sp, int pc) {
    bc_state* st = r->bc_st; bc_insn* in = &b->code[pc];
    char nm[80];
    snprintf(nm, sizeof(nm), "%s[%d]", in->name, (int)comp(&st->vs[*sp-2], 0));
    const char* p = glsl_intern(r->sh, nm);
    int found = -1;
    for(int i = 0; i < b->nglobals; ++i) if(b->slotname[i] == p) { found = i; break; }
    if(found < 0) for(int i = st->lo; i < st->hi; ++i) if(b->slotname[i] == p) { found = i; break; }
    if(found >= 0) st->locals[found] = st->vs[*sp-1];
    else elem_write(r, p, &st->vs[*sp-1]);   /* vec/mat component; no-op if base unknown */
    (*sp)--;   /* pop the index, keep the assigned value */
    return pc + 1;
}

/* One dispatch shared by both engines: bc_run inlines it with sp/pc held in
 * registers; glsl_bc_fallback inlines it with the frame's memory sp/pc. */
static inline int bc_dispatch(glsl_bc* b, run_t* r, int* sp, int pc) {
    switch(b->code[pc].op) {
        case BC_PUSHC:   return bc_op_pushc(b, r, sp, pc);
        case BC_PUSHV:   return bc_op_pushv(b, r, sp, pc);
        case BC_PUSHZ:   return bc_op_pushz(b, r, sp, pc);
        case BC_LOADL:   return bc_op_loadl(b, r, sp, pc);
        case BC_STOREL:  return bc_op_storel(b, r, sp, pc);
        case BC_LOADX:   return bc_op_loadx(b, r, sp, pc);
        case BC_LOADU:   return bc_op_loadu(b, r, sp, pc);
        case BC_STOREX:  return bc_op_storex(b, r, sp, pc);
        case BC_BIN:     return bc_op_bin(b, r, sp, pc);
        case BC_UN:      return bc_op_un(b, r, sp, pc);
        case BC_SWIZ:    return bc_op_swiz(b, r, sp, pc);
        case BC_CTOR:    return bc_op_ctor(b, r, sp, pc);
        case BC_BLT:     return bc_op_blt(b, r, sp, pc);
        case BC_CALL:    return bc_op_call(b, r, sp, pc);
        case BC_RET:     return bc_op_ret(b, r, sp, pc);
        case BC_JMP:     return bc_op_jmp(b, r, sp, pc);
        case BC_JZ:      return bc_op_jz(b, r, sp, pc);
        case BC_JNZ:     return bc_op_jnz(b, r, sp, pc);
        case BC_POP:     return bc_op_pop(b, r, sp, pc);
        case BC_DUP:     return bc_op_dup(b, r, sp, pc);
        case BC_SWAP:    return bc_op_swap(b, r, sp, pc);
        case BC_TOB:     return bc_op_tob(b, r, sp, pc);
        case BC_HALT:    return bc_op_halt(b, r, sp, pc);
        case BC_DISCARD: return bc_op_discard(b, r, sp, pc);
        case BC_SWSTL:   return bc_op_swstl(b, r, sp, pc);
        case BC_SWSTX:   return bc_op_swstx(b, r, sp, pc);
        case BC_IDXD:    return bc_op_idxd(b, r, sp, pc);
        case BC_IDXS:    return bc_op_idxs(b, r, sp, pc);
        default:         return -1;
    }
}

static int bc_run(glsl_bc* b, run_t* r) {
    bc_state st;
    int sp = 0, pc = b->entry[b->main];
    st.lo = b->flo[b->main]; st.hi = b->fhi[b->main];
    st.csp = 0;
    st.guard = 2000000;   /* backward-jump budget (runaway loop guard) */
    r->bc_st = &st;
    r->bc_locals = st.locals; r->bc_slotname = b->slotname;
    r->bc_nglobals = b->nglobals; r->bc_lo = st.lo; r->bc_hi = st.hi;
    for(;;) {
        int np = bc_dispatch(b, r, &sp, pc);
        if(np < 0) { st.sp = sp; st.pc = pc; return np == -2 ? 0 : 1; }
        pc = np;
    }
}

/* JIT fallback: run exactly one instruction at `pc` on the shared frame.
 * Returns 0 = continue (st->pc holds the next pc), 1 = halt, 2 = discard. */
/* EWEB_GLSL_FBHIST=1: histogram of the instructions the JIT still routes
 * through the fallback (opcode x sub-id, plus operand shapes for BC_BIN),
 * dumped to stderr every 16M fallbacks. Diagnostic only. */
static int g_fbhist = -1;
static void fbhist_note(glsl_bc* b, run_t* r, int pc) {
    static unsigned long long tot = 0, h[28][64], bs[17][50];
    bc_insn* in = &b->code[pc];
    bc_state* st = r->bc_st;
    if(in->op < 0 || in->op >= 28) return;
    h[in->op][(unsigned)in->a & 63]++;
    if(in->op == BC_BIN && in->a >= 0 && in->a < 17 && st->sp >= 2) {
        glsl_val* x = &st->vs[st->sp-2]; glsl_val* y = &st->vs[st->sp-1];
        int xn = x->n < 0 ? 0 : x->n > 4 ? 4 : x->n, yn = y->n < 0 ? 0 : y->n > 4 ? 4 : y->n;
        bs[in->a][(xn * 5 + yn) * 2 + ((x->mat | y->mat) != 0)]++;
    }
    if((++tot & 0xFFFFFF) != 0) return;
    fprintf(stderr, "[fbhist] total=%llu\n", tot);
    for(int o = 0; o < 28; ++o) for(int a = 0; a < 64; ++a)
        if(h[o][a] * 200 >= tot) fprintf(stderr, "[fbhist] op=%d a=%d n=%llu (%.1f%%)\n", o, a, h[o][a], 100.0 * h[o][a] / tot);
    for(int a = 0; a < 17; ++a) for(int k = 0; k < 50; ++k)
        if(bs[a][k] * 200 >= tot) fprintf(stderr, "[fbhist] bin op=%d an=%d bn=%d mat=%d n=%llu (%.1f%%)\n",
                                          a, (k / 2) / 5, (k / 2) % 5, k & 1, bs[a][k], 100.0 * bs[a][k] / tot);
}

int glsl_bc_fallback(glsl_bc* b, run_t* r, int pc) {
    bc_state* st = r->bc_st;
    st->pc = pc;
    if(g_fbhist < 0) g_fbhist = getenv("EWEB_GLSL_FBHIST") != NULL;
    if(g_fbhist) fbhist_note(b, r, pc);
    int np = bc_dispatch(b, r, &st->sp, pc);
    if(np < 0) return np == -2 ? 2 : 1;
    st->pc = np;
    return 0;
}

/* JIT direct helpers (see js_glsl_bc.h). Each mirrors its bc_op_* body; the
 * only difference is that getv fills the destination slot in place instead of
 * a temporary that is then copied (the slot is dead until this push, and a
 * failed getv is overwritten below exactly like the temporary is dropped). */
/* Header + c[] only unless the value is a matrix: m[] is 64 of the 92 bytes
 * and is read exclusively when mat >= 2 (see vzero). */
static inline void val_copy(glsl_val* d, const glsl_val* s) {
    if(s->mat >= 2) { *d = *s; return; }
    d->n = s->n; d->mat = s->mat; d->samp = s->samp;
    d->c[0] = s->c[0]; d->c[1] = s->c[1]; d->c[2] = s->c[2]; d->c[3] = s->c[3];
}
void glsl_jit_loadx(run_t* r, const char* name, glsl_val* dst) {
    dst->n = 1; dst->mat = 0; dst->samp = 0;
    dst->c[0] = dst->c[1] = dst->c[2] = dst->c[3] = 0.0f;
    if(r->getv && r->getv(r->ud, name, dst)) return;
    if(strchr(name, '[') != NULL) *dst = elem_read(r, name);
    else { dst->n = 4; dst->mat = 0; dst->samp = 0; dst->c[0] = dst->c[1] = dst->c[2] = dst->c[3] = 0.0f; }
}
void glsl_jit_loadu(run_t* r, const char* name, glsl_val* dst) {
    unsigned uh = ((unsigned long)(size_t)name >> 4) & 31u;
    if(r->ucache[uh].gen == r->ugen && r->ucache[uh].name == name) {
        val_copy(dst, &r->ucache[uh].v);
        return;
    }
    dst->n = 1; dst->mat = 0; dst->samp = 0;
    dst->c[0] = dst->c[1] = dst->c[2] = dst->c[3] = 0.0f;
    if(r->getv && r->getv(r->ud, name, dst)) {
        r->ucache[uh].gen = r->ugen; r->ucache[uh].name = name; val_copy(&r->ucache[uh].v, dst);
        return;
    }
    if(strchr(name, '[') != NULL) *dst = elem_read(r, name);
    else { dst->n = 4; dst->mat = 0; dst->samp = 0; dst->c[0] = dst->c[1] = dst->c[2] = dst->c[3] = 0.0f; }
}
void glsl_jit_storex(run_t* r, const char* name, const glsl_val* src) {
    if(strchr(name, '[') != NULL) elem_write(r, name, src);
    else if(r->setv) r->setv(r->ud, name, src);
}
void glsl_jit_binop(int op, glsl_val* a, const glsl_val* b) {
    do_binop(op, a, b, a);
}

int glsl_run(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv) {
    return glsl_run_ex(s, ud, getv, setv, NULL);
}

int glsl_run_ex(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv,
                glsl_sample_fn sample) {
    return glsl_run_ex2(s, ud, getv, setv, sample, NULL);
}

int glsl_run_ex2(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv,
                 glsl_sample_fn sample, glsl_sample_fast_fn sample_fast) {
    return glsl_run_ex3(s, ud, getv, setv, sample, sample_fast, NULL);
}

/* Bytecode fast path (EWEB_GLSL_NOBC=1 forces the AST interpreter). */
static int g_nobc = -1;
/* Native JIT tier on top of BC (EWEB_GLSL_JIT=0 disables it for A/B). */
static int g_nojit = -1;
static void glsl_gates(void) {
    if(g_nobc < 0) g_nobc = getenv("EWEB_GLSL_NOBC") != NULL;
    if(g_nojit < 0) { const char* e = getenv("EWEB_GLSL_JIT"); g_nojit = (e != NULL && !strcmp(e, "0")); }
    if(g_fbhist < 0) g_fbhist = getenv("EWEB_GLSL_FBHIST") != NULL;
    if(g_elemdbg < 0) g_elemdbg = getenv("EWEB_ELEMDBG") != NULL;
}

void glsl_tctx_init(glsl_tctx* tc, unsigned id) {
    tc->gen = ((unsigned long long)id + 1u) << 48;
}

/* Only the bytecode engines are re-entrant: the AST interpreter caches into
 * its own nodes, and the two diagnostics keep static tables. Also resolves the
 * env gates, so concurrent runs find them already latched. */
int glsl_mt_safe(glsl_shader* s) {
    glsl_gates();
    return s != NULL && s->bc != NULL && !g_nobc && !g_fbhist && !g_elemdbg;
}

int glsl_run_ex3(glsl_shader* s, void* ud, glsl_getvar_fn getv, glsl_setvar_fn setv,
                 glsl_sample_fn sample, glsl_sample_fast_fn sample_fast, glsl_tctx* tc) {
    if(s == NULL || s->main_body == NULL) return 1;
    if(g_nobc < 0 || g_nojit < 0) glsl_gates();
    const int nobc = g_nobc, nojit = g_nojit;
    if(s->bc != NULL && !nobc) {
        run_t r;
        r.sh = s; r.ud = ud; r.getv = getv; r.setv = setv; r.sample = sample;
        r.sample_fast = sample_fast;
        /* The vector/matrix index fallback (elem_base) resolves bases through
         * find_local even on the BC path, so the run_t local table must start
         * empty - otherwise find_local scans locals[0..nlocals) with an
         * uninitialized nlocals and runs off the frame. nlocals=0 alone is
         * sufficient: find_local's name-keyed lcache tolerates stale entries
         * (a hit is re-validated against nlocals, a miss falls through), so no
         * per-fragment memset is needed. BC locals live in bc_run's frame. */
        r.nlocals = 0;
        /* ucache entries are stale frame bytes validated by generation, so a
         * generation must never repeat on one thread's stack: each context
         * counts in its own range (glsl_tctx_init). */
        { static unsigned long long g_bc_gen = 0; r.ugen = tc ? ++tc->gen : ++g_bc_gen; }
        if(s->jit != NULL && !nojit) return glsl_jit_run(s->jit, (glsl_bc*)s->bc, &r);
        return bc_run((glsl_bc*)s->bc, &r);
    }
    /* PERF: run_t embeds locals[96] (~15KB). Zeroing the whole struct per
     * fragment cost TBs of memset over a map frame. The locals table is
     * append-only (nlocals gates every read), so it needs no clearing; init
     * only the small header. This is the dominant rasterization speedup. */
    run_t r;
#ifdef GLSL_FORCE_MEMSET
    memset(&r, 0, sizeof(r));   /* A/B baseline: full per-fragment clear */
#endif
    r.sh = s; r.ud = ud; r.getv = getv; r.setv = setv; r.sample = sample;
    r.sample_fast = sample_fast;
    r.nlocals = 0; r.discarded = 0; r.returned = 0;
    r.broke = 0; r.continued = 0; r.depth = 0;
    r.bc_locals = NULL;   /* AST path: r->locals is authoritative */
    r.bc_st = NULL;
    { static unsigned long long g_uc_gen = 0; r.ugen = tc ? ++tc->gen : ++g_uc_gen; }
    memset(&r.retval, 0, sizeof(r.retval));
    memset(r.lcache, 0, sizeof(r.lcache));   /* name-keyed lookup cache */
    /* Seed global initializers first (nopop block): they sit at the bottom of
     * the local table, so main()'s scope pop and user-call param pops restore
     * to a level that keeps them alive for the whole run. */
    if(s->globals != NULL) exec_block(&r, s->globals);
    exec_block(&r, s->main_body);
    return r.discarded ? 0 : 1;
}
