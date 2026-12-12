/*
 * js_webgl.c - a software WebGL 1.0 (OpenGL ES 2.0) backend for the mario VM.
 *
 * See js_webgl.h for the contract and the honesty red line. Design:
 *   - One heap gl_ctx per WebGLRenderingContext; its var->value is the gl_ctx,
 *     torn down via on_destroy (it holds a ref'd canvas Element var) + free_func.
 *   - GLSL shading is delegated to js_glsl.c: the vertex shader runs once per
 *     vertex (producing gl_Position + interpolated varyings), the fragment
 *     shader once per covered pixel (producing gl_FragColor). Attribute /
 *     uniform / varying plumbing crosses the interpreter boundary through the
 *     name-based getv/setv callbacks, backed by small name->value tables here.
 *   - A CPU rasterizer covers POINTS / LINES / LINE_STRIP / LINE_LOOP /
 *     TRIANGLES / TRIANGLE_STRIP / TRIANGLE_FAN with barycentric interpolation.
 *   - The framebuffer (0xAARRGGBB) is flushed into the embedder canvas through
 *     the SAME set_pixel callback the 2D context uses, so canvas.toDataURL()
 *     reads back the genuinely rendered pixels with no canvas-bridge changes.
 *   - The reported GL identity is HONEST: masked VENDOR/RENDERER use the WebGL
 *     spec defaults, unmasked strings name the real software rasterizer.
 */

#ifdef __cplusplus
extern "C" {
#endif

#include "js_webgl.h"
#include "js_glsl.h"
#include "js_canvas.h"
#include "js_web.h"
#include "js_natives_priv.h"
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <limits.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/time.h>

/* Env debug gates, read once and cached: getenv() walks the whole environ
 * list, and the fragment/sample hot paths used to call it PER PIXEL / PER
 * TEXTURE SAMPLE (tens of millions of scans per fullscreen post pass).
 * The band rasterizer resolves every gate a fragment can reach on the
 * launching thread first (gl_mt_plan), so workers only ever read them. */
static int gl_dbg_on(void)    { static int v = -1; if(v < 0) v = getenv("EWEB_GLDBG") != NULL; return v; }
static int gl_nvdbg_on(void)  { static int v = -1; if(v < 0) v = getenv("EWEB_GLNVDBG") != NULL; return v; }
static int gl_perf_level(void) { static int v = -1; if(v < 0) { const char* e = getenv("EWEB_GLPERF"); v = e ? atoi(e) : 0; } return v; }
static int gl_perf_on(void)   { return gl_perf_level() >= 1; }
static int gl_texdbg_on(void) { static int v = -1; if(v < 0) v = getenv("EWEB_TEXDBG") != NULL; return v; }
static int gl_depth_on(void)  { static int v = -1; if(v < 0) v = getenv("EWEB_GLDEPTH") != NULL; return v; }

/* Monotonic "GL work" sequence: bumped by every draw / buffer upload / tex
 * upload / clear. The run-budget spin detector (EWebJs.cc jsOnVmStep) uses it
 * to tell a real render frame (sequence keeps advancing) from a pure-JS
 * busy-wait inside a rAF callback (sequence frozen), so the long WebGL run
 * budget protects the former but still cuts the latter at the live budget. */
static unsigned long g_gl_work_seq = 0;
unsigned long js_webgl_work_seq(void) { return g_gl_work_seq; }

/* EWEB_GLPERF counters: where the frame time goes (flush copy vs raster). */
static long long perf_now_us(void) {
    struct timeval tv; gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000000LL + tv.tv_usec;
}
static long long g_perf_flush_us = 0, g_perf_rast_us = 0, g_perf_vert_us = 0;
static long g_perf_flush_px = 0, g_perf_flush_n = 0, g_perf_draw_n = 0;
static long g_perf_px = 0;   /* EWEB_GLPERF=2: shaded pixels (all paths) */
static void gl_perf_report(void) {
    fprintf(stderr, "[glperf] draws=%ld flushes=%ld flush_px=%ld flush_ms=%lld rast_ms=%lld vert_ms=%lld\n",
            g_perf_draw_n, g_perf_flush_n, g_perf_flush_px,
            g_perf_flush_us / 1000, g_perf_rast_us / 1000, g_perf_vert_us / 1000);
}

/* ------------------------------------------------------------------ */
/* WebGL / OpenGL ES 2.0 enum values (numeric, exactly what scripts pass) */
/* ------------------------------------------------------------------ */
#define GL_DEPTH_BUFFER_BIT        0x00000100
#define GL_STENCIL_BUFFER_BIT      0x00000400
#define GL_COLOR_BUFFER_BIT        0x00004000

#define GL_POINTS                  0x0000
#define GL_LINES                   0x0001
#define GL_LINE_LOOP               0x0002
#define GL_LINE_STRIP              0x0003
#define GL_TRIANGLES               0x0004
#define GL_TRIANGLE_STRIP          0x0005
#define GL_TRIANGLE_FAN            0x0006

#define GL_ZERO                    0
#define GL_ONE                     1
#define GL_SRC_COLOR               0x0300
#define GL_ONE_MINUS_SRC_COLOR     0x0301
#define GL_SRC_ALPHA               0x0302
#define GL_ONE_MINUS_SRC_ALPHA     0x0303
#define GL_DST_ALPHA               0x0304
#define GL_ONE_MINUS_DST_ALPHA     0x0305
#define GL_DST_COLOR               0x0306
#define GL_ONE_MINUS_DST_COLOR     0x0307

#define GL_CULL_FACE               0x0400
#define GL_DEPTH_TEST              0x0B71
#define GL_BLEND                   0x0BE2
#define GL_SCISSOR_TEST            0x0C11
#define GL_DITHER                  0x0BD0

#define GL_FRONT                   0x0404
#define GL_BACK                    0x0405
#define GL_CW                      0x0900
#define GL_CCW                     0x0901

#define GL_NEVER                   0x0200
#define GL_LESS                    0x0201
#define GL_LEQUAL                  0x0203
#define GL_GREATER                 0x0204
#define GL_GEQUAL                  0x0206
#define GL_EQUAL                   0x0202
#define GL_NOTEQUAL                0x0205
#define GL_ALWAYS                  0x0207

#define GL_BYTE                    0x1400
#define GL_UNSIGNED_BYTE           0x1401
#define GL_SHORT                   0x1402
#define GL_UNSIGNED_SHORT          0x1403
#define GL_INT                     0x1404
#define GL_UNSIGNED_INT            0x1405
#define GL_FLOAT                   0x1406
#define GL_FIXED                   0x140C

#define GL_ARRAY_BUFFER            0x8892
#define GL_ELEMENT_ARRAY_BUFFER    0x8893
#define GL_STREAM_DRAW             0x88E0
#define GL_STATIC_DRAW             0x88E4
#define GL_DYNAMIC_DRAW            0x88E8

#define GL_FRAGMENT_SHADER         0x8B30
#define GL_VERTEX_SHADER           0x8B31
#define GL_COMPILE_STATUS          0x8B81
#define GL_LINK_STATUS             0x8B82
#define GL_VALIDATE_STATUS         0x8B83
#define GL_SHADER_TYPE             0x8B4F
#define GL_DELETE_STATUS           0x8B80
#define GL_INFO_LOG_LENGTH         0x8B84
#define GL_ACTIVE_UNIFORMS         0x8B86
#define GL_ACTIVE_UNIFORM_MAX_LENGTH 0x8B87
#define GL_ACTIVE_ATTRIBUTES       0x8B89
#define GL_ACTIVE_ATTRIBUTE_MAX_LENGTH 0x8B8A
#define GL_FLOAT_VEC2              0x8B50
#define GL_FLOAT_VEC3              0x8B51
#define GL_FLOAT_VEC4              0x8B52
#define GL_FLOAT_MAT2              0x8B5A
#define GL_FLOAT_MAT3              0x8B5B
#define GL_FLOAT_MAT4              0x8B5C
#define GL_SAMPLER_2D              0x8B5E

#define GL_VENDOR                  0x1F00
#define GL_RENDERER                0x1F01
#define GL_VERSION                 0x1F02
#define GL_SHADING_LANGUAGE_VERSION 0x8B8C
#define GL_MAX_TEXTURE_SIZE        0x0D33
#define GL_MAX_RENDERBUFFER_SIZE   0x84E8
#define GL_MAX_VERTEX_ATTRIBS      0x8869
#define GL_MAX_VERTEX_UNIFORM_VECTORS 0x8DFB
#define GL_MAX_VARYING_VECTORS     0x8DFC
#define GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS 0x8B4C
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4D
#define GL_MAX_TEXTURE_IMAGE_UNITS 0x8872
#define GL_MAX_FRAGMENT_UNIFORM_VECTORS 0x8DFD
#define GL_MAX_VIEWPORT_DIMS       0x0D3A
#define GL_ALIASED_LINE_WIDTH_RANGE 0x846E
#define GL_ALIASED_POINT_SIZE_RANGE 0x846D
#define GL_RED_BITS                0x0D52
#define GL_GREEN_BITS              0x0D53
#define GL_BLUE_BITS               0x0D54
#define GL_ALPHA_BITS              0x0D55
#define GL_DEPTH_BITS              0x0D56
#define GL_STENCIL_BITS            0x0D57
#define GL_UNPACK_FLIP_Y_WEBGL     0x9240
#define GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL 0x9241
#define GL_UNPACK_COLORSPACE_CONVERSION_WEBGL 0x9243
#define GL_CONTEXT_LOST_WEBGL      0x9242
#define GL_UNMASKED_VENDOR_WEBGL   0x9245
#define GL_UNMASKED_RENDERER_WEBGL 0x9246

#define GL_NO_ERROR                0
#define GL_TEXTURE_2D              0x0DE1
#define GL_TEXTURE0                0x84C0

/* Texture object state enums (WebGL 1.0 / OpenGL ES 2.0 values). */
#define GL_NEAREST                 0x2600
#define GL_LINEAR                  0x2601
#define GL_NEAREST_MIPMAP_NEAREST  0x2700
#define GL_LINEAR_MIPMAP_NEAREST   0x2701
#define GL_NEAREST_MIPMAP_LINEAR   0x2702
#define GL_LINEAR_MIPMAP_LINEAR    0x2703
#define GL_TEXTURE_MAG_FILTER      0x2800
#define GL_TEXTURE_MIN_FILTER      0x2801
#define GL_TEXTURE_WRAP_S          0x2802
#define GL_TEXTURE_WRAP_T          0x2803
#define GL_REPEAT                  0x2901
#define GL_CLAMP_TO_EDGE           0x812F
#define GL_MIRRORED_REPEAT         0x8370
#define GL_RGBA                    0x1908
#define GL_RGB                     0x1907
#define GL_LUMINANCE               0x1909
#define GL_ALPHA                   0x1906
#define GL_LUMINANCE_ALPHA         0x190A
#define GL_UNPACK_ALIGNMENT        0x0CF5
#define GL_TEXTURE_BINDING_2D      0x8069
#define GL_MAX_TEXTURE_UNITS       8

/* Framebuffer / renderbuffer object enums (WebGL 1.0). */
#define GL_FRAMEBUFFER             0x8D40
#define GL_RENDERBUFFER            0x8D41
#define GL_COLOR_ATTACHMENT0       0x8CE0
#define GL_DEPTH_ATTACHMENT        0x8D00
#define GL_STENCIL_ATTACHMENT      0x8D20
#define GL_DEPTH_COMPONENT16       0x81A5
#define GL_FRAMEBUFFER_COMPLETE    0x8CD5
#define GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT 0x8CD6
#define GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT 0x8CD7
#define GL_FRAMEBUFFER_UNSUPPORTED 0x8CDD
#define GL_FRAMEBUFFER_BINDING     0x8CA6
#define GL_RENDERBUFFER_BINDING    0x8CA7

/* getShaderPrecisionFormat precision qualifiers. */
#define GL_LOW_FLOAT               0x8DF0
#define GL_MEDIUM_FLOAT            0x8DF1
#define GL_HIGH_FLOAT              0x8DF2
#define GL_LOW_INT                 0x8DF3
#define GL_MEDIUM_INT              0x8DF4
#define GL_HIGH_INT                0x8DF5

#define GL_MAX_ATTRIBS   16
#define GL_MAX_NAMEVAL   32
#define GL_MAX_VERTS     65536

/* ------------------------------------------------------------------ */
/* GL object model (pure C)                                            */
/* ------------------------------------------------------------------ */
typedef struct gl_buffer {
    float* fdata;      /* element values stored as float (Float32Array path) */
    int    nf;
    int    esz;        /* source view element bytes (1/2/4/8): byte offsets in
                        * vertexAttribPointer / drawElements / bufferSubData
                        * divide by THIS, not a hardwired 4 (fix168: amap's
                        * UNSIGNED_SHORT index buffers with non-zero byte
                        * offsets mis-indexed at /4 -> whole map invisible). */
    int    usage;
    int    deleted;
    /* Raw byte copy of the upload (ArrayBuffer / TypedArray backing store).
     * Interleaved mixed-type layouts (baidu mapgl: float3 pos + ubyte4 color
     * + float layer, stride 20) cannot be decoded from the float store: the
     * color bytes reinterpreted as float are NaN. Non-FLOAT vertexAttribPointer
     * types decode from these bytes honouring type + normalized. */
    uint8_t* bdata;
    int    nbytes;
} gl_buffer;

typedef struct gl_shader {
    int          type;         /* GL_VERTEX_SHADER / GL_FRAGMENT_SHADER */
    char*        source;
    glsl_shader* prog;         /* compiled (NULL if compile failed) */
    int          compile_status;
    char*        info_log;
    int          deleted;
} gl_shader;

typedef struct gl_uniform {
    char*  name;
    int    n;                  /* component count (1..4; arrays flatten; mat4=16) */
    int    mat;                /* 0 = scalar/vector; 2/3/4 = matN (c[] column-major) */
    int    samp;               /* 1 = sampler2D (c[0] = texture unit index) */
    float  c[16];
} gl_uniform;

/* A TEXTURE_2D object: RGBA8 storage regardless of the upload format, plus
 * the sampler state texture2D() sampling honours (filter + wrap). */
typedef struct gl_texture {
    uint8_t* rgba;             /* w*h*4, row 0 = texture v=0 (bottom) */
    int      w, h;
    int      min_filter, mag_filter;
    int      wrap_s, wrap_t;
    int      deleted;
} gl_texture;

/* A framebuffer object: its own color store (0xAARRGGBB, row 0 = top) sized
 * from the COLOR_ATTACHMENT0 texture. Every flush while it is bound copies
 * the store back into the attached texture (fb top row = texture v=1), so
 * sampling the texture after unbind sees the rendered pixels. */
typedef struct gl_fbo {
    uint32_t*  fb;
    float*     depth;
    int        w, h;
    gl_texture* color;         /* COLOR_ATTACHMENT0 (borrowed, pinned below) */
    var_t*     color_var;
    int        has_depth;      /* DEPTH_ATTACHMENT renderbuffer attached */
    int        deleted;
} gl_fbo;

/* A renderbuffer object: storage description only. Depth attachments back
 * the fbo's depth buffer; the rasterizer does not depth-test yet (same
 * limitation as the default framebuffer). */
typedef struct gl_rbo {
    int w, h;
    int fmt;
    int deleted;
} gl_rbo;

typedef struct gl_program {
    gl_shader*   vs;
    gl_shader*   fs;
    /* Attached shader vars are pinned: the program borrows the gl_shader
     * payloads, so JS dropping the last shader reference must not free them
     * out from under a later link/draw (released in on_destroy). */
    var_t*       vs_var;
    var_t*       fs_var;
    int          link_status;
    char*        info_log;
    /* attribute reflection: name -> location (index) */
    char*        attr_name[GL_MAX_ATTRIBS];
    int          nattr;
    /* bindAttribLocation requests recorded before link; applied at link so the
     * named attribute lands at the caller-chosen location (AMap binds
     * a_Position->0 then feeds vertexAttribPointer(0)). */
    char*        bind_name[GL_MAX_ATTRIBS];
    int          bind_index[GL_MAX_ATTRIBS];
    int          nbind;
    /* uniform table (owned by the program) */
    gl_uniform** uniforms;
    int          nuniform, ucap;
    /* Solid-color fragment fast path (see glsl_solid_frag_uniform): when the
     * fs only outputs a vec4 uniform, the rasterizer writes that color
     * directly instead of interpreting the shader per fragment. frag_solid_if
     * marks a trailing alpha-only if (AMap fog): the fast path is then armed
     * only while its guard uniform u_skyHeight >= 1 makes the branch dead. */
    char         frag_solid_uname[64];
    int          frag_solid_if;
    /* Resolved-source cache keyed by the interpreter's stable, AST-owned symbol
     * pointer. A fragment shader re-reads the same few names for every pixel;
     * caching turns the per-fragment strcmp table scan into an O(1) pointer hit.
     * kind: 1=input table 2=vertex-out varying 3=uniform 4=unresolved (idx =
     * nuniform, tn = interface-name signature at cache time). 2-way set by a
     * multiplicative pointer hash: pool names sit a few bytes apart, so the old
     * (ptr>>4) index made neighbours evict each other on every read.
     * Cleared on use/link. */
    struct gl_nvent { const char* p; int kind; int idx; gl_uniform* u; const char* tn; } nvcache[256];
    int          deleted;
} gl_program;

typedef struct {
    int          enabled;
    gl_buffer*   buffer;
    var_t*       buffer_var;   /* pinned: fetch_vertex reads buffer->fdata */
    int          size;         /* components per vertex (1..4) */
    int          type;         /* GL_FLOAT etc */
    int          normalized;
    int          stride;       /* bytes */
    int          offset;       /* bytes */
    int          divisor;      /* ANGLE_instanced_arrays: 0 = per-vertex */
} gl_attrib;

typedef struct gl_ctx {
    int      w, h;
    uint32_t* fb;              /* framebuffer, 0xAARRGGBB, row 0 = top */
    float*   depth;
    /* dirty rect for the embedder flush (inclusive); x0>x1 means empty */
    int      dx0, dy0, dx1, dy1;
    /* Deferred flush: draws only mark the dirty rect; the embedder canvas
     * sync hook (registered via cb.canvas_set_sync) flushes once, right
     * before the pixels are actually read (composite / readback). */
    int      flush_pending;
    uint32_t clear_color;      /* 0xAARRGGBB */
    float    clear_r, clear_g, clear_b, clear_a;
    int      vp_x, vp_y, vp_w, vp_h;
    int      blend_enabled, depth_test_enabled, cull_enabled, scissor_enabled;
    int      cull_mode, front_face;
    int      depth_func, depth_mask;
    float    depth_near, depth_far, clear_depth;
    int      blend_src, blend_dst;
    gl_program* program;
    gl_buffer*  array_buffer;
    gl_buffer*  element_buffer;
    /* GL bindings borrow JS-owned payloads: pin the bound vars so the GC
     * cannot free a buffer/program/texture still referenced by native state
     * (heap-use-after-free in fetch_vertex when a page drops its last ref).
     * All pins are released in gl_ctx_on_destroy, never in the free_func. */
    var_t*      program_var;
    var_t*      array_buffer_var;
    var_t*      element_buffer_var;
    gl_attrib   attrib[GL_MAX_ATTRIBS];
    /* texture pipeline: per-unit TEXTURE_2D bindings + unpack pixel store */
    gl_texture* tex_unit[GL_MAX_TEXTURE_UNITS];
    var_t*      tex_unit_var[GL_MAX_TEXTURE_UNITS];
    int         active_unit;
    int         unpack_flip_y, unpack_premult, unpack_alignment;
    /* FBO bindings (NULL = default framebuffer); pinned like the rest. */
    gl_fbo*     fbo;
    var_t*      fbo_var;
    gl_rbo*     rbo;
    var_t*      rbo_var;
    /* ANGLE_instanced_arrays extension object handed out by getExtension;
     * pinned so repeated calls return the same instance (pages cache it). */
    var_t*      angle_var;
    /* embedder flush path */
    void*    embed_ctx;
    void*    canvas;
    webgl_set_pixel_fn setpx;
    var_t*   canvas_el;        /* ref'd; returned by gl.canvas */
    js_canvas_callbacks_t cb;  /* copied; texImage2D image-source resolution */
} gl_ctx;

/* Name->value table used to cross the GLSL interpreter boundary. */
typedef struct { const char* name; glsl_val v; } gl_nv;

/* Per-vertex shader output. vary[] MUST stay the last member: vertices live
 * in a compact arena that keeps only the first nvary entries (gl_varena). */
typedef struct {
    float   clip[4];
    float   pointsize;
    int     nvary;
    int     dbg_idx;    /* element index this vertex was fetched from (-1 = arrays) */
    int     dbg_ei;     /* position within the element array (start + i) */
    gl_nv   vary[GL_MAX_NAMEVAL];
} gl_vertout;

/* One raster thread's private state while a draw is split into row bands (see
 * "Band-parallel rasterization"). Everything a fragment would otherwise write
 * into shared state lands here and is folded back after the draw. */
typedef struct gl_band {
    int      y0, y1;             /* rows this thread may write (inclusive) */
    int      dx0, dy0, dx1, dy1; /* dirty rect of its writes; dx0 > dx1 = none */
    long     px, nw, nd;         /* g_perf_px / gl_dbg_nw / gl_dbg_nd deltas */
    glsl_tctx tc;
    struct gl_nvent nvcache[256];   /* stands in for gl_program.nvcache */
} gl_band;

/* Shading callback context. */
typedef struct {
    gl_ctx*     gl;
    gl_program* prog;
    gl_nv*      in;  int nin;    /* inputs (attributes or interpolated varyings) */
    gl_vertout* out;             /* vertex stage output (NULL for fragment) */
    glsl_val    fragcolor;
    int         have_frag;
    /* Solid-color fast path: armed per draw when the fs provably outputs one
     * constant color; shade_fragment then writes it without the interpreter. */
    int         fast;
    uint32_t    fast_col;
    gl_band*    band;            /* NULL = the single-threaded walk */
} shade_ud;

/* ------------------------------------------------------------------ */
/* Pinned class prototypes (see the memory guardrails: C-side built-in  */
/* classes are pinned at register time and instances are built with     */
/* var_new_obj(proto) directly - never looked up by global name, which  */
/* a page could overwrite to hijack construction).                     */
/* ------------------------------------------------------------------ */
static var_t* g_ctx_cls   = NULL;  static var_t* g_ctx_proto   = NULL;
static var_t* g_buf_cls   = NULL;  static var_t* g_buf_proto   = NULL;
static var_t* g_shd_cls   = NULL;  static var_t* g_shd_proto   = NULL;
static var_t* g_prg_cls   = NULL;  static var_t* g_prg_proto   = NULL;
static var_t* g_uloc_cls  = NULL;  static var_t* g_uloc_proto  = NULL;
static var_t* g_ainfo_cls = NULL;  static var_t* g_ainfo_proto = NULL;
static var_t* g_tex_cls   = NULL;  static var_t* g_tex_proto   = NULL;
static var_t* g_fbo_cls   = NULL;  static var_t* g_fbo_proto   = NULL;
static var_t* g_rbo_cls   = NULL;  static var_t* g_rbo_proto   = NULL;
/* The VM the pins above belong to. Every navigation closes the page VM and
 * builds a fresh one, so the pins are per-VM state: a process-wide "registered
 * once" flag left them pointing into the closed VM's freed heap, and the next
 * page's getContext('webgl') built its context on a dangling prototype
 * (heap-use-after-free in var_add; a data abort on EwokOS once the trunk
 * allocator recycled the block). */
static vm_t*  g_reg_vm = NULL;
/* Live contexts, keyed by embedder canvas handle at resize time (the
 * canvas.width/height setters resize every context flushing into the same
 * backing store). Entries are added at creation and removed in on_destroy. */
static gl_ctx* g_live_ctx[64];
static int     g_n_live_ctx = 0;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */
static void gl_mark_dirty(gl_ctx* g, int x, int y) {
    if(x < g->dx0) g->dx0 = x;
    if(y < g->dy0) g->dy0 = y;
    if(x > g->dx1) g->dx1 = x;
    if(y > g->dy1) g->dy1 = y;
    g->flush_pending = 1;
}
static void gl_dirty_full(gl_ctx* g) {
    g->dx0 = 0; g->dy0 = 0; g->dx1 = g->w - 1; g->dy1 = g->h - 1;
    g->flush_pending = 1;
}

/* Lazily size an FBO from its attached color texture (the texture may get
 * its storage via texImage2D after the attachment). Returns 1 when the fbo
 * has a usable color store. */
static int fbo_ensure(gl_fbo* f) {
    if(f == NULL) return 0;
    if(f->fb != NULL) return 1;
    gl_texture* t = f->color;
    if(t == NULL || t->rgba == NULL || t->w <= 0 || t->h <= 0) return 0;
    f->w = t->w; f->h = t->h;
    f->fb = (uint32_t*)calloc((size_t)f->w * (size_t)f->h, sizeof(uint32_t));
    if(f->fb == NULL) return 0;
    f->depth = (float*)calloc((size_t)f->w * (size_t)f->h, sizeof(float));
    if(f->depth != NULL)
        for(int i = 0; i < f->w * f->h; ++i) f->depth[i] = 1.0f;
    return 1;
}

/* The active render target: bound FBO or the default framebuffer. */
static uint32_t* gl_target(gl_ctx* g, int* w, int* h, float** depth) {
    if(g->fbo != NULL && fbo_ensure(g->fbo)) {
        *w = g->fbo->w; *h = g->fbo->h;
        if(depth != NULL) *depth = g->fbo->depth;
        return g->fbo->fb;
    }
    *w = g->w; *h = g->h;
    if(depth != NULL) *depth = g->depth;
    return g->fb;
}

/* Sync the bound FBO's color store into its attached texture (needed before
 * a later draw samples that texture; runs per draw while the FBO is bound). */
static void gl_flush_fbo(gl_ctx* g) {
    gl_fbo* f = g->fbo;
    if(f == NULL) return;
    gl_texture* t = f->color;
    if(fbo_ensure(f) && t != NULL && t->rgba != NULL) {
        long long ft0 = perf_now_us();
        int cw = f->w < t->w ? f->w : t->w;
        int ch = f->h < t->h ? f->h : t->h;
        for(int ty = 0; ty < ch; ++ty) {
            /* fb row 0 = top = texture v=1; texture row 0 = v=0. */
            const uint32_t* src = f->fb + (size_t)(f->h - 1 - ty) * f->w;
            uint8_t* dst = t->rgba + (size_t)ty * t->w * 4;
            for(int x = 0; x < cw; ++x) {
                uint32_t c = src[x];
                dst[x*4+0] = (uint8_t)(c >> 16);
                dst[x*4+1] = (uint8_t)(c >> 8);
                dst[x*4+2] = (uint8_t)c;
                dst[x*4+3] = (uint8_t)(c >> 24);
            }
        }
        if(gl_perf_on()) {
            g_perf_flush_us += perf_now_us() - ft0;
            g_perf_flush_px += (long)cw * ch;
            g_perf_flush_n++;
        }
        if(gl_dbg_on()) {
            static int fs_n = 0;
            if(fs_n < 30) {
                size_t ci = ((size_t)ch / 2) * t->w * 4 + (cw / 2) * 4;
                long nbg = 0;
                for(size_t i = 0; i < (size_t)f->w * f->h; ++i)
                    if(f->fb[i] != 0xfff0f3fa && f->fb[i] != 0) nbg++;
                fprintf(stderr, "[glfsync] fbo=%p tex=%p wh=%dx%d fbC=%08x texC=%02x%02x%02x%02x nonbg=%ld\n",
                        (void*)f, (void*)t, f->w, f->h,
                        f->fb[(size_t)(f->h / 2) * f->w + f->w / 2],
                        t->rgba[ci], t->rgba[ci+1], t->rgba[ci+2], t->rgba[ci+3], nbg);
            }
            fs_n++;
        }
    }
    /* NOTE: the dirty rect belongs to the DEFAULT framebuffer push only
     * (gl_mark_dirty / gl_dirty_full are gated on fbo==NULL). Resetting it
     * here wiped a pending canvas push whenever the page drew to the default
     * fb and then bound+cleared an FBO in the same JS turn (baidu mapgl's
     * per-frame post chain) - the sync hook then saw an empty rect and the
     * canvas stayed at its clear color forever. */
}

/* Push the default framebuffer's dirty rect into the embedder canvas so
 * toDataURL()/compositing see the rendered pixels. Deferred: draws only mark
 * the rect; this runs from the canvas sync hook right before a pixel read
 * (once per painted frame instead of once per draw call). */
static void gl_flush_canvas(gl_ctx* g) {
    if(gl_dbg_on()) {
        static int fl_n = 0;
        if(fl_n < 400) fprintf(stderr, "[glflush] fbo=%d cv=%p wh=%dx%d dirty=%d,%d,%d,%d setpx=%d fbC=%08x\n",
                              g->fbo != NULL, g->canvas, g->w, g->h,
                              g->dx0, g->dy0, g->dx1, g->dy1, g->setpx != NULL,
                              g->fb[(size_t)(g->h / 2) * g->w + g->w / 2]);
        fl_n++;
    }
    g->flush_pending = 0;   /* clear FIRST: the readback probes below re-enter
                             * through the canvas sync hook and must not recurse */
    if(g->setpx == NULL || g->canvas == NULL) return;
    if(g->dx0 > g->dx1 || g->dy0 > g->dy1) return;   /* empty */
    int x0 = g->dx0 < 0 ? 0 : g->dx0;
    int y0 = g->dy0 < 0 ? 0 : g->dy0;
    int x1 = g->dx1 > g->w - 1 ? g->w - 1 : g->dx1;
    int y1 = g->dy1 > g->h - 1 ? g->h - 1 : g->dy1;
    long long pt0 = perf_now_us();
    if(g->cb.set_pixels != NULL) {
        /* bulk row push: one call per row instead of one per pixel */
        for(int y = y0; y <= y1; ++y)
            g->cb.set_pixels(g->embed_ctx, g->canvas, x0, y, x1 - x0 + 1,
                             g->fb + (size_t)y * g->w + x0);
    } else {
        for(int y = y0; y <= y1; ++y)
            for(int x = x0; x <= x1; ++x)
                g->setpx(g->embed_ctx, g->canvas, x, y, g->fb[y * g->w + x]);
    }
    if(gl_perf_on()) {
        g_perf_flush_us += perf_now_us() - pt0;
        g_perf_flush_px += (long)(x1 - x0 + 1) * (y1 - y0 + 1);
        g_perf_flush_n++;
    }
    if(gl_dbg_on() && g->w > 1000) {
        static int grid_n = 0;
        if(grid_n < 3 || grid_n % 40 == 0) {
            long cell[8] = {0}; long nz = 0; uint32_t sample = 0;
            long nwhite = 0, ncolor = 0; uint32_t csample = 0;
            for(int y = 0; y < g->h; ++y)
                for(int x = 0; x < g->w; ++x) {
                    uint32_t c = g->fb[(size_t)y * g->w + x];
                    if(c != 0) { cell[y * 8 / g->h]++; nz++; if(sample == 0) sample = c;
                        if(c == 0xffffffffu) nwhite++;
                        else { ncolor++; if(csample == 0) csample = c; } }
                }
            fprintf(stderr, "[glgrid] cv=%p nz=%ld sample=%08x white=%ld color=%ld cs=%08x rows=%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld\n",
                    g->canvas, nz, sample, nwhite, ncolor, csample, cell[0],cell[1],cell[2],cell[3],cell[4],cell[5],cell[6],cell[7]);
        }
        grid_n++;
    }
    if(gl_dbg_on() && g->cb.get_pixel != NULL) {
        static int rb_n = 0;
        if(rb_n < 400) fprintf(stderr, "[glrb] cv=%p center=%08x\n", g->canvas,
                              g->cb.get_pixel(g->embed_ctx, g->canvas, g->w / 2, g->h / 2));
        rb_n++;
    }
    g->dx0 = 1; g->dy0 = 1; g->dx1 = 0; g->dy1 = 0;   /* reset to empty */
}

/* The canvas sync hook handed to the embedder: flush only when a draw left
 * pixels pending (O(1) no-op on every read after the first). */
static void gl_canvas_sync(void* ud) {
    gl_ctx* g = (gl_ctx*)ud;
    if(gl_dbg_on()) {
        static int sync_n = 0;
        if(sync_n < 80) fprintf(stderr, "[glsync] cv=%p pend=%d\n",
                                g ? g->canvas : NULL, g ? g->flush_pending : 0);
        sync_n++;
    }
    if(g != NULL && g->flush_pending) gl_flush_canvas(g);
}

static uint8_t clamp255(float v) {
    if(!(v > 0.0f)) return 0;             /* NaN / <=0 */
    if(v >= 1.0f) return 255;
    return (uint8_t)(v * 255.0f + 0.5f);
}
static uint32_t pack_rgba(float r, float g, float b, float a) {
    return ((uint32_t)clamp255(a) << 24) | ((uint32_t)clamp255(r) << 16) |
           ((uint32_t)clamp255(g) << 8)  | (uint32_t)clamp255(b);
}

/* Source-over blend of src onto dst (both 0xAARRGGBB). */
static uint32_t blend_srcover(uint32_t dst, uint32_t src) {
    int sa = (src >> 24) & 0xff;
    if(sa == 255) return src;
    if(sa == 0)   return dst;
    int da = (dst >> 24) & 0xff;
    int inv = 255 - sa;
    int oa = sa + (da * inv) / 255;
    if(oa == 0) return 0;
    int ch[3];
    for(int i = 0; i < 3; ++i) {
        int sh = (src >> (16 - i * 8)) & 0xff;
        int dh = (dst >> (16 - i * 8)) & 0xff;
        ch[i] = (sh * sa + dh * da * inv / 255) / oa;
    }
    return ((uint32_t)oa << 24) | ((uint32_t)ch[0] << 16) |
           ((uint32_t)ch[1] << 8) | (uint32_t)ch[2];
}

static gl_uniform* prog_find_uniform(gl_program* p, const char* name) {
    for(int i = 0; i < p->nuniform; ++i)
        if(!strcmp(p->uniforms[i]->name, name)) return p->uniforms[i];
    return NULL;
}
static gl_uniform* prog_add_uniform(gl_program* p, const char* name) {
    gl_uniform* u = prog_find_uniform(p, name);
    if(u) return u;
    if(p->nuniform == p->ucap) {
        p->ucap = p->ucap ? p->ucap * 2 : 8;
        p->uniforms = (gl_uniform**)realloc(p->uniforms, (size_t)p->ucap * sizeof(gl_uniform*));
    }
    u = (gl_uniform*)calloc(1, sizeof(gl_uniform));
    u->name = strdup(name);
    u->n = 1;
    p->uniforms[p->nuniform++] = u;
    return u;
}

/* ------------------------------------------------------------------ */
/* GLSL boundary callbacks                                            */
/* ------------------------------------------------------------------ */
static int g_nvcache_on = 1;         /* EWEB_GL_NVCACHE=0 disables name cache (A/B) */
/* Names reaching these tables are long-lived (shader name_pool / strdup'd
 * attr names), and the interpreter hands back the SAME interned pointer on
 * every fragment - compare pointers first, strcmp only for foreign names. */
/* Inline string equality: these names are short and differ early, so a byte
 * loop beats the libc call the per-vertex varying appends used to make. */
static inline int nv_streq(const char* a, const char* b) {
    while(*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int nv_idx(gl_nv* t, int n, const char* name) {
    for(int i = 0; i < n; ++i)
        if(t[i].name == name) return i;
    for(int i = 0; i < n; ++i)
        if(t[i].name && nv_streq(t[i].name, name)) return i;
    return -1;
}
static int nv_find(gl_nv* t, int n, const char* name, glsl_val* out) {
    int i = nv_idx(t, n, name);
    if(i >= 0) { *out = t[i].v; return 1; }
    return 0;
}
static void nv_set(gl_nv* t, int* n, const char* name, const glsl_val* v) {
    for(int i = 0; i < *n; ++i)
        if(t[i].name == name) { t[i].v = *v; return; }
    for(int i = 0; i < *n; ++i)
        if(t[i].name && nv_streq(t[i].name, name)) { t[i].v = *v; return; }
    if(*n < GL_MAX_NAMEVAL) { t[*n].name = name; t[*n].v = *v; (*n)++; }
}

/* ------------------------------------------------------------------ */
/* Per-draw vertex arena                                               */
/* ------------------------------------------------------------------ */
/* A draw used to calloc count * sizeof(gl_vertout) (~3.3KB each, >200MB for
 * a 64K-vertex line layer) and memset every slot again in fetch_vertex. The
 * arena hands out one full-size slot, the vertex shader fills it, and commit
 * keeps only the header + the nvary entries actually written. Chunks are
 * reused across draws; draws never nest, so one process-wide arena is enough. */
typedef struct gl_vchunk { struct gl_vchunk* next; size_t cap, used; } gl_vchunk;
#define GL_VCHUNK_BYTES ((size_t)1 << 20)
#define GL_VCHUNK_KEEP  32            /* chunks kept between draws */
static gl_vchunk* g_varena = NULL;    /* chunk list head */
static gl_vchunk* g_vcur = NULL;      /* chunk being filled */

static void varena_reset(void) {
    for(gl_vchunk* c = g_varena; c != NULL; c = c->next) c->used = 0;
    g_vcur = g_varena;
}
static gl_vertout* varena_reserve(void) {
    while(g_vcur != NULL && g_vcur->cap - g_vcur->used < sizeof(gl_vertout) && g_vcur->next != NULL)
        g_vcur = g_vcur->next;
    if(g_vcur == NULL || g_vcur->cap - g_vcur->used < sizeof(gl_vertout)) {
        gl_vchunk* c = (gl_vchunk*)malloc(sizeof(gl_vchunk) + GL_VCHUNK_BYTES);
        if(c == NULL) return NULL;
        c->next = NULL; c->cap = GL_VCHUNK_BYTES; c->used = 0;
        if(g_vcur != NULL) g_vcur->next = c; else g_varena = c;
        g_vcur = c;
    }
    return (gl_vertout*)((char*)(g_vcur + 1) + g_vcur->used);
}
static void varena_commit(const gl_vertout* v) {
    size_t sz = offsetof(gl_vertout, vary) + (size_t)v->nvary * sizeof(gl_nv);
    g_vcur->used += (sz + 7u) & ~(size_t)7u;
}
/* Give back what one oversized draw grew beyond the steady-state budget. */
static void varena_trim(void) {
    int n = 0;
    for(gl_vchunk* c = g_varena; c != NULL; c = c->next) {
        if(++n < GL_VCHUNK_KEEP) continue;
        gl_vchunk* x = c->next;
        c->next = NULL;
        while(x != NULL) { gl_vchunk* nx = x->next; free(x); x = nx; }
        break;
    }
    g_vcur = g_varena;
}

/* Replace a pinned var slot (unref old, ref new; NULL clears). Callers must
 * run while the involved vars are valid - native methods or on_destroy. */
static void gl_pin(var_t** slot, var_t* v) {
    if(*slot == v) return;
    if(*slot != NULL) var_unref(*slot);
    *slot = v;
    if(v != NULL) var_ref(v);
}

/* A uniform location borrows the program-owned gl_uniform AND pins the
 * program var: a page may drop the program while keeping the location. */
typedef struct gl_uloc {
    gl_uniform* u;
    var_t*      prog;
} gl_uloc;
static void uloc_free(gl_uloc* l) { free(l); }
static void uloc_on_destroy(void* vp) {
    var_t* v = (var_t*)vp;
    gl_uloc* l = (v != NULL) ? (gl_uloc*)v->value : NULL;
    if(l != NULL && l->prog != NULL) { var_unref(l->prog); l->prog = NULL; }
}

/* Vertex/fragment input read: the per-invocation input table first, then the
 * program's uniform table. Built-in outputs are readable too (GLSL allows
 * `v_pos = gl_Position` and `gl_FragColor.rgb *= x` read-modify-write).
 * Unknown names get a zero value (interpreter does it). */
static void copy_uniform(const gl_uniform* u, glsl_val* out) {
    /* PERF: header + c[] only - m[] is read exclusively when mat >= 2. */
    out->n = (u->n > 4) ? 4 : u->n;   /* c[] holds at most a vec4 */
    out->mat = 0; out->samp = 0;
    out->c[0] = out->c[1] = out->c[2] = out->c[3] = 0.0f;
    for(int i = 0; i < u->n && i < 4; ++i) out->c[i] = u->c[i];
    if(u->mat >= 2) {
        out->mat = u->mat; out->n = u->mat;
        for(int i = 0; i < u->mat * u->mat; ++i) out->m[i] = u->c[i];
    }
    if(u->samp) { out->samp = 1; out->n = 1; }
}
static inline unsigned nv_hash(const char* p) {
    return (unsigned)(((unsigned long long)(size_t)p * 0x9E3779B97F4A7C15ull) >> 56);
}
/* Table value -> caller slot. PERF: like copy_uniform, header + c[] only unless
 * the value is a matrix (m[] is 64 of the 92 bytes and dead for mat < 2). */
static inline void nv_copy(glsl_val* out, const glsl_val* v) {
    if(v->mat >= 2) { *out = *v; return; }
    out->n = v->n; out->mat = v->mat; out->samp = v->samp;
    out->c[0] = v->c[0]; out->c[1] = v->c[1]; out->c[2] = v->c[2]; out->c[3] = v->c[3];
}
/* Identity of the name tables a lookup ran against (stage + every table name
 * pointer). An "unresolved" cache entry is only trusted while this and the
 * uniform count are unchanged, i.e. while the full scan would miss again. */
static const char* nv_sig(const shade_ud* s) {
    size_t h = (size_t)s->nin * 2u + (s->out != NULL);
    for(int i = 0; i < s->nin; ++i)
        h = (h ^ (size_t)s->in[i].name) * (size_t)0x9E3779B1u + 1u;
    if(s->out != NULL)
        for(int i = 0; i < s->out->nvary; ++i)
            h = (h ^ (size_t)s->out->vary[i].name) * (size_t)0x9E3779B1u + 1u;
    return (const char*)h;
}
static int shade_getv(void* ud, const char* name, glsl_val* out) {
    shade_ud* s = (shade_ud*)ud;
    /* Built-ins never live in the tables or the uniform list: answer them
     * before any lookup. Only the stage outputs are readable; every other
     * gl_* name (gl_FragCoord, gl_PointCoord, ...) is unresolved as before. */
    if(name[0] == 'g' && name[1] == 'l' && name[2] == '_') {
        if(s->out != NULL) {
            if(!strcmp(name + 3, "Position")) {
                out->n = 4; out->mat = 0; out->samp = 0;
                for(int k = 0; k < 4; ++k) out->c[k] = s->out->clip[k];
                return 1;
            }
        } else if(!strcmp(name + 3, "FragColor")) {
            *out = s->fragcolor;
            if(out->n < 4) out->n = 4;
            return 1;
        }
        return 0;
    }
    /* Fast path: the interpreter hands us the same stable symbol pointer for a
     * given name on every fragment; a 2-way cache resolves it once. */
    struct gl_nvent* c = NULL;
    if(s->prog && g_nvcache_on) {
        unsigned h = nv_hash(name);
        struct gl_nvent* tab = s->band ? s->band->nvcache : s->prog->nvcache;
        struct gl_nvent* c0 = &tab[h];
        struct gl_nvent* c1 = &tab[h ^ 1u];
        c = (c0->p == name) ? c0 : (c1->p == name) ? c1 : NULL;
        if(c != NULL) {
            if(c->kind == 1 && c->idx < s->nin && s->in[c->idx].name == c->tn) { nv_copy(out, &s->in[c->idx].v); return 1; }
            if(c->kind == 2 && s->out && c->idx < s->out->nvary && s->out->vary[c->idx].name == c->tn) { nv_copy(out, &s->out->vary[c->idx].v); return 1; }
            if(c->kind == 3 && c->u) { copy_uniform(c->u, out); return 1; }
            if(c->kind == 4 && c->idx == s->prog->nuniform && c->tn == nv_sig(s)) return 0;
        } else {
            c = (c0->p == NULL) ? c0 : (c1->p == NULL) ? c1 : c0;
        }
    }
    {   /* EWEB_GLNVDBG=1: which names miss the pointer cache (diagnostic) */
        if(gl_nvdbg_on()) {
            static struct { const char* p; int vs; unsigned long long n; } t[96];
            static unsigned long long tot = 0;
            int k = 0, vs = s->out != NULL;
            while(k < 96 && t[k].p != NULL && !(t[k].p == name && t[k].vs == vs)) k++;
            if(k < 96) { t[k].p = name; t[k].vs = vs; t[k].n++; }
            if((++tot & 0x3FFFFF) == 0) {
                fprintf(stderr, "[nvmiss] total=%llu\n", tot);
                for(k = 0; k < 96 && t[k].p != NULL; ++k)
                    if(t[k].n * 100 >= tot) fprintf(stderr, "[nvmiss] %s %s n=%llu (%.1f%%)\n",
                                                    t[k].vs ? "vs" : "fs", t[k].p, t[k].n, 100.0 * t[k].n / tot);
            }
        }
    }
    int i = nv_idx(s->in, s->nin, name);
    if(i >= 0) { *out = s->in[i].v; if(c){ c->p=name; c->kind=1; c->idx=i; c->u=NULL; c->tn=s->in[i].name; } return 1; }
    /* Vertex stage: a varying written earlier in this invocation is readable
     * (GLSL interface vars are ordinary variables; baidu mapgl does
     * `v = uv; helper(v);` in main()). */
    if(s->out != NULL) {
        i = nv_idx(s->out->vary, s->out->nvary, name);
        if(i >= 0) { *out = s->out->vary[i].v; if(c){ c->p=name; c->kind=2; c->idx=i; c->u=NULL; c->tn=s->out->vary[i].name; } return 1; }
    }
    if(s->prog) {
        gl_uniform* u = prog_find_uniform(s->prog, name);
        if(u) { copy_uniform(u, out); if(c){ c->p=name; c->kind=3; c->idx=0; c->u=u; } return 1; }
    }
    /* unresolved: remember it against the current tables (see nv_sig) */
    if(c) { c->p = name; c->kind = 4; c->idx = s->prog->nuniform; c->u = NULL; c->tn = nv_sig(s); }
    return 0;
}


static void shade_setv(void* ud, const char* name, const glsl_val* v) {
    shade_ud* s = (shade_ud*)ud;
    int builtin = (name[0] == 'g' && name[1] == 'l' && name[2] == '_');
    if(s->out != NULL) {
        /* vertex stage */
        if(builtin) {
            if(!strcmp(name + 3, "Position")) {
                for(int i = 0; i < 4; ++i) s->out->clip[i] = (i < v->n) ? v->c[i] : 0.0f;
                return;
            }
            if(!strcmp(name + 3, "PointSize")) { s->out->pointsize = v->c[0]; return; }
        }
        nv_set(s->out->vary, &s->out->nvary, name, v);
        return;
    }
    /* fragment stage */
    if(builtin && !strcmp(name + 3, "FragColor")) { s->fragcolor = *v; s->have_frag = 1; }
}

/* texture2D() sampling: wrap + filter the RGBA8 store of the texture bound to
 * `unit`. Unbound / empty textures sample transparent black (WebGL spec).
 * Mipmap filters fall back to the base level (we keep a single level). */
static float wrap_coord(float x, int mode) {
    if(mode == GL_CLAMP_TO_EDGE) {
        if(x < 0.0f) return 0.0f;
        if(x > 1.0f) return 1.0f;
        return x;
    }
    if(mode == GL_MIRRORED_REPEAT) {
        float t = fabsf(x);
        int period = (int)floorf(t);
        float f = t - (float)period;
        return (period & 1) ? 1.0f - f : f;
    }
    /* GL_REPEAT */
    float f = x - floorf(x);
    return f;
}
static void tex_fetch(const gl_texture* t, int x, int y, float* rgba) {
    if(x < 0) x = 0; if(x >= t->w) x = t->w - 1;
    if(y < 0) y = 0; if(y >= t->h) y = t->h - 1;
    const uint8_t* p = t->rgba + ((size_t)y * t->w + x) * 4;
    /* PERF: multiply by the reciprocal instead of four /255.0f divisions.
     * A LINEAR texture2D() does 4 fetches = 16 divisions; the SDF search pass
     * issues ~14M samples/frame, so this removes ~224M slow divisions/frame. */
    const float k = 1.0f / 255.0f;
    rgba[0] = p[0] * k; rgba[1] = p[1] * k;
    rgba[2] = p[2] * k; rgba[3] = p[3] * k;
}
static int shade_sample(void* ud, int unit, float s, float t, glsl_val* out) {
    shade_ud* sd = (shade_ud*)ud;
    gl_ctx* g = sd->gl;
    /* PERF: header + c[] only (m[] is never read for a sampled color); this
     * runs once per texture2D() - ~14M calls per fullscreen search pass. */
    out->n = 4; out->mat = 0; out->samp = 0;
    out->c[0] = out->c[1] = out->c[2] = out->c[3] = 0.0f;
    if(g == NULL || unit < 0 || unit >= GL_MAX_TEXTURE_UNITS) return 1;
    gl_texture* tx = g->tex_unit[unit];
    if(tx == NULL || tx->rgba == NULL || tx->w <= 0 || tx->h <= 0) return 1;
    if(gl_dbg_on()) {
        extern int gl_dbg_samp_n;   /* reset per draw call: first samples of EACH draw */
        if(gl_dbg_samp_n < 5) {
            size_t ci = ((size_t)tx->h / 2) * tx->w * 4 + (tx->w / 2) * 4;
            int sx = (int)(s * tx->w), sy = (int)(t * tx->h);
            if(sx < 0) sx = 0; if(sx >= tx->w) sx = tx->w - 1;
            if(sy < 0) sy = 0; if(sy >= tx->h) sy = tx->h - 1;
            const uint8_t* sp = tx->rgba + ((size_t)sy * tx->w + sx) * 4;
            fprintf(stderr, "[glsamp] unit=%d tex=%p wh=%dx%d st=%.3f,%.3f C=%02x%02x%02x%02x S=%02x%02x%02x%02x\n",
                    unit, (void*)tx, tx->w, tx->h, s, t,
                    tx->rgba[ci], tx->rgba[ci+1], tx->rgba[ci+2], tx->rgba[ci+3],
                    sp[0], sp[1], sp[2], sp[3]);
        }
        gl_dbg_samp_n++;
    }
    float u = wrap_coord(s, tx->wrap_s) * tx->w - 0.5f;
    float v = wrap_coord(t, tx->wrap_t) * tx->h - 0.5f;
    int filter = tx->mag_filter;
    if(filter == GL_NEAREST) {
        float px[4];
        tex_fetch(tx, (int)floorf(u + 0.5f), (int)floorf(v + 0.5f), px);
        for(int i = 0; i < 4; ++i) out->c[i] = px[i];
        return 1;
    }
    /* LINEAR (and mipmap variants -> base level): bilinear of 4 texels. */
    int x0 = (int)floorf(u), y0 = (int)floorf(v);
    float fu = u - (float)x0, fv = v - (float)y0;
    /* PERF: CLAMP_TO_EDGE interior fast path - the SDF/FXAA passes sample the
     * atlas ~14M times/frame, almost all strictly inside the texture. Read the
     * 2x2 texel block directly (no wrap_coord, no per-texel call/bounds) and
     * fold the /255 into a single reciprocal multiply. Edge pixels fall through
     * to the general path below, which clamps correctly. */
    if(tx->wrap_s == GL_CLAMP_TO_EDGE && tx->wrap_t == GL_CLAMP_TO_EDGE &&
       u >= 0.0f && v >= 0.0f && u < (float)(tx->w - 1) && v < (float)(tx->h - 1)) {
        const uint8_t* r0 = tx->rgba + ((size_t)y0 * tx->w + x0) * 4;
        const uint8_t* r1 = r0 + 4;
        const uint8_t* r2 = r0 + (size_t)tx->w * 4;
        const uint8_t* r3 = r2 + 4;
        const float k = 1.0f / 255.0f, iu = 1.0f - fu, iv = 1.0f - fv;
        for(int i = 0; i < 4; ++i) {
            float a = (r0[i] * iu + r1[i] * fu) * k;
            float b = (r2[i] * iu + r3[i] * fu) * k;
            out->c[i] = a * iv + b * fv;
        }
        return 1;
    }
    float c00[4], c10[4], c01[4], c11[4];
    tex_fetch(tx, x0,     y0,     c00);
    tex_fetch(tx, x0 + 1, y0,     c10);
    tex_fetch(tx, x0,     y0 + 1, c01);
    tex_fetch(tx, x0 + 1, y0 + 1, c11);
    for(int i = 0; i < 4; ++i) {
        float a = c00[i] * (1.0f - fu) + c10[i] * fu;
        float b = c01[i] * (1.0f - fu) + c11[i] * fu;
        out->c[i] = a * (1.0f - fv) + b * fv;
    }
    return 1;
}

/* Tight-ABI interior sampler for the native JIT (glsl_sample_fast_fn): same
 * CLAMP_TO_EDGE + LINEAR interior bilinear as shade_sample's fast path, but
 * writes four floats straight into the caller's value slot - no glsl_val
 * header/copy, no builtin dispatch. Returns 0 for anything else (edges, other
 * wrap/filter, unbound, debug tracing) so the caller uses shade_sample. */
static int shade_sample_fast(void* ud, int unit, float s, float t, float* out4) {
    shade_ud* sd = (shade_ud*)ud;
    gl_ctx* g = sd->gl;
    if(g == NULL || unit < 0 || unit >= GL_MAX_TEXTURE_UNITS) return 0;
    gl_texture* tx = g->tex_unit[unit];
    if(tx == NULL || tx->rgba == NULL || tx->w <= 1 || tx->h <= 1) return 0;
    if(tx->wrap_s != GL_CLAMP_TO_EDGE || tx->wrap_t != GL_CLAMP_TO_EDGE) return 0;
    if(tx->mag_filter == GL_NEAREST) return 0;
    if(gl_dbg_on()) return 0;   /* keep [glsamp] tracing on the general path */
    /* interior => s,t in [0,1] => wrap_coord is the identity here */
    float u = s * (float)tx->w - 0.5f, v = t * (float)tx->h - 0.5f;
    if(!(u >= 0.0f && v >= 0.0f && u < (float)(tx->w - 1) && v < (float)(tx->h - 1)))
        return 0;
    int x0 = (int)u, y0 = (int)v;   /* u,v >= 0: truncation == floor */
    float fu = u - (float)x0, fv = v - (float)y0;
    const uint8_t* r0 = tx->rgba + ((size_t)y0 * tx->w + x0) * 4;
    const uint8_t* r1 = r0 + 4;
    const uint8_t* r2 = r0 + (size_t)tx->w * 4;
    const uint8_t* r3 = r2 + 4;
    const float k = 1.0f / 255.0f, iu = 1.0f - fu, iv = 1.0f - fv;
    for(int i = 0; i < 4; ++i) {
        float a = (r0[i] * iu + r1[i] * fu) * k;
        float b = (r2[i] * iu + r3[i] * fu) * k;
        out4[i] = a * iv + b * fv;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Rasterizer                                                          */
/* ------------------------------------------------------------------ */
/* Run the fragment shader for one pixel with interpolated varyings and write
 * the resulting color into the framebuffer (respecting blend). */
static int gl_depth_pass(int func, float dz, float buf);
static void shade_fragment(gl_ctx* g, shade_ud* base, gl_nv* vary, int nvary, int x, int y, float dz) {
    int tw = 0, th = 0; float* dbuf = NULL;
    uint32_t* fb = gl_target(g, &tw, &th, &dbuf);
    if(x < 0 || y < 0 || x >= tw || y >= th) return;
    gl_band* bd = base->band;
    if(bd != NULL && (y < bd->y0 || y > bd->y1)) return;   /* another band's row */
    if(gl_perf_level() >= 2) { if(bd != NULL) bd->px++; else g_perf_px++; }
    int idx = y * tw + x;
    int do_depth = gl_depth_on() && g->depth_test_enabled && dbuf != NULL;
    if(do_depth && !gl_depth_pass(g->depth_func, dz, dbuf[idx])) return;
    uint32_t col;
    if(base->fast) {
        /* Solid-color fast path: the draw's constant color, no interpreter. */
        col = base->fast_col;
    } else {
        if(base->prog == NULL || base->prog->fs == NULL || base->prog->fs->prog == NULL) return;
        shade_ud s; memset(&s, 0, sizeof(s));
        s.gl = g; s.prog = base->prog; s.in = vary; s.nin = nvary; s.out = NULL;
        s.band = bd;
        s.fragcolor.n = 4;   /* gl_FragColor reads before the first write see zero */
        int rc = glsl_run_ex3(base->prog->fs->prog, &s, shade_getv, shade_setv, shade_sample, shade_sample_fast,
                              bd != NULL ? &bd->tc : NULL);
        if(gl_dbg_on()) {
            extern int gl_dbg_frag_n;   /* reset per draw: first fragments of EACH draw */
            /* EWEB_GL_TXTFRAG: the label FS emitted gl_FragColor = 0,0,0,0 with
             * rc=1/have=1, so dump the program's whole uniform table once. The
             * type-6 branch is vec4(u_backgroundColor.rgb, u_backgroundColor.a *
             * u_opacity) then .a *= skyOpacity(), and skyOpacity() returns
             * 1-smoothstep(...) = 0 whenever u_skyHeight is 0 and v_pos.y > 0 -
             * one dead uniform is enough to make every label invisible. */
            if(gl_dbg_frag_n < 3) {
                fprintf(stderr, "[glfrag] xy=%d,%d rc=%d have=%d out=%.4g,%.4g,%.4g,%.4g in:",
                        x, y, rc, s.have_frag,
                        s.fragcolor.c[0], s.fragcolor.c[1], s.fragcolor.c[2], s.fragcolor.c[3]);
                for(int i = 0; i < nvary && i < 8; ++i) {
                    fprintf(stderr, " %s=", vary[i].name);
                    for(int k = 0; k < vary[i].v.n && k < 4; ++k)
                        fprintf(stderr, "%.4g%s", vary[i].v.c[k], (k + 1 < vary[i].v.n && k < 3) ? "," : "");
                }
                fprintf(stderr, "\n");
            }
            gl_dbg_frag_n++;
        }
        if(rc == 0 || !s.have_frag) {   /* discard / no color written */
            extern long gl_dbg_nd;
            if(bd != NULL) bd->nd++; else gl_dbg_nd++;
            return;
        }
        extern long gl_dbg_nw;
        if(bd != NULL) bd->nw++; else gl_dbg_nw++;
        col = pack_rgba(s.fragcolor.c[0], s.fragcolor.c[1],
                        s.fragcolor.c[2], (s.fragcolor.n >= 4) ? s.fragcolor.c[3] : 1.0f);
    }
    if(do_depth && g->depth_mask) dbuf[idx] = dz;
    if(g->blend_enabled) col = blend_srcover(fb[idx], col);
    fb[idx] = col;
    if(g->fbo == NULL) {
        if(bd == NULL) gl_mark_dirty(g, x, y);
        else {
            if(x < bd->dx0) bd->dx0 = x;
            if(y < bd->dy0) bd->dy0 = y;
            if(x > bd->dx1) bd->dx1 = x;
            if(y > bd->dy1) bd->dy1 = y;
        }
    }
}

/* Interpolate a varying table across barycentric weights. All three vertices
 * ran the SAME vertex shader, so their varying tables share order and names:
 * align by index (pointer check) and write the result slot in place - the
 * per-fragment path must not copy whole glsl_val temporaries or re-search
 * names (a fullscreen post pass interpolates ~1M pixels per frame). */
static void interp_vary(gl_vertout* a, gl_vertout* b, gl_vertout* c,
                        float wa, float wb, float wc, gl_nv* out, int* nout) {
    int n = a->nvary;
    if(n > GL_MAX_NAMEVAL) n = GL_MAX_NAMEVAL;
    *nout = n;
    for(int i = 0; i < n; ++i) {
        const char* nm = a->vary[i].name;
        const glsl_val* av = &a->vary[i].v;
        const glsl_val* bv = (i < b->nvary && b->vary[i].name == nm) ? &b->vary[i].v : NULL;
        const glsl_val* cv = (i < c->nvary && c->vary[i].name == nm) ? &c->vary[i].v : NULL;
        glsl_val fb, fc;
        if(bv == NULL) { memset(&fb, 0, sizeof(fb)); fb.n = av->n;
                         nv_find(b->vary, b->nvary, nm, &fb); bv = &fb; }
        if(cv == NULL) { memset(&fc, 0, sizeof(fc)); fc.n = av->n;
                         nv_find(c->vary, c->nvary, nm, &fc); cv = &fc; }
        gl_nv* o = &out[i];
        o->name = nm;
        glsl_val* r = &o->v;
        r->n = av->n; r->mat = av->mat; r->samp = av->samp;
        for(int k = 0; k < av->n && k < 4; ++k)
            r->c[k] = wa * av->c[k] + wb * bv->c[k] + wc * cv->c[k];
        for(int k = av->n; k < 4; ++k) r->c[k] = 0.0f;
        if(av->mat >= 2)
            for(int k = 0; k < av->mat * av->mat; ++k)
                r->m[k] = wa * av->m[k] + wb * bv->m[k] + wc * cv->m[k];
    }
}

/* Flat triangles: when the three vertices carry bit-identical varyings, every
 * fragment gets the same inputs, so the fragment shader runs once per triangle
 * instead of once per pixel (map polygon fills batch thousands of single-color
 * triangles into one draw; they are over half of a frame's fragments).
 * This holds only while the shader has no per-fragment input besides the
 * varyings: shade_getv resolves no gl_FragCoord / gl_PointCoord /
 * gl_FrontFacing. Whoever adds one of those must keep shaders that read it
 * off this path. EWEB_GL_FLATTRI=0 disables it (A/B). */
static int gl_flat_on(void) {
    static int v = -1;
    if(v < 0) { const char* e = getenv("EWEB_GL_FLATTRI"); v = !(e != NULL && !strcmp(e, "0")); }
    return v && !gl_dbg_on();   /* keep the per-fragment [glfrag] probes meaningful */
}
/* Returns 1 and fills `out` (laid out exactly like interp_vary's result) when
 * the triangle is flat. Matrices and -0/+0 mismatches take the general path. */
static int tri_flat_vary(const gl_vertout* a, const gl_vertout* b, const gl_vertout* c, gl_nv* out) {
    int n = a->nvary;
    if(n != b->nvary || n != c->nvary || n > GL_MAX_NAMEVAL) return 0;
    for(int i = 0; i < n; ++i) {
        const glsl_val* av = &a->vary[i].v;
        const glsl_val* bv = &b->vary[i].v;
        const glsl_val* cv = &c->vary[i].v;
        if(a->vary[i].name != b->vary[i].name || a->vary[i].name != c->vary[i].name) return 0;
        if(av->mat >= 2 || av->n != bv->n || av->n != cv->n) return 0;
        int k = (av->n < 4) ? av->n : 4;
        if(k < 0) return 0;
        if(memcmp(av->c, bv->c, (size_t)k * sizeof(float)) != 0 ||
           memcmp(av->c, cv->c, (size_t)k * sizeof(float)) != 0) return 0;
        gl_nv* o = &out[i];
        o->name = a->vary[i].name;
        o->v.n = av->n; o->v.mat = av->mat; o->v.samp = av->samp;
        for(int j = 0; j < 4; ++j) o->v.c[j] = (j < k) ? av->c[j] : 0.0f;
    }
    return 1;
}

static int gl_type_esz(int type);
static float gl_decode_elem(const uint8_t* p, int type, int normalized);
static void raster_triangle(gl_ctx* g, shade_ud* base, gl_vertout* v0, gl_vertout* v1, gl_vertout* v2) {
    /* Clip-stage guard: a real GPU drops primitives whose clip coords are
     * non-finite (e.g. line-shader center vertices with a_normal=(0,0) make
     * 0*inf=NaN in the extrude term). Without this, NaN barycentrics fail
     * every `< 0` test (NaN compares false) and the degenerate triangle
     * paints a long sliver across the bbox of its finite vertices - the
     * "random straight chords" web over the road network. */
    const float* ca = v0->clip; const float* cb = v1->clip; const float* cc = v2->clip;
    if(!isfinite(ca[0]) || !isfinite(ca[1]) || !isfinite(ca[3]) ||
       !isfinite(cb[0]) || !isfinite(cb[1]) || !isfinite(cb[3]) ||
       !isfinite(cc[0]) || !isfinite(cc[1]) || !isfinite(cc[3])) return;
    float w0 = v0->clip[3], w1 = v1->clip[3], w2 = v2->clip[3];
    if(w0 == 0) w0 = 1; if(w1 == 0) w1 = 1; if(w2 == 0) w2 = 1;
    /* perspective divide -> NDC -> viewport (flip Y: framebuffer row 0 = top) */
    float sx0 = g->vp_x + (v0->clip[0] / w0 * 0.5f + 0.5f) * g->vp_w;
    float sy0 = g->vp_y + (1.0f - (v0->clip[1] / w0 * 0.5f + 0.5f)) * g->vp_h;
    float sx1 = g->vp_x + (v1->clip[0] / w1 * 0.5f + 0.5f) * g->vp_w;
    float sy1 = g->vp_y + (1.0f - (v1->clip[1] / w1 * 0.5f + 0.5f)) * g->vp_h;
    float sx2 = g->vp_x + (v2->clip[0] / w2 * 0.5f + 0.5f) * g->vp_w;
    float sy2 = g->vp_y + (1.0f - (v2->clip[1] / w2 * 0.5f + 0.5f)) * g->vp_h;

    float minx = sx0 < sx1 ? (sx0 < sx2 ? sx0 : sx2) : (sx1 < sx2 ? sx1 : sx2);
    float maxx = sx0 > sx1 ? (sx0 > sx2 ? sx0 : sx2) : (sx1 > sx2 ? sx1 : sx2);
    float miny = sy0 < sy1 ? (sy0 < sy2 ? sy0 : sy2) : (sy1 < sy2 ? sy1 : sy2);
    float maxy = sy0 > sy1 ? (sy0 > sy2 ? sy0 : sy2) : (sy1 > sy2 ? sy1 : sy2);
    int x0i = (int)floorf(minx), x1i = (int)ceilf(maxx);
    int y0i = (int)floorf(miny), y1i = (int)ceilf(maxy);
    int tw = 0, th = 0;
    gl_target(g, &tw, &th, NULL);   /* clip against the active render target */
    if(x0i < 0) x0i = 0; if(y0i < 0) y0i = 0;
    if(x1i > tw - 1) x1i = tw - 1; if(y1i > th - 1) y1i = th - 1;
    if(base->band != NULL) {   /* this thread's rows only */
        if(y0i < base->band->y0) y0i = base->band->y0;
        if(y1i > base->band->y1) y1i = base->band->y1;
        if(y0i > y1i) return;
    }

    float denom = (sy1 - sy2) * (sx0 - sx2) + (sx2 - sx1) * (sy0 - sy2);
    if(fabsf(denom) < 1e-20f) return;   /* degenerate */
    float inv = 1.0f / denom;
    if(gl_dbg_on()) {   /* sliver probe: big bbox, tiny area = the "chords" */
        static int sl_n = 0;
        int sl_line = 0;
        for(int loc = 0; loc < g->program->nattr; ++loc)
            if(g->program->attr_name[loc] && !strcmp(g->program->attr_name[loc], "a_normal")) { sl_line = 1; break; }
        float bw = maxx - minx, bh = maxy - miny;
        if(sl_line && sl_n < 30 && bw > 120 && bh > 4 &&
           fabsf(denom) * 0.5f < bw * bh * 0.004f) {
            fprintf(stderr, "[glsli] prog=%p bbox=%.0fx%.0f area=%.1f "
                    "s0=%.1f,%.1f s1=%.1f,%.1f s2=%.1f,%.1f "
                    "c0=%.4g,%.4g,%.4g c1=%.4g,%.4g,%.4g c2=%.4g,%.4g,%.4g\n",
                    (void*)base->prog, bw, bh, fabsf(denom) * 0.5f,
                    sx0, sy0, sx1, sy1, sx2, sy2,
                    ca[0], ca[1], ca[3], cb[0], cb[1], cb[3], cc[0], cc[1], cc[3]);
            /* raw attribute bytes at each vertex's element index: tells an
             * index/binding mismatch apart from a VS math error. */
            gl_vertout* sv[3] = { v0, v1, v2 };
            for(int k = 0; k < 3; ++k) {
                int idx = sv[k]->dbg_idx;
                float pp[4] = {0,0,0,0}, nn[4] = {0,0,0,0}, dd[4] = {0,0,0,0};
                for(int loc = 0; loc < GL_MAX_ATTRIBS; ++loc) {
                    gl_attrib* at = &g->attrib[loc];
                    if(!at->enabled || at->buffer == NULL || at->buffer->bdata == NULL) continue;
                    const char* an = (loc < g->program->nattr) ? g->program->attr_name[loc] : NULL;
                    if(an == NULL) continue;
                    int tesz = gl_type_esz(at->type);
                    int bs = at->stride ? at->stride : at->size * tesz;
                    float* dst = !strcmp(an, "a_pos") ? pp : !strcmp(an, "a_normal") ? nn :
                                 !strcmp(an, "a_data") ? dd : NULL;
                    if(dst == NULL) continue;
                    for(int c = 0; c < at->size && c < 4; ++c) {
                        int bi = at->offset + idx * bs + c * tesz;
                        if(bi >= 0 && bi + tesz <= at->buffer->nbytes)
                            dst[c] = gl_decode_elem(at->buffer->bdata + bi, at->type, at->normalized);
                    }
                }
                fprintf(stderr, "[glsli]   v%d idx=%d pos=%.6g,%.6g nrm=%.6g,%.6g data=%.6g,%.6g,%.6g,%.6g\n",
                        k, idx, pp[0], pp[1], nn[0], nn[1], dd[0], dd[1], dd[2], dd[3]);
            }
            /* Cross-check the index store: float mirror vs raw ushort bytes. */
            gl_buffer* eb = g->element_buffer;
            if(eb != NULL && eb->bdata != NULL) {
                fprintf(stderr, "[glsli]   eidx:");
                for(int k = 0; k < 3; ++k) {
                    int ei = sv[k]->dbg_ei;
                    int fv = (ei >= 0 && ei < eb->nf) ? (int)eb->fdata[ei] : -1;
                    int bv = -1;
                    if(ei >= 0 && ei * 2 + 2 <= eb->nbytes) { uint16_t u; memcpy(&u, eb->bdata + ei * 2, 2); bv = u; }
                    fprintf(stderr, " ei=%d f=%d b=%d%s", ei, fv, bv, (fv != bv) ? " MISMATCH" : "");
                }
                fprintf(stderr, "\n[glsli]   nbr idx:");
                int ei0 = sv[0]->dbg_ei;
                for(int j = -2; j <= 8; ++j) { int ei = ei0 + j; if(ei >= 0 && ei < eb->nf) fprintf(stderr, " %d", (int)eb->fdata[ei]); }
                fprintf(stderr, "\n");
            }
            {   /* cull / winding state for this needle */
                float area = (sx1 - sx0) * (sy2 - sy0) - (sx2 - sx0) * (sy1 - sy0);
                int ccw = area < 0;
                int front = (g->front_face == GL_CCW) ? ccw : !ccw;
                int skip = g->cull_enabled && ((g->cull_mode == GL_BACK && !front) || (g->cull_mode == GL_FRONT && front));
                fprintf(stderr, "[glsli]   cull en=%d mode=%d ff=%d area=%.1f front=%d skip=%d blend=%d\n",
                        g->cull_enabled, g->cull_mode, g->front_face, area, front, skip, g->blend_enabled);
            }
            {   /* centroid dry-run: the alpha the FS actually emits here */
                float area2 = (sx1 - sx0) * (sy2 - sy0) - (sx2 - sx0) * (sy1 - sy0);
                int front2 = (g->front_face == GL_CCW) ? (area2 < 0) : (area2 >= 0);
                int skip2 = g->cull_enabled && ((g->cull_mode == GL_BACK && !front2) || (g->cull_mode == GL_FRONT && front2));
                if(!skip2 && base->prog && base->prog->fs && base->prog->fs->prog) {
                gl_nv cv[GL_MAX_NAMEVAL]; int cn = 0;
                interp_vary(v0, v1, v2, 1.0f/3, 1.0f/3, 1.0f/3, cv, &cn);
                shade_ud s; memset(&s, 0, sizeof(s));
                s.gl = g; s.prog = base->prog; s.in = cv; s.nin = cn; s.out = NULL; s.fragcolor.n = 4;
                int rc = glsl_run_ex2(base->prog->fs->prog, &s, shade_getv, shade_setv, shade_sample, shade_sample_fast);
                fprintf(stderr, "[glsli]   centroid rc=%d have=%d out=%.4g,%.4g,%.4g,%.4g in:",
                        rc, s.have_frag, s.fragcolor.c[0], s.fragcolor.c[1], s.fragcolor.c[2], s.fragcolor.c[3]);
                for(int i = 0; i < cn && i < 8; ++i) {
                    fprintf(stderr, " %s=", cv[i].name ? cv[i].name : "?");
                    for(int k = 0; k < cv[i].v.n && k < 4; ++k)
                        fprintf(stderr, "%.4g%s", cv[i].v.c[k], (k + 1 < cv[i].v.n && k < 3) ? "," : "");
                }
                fprintf(stderr, "\n");
                {   /* depth state at the needle centroid */
                    int tw2 = 0, th2 = 0; float* db2 = NULL;
                    gl_target(g, &tw2, &th2, &db2);
                    int cx2 = (int)((sx0 + sx1 + sx2) / 3.0f), cy2 = (int)((sy0 + sy1 + sy2) / 3.0f);
                    float i0 = 1.0f / w0, i1 = 1.0f / w1, i2 = 1.0f / w2;
                    float iw = (i0 + i1 + i2) / 3.0f;
                    float zow = (v0->clip[2] * i0 + v1->clip[2] * i1 + v2->clip[2] * i2) / 3.0f;
                    float ndcz = (iw != 0) ? zow / iw : 0;
                    float dzc = g->depth_near + (ndcz * 0.5f + 0.5f) * (g->depth_far - g->depth_near);
                    float bv = (db2 && cx2 >= 0 && cy2 >= 0 && cx2 < tw2 && cy2 < th2) ? db2[cy2 * tw2 + cx2] : -1;
                    fprintf(stderr, "[glsli]   depth en=%d func=%d dz=%.4g buf=%.4g clipz=%.4g,%.4g,%.4g\n",
                            g->depth_test_enabled, g->depth_func, dzc, bv,
                            v0->clip[2], v1->clip[2], v2->clip[2]);
                }
                }
            }
            sl_n++;
        }
    }

    /* back-face culling: the screen-space signed area is constant per triangle.
     * Screen Y is DOWN (framebuffer row 0 = top) while GL winding is defined in
     * window coords with Y UP, so a GL-CCW (front) triangle has NEGATIVE screen
     * area. Reading the sign the other way culled every front face - baidu
     * mapgl enables CULL_FACE with the default CCW/BACK and drew nothing. */
    int cull_skip = 0;
    if(g->cull_enabled) {
        float area = (sx1 - sx0) * (sy2 - sy0) - (sx2 - sx0) * (sy1 - sy0);
        int ccw = area < 0;
        int front = (g->front_face == GL_CCW) ? ccw : !ccw;
        cull_skip = (g->cull_mode == GL_BACK && !front) ||
                    (g->cull_mode == GL_FRONT && front);
    }
    if(cull_skip) return;   /* constant per triangle: no fragment can pass */

    gl_nv vary[GL_MAX_NAMEVAL];
    shade_ud flat;
    if(!base->fast && gl_flat_on() && base->prog != NULL && base->prog->fs != NULL &&
       base->prog->fs->prog != NULL && x0i <= x1i && y0i <= y1i &&
       tri_flat_vary(v0, v1, v2, vary)) {
        shade_ud s; memset(&s, 0, sizeof(s));
        s.gl = g; s.prog = base->prog; s.in = vary; s.nin = v0->nvary; s.out = NULL;
        s.band = base->band;
        s.fragcolor.n = 4;
        int rc = glsl_run_ex3(base->prog->fs->prog, &s, shade_getv, shade_setv, shade_sample, shade_sample_fast,
                              base->band != NULL ? &base->band->tc : NULL);
        if(rc == 0 || !s.have_frag) return;   /* discarded for every fragment */
        flat = *base;
        flat.fast = 1;
        flat.fast_col = pack_rgba(s.fragcolor.c[0], s.fragcolor.c[1],
                                  s.fragcolor.c[2], (s.fragcolor.n >= 4) ? s.fragcolor.c[3] : 1.0f);
        base = &flat;
    }
    int do_depth = gl_depth_on() && g->depth_test_enabled;
    float iw0 = 1.0f / w0, iw1 = 1.0f / w1, iw2 = 1.0f / w2;
    float zw0 = v0->clip[2] * iw0, zw1 = v1->clip[2] * iw1, zw2 = v2->clip[2] * iw2;
    float dr = g->depth_far - g->depth_near;
    for(int py = y0i; py <= y1i; ++py) {
        for(int px = x0i; px <= x1i; ++px) {
            float pcx = px + 0.5f, pcy = py + 0.5f;
            float wa = ((sy1 - sy2) * (pcx - sx2) + (sx2 - sx1) * (pcy - sy2)) * inv;
            float wb = ((sy2 - sy0) * (pcx - sx2) + (sx0 - sx2) * (pcy - sy2)) * inv;
            float wc = 1.0f - wa - wb;
            if(wa < 0 || wb < 0 || wc < 0) continue;
            int nv = 0;
            if(!base->fast)   /* constant color needs no varyings */
                interp_vary(v0, v1, v2, wa, wb, wc, vary, &nv);
            float dz = 0.0f;
            if(do_depth) {   /* perspective-correct window depth */
                float iw = wa * iw0 + wb * iw1 + wc * iw2;
                float zow = wa * iw0 * zw0 + wb * iw1 * zw1 + wc * iw2 * zw2;
                float ndcz = (iw != 0.0f) ? zow / iw : 0.0f;
                dz = g->depth_near + (ndcz * 0.5f + 0.5f) * dr;
            }
            shade_fragment(g, base, vary, nv, px, py, dz);
        }
    }
}

static void raster_line(gl_ctx* g, shade_ud* base, gl_vertout* a, gl_vertout* b) {
    if(!isfinite(a->clip[0]) || !isfinite(a->clip[1]) || !isfinite(a->clip[3]) ||
       !isfinite(b->clip[0]) || !isfinite(b->clip[1]) || !isfinite(b->clip[3])) return;
    float wa = a->clip[3] ? a->clip[3] : 1, wb = b->clip[3] ? b->clip[3] : 1;
    float ax = g->vp_x + (a->clip[0] / wa * 0.5f + 0.5f) * g->vp_w;
    float ay = g->vp_y + (1.0f - (a->clip[1] / wa * 0.5f + 0.5f)) * g->vp_h;
    float bx = g->vp_x + (b->clip[0] / wb * 0.5f + 0.5f) * g->vp_w;
    float by = g->vp_y + (1.0f - (b->clip[1] / wb * 0.5f + 0.5f)) * g->vp_h;
    int steps = (int)(fabsf(bx - ax) > fabsf(by - ay) ? fabsf(bx - ax) : fabsf(by - ay));
    if(steps < 1) steps = 1;
    if(steps > 4096) steps = 4096;
    gl_nv vary[GL_MAX_NAMEVAL];
    int do_depth = gl_depth_on() && g->depth_test_enabled;
    float iwa = 1.0f / wa, iwb = 1.0f / wb;
    float zwa = a->clip[2] * iwa, zwb = b->clip[2] * iwb;
    float dr = g->depth_far - g->depth_near;
    for(int i = 0; i <= steps; ++i) {
        float t = (float)i / (float)steps;
        int px = (int)(ax + (bx - ax) * t + 0.5f);
        int py = (int)(ay + (by - ay) * t + 0.5f);
        if(base->band != NULL && (py < base->band->y0 || py > base->band->y1)) continue;
        int nv = 0;
        interp_vary(a, b, b, 1.0f - t, t, 0.0f, vary, &nv);
        float dz = 0.0f;
        if(do_depth) {
            float iw = (1.0f - t) * iwa + t * iwb;
            float zow = (1.0f - t) * iwa * zwa + t * iwb * zwb;
            float ndcz = (iw != 0.0f) ? zow / iw : 0.0f;
            dz = g->depth_near + (ndcz * 0.5f + 0.5f) * dr;
        }
        shade_fragment(g, base, vary, nv, px, py, dz);
    }
}

static void raster_point(gl_ctx* g, shade_ud* base, gl_vertout* v) {
    if(!isfinite(v->clip[0]) || !isfinite(v->clip[1]) || !isfinite(v->clip[3])) return;
    float wv = v->clip[3] ? v->clip[3] : 1;
    float sx = g->vp_x + (v->clip[0] / wv * 0.5f + 0.5f) * g->vp_w;
    float sy = g->vp_y + (1.0f - (v->clip[1] / wv * 0.5f + 0.5f)) * g->vp_h;
    int r = (int)(v->pointsize * 0.5f); if(r < 0) r = 0;
    int cx = (int)(sx + 0.5f), cy = (int)(sy + 0.5f);
    float dz = 0.0f;
    if(gl_depth_on() && g->depth_test_enabled) {
        float ndcz = v->clip[2] / wv;
        dz = g->depth_near + (ndcz * 0.5f + 0.5f) * (g->depth_far - g->depth_near);
    }
    for(int dy = -r; dy <= r; ++dy)
        for(int dx = -r; dx <= r; ++dx)
            shade_fragment(g, base, v->vary, v->nvary, cx + dx, cy + dy, dz);
}
/* ------------------------------------------------------------------ */
/* Vertex fetch + drawArrays                                           */
/* ------------------------------------------------------------------ */
static gl_ctx* this_ctx(var_t* env) {
    var_t* t = js_this(env);
    return (t != NULL) ? (gl_ctx*)t->value : NULL;
}

/* A plain JS object with Object.prototype (the canonical native idiom). */
static var_t* plain_obj(vm_t* vm) {
    return var_new_obj(vm, var_get_prototype(vm->builtin_vars.var_Object), NULL, NULL);
}

/* Run the vertex shader for logical vertex `idx`, filling `out`. Attribute
 * values are read from each enabled attrib slot's bound ARRAY_BUFFER using the
 * vertexAttribPointer layout (FLOAT path; stride/offset are in bytes).
 * `instance` is the current instance id (ANGLE_instanced_arrays): attributes
 * with a non-zero divisor advance once per `divisor` instances instead of
 * once per vertex. */
/* Byte width of a GL index type (drawElements offset interpretation). */
long gl_dbg_nw = 0, gl_dbg_nd = 0;   /* EWEB_GLDBG fragment write/discard counters */
int gl_dbg_samp_n = 0;               /* per-draw texture sample probe counter */
int gl_dbg_frag_n = 0;               /* per-draw fragment probe counter */
static const char* obj_class_name(var_t* v);
static int gl_index_esz(int type) {
    if(type == GL_UNSIGNED_BYTE) return 1;
    if(type == GL_UNSIGNED_INT) return 4;
    return 2;   /* UNSIGNED_SHORT is the default / most common */
}
/* Raw-byte index read for drawElements: the float mirror rounds uint32
 * values above 2^24, silently redirecting large (OES_element_index_uint)
 * index buffers to wrong vertices. Falls back to the mirror when the
 * buffer carries no byte store. */
static int gl_index_at(gl_buffer* eb, int ei, int type) {
    int esz = gl_index_esz(type);
    /* Byte-precise index read is the DEFAULT (the old EWEB_GL_BYTEIDX A/B gate
     * left the float mirror active in plain runs: uint32 indices above 2^24
     * round in the mirror and redirect the text/icon pass to wrong vertices,
     * drawing garbage quads / giant triangles). Keep the mirror only as a
     * fallback for buffers that carry no byte store. EWEB_GL_FLOATIDX=1 is a
     * temporary A/B kill-switch restoring the old mirror path. */
    static int floatidx = -1;
    if(floatidx < 0) floatidx = (getenv("EWEB_GL_FLOATIDX") != NULL) ? 1 : 0;
    if(!floatidx && eb->bdata != NULL && ei >= 0 && (int64_t)(ei + 1) * esz <= eb->nbytes) {
        const uint8_t* p = eb->bdata + (size_t)ei * esz;
        if(type == GL_UNSIGNED_BYTE) return p[0];
        if(type == GL_UNSIGNED_INT) { uint32_t v; memcpy(&v, p, 4); return (int)v; }
        uint16_t v; memcpy(&v, p, 2); return v;
    }
    return (ei >= 0 && ei < eb->nf) ? (int)eb->fdata[ei] : 0;
}
/* Byte width of a typed-array view's elements, from the hidden @@etype code
 * (class-name tags exist only on bridge classes, not on lang TypedArrays);
 * plain arrays and unknown views fall back to 4 (the float storage unit). */
static int gl_view_esz(var_t* d) {
    if(d == NULL || !var_is_typedarray(d)) return 4;
    int et = var_get_int(var_find_own_member_var(d, TA_ETYPE));
    switch(et) {
        case TA_INT8: case TA_UINT8: case TA_UINT8CLAMPED: return 1;
        case TA_INT16: case TA_UINT16: return 2;
        case TA_FLOAT64: case TA_BIGINT64: case TA_BIGUINT64: return 8;
        default: return 4;
    }
}
/* Borrow the raw bytes of an ArrayBuffer / TypedArray upload (the backing
 * store is shared and little-endian, matching GL's byte layout). The pointer
 * is only used for an immediate memcpy into the buffer's own byte store. */
static const uint8_t* gl_bytes(var_t* d, uint32_t* len) {
    *len = 0;
    if(d == NULL) return NULL;
    if(var_is_arraybuffer(d)) {
        *len = (uint32_t)d->size;
        return (const uint8_t*)d->value;
    }
    if(var_is_typedarray(d)) {
        var_t* buf = var_find_own_member_var(d, "buffer");
        if(buf == NULL || buf->value == NULL) return NULL;
        int64_t off = var_get_int64(var_find_own_member_var(d, "byteOffset"));
        int64_t bl  = var_get_int64(var_find_own_member_var(d, "byteLength"));
        if(off < 0 || bl < 0 || (uint64_t)off + (uint64_t)bl > (uint64_t)buf->size) return NULL;
        *len = (uint32_t)bl;
        return (const uint8_t*)buf->value + off;
    }
    return NULL;
}
/* Byte width of a vertex attribute's GL component type. */
static int gl_type_esz(int type) {
    if(type == GL_BYTE || type == GL_UNSIGNED_BYTE) return 1;
    if(type == GL_SHORT || type == GL_UNSIGNED_SHORT) return 2;
    return 4;   /* FLOAT / INT / UNSIGNED_INT / FIXED */
}
/* Decode one attribute component from raw bytes per vertexAttribPointer's
 * type + normalized (GLES2 spec: normalized maps the integer range to
 * [-1,1] / [0,1]; unnormalized integers convert straight to float). */
static float gl_decode_elem(const uint8_t* p, int type, int normalized) {
    switch(type) {
        case GL_BYTE: {
            int8_t v; memcpy(&v, p, 1);
            return normalized ? fmaxf((float)v / 127.0f, -1.0f) : (float)v;
        }
        case GL_UNSIGNED_BYTE:
            return normalized ? (float)p[0] / 255.0f : (float)p[0];
        case GL_SHORT: {
            int16_t v; memcpy(&v, p, 2);
            return normalized ? fmaxf((float)v / 32767.0f, -1.0f) : (float)v;
        }
        case GL_UNSIGNED_SHORT: {
            uint16_t v; memcpy(&v, p, 2);
            return normalized ? (float)v / 65535.0f : (float)v;
        }
        case GL_INT: {
            int32_t v; memcpy(&v, p, 4);
            return normalized ? fmaxf((float)v / 2147483647.0f, -1.0f) : (float)v;
        }
        case GL_UNSIGNED_INT: {
            uint32_t v; memcpy(&v, p, 4);
            return normalized ? (float)v / 4294967295.0f : (float)v;
        }
        case GL_FIXED: {
            int32_t v; memcpy(&v, p, 4);
            return (float)v / 65536.0f;
        }
        default: {
            float v; memcpy(&v, p, 4);
            return v;
        }
    }
}
static void fetch_vertex(gl_ctx* g, gl_program* p, int idx, int instance, gl_vertout* out) {
    /* PERF: header only - vary[] entries past nvary are never read, and the
     * slot is an arena reservation that commit trims to what was written. */
    out->clip[0] = out->clip[1] = out->clip[2] = 0.0f; out->clip[3] = 1.0f;
    out->pointsize = 1.0f; out->nvary = 0; out->dbg_idx = 0; out->dbg_ei = 0;
    gl_nv in[GL_MAX_NAMEVAL]; int nin = 0;
    for(int loc = 0; loc < GL_MAX_ATTRIBS; ++loc) {
        gl_attrib* at = &g->attrib[loc];
        if(!at->enabled || at->buffer == NULL) continue;
        if(loc >= p->nattr || p->attr_name[loc] == NULL) continue;
        int esz = at->buffer->esz > 0 ? at->buffer->esz : 4;
        int fstride = at->stride ? at->stride / esz : at->size;   /* elems per vertex */
        int foff = at->offset / esz;
        int vi = (at->divisor > 0) ? instance / at->divisor : idx;
        /* Each location owns a distinct reflected name, so the table is a
         * plain append written in place (m[] is only read when mat >= 2). */
        in[nin].name = p->attr_name[loc];
        glsl_val* v = &in[nin].v;
        nin++;
        v->n = at->size; v->mat = 0; v->samp = 0;
        v->c[0] = v->c[1] = v->c[2] = v->c[3] = 0.0f;
        if(at->type != GL_FLOAT && at->buffer->bdata != NULL) {
            /* Mixed-type interleaved buffer: decode the raw bytes per the
             * pointer's component type (the float store cannot represent
             * e.g. ubyte4 color packed between float3 pos and float layer). */
            int tesz = gl_type_esz(at->type);
            int bstride = at->stride ? at->stride : at->size * tesz;
            for(int c = 0; c < at->size && c < 4; ++c) {
                int bi = at->offset + vi * bstride + c * tesz;
                v->c[c] = (bi >= 0 && bi + tesz <= at->buffer->nbytes)
                        ? gl_decode_elem(at->buffer->bdata + bi, at->type, at->normalized)
                        : 0.0f;
            }
        } else {
            for(int c = 0; c < at->size && c < 4; ++c) {
                int fi = foff + vi * fstride + c;
                v->c[c] = (fi >= 0 && fi < at->buffer->nf) ? at->buffer->fdata[fi] : 0.0f;
            }
        }
    }
    shade_ud s; memset(&s, 0, sizeof(s));
    s.gl = g; s.prog = p; s.in = in; s.nin = nin; s.out = out;
    if(p->vs && p->vs->prog) glsl_run_ex(p->vs->prog, &s, shade_getv, shade_setv, shade_sample);
}
/* Shade one vertex into the per-draw arena (NULL only on OOM). */
static gl_vertout* fetch_vertex_a(gl_ctx* g, gl_program* p, int idx, int instance) {
    gl_vertout* o = varena_reserve();
    if(o == NULL) return NULL;
    fetch_vertex(g, p, idx, instance, o);
    varena_commit(o);
    return o;
}

/* ------------------------------------------------------------------ */
/* Primitive assembly                                                  */
/* ------------------------------------------------------------------ */
/* Number of primitives `count` vertices assemble into (<= 0: none). */
static int prim_count(int mode, int count) {
    switch(mode) {
        case GL_POINTS:         return count;
        case GL_LINES:          return count / 2;
        case GL_LINE_STRIP:     return count - 1;
        case GL_LINE_LOOP:      return count;
        case GL_TRIANGLES:      return count / 3;
        case GL_TRIANGLE_STRIP:
        case GL_TRIANGLE_FAN:   return count - 2;
        default:                return 0;
    }
}
/* Vertices of primitive k in raster order; returns how many (1 point, 2 line,
 * 3 triangle, 0 unknown mode). */
static int prim_verts(int mode, gl_vertout** v, int count, int k, gl_vertout* pv[3]) {
    switch(mode) {
        case GL_POINTS:     pv[0] = v[k]; return 1;
        case GL_LINES:      pv[0] = v[2*k]; pv[1] = v[2*k+1]; return 2;
        case GL_LINE_STRIP: pv[0] = v[k]; pv[1] = v[k+1]; return 2;
        case GL_LINE_LOOP:  pv[0] = v[k]; pv[1] = v[(k+1) % count]; return 2;
        case GL_TRIANGLES:  pv[0] = v[3*k]; pv[1] = v[3*k+1]; pv[2] = v[3*k+2]; return 3;
        case GL_TRIANGLE_STRIP:
            if(k & 1) { pv[0] = v[k+1]; pv[1] = v[k]; }
            else      { pv[0] = v[k];   pv[1] = v[k+1]; }
            pv[2] = v[k+2];
            return 3;
        case GL_TRIANGLE_FAN: pv[0] = v[0]; pv[1] = v[k+1]; pv[2] = v[k+2]; return 3;
        default: return 0;
    }
}
static void raster_prim(gl_ctx* g, shade_ud* base, int mode, gl_vertout** v, int count, int k) {
    gl_vertout* pv[3];
    switch(prim_verts(mode, v, count, k, pv)) {
        case 1: raster_point(g, base, pv[0]); break;
        case 2: raster_line(g, base, pv[0], pv[1]); break;
        case 3: raster_triangle(g, base, pv[0], pv[1], pv[2]); break;
        default: break;
    }
}

/* ------------------------------------------------------------------ */
/* Band-parallel rasterization                                         */
/* ------------------------------------------------------------------ */
/* A draw's rows are cut into horizontal bands that the raster threads claim
 * from an atomic cursor. Every band walks ALL primitives in submission order
 * and writes only its own rows (raster_* clip against shade_ud.band), so each
 * pixel still receives the primitives in the original order and the result is
 * bit-identical to the single-threaded walk, blending included. Shaders,
 * uniforms, textures and the vertex arena are read-only during a draw; what a
 * fragment does write besides its own pixel goes to the thread's gl_band.
 * EWEB_GL_THREADS=n sets the thread count (1 = off; default min(cores, 8));
 * EWEB_GL_MT_MINPX the estimated fragment count below which a draw stays on
 * the calling thread. */
#define GL_MT_MAX      16
#define GL_MT_MAXBANDS 64

static struct {
    int nthreads;                /* 0 = unresolved, 1 = single-threaded */
    long minpx;
    pthread_mutex_t mtx;
    pthread_cond_t  cv_work, cv_done;
    unsigned long seq;           /* bumped per job */
    int open;                    /* the job still accepts joiners */
    int running;                 /* workers inside the job */
    /* the job: written by the launcher before it opens, stable until every
     * worker has left */
    gl_ctx* g; int mode; gl_vertout** v; int count, np;
    const int* rows;             /* np pairs: first/last row of each primitive */
    shade_ud base;
    int ymin, nrows, nb;
    int next;                    /* band cursor (atomic) */
    int* rowbuf; int rowcap;     /* plan scratch, reused across draws */
} g_mt = { .mtx = PTHREAD_MUTEX_INITIALIZER,
           .cv_work = PTHREAD_COND_INITIALIZER, .cv_done = PTHREAD_COND_INITIALIZER };
static gl_band g_bands[GL_MT_MAX];   /* [0] = the launching thread */

/* Claim and rasterize bands until none are left. */
static void gl_mt_bands(gl_band* bd) {
    memset(bd->nvcache, 0, sizeof(bd->nvcache));
    shade_ud base = g_mt.base;
    base.band = bd;
    const int* rows = g_mt.rows;
    for(;;) {
        int b = __atomic_fetch_add(&g_mt.next, 1, __ATOMIC_RELAXED);
        if(b >= g_mt.nb) break;
        bd->y0 = g_mt.ymin + (int)((long long)b * g_mt.nrows / g_mt.nb);
        bd->y1 = g_mt.ymin + (int)((long long)(b + 1) * g_mt.nrows / g_mt.nb) - 1;
        for(int k = 0; k < g_mt.np; ++k) {
            if(rows[2*k] > bd->y1 || rows[2*k+1] < bd->y0) continue;
            raster_prim(g_mt.g, &base, g_mt.mode, g_mt.v, g_mt.count, k);
        }
    }
}

static void* gl_mt_worker(void* arg) {
    gl_band* bd = (gl_band*)arg;
#ifdef __APPLE__
    /* interactive rendering: do not let the scheduler park us on efficiency cores */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    unsigned long seen = 0;
    pthread_mutex_lock(&g_mt.mtx);
    for(;;) {
        if(g_mt.seq != seen && g_mt.open) {
            seen = g_mt.seq;
            g_mt.running++;
            pthread_mutex_unlock(&g_mt.mtx);
            gl_mt_bands(bd);
            pthread_mutex_lock(&g_mt.mtx);
            if(--g_mt.running == 0) pthread_cond_signal(&g_mt.cv_done);
            continue;
        }
        seen = g_mt.seq;   /* woke after the launcher closed the job: skip it */
        pthread_cond_wait(&g_mt.cv_work, &g_mt.mtx);
    }
    return NULL;
}

/* Thread count, starting the workers on first use (they live for the process
 * and sleep between draws). Fewer may start than asked; 1 = no workers. */
static int gl_mt_threads(void) {
    if(g_mt.nthreads != 0) return g_mt.nthreads;
    int n = 1;
    const char* e = getenv("EWEB_GL_THREADS");
    if(e != NULL) n = atoi(e);
    else {
#ifdef _SC_NPROCESSORS_ONLN
        long sc = sysconf(_SC_NPROCESSORS_ONLN);
        n = (sc > 8) ? 8 : (int)sc;
#endif
    }
    if(n > GL_MT_MAX) n = GL_MT_MAX;
    e = getenv("EWEB_GL_MT_MINPX");
    g_mt.minpx = (e != NULL) ? atol(e) : 4096;
    int made = 1;
    if(n > 1) {
        glsl_tctx_init(&g_bands[0].tc, 0);
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        /* a fragment run keeps the bytecode VM state (~100KB) on the stack */
        pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
        for(; made < n; ++made) {
            pthread_t tid;
            glsl_tctx_init(&g_bands[made].tc, (unsigned)made);
            if(pthread_create(&tid, &attr, gl_mt_worker, &g_bands[made]) != 0) break;
        }
        pthread_attr_destroy(&attr);
    }
    g_mt.nthreads = made;
    return made;
}

/* Rows primitive k can touch and a rough fragment count. The row range only
 * decides which bands look at the primitive, so it is a widened superset of
 * what raster_* derive from the same vertices (exact clipping happens there).
 * Returns 0 when the primitive cannot produce a fragment. */
static int prim_rows(const gl_ctx* g, int tw, int th, int mode, gl_vertout** v, int count, int k,
                     int* r0, int* r1, long* est) {
    gl_vertout* pv[3];
    int n = prim_verts(mode, v, count, k, pv);
    if(n == 0) return 0;
    float xlo = 0, xhi = 0, ylo = 0, yhi = 0;
    int wild = 0;   /* coordinates too large for the fixed slack below */
    for(int i = 0; i < n; ++i) {
        const float* c = pv[i]->clip;
        if(!isfinite(c[0]) || !isfinite(c[1]) || !isfinite(c[3])) return 0;   /* raster_* drop it */
        float w = c[3] ? c[3] : 1;
        float sx = g->vp_x + (c[0] / w * 0.5f + 0.5f) * g->vp_w;
        float sy = g->vp_y + (1.0f - (c[1] / w * 0.5f + 0.5f)) * g->vp_h;
        if(!(fabsf(sx) < 1e6f) || !(fabsf(sy) < 1e6f)) wild = 1;
        if(i == 0) { xlo = xhi = sx; ylo = yhi = sy; }
        else {
            if(sx < xlo) xlo = sx; if(sx > xhi) xhi = sx;
            if(sy < ylo) ylo = sy; if(sy > yhi) yhi = sy;
        }
    }
    if(n == 1 && !(fabsf(pv[0]->pointsize) < 1e5f)) wild = 1;
    if(wild) { *r0 = 0; *r1 = th - 1; *est = (long)tw * th; return 1; }
    int x0 = (int)floorf(xlo), x1 = (int)ceilf(xhi);
    int y0 = (int)floorf(ylo) - 2, y1 = (int)ceilf(yhi) + 2;
    if(n == 1) {
        int r = (int)(pv[0]->pointsize * 0.5f);
        if(r < 0) r = 0;
        y0 -= r; y1 += r;
        *est = (long)(2 * r + 1) * (2 * r + 1);
    } else if(n == 2) {
        int steps = (x1 - x0 > y1 - y0) ? x1 - x0 : y1 - y0;
        *est = (steps > 4096) ? 4096 : steps + 1;
    } else {
        if(x1 + 2 < 0 || x0 - 2 > tw - 1) return 0;
        int cx0 = x0 < 0 ? 0 : x0, cx1 = x1 > tw - 1 ? tw - 1 : x1;
        int cy0 = y0 < 0 ? 0 : y0, cy1 = y1 > th - 1 ? th - 1 : y1;
        *est = (cx0 <= cx1 && cy0 <= cy1) ? ((long)(cx1 - cx0 + 1) * (cy1 - cy0 + 1)) / 2 : 0;
    }
    if(y0 < 0) y0 = 0;
    if(y1 > th - 1) y1 = th - 1;
    if(y0 > y1) return 0;
    *r0 = y0; *r1 = y1;
    return 1;
}

/* Decide whether this draw is worth splitting and lay the job out in g_mt.
 * Returns 0 to keep it on the calling thread. */
static int gl_mt_plan(gl_ctx* g, const shade_ud* base, int mode, gl_vertout** v, int count, int np) {
    int nt = gl_mt_threads();
    /* The debug probes keep process-wide counters and tables. */
    if(nt <= 1 || np <= 0 || gl_dbg_on() || gl_nvdbg_on()) return 0;
    if(!base->fast) {
        gl_program* p = base->prog;
        if(p == NULL || p->fs == NULL || p->fs->prog == NULL || !glsl_mt_safe(p->fs->prog)) return 0;
    }
    int tw = 0, th = 0;
    gl_target(g, &tw, &th, NULL);   /* also sizes a fresh FBO store before any thread looks */
    if(tw <= 0 || th <= 0) return 0;
    (void)gl_perf_level(); (void)gl_depth_on(); (void)gl_flat_on();   /* resolve the gates here */
    if(np > g_mt.rowcap) {
        int* nr = (int*)realloc(g_mt.rowbuf, (size_t)np * 2 * sizeof(int));
        if(nr == NULL) return 0;
        g_mt.rowbuf = nr; g_mt.rowcap = np;
    }
    int* rows = g_mt.rowbuf;
    long est = 0;
    int ymin = INT_MAX, ymax = -1;
    for(int k = 0; k < np; ++k) {
        int r0 = 0, r1 = 0; long e = 0;
        if(prim_rows(g, tw, th, mode, v, count, k, &r0, &r1, &e)) {
            rows[2*k] = r0; rows[2*k+1] = r1;
            est += e;
            if(r0 < ymin) ymin = r0;
            if(r1 > ymax) ymax = r1;
        } else {
            rows[2*k] = INT_MAX; rows[2*k+1] = -1;   /* intersects no band */
        }
    }
    /* a constant-color fragment is ~20x cheaper than a shaded one */
    if(ymax < ymin || est < (base->fast ? g_mt.minpx * 16 : g_mt.minpx)) return 0;
    int nrows = ymax - ymin + 1;
    /* more bands than threads: the cursor evens out uneven rows and cores */
    int nb = nt * 4;
    if(nb > nrows / 4) nb = nrows / 4;
    if(nb > GL_MT_MAXBANDS) nb = GL_MT_MAXBANDS;
    if(nb < 2) return 0;
    g_mt.g = g; g_mt.mode = mode; g_mt.v = v; g_mt.count = count; g_mt.np = np;
    g_mt.rows = rows; g_mt.base = *base;
    g_mt.ymin = ymin; g_mt.nrows = nrows; g_mt.nb = nb;
    g_mt.next = 0;
    for(int i = 0; i < nt; ++i) {
        gl_band* bd = &g_bands[i];
        bd->px = bd->nw = bd->nd = 0;
        bd->dx0 = bd->dy0 = INT_MAX; bd->dx1 = bd->dy1 = -1;
    }
    return 1;
}

/* Run the planned job on the workers plus the calling thread, then fold the
 * per-thread counters and dirty rects back. A worker that wakes too late
 * simply finds the job closed: the launcher never waits for a wake-up, only
 * for bands that are actually in progress. */
static void gl_mt_run(gl_ctx* g) {
    pthread_mutex_lock(&g_mt.mtx);
    g_mt.seq++;
    g_mt.open = 1;
    pthread_cond_broadcast(&g_mt.cv_work);
    pthread_mutex_unlock(&g_mt.mtx);
    gl_mt_bands(&g_bands[0]);
    pthread_mutex_lock(&g_mt.mtx);
    g_mt.open = 0;
    while(g_mt.running > 0) pthread_cond_wait(&g_mt.cv_done, &g_mt.mtx);
    pthread_mutex_unlock(&g_mt.mtx);
    for(int i = 0; i < g_mt.nthreads; ++i) {
        gl_band* bd = &g_bands[i];
        g_perf_px += bd->px; gl_dbg_nw += bd->nw; gl_dbg_nd += bd->nd;
        if(bd->dx0 > bd->dx1) continue;
        if(bd->dx0 < g->dx0) g->dx0 = bd->dx0;
        if(bd->dy0 < g->dy0) g->dy0 = bd->dy0;
        if(bd->dx1 > g->dx1) g->dx1 = bd->dx1;
        if(bd->dy1 > g->dy1) g->dy1 = bd->dy1;
        g->flush_pending = 1;
    }
}

/* Rasterize an already-fetched vertex array according to the primitive mode
 * (shared by the plain and instanced draw paths). */
static void rasterize_verts(gl_ctx* g, int mode, gl_vertout** v, int count) {
    shade_ud base; memset(&base, 0, sizeof(base));
    base.gl = g; base.prog = g->program;
    /* Arm the solid-color fast path when the fragment shader provably outputs
     * one uniform color for every fragment. With the trailing alpha-only if
     * (AMap fog) the branch must be dead: its guard is `u_skyHeight < 1.0`,
     * so require the guard uniform present and >= 1, else run the shader. */
    {
        gl_program* p = g->program;
        if(p != NULL && p->frag_solid_uname[0] != 0) {
            int ok = 1;
            if(p->frag_solid_if) {
                gl_uniform* guard = prog_find_uniform(p, "u_skyHeight");
                ok = (guard != NULL && guard->c[0] >= 1.0f);
            }
            if(ok) {
                gl_uniform* uc = prog_find_uniform(p, p->frag_solid_uname);
                float r = 0, gg = 0, b = 0, a = 0;
                if(uc != NULL) {
                    r = uc->c[0]; gg = uc->c[1]; b = uc->c[2];
                    a = (uc->n >= 4) ? uc->c[3] : 1.0f;
                }
                base.fast = 1;
                base.fast_col = pack_rgba(r, gg, b, a);
            }
            if(gl_dbg_on()) {
                static int arm_n = 0;
                if(arm_n < 20) {
                    gl_uniform* guard = prog_find_uniform(p, "u_skyHeight");
                    fprintf(stderr, "[glarm] solid=%s if=%d guard=%g fast=%d\n",
                            p->frag_solid_uname, p->frag_solid_if,
                            guard ? (double)guard->c[0] : -999.0, base.fast);
                }
                arm_n++;
            }
        }
    }
    long long rt0 = perf_now_us();
    long px0 = g_perf_px;
    int np = prim_count(mode, count);
    int mt = gl_mt_plan(g, &base, mode, v, count, np);
    if(mt) gl_mt_run(g);
    else for(int k = 0; k < np; ++k) raster_prim(g, &base, mode, v, count, k);
    if(gl_perf_on()) {
        long long dus = perf_now_us() - rt0;
        g_perf_rast_us += dus;
        g_perf_draw_n++;
        if(gl_perf_level() >= 2) {
            const char* fsrc = (g->program && g->program->fs && g->program->fs->source)
                             ? g->program->fs->source : "?";
            gl_uniform* p8 = g->program ? prog_find_uniform(g->program, "uForRenderPNG8Text") : NULL;
            fprintf(stderr, "[gldraw] n=%ld mode=%d cnt=%d px=%ld us=%lld fast=%d mt=%d png8=%d fs=%.64s\n",
                    g_perf_draw_n, mode, count, g_perf_px - px0, dus, base.fast, mt ? g_mt.nb : 0,
                    p8 ? (int)p8->c[0] : -1, fsrc);
        }
        if(g_perf_draw_n % 100 == 0) gl_perf_report();
    }
}




static var_t* gl_drawArrays(vm_t* vm, var_t* env, void* data) {
    g_gl_work_seq++;
    (void)data;
    gl_ctx* g = this_ctx(env);
    int mode = js_arg_int(env, 0), first = js_arg_int(env, 1), count = js_arg_int(env, 2);
    if(g == NULL || g->program == NULL || !g->program->link_status) return NULL;
    if(count <= 0) return NULL;
    if(first < 0) first = 0;
    if(count > GL_MAX_VERTS) count = GL_MAX_VERTS;
    gl_vertout** v = (gl_vertout**)malloc((size_t)count * sizeof(gl_vertout*));
    if(v == NULL) return NULL;
    varena_reset();
    long long vt0 = perf_now_us();
    for(int i = 0; i < count; ++i) {
        v[i] = fetch_vertex_a(g, g->program, first + i, 0);
        if(v[i] == NULL) { free(v); varena_trim(); return NULL; }
        v[i]->dbg_idx = first + i;
    }
    if(gl_perf_on()) g_perf_vert_us += perf_now_us() - vt0;
    if(gl_dbg_on() && g->w > 1000 && count > 0) {
        static int fva_n = 0;
        if(fva_n < 14) {
            fprintf(stderr, "[glfv] da n=%d prog=%p\n", count, (void*)g->program);
            for(int loc = 0; loc < GL_MAX_ATTRIBS; ++loc) {
                gl_attrib* at = &g->attrib[loc];
                if(!at->enabled || at->buffer == NULL) continue;
                fprintf(stderr, "[glfv] attr%d name=%s type=%d size=%d stride=%d off=%d esz=%d nf=%d f0-3=%.6g,%.6g,%.6g,%.6g\n",
                        loc, (loc < g->program->nattr && g->program->attr_name[loc]) ? g->program->attr_name[loc] : "?",
                        at->type, at->size, at->stride, at->offset, at->buffer->esz, at->buffer->nf,
                        at->buffer->nf > 0 ? at->buffer->fdata[0] : 0.0f,
                        at->buffer->nf > 1 ? at->buffer->fdata[1] : 0.0f,
                        at->buffer->nf > 2 ? at->buffer->fdata[2] : 0.0f,
                        at->buffer->nf > 3 ? at->buffer->fdata[3] : 0.0f);
                if(at->type != GL_FLOAT && at->buffer->bdata != NULL) {
                    int tesz = gl_type_esz(at->type);
                    int bstride = at->stride ? at->stride : at->size * tesz;
                    fprintf(stderr, "[glfv]   decoded norm=%d v0=", at->normalized);
                    for(int c = 0; c < at->size && c < 4; ++c) {
                        int bi = at->offset + c * tesz;
                        float dv = (bi >= 0 && bi + tesz <= at->buffer->nbytes)
                                 ? gl_decode_elem(at->buffer->bdata + bi, at->type, at->normalized) : 0.0f;
                        fprintf(stderr, "%.6g%s", dv, (c + 1 < at->size && c < 3) ? "," : "");
                    }
                    fprintf(stderr, " (bstride=%d)\n", bstride);
                }
            }
            for(int i = 0; i < count && i < 6; ++i)
                fprintf(stderr, "[glfv]   v%d clip=%.5g,%.5g,%.5g,%.5g\n", i,
                        v[i]->clip[0], v[i]->clip[1], v[i]->clip[2], v[i]->clip[3]);
        }
        fva_n++;
    }
    long nw0 = gl_dbg_nw;
    gl_dbg_samp_n = 0;
    gl_dbg_frag_n = 0;
    rasterize_verts(g, mode, v, count);
    if(gl_dbg_on() && gl_dbg_nw == nw0 && count > 0) {
        static int z_n = 0;
        if(z_n < 6) {
            fprintf(stderr, "[glz] da n=%d prog=%p clip0=%.5g,%.5g,%.5g,%.5g\n",
                    count, (void*)g->program,
                    v[0]->clip[0], v[0]->clip[1], v[0]->clip[2], v[0]->clip[3]);
            for(int k = 0; k < v[0]->nvary && k < 6; ++k) {
                fprintf(stderr, "[glz]   vary %s=", v[0]->vary[k].name);
                for(int c = 0; c < v[0]->vary[k].v.n && c < 4; ++c)
                    fprintf(stderr, "%.6g%s", v[0]->vary[k].v.c[c],
                            (c + 1 < v[0]->vary[k].v.n && c < 3) ? "," : "");
                fprintf(stderr, "\n");
            }
            gl_uniform* uz = prog_find_uniform(g->program, "uCameraFar");
            gl_uniform* up = prog_find_uniform(g->program, "uPMatrix");
            fprintf(stderr, "[glz]   uCameraFar=%.6g uPMatrix0=%.6g,%.6g,%.6g,%.6g\n",
                    uz ? uz->c[0] : -1,
                    up ? up->c[0] : -1, up ? up->c[5] : -1,
                    up ? up->c[10] : -1, up ? up->c[15] : -1);
        }
        z_n++;
    }
    if(gl_dbg_on()) {
        static int ga_n = 0;
        if(ga_n < 120) {
            gl_uniform* uc = prog_find_uniform(g->program, "u_color");
            fprintf(stderr, "[glda] cv=%p fbo=%d mode=%d n=%d prog=%p nw=%ld blend=%d uc=%.3f,%.3f,%.3f,%.3f\n",
                    g->canvas, g->fbo != NULL, mode, count, (void*)g->program, gl_dbg_nw - nw0,
                    g->blend_enabled, uc ? uc->c[0] : -1, uc ? uc->c[1] : -1, uc ? uc->c[2] : -1, uc ? uc->c[3] : -1);
        }
        ga_n++;
    }
    free(v);
    varena_trim();
    if(g->fbo != NULL) gl_flush_fbo(g);   /* canvas push deferred to the sync hook */
    (void)vm;
    return NULL;   /* void */
}

static var_t* gl_drawElements(vm_t* vm, var_t* env, void* data) {
    g_gl_work_seq++;
    (void)data;
    gl_ctx* g = this_ctx(env);
    int mode = js_arg_int(env, 0), count = js_arg_int(env, 1);
    int ioff = js_arg_int(env, 3);   /* byte offset into the element buffer */
    if(gl_dbg_on()) {
        static int de_n = 0;
        if(g != NULL && de_n < 60) fprintf(stderr, "[glde] cv=%p fbo=%d mode=%d count=%d type=%d off=%d\n",
                              g->canvas, g->fbo != NULL, mode, count, js_arg_int(env, 2), ioff);
        de_n++;
    }
    if(g == NULL || g->program == NULL || !g->program->link_status) return NULL;
    gl_buffer* eb = g->element_buffer;
    if(eb == NULL || eb->fdata == NULL || count <= 0) return NULL;
    if(count > GL_MAX_VERTS) count = GL_MAX_VERTS;
    int itype = js_arg_int(env, 2);
    int start = ioff / gl_index_esz(itype);
    gl_vertout** v = (gl_vertout**)malloc((size_t)count * sizeof(gl_vertout*));
    if(v == NULL) return NULL;
    varena_reset();
    long long vt0 = perf_now_us();
    int dbg_line = 0;
    if(gl_dbg_on()) {
        for(int loc = 0; loc < g->program->nattr; ++loc)
            if(g->program->attr_name[loc] && !strcmp(g->program->attr_name[loc], "a_normal")) { dbg_line = 1; break; }
    }
    /* Shade each distinct index once: the vertex shader is a pure function of
     * the index within a draw, and indexed geometry shares most vertices
     * (line quads reuse 2 of 4, polygon fans far more). The index->vertex map
     * is skipped for sparse index ranges and under EWEB_GLDBG, whose probes
     * report per-position dbg_ei. EWEB_GL_VDEDUP=0 disables it (A/B). */
    static int vdedup = -1;
    if(vdedup < 0) { const char* e = getenv("EWEB_GL_VDEDUP"); vdedup = !(e != NULL && !strcmp(e, "0")); }
    gl_vertout** vmap = NULL;
    int imin = 0;
    if(vdedup && !gl_dbg_on()) {
        int lo = 0, hi = -1;
        for(int i = 0; i < count; ++i) {
            int ei = start + i;
            int idx = gl_index_at(eb, ei, itype);
            if(hi < lo) { lo = hi = idx; }
            else { if(idx < lo) lo = idx; if(idx > hi) hi = idx; }
        }
        long long range = (long long)hi - (long long)lo + 1;
        if(range > 0 && range <= 4LL * count + 4096) {
            vmap = (gl_vertout**)calloc((size_t)range, sizeof(gl_vertout*));
            imin = lo;
        }
    }
    static int ol_n = 0;
    for(int i = 0; i < count; ++i) {
        int ei = start + i;
        int idx = gl_index_at(eb, ei, itype);
        gl_vertout* o = (vmap != NULL) ? vmap[idx - imin] : NULL;
        if(o == NULL) {
            o = fetch_vertex_a(g, g->program, idx, 0);
            if(o == NULL) { free(vmap); free(v); varena_trim(); return NULL; }
            o->dbg_idx = idx;
            o->dbg_ei = ei;
            if(vmap != NULL) vmap[idx - imin] = o;
        }
        v[i] = o;
        if(dbg_line && ol_n < 24) {
            float w = v[i]->clip[3];
            float nx = v[i]->clip[0] / (w != 0 ? w : 1), ny = v[i]->clip[1] / (w != 0 ? w : 1);
            if(!isnan(nx) && !isnan(ny) && (fabsf(nx) > 2.5f || fabsf(ny) > 2.5f)) {
                float pp[2] = {0,0}, nn[2] = {0,0};
                for(int loc = 0; loc < GL_MAX_ATTRIBS; ++loc) {
                    gl_attrib* at = &g->attrib[loc];
                    if(!at->enabled || at->buffer == NULL || at->buffer->bdata == NULL) continue;
                    const char* an = (loc < g->program->nattr) ? g->program->attr_name[loc] : NULL;
                    if(an == NULL) continue;
                    int tesz = gl_type_esz(at->type);
                    int bs = at->stride ? at->stride : at->size * tesz;
                    float* dst = !strcmp(an, "a_pos") ? pp : !strcmp(an, "a_normal") ? nn : NULL;
                    if(dst == NULL) continue;
                    for(int c = 0; c < 2 && c < at->size; ++c) {
                        int bi = at->offset + idx * bs + c * tesz;
                        if(bi >= 0 && bi + tesz <= at->buffer->nbytes)
                            dst[c] = gl_decode_elem(at->buffer->bdata + bi, at->type, at->normalized);
                    }
                }
                fprintf(stderr, "[glol] i=%d idx=%d clip=%.6g,%.6g,%.6g,%.6g pos=%.6g,%.6g nrm=%.6g,%.6g\n",
                        i, idx, v[i]->clip[0], v[i]->clip[1], v[i]->clip[2], v[i]->clip[3],
                        pp[0], pp[1], nn[0], nn[1]);
                ol_n++;
            }
        }
    }
    free(vmap);
    if(gl_perf_on()) g_perf_vert_us += perf_now_us() - vt0;
    if(gl_dbg_on() && g->w > 1000 && count > 0) {
        static int fv_n = 0;
        int is_line = 0;
        for(int loc = 0; loc < g->program->nattr; ++loc)
            if(g->program->attr_name[loc] && !strcmp(g->program->attr_name[loc], "a_normal")) { is_line = 1; break; }
        static int lv_n = 0;
        if(fv_n < 14 || (is_line && lv_n < 8)) {
            if(is_line) lv_n++;
            fprintf(stderr, "[glfv] n=%d prog=%p mode=%d\n", count, (void*)g->program, mode);
            for(int loc = 0; loc < GL_MAX_ATTRIBS; ++loc) {
                gl_attrib* at = &g->attrib[loc];
                if(!at->enabled || at->buffer == NULL) continue;
                fprintf(stderr, "[glfv] attr%d name=%s type=%d size=%d stride=%d off=%d esz=%d nf=%d f0-3=%.6g,%.6g,%.6g,%.6g\n",
                        loc, (loc < g->program->nattr && g->program->attr_name[loc]) ? g->program->attr_name[loc] : "?",
                        at->type, at->size, at->stride, at->offset, at->buffer->esz, at->buffer->nf,
                        at->buffer->nf > 0 ? at->buffer->fdata[0] : 0.0f,
                        at->buffer->nf > 1 ? at->buffer->fdata[1] : 0.0f,
                        at->buffer->nf > 2 ? at->buffer->fdata[2] : 0.0f,
                        at->buffer->nf > 3 ? at->buffer->fdata[3] : 0.0f);
                if(at->type != GL_FLOAT && at->buffer->bdata != NULL) {
                    int tesz = gl_type_esz(at->type);
                    int bstride = at->stride ? at->stride : at->size * tesz;
                    fprintf(stderr, "[glfv]   decoded norm=%d v0=", at->normalized);
                    for(int c = 0; c < at->size && c < 4; ++c) {
                        int bi = at->offset + c * tesz;
                        float dv = (bi >= 0 && bi + tesz <= at->buffer->nbytes)
                                 ? gl_decode_elem(at->buffer->bdata + bi, at->type, at->normalized) : 0.0f;
                        fprintf(stderr, "%.6g%s", dv, (c + 1 < at->size && c < 3) ? "," : "");
                    }
                    fprintf(stderr, " (bstride=%d)\n", bstride);
                }
            }
            for(int i = 0; i < count && i < 6; ++i)
                fprintf(stderr, "[glfv]   v%d clip=%.5g,%.5g,%.5g,%.5g\n", i,
                        v[i]->clip[0], v[i]->clip[1], v[i]->clip[2], v[i]->clip[3]);
        }
        fv_n++;
    }
    long nw0 = gl_dbg_nw, nd0 = gl_dbg_nd;
    gl_dbg_samp_n = 0;
    gl_dbg_frag_n = 0;
    /* EWEB_TEXDBG: attribute the late red/green corruption: red/green pixel
     * counts before/after each of the first 8 label-program draws. */
    rasterize_verts(g, mode, v, count);
    if(gl_dbg_on()) {
        static int gd_n = 0;
        if(gd_n < 1000) {
            gl_uniform* uc = g->program ? prog_find_uniform(g->program, "u_color") : NULL;
            fprintf(stderr, "[gldraw] de cv=%p fbo=%d mode=%d n=%d prog=%p nw=%ld nd=%ld blend=%d depth=%d uc=%.3f,%.3f,%.3f,%.3f\n",
                    g->canvas, g->fbo != NULL, mode, count, (void*)g->program, gl_dbg_nw - nw0, gl_dbg_nd - nd0,
                    g->blend_enabled, g->depth_test_enabled,
                    uc ? uc->c[0] : -1, uc ? uc->c[1] : -1, uc ? uc->c[2] : -1, uc ? uc->c[3] : -1);
        }
        gd_n++;
    }
    free(v);
    varena_trim();
    if(g->fbo != NULL) gl_flush_fbo(g);   /* canvas push deferred to the sync hook */
    (void)vm;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* ANGLE_instanced_arrays                                              */
/* ------------------------------------------------------------------ */
/* The extension object carries a hidden ref back to its context var, so the
 * methods resolve the ctx even when the page holds the extension past the
 * context's own last reference (the ctx var stays alive through the ref). */
static gl_ctx* angle_ctx(var_t* env) {
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* cv = var_find_own_member_var(self, "@@glctx");
    return (cv != NULL) ? (gl_ctx*)cv->value : NULL;
}

static var_t* gl_vertexAttribDivisorANGLE(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    gl_ctx* g = angle_ctx(env);
    int index = js_arg_int(env, 0), divisor = js_arg_int(env, 1);
    if(g == NULL || index < 0 || index >= GL_MAX_ATTRIBS) return NULL;
    if(divisor < 0) divisor = 0;
    g->attrib[index].divisor = divisor;
    return NULL;
}

/* Total vertex-shader work cap per instanced call: primcount * count can be
 * huge on label layers; the software rasterizer must stay bounded. */
#define GL_MAX_INSTANCE_WORK 200000

static var_t* gl_drawArraysInstancedANGLE(vm_t* vm, var_t* env, void* data) {
    g_gl_work_seq++;
    (void)data;
    gl_ctx* g = angle_ctx(env);
    int mode = js_arg_int(env, 0), first = js_arg_int(env, 1);
    int count = js_arg_int(env, 2), primcount = js_arg_int(env, 3);
    if(g == NULL || g->program == NULL || !g->program->link_status) return NULL;
    if(count <= 0 || primcount <= 0) return NULL;
    if(first < 0) first = 0;
    if(count > GL_MAX_VERTS) count = GL_MAX_VERTS;
    if(primcount > GL_MAX_INSTANCE_WORK / count) primcount = GL_MAX_INSTANCE_WORK / count;
    gl_vertout** v = (gl_vertout**)malloc((size_t)count * sizeof(gl_vertout*));
    if(v == NULL) return NULL;
    for(int inst = 0; inst < primcount; ++inst) {
        varena_reset();
        int ok = 1;
        for(int i = 0; i < count && ok; ++i) {
            v[i] = fetch_vertex_a(g, g->program, first + i, inst);
            ok = (v[i] != NULL);
            if(ok) v[i]->dbg_idx = first + i;
        }
        if(!ok) break;
        rasterize_verts(g, mode, v, count);
    }
    free(v);
    varena_trim();
    if(g->fbo != NULL) gl_flush_fbo(g);   /* canvas push deferred to the sync hook */
    (void)vm;
    return NULL;
}

static var_t* gl_drawElementsInstancedANGLE(vm_t* vm, var_t* env, void* data) {
    g_gl_work_seq++;
    (void)data;
    gl_ctx* g = angle_ctx(env);
    int mode = js_arg_int(env, 0), count = js_arg_int(env, 1);
    int ioff = js_arg_int(env, 3), primcount = js_arg_int(env, 4);
    if(g == NULL || g->program == NULL || !g->program->link_status) return NULL;
    gl_buffer* eb = g->element_buffer;
    if(eb == NULL || eb->fdata == NULL || count <= 0 || primcount <= 0) return NULL;
    if(count > GL_MAX_VERTS) count = GL_MAX_VERTS;
    if(primcount > GL_MAX_INSTANCE_WORK / count) primcount = GL_MAX_INSTANCE_WORK / count;
    int itype = js_arg_int(env, 2);
    int start = ioff / gl_index_esz(itype);
    gl_vertout** v = (gl_vertout**)malloc((size_t)count * sizeof(gl_vertout*));
    if(v == NULL) return NULL;
    for(int inst = 0; inst < primcount; ++inst) {
        gl_dbg_samp_n = 0;
        gl_dbg_frag_n = 0;
        varena_reset();
        int ok = 1;
        for(int i = 0; i < count && ok; ++i) {
            int ei = start + i;
            int idx = gl_index_at(eb, ei, itype);
            v[i] = fetch_vertex_a(g, g->program, idx, inst);
            ok = (v[i] != NULL);
            if(ok) v[i]->dbg_idx = idx;
        }
        if(!ok) break;
        rasterize_verts(g, mode, v, count);
    }
    free(v);
    varena_trim();
    if(g->fbo != NULL) gl_flush_fbo(g);   /* canvas push deferred to the sync hook */
    (void)vm;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Buffer natives                                                      */
/* ------------------------------------------------------------------ */
static void buffer_free(gl_buffer* b) {
    if(b == NULL) return;
    free(b->fdata); free(b->bdata); free(b);
}
static var_t* gl_createBuffer(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    gl_buffer* b = (gl_buffer*)calloc(1, sizeof(gl_buffer));
    if(b == NULL) return var_new_null(vm);
    return var_new_obj(vm, g_buf_proto, b, (free_func_t)buffer_free);
}
static var_t* gl_bindBuffer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int target = js_arg_int(env, 0);
    var_t* bv = js_arg(env, 1);
    gl_buffer* b = (bv != NULL && bv->type == V_OBJECT) ? (gl_buffer*)bv->value : NULL;
    if(target == GL_ELEMENT_ARRAY_BUFFER) {
        g->element_buffer = b; gl_pin(&g->element_buffer_var, b ? bv : NULL);
    } else {
        g->array_buffer = b; gl_pin(&g->array_buffer_var, b ? bv : NULL);
    }
    return NULL;
}
static var_t* gl_bufferData(vm_t* vm, var_t* env, void* data) {
    g_gl_work_seq++;
    (void)data;
    gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int target = js_arg_int(env, 0);
    var_t* d = js_arg(env, 1);
    gl_buffer* b = (target == GL_ELEMENT_ARRAY_BUFFER) ? g->element_buffer : g->array_buffer;
    if(b == NULL) return NULL;
    b->usage = js_arg_int(env, 2);
    b->esz = gl_view_esz(d);
    free(b->fdata); b->fdata = NULL; b->nf = 0;
    free(b->bdata); b->bdata = NULL; b->nbytes = 0;
    if(d == NULL) return NULL;
    /* Keep a raw byte copy of ArrayBuffer / TypedArray uploads: interleaved
     * mixed-type attribute layouts decode from it (see fetch_vertex). */
    uint32_t blen = 0;
    const uint8_t* bytes = gl_bytes(d, &blen);
    if(bytes != NULL && blen > 0) {
        b->bdata = (uint8_t*)malloc(blen);
        if(b->bdata != NULL) { memcpy(b->bdata, bytes, blen); b->nbytes = (int)blen; }
    }
    if(var_is_arraybuffer(d)) {
        /* Bare ArrayBuffer: interpret as float32 elements for the float store
         * (indices / FLOAT attributes); mixed types use the byte store. */
        int n = (int)(blen / 4);
        b->fdata = (float*)calloc((size_t)(n > 0 ? n : 1), sizeof(float));
        b->nf = n;
        if(n > 0 && b->bdata != NULL) memcpy(b->fdata, b->bdata, (size_t)n * 4);
    } else if(var_is_typedarray(d) || d->is_array) {
        int n = var_is_typedarray(d) ? var_get_int(var_find_own_member_var(d, "length"))
                                     : (int)var_array_size(d);
        if(n < 0) n = 0;
        b->fdata = (float*)calloc((size_t)(n > 0 ? n : 1), sizeof(float));
        b->nf = n;
        /* Numeric views convert straight from the byte copy taken above; going
         * through var_typedarray_get_at boxes every element (a page that
         * re-uploads its label buffers per frame spent ~6% of the frame here). */
        int et = var_is_typedarray(d) ? var_get_int(var_find_own_member_var(d, TA_ETYPE)) : -1;
        int direct = 0;
        if(et >= 0 && b->bdata != NULL && b->esz > 0 && (int64_t)n * b->esz <= (int64_t)b->nbytes) {
            const uint8_t* p = b->bdata;
            float* f = b->fdata;
            direct = 1;
            switch(et) {
                case TA_INT8:    for(int i = 0; i < n; ++i) f[i] = (float)(int8_t)p[i]; break;
                case TA_UINT8:
                case TA_UINT8CLAMPED: for(int i = 0; i < n; ++i) f[i] = (float)p[i]; break;
                case TA_INT16:   for(int i = 0; i < n; ++i) { int16_t v;  memcpy(&v, p + (size_t)i * 2, 2); f[i] = (float)v; } break;
                case TA_UINT16:  for(int i = 0; i < n; ++i) { uint16_t v; memcpy(&v, p + (size_t)i * 2, 2); f[i] = (float)v; } break;
                case TA_INT32:   for(int i = 0; i < n; ++i) { int32_t v;  memcpy(&v, p + (size_t)i * 4, 4); f[i] = (float)(double)v; } break;
                case TA_UINT32:  for(int i = 0; i < n; ++i) { uint32_t v; memcpy(&v, p + (size_t)i * 4, 4); f[i] = (float)(double)v; } break;
                case TA_FLOAT32: memcpy(f, p, (size_t)n * 4); break;
                case TA_FLOAT64: for(int i = 0; i < n; ++i) { double v;   memcpy(&v, p + (size_t)i * 8, 8); f[i] = (float)v; } break;
                default: direct = 0; break;   /* BigInt views: boxed path */
            }
        }
        for(int i = 0; i < n && !direct; ++i) {
            var_t* e;
            if(var_is_typedarray(d)) { e = var_typedarray_get_at(vm, d, i); b->fdata[i] = (float)js_num(e); if(e) var_unref(e); }
            else { node_t* nd = var_array_get(d, i); e = (nd != NULL) ? nd->var : NULL; b->fdata[i] = (float)js_num(e); }
        }
    } else {
        int sz = (int)js_num(d);
        if(sz < 0) sz = 0;
        b->fdata = (float*)calloc((size_t)(sz > 0 ? sz : 1), sizeof(float));
        b->nf = sz;   /* zero-filled */
    }
    if(gl_dbg_on()) {
        static int bd_n = 0;
        if(bd_n < 40) {
            fprintf(stderr, "[glbuf] data target=%d esz=%d nf=%d nbytes=%d b0-15=", target, b->esz, b->nf, b->nbytes);
            for(int i = 0; i < 16 && i < b->nbytes; ++i) fprintf(stderr, "%02x", b->bdata[i]);
            fprintf(stderr, "\n");
            if(b->nf > 0 && b->nf <= 30) {
                fprintf(stderr, "[glbuf]   floats:");
                for(int i = 0; i < b->nf; ++i) fprintf(stderr, " %.6g", b->fdata[i]);
                fprintf(stderr, "\n");
            }
        }
        bd_n++;
    }
    /* TEMP DIAG (EWEB_TEXDBG): the SDF text program draws with a_vertex.x=NaN
     * ([glvv]); scan every float upload to tell JS-born NaN from an engine
     * conversion fault, and dump the offending 13-float vertex record. */
    if(gl_texdbg_on() && b->fdata != NULL && b->nf > 0) {
        static int nan_n = 0;
        int first = -1, cnt = 0;
        for(int i = 0; i < b->nf; ++i)
            if(b->fdata[i] != b->fdata[i]) { ++cnt; if(first < 0) first = i; }
        if(cnt > 0 && nan_n < 40) {
            nan_n++;
            int rec = first / 13, base = rec * 13;
            fprintf(stderr, "[bufnan] target=%d nf=%d nan=%d first=%d rec=%d vals:", target, b->nf, cnt, first, rec);
            for(int i = base; i < base + 13 && i < b->nf; ++i) fprintf(stderr, " %.6g", b->fdata[i]);
            fprintf(stderr, "\n");
            if(nan_n <= 4) {
                fprintf(stderr, "[bufnan]   head:");
                for(int i = 0; i < 26 && i < b->nf; ++i) fprintf(stderr, " %.6g", b->fdata[i]);
                fprintf(stderr, "\n");
            }
        }
    }
    if(gl_dbg_on() && target == GL_ELEMENT_ARRAY_BUFFER && b->bdata != NULL && b->nbytes >= 6) {
        static int ei_n = 0;
        if(ei_n < 64) {
            int esz = (b->esz == 4) ? 4 : 2;
            int n = b->nbytes / esz;
            if(var_is_typedarray(d)) {
                var_t* bf = var_find_own_member_var(d, "buffer");
                fprintf(stderr, "[gleidx] view off=%lld bl=%lld bufsize=%lld\n",
                        (long long)var_get_int64(var_find_own_member_var(d, "byteOffset")),
                        (long long)var_get_int64(var_find_own_member_var(d, "byteLength")),
                        (long long)(bf ? bf->size : 0));
            }
            fprintf(stderr, "[gleidx] nbytes=%d esz=%d n=%d first24:", b->nbytes, esz, n);
            for(int i = 0; i < 24 && i < n; ++i) {
                uint32_t u = 0; memcpy(&u, b->bdata + i * esz, esz);
                fprintf(stderr, " %u", u);
            }
            int nj = 0, nd = 0;
            for(int i = 0; i + 2 < n; i += 3) {
                uint32_t a = 0, c = 0, d = 0;
                memcpy(&a, b->bdata + i * esz, esz);
                memcpy(&c, b->bdata + (i + 1) * esz, esz);
                memcpy(&d, b->bdata + (i + 2) * esz, esz);
                uint32_t mx = a > c ? a : c; mx = mx > d ? mx : d;
                uint32_t mn = a < c ? a : c; mn = mn < d ? mn : d;
                if(a == c || c == d || a == d) nd++;
                else if(mx - mn > 64) {
                    if(nj < 6) fprintf(stderr, "\n[gleidx]   jump@%d: %u %u %u", i, a, c, d);
                    nj++;
                }
            }
            fprintf(stderr, "\n[gleidx]   triples=%d jumps=%d dups=%d\n", n / 3, nj, nd);
        }
        ei_n++;
    }
    return NULL;
}
/* bufferSubData(target, offset, data): offset is in BYTES of the original
 * view layout; storage is per-element floats, so divide by the buffer's
 * recorded element width (fix168). Grows the store when the write runs past
 * the current end (spec: INVALID_VALUE, but tolerant growth keeps streaming
 * index uploads working). */
static var_t* gl_bufferSubData(vm_t* vm, var_t* env, void* data) {
    (void)data;
    gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int target = js_arg_int(env, 0);
    gl_buffer* b = (target == GL_ELEMENT_ARRAY_BUFFER) ? g->element_buffer : g->array_buffer;
    if(b == NULL) return NULL;
    var_t* d = js_arg(env, 2);
    if(d == NULL) return NULL;
    int esz = b->esz > 0 ? b->esz : gl_view_esz(d);
    int start = js_arg_int(env, 1) / esz;
    if(start < 0) return NULL;
    int n = var_is_typedarray(d) ? var_get_int(var_find_own_member_var(d, "length"))
                                 : (d->is_array ? (int)var_array_size(d) : 0);
    if(n <= 0) return NULL;
    if(start + n > b->nf) {
        float* nd = (float*)realloc(b->fdata, (size_t)(start + n) * sizeof(float));
        if(nd == NULL) return NULL;
        for(int i = b->nf; i < start + n; ++i) nd[i] = 0.0f;
        b->fdata = nd; b->nf = start + n;
    }
    for(int i = 0; i < n; ++i) {
        var_t* e;
        if(var_is_typedarray(d)) { e = var_typedarray_get_at(vm, d, i); b->fdata[start + i] = (float)js_num(e); if(e) var_unref(e); }
        else { node_t* nd2 = var_array_get(d, i); e = (nd2 != NULL) ? nd2->var : NULL; b->fdata[start + i] = (float)js_num(e); }
    }
    /* Mirror the write into the raw byte store at its BYTE offset (the float
     * store above keeps the legacy element-indexed view for FLOAT paths). */
    uint32_t blen = 0;
    const uint8_t* bytes = gl_bytes(d, &blen);
    int boff = js_arg_int(env, 1);
    if(bytes != NULL && blen > 0 && boff >= 0) {
        if(boff + (int)blen > b->nbytes) {
            uint8_t* nb = (uint8_t*)realloc(b->bdata, (size_t)(boff + (int)blen));
            if(nb != NULL) {
                memset(nb + b->nbytes, 0, (size_t)(boff + (int)blen - b->nbytes));
                b->bdata = nb; b->nbytes = boff + (int)blen;
            }
        }
        if(b->bdata != NULL && boff + (int)blen <= b->nbytes)
            memcpy(b->bdata + boff, bytes, blen);
    }
    if(gl_texdbg_on())
        fprintf(stderr, "[subdata] esz=%d start=%d n=%d nf=%d v3=%g v4=%g v5=%g\n",
                esz, start, n, b->nf, b->nf > 3 ? b->fdata[3] : -1,
                b->nf > 4 ? b->fdata[4] : -1, b->nf > 5 ? b->fdata[5] : -1);
    /* TEMP DIAG (EWEB_TEXDBG): NaN scan after the subdata write (see gl_bufferData). */
    if(gl_texdbg_on() && b->fdata != NULL) {
        static int snan_n = 0;
        int first = -1, cnt = 0;
        for(int i = start; i < start + n && i < b->nf; ++i)
            if(b->fdata[i] != b->fdata[i]) { ++cnt; if(first < 0) first = i; }
        if(cnt > 0 && snan_n < 12) {
            snan_n++;
            int rec = first / 13, base = rec * 13;
            fprintf(stderr, "[subnan] start=%d n=%d nan=%d first=%d rec=%d vals:", start, n, cnt, first, rec);
            for(int i = base; i < base + 13 && i < b->nf; ++i) fprintf(stderr, " %.6g", b->fdata[i]);
            fprintf(stderr, "\n");
        }
    }
    return NULL;
}
static var_t* gl_deleteBuffer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    gl_ctx* g = this_ctx(env);
    var_t* bv = js_arg(env, 0);
    gl_buffer* b = (bv != NULL && bv->type == V_OBJECT) ? (gl_buffer*)bv->value : NULL;
    if(g == NULL || b == NULL) return NULL;
    if(g->array_buffer == b) { g->array_buffer = NULL; gl_pin(&g->array_buffer_var, NULL); }
    if(g->element_buffer == b) { g->element_buffer = NULL; gl_pin(&g->element_buffer_var, NULL); }
    for(int i = 0; i < GL_MAX_ATTRIBS; ++i)
        if(g->attrib[i].buffer == b) { g->attrib[i].buffer = NULL; gl_pin(&g->attrib[i].buffer_var, NULL); }
    return NULL;   /* real free happens when the JS object is collected */
}

/* ------------------------------------------------------------------ */
/* Shader natives                                                      */
/* ------------------------------------------------------------------ */
static void shader_free(gl_shader* s);
static var_t* gl_createShader(vm_t* vm, var_t* env, void* data) {
    (void)data;
    int type = js_arg_int(env, 0);
    gl_shader* s = (gl_shader*)calloc(1, sizeof(gl_shader));
    if(s == NULL) return var_new_null(vm);
    s->type = type;
    return var_new_obj(vm, g_shd_proto, s, (free_func_t)shader_free);
}
static void shader_free(gl_shader* s) {
    if(s == NULL) return;
    free(s->source); free(s->info_log);
    if(s->prog) glsl_free(s->prog);
    free(s);
}
static var_t* gl_shaderSource(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* sv = js_arg(env, 0);
    gl_shader* s = (sv != NULL && sv->type == V_OBJECT) ? (gl_shader*)sv->value : NULL;
    if(s == NULL) return NULL;
    mstr_t* m = mstr_new("");
    const char* src = js_cstr(js_arg(env, 1), m);
    free(s->source); s->source = strdup(src ? src : "");
    if(gl_dbg_on() && src != NULL) {
        fprintf(stderr, "[glsrc] ");
        for(const char* q = src; *q; ++q) {
            if(*q == '\n') fprintf(stderr, "\\n");
            else if(*q == '"') fprintf(stderr, "\\\"");
            else fputc(*q, stderr);
        }
        fprintf(stderr, "\n");
    }
    mstr_free(m);
    return NULL;
}
static var_t* gl_compileShader(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* sv = js_arg(env, 0);
    gl_shader* s = (sv != NULL && sv->type == V_OBJECT) ? (gl_shader*)sv->value : NULL;
    if(s == NULL) return NULL;
    if(s->prog) { glsl_free(s->prog); s->prog = NULL; }
    free(s->info_log); s->info_log = NULL;
    int stage = (s->type == GL_VERTEX_SHADER) ? GLSL_STAGE_VERTEX : GLSL_STAGE_FRAGMENT;
    char* err = NULL;
    s->prog = glsl_compile(s->source ? s->source : "", stage, &err);
    s->compile_status = (s->prog != NULL) ? 1 : 0;
    /* EWEB_GL_VSDUMP=<dir>: dump the REAL label VS source (rotateMat4 marker)
     * so the offline bc repro can diff against the extracted bundle string. */
    { const char* vd = getenv("EWEB_GL_VSDUMP");
      if(vd && stage == GLSL_STAGE_VERTEX && s->source && strstr(s->source, "rotateMat4")) {
          static int vsn = 0;
          char path[512]; snprintf(path, sizeof path, "%s/vs_%d.glsl", vd, vsn++);
          FILE* vf = fopen(path, "wb");
          if(vf) { fputs(s->source, vf); fclose(vf);
              fprintf(stderr, "[vsdump] %s len=%zu ok=%d\n", path, strlen(s->source), s->compile_status); }
      } }
    if(err) { s->info_log = err; }
    if(s->compile_status == 0 && gl_dbg_on())
        fprintf(stderr, "[gldbg] compile FAIL stage=%d err=%s src=%.400s\n",
                stage, err ? err : "-", s->source ? s->source : "-");
    return NULL;
}
static var_t* gl_getShaderParameter(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* sv = js_arg(env, 0);
    gl_shader* s = (sv != NULL && sv->type == V_OBJECT) ? (gl_shader*)sv->value : NULL;
    int pname = js_arg_int(env, 1);
    if(s == NULL) return var_new_bool(vm, false);
    if(pname == GL_COMPILE_STATUS) return var_new_bool(vm, s->compile_status != 0);
    if(pname == GL_SHADER_TYPE)    return var_new_int(vm, s->type);
    if(pname == GL_INFO_LOG_LENGTH) return var_new_int(vm, s->info_log ? (int)strlen(s->info_log) : 0);
    if(pname == GL_DELETE_STATUS)  return var_new_bool(vm, s->deleted != 0);
    return var_new_bool(vm, false);
}
static var_t* gl_getShaderInfoLog(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* sv = js_arg(env, 0);
    gl_shader* s = (sv != NULL && sv->type == V_OBJECT) ? (gl_shader*)sv->value : NULL;
    return var_new_str(vm, (s && s->info_log) ? s->info_log : "");
}
static var_t* gl_deleteShader(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* sv = js_arg(env, 0);
    gl_shader* s = (sv != NULL && sv->type == V_OBJECT) ? (gl_shader*)sv->value : NULL;
    if(s) s->deleted = 1;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Program natives                                                     */
/* ------------------------------------------------------------------ */
static void program_free(gl_program* p) {
    if(p == NULL) return;
    free(p->info_log);
    for(int i = 0; i < p->nattr; ++i) free(p->attr_name[i]);
    for(int i = 0; i < p->nbind; ++i) free(p->bind_name[i]);
    for(int i = 0; i < p->nuniform; ++i) { free(p->uniforms[i]->name); free(p->uniforms[i]); }
    free(p->uniforms);
    free(p);
}
static void program_on_destroy(void* vp) {
    var_t* v = (var_t*)vp;
    gl_program* p = (v != NULL) ? (gl_program*)v->value : NULL;
    if(p == NULL) return;
    gl_pin(&p->vs_var, NULL);
    gl_pin(&p->fs_var, NULL);
}
static var_t* gl_createProgram(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    gl_program* p = (gl_program*)calloc(1, sizeof(gl_program));
    if(p == NULL) return var_new_null(vm);
    var_t* obj = var_new_obj(vm, g_prg_proto, p, (free_func_t)program_free);
    if(obj == NULL) { program_free(p); return var_new_null(vm); }
    obj->on_destroy = program_on_destroy;
    return obj;
}
static var_t* gl_attachShader(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* pv = js_arg(env, 0), *sv = js_arg(env, 1);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    gl_shader* s  = (sv != NULL && sv->type == V_OBJECT) ? (gl_shader*)sv->value : NULL;
    if(gl_dbg_on())
        fprintf(stderr, "[gldbg] attach p=%p s=%p svt=%u s->type=%d prog=%p\n",
                (void*)p, (void*)s, sv ? sv->type : 999, s ? s->type : -1, s ? (void*)s->prog : NULL);
    if(p == NULL || s == NULL) return NULL;
    if(s->type == GL_VERTEX_SHADER) { p->vs = s; gl_pin(&p->vs_var, sv); }
    else                            { p->fs = s; gl_pin(&p->fs_var, sv); }
    return NULL;
}
static var_t* gl_linkProgram(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    if(gl_dbg_on())
        fprintf(stderr, "[gldbg] linkENTER pv=%p pvt=%u p=%p\n",
                (void*)pv, pv ? pv->type : 999, (void*)p);
    if(p == NULL) return NULL;
    free(p->info_log); p->info_log = NULL;
    if(gl_dbg_on())
        fprintf(stderr, "[gldbg] link p=%p vs=%p fs=%p vsprog=%p fsprog=%p\n",
                (void*)p, (void*)p->vs, (void*)p->fs,
                p->vs ? (void*)p->vs->prog : NULL, p->fs ? (void*)p->fs->prog : NULL);
    if(p->vs == NULL || p->fs == NULL || p->vs->prog == NULL || p->fs->prog == NULL) {
        p->link_status = 0;
        p->info_log = strdup("missing or uncompilable vertex/fragment shader");
        return NULL;
    }
    p->link_status = 1;
    /* Solid-color fragment detection (perf): cache the uniform name so the
     * rasterizer can skip the per-fragment interpreter for flat-color draws. */
    p->frag_solid_uname[0] = 0; p->frag_solid_if = 0;
    {
        int aif = 0;
        const char* sn = glsl_solid_frag_uniform(p->fs->prog, &aif);
        if(sn != NULL) {
            snprintf(p->frag_solid_uname, sizeof(p->frag_solid_uname), "%s", sn);
            p->frag_solid_if = aif;
        }
        if(gl_dbg_on()) {
            static int lnk_n = 0;
            if(lnk_n < 20) fprintf(stderr, "[glsolid] link detect=%s if=%d\n", sn ? sn : "(none)", aif);
            lnk_n++;
        }
    }
    /* attribute reflection from the vertex shader -> locations 0..n-1 */
    for(int i = 0; i < p->nattr; ++i) { free(p->attr_name[i]); p->attr_name[i] = NULL; }
    p->nattr = 0;
    int na = glsl_var_count(p->vs->prog, GLSL_VAR_ATTRIB);
    for(int i = 0; i < na && i < GL_MAX_ATTRIBS; ++i)
        p->attr_name[p->nattr++] = strdup(glsl_var_name(p->vs->prog, GLSL_VAR_ATTRIB, i));
    /* Honor bindAttribLocation: move each requested name to its chosen slot by
     * swapping with whatever currently occupies it (locations are array indices). */
    for(int b = 0; b < p->nbind; ++b) {
        const char* bn = p->bind_name[b];
        int want = p->bind_index[b];
        if(bn == NULL || want < 0 || want >= p->nattr) continue;
        int cur = -1;
        for(int i = 0; i < p->nattr; ++i)
            if(p->attr_name[i] && !strcmp(p->attr_name[i], bn)) { cur = i; break; }
        if(cur < 0 || cur == want) continue;
        char* tmp = p->attr_name[want];
        p->attr_name[want] = p->attr_name[cur];
        p->attr_name[cur] = tmp;
    }
    /* uniform reflection from both stages (shape included: matN / sampler2D) */
    for(int i = 0; i < p->nuniform; ++i) { free(p->uniforms[i]->name); free(p->uniforms[i]); }
    p->nuniform = 0;
    /* cached uniform pointers (and names from a recompiled shader) are stale */
    memset(p->nvcache, 0, sizeof(p->nvcache));
    for(int st = 0; st < 2; ++st) {
        glsl_shader* sh = st ? p->fs->prog : p->vs->prog;
        int nu = glsl_var_count(sh, GLSL_VAR_UNIFORM);
        for(int i = 0; i < nu; ++i) {
            gl_uniform* u = prog_add_uniform(p, glsl_var_name(sh, GLSL_VAR_UNIFORM, i));
            u->mat = glsl_var_mat(sh, GLSL_VAR_UNIFORM, i);
            u->samp = glsl_var_sampler(sh, GLSL_VAR_UNIFORM, i);
            if(u->mat >= 2) u->n = u->mat * u->mat;
            /* Samplers default to texture unit 0 (GL spec); uniform1i retargets. */
            if(u->samp) { u->n = 1; u->c[0] = 0.0f; }
        }
    }
    if(gl_dbg_on()) {
        static int lr_n = 0;
        if(lr_n < 20) {
            fprintf(stderr, "[glrefl] p=%p nattr=%d nuniform=%d nbind=%d\n",
                    (void*)p, p->nattr, p->nuniform, p->nbind);
            for(int i = 0; i < p->nattr; ++i)
                fprintf(stderr, "[glrefl]   attr%d=%s\n", i, p->attr_name[i]);
        }
        lr_n++;
    }
    return NULL;
}
static var_t* gl_useProgram(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    gl_ctx* g = this_ctx(env);
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    if(g) { g->program = p; gl_pin(&g->program_var, p ? pv : NULL); }
    if(p) memset(p->nvcache, 0, sizeof(p->nvcache));
    return NULL;
}
static var_t* gl_getProgramParameter(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    int pname = js_arg_int(env, 1);
    if(p == NULL) return var_new_bool(vm, false);
    if(pname == GL_LINK_STATUS) {
        if(gl_dbg_on())
            fprintf(stderr, "[gldbg] getLINK p=%p status=%d log=%s\n",
                    (void*)p, p->link_status, p->info_log ? p->info_log : "-");
        return var_new_bool(vm, p->link_status != 0);
    }
    if(pname == GL_VALIDATE_STATUS) return var_new_bool(vm, p->link_status != 0);
    if(pname == GL_DELETE_STATUS)   return var_new_bool(vm, p->deleted != 0);
    if(pname == GL_INFO_LOG_LENGTH) return var_new_int(vm, p->info_log ? (int)strlen(p->info_log) : 0);
    /* Active-interface counts: renderers (baidu mapgl) enumerate attributes /
     * uniforms through getActiveAttrib/getActiveUniform off these counts; a 0
     * here silently empties their location tables and nothing draws. */
    if(pname == GL_ACTIVE_ATTRIBUTES) return var_new_int(vm, p->nattr);
    if(pname == GL_ACTIVE_UNIFORMS)   return var_new_int(vm, p->nuniform);
    if(pname == GL_ACTIVE_ATTRIBUTE_MAX_LENGTH || pname == GL_ACTIVE_UNIFORM_MAX_LENGTH) {
        int mx = 0;
        if(pname == GL_ACTIVE_ATTRIBUTE_MAX_LENGTH) {
            for(int i = 0; i < p->nattr; ++i) {
                int l = p->attr_name[i] ? (int)strlen(p->attr_name[i]) : 0;
                if(l > mx) mx = l;
            }
        } else {
            for(int i = 0; i < p->nuniform; ++i) {
                int l = p->uniforms[i]->name ? (int)strlen(p->uniforms[i]->name) : 0;
                if(l > mx) mx = l;
            }
        }
        return var_new_int(vm, mx + 1);   /* includes the NUL, per spec */
    }
    return var_new_int(vm, 0);
}
static var_t* gl_getProgramInfoLog(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    return var_new_str(vm, (p && p->info_log) ? p->info_log : "");
}
static var_t* gl_deleteProgram(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    gl_ctx* g = this_ctx(env);
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    if(p) p->deleted = 1;
    if(g && g->program == p) { g->program = NULL; gl_pin(&g->program_var, NULL); }
    return NULL;
}
static var_t* gl_bindAttribLocation(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    int index = js_arg_int(env, 1);
    mstr_t* m = mstr_new("");
    const char* name = js_cstr(js_arg(env, 2), m);
    if(p == NULL || name == NULL || index < 0 || index >= GL_MAX_ATTRIBS) { mstr_free(m); return NULL; }
    /* Replace any prior request for the same name; otherwise append. */
    int slot = -1;
    for(int i = 0; i < p->nbind; ++i)
        if(p->bind_name[i] && !strcmp(p->bind_name[i], name)) { slot = i; break; }
    if(slot < 0) {
        if(p->nbind >= GL_MAX_ATTRIBS) { mstr_free(m); return NULL; }
        slot = p->nbind++;
    }
    free(p->bind_name[slot]);
    p->bind_name[slot] = strdup(name);
    p->bind_index[slot] = index;
    mstr_free(m);
    return NULL;
}
static var_t* gl_getAttribLocation(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    mstr_t* m = mstr_new("");
    const char* name = js_cstr(js_arg(env, 1), m);
    int loc = -1;
    if(p) for(int i = 0; i < p->nattr; ++i) if(!strcmp(p->attr_name[i], name)) { loc = i; break; }
    if(gl_dbg_on()) {
        static int al_n = 0;
        if(al_n < 100) fprintf(stderr, "[glaloc] p=%p name=%s -> %d (nattr=%d)\n",
                               (void*)p, name ? name : "?", loc, p ? p->nattr : -1);
        al_n++;
    }
    mstr_free(m);
    return var_new_int(vm, loc);
}
/* WebGLActiveInfo {name, size, type} for the i-th active attribute / uniform.
 * The type enum comes from the reflected shape (component count / matrix
 * dimension / sampler); int/bool uniforms report their vector shape as FLOAT
 * family because the interpreter stores every scalar as float. */
static var_t* ainfo_new(vm_t* vm, const char* name, int size, int type) {
    var_t* o = var_new_obj(vm, g_ainfo_proto ? g_ainfo_proto
                                             : var_get_prototype(vm->builtin_vars.var_Object),
                           NULL, NULL);
    var_add(o, "name", var_new_str(vm, name));
    var_add(o, "size", var_new_int(vm, size));
    var_add(o, "type", var_new_int(vm, type));
    return o;
}
static int gl_vec_type(int ncomp) {
    switch(ncomp) {
        case 2:  return GL_FLOAT_VEC2;
        case 3:  return GL_FLOAT_VEC3;
        case 4:  return GL_FLOAT_VEC4;
        default: return GL_FLOAT;
    }
}
static var_t* gl_getActiveAttrib(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    int idx = js_arg_int(env, 1);
    if(p == NULL || idx < 0 || idx >= p->nattr) return var_new_null(vm);
    const char* name = p->attr_name[idx];
    /* shape lives in the VS interface; find it by name (bindAttribLocation may
     * have reordered the location slots relative to reflection order) */
    int ncomp = 4;
    glsl_shader* vs = p->vs ? p->vs->prog : NULL;
    int na = glsl_var_count(vs, GLSL_VAR_ATTRIB);
    for(int i = 0; i < na; ++i)
        if(!strcmp(glsl_var_name(vs, GLSL_VAR_ATTRIB, i), name)) {
            ncomp = glsl_var_ncomp(vs, GLSL_VAR_ATTRIB, i);
            break;
        }
    return ainfo_new(vm, name, 1, gl_vec_type(ncomp));
}
static var_t* gl_getActiveUniform(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    int idx = js_arg_int(env, 1);
    if(p == NULL || idx < 0 || idx >= p->nuniform) return var_new_null(vm);
    gl_uniform* u = p->uniforms[idx];
    int type;
    if(u->samp)          type = GL_SAMPLER_2D;
    else if(u->mat == 2) type = GL_FLOAT_MAT2;
    else if(u->mat == 3) type = GL_FLOAT_MAT3;
    else if(u->mat == 4) type = GL_FLOAT_MAT4;
    else                 type = gl_vec_type(u->n);
    return ainfo_new(vm, u->name, 1, type);
}
static var_t* gl_getUniformLocation(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* pv = js_arg(env, 0);
    gl_program* p = (pv != NULL && pv->type == V_OBJECT) ? (gl_program*)pv->value : NULL;
    mstr_t* m = mstr_new("");
    const char* name = js_cstr(js_arg(env, 1), m);
    gl_uniform* u = p ? prog_find_uniform(p, name) : NULL;
    if(u == NULL && p != NULL && name[0] != 0 && strchr(name, '[') == NULL && strlen(name) < 120) {
        /* an array's location may be asked for by its bare name (= element 0) */
        char el[128];
        snprintf(el, sizeof(el), "%s[0]", name);
        u = prog_find_uniform(p, el);
    }
    mstr_free(m);
    if(u == NULL) return var_new_null(vm);
    /* The location object borrows the program-owned gl_uniform: it must NOT
     * free the payload (a NULL free_func makes var_clean() mario_free() it,
     * freeing the uniform out from under the program). The wrapper pins the
     * program var so the uniform table outlives the location. */
    gl_uloc* l = (gl_uloc*)calloc(1, sizeof(gl_uloc));
    if(l == NULL) return var_new_null(vm);
    l->u = u; l->prog = var_ref(pv);
    var_t* obj = var_new_obj(vm, g_uloc_proto, l, (free_func_t)uloc_free);
    if(obj == NULL) { var_unref(pv); free(l); return var_new_null(vm); }
    obj->on_destroy = uloc_on_destroy;
    return obj;
}

/* ------------------------------------------------------------------ */
/* Uniform + attribute natives                                         */
/* ------------------------------------------------------------------ */
static gl_uniform* loc_uniform(var_t* env, int argi) {
    var_t* lv = js_arg(env, argi);
    gl_uloc* l = (lv != NULL && lv->type == V_OBJECT) ? (gl_uloc*)lv->value : NULL;
    return (l != NULL) ? l->u : NULL;
}
/* Name-targeted uniform probe: line-layer extrusion / matrix uniforms are
 * uploaded long after the generic capped probes ([glnv]/[glm4]) ran out. */
static int gl_uname_watch(const char* nm) {
    if(nm == NULL) return 0;
    return !strcmp(nm, "u_scale") || !strcmp(nm, "u_mv_matrix") ||
           !strcmp(nm, "u_proj_matrix") || !strcmp(nm, "u_extrude_scale") ||
           !strcmp(nm, "u_matrix") || !strcmp(nm, "u_dash") ||
           !strcmp(nm, "u_tile_zoom") || !strcmp(nm, "u_step_zoom") ||
           !strcmp(nm, "u_draw_part");
}
static var_t* gl_uniform1f(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_uniform* u = loc_uniform(env, 0);
    if(u) { u->n = 1; u->c[0] = (float)js_arg_num(env, 1);
        if(gl_dbg_on() && gl_uname_watch(u->name)) { static int w1_n = 0;
            if(w1_n < 60) fprintf(stderr, "[gluw] 1f %s = %.6g\n", u->name, u->c[0]);
            w1_n++; } }
    return NULL;
}
static var_t* gl_uniform1i(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_uniform* u = loc_uniform(env, 0);
    if(u) { u->n = 1; u->c[0] = (float)js_arg_int(env, 1);
        if(gl_dbg_on() && gl_uname_watch(u->name)) { static int wi_n = 0;
            if(wi_n < 60) fprintf(stderr, "[gluw] 1i %s = %.6g\n", u->name, u->c[0]);
            wi_n++; } }
    return NULL;
}
static var_t* gl_uniform2f(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_uniform* u = loc_uniform(env, 0);
    if(u) { u->n = 2; u->c[0] = (float)js_arg_num(env, 1); u->c[1] = (float)js_arg_num(env, 2);
        if(gl_dbg_on()) { static int u2_n = 0;
            if(u2_n < 20) fprintf(stderr, "[glu2] %s = %.6g,%.6g\n", u->name ? u->name : "?", u->c[0], u->c[1]);
            u2_n++;
            if(gl_uname_watch(u->name)) { static int w2_n = 0;
                if(w2_n < 60) fprintf(stderr, "[gluw] 2f %s = %.6g,%.6g\n", u->name, u->c[0], u->c[1]);
                w2_n++; } } }
    return NULL;
}
static var_t* gl_uniform2i(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_uniform* u = loc_uniform(env, 0);
    if(u) { u->n = 2; u->c[0] = (float)js_arg_int(env, 1); u->c[1] = (float)js_arg_int(env, 2); }
    return NULL;
}
static var_t* gl_uniform3f(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_uniform* u = loc_uniform(env, 0);
    if(u) { u->n = 3; for(int i = 0; i < 3; ++i) u->c[i] = (float)js_arg_num(env, 1 + i); }
    return NULL;
}
static var_t* gl_uniform4f(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_uniform* u = loc_uniform(env, 0);
    if(u) { u->n = 4; for(int i = 0; i < 4; ++i) u->c[i] = (float)js_arg_num(env, 1 + i);
        if(gl_dbg_on()) {
            static int u4_n = 0;
            if(u4_n < 10) fprintf(stderr, "[glu4] %s = %g,%g,%g,%g\n",
                                  u->name ? u->name : "?", u->c[0], u->c[1], u->c[2], u->c[3]);
            u4_n++;
        }
    }
    return NULL;
}
/* uniformMatrixNfv(loc, transpose, value): stores the matrix column-major and
 * shading applies real matN algebra (js_glsl). WebGL requires transpose=false;
 * a true flag is ignored (the values are taken as given, never transposed). */
static var_t* gl_uniformMatrixNfv(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_uniform* u = loc_uniform(env, 0);
    if(u == NULL) return NULL;
    var_t* arr = js_arg(env, 2);
    if(arr == NULL) return NULL;
    int n = var_is_typedarray(arr) ? var_get_int(var_find_own_member_var(arr, "length"))
                                   : (arr->is_array ? (int)var_array_size(arr) : 0);
    if(n > 16) n = 16;
    u->n = n;
    for(int i = 0; i < n; ++i) {
        var_t* e;
        if(var_is_typedarray(arr)) { e = var_typedarray_get_at(vm, arr, i); u->c[i] = (float)js_num(e); if(e) var_unref(e); }
        else { node_t* nd = var_array_get(arr, i); e = (nd != NULL) ? nd->var : NULL; u->c[i] = (float)js_num(e); }
    }
    if(gl_dbg_on()) {
        static int m4_n = 0;
        if(m4_n < 10) {
            fprintf(stderr, "[glm4] %s n=%d ta=%d off=%d :", u->name ? u->name : "?", n,
                    var_is_typedarray(arr),
                    var_is_typedarray(arr) ? var_get_int(var_find_own_member_var(arr, "byteOffset")) : -1);
            for(int i = 0; i < n; ++i) fprintf(stderr, " %.4g", u->c[i]);
            fprintf(stderr, "\n");
        }
        m4_n++;
    }
    if(gl_dbg_on() && gl_uname_watch(u->name)) { static int wm_n = 0;
        if(wm_n < 40) { fprintf(stderr, "[gluw] m %s n=%d :", u->name, n);
            for(int i = 0; i < n; ++i) fprintf(stderr, " %.6g", u->c[i]);
            fprintf(stderr, "\n"); }
        wm_n++; }
    /* Derive the matrix shape from the element count when reflection did not
     * supply one (4 -> mat2, 9 -> mat3, 16 -> mat4). */
    if(u->mat == 0) {
        if(n == 4) u->mat = 2;
        else if(n == 9) u->mat = 3;
        else if(n == 16) u->mat = 4;
    }
    return NULL;
}
static float uniform_arr_at(vm_t* vm, var_t* arr, int i) {
    float f;
    if(var_is_typedarray(arr)) { var_t* e = var_typedarray_get_at(vm, arr, i); f = (float)js_num(e); if(e) var_unref(e); }
    else { node_t* nd = var_array_get(arr, i); f = (float)js_num((nd != NULL) ? nd->var : NULL); }
    return f;
}
/* uniformNfv on an array: reflection gives every element its own uniform
 * ("u[0]", "u[1]", ...), the location names element k and the value carries
 * esz floats for each of the elements k, k+1, ... (baidu mapgl uploads its 3x3
 * sharpen kernel as uniform1fv(loc("uKernel[0]"), [9 floats])). Returns 0 when
 * the upload is not an array one. */
static int uniform_array_fv(vm_t* vm, var_t* env, gl_uniform* u, var_t* arr, int len, int esz) {
    if(esz < 1 || len <= esz || u->name == NULL) return 0;
    size_t nl = strlen(u->name);
    const char* lb = strrchr(u->name, '[');
    if(lb == NULL || lb == u->name || u->name[nl - 1] != ']') return 0;
    var_t* lv = js_arg(env, 0);
    gl_uloc* l = (lv != NULL && lv->type == V_OBJECT) ? (gl_uloc*)lv->value : NULL;
    gl_program* p = (l != NULL && l->prog != NULL) ? (gl_program*)l->prog->value : NULL;
    if(p == NULL) return 0;
    int k0 = atoi(lb + 1), bl = (int)(lb - u->name);
    char nm[160];
    if(bl > (int)sizeof(nm) - 16) return 0;
    for(int j = 0; (j + 1) * esz <= len; ++j) {
        gl_uniform* e = u;
        if(j > 0) {
            snprintf(nm, sizeof(nm), "%.*s[%d]", bl, u->name, k0 + j);
            e = prog_find_uniform(p, nm);
            if(e == NULL) break;   /* past the declared size: ignored (GL spec) */
        }
        e->n = esz;
        for(int i = 0; i < esz; ++i) e->c[i] = uniform_arr_at(vm, arr, j * esz + i);
    }
    return 1;
}
/* uniformNfv / uniform1iv: flat float arrays (vecN arrays, sampler indices). */
static var_t* uniform_fv(vm_t* vm, var_t* env, int esz) {
    gl_uniform* u = loc_uniform(env, 0);
    if(u == NULL) return NULL;
    var_t* arr = js_arg(env, 1);
    if(arr == NULL) return NULL;
    int n = var_is_typedarray(arr) ? var_get_int(var_find_own_member_var(arr, "length"))
                                   : (arr->is_array ? (int)var_array_size(arr) : 0);
    if(uniform_array_fv(vm, env, u, arr, n, esz)) return NULL;
    if(n > 16) n = 16;
    if(n < 1) n = 1;
    u->n = n;
    for(int i = 0; i < n; ++i) {
        var_t* e;
        if(var_is_typedarray(arr)) { e = var_typedarray_get_at(vm, arr, i); u->c[i] = (float)js_num(e); if(e) var_unref(e); }
        else { node_t* nd = var_array_get(arr, i); e = (nd != NULL) ? nd->var : NULL; u->c[i] = (float)js_num(e); }
    }
    if(gl_dbg_on() && n <= 4) { static int nv_n = 0;
        if(nv_n < 20) { fprintf(stderr, "[glnv] %s n=%d :", u->name ? u->name : "?", n);
            for(int i = 0; i < n; ++i) fprintf(stderr, " %.6g", u->c[i]);
            fprintf(stderr, "\n"); }
        nv_n++; }
    if(gl_dbg_on() && gl_uname_watch(u->name)) { static int wv_n = 0;
        if(wv_n < 60) { fprintf(stderr, "[gluw] fv %s n=%d :", u->name, n);
            for(int i = 0; i < n; ++i) fprintf(stderr, " %.6g", u->c[i]);
            fprintf(stderr, "\n"); }
        wv_n++; }
    return NULL;
}
static var_t* gl_uniform1fv(vm_t* vm, var_t* env, void* data) { (void)data; return uniform_fv(vm, env, 1); }
static var_t* gl_uniform2fv(vm_t* vm, var_t* env, void* data) { (void)data; return uniform_fv(vm, env, 2); }
static var_t* gl_uniform3fv(vm_t* vm, var_t* env, void* data) { (void)data; return uniform_fv(vm, env, 3); }
static var_t* gl_uniform4fv(vm_t* vm, var_t* env, void* data) { (void)data; return uniform_fv(vm, env, 4); }
static var_t* gl_enableVertexAttribArray(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    int loc = js_arg_int(env, 0);
    if(g && loc >= 0 && loc < GL_MAX_ATTRIBS) g->attrib[loc].enabled = 1;
    return NULL;
}
static var_t* gl_disableVertexAttribArray(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    int loc = js_arg_int(env, 0);
    if(g && loc >= 0 && loc < GL_MAX_ATTRIBS) g->attrib[loc].enabled = 0;
    return NULL;
}
static var_t* gl_vertexAttribPointer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    int loc = js_arg_int(env, 0);
    if(g == NULL || loc < 0 || loc >= GL_MAX_ATTRIBS) return NULL;
    gl_attrib* at = &g->attrib[loc];
    at->buffer = g->array_buffer;
    gl_pin(&at->buffer_var, g->array_buffer_var);
    at->size = js_arg_int(env, 1);
    at->type = js_arg_int(env, 2);
    at->normalized = js_truthy(js_arg(env, 3)) ? 1 : 0;
    at->stride = js_arg_int(env, 4);
    at->offset = js_arg_int(env, 5);
    if(gl_dbg_on()) {
        static int vp_n = 0;
        if(vp_n < 14) fprintf(stderr, "[glvp] loc=%d size=%d type=%d stride=%d off=%d esz=%d\n",
                              loc, at->size, at->type, at->stride, at->offset,
                              at->buffer ? at->buffer->esz : -1);
        vp_n++;
    }
    if(at->size < 1) at->size = 1; if(at->size > 4) at->size = 4;
    return NULL;
}
/* ------------------------------------------------------------------ */
/* Texture natives                                                     */
/* ------------------------------------------------------------------ */
static void texture_free(gl_texture* t) {
    if(t == NULL) return;
    free(t->rgba); free(t);
}
static var_t* gl_createTexture(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    gl_texture* t = (gl_texture*)calloc(1, sizeof(gl_texture));
    if(t == NULL) return var_new_null(vm);
    /* GL defaults: min NEAREST_MIPMAP_LINEAR, mag LINEAR, wrap REPEAT. We keep
     * a single mip level, so mipmap filters sample the base level. */
    t->min_filter = GL_NEAREST_MIPMAP_LINEAR;
    t->mag_filter = GL_LINEAR;
    t->wrap_s = t->wrap_t = GL_REPEAT;
    return var_new_obj(vm, g_tex_proto, t, (free_func_t)texture_free);
}
static gl_texture* arg_texture(var_t* env, int idx) {
    var_t* tv = js_arg(env, idx);
    return (tv != NULL && tv->type == V_OBJECT) ? (gl_texture*)tv->value : NULL;
}
static var_t* gl_activeTexture(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int unit = js_arg_int(env, 0) - GL_TEXTURE0;
    if(unit >= 0 && unit < GL_MAX_TEXTURE_UNITS) g->active_unit = unit;
    return NULL;
}
static var_t* gl_bindTexture(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int target = js_arg_int(env, 0);
    if(target != GL_TEXTURE_2D) return NULL;
    var_t* tv = js_arg(env, 1);
    gl_texture* t = arg_texture(env, 1);
    g->tex_unit[g->active_unit] = t;   /* NULL unbinds */
    gl_pin(&g->tex_unit_var[g->active_unit], t ? tv : NULL);
    return NULL;
}
static var_t* gl_texParameteri(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    gl_texture* t = g->tex_unit[g->active_unit];
    if(t == NULL) return NULL;
    int pname = js_arg_int(env, 1), param = js_arg_int(env, 2);
    if(pname == GL_TEXTURE_MIN_FILTER) t->min_filter = param;
    else if(pname == GL_TEXTURE_MAG_FILTER) t->mag_filter = param;
    else if(pname == GL_TEXTURE_WRAP_S) t->wrap_s = param;
    else if(pname == GL_TEXTURE_WRAP_T) t->wrap_t = param;
    return NULL;
}
static var_t* gl_pixelStorei(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int pname = js_arg_int(env, 0), param = js_arg_int(env, 1);
    if(gl_texdbg_on() && (pname == GL_UNPACK_FLIP_Y_WEBGL || pname == GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL))
        fprintf(stderr, "[texdbg] pixelStorei pname=%d param=%d\n", pname, param);
    if(pname == GL_UNPACK_FLIP_Y_WEBGL) g->unpack_flip_y = param ? 1 : 0;
    else if(pname == GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL) g->unpack_premult = param ? 1 : 0;
    else if(pname == GL_UNPACK_ALIGNMENT) {
        if(param == 1 || param == 2 || param == 4 || param == 8) g->unpack_alignment = param;
    }
    return NULL;
}
static var_t* gl_deleteTexture(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    gl_texture* t = arg_texture(env, 0);
    if(g == NULL || t == NULL) return NULL;
    t->deleted = 1;
    for(int i = 0; i < GL_MAX_TEXTURE_UNITS; ++i)
        if(g->tex_unit[i] == t) { g->tex_unit[i] = NULL; gl_pin(&g->tex_unit_var[i], NULL); }
    /* A deleted texture also detaches from any FBO color attachment. */
    if(g->fbo != NULL && g->fbo->color == t) {
        g->fbo->color = NULL;
        gl_pin(&g->fbo->color_var, NULL);
    }
    return NULL;   /* real free happens when the JS object is collected */
}

/* ------------------------------------------------------------------ */
/* Framebuffer / renderbuffer natives                                  */
/* ------------------------------------------------------------------ */
static void fbo_free(gl_fbo* f) {
    if(f == NULL) return;
    free(f->fb); free(f->depth); free(f);
}
/* The attached texture var is pinned (the fbo borrows its rgba store), so
 * the ref must drop in on_destroy while the var is still valid. */
static void fbo_on_destroy(void* vp) {
    var_t* v = (var_t*)vp;
    if(v == NULL) return;
    gl_fbo* f = (gl_fbo*)v->value;
    if(f == NULL) return;
    gl_pin(&f->color_var, NULL);
}
static var_t* gl_createFramebuffer(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    gl_fbo* f = (gl_fbo*)calloc(1, sizeof(gl_fbo));
    if(f == NULL) return var_new_null(vm);
    var_t* obj = var_new_obj(vm, g_fbo_proto, f, (free_func_t)fbo_free);
    if(obj == NULL) { fbo_free(f); return var_new_null(vm); }
    obj->on_destroy = fbo_on_destroy;
    return obj;
}
static gl_fbo* arg_fbo(var_t* env, int idx) {
    var_t* fv = js_arg(env, idx);
    return (fv != NULL && fv->type == V_OBJECT) ? (gl_fbo*)fv->value : NULL;
}
static gl_rbo* arg_rbo(var_t* env, int idx) {
    var_t* rv = js_arg(env, idx);
    return (rv != NULL && rv->type == V_OBJECT) ? (gl_rbo*)rv->value : NULL;
}
static var_t* gl_bindFramebuffer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL || js_arg_int(env, 0) != GL_FRAMEBUFFER) return NULL;
    var_t* fv = js_arg(env, 1);
    gl_fbo* f = arg_fbo(env, 1);
    g->fbo = f;   /* NULL binds the default framebuffer */
    if(gl_dbg_on()) { static int bd_n = 0;
        if(bd_n < 40) fprintf(stderr, "[glbind] cv=%p fbo=%p\n", g->canvas, (void*)f);
        bd_n++; }
    gl_pin(&g->fbo_var, f ? fv : NULL);
    return NULL;
}
static var_t* gl_framebufferTexture2D(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL || g->fbo == NULL) return NULL;
    if(js_arg_int(env, 0) != GL_FRAMEBUFFER) return NULL;
    if(js_arg_int(env, 1) != GL_COLOR_ATTACHMENT0) return NULL;
    if(js_arg_int(env, 2) != GL_TEXTURE_2D) return NULL;
    gl_fbo* f = g->fbo;
    var_t* tv = js_arg(env, 3);
    gl_texture* t = arg_texture(env, 3);
    f->color = t;
    if(gl_dbg_on()) { static int ft_n = 0;
        if(ft_n < 20) fprintf(stderr, "[glfbt] fbo=%p tex=%p rgba=%d wh=%dx%d\n",
                              (void*)f, (void*)t, t && t->rgba != NULL, t ? t->w : 0, t ? t->h : 0);
        ft_n++; }
    gl_pin(&f->color_var, t ? tv : NULL);
    /* Re-size the store when the attachment changes dims (or detaches). */
    if(f->fb != NULL && (t == NULL || t->w != f->w || t->h != f->h)) {
        free(f->fb); free(f->depth);
        f->fb = NULL; f->depth = NULL; f->w = 0; f->h = 0;
    }
    return NULL;
}
static var_t* gl_deleteFramebuffer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    gl_fbo* f = arg_fbo(env, 0);
    if(g == NULL || f == NULL) return NULL;
    f->deleted = 1;
    if(g->fbo == f) { g->fbo = NULL; gl_pin(&g->fbo_var, NULL); }
    return NULL;   /* real free happens when the JS object is collected */
}
static void rbo_free(gl_rbo* r) { free(r); }
static var_t* gl_createRenderbuffer(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    gl_rbo* r = (gl_rbo*)calloc(1, sizeof(gl_rbo));
    if(r == NULL) return var_new_null(vm);
    return var_new_obj(vm, g_rbo_proto, r, (free_func_t)rbo_free);
}
static var_t* gl_bindRenderbuffer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL || js_arg_int(env, 0) != GL_RENDERBUFFER) return NULL;
    var_t* rv = js_arg(env, 1);
    gl_rbo* r = arg_rbo(env, 1);
    g->rbo = r;
    gl_pin(&g->rbo_var, r ? rv : NULL);
    return NULL;
}
static var_t* gl_renderbufferStorage(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL || g->rbo == NULL) return NULL;
    if(js_arg_int(env, 0) != GL_RENDERBUFFER) return NULL;
    g->rbo->fmt = js_arg_int(env, 1);
    g->rbo->w = js_arg_int(env, 2);
    g->rbo->h = js_arg_int(env, 3);
    return NULL;
}
static var_t* gl_framebufferRenderbuffer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL || g->fbo == NULL) return NULL;
    if(js_arg_int(env, 0) != GL_FRAMEBUFFER) return NULL;
    int attachment = js_arg_int(env, 1);
    gl_rbo* r = arg_rbo(env, 3);
    if(attachment == GL_DEPTH_ATTACHMENT || attachment == GL_STENCIL_ATTACHMENT)
        g->fbo->has_depth = (r != NULL) ? 1 : 0;
    return NULL;
}
static var_t* gl_deleteRenderbuffer(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    gl_rbo* r = arg_rbo(env, 0);
    if(g == NULL || r == NULL) return NULL;
    r->deleted = 1;
    if(g->rbo == r) { g->rbo = NULL; gl_pin(&g->rbo_var, NULL); }
    return NULL;
}
static var_t* gl_checkFramebufferStatus(vm_t* vm, var_t* env, void* data) {
    (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL || js_arg_int(env, 0) != GL_FRAMEBUFFER) return var_new_int(vm, 0);
    if(g->fbo == NULL) return var_new_int(vm, GL_FRAMEBUFFER_COMPLETE);
    gl_texture* t = g->fbo->color;
    int st = (t != NULL && t->rgba != NULL && !t->deleted)
        ? GL_FRAMEBUFFER_COMPLETE : GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
    if(gl_dbg_on()) { static int fs_n = 0;
        if(fs_n < 20) fprintf(stderr, "[glfbs] fbo=%p tex=%p rgba=%d st=%d\n",
                              (void*)g->fbo, (void*)t, t && t->rgba != NULL, st);
        fs_n++; }
    return var_new_int(vm, st);
}

/* Bytes per pixel of an upload format (0 = unsupported). */
static int format_bpp(int fmt) {
    switch(fmt) {
        case GL_RGBA: return 4;
        case GL_RGB: return 3;
        case GL_LUMINANCE_ALPHA: return 2;
        case GL_LUMINANCE: case GL_ALPHA: return 1;
        default: return 0;
    }
}
/* Expand one source pixel (format bpp) into RGBA8, honouring premultiply. */
static void expand_pixel(const uint8_t* src, int fmt, int premult, uint8_t* dst) {
    uint8_t r = 0, g = 0, b = 0, a = 255;
    switch(fmt) {
        case GL_RGBA: r = src[0]; g = src[1]; b = src[2]; a = src[3]; break;
        case GL_RGB:  r = src[0]; g = src[1]; b = src[2]; break;
        case GL_LUMINANCE: r = g = b = src[0]; break;
        case GL_ALPHA: a = src[0]; break;
        case GL_LUMINANCE_ALPHA: r = g = b = src[0]; a = src[1]; break;
        default: break;
    }
    if(premult && a != 255) {
        r = (uint8_t)((r * a + 127) / 255);
        g = (uint8_t)((g * a + 127) / 255);
        b = (uint8_t)((b * a + 127) / 255);
    }
    dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = a;
}
/* Read element `i` of a typed array / JS array as a byte value. */
static uint8_t arr_byte(vm_t* vm, var_t* arr, int i) {
    var_t* e;
    if(var_is_typedarray(arr)) {
        e = var_typedarray_get_at(vm, arr, i);
        int v = (int)js_num(e);
        if(e) var_unref(e);
        return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
    node_t* nd = var_array_get(arr, i);
    e = (nd != NULL) ? nd->var : NULL;
    int v = (int)js_num(e);
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}
/* Allocate / resize a texture's RGBA8 store (zero-filled). */
static int tex_alloc(gl_texture* t, int w, int h) {
    if(w <= 0 || h <= 0 || w > 4096 || h > 4096) return 0;
    uint8_t* px = (uint8_t*)calloc((size_t)w * (size_t)h, 4);
    if(px == NULL) return 0;
    free(t->rgba);
    t->rgba = px; t->w = w; t->h = h;
    return 1;
}
/* Upload a byte array (typed array / JS array / NULL) into the texture at
 * (xoff,yoff). Rows are padded to UNPACK_ALIGNMENT. flip_y reverses row order
 * within the uploaded rect (WebGL unpack semantics). */
static void tex_upload_bytes(vm_t* vm, gl_ctx* g, gl_texture* t, int xoff, int yoff,
                             int w, int h, int fmt, var_t* pixels) {
    int bpp = format_bpp(fmt);
    if(bpp == 0 || t->rgba == NULL) return;
    int align = g->unpack_alignment ? g->unpack_alignment : 4;
    int rowbytes = w * bpp;
    int stride = (rowbytes + align - 1) / align * align;
    int total = stride * h;
    uint8_t* tmp = NULL;
    if(pixels != NULL && (var_is_typedarray(pixels) || pixels->is_array)) {
        int n = var_is_typedarray(pixels) ? var_get_int(var_find_own_member_var(pixels, "length"))
                                          : (int)var_array_size(pixels);
        if(n > total) n = total;
        tmp = (uint8_t*)malloc((size_t)(total > 0 ? total : 1));
        if(tmp == NULL) return;
        memset(tmp, 0, (size_t)total);
        for(int i = 0; i < n; ++i) tmp[i] = arr_byte(vm, pixels, i);
    }
    long upnz = 0;
    for(int row = 0; row < h; ++row) {
        int dstrow = g->unpack_flip_y ? (yoff + h - 1 - row) : (yoff + row);
        if(dstrow < 0 || dstrow >= t->h) continue;
        const uint8_t* src = tmp ? tmp + (size_t)row * stride : NULL;
        for(int x = 0; x < w; ++x) {
            int dstx = xoff + x;
            if(dstx < 0 || dstx >= t->w) continue;
            uint8_t* dst = t->rgba + ((size_t)dstrow * t->w + dstx) * 4;
            if(src) { expand_pixel(src + (size_t)x * bpp, fmt, g->unpack_premult, dst);
                      if(dst[3] != 0) upnz++; }
            else memset(dst, 0, 4);
        }
    }
    if(gl_texdbg_on())
        fprintf(stderr, "[texup] bytes t=%p off=%d,%d wh=%dx%d fmt=%d n=%d nz=%ld flip=%d\n",
                (void*)t, xoff, yoff, w, h, fmt,
                pixels ? (var_is_typedarray(pixels) ? var_get_int(var_find_own_member_var(pixels, "length")) : (int)var_array_size(pixels)) : -1,
                upnz, g->unpack_flip_y);
    free(tmp);
}
/* Copy an embedder bitmap into the texture store. `bmp` is either a raw
 * eweb_surface_t* (is_canvas=0: bitmap_data bulk access) or an EWebCanvas
 * registry handle (is_canvas=1: per-pixel get_pixel - the bitmap_* callbacks
 * would mis-cast the C++ object as a surface). Same flip_y row semantics as
 * the byte path; premultiply honoured. */
static void tex_upload_bitmap(gl_ctx* g, gl_texture* t, int xoff, int yoff,
                              void* bmp, int sw, int sh, int is_canvas, int flip_y) {
    if(t->rgba == NULL || bmp == NULL || sw <= 0 || sh <= 0) return;
    int bw = 0, bh = 0;
    uint32_t* data = (!is_canvas && g->cb.bitmap_data != NULL)
        ? g->cb.bitmap_data(g->embed_ctx, bmp, &bw, &bh) : NULL;
    /* Device-resolution backing: bw/bh may be dpr x the logical sw/sh (same
     * mapping as gfx.set_pixel/get_pixel). A linear data[row*bw+x] walk reads
     * interleaved half-rows at dpr>1 - skeletonised SDF glyphs downstream.
     * Index the block's top-left device pixel, symmetric with get_pixel. */
    int ddx = 1, ddy = 1;
    if(data != NULL && sw > 0 && sh > 0 && bw >= sw && bh >= sh) {
        ddx = bw / sw; ddy = bh / sh;
        if(ddx < 1) ddx = 1;
        if(ddy < 1) ddy = 1;
    }
    long upnz = 0, upr = 0, upg = 0, upb = 0;
    /* EWEB_TEXDBG: per-channel non-zero counts. The label FS reads the SDF
     * distance from the RED channel only (dist = distColor.r != 0. ? r : 0.),
     * so an atlas that is RGB=0 / A=distance - which is exactly what a
     * front-end TinySDF writes - yields dist 0 everywhere, alpha 0, and text
     * that is drawn but invisible. Counting alpha alone cannot see that. */
    for(int row = 0; row < sh; ++row) {
        int dstrow = flip_y ? (yoff + sh - 1 - row) : (yoff + row);
        if(dstrow < 0 || dstrow >= t->h) continue;
        for(int x = 0; x < sw; ++x) {
            int dstx = xoff + x;
            if(dstx < 0 || dstx >= t->w) continue;
            uint32_t c = 0;
            if(data != NULL && row * ddy < bh && x * ddx < bw)
                c = data[(size_t)(row * ddy) * bw + x * ddx];
            else if(g->cb.get_pixel != NULL) c = g->cb.get_pixel(g->embed_ctx, bmp, x, row);
            uint8_t a = (uint8_t)(c >> 24), r = (uint8_t)(c >> 16),
                    gg = (uint8_t)(c >> 8), b = (uint8_t)c;
            if(g->unpack_premult && a != 255) {
                r = (uint8_t)((r * a + 127) / 255);
                gg = (uint8_t)((gg * a + 127) / 255);
                b = (uint8_t)((b * a + 127) / 255);
            }
            uint8_t* dst = t->rgba + ((size_t)dstrow * t->w + dstx) * 4;
            dst[0] = r; dst[1] = gg; dst[2] = b; dst[3] = a;
            if(a != 0) upnz++;
            if(r != 0) upr++;
            if(gg != 0) upg++;
            if(b != 0) upb++;
        }
    }
    if(gl_texdbg_on())
        fprintf(stderr, "[texup] bmp t=%p off=%d,%d wh=%dx%d src=%p data=%p bwh=%dx%d canvas=%d nz=%ld nzR=%ld nzG=%ld nzB=%ld premult=%d flip=%d\n",
                (void*)t, xoff, yoff, sw, sh, bmp, (void*)data, bw, bh, is_canvas, upnz, upr, upg, upb,
                (int)g->unpack_premult, flip_y);
}
/* Class-name tag of a bridge instance (see js_canvas.c tag_class). */
static const char* obj_class_name(var_t* v) {
    if(v == NULL) return "";
    /* Walk the prototype chain: upgraded custom elements and subclass
     * wrappers carry their own prototype above the tagged bridge class. */
    var_t* proto = var_get_prototype(v);
    for(int hop = 0; proto != NULL && hop < 16; ++hop) {
        const char* s = var_get_str(var_find_own_member_var(proto, "__class_name"));
        if(gl_texdbg_on())
            fprintf(stderr, "[texdbg] classwalk hop=%d proto=%p name='%s'\n",
                    hop, (void*)proto, s ? s : "(none)");
        /* var_get_str(NULL) returns "" - only a non-empty tag is a hit. */
        if(s != NULL && s[0] != 0) return s;
        proto = var_get_prototype(proto);
    }
    return "";
}
/* Resolve a texImage2D source var to an embedder bitmap + dims. Own canvas
 * resolves through the context handle; <img> through bitmap_from_element
 * (the same decoded-image cache litehtml uses); a 2D context through its
 * .canvas. *is_canvas reports the handle kind (registry EWebCanvas vs raw
 * surface) so the upload path picks the right pixel accessor. Returns 1 on
 * success. */
static int tex_resolve_source(gl_ctx* g, var_t* src, void** bmp, int* w, int* h, int* is_canvas) {
    *bmp = NULL; *w = 0; *h = 0; *is_canvas = 0;
    if(g == NULL || src == NULL) return 0;
    if(g->canvas_el != NULL && src == g->canvas_el) {
        *bmp = g->canvas;
        *is_canvas = 1;
        if(g->cb.canvas_dims != NULL) g->cb.canvas_dims(g->embed_ctx, g->canvas, w, h);
        else { *w = g->w; *h = g->h; }
        return (*bmp != NULL && *w > 0 && *h > 0);
    }
    const char* cname = obj_class_name(src);
    if(!strcmp(cname, "CanvasRenderingContext2D")) {
        return tex_resolve_source(g, var_find_own_member_var(src, "canvas"), bmp, w, h, is_canvas);
    }
    if(!strcmp(cname, "ImageBitmap")) {
        /* createImageBitmap result (baidu mapgl text atlases): the decoded
         * surface is a raw embedder bitmap, not a registry canvas. */
        int iw = 0, ih = 0;
        void* s = js_web_imagebitmap_surface(src, &iw, &ih);
        if(s != NULL && iw > 0 && ih > 0) {
            *bmp = s; *w = iw; *h = ih; *is_canvas = 0;
            return 1;
        }
        return 0;
    }
    if(!strcmp(cname, "Element") && src->value != NULL) {
        /* <img>: the decoded bitmap from the container's image cache. */
        void* b = (g->cb.bitmap_from_element != NULL)
            ? g->cb.bitmap_from_element(g->embed_ctx, src->value) : NULL;
        if(b != NULL) {
            if(g->cb.bitmap_dims != NULL) g->cb.bitmap_dims(g->embed_ctx, b, w, h);
            if(*w <= 0 || *h <= 0) return 0;
            *bmp = b;
            return 1;
        }
        /* <canvas>: the element handle stays a litehtml element*; the backing
         * store lives in the embedder registry under the SAME key
         * js_el_getContext uses (id attr, else "@cv%p" of the handle).
         * Discriminate by the absent src attribute (an <img> always has one). */
        if(g->cb.canvas_create != NULL && g->cb.el_get_attr != NULL) {
            char* srcattr = g->cb.el_get_attr(g->embed_ctx, src->value, "src");
            int is_cv_el = (srcattr == NULL || srcattr[0] == 0);
            if(srcattr != NULL) mario_free(srcattr);
            if(is_cv_el) {
                char* id = g->cb.el_get_attr(g->embed_ctx, src->value, "id");
                char idbuf[48];
                const char* key = id;
                if(key == NULL || key[0] == 0) {
                    snprintf(idbuf, sizeof(idbuf), "@cv%p", src->value);
                    key = idbuf;
                }
                int cw = 300, ch = 150;
                char* aw = g->cb.el_get_attr(g->embed_ctx, src->value, "width");
                char* ah = g->cb.el_get_attr(g->embed_ctx, src->value, "height");
                if(aw != NULL) { int v = atoi(aw); if(v > 0) cw = v; mario_free(aw); }
                if(ah != NULL) { int v = atoi(ah); if(v > 0) ch = v; mario_free(ah); }
                /* LOOKUP FIRST. canvas_create with real dims RESIZES an existing
                 * backing store, and EWebCanvas::resize resets the bitmap even
                 * when the size is unchanged (spec: every width/height assignment
                 * resets it). That is exactly right for the width/height setters
                 * but destructive here: texImage2D(canvas) only needs the handle
                 * in order to READ it, so passing (cw,ch) wiped the very atlas it
                 * was about to upload - every SDF glyph the page had drawn was
                 * cleared before a single texel was read, which is why map labels
                 * never reached the screen. Negative dims mean "resolve only,
                 * never create, never resize"; fall back to a real create for a
                 * canvas that has no backing store yet. */
                void* b = g->cb.canvas_create(g->embed_ctx, key, -1, -1);
                if(b == NULL) b = g->cb.canvas_create(g->embed_ctx, key, cw, ch);
                /* EWEB_TEXDBG (temp): hit=1 means the lookup resolved an existing
                 * store (no resize, no clear); hit=0 means it had to be created. */
                if(getenv("EWEB_TEXDBG") != NULL) {
                    struct timeval tv;
                    gettimeofday(&tv, NULL);
                    fprintf(stderr, "[texsrc] t=%lld key=%s cw=%d ch=%d hit=%d\n",
                            (long long)tv.tv_sec * 1000 + (long long)(tv.tv_usec / 1000),
                            key, cw, ch, (b != NULL));
                }
                if(id != NULL) mario_free(id);
                if(b != NULL && g->cb.canvas_dims != NULL) {
                    g->cb.canvas_dims(g->embed_ctx, b, w, h);
                    if(*w > 0 && *h > 0) { *bmp = b; *is_canvas = 1; return 1; }
                }
            }
        }
    }
    return 0;
}
/* ImageData source: read .width/.height/.data straight off the instance. */
static int tex_upload_imagedata(vm_t* vm, gl_ctx* g, gl_texture* t, int xoff, int yoff, var_t* src) {
    int w = var_get_int(var_find_own_member_var(src, "width"));
    int h = var_get_int(var_find_own_member_var(src, "height"));
    var_t* px = var_find_own_member_var(src, "data");
    if(w <= 0 || h <= 0 || px == NULL) return 0;
    if(xoff == 0 && yoff == 0 && !tex_alloc(t, w, h)) return 0;
    tex_upload_bytes(vm, g, t, xoff, yoff, w, h, GL_RGBA, px);
    return 1;
}
/* EWEB_TEXDBG: atlas pixel-source shape dump (first 14 own member names). */
static void texsrc_shape_each(const char* key, void* value, void* user_data) {
    (void)value;
    int* mn = (int*)user_data;
    if(*mn < 14) { fprintf(stderr, " %s", key ? key : "?"); (*mn)++; }
}
static var_t* gl_texImage2D(vm_t* vm, var_t* env, void* data) {
    g_gl_work_seq++;
    (void)data;
    gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    if(js_arg_int(env, 0) != GL_TEXTURE_2D) return NULL;
    gl_texture* t = g->tex_unit[g->active_unit];
    if(t == NULL || js_arg_int(env, 1) != 0) return NULL;   /* base level only */
    int argc = js_arg_count(env);
    if(argc >= 9) {
        /* (target, level, internalformat, w, h, border, format, type, pixels) */
        int w = js_arg_int(env, 3), h = js_arg_int(env, 4);
        int fmt = js_arg_int(env, 6), type = js_arg_int(env, 7);
        if(type != GL_UNSIGNED_BYTE || format_bpp(fmt) == 0) return NULL;
        /* EWEB_TEXDBG: the SDF atlas arrived as a zero-length pixel array
         * (n=0 nz=0); name the source object's class/length/byteLength and
         * its backing buffer size to tell an empty view from a detached one. */
        if(gl_texdbg_on() && w * h >= 1000000) {
            var_t* px = js_arg(env, 8);
            var_t* bl = px ? var_find_own_member_var(px, "byteLength") : NULL;
            var_t* bf = px ? var_find_own_member_var(px, "buffer") : NULL;
            fprintf(stderr, "[texsrc] wh=%dx%d class='%s' len=%d bl=%d buf=%p bufsz=%d ta=%d\n",
                    w, h, obj_class_name(px),
                    px ? var_get_int(var_find_own_member_var(px, "length")) : -1,
                    bl ? var_get_int(bl) : -1, bf ? bf->value : NULL,
                    bf ? (int)bf->size : -1, px ? var_is_typedarray(px) : 0);
            if(px != NULL && !var_is_typedarray(px) && px->children.buckets != NULL) {
                fprintf(stderr, "[texsrc]   members(%u):", (unsigned)hash_map_size(&px->children));
                int mn = 0;
                hash_map_iterate(&px->children, texsrc_shape_each, &mn);
                fprintf(stderr, " proto='%s'\n", obj_class_name(var_get_prototype(px)));
            }
        }
        if(!tex_alloc(t, w, h)) return NULL;
        tex_upload_bytes(vm, g, t, 0, 0, w, h, fmt, js_arg(env, 8));
        return NULL;
    }
    if(argc >= 6) {
        /* (target, level, internalformat, format, type, source) */
        int type = js_arg_int(env, 4);
        if(type != GL_UNSIGNED_BYTE) return NULL;
        var_t* src = js_arg(env, 5);
        if(gl_texdbg_on())
            fprintf(stderr, "[texdbg] texImage2D6 src=%p class='%s'\n",
                    src ? src->value : NULL, obj_class_name(src));
        if(!strcmp(obj_class_name(src), "ImageData")) {
            tex_upload_imagedata(vm, g, t, 0, 0, src);
            return NULL;
        }
        void* bmp = NULL; int w = 0, h = 0, iscv = 0;
        int ok = tex_resolve_source(g, src, &bmp, &w, &h, &iscv);
        if(gl_texdbg_on())
            fprintf(stderr, "[texdbg] resolve ok=%d bmp=%p w=%d h=%d canvas=%d\n", ok, bmp, w, h, iscv);
        if(ok && tex_alloc(t, w, h))
            tex_upload_bitmap(g, t, 0, 0, bmp, w, h, iscv,
                              g->unpack_flip_y ^ js_web_imagebitmap_flipped(src));
    }
    return NULL;
}
static var_t* gl_texSubImage2D(vm_t* vm, var_t* env, void* data) {
    (void)data;
    gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    if(js_arg_int(env, 0) != GL_TEXTURE_2D) return NULL;
    gl_texture* t = g->tex_unit[g->active_unit];
    if(t == NULL || t->rgba == NULL || js_arg_int(env, 1) != 0) return NULL;
    int xoff = js_arg_int(env, 2), yoff = js_arg_int(env, 3);
    int argc = js_arg_count(env);
    if(argc >= 9) {
        int w = js_arg_int(env, 4), h = js_arg_int(env, 5);
        int fmt = js_arg_int(env, 6), type = js_arg_int(env, 7);
        if(type != GL_UNSIGNED_BYTE || format_bpp(fmt) == 0) return NULL;
        tex_upload_bytes(vm, g, t, xoff, yoff, w, h, fmt, js_arg(env, 8));
        return NULL;
    }
    if(argc >= 7) {
        int type = js_arg_int(env, 5);
        if(type != GL_UNSIGNED_BYTE) return NULL;
        var_t* src = js_arg(env, 6);
        if(gl_texdbg_on())
            fprintf(stderr, "[texdbg] texSubImage2D7 t=%p off=%d,%d class='%s'\n",
                    (void*)t, xoff, yoff, obj_class_name(src));
        if(!strcmp(obj_class_name(src), "ImageData")) {
            tex_upload_imagedata(vm, g, t, xoff, yoff, src);
            return NULL;
        }
        void* bmp = NULL; int w = 0, h = 0, iscv = 0;
        int ok = tex_resolve_source(g, src, &bmp, &w, &h, &iscv);
        if(gl_texdbg_on())
            fprintf(stderr, "[texdbg] sub resolve ok=%d bmp=%p w=%d h=%d canvas=%d\n", ok, bmp, w, h, iscv);
        if(ok)
            tex_upload_bitmap(g, t, xoff, yoff, bmp, w, h, iscv,
                              g->unpack_flip_y ^ js_web_imagebitmap_flipped(src));
    }
    return NULL;
}
/* readPixels: copy the real framebuffer into a Uint8Array (RGBA/UNSIGNED_BYTE
 * is the WebGL-guaranteed combination). GL origin is bottom-left; our fb row 0
 * is top, so rows are flipped on the way out. Out-of-rect pixels read 0. */
static var_t* gl_readPixels(vm_t* vm, var_t* env, void* data) {
    (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int x = js_arg_int(env, 0), y = js_arg_int(env, 1);
    int w = js_arg_int(env, 2), h = js_arg_int(env, 3);
    int fmt = js_arg_int(env, 4), type = js_arg_int(env, 5);
    var_t* px = js_arg(env, 6);
    if(px == NULL || !var_is_typedarray(px)) return NULL;
    if(fmt != GL_RGBA || type != GL_UNSIGNED_BYTE) return NULL;
    if(w <= 0 || h <= 0) return NULL;
    int n = var_get_int(var_find_own_member_var(px, "length"));
    int tw = 0, th = 0;
    uint32_t* fb = gl_target(g, &tw, &th, NULL);
    for(int row = 0; row < h; ++row) {
        for(int col = 0; col < w; ++col) {
            int i = (row * w + col) * 4;
            if(i + 3 >= n) return NULL;
            int fx = x + col, fy = th - 1 - (y + row);
            uint32_t c = (fx >= 0 && fx < tw && fy >= 0 && fy < th)
                ? fb[fy * tw + fx] : 0;
            var_typedarray_set_at(vm, px, (int64_t)i + 0, var_new_int(vm, (c >> 16) & 0xff));
            var_typedarray_set_at(vm, px, (int64_t)i + 1, var_new_int(vm, (c >> 8) & 0xff));
            var_typedarray_set_at(vm, px, (int64_t)i + 2, var_new_int(vm, c & 0xff));
            var_typedarray_set_at(vm, px, (int64_t)i + 3, var_new_int(vm, (c >> 24) & 0xff));
        }
    }
    return NULL;
}
/* ------------------------------------------------------------------ */
/* State natives                                                       */
/* ------------------------------------------------------------------ */
static var_t* gl_clearColor(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    g->clear_r = (float)js_arg_num(env, 0); g->clear_g = (float)js_arg_num(env, 1);
    g->clear_b = (float)js_arg_num(env, 2); g->clear_a = (float)js_arg_num(env, 3);
    g->clear_color = pack_rgba(g->clear_r, g->clear_g, g->clear_b, g->clear_a);
    if(gl_dbg_on()) { static int cc_n = 0;
        if(cc_n < 30) fprintf(stderr, "[glclearcolor] cv=%p = %08x\n", g->canvas, g->clear_color);
        cc_n++; }
    return NULL;
}
static var_t* gl_clear(vm_t* vm, var_t* env, void* data) {
    g_gl_work_seq++;
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int tw = 0, th = 0; float* depth = NULL;
    uint32_t* fb = gl_target(g, &tw, &th, &depth);
    for(int i = 0; i < tw * th; ++i) {
        fb[i] = g->clear_color;
        if(depth) depth[i] = g->clear_depth;
    }
    if(g->fbo == NULL) gl_dirty_full(g);
    if(gl_dbg_on()) { static int cl_n = 0;
        if(cl_n < 60) fprintf(stderr, "[glclear] cv=%p fbo=%d color=%08x wh=%dx%d\n",
            g->canvas, g->fbo != NULL, g->clear_color, tw, th);
        cl_n++; }
    if(g->fbo != NULL) gl_flush_fbo(g);   /* default-fb push stays deferred */
    return NULL;
}
static var_t* gl_viewport(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    g->vp_x = js_arg_int(env, 0); g->vp_y = js_arg_int(env, 1);
    g->vp_w = js_arg_int(env, 2); g->vp_h = js_arg_int(env, 3);
    return NULL;
}
static var_t* gl_enable(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int cap = js_arg_int(env, 0);
    if(cap == GL_BLEND) g->blend_enabled = 1;
    else if(cap == GL_DEPTH_TEST) g->depth_test_enabled = 1;
    else if(cap == GL_CULL_FACE) g->cull_enabled = 1;
    else if(cap == GL_SCISSOR_TEST) g->scissor_enabled = 1;
    if(gl_dbg_on()) { static int en_n = 0;
        if(en_n < 240) fprintf(stderr, "[glen] +%d cull=%d depth=%d blend=%d scis=%d\n", cap, g->cull_enabled, g->depth_test_enabled, g->blend_enabled, g->scissor_enabled);
        en_n++; }
    return NULL;
}
static var_t* gl_disable(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return NULL;
    int cap = js_arg_int(env, 0);
    if(cap == GL_BLEND) g->blend_enabled = 0;
    else if(cap == GL_DEPTH_TEST) g->depth_test_enabled = 0;
    else if(cap == GL_CULL_FACE) g->cull_enabled = 0;
    else if(cap == GL_SCISSOR_TEST) g->scissor_enabled = 0;
    if(gl_dbg_on()) { static int di_n = 0;
        if(di_n < 240) fprintf(stderr, "[glen] -%d cull=%d depth=%d blend=%d scis=%d\n", cap, g->cull_enabled, g->depth_test_enabled, g->blend_enabled, g->scissor_enabled);
        di_n++; }
    return NULL;
}
static var_t* gl_isEnabled(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL) return var_new_bool(vm, false);
    int cap = js_arg_int(env, 0);
    int on = (cap == GL_BLEND) ? g->blend_enabled :
             (cap == GL_DEPTH_TEST) ? g->depth_test_enabled :
             (cap == GL_CULL_FACE) ? g->cull_enabled :
             (cap == GL_SCISSOR_TEST) ? g->scissor_enabled : 0;
    return var_new_bool(vm, on != 0);
}
static var_t* gl_blendFunc(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g) { g->blend_src = js_arg_int(env, 0); g->blend_dst = js_arg_int(env, 1); }
    return NULL;
}
static var_t* gl_cullFace(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g) g->cull_mode = js_arg_int(env, 0);
    return NULL;
}
static var_t* gl_frontFace(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g) g->front_face = js_arg_int(env, 0);
    return NULL;
}
static var_t* gl_depthFunc(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g) g->depth_func = js_arg_int(env, 0);
    return NULL;
}
static var_t* gl_depthMask(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g) g->depth_mask = js_truthy(js_arg(env, 0)) ? 1 : 0;
    return NULL;
}
static var_t* gl_clearDepth(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g) { float d = (float)js_arg_num(env, 0); if(d < 0) d = 0; if(d > 1) d = 1; g->clear_depth = d; }
    return NULL;
}
static var_t* gl_depthRange(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g) { g->depth_near = (float)js_arg_num(env, 0); g->depth_far = (float)js_arg_num(env, 1); }
    return NULL;
}
/* Depth test per GL depthFunc. `dz` is the fragment's window-space depth. */
static int gl_depth_pass(int func, float dz, float buf) {
    switch(func) {
        case GL_NEVER:    return 0;
        case GL_LESS:     return dz <  buf;
        case GL_EQUAL:    return dz == buf;
        case GL_LEQUAL:   return dz <= buf;
        case GL_GREATER:  return dz >  buf;
        case GL_NOTEQUAL: return dz != buf;
        case GL_GEQUAL:   return dz >= buf;
        default:          return 1;   /* GL_ALWAYS */
    }
}
static var_t* gl_getError(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data; return var_new_int(vm, GL_NO_ERROR);
}
static var_t* gl_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data; return NULL;   /* accepted-but-inert calls */
}

/* ------------------------------------------------------------------ */
/* Query natives (HONEST software identity - never a fabricated GPU)   */
/* ------------------------------------------------------------------ */
static var_t* gl_getParameter(vm_t* vm, var_t* env, void* data) {
    (void)data; gl_ctx* g = this_ctx(env);
    int pname = js_arg_int(env, 0);
    switch(pname) {
        case GL_VENDOR:   return var_new_str(vm, "WebKit");
        case GL_RENDERER: return var_new_str(vm, "WebKit WebGL");
        case GL_VERSION:  return var_new_str(vm, "WebGL 1.0");
        case GL_SHADING_LANGUAGE_VERSION: return var_new_str(vm, "WebGL GLSL ES 1.0");
        /* Honest unmasked identity: a real software rasterizer, NOT a GPU lie. */
        case GL_UNMASKED_VENDOR_WEBGL:   return var_new_str(vm, "ewebview");
        case GL_UNMASKED_RENDERER_WEBGL: return var_new_str(vm, "ewebview software rasterizer");
        case GL_MAX_VERTEX_ATTRIBS:      return var_new_int(vm, GL_MAX_ATTRIBS);
        case GL_MAX_VERTEX_UNIFORM_VECTORS:  return var_new_int(vm, 256);
        case GL_MAX_FRAGMENT_UNIFORM_VECTORS: return var_new_int(vm, 256);
        case GL_MAX_VARYING_VECTORS:     return var_new_int(vm, 16);
        case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS: return var_new_int(vm, 16);
        case GL_MAX_TEXTURE_IMAGE_UNITS: return var_new_int(vm, 16);
        case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: return var_new_int(vm, 32);
        case GL_MAX_TEXTURE_SIZE:        return var_new_int(vm, 4096);
        case GL_MAX_RENDERBUFFER_SIZE:   return var_new_int(vm, 4096);
        case GL_RED_BITS:   return var_new_int(vm, 8);
        case GL_GREEN_BITS: return var_new_int(vm, 8);
        case GL_BLUE_BITS:  return var_new_int(vm, 8);
        case GL_ALPHA_BITS: return var_new_int(vm, 8);
        case GL_DEPTH_BITS: return var_new_int(vm, 24);
        case GL_STENCIL_BITS: return var_new_int(vm, 8);
        case GL_UNPACK_FLIP_Y_WEBGL: return var_new_bool(vm, g && g->unpack_flip_y);
        case GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL: return var_new_bool(vm, g && g->unpack_premult);
        case GL_UNPACK_COLORSPACE_CONVERSION_WEBGL: return var_new_int(vm, 0x9244);
        case GL_MAX_VIEWPORT_DIMS:
        case GL_ALIASED_LINE_WIDTH_RANGE:
        case GL_ALIASED_POINT_SIZE_RANGE: {
            var_t* a = var_new_array(vm);
            if(pname == GL_MAX_VIEWPORT_DIMS) { var_array_add(a, var_new_int(vm, 4096)); var_array_add(a, var_new_int(vm, 4096)); }
            else if(pname == GL_ALIASED_LINE_WIDTH_RANGE) { var_array_add(a, var_new_float(vm, 1.0f)); var_array_add(a, var_new_float(vm, 1.0f)); }
            else { var_array_add(a, var_new_float(vm, 1.0f)); var_array_add(a, var_new_float(vm, 255.0f)); }
            return a;
        }
        default: break;
    }
    /* A few state values that depend on the live context. */
    if(pname == GL_TEXTURE_BINDING_2D) {
        if(g == NULL || g->tex_unit_var[g->active_unit] == NULL) return var_new_null(vm);
        return var_ref(g->tex_unit_var[g->active_unit]);
    }
    if(pname == 0x8894 /*ARRAY_BUFFER_BINDING*/ && g) {
        if(g->array_buffer_var == NULL) return var_new_null(vm);
        return var_ref(g->array_buffer_var);
    }
    if(pname == 0x8895 /*ELEMENT_ARRAY_BUFFER_BINDING*/ && g) {
        if(g->element_buffer_var == NULL) return var_new_null(vm);
        return var_ref(g->element_buffer_var);
    }
    if(pname == GL_FRAMEBUFFER_BINDING) {
        if(g == NULL || g->fbo_var == NULL) return var_new_null(vm);
        return var_ref(g->fbo_var);
    }
    if(pname == GL_RENDERBUFFER_BINDING) {
        if(g == NULL || g->rbo_var == NULL) return var_new_null(vm);
        return var_ref(g->rbo_var);
    }
    if(pname == 0x0BA2 /*VIEWPORT*/ && g) {
        var_t* a = var_new_array(vm);
        var_array_add(a, var_new_int(vm, g->vp_x)); var_array_add(a, var_new_int(vm, g->vp_y));
        var_array_add(a, var_new_int(vm, g->vp_w)); var_array_add(a, var_new_int(vm, g->vp_h));
        return a;
    }
    if(pname == 0x1F01 /*RENDERER dup*/) return var_new_str(vm, "WebKit WebGL");
    return var_new_null(vm);
}
static var_t* gl_getSupportedExtensions(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    /* Only extensions we genuinely implement are advertised - advertising an
     * unimplemented one would let a page rely on behaviour we cannot honour. */
    var_t* a = var_new_array(vm);
    var_array_add(a, var_new_str(vm, "WEBGL_debug_renderer_info"));
    var_array_add(a, var_new_str(vm, "ANGLE_instanced_arrays"));
    /* drawElements / drawElementsInstancedANGLE decode GL_UNSIGNED_INT index
     * buffers, so the uint-index extension is genuinely honoured. amap's
     * wrapper checks getSupportedExtensions() and logs "supportedExtension
     * not exist" per label batch without it, then skips the batch - the map
     * canvas stayed grey with decoded tiles in hand. Always advertise. */
    var_array_add(a, var_new_str(vm, "OES_element_index_uint"));
    return a;
}
static var_t* gl_getExtension(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* m = mstr_new("");
    const char* name = js_cstr(js_arg(env, 0), m);
    var_t* r;
    if(name && !strcmp(name, "WEBGL_debug_renderer_info")) {
        r = plain_obj(vm);
        var_add(r, "UNMASKED_VENDOR_WEBGL",   var_new_int(vm, GL_UNMASKED_VENDOR_WEBGL));
        var_add(r, "UNMASKED_RENDERER_WEBGL", var_new_int(vm, GL_UNMASKED_RENDERER_WEBGL));
    } else if(name && !strcmp(name, "ANGLE_instanced_arrays")) {
        /* One cached object per context (pages cache the handle). The hidden
         * @@glctx ref keeps the context alive while the extension is held and
         * lets the methods find it with `this` = the extension object. */
        gl_ctx* g = this_ctx(env);
        var_t* cv = js_this(env);
        if(g == NULL || cv == NULL) { mstr_free(m); return var_new_null(vm); }
        if(g->angle_var != NULL) {
            r = g->angle_var;
            var_ref(r);
        } else {
            r = plain_obj(vm);
            vm->gc.gc_defer++;
            var_ref(cv);
            node_t* cn = var_add(r, "@@glctx", cv);
            if(cn != NULL) { cn->invisable = 1; cn->be_unenumerable = 1; }
            vm_reg_native_on(vm, r, "vertexAttribDivisorANGLE(index, divisor)", gl_vertexAttribDivisorANGLE, NULL);
            vm_reg_native_on(vm, r, "drawArraysInstancedANGLE(mode, first, count, primcount)", gl_drawArraysInstancedANGLE, NULL);
            vm_reg_native_on(vm, r, "drawElementsInstancedANGLE(mode, count, type, offset, primcount)", gl_drawElementsInstancedANGLE, NULL);
            vm->gc.gc_defer--;
            gl_pin(&g->angle_var, r);
        }
    } else if(name && !strcmp(name, "OES_element_index_uint")) {
        /* Marker extension (no methods): uint32 index buffers are decoded by
         * gl_index_at on both drawElements paths. */
        r = plain_obj(vm);
    } else {
        r = var_new_null(vm);   /* unsupported extension -> null (spec) */
    }
    mstr_free(m);
    return r;
}
static var_t* gl_getShaderPrecisionFormat(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    int ptype = js_arg_int(env, 1);
    int precision, rmin, rmax;
    switch(ptype) {
        case GL_LOW_FLOAT:    precision = 8;  rmin = 127; rmax = 127; break;
        case GL_MEDIUM_FLOAT: precision = 23; rmin = 127; rmax = 127; break;
        case GL_HIGH_FLOAT:   precision = 23; rmin = 127; rmax = 127; break;
        case GL_LOW_INT:      precision = 0;  rmin = 31;  rmax = 30;  break;
        case GL_MEDIUM_INT:   precision = 0;  rmin = 31;  rmax = 30;  break;
        case GL_HIGH_INT:     precision = 0;  rmin = 31;  rmax = 30;  break;
        default:              precision = 23; rmin = 127; rmax = 127; break;
    }
    var_t* o = plain_obj(vm);
    var_add(o, "rangeMin",  var_new_int(vm, rmin));
    var_add(o, "rangeMax",  var_new_int(vm, rmax));
    var_add(o, "precision", var_new_int(vm, precision));
    return o;
}
static var_t* gl_getContextAttributes(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* o = plain_obj(vm);
    var_add(o, "alpha", var_new_bool(vm, true));
    var_add(o, "depth", var_new_bool(vm, true));
    var_add(o, "stencil", var_new_bool(vm, false));
    var_add(o, "antialias", var_new_bool(vm, false));
    var_add(o, "premultipliedAlpha", var_new_bool(vm, true));
    var_add(o, "preserveDrawingBuffer", var_new_bool(vm, false));
    return o;
}
static var_t* gl_get_canvas(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g == NULL || g->canvas_el == NULL) return var_new_null(vm);
    return var_ref(g->canvas_el);
}
/* flush()/finish(): the page explicitly asks for the drawing to be visible —
 * sync the bound FBO texture and push any pending default-fb pixels now. */
static var_t* gl_flush_finish(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; gl_ctx* g = this_ctx(env);
    if(g != NULL) {
        if(g->fbo != NULL) gl_flush_fbo(g);
        gl_flush_canvas(g);
    }
    return NULL;
}
/* drawingBufferWidth/Height: the actual framebuffer dimensions (spec: may be
 * smaller than canvas.width/height on devicePixelRatio clamping; ours is 1:1).
 * AMap 2.0's capability probe rejects any context where these are undefined
 * (`n.drawingBufferWidth!==k.width` -> false), so without them every WebGL
 * renderer selection silently falls back even though the context is real. */
static var_t* gl_get_drawingBufferWidth(vm_t* vm, var_t* env, void* data) {
    (void)data; gl_ctx* g = this_ctx(env);
    return var_new_int(vm, (g != NULL) ? g->w : 0);
}
static var_t* gl_get_drawingBufferHeight(vm_t* vm, var_t* env, void* data) {
    (void)data; gl_ctx* g = this_ctx(env);
    return var_new_int(vm, (g != NULL) ? g->h : 0);
}
/* ------------------------------------------------------------------ */
/* Context teardown + creation                                         */
/* ------------------------------------------------------------------ */
static void gl_ctx_free(void* p) {
    gl_ctx* g = (gl_ctx*)p;
    if(g == NULL) return;
    free(g->fb); free(g->depth); free(g);
}
/* on_destroy runs while the var is still valid: drop the ref'd canvas Element
 * (the gl_ctx holds a var_t* reference, so it must be released here, not in the
 * plain free_func - see the C-struct-holding-var guardrail). */
static void gl_ctx_on_destroy(void* vp) {
    var_t* v = (var_t*)vp;
    if(v == NULL) return;
    gl_ctx* g = (gl_ctx*)v->value;
    if(g == NULL) return;
    /* Unhook the canvas sync BEFORE anything else: the embedder may read the
     * canvas during teardown and must not call back into a dying context. */
    if(g->cb.canvas_set_sync != NULL && g->canvas != NULL)
        g->cb.canvas_set_sync(g->embed_ctx, g->canvas, NULL, NULL);
    for(int i = 0; i < g_n_live_ctx; ++i) {
        if(g_live_ctx[i] == g) {
            g_live_ctx[i] = g_live_ctx[--g_n_live_ctx];
            break;
        }
    }
    if(g->canvas_el != NULL) { var_unref(g->canvas_el); g->canvas_el = NULL; }
    gl_pin(&g->program_var, NULL);
    gl_pin(&g->array_buffer_var, NULL);
    gl_pin(&g->element_buffer_var, NULL);
    for(int i = 0; i < GL_MAX_ATTRIBS; ++i) gl_pin(&g->attrib[i].buffer_var, NULL);
    for(int i = 0; i < GL_MAX_TEXTURE_UNITS; ++i) gl_pin(&g->tex_unit_var[i], NULL);
    gl_pin(&g->fbo_var, NULL);
    gl_pin(&g->rbo_var, NULL);
    gl_pin(&g->angle_var, NULL);
}

var_t* js_webgl_create_context(vm_t* vm, int w, int h,
                               void* embed_ctx, void* canvas,
                               webgl_set_pixel_fn setpx, var_t* canvas_el,
                               const struct js_canvas_callbacks* cb) {
    /* The pins must belong to THIS vm (see g_reg_vm). */
    if(vm == NULL || g_reg_vm != vm || g_ctx_proto == NULL) return var_new_null(vm);
    if(w <= 0) w = 300;
    if(h <= 0) h = 150;
    gl_ctx* g = (gl_ctx*)calloc(1, sizeof(gl_ctx));
    if(g == NULL) return var_new_null(vm);
    g->w = w; g->h = h;
    { const char* e = getenv("EWEB_GL_NVCACHE"); if(e) g_nvcache_on = atoi(e); }
    g->fb = (uint32_t*)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    g->depth = (float*)calloc((size_t)w * (size_t)h, sizeof(float));
    if(g->fb == NULL) { free(g->depth); free(g); return var_new_null(vm); }
    if(g->depth) for(int i = 0; i < w * h; ++i) g->depth[i] = 1.0f;
    g->clear_color = 0;
    g->vp_x = 0; g->vp_y = 0; g->vp_w = w; g->vp_h = h;
    g->front_face = GL_CCW; g->cull_mode = GL_BACK;
    g->depth_func = GL_LESS; g->depth_mask = 1;
    g->depth_near = 0.0f; g->depth_far = 1.0f; g->clear_depth = 1.0f;
    g->blend_src = GL_ONE; g->blend_dst = GL_ZERO;
    g->embed_ctx = embed_ctx; g->canvas = canvas; g->setpx = setpx;
    if(gl_dbg_on())
        fprintf(stderr, "[glcreate] cv=%p el=%p wh=%dx%d\n", canvas, (void*)canvas_el, w, h);
    if(cb != NULL) g->cb = *cb;
    /* Deferred flush: the embedder calls gl_canvas_sync right before reading
     * the canvas pixels (composite / get_pixel / drawImage source). */
    if(g->cb.canvas_set_sync != NULL && canvas != NULL)
        g->cb.canvas_set_sync(embed_ctx, canvas, gl_canvas_sync, g);
    g->unpack_alignment = 4;   /* GL default */
    g->dx0 = 1; g->dy0 = 1; g->dx1 = 0; g->dy1 = 0;   /* empty dirty rect */
    if(canvas_el != NULL) g->canvas_el = var_ref(canvas_el);
    var_t* obj = var_new_obj(vm, g_ctx_proto, g, gl_ctx_free);
    if(obj == NULL) { if(g->canvas_el) var_unref(g->canvas_el); gl_ctx_free(g); return var_new_null(vm); }
    obj->on_destroy = gl_ctx_on_destroy;
    if(g_n_live_ctx < (int)(sizeof(g_live_ctx)/sizeof(g_live_ctx[0])))
        g_live_ctx[g_n_live_ctx++] = g;
    return obj;
}

void js_webgl_resize_canvas(void* canvas, int w, int h) {
    if(canvas == NULL) return;
    if(w <= 0) w = 300;
    if(h <= 0) h = 150;
    for(int i = 0; i < g_n_live_ctx; ++i) {
        gl_ctx* g = g_live_ctx[i];
        if(g == NULL || g->canvas != canvas) continue;
        if(g->w == w && g->h == h) continue;
        uint32_t* fb = (uint32_t*)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
        float* dp = (float*)calloc((size_t)w * (size_t)h, sizeof(float));
        if(fb == NULL) { free(dp); continue; }
        if(dp != NULL) for(int k = 0; k < w * h; ++k) dp[k] = 1.0f;
        free(g->fb); free(g->depth);
        g->fb = fb; g->depth = dp;
        g->w = w; g->h = h;
        g->vp_x = 0; g->vp_y = 0; g->vp_w = w; g->vp_h = h;
        g->dx0 = 1; g->dy0 = 1; g->dx1 = 0; g->dy1 = 0;   /* empty dirty rect */
        g->flush_pending = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Registration                                                        */
/* ------------------------------------------------------------------ */
static void add_const(vm_t* vm, var_t* proto, const char* name, int val) {
    var_add(proto, name, var_new_int(vm, val));
}
static void tag_tostring(vm_t* vm, var_t* proto, const char* name) {
    if(proto == NULL) return;
    node_t* n = var_add(proto, SYMKEY_TOSTRINGTAG, var_new_str(vm, name));
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
}
/* Opt-in call trace (EWEB_GLTRACE=1): every context method logs its name in
 * invocation order so a fingerprint-SDK abort can be pinned to the last call
 * before silence. Off by default and a single getenv-cached branch otherwise. */
typedef struct gl_regent { const char* decl; int namelen; native_func_t fn; } gl_regent;
static gl_regent g_regents[256];
static int       g_nregents = 0;
static int       gl_trace_on = -1;
static var_t* gl_tramp(vm_t* vm, var_t* env, void* data) {
    gl_regent* e = (gl_regent*)data;
    if(gl_trace_on < 0) gl_trace_on = (getenv("EWEB_GLTRACE") != NULL) ? 1 : 0;
    if(gl_trace_on && e != NULL)
        fprintf(stderr, "[gltrace] %.*s\n", e->namelen, e->decl);
    return e->fn(vm, env, NULL);
}
static void reg(vm_t* vm, var_t* cls, const char* decl, native_func_t fn) {
    if(g_nregents < 256) {
        int i = 0;
        while(decl[i] != 0 && decl[i] != '(') i++;
        g_regents[g_nregents].decl = decl;
        g_regents[g_nregents].namelen = i;
        g_regents[g_nregents].fn = fn;
        vm_reg_native(vm, cls, decl, gl_tramp, &g_regents[g_nregents]);
        g_nregents++;
        return;
    }
    vm_reg_native(vm, cls, decl, fn, NULL);
}

/* Drop the pins when their VM closes: vm_close() frees every var they point
 * at, and the next VM re-registers from scratch. */
static void gl_unpin(void) {
    g_ctx_cls = NULL;   g_ctx_proto = NULL;
    g_buf_cls = NULL;   g_buf_proto = NULL;
    g_shd_cls = NULL;   g_shd_proto = NULL;
    g_prg_cls = NULL;   g_prg_proto = NULL;
    g_uloc_cls = NULL;  g_uloc_proto = NULL;
    g_ainfo_cls = NULL; g_ainfo_proto = NULL;
    g_tex_cls = NULL;   g_tex_proto = NULL;
    g_fbo_cls = NULL;   g_fbo_proto = NULL;
    g_rbo_cls = NULL;   g_rbo_proto = NULL;
    g_nregents = 0;
    g_reg_vm = NULL;
    g_n_live_ctx = 0;
}

static void gl_vm_close(void* data) {
    if(g_reg_vm == (vm_t*)data)
        gl_unpin();
}

bool js_webgl_register(vm_t* vm) {
    if(vm == NULL) return false;
    if(g_reg_vm == vm) return true;
    /* A different (or no) VM owns the pins: they are stale for this one. */
    gl_unpin();

    /* Pin every class var (kept alive for the vm lifetime) and build instances
     * from the pinned prototype directly - never by global-name lookup, which a
     * page could overwrite to hijack construction. */
    g_ctx_cls   = vm_new_class(vm, "WebGLRenderingContext");
    g_buf_cls   = vm_new_class(vm, "WebGLBuffer");
    g_shd_cls   = vm_new_class(vm, "WebGLShader");
    g_prg_cls   = vm_new_class(vm, "WebGLProgram");
    g_uloc_cls  = vm_new_class(vm, "WebGLUniformLocation");
    g_ainfo_cls = vm_new_class(vm, "WebGLActiveInfo");
    g_tex_cls   = vm_new_class(vm, "WebGLTexture");
    g_fbo_cls   = vm_new_class(vm, "WebGLFramebuffer");
    g_rbo_cls   = vm_new_class(vm, "WebGLRenderbuffer");
    if(g_ctx_cls == NULL) return false;
    g_ctx_cls = var_ref(g_ctx_cls);
    if(g_buf_cls)   g_buf_cls = var_ref(g_buf_cls);
    if(g_shd_cls)   g_shd_cls = var_ref(g_shd_cls);
    if(g_prg_cls)   g_prg_cls = var_ref(g_prg_cls);
    if(g_uloc_cls)  g_uloc_cls = var_ref(g_uloc_cls);
    if(g_ainfo_cls) g_ainfo_cls = var_ref(g_ainfo_cls);
    if(g_tex_cls)   g_tex_cls = var_ref(g_tex_cls);
    if(g_fbo_cls)   g_fbo_cls = var_ref(g_fbo_cls);
    if(g_rbo_cls)   g_rbo_cls = var_ref(g_rbo_cls);
    g_ctx_proto   = var_get_prototype(g_ctx_cls);
    g_buf_proto   = g_buf_cls   ? var_get_prototype(g_buf_cls)   : NULL;
    g_shd_proto   = g_shd_cls   ? var_get_prototype(g_shd_cls)   : NULL;
    g_prg_proto   = g_prg_cls   ? var_get_prototype(g_prg_cls)   : NULL;
    g_uloc_proto  = g_uloc_cls  ? var_get_prototype(g_uloc_cls)  : NULL;
    g_ainfo_proto = g_ainfo_cls ? var_get_prototype(g_ainfo_cls) : NULL;
    g_tex_proto   = g_tex_cls   ? var_get_prototype(g_tex_cls)   : NULL;
    g_fbo_proto   = g_fbo_cls   ? var_get_prototype(g_fbo_cls)   : NULL;
    g_rbo_proto   = g_rbo_cls   ? var_get_prototype(g_rbo_cls)   : NULL;
    tag_tostring(vm, g_ctx_proto,   "WebGLRenderingContext");
    tag_tostring(vm, g_buf_proto,   "WebGLBuffer");
    tag_tostring(vm, g_shd_proto,   "WebGLShader");
    tag_tostring(vm, g_prg_proto,   "WebGLProgram");
    tag_tostring(vm, g_uloc_proto,  "WebGLUniformLocation");
    tag_tostring(vm, g_ainfo_proto, "WebGLActiveInfo");
    tag_tostring(vm, g_tex_proto,   "WebGLTexture");
    tag_tostring(vm, g_fbo_proto,   "WebGLFramebuffer");
    tag_tostring(vm, g_rbo_proto,   "WebGLRenderbuffer");

    /* ---- methods ---- */
    reg(vm, g_ctx_cls, "createBuffer()",                              gl_createBuffer);
    reg(vm, g_ctx_cls, "bindBuffer(target, buffer)",                  gl_bindBuffer);
    reg(vm, g_ctx_cls, "bufferData(target, data, usage)",             gl_bufferData);
    reg(vm, g_ctx_cls, "bufferSubData(target, offset, data)",         gl_bufferSubData);
    reg(vm, g_ctx_cls, "deleteBuffer(buffer)",                        gl_deleteBuffer);
    reg(vm, g_ctx_cls, "createShader(type)",                          gl_createShader);
    reg(vm, g_ctx_cls, "shaderSource(shader, source)",                gl_shaderSource);
    reg(vm, g_ctx_cls, "compileShader(shader)",                       gl_compileShader);
    reg(vm, g_ctx_cls, "getShaderParameter(shader, pname)",           gl_getShaderParameter);
    reg(vm, g_ctx_cls, "getShaderInfoLog(shader)",                    gl_getShaderInfoLog);
    reg(vm, g_ctx_cls, "deleteShader(shader)",                        gl_deleteShader);
    reg(vm, g_ctx_cls, "createProgram()",                             gl_createProgram);
    reg(vm, g_ctx_cls, "attachShader(program, shader)",               gl_attachShader);
    reg(vm, g_ctx_cls, "bindAttribLocation(program, index, name)",    gl_bindAttribLocation);
    reg(vm, g_ctx_cls, "linkProgram(program)",                        gl_linkProgram);
    reg(vm, g_ctx_cls, "useProgram(program)",                         gl_useProgram);
    reg(vm, g_ctx_cls, "getProgramParameter(program, pname)",         gl_getProgramParameter);
    reg(vm, g_ctx_cls, "getProgramInfoLog(program)",                  gl_getProgramInfoLog);
    reg(vm, g_ctx_cls, "deleteProgram(program)",                      gl_deleteProgram);
    reg(vm, g_ctx_cls, "getAttribLocation(program, name)",            gl_getAttribLocation);
    reg(vm, g_ctx_cls, "getActiveAttrib(program, index)",             gl_getActiveAttrib);
    reg(vm, g_ctx_cls, "getActiveUniform(program, index)",            gl_getActiveUniform);
    reg(vm, g_ctx_cls, "getUniformLocation(program, name)",           gl_getUniformLocation);
    reg(vm, g_ctx_cls, "uniform1f(location, x)",                      gl_uniform1f);
    reg(vm, g_ctx_cls, "uniform1i(location, x)",                      gl_uniform1i);
    reg(vm, g_ctx_cls, "uniform2f(location, x, y)",                   gl_uniform2f);
    reg(vm, g_ctx_cls, "uniform2i(location, x, y)",                   gl_uniform2i);
    reg(vm, g_ctx_cls, "uniform3f(location, x, y, z)",                gl_uniform3f);
    reg(vm, g_ctx_cls, "uniform4f(location, x, y, z, w)",             gl_uniform4f);
    reg(vm, g_ctx_cls, "uniform1fv(location, value)",                 gl_uniform1fv);
    reg(vm, g_ctx_cls, "uniform2fv(location, value)",                 gl_uniform2fv);
    reg(vm, g_ctx_cls, "uniform3fv(location, value)",                 gl_uniform3fv);
    reg(vm, g_ctx_cls, "uniform4fv(location, value)",                 gl_uniform4fv);
    reg(vm, g_ctx_cls, "uniform1iv(location, value)",                 gl_uniform1fv);
    reg(vm, g_ctx_cls, "uniformMatrix2fv(location, transpose, value)", gl_uniformMatrixNfv);
    reg(vm, g_ctx_cls, "uniformMatrix3fv(location, transpose, value)", gl_uniformMatrixNfv);
    reg(vm, g_ctx_cls, "uniformMatrix4fv(location, transpose, value)", gl_uniformMatrixNfv);
    reg(vm, g_ctx_cls, "enableVertexAttribArray(index)",              gl_enableVertexAttribArray);
    reg(vm, g_ctx_cls, "disableVertexAttribArray(index)",             gl_disableVertexAttribArray);
    reg(vm, g_ctx_cls, "vertexAttribPointer(index, size, type, normalized, stride, offset)", gl_vertexAttribPointer);
    reg(vm, g_ctx_cls, "drawArrays(mode, first, count)",              gl_drawArrays);
    reg(vm, g_ctx_cls, "drawElements(mode, count, type, offset)",     gl_drawElements);
    reg(vm, g_ctx_cls, "clearColor(r, g, b, a)",                      gl_clearColor);
    reg(vm, g_ctx_cls, "clear(mask)",                                 gl_clear);
    reg(vm, g_ctx_cls, "viewport(x, y, w, h)",                        gl_viewport);
    reg(vm, g_ctx_cls, "enable(cap)",                                 gl_enable);
    reg(vm, g_ctx_cls, "disable(cap)",                                gl_disable);
    reg(vm, g_ctx_cls, "isEnabled(cap)",                              gl_isEnabled);
    reg(vm, g_ctx_cls, "blendFunc(sfactor, dfactor)",                 gl_blendFunc);
    reg(vm, g_ctx_cls, "cullFace(mode)",                              gl_cullFace);
    reg(vm, g_ctx_cls, "frontFace(mode)",                             gl_frontFace);
    reg(vm, g_ctx_cls, "getError()",                                  gl_getError);
    reg(vm, g_ctx_cls, "getParameter(pname)",                         gl_getParameter);
    reg(vm, g_ctx_cls, "getSupportedExtensions()",                    gl_getSupportedExtensions);
    reg(vm, g_ctx_cls, "getExtension(name)",                          gl_getExtension);
    reg(vm, g_ctx_cls, "getShaderPrecisionFormat(shadertype, precisiontype)", gl_getShaderPrecisionFormat);
    reg(vm, g_ctx_cls, "getContextAttributes()",                      gl_getContextAttributes);
    /* Texture pipeline: real RGBA8 storage + sampling (see shade_sample). */
    reg(vm, g_ctx_cls, "createTexture()",                             gl_createTexture);
    reg(vm, g_ctx_cls, "activeTexture(texture)",                      gl_activeTexture);
    reg(vm, g_ctx_cls, "bindTexture(target, texture)",                gl_bindTexture);
    reg(vm, g_ctx_cls, "texParameteri(target, pname, param)",         gl_texParameteri);
    reg(vm, g_ctx_cls, "pixelStorei(pname, param)",                   gl_pixelStorei);
    reg(vm, g_ctx_cls, "texImage2D(target, level, ifmt, a, b, c, d, e, f)", gl_texImage2D);
    reg(vm, g_ctx_cls, "texSubImage2D(target, level, x, y, a, b, c, d, e)", gl_texSubImage2D);
    reg(vm, g_ctx_cls, "deleteTexture(texture)",                      gl_deleteTexture);
    reg(vm, g_ctx_cls, "readPixels(x, y, width, height, format, type, pixels)", gl_readPixels);
    /* Accepted-but-inert calls (framebuffer / stencil / misc state).
     * Registering them keeps `if (typeof gl.x === 'function')` capability probes
     * truthful for the drawing pipeline while making the unimplemented ones no-ops
     * rather than throwing "not a function". */
    reg(vm, g_ctx_cls, "depthFunc(func)",                             gl_depthFunc);
    reg(vm, g_ctx_cls, "depthMask(flag)",                             gl_depthMask);
    reg(vm, g_ctx_cls, "depthRange(zNear, zFar)",                     gl_depthRange);
    reg(vm, g_ctx_cls, "clearDepth(v)",                               gl_clearDepth);
    reg(vm, g_ctx_cls, "clearStencil(v)",                             gl_noop);
    reg(vm, g_ctx_cls, "colorMask(r, g, b, a)",                       gl_noop);
    reg(vm, g_ctx_cls, "scissor(x, y, w, h)",                         gl_noop);
    reg(vm, g_ctx_cls, "lineWidth(w)",                                gl_noop);
    reg(vm, g_ctx_cls, "blendFuncSeparate(a, b, c, d)",               gl_noop);
    reg(vm, g_ctx_cls, "blendEquation(mode)",                         gl_noop);
    reg(vm, g_ctx_cls, "stencilFunc(a, b, c)",                        gl_noop);
    reg(vm, g_ctx_cls, "stencilOp(a, b, c)",                          gl_noop);
    reg(vm, g_ctx_cls, "hint(target, mode)",                          gl_noop);
    reg(vm, g_ctx_cls, "polygonOffset(a, b)",                         gl_noop);
    reg(vm, g_ctx_cls, "sampleCoverage(v, invert)",                   gl_noop);
    /* generateMipmap: we keep a single mip level; mipmap filters sample it. */
    reg(vm, g_ctx_cls, "generateMipmap(target)",                      gl_noop);
    reg(vm, g_ctx_cls, "flush()",                                     gl_flush_finish);
    reg(vm, g_ctx_cls, "finish()",                                    gl_flush_finish);
    reg(vm, g_ctx_cls, "bindFramebuffer(target, fb)",                 gl_bindFramebuffer);
    reg(vm, g_ctx_cls, "bindRenderbuffer(target, rb)",                gl_bindRenderbuffer);
    reg(vm, g_ctx_cls, "deleteFramebuffer(f)",                        gl_deleteFramebuffer);
    reg(vm, g_ctx_cls, "deleteRenderbuffer(r)",                       gl_deleteRenderbuffer);
    /* FBO pipeline: real offscreen color store synced into the attached
     * texture on every flush (see gl_flush / gl_target). */
    reg(vm, g_ctx_cls, "createFramebuffer()",                         gl_createFramebuffer);
    reg(vm, g_ctx_cls, "framebufferTexture2D(target, attachment, textarget, texture, level)", gl_framebufferTexture2D);
    reg(vm, g_ctx_cls, "createRenderbuffer()",                        gl_createRenderbuffer);
    reg(vm, g_ctx_cls, "renderbufferStorage(target, internalformat, width, height)", gl_renderbufferStorage);
    reg(vm, g_ctx_cls, "framebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer)", gl_framebufferRenderbuffer);
    reg(vm, g_ctx_cls, "checkFramebufferStatus(target)",              gl_checkFramebufferStatus);
    js_acc_cls(vm, g_ctx_cls, "canvas", gl_get_canvas, NULL, NULL);
    js_acc_cls(vm, g_ctx_cls, "drawingBufferWidth", gl_get_drawingBufferWidth, NULL, NULL);
    js_acc_cls(vm, g_ctx_cls, "drawingBufferHeight", gl_get_drawingBufferHeight, NULL, NULL);

    /* ---- numeric constants on the prototype (visible on every instance) ---- */
    {
        var_t* p = g_ctx_proto;
        add_const(vm, p, "DEPTH_BUFFER_BIT", GL_DEPTH_BUFFER_BIT);
        add_const(vm, p, "STENCIL_BUFFER_BIT", GL_STENCIL_BUFFER_BIT);
        add_const(vm, p, "COLOR_BUFFER_BIT", GL_COLOR_BUFFER_BIT);
        add_const(vm, p, "POINTS", GL_POINTS);
        add_const(vm, p, "LINES", GL_LINES);
        add_const(vm, p, "LINE_LOOP", GL_LINE_LOOP);
        add_const(vm, p, "LINE_STRIP", GL_LINE_STRIP);
        add_const(vm, p, "TRIANGLES", GL_TRIANGLES);
        add_const(vm, p, "TRIANGLE_STRIP", GL_TRIANGLE_STRIP);
        add_const(vm, p, "TRIANGLE_FAN", GL_TRIANGLE_FAN);
        add_const(vm, p, "ZERO", GL_ZERO);
        add_const(vm, p, "ONE", GL_ONE);
        add_const(vm, p, "SRC_COLOR", GL_SRC_COLOR);
        add_const(vm, p, "ONE_MINUS_SRC_COLOR", GL_ONE_MINUS_SRC_COLOR);
        add_const(vm, p, "SRC_ALPHA", GL_SRC_ALPHA);
        add_const(vm, p, "ONE_MINUS_SRC_ALPHA", GL_ONE_MINUS_SRC_ALPHA);
        add_const(vm, p, "DST_ALPHA", GL_DST_ALPHA);
        add_const(vm, p, "ONE_MINUS_DST_ALPHA", GL_ONE_MINUS_DST_ALPHA);
        add_const(vm, p, "DST_COLOR", GL_DST_COLOR);
        add_const(vm, p, "ONE_MINUS_DST_COLOR", GL_ONE_MINUS_DST_COLOR);
        add_const(vm, p, "CULL_FACE", GL_CULL_FACE);
        add_const(vm, p, "DEPTH_TEST", GL_DEPTH_TEST);
        add_const(vm, p, "BLEND", GL_BLEND);
        add_const(vm, p, "SCISSOR_TEST", GL_SCISSOR_TEST);
        add_const(vm, p, "DITHER", GL_DITHER);
        add_const(vm, p, "FRONT", GL_FRONT);
        add_const(vm, p, "BACK", GL_BACK);
        add_const(vm, p, "FRONT_AND_BACK", 0x0408);
        add_const(vm, p, "CW", GL_CW);
        add_const(vm, p, "CCW", GL_CCW);
        add_const(vm, p, "NEVER", GL_NEVER);
        add_const(vm, p, "LESS", GL_LESS);
        add_const(vm, p, "LEQUAL", GL_LEQUAL);
        add_const(vm, p, "GREATER", GL_GREATER);
        add_const(vm, p, "GEQUAL", GL_GEQUAL);
        add_const(vm, p, "EQUAL", GL_EQUAL);
        add_const(vm, p, "NOTEQUAL", GL_NOTEQUAL);
        add_const(vm, p, "ALWAYS", GL_ALWAYS);
        add_const(vm, p, "BYTE", GL_BYTE);
        add_const(vm, p, "UNSIGNED_BYTE", GL_UNSIGNED_BYTE);
        add_const(vm, p, "SHORT", GL_SHORT);
        add_const(vm, p, "UNSIGNED_SHORT", GL_UNSIGNED_SHORT);
        add_const(vm, p, "INT", GL_INT);
        add_const(vm, p, "UNSIGNED_INT", GL_UNSIGNED_INT);
        add_const(vm, p, "FLOAT", GL_FLOAT);
        add_const(vm, p, "FIXED", GL_FIXED);
        add_const(vm, p, "ARRAY_BUFFER", GL_ARRAY_BUFFER);
        add_const(vm, p, "ELEMENT_ARRAY_BUFFER", GL_ELEMENT_ARRAY_BUFFER);
        add_const(vm, p, "STREAM_DRAW", GL_STREAM_DRAW);
        add_const(vm, p, "STATIC_DRAW", GL_STATIC_DRAW);
        add_const(vm, p, "DYNAMIC_DRAW", GL_DYNAMIC_DRAW);
        add_const(vm, p, "FRAGMENT_SHADER", GL_FRAGMENT_SHADER);
        add_const(vm, p, "VERTEX_SHADER", GL_VERTEX_SHADER);
        add_const(vm, p, "COMPILE_STATUS", GL_COMPILE_STATUS);
        add_const(vm, p, "LINK_STATUS", GL_LINK_STATUS);
        add_const(vm, p, "VALIDATE_STATUS", GL_VALIDATE_STATUS);
        add_const(vm, p, "DELETE_STATUS", GL_DELETE_STATUS);
        add_const(vm, p, "SHADER_TYPE", GL_SHADER_TYPE);
        add_const(vm, p, "INFO_LOG_LENGTH", GL_INFO_LOG_LENGTH);
        add_const(vm, p, "ACTIVE_UNIFORMS", GL_ACTIVE_UNIFORMS);
        add_const(vm, p, "ACTIVE_UNIFORM_MAX_LENGTH", GL_ACTIVE_UNIFORM_MAX_LENGTH);
        add_const(vm, p, "ACTIVE_ATTRIBUTES", GL_ACTIVE_ATTRIBUTES);
        add_const(vm, p, "ACTIVE_ATTRIBUTE_MAX_LENGTH", GL_ACTIVE_ATTRIBUTE_MAX_LENGTH);
        add_const(vm, p, "FLOAT_VEC2", GL_FLOAT_VEC2);
        add_const(vm, p, "FLOAT_VEC3", GL_FLOAT_VEC3);
        add_const(vm, p, "FLOAT_VEC4", GL_FLOAT_VEC4);
        add_const(vm, p, "FLOAT_MAT2", GL_FLOAT_MAT2);
        add_const(vm, p, "FLOAT_MAT3", GL_FLOAT_MAT3);
        add_const(vm, p, "FLOAT_MAT4", GL_FLOAT_MAT4);
        add_const(vm, p, "SAMPLER_2D", GL_SAMPLER_2D);
        add_const(vm, p, "VENDOR", GL_VENDOR);
        add_const(vm, p, "RENDERER", GL_RENDERER);
        add_const(vm, p, "VERSION", GL_VERSION);
        add_const(vm, p, "SHADING_LANGUAGE_VERSION", GL_SHADING_LANGUAGE_VERSION);
        add_const(vm, p, "MAX_TEXTURE_SIZE", GL_MAX_TEXTURE_SIZE);
        add_const(vm, p, "MAX_RENDERBUFFER_SIZE", GL_MAX_RENDERBUFFER_SIZE);
        add_const(vm, p, "MAX_VERTEX_ATTRIBS", GL_MAX_VERTEX_ATTRIBS);
        add_const(vm, p, "MAX_VERTEX_UNIFORM_VECTORS", GL_MAX_VERTEX_UNIFORM_VECTORS);
        add_const(vm, p, "MAX_VARYING_VECTORS", GL_MAX_VARYING_VECTORS);
        add_const(vm, p, "MAX_VERTEX_TEXTURE_IMAGE_UNITS", GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS);
        add_const(vm, p, "MAX_COMBINED_TEXTURE_IMAGE_UNITS", GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS);
        add_const(vm, p, "MAX_TEXTURE_IMAGE_UNITS", GL_MAX_TEXTURE_IMAGE_UNITS);
        add_const(vm, p, "MAX_FRAGMENT_UNIFORM_VECTORS", GL_MAX_FRAGMENT_UNIFORM_VECTORS);
        add_const(vm, p, "MAX_VIEWPORT_DIMS", GL_MAX_VIEWPORT_DIMS);
        add_const(vm, p, "ALIASED_LINE_WIDTH_RANGE", GL_ALIASED_LINE_WIDTH_RANGE);
        add_const(vm, p, "ALIASED_POINT_SIZE_RANGE", GL_ALIASED_POINT_SIZE_RANGE);
        add_const(vm, p, "RED_BITS", GL_RED_BITS);
        add_const(vm, p, "GREEN_BITS", GL_GREEN_BITS);
        add_const(vm, p, "BLUE_BITS", GL_BLUE_BITS);
        add_const(vm, p, "ALPHA_BITS", GL_ALPHA_BITS);
        add_const(vm, p, "DEPTH_BITS", GL_DEPTH_BITS);
        add_const(vm, p, "STENCIL_BITS", GL_STENCIL_BITS);
        add_const(vm, p, "UNPACK_FLIP_Y_WEBGL", GL_UNPACK_FLIP_Y_WEBGL);
        add_const(vm, p, "UNPACK_PREMULTIPLY_ALPHA_WEBGL", GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL);
        add_const(vm, p, "UNPACK_COLORSPACE_CONVERSION_WEBGL", GL_UNPACK_COLORSPACE_CONVERSION_WEBGL);
        add_const(vm, p, "CONTEXT_LOST_WEBGL", GL_CONTEXT_LOST_WEBGL);
        add_const(vm, p, "UNMASKED_VENDOR_WEBGL", GL_UNMASKED_VENDOR_WEBGL);
        add_const(vm, p, "UNMASKED_RENDERER_WEBGL", GL_UNMASKED_RENDERER_WEBGL);
        add_const(vm, p, "NO_ERROR", GL_NO_ERROR);
        add_const(vm, p, "TEXTURE_2D", GL_TEXTURE_2D);
        add_const(vm, p, "TEXTURE0", GL_TEXTURE0);
        for(int i = 1; i < GL_MAX_TEXTURE_UNITS; ++i) {
            char nm[16]; snprintf(nm, sizeof(nm), "TEXTURE%d", i);
            add_const(vm, p, nm, GL_TEXTURE0 + i);
        }
        add_const(vm, p, "NEAREST", GL_NEAREST);
        add_const(vm, p, "LINEAR", GL_LINEAR);
        add_const(vm, p, "NEAREST_MIPMAP_NEAREST", GL_NEAREST_MIPMAP_NEAREST);
        add_const(vm, p, "LINEAR_MIPMAP_NEAREST", GL_LINEAR_MIPMAP_NEAREST);
        add_const(vm, p, "NEAREST_MIPMAP_LINEAR", GL_NEAREST_MIPMAP_LINEAR);
        add_const(vm, p, "LINEAR_MIPMAP_LINEAR", GL_LINEAR_MIPMAP_LINEAR);
        add_const(vm, p, "TEXTURE_MAG_FILTER", GL_TEXTURE_MAG_FILTER);
        add_const(vm, p, "TEXTURE_MIN_FILTER", GL_TEXTURE_MIN_FILTER);
        add_const(vm, p, "TEXTURE_WRAP_S", GL_TEXTURE_WRAP_S);
        add_const(vm, p, "TEXTURE_WRAP_T", GL_TEXTURE_WRAP_T);
        add_const(vm, p, "REPEAT", GL_REPEAT);
        add_const(vm, p, "CLAMP_TO_EDGE", GL_CLAMP_TO_EDGE);
        add_const(vm, p, "MIRRORED_REPEAT", GL_MIRRORED_REPEAT);
        add_const(vm, p, "RGBA", GL_RGBA);
        add_const(vm, p, "RGB", GL_RGB);
        add_const(vm, p, "LUMINANCE", GL_LUMINANCE);
        add_const(vm, p, "ALPHA", GL_ALPHA);
        add_const(vm, p, "LUMINANCE_ALPHA", GL_LUMINANCE_ALPHA);
        add_const(vm, p, "UNPACK_ALIGNMENT", GL_UNPACK_ALIGNMENT);
        add_const(vm, p, "TEXTURE_BINDING_2D", GL_TEXTURE_BINDING_2D);
        add_const(vm, p, "FRAMEBUFFER", GL_FRAMEBUFFER);
        add_const(vm, p, "RENDERBUFFER", GL_RENDERBUFFER);
        add_const(vm, p, "COLOR_ATTACHMENT0", GL_COLOR_ATTACHMENT0);
        add_const(vm, p, "DEPTH_ATTACHMENT", GL_DEPTH_ATTACHMENT);
        add_const(vm, p, "STENCIL_ATTACHMENT", GL_STENCIL_ATTACHMENT);
        add_const(vm, p, "DEPTH_COMPONENT16", GL_DEPTH_COMPONENT16);
        add_const(vm, p, "FRAMEBUFFER_COMPLETE", GL_FRAMEBUFFER_COMPLETE);
        add_const(vm, p, "FRAMEBUFFER_INCOMPLETE_ATTACHMENT", GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT);
        add_const(vm, p, "FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT", GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT);
        add_const(vm, p, "FRAMEBUFFER_UNSUPPORTED", GL_FRAMEBUFFER_UNSUPPORTED);
        add_const(vm, p, "FRAMEBUFFER_BINDING", GL_FRAMEBUFFER_BINDING);
        add_const(vm, p, "RENDERBUFFER_BINDING", GL_RENDERBUFFER_BINDING);
        add_const(vm, p, "LOW_FLOAT", GL_LOW_FLOAT);
        add_const(vm, p, "MEDIUM_FLOAT", GL_MEDIUM_FLOAT);
        add_const(vm, p, "HIGH_FLOAT", GL_HIGH_FLOAT);
        add_const(vm, p, "LOW_INT", GL_LOW_INT);
        add_const(vm, p, "MEDIUM_INT", GL_MEDIUM_INT);
        add_const(vm, p, "HIGH_INT", GL_HIGH_INT);
    }

    g_reg_vm = vm;
    vm_reg_close(vm, gl_vm_close, vm);
    return true;
}

#ifdef __cplusplus
}
#endif /* __cplusplus */
