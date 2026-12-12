/*
 * port_sdl2.c - the desktop SDL2 implementation of the ewebview HAL.
 *
 * Maps every ewebview porting table onto SDL2 + SDL2_gfx primitives, with the
 * standard SDL2 companion libraries filling the gaps SDL2 core does not cover:
 *   eweb_surface_t  -> sdl_surf_t { SDL_Surface (ARGB8888) + SDL_Renderer }
 *                      The software renderer lets every SDL2_gfx primitive
 *                      (line/box/circle/arc/pie/rounded/bezier/...) target the
 *                      surface directly; SDL_FillRect / SDL_BlitSurface /
 *                      SDL_BlitScaled handle the bulk pixel paths.
 *   eweb_font_t     -> sdl_font_t { family + TTF_Font* cache keyed by size }
 *                      SDL2_ttf bakes the point size into the handle while the
 *                      HAL passes size per call, so we keep a small LRU-free
 *                      per-size cache inside one eweb_font_t.
 *   image.decode    -> SDL2_image (IMG_Load_RW) + ConvertSurfaceFormat(ARGB8888);
 *                      SVG instead keeps its parsed plutosvg document in the
 *                      handle and re-rasterises at the blit dst device size,
 *                      so scaled vector art stays smooth at any ratio
 *   HiDPI           -> eweb_port_sdl2_set_dpr(): surface_new allocates logical
 *                      size * dpr device pixels and every draw/font callback
 *                      scales logical coords up, so layout stays in CSS pixels
 *                      while rasterisation runs at native device resolution.
 *   net.request     -> libtinyhttpsc (BearSSL HTTP/HTTPS), one hop per call.
 *                      Kept identical to the EwokOS reference port: tinyhttpsc
 *                      lives in browser/ewebview/libtinyhttpsc/ and is a
 *                      portable BearSSL client with no OS-specific deps, so it
 *                      works on desktop builds unchanged.
 *   net.read_file   -> standard C fopen/fread (file://)
 *   net.resolve_res -> <program-dir>/res/<name> (res://, via SDL_GetBasePath)
 *   clock.tic_ms    -> clock_gettime(CLOCK_MONOTONIC), matching litehtml's
 *                      internal sys_tic_ms() so absolute deadline comparisons
 *                      in the chunked style walk share one time base
 *   clock.sleep_ms  -> SDL_Delay
 *   sys.log         -> SDL_Log
 *   sys.ptr_sane    -> non-NULL heuristic (desktop OSes expose no cheap
 *                      heap-membership test; OPTIONAL, the core degrades to
 *                      trusting the liveness tag alone)
 *
 * Threading mirrors the reference port: gfx/font run on the engine thread,
 * net + image.decode run on a download worker thread, clock runs on both.
 * SDL2 surfaces/renderers are NOT thread-safe, but each surface is only ever
 * touched by the thread that created it, and SDL2_ttf/SDL2_image/SDL_net are
 * re-entrant for independent handles.
 *
 * Build: link against -lSDL2 -lSDL2_gfx -lSDL2_ttf -lSDL2_image plus
 * libtinyhttpsc (+ BearSSL). pkg-config names: sdl2 SDL2_ttf SDL2_image
 * SDL2_gfx. The embedder must have called SDL_Init(SDL_INIT_VIDEO) before
 * ewebview_create(); TTF_Init / IMG_Init are done lazily here.
 *
 * Plain C99.
 */

#include <ewebview_port.h>
#ifdef __APPLE__
#include "port_sdl2_apple.h"   /* TLS 1.3 fallback transport (NSURLSession) */
#endif

/* ---- SDL2 core + companion libraries ------------------------------ */
#include <SDL.h>
#include <SDL2_gfxPrimitives.h>
#include <SDL2_rotozoom.h>
#include <SDL_ttf.h>
#include <SDL_image.h>

/* ---- SVG vector decode/re-raster (libsvg: plutosvg + plutovg) ------ */
#include <svg.h>

/* ---- Network: unchanged from the EwokOS reference port ------------ */
/* libtinyhttpsc is a portable BearSSL HTTP/HTTPS client that ships inside
 * browser/ewebview/libtinyhttpsc/; it has no OS-specific dependencies, so the
 * desktop SDL2 port reuses it verbatim instead of hand-rolling an HTTP client
 * on top of SDL_net (which has no TLS story anyway). */
#include <tinyhttpsc/tinyhttpsc.h>
#include <tinyhttpsc/BearHttpsClientOne.h>

/* ---- Standard C --------------------------------------------------- */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <zlib.h>   /* gzip/deflate Content-Encoding decode (ek_inflate_body) */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------------------------------ */
/* Handle <-> concrete type                                            */
/* ------------------------------------------------------------------ */

/* One eweb_surface_t == one SDL_Surface plus a software renderer that targets
 * it. The renderer exists purely so SDL2_gfx's primitive set (which is
 * renderer-based in SDL2) can draw into the surface; bulk pixel paths
 * (fill_rect / clear / blit) bypass it and hit the surface directly. */
typedef struct {
    SDL_Surface*  surf;
    SDL_Renderer* rend;   /* may be NULL for decoded images (blit sources only) */
    /* HiDPI: the pixel buffer holds lw x lh LOGICAL pixels at `dpr` device
     * pixels per logical pixel (surf->w/h == lw*dpr x lh*dpr). The core lays
     * out and draws in logical pixels (surface_dims reports lw/lh); every draw
     * callback scales by the TARGET surface's own dpr, so a surface keeps
     * rendering consistently even if the global ratio changes later. Decoded
     * images are natural-pixel buffers with dpr == 1. */
    int           lw, lh;
    float         dpr;
    /* SVG vector source: the parsed document stays alive so a scaled blit
     * can re-rasterise at the exact dst device size - resampling the fixed
     * intrinsic raster (SDL_BlitScaled) aliases when shrinking, while the
     * vector render is anti-aliased at whatever size is asked for.
     * svg_cache memoises the last rendered size so steady-state repaints
     * and scrolling never re-render. Both are engine-thread only (blits
     * and surface_free run there; decode only creates the doc). */
    svg_doc_t*    svg_doc;
    SDL_Surface*  svg_cache;
    int           svg_cache_w, svg_cache_h;
    /* Liveness tag: frame handles can outlive their pool slot when the engine
     * frees a frame the embedder still holds (b->frame UAF). Every accessor
     * checks this before dereferencing surf, turning a wild-pointer crash
     * into a skipped frame. Cleared on free so double-frees are caught too. */
    uint32_t      magic;
} sdl_surf_t;

#define SURF_MAGIC 0x53555246u   /* "SURF" */
#define S(h)  ((sdl_surf_t*)(h))
#define SH(p) ((eweb_surface_t*)(p))

/* SDL2_ttf bakes the point size into TTF_Font*, while the HAL passes size per
 * call. One eweb_font_t therefore owns a small per-size face cache. Typical
 * pages use <=8 distinct sizes, so 24 slots is plenty and never needs eviction. */
#define SDL_FONT_MAX_FACES 24
typedef struct {
    int       size;
    TTF_Font* face;       /* primary (CSS family) face */
    TTF_Font* fb;         /* CJK fallback face, NULL when primary == fallback */
    TTF_Font* sy;         /* symbols/dingbats fallback face, NULL when absent */
    TTF_Font* em;         /* emoji fallback face, NULL when absent */
    SDL_RWops* rw;        /* memory stream backing a webfont primary, else NULL */
} sdl_face_slot_t;

/* One concrete face: file + index (a plain .ttc face index, or a variable
 * font's named instance in the high 16 bits, as FreeType expects) + the
 * TTF_STYLE_* bits the file cannot supply and must be synthesised.
 * wf >= 0 selects a registered @font-face blob (registry index) instead of
 * a file; the bytes live in the registry for the process lifetime. */
typedef struct {
    const char* path;
    long        index;
    int         synth;
    int         wf;
} sdl_face_spec_t;

typedef struct {
    char            family[192];  /* CSS font-family list, verbatim */
    int             weight;       /* CSS font-weight 100..900 */
    int             italic;
    int             resolved;     /* prim/fb filled in on first face open */
    unsigned        resolved_gen; /* webfont generation this resolution saw */
    sdl_face_spec_t prim;         /* face matching the CSS family */
    sdl_face_spec_t fb;           /* CJK fallback for glyphs prim lacks */
    sdl_face_spec_t sy;           /* symbols/dingbats fallback for glyphs prim+fb lack */
    sdl_face_spec_t em;           /* emoji fallback for glyphs prim+fb+sy lack */
    sdl_face_slot_t faces[SDL_FONT_MAX_FACES];
    int             face_count;
} sdl_font_t;

#define F(h)  ((sdl_font_t*)(h))
#define FH(p) ((eweb_font_t*)(p))

/* ------------------------------------------------------------------ */
/* HiDPI device pixel ratio                                            */
/* ------------------------------------------------------------------ */

/* Embedder-settable ratio of device pixels per logical (CSS) pixel, e.g. 2 on
 * a Retina panel. surface_new() allocates buffers at logical size * dpr and
 * every draw/font callback scales logical coordinates up by the target
 * surface's dpr, so the engine lays out at logical size (normal text metrics)
 * while rasterising at native resolution (crisp text and hairlines, no page
 * zoom). dpr == 1 keeps every path numerically identical to a plain 1x port. */
static float g_dpr = 1.0f;

void eweb_port_sdl2_set_dpr(float dpr) {
    g_dpr = (dpr > 0.0f) ? dpr : 1.0f;
}

/* Scale one logical coordinate/length into a surface's device pixels. */
static inline int sdl2_sp(const sdl_surf_t* s, int v) {
    return (int)lroundf((float)v * s->dpr);
}

/* Scale a logical font size into device pixels for rasterisation. */
static inline int sdl2_font_px_dpr(int size, float dpr) {
    int d = (int)lroundf((float)size * dpr);
    return d < 1 ? 1 : d;
}
static inline int sdl2_font_px(int size) { return sdl2_font_px_dpr(size, g_dpr); }

/* Map a device-pixel font measurement back to the logical pixels the layout
 * sees (rounded, so logical metrics stay integral like the HAL requires). */
static inline int sdl2_logical_px(int dev) {
    return (int)lroundf((float)dev / g_dpr);
}

/* ------------------------------------------------------------------ */
/* Lazy companion-lib init                                             */
/* ------------------------------------------------------------------ */

static bool s_libs_ready = false;

/* TTF_Init / IMG_Init are cheap and idempotent; call once on first use. The
 * embedder is expected to have called SDL_Init(SDL_INIT_VIDEO) already (every
 * SDL2 app does), but we nudge it here in case a headless harness forgot. */
static bool sdl2_ensure_libs(void) {
    if(s_libs_ready) return true;
    if(!(SDL_WasInit(SDL_INIT_VIDEO))) {
        if(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) < 0) {
            SDL_Log("port_sdl2: SDL_Init failed: %s", SDL_GetError());
            return false;
        }
    }
    if(TTF_Init() < 0) {
        SDL_Log("port_sdl2: TTF_Init failed: %s", TTF_GetError());
        return false;
    }
    /* PNG/JPG/WEBP cover the realistic web image set; ignore failure (the
     * formats simply degrade to unsupported). */
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG | IMG_INIT_WEBP);
    s_libs_ready = true;
    return true;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

/* ewebview colors are 0xAARRGGBB; SDL2_gfx's *RGBA primitives want the four
 * components unpacked. */
static inline void sdl2_unpack_argb(uint32_t c, Uint8* r, Uint8* g, Uint8* b, Uint8* a) {
    *a = (Uint8)((c >> 24) & 0xFF);
    *r = (Uint8)((c >> 16) & 0xFF);
    *g = (Uint8)((c >> 8)  & 0xFF);
    *b = (Uint8)( c        & 0xFF);
}

/* Encode one UTF-32 codepoint as UTF-8 into buf (must hold >=4 bytes).
 * Returns the byte length, or 0 on invalid input. */
static int sdl2_encode_utf8(uint32_t cp, char* buf) {
    if(cp < 0x80) {
        buf[0] = (char)cp; return 1;
    } else if(cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if(cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else if(cp < 0x110000) {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

/* ewebview angles are radians CLOCKWISE from +x (screen y-down). SDL2_gfx's
 * arc/pie take DEGREES measured COUNTERCLOCKWISE from +x on screen (its
 * internal py = y - r*sin(a) flips the sign). Sweep [a0,a1] clockwise in
 * ewebview == sweep [-a1,-a0] counterclockwise in SDL2_gfx, tracing the same
 * pixels; SDL2_gfx requires start <= end (it adds 360 otherwise), which the
 * swap satisfies whenever a1 >= a0. */
static inline Sint16 sdl2_arc_deg(float rad) {
    return (Sint16)(-(double)rad * 180.0 / M_PI);
}

/* ------------------------------------------------------------------ */
/* Graphics / surface                                                  */
/* ------------------------------------------------------------------ */

static eweb_surface_t* ek_surface_new(void* ud, int w, int h) {
    sdl_surf_t* s;
    SDL_Surface* surf;
    SDL_Renderer* rend;
    (void)ud;
    if(w <= 0 || h <= 0) return NULL;
    if(!sdl2_ensure_libs()) return NULL;

    /* Allocate the logical w x h canvas at native resolution: the buffer becomes
     * w*dpr x h*dpr device pixels while the core keeps seeing w x h logical
     * pixels through surface_dims and draws in logical coordinates (scaled back
     * up by every primitive below). */
    {
        int dw = (int)lroundf((float)w * g_dpr);
        int dh = (int)lroundf((float)h * g_dpr);
        if(dw < 1) dw = 1;
        if(dh < 1) dh = 1;
        surf = SDL_CreateRGBSurfaceWithFormat(0, dw, dh, 32, SDL_PIXELFORMAT_ARGB8888);
    }
    if(!surf) return NULL;
    rend = SDL_CreateSoftwareRenderer(surf);
    if(!rend) { SDL_FreeSurface(surf); return NULL; }
    /* SDL2_gfx blends via SDL_RenderDraw*, which honours the renderer's
     * draw blend mode; BLEND gives us the ARGB alpha-compositing the HAL
     * expects (matching graph_t's premultiplied-ish behaviour closely enough
     * for web content). */
    SDL_SetRenderDrawBlendMode(rend, SDL_BLENDMODE_BLEND);

    s = (sdl_surf_t*)calloc(1, sizeof(*s));
    if(!s) { SDL_DestroyRenderer(rend); SDL_FreeSurface(surf); return NULL; }
    s->magic = SURF_MAGIC;
    s->surf = surf;
    s->rend = rend;
    s->lw = w; s->lh = h; s->dpr = g_dpr;
    return SH(s);
}

/* Liveness guard: a stale handle means the core
 * handed out a frame after freeing it (or freed it twice); refuse the
 * operation instead of dereferencing freed memory. */
static int surf_stale(sdl_surf_t* s, const char* op, void* h) {
    if(s->magic == SURF_MAGIC) return 0;
    return 1;
}

static void ek_surface_free(void* ud, eweb_surface_t* h) {
    sdl_surf_t* s;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(surf_stale(s, "free", h)) return;   /* double free: already released */
    s->magic = 0;
    if(s->rend) SDL_DestroyRenderer(s->rend);
    if(s->svg_cache) SDL_FreeSurface(s->svg_cache);
    if(s->svg_doc) svg_doc_free(s->svg_doc);
    if(s->surf) SDL_FreeSurface(s->surf);
    free(s);
}

static void ek_surface_dims(void* ud, eweb_surface_t* h, int* w, int* hh) {
    sdl_surf_t* s;
    (void)ud;
    if(!h) { if(w) *w = 0; if(hh) *hh = 0; return; }
    s = S(h);
    if(surf_stale(s, "dims", h)) { if(w) *w = 0; if(hh) *hh = 0; return; }
    /* LOGICAL pixels: this is the coordinate space the core lays out and draws
     * in (frame-pool revalidation, cache strip heights, image intrinsic size).
     * The device-pixel buffer size lives in surf->w/h and is what
     * surface_native / surface_pixels expose to a DPI-aware embedder. */
    if(w)  *w  = s->lw;
    if(hh) *hh = s->lh;
}

static uint32_t* ek_surface_pixels(void* ud, eweb_surface_t* h, int* w, int* hh) {
    sdl_surf_t* s;
    (void)ud;
    if(!h) { if(w) *w = 0; if(hh) *hh = 0; return NULL; }
    s = S(h);
    if(surf_stale(s, "pixels", h)) { if(w) *w = 0; if(hh) *hh = 0; return NULL; }
    if(!s->surf) { if(w) *w = 0; if(hh) *hh = 0; return NULL; }
    /* The renderer writes straight through to surf->pixels (software backend,
     * no batching), so handing out the raw pointer is safe. Callers that
     * mutate it directly should SDL_LockSurface() themselves if the surface
     * happens to be RLE-accelerated; ours never is. */
    if(w)  *w  = s->surf->w;
    if(hh) *hh = s->surf->h;
    return (uint32_t*)s->surf->pixels;
}

/* The concrete native handle: an embedder that IS this port (a desktop SDL2
 * browser shell) can recover the SDL_Surface* and SDL_RenderCopy it straight
 * to the window renderer with no copy. */
static void* ek_surface_native(void* ud, eweb_surface_t* h) {
    (void)ud;
    if(!h) return NULL;
    if(surf_stale(S(h), "native", h)) return NULL;
    return (void*)S(h)->surf;
}

static void ek_surface_clear(void* ud, eweb_surface_t* h, uint32_t color) {
    sdl_surf_t* s;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->surf) return;
    /* SDL_FillRect(NULL rect) fills the whole surface and honours surf->clip_rect,
     * which set_clip keeps in sync with the renderer clip. Color is already
     * 0xAARRGGBB == SDL_PIXELFORMAT_ARGB8888 native order. */
    SDL_FillRect(s->surf, NULL, color);
}

/* set_clip / unset_clip sync BOTH the surface clip (used by SDL_FillRect /
 * SDL_BlitSurface) and the renderer clip (used by every SDL2_gfx primitive),
 * so the two drawing paths agree on the visible region. */
static void ek_surface_set_clip(void* ud, eweb_surface_t* h, int x, int y, int w, int hh) {
    sdl_surf_t* s;
    SDL_Rect r;
    (void)ud;
    if(!h) return;
    s = S(h);
    r.x = sdl2_sp(s, x); r.y = sdl2_sp(s, y); r.w = sdl2_sp(s, w); r.h = sdl2_sp(s, hh);
    if(s->surf) SDL_SetClipRect(s->surf, &r);
    if(s->rend) SDL_RenderSetClipRect(s->rend, &r);
}

static void ek_surface_unset_clip(void* ud, eweb_surface_t* h) {
    sdl_surf_t* s;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(s->surf) SDL_SetClipRect(s->surf, NULL);   /* restores full-surface clip */
    if(s->rend) SDL_RenderSetClipRect(s->rend, NULL);
}

/* ---- rectangles / lines ------------------------------------------- */

static void ek_fill_rect(void* ud, eweb_surface_t* h, int x, int y, int w, int hh, uint32_t color) {
    sdl_surf_t* s;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->surf) return;
    /* The reference graph_fill_cpu OVERWRITES when alpha==0xff and src-over
     * BLENDS per-pixel otherwise. SDL_FillRect never blends - it writes the
     * 0xAARRGGBB word verbatim including the alpha byte - so it is only correct
     * for the opaque case (where it is also by far the fastest path). Route
     * translucent fills through the blending software renderer (boxRGBA, which
     * composites src-over under the renderer's SDL_BLENDMODE_BLEND). */
    if((color >> 24) == 0xFF) {
        SDL_Rect r;
        r.x = sdl2_sp(s, x); r.y = sdl2_sp(s, y); r.w = sdl2_sp(s, w); r.h = sdl2_sp(s, hh);
        SDL_FillRect(s->surf, &r, color);   /* opaque fast path; honours surf clip */
    } else if(s->rend) {
        Uint8 cr, cg, cb, ca;
        int X = sdl2_sp(s, x), Y = sdl2_sp(s, y);
        int W = sdl2_sp(s, w), H = sdl2_sp(s, hh);
        sdl2_unpack_argb(color, &cr, &cg, &cb, &ca);
        boxRGBA(s->rend, (Sint16)X, (Sint16)Y,
                (Sint16)(X + W - 1), (Sint16)(Y + H - 1), cr, cg, cb, ca);
    }
}

/* clearRect: REPLACE the rect with fully transparent pixels. fill_rect cannot
 * do this - it src-over blends, and blending a zero-alpha word leaves the
 * destination untouched, so ctx.clearRect() was a silent no-op. SDL_FillRect
 * writes the word verbatim (alpha byte included) and honours surf->clip_rect,
 * which is exactly the clip semantics clearRect needs. */
static void ek_clear_rect(void* ud, eweb_surface_t* h, int x, int y, int w, int hh) {
    sdl_surf_t* s;
    SDL_Rect r;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->surf) return;
    r.x = sdl2_sp(s, x); r.y = sdl2_sp(s, y);
    r.w = sdl2_sp(s, w); r.h = sdl2_sp(s, hh);
    SDL_FillRect(s->surf, &r, 0x00000000u);
}

static void ek_rect(void* ud, eweb_surface_t* h, int x, int y, int w, int hh, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    /* SDL2_gfx rectangle coords are inclusive corners: (x,y)..(x+w-1,y+h-1). */
    {
        int X = sdl2_sp(s, x), Y = sdl2_sp(s, y);
        int W = sdl2_sp(s, w), H = sdl2_sp(s, hh);
        rectangleRGBA(s->rend, (Sint16)X, (Sint16)Y,
                      (Sint16)(X + W - 1), (Sint16)(Y + H - 1), r, g, b, a);
    }
}

static void ek_line(void* ud, eweb_surface_t* h, int x0, int y0, int x1, int y1, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    lineRGBA(s->rend, (Sint16)sdl2_sp(s, x0), (Sint16)sdl2_sp(s, y0),
             (Sint16)sdl2_sp(s, x1), (Sint16)sdl2_sp(s, y1), r, g, b, a);
}

static void ek_wline(void* ud, eweb_surface_t* h, int x0, int y0, int x1, int y1, int w, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    x0 = sdl2_sp(s, x0); y0 = sdl2_sp(s, y0);
    x1 = sdl2_sp(s, x1); y1 = sdl2_sp(s, y1);
    w  = sdl2_sp(s, w);
    if(w <= 1) {
        lineRGBA(s->rend, (Sint16)x0, (Sint16)y0, (Sint16)x1, (Sint16)y1, r, g, b, a);
    } else {
        /* thickLineRGBA's width parameter is Uint8; clamp to 255. */
        Uint8 ww = (w > 255) ? 255 : (Uint8)w;
        thickLineRGBA(s->rend, (Sint16)x0, (Sint16)y0, (Sint16)x1, (Sint16)y1, ww, r, g, b, a);
    }
}

/* ---- circles / arcs ----------------------------------------------- */

/* SDL2_gfx has no thick-ring circle; emulate by stroking `rw` concentric
 * 1px circles inward from the outer radius. Same trick the EwokOS graph lib
 * uses internally for graph_circle's ring width. */
static void ek_circle(void* ud, eweb_surface_t* h, int x, int y, int radius, int rw, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    int i;
    (void)ud;
    if(!h || radius <= 0) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    if(rw < 1) rw = 1;
    x = sdl2_sp(s, x); y = sdl2_sp(s, y);
    radius = sdl2_sp(s, radius); rw = sdl2_sp(s, rw);
    for(i = 0; i < rw && (radius - i) > 0; i++) {
        circleRGBA(s->rend, (Sint16)x, (Sint16)y, (Sint16)(radius - i), r, g, b, a);
    }
}

static void ek_fill_circle(void* ud, eweb_surface_t* h, int x, int y, int radius, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    (void)ud;
    if(!h || radius <= 0) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    filledCircleRGBA(s->rend, (Sint16)sdl2_sp(s, x), (Sint16)sdl2_sp(s, y),
                     (Sint16)sdl2_sp(s, radius), r, g, b, a);
}

static void ek_arc(void* ud, eweb_surface_t* h, int x, int y, int radius, int rw,
                   float a0, float a1, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    Sint16 start_deg, end_deg;
    int i;
    (void)ud;
    if(!h || radius <= 0) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    start_deg = sdl2_arc_deg(a1);   /* swapped: see sdl2_arc_deg comment */
    end_deg   = sdl2_arc_deg(a0);
    if(rw < 1) rw = 1;
    x = sdl2_sp(s, x); y = sdl2_sp(s, y);
    radius = sdl2_sp(s, radius); rw = sdl2_sp(s, rw);
    for(i = 0; i < rw && (radius - i) > 0; i++) {
        arcRGBA(s->rend, (Sint16)x, (Sint16)y, (Sint16)(radius - i),
                start_deg, end_deg, r, g, b, a);
    }
}

static void ek_fill_arc(void* ud, eweb_surface_t* h, int x, int y, int radius,
                        float a0, float a1, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    Sint16 start_deg, end_deg;
    (void)ud;
    if(!h || radius <= 0) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    start_deg = sdl2_arc_deg(a1);
    end_deg   = sdl2_arc_deg(a0);
    filledPieRGBA(s->rend, (Sint16)sdl2_sp(s, x), (Sint16)sdl2_sp(s, y),
                  (Sint16)sdl2_sp(s, radius), start_deg, end_deg, r, g, b, a);
}

/* ---- rounded rectangles ------------------------------------------- */

static void ek_round(void* ud, eweb_surface_t* h, int x, int y, int w, int hh,
                     int radius, int rw, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    int i;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    if(rw < 1) rw = 1;
    /* Work in device pixels: scale once, then the per-ring inset loop below
     * steps one device pixel per ring as before. */
    x = sdl2_sp(s, x); y = sdl2_sp(s, y);
    w = sdl2_sp(s, w); hh = sdl2_sp(s, hh);
    radius = sdl2_sp(s, radius); rw = sdl2_sp(s, rw);
    /* Shrink the corner radius with each inner ring so the rounded outline
     * stays concentric; clamp at 0 (SDL2_gfx treats rad=0 as a plain rect). */
    for(i = 0; i < rw; i++) {
        int rad = radius - i;
        int x2 = x + w - 1 - i;
        int y2 = y + hh - 1 - i;
        if(x2 <= x + i || y2 <= y + i) break;
        roundedRectangleRGBA(s->rend, (Sint16)(x + i), (Sint16)(y + i),
                             (Sint16)x2, (Sint16)y2,
                             (Sint16)(rad > 0 ? rad : 0), r, g, b, a);
    }
}

static void ek_fill_round(void* ud, eweb_surface_t* h, int x, int y, int w, int hh,
                          int radius, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    {
        int X = sdl2_sp(s, x), Y = sdl2_sp(s, y);
        int W = sdl2_sp(s, w), H = sdl2_sp(s, hh);
        int R = sdl2_sp(s, radius);
        roundedBoxRGBA(s->rend, (Sint16)X, (Sint16)Y,
                       (Sint16)(X + W - 1), (Sint16)(Y + H - 1),
                       (Sint16)(R > 0 ? R : 0), r, g, b, a);
    }
}

/* ---- curves -------------------------------------------------------- */

/* Adaptive de Casteljau subdivision. Emits the polyline into xy[] as
 * interleaved (x,y) floats, EXCLUDING the start point (matches the HAL
 * contract: the caller already knows p0). Tolerance 0.25px is well below the
 * sub-pixel accuracy litehtml/Canvas care about, and depth 12 caps the worst
 * case at 4096 segments. */
#define SDL2_FLATTEN_TOL 0.25f
#define SDL2_FLATTEN_MAX_DEPTH 12

static void sdl2_flatten_quad_rec(float x0, float y0, float cx, float cy, float x1, float y1,
                                   int depth, float* xy, int* n, int max_pts) {
    float mx, my, chord_mx, chord_my, dx, dy;
    float ax, ay, bx, by, midx, midy;
    if(*n >= max_pts) return;
    /* Curve midpoint at t=0.5 vs. chord midpoint: deviation drives subdivision. */
    mx = 0.25f*x0 + 0.5f*cx + 0.25f*x1;
    my = 0.25f*y0 + 0.5f*cy + 0.25f*y1;
    chord_mx = 0.5f*(x0 + x1);
    chord_my = 0.5f*(y0 + y1);
    dx = mx - chord_mx;
    dy = my - chord_my;
    if(depth >= SDL2_FLATTEN_MAX_DEPTH || (dx*dx + dy*dy) <= SDL2_FLATTEN_TOL*SDL2_FLATTEN_TOL) {
        xy[(*n)*2 + 0] = x1;
        xy[(*n)*2 + 1] = y1;
        (*n)++;
        return;
    }
    ax = 0.5f*(x0 + cx); ay = 0.5f*(y0 + cy);
    bx = 0.5f*(cx + x1); by = 0.5f*(cy + y1);
    midx = 0.5f*(ax + bx); midy = 0.5f*(ay + by);
    sdl2_flatten_quad_rec(x0, y0, ax, ay, midx, midy, depth+1, xy, n, max_pts);
    sdl2_flatten_quad_rec(midx, midy, bx, by, x1, y1, depth+1, xy, n, max_pts);
}

static void sdl2_flatten_cubic_rec(float x0, float y0,
                                    float c1x, float c1y, float c2x, float c2y,
                                    float x1, float y1,
                                    int depth, float* xy, int* n, int max_pts) {
    /* Cubic midpoint at t=0.5 vs. chord midpoint. */
    float mx = 0.125f*x0 + 0.375f*c1x + 0.375f*c2x + 0.125f*x1;
    float my = 0.125f*y0 + 0.375f*c1y + 0.375f*c2y + 0.125f*y1;
    float chord_mx = 0.5f*(x0 + x1);
    float chord_my = 0.5f*(y0 + y1);
    float dx = mx - chord_mx;
    float dy = my - chord_my;
    if(*n >= max_pts) return;
    if(depth >= SDL2_FLATTEN_MAX_DEPTH || (dx*dx + dy*dy) <= SDL2_FLATTEN_TOL*SDL2_FLATTEN_TOL) {
        xy[(*n)*2 + 0] = x1;
        xy[(*n)*2 + 1] = y1;
        (*n)++;
        return;
    }
    {
        float a1x = 0.5f*(x0 + c1x),  a1y = 0.5f*(y0 + c1y);
        float a2x = 0.5f*(c1x + c2x), a2y = 0.5f*(c1y + c2y);
        float a3x = 0.5f*(c2x + x1),  a3y = 0.5f*(c2y + y1);
        float b1x = 0.5f*(a1x + a2x), b1y = 0.5f*(a1y + a2y);
        float b2x = 0.5f*(a2x + a3x), b2y = 0.5f*(a2y + a3y);
        float mx0 = 0.5f*(b1x + b2x), my0 = 0.5f*(b1y + b2y);
        sdl2_flatten_cubic_rec(x0, y0, a1x, a1y, b1x, b1y, mx0, my0, depth+1, xy, n, max_pts);
        sdl2_flatten_cubic_rec(mx0, my0, b2x, b2y, a3x, a3y, x1, y1, depth+1, xy, n, max_pts);
    }
}

static int ek_flatten_quadratic(void* ud, float x0, float y0, float cx, float cy,
                                 float x1, float y1, float* xy, int max_pts) {
    int n = 0;
    (void)ud;
    if(!xy || max_pts <= 0) return 0;
    sdl2_flatten_quad_rec(x0, y0, cx, cy, x1, y1, 0, xy, &n, max_pts);
    return n;
}

static int ek_flatten_cubic(void* ud, float x0, float y0,
                             float cx1, float cy1, float cx2, float cy2,
                             float x1, float y1, float* xy, int max_pts) {
    int n = 0;
    (void)ud;
    if(!xy || max_pts <= 0) return 0;
    sdl2_flatten_cubic_rec(x0, y0, cx1, cy1, cx2, cy2, x1, y1, 0, xy, &n, max_pts);
    return n;
}

/* Stroke a quadratic/cubic by flattening then chaining thickLineRGBA between
 * consecutive vertices. SDL2_gfx's bezierRGBA only draws 1px curves, so the
 * flatten+thickline path is the only way to honour the HAL's `w` parameter. */
#define SDL2_STROKE_MAX_PTS 256

static void ek_stroke_quadratic(void* ud, eweb_surface_t* h, int x0, int y0,
                                 int cx, int cy, int x1, int y1, int w, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    float pts[SDL2_STROKE_MAX_PTS * 2];
    int n, i, px, py;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    n = ek_flatten_quadratic(NULL, (float)x0, (float)y0, (float)cx, (float)cy,
                              (float)x1, (float)y1, pts, SDL2_STROKE_MAX_PTS);
    /* pts[] are LOGICAL floats (the core's scanline fill uses the same space);
     * scale each vertex into device pixels only here at draw time. */
    px = sdl2_sp(s, x0); py = sdl2_sp(s, y0);
    w  = sdl2_sp(s, w);
    for(i = 0; i < n; i++) {
        int nx = (int)lroundf(pts[i*2 + 0] * s->dpr);
        int ny = (int)lroundf(pts[i*2 + 1] * s->dpr);
        if(w <= 1) lineRGBA(s->rend, (Sint16)px, (Sint16)py, (Sint16)nx, (Sint16)ny, r, g, b, a);
        else       thickLineRGBA(s->rend, (Sint16)px, (Sint16)py, (Sint16)nx, (Sint16)ny,
                                 (Uint8)(w > 255 ? 255 : w), r, g, b, a);
        px = nx; py = ny;
    }
}

static void ek_stroke_bezier(void* ud, eweb_surface_t* h, int x0, int y0,
                              int cx1, int cy1, int cx2, int cy2, int x1, int y1,
                              int w, uint32_t color) {
    sdl_surf_t* s;
    Uint8 r, g, b, a;
    float pts[SDL2_STROKE_MAX_PTS * 2];
    int n, i, px, py;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->rend) return;
    sdl2_unpack_argb(color, &r, &g, &b, &a);
    n = ek_flatten_cubic(NULL, (float)x0, (float)y0,
                          (float)cx1, (float)cy1, (float)cx2, (float)cy2,
                          (float)x1, (float)y1, pts, SDL2_STROKE_MAX_PTS);
    /* pts[] are LOGICAL floats; scale each vertex into device pixels here. */
    px = sdl2_sp(s, x0); py = sdl2_sp(s, y0);
    w  = sdl2_sp(s, w);
    for(i = 0; i < n; i++) {
        int nx = (int)lroundf(pts[i*2 + 0] * s->dpr);
        int ny = (int)lroundf(pts[i*2 + 1] * s->dpr);
        if(w <= 1) lineRGBA(s->rend, (Sint16)px, (Sint16)py, (Sint16)nx, (Sint16)ny, r, g, b, a);
        else       thickLineRGBA(s->rend, (Sint16)px, (Sint16)py, (Sint16)nx, (Sint16)ny,
                                 (Uint8)(w > 255 ? 255 : w), r, g, b, a);
        px = nx; py = ny;
    }
}

/* ---- pixel access -------------------------------------------------- */

static void ek_set_pixel(void* ud, eweb_surface_t* h, int x, int y, uint32_t color) {
    sdl_surf_t* s;
    uint32_t* px;
    (void)ud;
    if(!h) return;
    s = S(h);
    if(!s->surf) return;
    x = sdl2_sp(s, x); y = sdl2_sp(s, y);   /* logical -> device; bounds below are device */
    if(x < 0 || y < 0 || x >= s->surf->w || y >= s->surf->h) return;
    /* Write the word straight into the backing store. The previous
     * implementation routed single pixels through the SDL2_gfx software
     * renderer (pixelRGBA), which never commits them to surf->pixels, while
     * every readback path (ek_get_pixel / ek_surface_pixels / toDataURL /
     * getImageData) reads surf->pixels directly - so putImageData and the
     * getImageData internal copy were invisible to readback and canvas
     * fingerprints degenerated to all-zero. putImageData is a replace, not a
     * composite, so storing the 0xAARRGGBB word verbatim is both spec-correct
     * and symmetric with ek_get_pixel. */
    px = (uint32_t*)s->surf->pixels;
    /* A logical pixel covers a dpr x dpr device block. Writing only the block's
     * top-left device pixel left the other (dpr^2-1) pixels transparent, so the
     * composite's box-average diluted every canvas pixel to ~1/dpr^2 alpha and
     * a fully-rendered WebGL map washed out to the page background grey. Fill
     * the whole block (nearest-neighbour upscale) so reads / compositing see
     * the intended colour at full strength. */
    {
        int d = (int)lroundf(s->dpr); if(d < 1) d = 1;
        int pitch = s->surf->pitch / 4;
        for(int by = 0; by < d; ++by) {
            int yy = y + by; if(yy >= s->surf->h) break;
            uint32_t* row = px + (size_t)yy * pitch;
            for(int bx = 0; bx < d; ++bx) {
                int xx = x + bx; if(xx >= s->surf->w) break;
                row[xx] = color;
            }
        }
    }
}

static uint32_t ek_get_pixel(void* ud, eweb_surface_t* h, int x, int y) {
    sdl_surf_t* s;
    const uint32_t* px;
    (void)ud;
    if(!h) return 0;
    s = S(h);
    if(!s->surf) return 0;
    x = sdl2_sp(s, x); y = sdl2_sp(s, y);   /* logical -> device; bounds below are device */
    if(x < 0 || y < 0 || x >= s->surf->w || y >= s->surf->h) return 0;
    px = (const uint32_t*)s->surf->pixels;
    /* Surface is always ARGB8888 (we create it that way and convert decoded
     * images to match), so pitch/4 == width and the raw uint32 IS 0xAARRGGBB. */
    return px[(size_t)y * (size_t)(s->surf->pitch / 4) + (size_t)x];
}

/* ---- blit ---------------------------------------------------------- */

/* Hand-rolled scaled blit on the raw ARGB8888 words. Needed because on
 * sdl2-compat hosts (SDL2 API over SDL3) SDL_BlitScaled samples a stale
 * SDL3-side buffer for surfaces whose pixels were written directly - the GL
 * flush's setpx path - and returns success while compositing zero pixels
 * (amap's dpr2 map canvas stayed page-gray through every SDL stretch path,
 * while isolated SDL2/compat repros stayed green). Resample + blend here:
 *   blend == 0: straight copy of the sampled word (ek_blit semantics),
 *   blend == 1: src-over with the per-call alpha modulation.
 * An exact 2:1 downscale (the dpr2 canvas composite) box-averages 2x2 cells;
 * every other ratio nearest-neighbour samples. dst->clip_rect (kept in sync
 * by set_clip) and the surface bounds clip the write. Returns 0 when either
 * surface is not ARGB8888 so the caller can fall back to SDL. */
static int sdl2_blit_scaled_manual(SDL_Surface* ss, const SDL_Rect* sr,
                                   SDL_Surface* ds, const SDL_Rect* dr,
                                   uint8_t alpha, int blend) {
    const uint32_t* sp;
    uint32_t* dp;
    size_t srow, drow;
    int x0, y0, x1, y1, x, y, exact2;
    if(ss->format->format != SDL_PIXELFORMAT_ARGB8888 ||
       ds->format->format != SDL_PIXELFORMAT_ARGB8888) return 0;
    if(sr->w <= 0 || sr->h <= 0 || dr->w <= 0 || dr->h <= 0) return 1;
    x0 = dr->x; y0 = dr->y; x1 = dr->x + dr->w; y1 = dr->y + dr->h;
    if(x0 < ds->clip_rect.x) x0 = ds->clip_rect.x;
    if(y0 < ds->clip_rect.y) y0 = ds->clip_rect.y;
    if(x1 > ds->clip_rect.x + ds->clip_rect.w) x1 = ds->clip_rect.x + ds->clip_rect.w;
    if(y1 > ds->clip_rect.y + ds->clip_rect.h) y1 = ds->clip_rect.y + ds->clip_rect.h;
    if(x0 < 0) x0 = 0;
    if(y0 < 0) y0 = 0;
    if(x1 > ds->w) x1 = ds->w;
    if(y1 > ds->h) y1 = ds->h;
    if(x0 >= x1 || y0 >= y1) return 1;
    sp = (const uint32_t*)ss->pixels;
    dp = (uint32_t*)ds->pixels;
    srow = (size_t)(ss->pitch / 4);
    drow = (size_t)(ds->pitch / 4);
    exact2 = (sr->w == 2 * dr->w && sr->h == 2 * dr->h);
    for(y = y0; y < y1; ++y) {
        int sy = sr->y + (int)((int64_t)(y - dr->y) * sr->h / dr->h);
        const uint32_t* srowp;
        uint32_t* drowp = dp + (size_t)y * drow;
        if(sy < 0) sy = 0;
        if(sy >= ss->h) sy = ss->h - 1;
        srowp = sp + (size_t)sy * srow;
        for(x = x0; x < x1; ++x) {
            int sx = sr->x + (int)((int64_t)(x - dr->x) * sr->w / dr->w);
            uint32_t s;
            unsigned a, da, inv, oa, r, g, b;
            if(sx < 0) sx = 0;
            if(sx >= ss->w) sx = ss->w - 1;
            if(exact2 && sx + 1 < ss->w && sy + 1 < ss->h) {
                /* 2x2 box average, straight-alpha channels */
                uint32_t s00 = srowp[sx], s01 = srowp[sx + 1];
                uint32_t s10 = srowp[sx + srow], s11 = srowp[sx + srow + 1];
                unsigned aa = ((s00 >> 24) + (s01 >> 24) + (s10 >> 24) + (s11 >> 24)) / 4;
                unsigned rr = (((s00 >> 16) & 255) + ((s01 >> 16) & 255) + ((s10 >> 16) & 255) + ((s11 >> 16) & 255)) / 4;
                unsigned gg = (((s00 >> 8) & 255) + ((s01 >> 8) & 255) + ((s10 >> 8) & 255) + ((s11 >> 8) & 255)) / 4;
                unsigned bb = ((s00 & 255) + (s01 & 255) + (s10 & 255) + (s11 & 255)) / 4;
                s = (aa << 24) | (rr << 16) | (gg << 8) | bb;
            } else {
                s = srowp[sx];
            }
            if(!blend) { drowp[x] = s; continue; }   /* verbatim copy, alpha included */
            a = ((s >> 24) * (unsigned)alpha) / 255u;
            if(a == 0) continue;
            if(a == 255) { drowp[x] = 0xFF000000u | (s & 0x00FFFFFFu); continue; }
            da = drowp[x] >> 24;
            inv = 255u - a;
            oa = a + (da * inv) / 255u;
            if(oa == 0) { drowp[x] = 0; continue; }
            r = (((s >> 16) & 255) * a + ((drowp[x] >> 16) & 255) * da * inv / 255u) / oa;
            g = (((s >> 8) & 255) * a + ((drowp[x] >> 8) & 255) * da * inv / 255u) / oa;
            b = ((s & 255) * a + (drowp[x] & 255) * da * inv / 255u) / oa;
            drowp[x] = (oa << 24) | (r << 16) | (g << 8) | b;
        }
    }
    return 1;
}

/* Copy a libsvg raster (straight-alpha ARGB8888, packed rows) into a fresh
 * SDL surface of the same size; NULL on alloc failure (caller frees img). */
static SDL_Surface* sdl2_surface_from_svg_image(const svg_image_t* img) {
    SDL_Surface* out;
    int y;
    if(!img || img->width <= 0 || img->height <= 0) return NULL;
    out = SDL_CreateRGBSurfaceWithFormat(0, (int)img->width, (int)img->height, 32,
                                         SDL_PIXELFORMAT_ARGB8888);
    if(!out) return NULL;
    for(y = 0; y < (int)img->height; y++)
        memcpy((uint8_t*)out->pixels + (size_t)y * (size_t)out->pitch,
               img->pixels + (size_t)y * img->width,
               (size_t)img->width * sizeof(uint32_t));
    return out;
}

/* Vector counterpart of SDL_BlitScaled for SVG sources: rasterise the whole
 * document at exactly w x h device pixels so the anti-aliased edges land at
 * the destination resolution (bitmap resampling of the intrinsic raster can
 * never be this smooth when shrinking). Memoised per size in src->svg_cache,
 * so repaints/scrolling at an unchanged layout cost a plain 1:1 blit.
 * Returns the cache surface (owned by src), or NULL to fall back. */
static SDL_Surface* sdl2_svg_surface_at(sdl_surf_t* src, int w, int h) {
    svg_image_t* img;
    SDL_Surface* out;
    if(w <= 0 || h <= 0) return NULL;
    if(src->svg_cache && src->svg_cache_w == w && src->svg_cache_h == h)
        return src->svg_cache;
    img = svg_doc_render(src->svg_doc, w, h);
    if(!img) return NULL;
    out = sdl2_surface_from_svg_image(img);
    svg_free(img);
    if(!out) return NULL;
    if(src->svg_cache) SDL_FreeSurface(src->svg_cache);
    src->svg_cache = out;
    src->svg_cache_w = out->w;
    src->svg_cache_h = out->h;
    return out;
}

/* True when the src rect covers the image's whole intrinsic buffer: only
 * then does a re-raster at the dst size represent the same content. */
static bool sdl2_svg_full_src(const sdl_surf_t* src, const SDL_Rect* sr) {
    return src->svg_doc && src->surf &&
           sr->x == 0 && sr->y == 0 &&
           sr->w == src->surf->w && sr->h == src->surf->h;
}

static void ek_blit(void* ud, eweb_surface_t* src_h, int sx, int sy, int sw, int sh,
                    eweb_surface_t* dst_h, int dx, int dy, int dw, int dh) {
    sdl_surf_t *src, *dst;
    SDL_Rect sr, dr;
    (void)ud;
    if(!src_h || !dst_h) return;
    src = S(src_h); dst = S(dst_h);
    if(!src->surf || !dst->surf) return;
    /* Each side lives in its own surface's pixel space: scale the src rect by
     * the source's dpr (decoded images: 1, canvas/frame surfaces: the ratio
     * they were created at) and the dst rect by the destination's dpr. */
    sr.x = sdl2_sp(src, sx); sr.y = sdl2_sp(src, sy); sr.w = sdl2_sp(src, sw); sr.h = sdl2_sp(src, sh);
    dr.x = sdl2_sp(dst, dx); dr.y = sdl2_sp(dst, dy); dr.w = sdl2_sp(dst, dw); dr.h = sdl2_sp(dst, dh);
    /* SVG scaled off its intrinsic size: re-raster the vector at the dst
     * device size instead of resampling the intrinsic bitmap. */
    if(sr.w != dr.w || sr.h != dr.h) {
        if(sdl2_svg_full_src(src, &sr)) {
            SDL_Surface* vec = sdl2_svg_surface_at(src, dr.w, dr.h);
            if(vec) {
                SDL_SetSurfaceBlendMode(vec, SDL_BLENDMODE_NONE);
                SDL_BlitSurface(vec, NULL, dst->surf, &dr);
                return;
            }
        }
    }
    /* The reference graph_blt is a straight COPY, NOT a src-over composite:
     * its fast paths memcpy / copy rows and its resampling paths write the
     * sampled ARGB word verbatim (dst = src, alpha included). So blit must run
     * with BLENDMODE_NONE; only blit_fit_alpha blends. SDL_BlitSurface is the
     * 1:1 native-size copy the HAL documents; fall back to SDL_BlitScaled when
     * the src/dst rects differ in size, matching graph_blt's resample path.
     * dst->clip_rect (kept in sync by set_clip) bounds the write either way. */
    SDL_SetSurfaceBlendMode(src->surf, SDL_BLENDMODE_NONE);
    if(sr.w == dr.w && sr.h == dr.h)
        SDL_BlitSurface(src->surf, &sr, dst->surf, &dr);
    else if(!sdl2_blit_scaled_manual(src->surf, &sr, dst->surf, &dr, 255, 0))
        SDL_BlitScaled(src->surf, &sr, dst->surf, &dr);
}

static void ek_blit_fit_alpha(void* ud, eweb_surface_t* src_h, int sx, int sy, int sw, int sh,
                               eweb_surface_t* dst_h, int dx, int dy, int dw, int dh,
                               uint8_t alpha) {
    sdl_surf_t *src, *dst;
    SDL_Rect sr, dr;
    (void)ud;
    if(!src_h || !dst_h) return;
    src = S(src_h); dst = S(dst_h);
    if(!src->surf || !dst->surf) return;
    if(sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    /* src rect in the source's pixel space (decoded images: natural pixels),
     * dst rect in the destination's device pixels. */
    sr.x = sdl2_sp(src, sx); sr.y = sdl2_sp(src, sy); sr.w = sdl2_sp(src, sw); sr.h = sdl2_sp(src, sh);
    dr.x = sdl2_sp(dst, dx); dr.y = sdl2_sp(dst, dy); dr.w = sdl2_sp(dst, dw); dr.h = sdl2_sp(dst, dh);
    if(getenv("EWEB_CVDBG") != NULL && dr.w > 1000)
        fprintf(stderr, "[bfa] sr=%d,%d %dx%d dr=%d,%d %dx%d srcdpr=%.2f dstdpr=%.2f srcwh=%dx%d alpha=%d\n",
                sr.x, sr.y, sr.w, sr.h, dr.x, dr.y, dr.w, dr.h,
                src->dpr, dst->dpr, src->surf->w, src->surf->h, (int)alpha);
    if((sr.w != dr.w || sr.h != dr.h) && sdl2_svg_full_src(src, &sr)) {
        SDL_Surface* vec = sdl2_svg_surface_at(src, dr.w, dr.h);
        if(vec) {
            SDL_SetSurfaceBlendMode(vec, SDL_BLENDMODE_BLEND);
            SDL_SetSurfaceAlphaMod(vec, alpha);
            SDL_BlitSurface(vec, NULL, dst->surf, &dr);
            SDL_SetSurfaceAlphaMod(vec, 255);
            return;
        }
    }
    /* SDL_BlitScaled does the src-rect -> dst-rect resample in one call; the
     * per-surface alpha modulation multiplies into every source pixel's own
     * alpha before the blend, which is exactly the HAL's "alpha 0..255"
     * contract. Restore alpha=255 afterwards so the src surface stays usable
     * for subsequent un-modulated blits. */
    if(sr.w == dr.w && sr.h == dr.h) {
        SDL_SetSurfaceBlendMode(src->surf, SDL_BLENDMODE_BLEND);
        SDL_SetSurfaceAlphaMod(src->surf, alpha);
        SDL_BlitSurface(src->surf, &sr, dst->surf, &dr);
        SDL_SetSurfaceAlphaMod(src->surf, 255);
        return;
    }
    /* Scaled src-over: resample + blend by hand on the pixel words (see
     * sdl2_blit_scaled_manual - SDL_BlitScaled composites zero pixels for
     * directly-written surfaces on sdl2-compat hosts). Fall back to SDL only
     * for non-ARGB8888 formats, which the port never creates today. */
    if(sdl2_blit_scaled_manual(src->surf, &sr, dst->surf, &dr, alpha, 1)) {
        if(getenv("EWEB_CVDBG") != NULL && dr.w > 1000) {
            uint32_t* sp = (uint32_t*)src->surf->pixels;
            uint32_t* dp = (uint32_t*)dst->surf->pixels;
            fprintf(stderr, "[bfa-manual] sr=%d,%d %dx%d dr=%d,%d %dx%d src=%08x dst=%08x\n",
                    sr.x, sr.y, sr.w, sr.h, dr.x, dr.y, dr.w, dr.h,
                    sp[(size_t)(src->surf->h / 2) * (src->surf->pitch / 4) + src->surf->w / 2],
                    dp[(size_t)(dr.y + dr.h / 2) * (dst->surf->pitch / 4) + dr.x + dr.w / 2]);
        }
        return;
    }
    SDL_SetSurfaceBlendMode(src->surf, SDL_BLENDMODE_BLEND);
    SDL_SetSurfaceAlphaMod(src->surf, alpha);
    SDL_BlitScaled(src->surf, &sr, dst->surf, &dr);
    SDL_SetSurfaceAlphaMod(src->surf, 255);
}

/* ------------------------------------------------------------------ */
/* Font / text                                                         */
/* ------------------------------------------------------------------ */

/* SDL2_ttf needs a real font FILE; desktop OSes scatter them across a dozen
 * possible paths. Honour EWEBVIEW_SDL2_FONT first (lets the embedder pin a
 * specific face), then walk a short fallback list. The list is CJK-first: the
 * default face must cover Chinese/Japanese/Korean glyphs (UTF-8 pages), so the
 * CJK collections (PingFang / Noto Sans CJK / Microsoft YaHei) come before the
 * Latin-only faces, which stay as last-resort fallbacks. Returns a path that is
 * safe to keep for the process lifetime (either getenv's storage or a string
 * literal). */
static const char* sdl2_find_font_path(const char* family) {
    static const char* const s_paths[] = {
        /* macOS: PingFang SC/TC (full CJK coverage, UTF-8). Present on
         * stock macOS but not on every machine (notably stripped VMs). */
        "/System/Library/Fonts/PingFang.ttc",
        /* macOS: verified-present CJK faces, full Latin coverage too. */
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
        "/System/Library/Fonts/STHeiti Medium.ttc",
        "/System/Library/Fonts/STHeiti Light.ttc",
        "/System/Library/Fonts/Supplemental/Songti.ttc",
        "/Library/Fonts/Arial Unicode.ttf",
        /* Linux: Noto CJK (covers Chinese/Japanese/Korean). */
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        /* Windows: Microsoft YaHei. */
        "C:\\Windows\\Fonts\\msyh.ttc",
        /* Latin-only last resorts. */
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/Library/Fonts/Arial.ttf",
        "C:\\Windows\\Fonts\\arial.ttf",
        NULL
    };
    const char* env;
    int i;
    (void)family;   /* CSS family is advisory; we always resolve to one face. */
    env = SDL_getenv("EWEBVIEW_SDL2_FONT");
    if(env && env[0]) return env;
    for(i = 0; s_paths[i]; i++) {
        SDL_RWops* rw = SDL_RWFromFile(s_paths[i], "rb");
        if(rw) { SDL_RWclose(rw); return s_paths[i]; }
    }
    return NULL;
}

static bool sdl2_file_exists(const char* path) {
    SDL_RWops* rw = path ? SDL_RWFromFile(path, "rb") : NULL;
    if(!rw) return false;
    SDL_RWclose(rw);
    return true;
}

/* Emoji last-resort face: bundled Noto Emoji (monochrome outlines, OFL) under
 * <program-dir>/res/fonts/. EWEBVIEW_SDL2_EMOJI_FONT pins another file. Only
 * glyphs that BOTH the primary and the CJK face lack are taken from this face,
 * so text-style symbols (✓ ★) keep the surrounding face while picture
 * characters (U+1F300+, dingbats neither face covers) stop being tofu. */
static char g_res_base[1024];   /* tentative; the = {0} definition sits by the res:// resolver below */
static const char* sdl2_emoji_font_path(void) {
    static char s_path[1200];
    static int  s_state = -1;     /* -1 unknown, 0 absent, 1 present */
    const char* env;
    if(s_state >= 0) return s_state ? s_path : NULL;
    s_state = 0;
    env = SDL_getenv("EWEBVIEW_SDL2_EMOJI_FONT");
    if(env && env[0] && sdl2_file_exists(env)) {
        snprintf(s_path, sizeof(s_path), "%s", env);
        s_state = 1;
        return s_path;
    }
    if(g_res_base[0]) {
        snprintf(s_path, sizeof(s_path), "%sfonts/NotoEmoji-Regular.ttf", g_res_base);
        if(sdl2_file_exists(s_path)) {
            s_state = 1;
            return s_path;
        }
    }
    return NULL;
}

/* Symbols/dingbats face (bundled Noto Sans Symbols 2, OFL): sits between the
 * CJK fallback and the emoji face in the fallback chain. Noto Emoji is a
 * picture-only font - it does NOT carry text symbols like U+2713 ✓ (only its
 * heavy twin U+2714), so checkmarks/ballot marks/card suits stayed tofu on
 * pages whose Latin and CJK faces both lack them. EWEBVIEW_SDL2_SYMBOLS_FONT
 * pins another file. Same lazy singleton pattern as the emoji path. */
static const char* sdl2_symbols_font_path(void) {
    static char s_path[1200];
    static int  s_state = -1;     /* -1 unknown, 0 absent, 1 present */
    const char* env;
    if(s_state >= 0) return s_state ? s_path : NULL;
    s_state = 0;
    env = SDL_getenv("EWEBVIEW_SDL2_SYMBOLS_FONT");
    if(env && env[0] && sdl2_file_exists(env)) {
        snprintf(s_path, sizeof(s_path), "%s", env);
        s_state = 1;
        return s_path;
    }
    if(g_res_base[0]) {
        snprintf(s_path, sizeof(s_path), "%sfonts/NotoSansSymbols2-Regular.ttf", g_res_base);
        if(sdl2_file_exists(s_path)) {
            s_state = 1;
            return s_path;
        }
    }
    return NULL;
}

/* Case-insensitive substring test for face style names ("W6", "Bold", ...). */
static bool sdl2_style_has(const char* style, const char* word) {
    size_t n = strlen(word);
    if(!style) return false;
    for(; *style; style++) {
        if(SDL_strncasecmp(style, word, n) == 0) return true;
    }
    return false;
}

static bool sdl2_style_is_bold(const char* style) {
    /* Hiragino/PingFang name weights W3..W9; Latin faces say Bold/Semibold/
     * Heavy/Black. Anything >= W6 / Semibold counts as a CSS >=600 face. */
    return sdl2_style_has(style, "bold")  || sdl2_style_has(style, "heavy") ||
           sdl2_style_has(style, "black") || sdl2_style_has(style, "W6") ||
           sdl2_style_has(style, "W7")    || sdl2_style_has(style, "W8") ||
           sdl2_style_has(style, "W9");
}

static bool sdl2_style_is_italic(const char* style) {
    return sdl2_style_has(style, "italic") || sdl2_style_has(style, "oblique");
}

/* ---- CSS family -> Latin primary face ------------------------------------
 *
 * The CJK collection above is what every page USED to render with, which made
 * Latin text look wrong on every site: Hiragino's Latin glyphs are wider and
 * its space is ~1.5x a Western space, so word gaps, wrap points and button
 * widths all drifted from what Chrome/Safari lay out. Browsers pick the first
 * family in the CSS list that is installed, then fall back PER GLYPH for the
 * characters that face lacks. We do the same: the family list resolves to one
 * Latin "primary" face, and the CJK face becomes the per-glyph fallback.
 *
 * Generic-family and vendor mappings follow what Chrome does on macOS:
 * -apple-system / system-ui -> SF Pro (SFNS.ttf, a variable font whose named
 * instances give a real face for every CSS weight), sans-serif -> Helvetica,
 * serif -> Times, monospace -> Menlo. Web-font names ("Mona Sans", "Inter")
 * are simply skipped because we never load @font-face resources. */

/* Strip quotes/whitespace from one comma-separated family token, lowercase
 * it into out. Returns false when the token is empty. */
static bool sdl2_family_token(const char** cursor, char* out, size_t cap) {
    const char* p = *cursor;
    size_t n = 0;
    if(!p || !*p) return false;
    while(*p == ' ' || *p == '\t' || *p == ',') p++;
    while(*p && *p != ',') {
        char c = *p++;
        if(c == '"' || c == '\'') continue;
        if(c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if(n + 1 < cap) out[n++] = c;
    }
    while(n > 0 && (out[n-1] == ' ' || out[n-1] == '\t')) n--;
    out[n] = 0;
    *cursor = p;
    return n > 0;
}

/* Pick a face out of a .ttc by style name (Bold/Italic/Oblique/W6...), the
 * way sdl2_resolve_face did for the CJK collection. Fills spec->index/synth. */
static void sdl2_pick_ttc_face(sdl_face_spec_t* spec, bool want_bold, bool want_italic) {
    long i, n = 1, best = 0;
    bool best_bold = false, best_italic = false;
    TTF_Font* probe;
    spec->index = 0;
    spec->synth = TTF_STYLE_NORMAL;
    if(!want_bold && !want_italic) return;
    probe = TTF_OpenFontIndex(spec->path, 16, 0);
    if(!probe) return;
    n = TTF_FontFaces(probe);
    best_bold = sdl2_style_is_bold(TTF_FontFaceStyleName(probe));
    best_italic = sdl2_style_is_italic(TTF_FontFaceStyleName(probe));
    TTF_CloseFont(probe);
    for(i = 1; i < n; i++) {
        const char* fam;
        bool b, it;
        probe = TTF_OpenFontIndex(spec->path, 16, i);
        if(!probe) continue;
        fam = TTF_FontFaceFamilyName(probe);
        b = sdl2_style_is_bold(TTF_FontFaceStyleName(probe));
        it = sdl2_style_is_italic(TTF_FontFaceStyleName(probe));
        TTF_CloseFont(probe);
        /* Skip Apple's hidden ".Interface" twins; the visible face is the
         * one whose metrics the rest of the page was measured with. */
        if(fam && fam[0] == '.') continue;
        /* Exact match wins outright; otherwise prefer getting bold right,
         * since italic synthesises far better than weight does. */
        if(b == want_bold && it == want_italic) { best = i; best_bold = b; best_italic = it; break; }
        if(b == want_bold && best_bold != want_bold) { best = i; best_bold = b; best_italic = it; }
    }
    spec->index = best;
    if(want_bold && !best_bold)     spec->synth |= TTF_STYLE_BOLD;
    if(want_italic && !best_italic) spec->synth |= TTF_STYLE_ITALIC;
}

/* A family shipped as separate Regular/Bold/Italic/BoldItalic files (Arial,
 * Times New Roman, Georgia, Verdana, Courier New under macOS Supplemental,
 * DejaVu/Liberation on Linux). Any missing variant is synthesised. */
typedef struct {
    const char* regular;
    const char* bold;
    const char* italic;
    const char* bold_italic;
} sdl_font_files_t;

static bool sdl2_spec_from_files(sdl_face_spec_t* spec, const sdl_font_files_t* ff,
                                 bool want_bold, bool want_italic) {
    const char* pick = NULL;
    int synth = TTF_STYLE_NORMAL;
    if(!sdl2_file_exists(ff->regular)) return false;
    if(want_bold && want_italic && sdl2_file_exists(ff->bold_italic)) pick = ff->bold_italic;
    else if(want_bold && sdl2_file_exists(ff->bold)) { pick = ff->bold; if(want_italic) synth |= TTF_STYLE_ITALIC; }
    else if(want_italic && sdl2_file_exists(ff->italic)) { pick = ff->italic; if(want_bold) synth |= TTF_STYLE_BOLD; }
    else {
        pick = ff->regular;
        if(want_bold)   synth |= TTF_STYLE_BOLD;
        if(want_italic) synth |= TTF_STYLE_ITALIC;
    }
    spec->path = pick; spec->index = 0; spec->synth = synth;
    return true;
}

/* SF Pro is a variable font whose named-instance table is huge (five widths
 * from Ultra Compressed to Semi Condensed x nine weights x G1..G4 optical
 * grades, ~370 entries on recent macOS) and whose ORDER differs between
 * releases: on macOS 15 the plain-width "Regular"/"Bold"/... sit around
 * instance 206+, while instances 1..9 are "Ultra Compressed Ultralight" and
 * friends - which is what every -apple-system page rendered with when we
 * assumed 1..9 = 100..900. Walk the table once per file by style name and
 * remember the plain-width instance for each CSS weight. */
#define SDL_SF_WEIGHTS 9
typedef struct {
    const char* path;
    int         scanned;
    long        inst[SDL_SF_WEIGHTS];   /* named instance per weight, -1 = none */
} sdl_sf_table_t;

static sdl_sf_table_t s_sf_tables[2] = {
    { "/System/Library/Fonts/SFNS.ttf",       0, {0} },
    { "/System/Library/Fonts/SFNSItalic.ttf", 0, {0} },
};

/* Apple's weight names, in CSS 100..900 order. */
static const char* const s_sf_weight_names[SDL_SF_WEIGHTS] = {
    "Ultralight", "Thin", "Light", "Regular", "Medium", "Semibold", "Bold", "Heavy", "Black"
};

static void sdl2_sf_scan(sdl_sf_table_t* t) {
    long i;
    int k;
    t->scanned = 1;
    for(k = 0; k < SDL_SF_WEIGHTS; k++) t->inst[k] = -1;
    /* FreeType rejects an out-of-range named instance, so the first failed
     * open is the end of the table (or a pre-variable SFNS: nothing found). */
    for(i = 1; i < 1024; i++) {
        TTF_Font* probe = TTF_OpenFontIndex(t->path, 16, i << 16);
        const char* style;
        if(!probe) break;
        style = TTF_FontFaceStyleName(probe);
        for(k = 0; style && k < SDL_SF_WEIGHTS; k++) {
            size_t n = strlen(s_sf_weight_names[k]);
            /* Plain width only: the style is exactly "<Weight>" or
             * "<Weight> Italic"; "Condensed Bold" / "Bold G2" don't match. */
            if(SDL_strncasecmp(style, s_sf_weight_names[k], n) == 0 &&
               (style[n] == 0 || SDL_strcasecmp(style + n, " Italic") == 0)) {
                if(t->inst[k] < 0) t->inst[k] = i;
                break;
            }
        }
        TTF_CloseFont(probe);
    }
}

static bool sdl2_spec_sf(sdl_face_spec_t* spec, int weight, bool want_italic) {
    sdl_sf_table_t* t = &s_sf_tables[want_italic ? 1 : 0];
    int k, d;
    long inst = -1;
    if(!sdl2_file_exists(t->path)) {
        if(!want_italic) return false;
        t = &s_sf_tables[0];
        if(!sdl2_file_exists(t->path)) return false;
    }
    if(!t->scanned) sdl2_sf_scan(t);
    k = (weight + 50) / 100 - 1;
    if(k < 0) k = 0;
    if(k >= SDL_SF_WEIGHTS) k = SDL_SF_WEIGHTS - 1;
    /* Exact weight, else the nearest one the table has. */
    for(d = 0; d < SDL_SF_WEIGHTS && inst < 0; d++) {
        if(k - d >= 0 && t->inst[k - d] >= 0) inst = t->inst[k - d];
        else if(k + d < SDL_SF_WEIGHTS && t->inst[k + d] >= 0) inst = t->inst[k + d];
    }
    spec->path = t->path;
    spec->synth = TTF_STYLE_NORMAL;
    if(inst >= 0) {
        spec->index = inst << 16;
    } else {
        /* No usable instance table: default face + synthetic bold. */
        spec->index = 0;
        if(weight >= 600) spec->synth |= TTF_STYLE_BOLD;
    }
    if(want_italic && !strstr(t->path, "Italic")) spec->synth |= TTF_STYLE_ITALIC;
    return true;
}

static bool sdl2_spec_ttc(sdl_face_spec_t* spec, const char* path, bool want_bold, bool want_italic) {
    if(!sdl2_file_exists(path)) return false;
    spec->path = path;
    sdl2_pick_ttc_face(spec, want_bold, want_italic);
    return true;
}

/* ------------------------------------------------------------------ */
/* Web fonts (@font-face)                                              */
/*                                                                     */
/* The core downloads @font-face sources and registers the raw TTF/OTF */
/* bytes here under their CSS family name (lowercased, the same form   */
/* sdl2_family_token produces). Family lookup consults this table      */
/* before the installed-font chain, so a page that sets                */
/* font-family:iconfont draws the downloaded glyphs. Bumping the       */
/* generation invalidates every live handle: its next measurement or   */
/* draw re-resolves the family list and reopens the per-size faces.    */
/* ------------------------------------------------------------------ */
#define SDL_WEBFONT_MAX 24
typedef struct {
    char           family[128];
    unsigned char* data;
    int            len;
    /* Set when TTF failed to open the blob (e.g. a woff2 that slipped past
     * the engine-side magic filter - FreeType needs brotli for it). A broken
     * registration must NOT keep shadowing the family: every later resolve
     * skips it so the handle falls back to an installed face instead of
     * returning a NULL face forever (which measures every word as 0 wide and
     * collapses all the page's text - Pinterest's Pin Sans woff2). */
    int            broken;
} sdl_webfont_t;

static sdl_webfont_t s_webfonts[SDL_WEBFONT_MAX];
static int           s_webfont_count = 0;
static unsigned      s_webfont_gen   = 0;

static int sdl2_webfont_find(const char* tok) {
    int i;
    for(i = 0; i < s_webfont_count; i++)
        if(!s_webfonts[i].broken && strcmp(s_webfonts[i].family, tok) == 0) return i;
    return -1;
}

static void ek_font_webfont_add(void* ud, const char* family, const unsigned char* data, int len) {
    char tok[128];
    size_t n = 0;
    (void)ud;
    if(!family || !data || len <= 0) return;
    if(!sdl2_ensure_libs()) return;
    /* Lowercase + drop quotes, matching sdl2_family_token's token form. */
    while(*family == ' ') family++;
    for(; *family && n + 1 < sizeof(tok); family++) {
        char c = *family;
        if(c == '"' || c == '\'') continue;
        if(c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        tok[n++] = c;
    }
    while(n > 0 && tok[n-1] == ' ') n--;
    tok[n] = 0;
    if(n == 0) return;
    if(sdl2_webfont_find(tok) >= 0) return;   /* already registered */
    if(s_webfont_count >= SDL_WEBFONT_MAX) return;
    s_webfonts[s_webfont_count].data = (unsigned char*)malloc((size_t)len);
    if(!s_webfonts[s_webfont_count].data) return;
    memcpy(s_webfonts[s_webfont_count].data, data, (size_t)len);
    s_webfonts[s_webfont_count].len = len;
    snprintf(s_webfonts[s_webfont_count].family,
             sizeof(s_webfonts[s_webfont_count].family), "%s", tok);
    s_webfont_count++;
    s_webfont_gen++;
}

enum { SDL_GEN_NONE = 0, SDL_GEN_SANS, SDL_GEN_SERIF, SDL_GEN_MONO, SDL_GEN_SYSTEM };

static bool sdl2_has(const char* tok, const char* name) { return strcmp(tok, name) == 0; }

/* Try to resolve one family token to an installed face. */
static bool sdl2_spec_for_family(sdl_face_spec_t* spec, const char* tok, int weight, bool italic) {
    static const sdl_font_files_t arial = {
        "/System/Library/Fonts/Supplemental/Arial.ttf", "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/System/Library/Fonts/Supplemental/Arial Italic.ttf", "/System/Library/Fonts/Supplemental/Arial Bold Italic.ttf" };
    static const sdl_font_files_t times = {
        "/System/Library/Fonts/Supplemental/Times New Roman.ttf", "/System/Library/Fonts/Supplemental/Times New Roman Bold.ttf",
        "/System/Library/Fonts/Supplemental/Times New Roman Italic.ttf", "/System/Library/Fonts/Supplemental/Times New Roman Bold Italic.ttf" };
    static const sdl_font_files_t georgia = {
        "/System/Library/Fonts/Supplemental/Georgia.ttf", "/System/Library/Fonts/Supplemental/Georgia Bold.ttf",
        "/System/Library/Fonts/Supplemental/Georgia Italic.ttf", "/System/Library/Fonts/Supplemental/Georgia Bold Italic.ttf" };
    static const sdl_font_files_t verdana = {
        "/System/Library/Fonts/Supplemental/Verdana.ttf", "/System/Library/Fonts/Supplemental/Verdana Bold.ttf",
        "/System/Library/Fonts/Supplemental/Verdana Italic.ttf", "/System/Library/Fonts/Supplemental/Verdana Bold Italic.ttf" };
    static const sdl_font_files_t courier_new = {
        "/System/Library/Fonts/Supplemental/Courier New.ttf", "/System/Library/Fonts/Supplemental/Courier New Bold.ttf",
        "/System/Library/Fonts/Supplemental/Courier New Italic.ttf", "/System/Library/Fonts/Supplemental/Courier New Bold Italic.ttf" };
    static const sdl_font_files_t trebuchet = {
        "/System/Library/Fonts/Supplemental/Trebuchet MS.ttf", "/System/Library/Fonts/Supplemental/Trebuchet MS Bold.ttf",
        "/System/Library/Fonts/Supplemental/Trebuchet MS Italic.ttf", "/System/Library/Fonts/Supplemental/Trebuchet MS Bold Italic.ttf" };
    /* Linux equivalents, tried after the macOS files are found missing. */
    static const sdl_font_files_t dejavu_sans = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Oblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-BoldOblique.ttf" };
    static const sdl_font_files_t liberation_sans = {
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Italic.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-BoldItalic.ttf" };
    static const sdl_font_files_t liberation_serif = {
        "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf", "/usr/share/fonts/truetype/liberation/LiberationSerif-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSerif-Italic.ttf", "/usr/share/fonts/truetype/liberation/LiberationSerif-BoldItalic.ttf" };
    static const sdl_font_files_t dejavu_mono = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Oblique.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-BoldOblique.ttf" };
    bool bold = weight >= 600;
    int gen = SDL_GEN_NONE;
    spec->wf = -1;
    /* A registered @font-face family wins over every installed face. */
    {
        int wf = sdl2_webfont_find(tok);
        if(wf >= 0) {
            spec->path = NULL;
            spec->index = 0;
            spec->wf = wf;
            spec->synth = bold ? TTF_STYLE_BOLD : TTF_STYLE_NORMAL;
            return true;
        }
    }

    /* Named families installed on macOS. */
    if(sdl2_has(tok, "-apple-system") || sdl2_has(tok, "blinkmacsystemfont") ||
       sdl2_has(tok, "system-ui") || sdl2_has(tok, "ui-sans-serif") || sdl2_has(tok, "sf pro") ||
       sdl2_has(tok, "sf pro text") || sdl2_has(tok, "sf pro display"))
        gen = SDL_GEN_SYSTEM;
    else if(sdl2_has(tok, "helvetica") || sdl2_has(tok, "helvetica neue")) {
        if(sdl2_spec_ttc(spec, sdl2_has(tok, "helvetica neue") ? "/System/Library/Fonts/HelveticaNeue.ttc"
                                                                : "/System/Library/Fonts/Helvetica.ttc", bold, italic)) return true;
        gen = SDL_GEN_SANS;
    }
    else if(sdl2_has(tok, "arial"))            { if(sdl2_spec_from_files(spec, &arial, bold, italic)) return true; gen = SDL_GEN_SANS; }
    else if(sdl2_has(tok, "verdana"))          { if(sdl2_spec_from_files(spec, &verdana, bold, italic)) return true; gen = SDL_GEN_SANS; }
    else if(sdl2_has(tok, "trebuchet ms"))     { if(sdl2_spec_from_files(spec, &trebuchet, bold, italic)) return true; gen = SDL_GEN_SANS; }
    else if(sdl2_has(tok, "times new roman") || sdl2_has(tok, "times")) { if(sdl2_spec_from_files(spec, &times, bold, italic)) return true; gen = SDL_GEN_SERIF; }
    else if(sdl2_has(tok, "georgia"))          { if(sdl2_spec_from_files(spec, &georgia, bold, italic)) return true; gen = SDL_GEN_SERIF; }
    else if(sdl2_has(tok, "courier new"))      { if(sdl2_spec_from_files(spec, &courier_new, bold, italic)) return true; gen = SDL_GEN_MONO; }
    else if(sdl2_has(tok, "courier"))          { if(sdl2_spec_ttc(spec, "/System/Library/Fonts/Courier.ttc", bold, italic)) return true; gen = SDL_GEN_MONO; }
    else if(sdl2_has(tok, "menlo") || sdl2_has(tok, "sfmono-regular") || sdl2_has(tok, "sf mono") ||
            sdl2_has(tok, "ui-monospace") || sdl2_has(tok, "monaco") || sdl2_has(tok, "consolas"))
        gen = SDL_GEN_MONO;
    else if(sdl2_has(tok, "sans-serif") || sdl2_has(tok, "segoe ui") || sdl2_has(tok, "roboto") ||
            sdl2_has(tok, "noto sans") || sdl2_has(tok, "ubuntu") || sdl2_has(tok, "cantarell") ||
            sdl2_has(tok, "liberation sans") || sdl2_has(tok, "dejavu sans"))
        gen = SDL_GEN_SANS;
    else if(sdl2_has(tok, "serif") || sdl2_has(tok, "ui-serif"))
        gen = SDL_GEN_SERIF;
    else if(sdl2_has(tok, "monospace") || sdl2_has(tok, "liberation mono") || sdl2_has(tok, "dejavu sans mono"))
        gen = SDL_GEN_MONO;
    else
        return false;   /* web font or unknown family: browsers skip it too */

    switch(gen) {
    case SDL_GEN_SYSTEM:
        if(sdl2_spec_sf(spec, weight, italic)) return true;
        /* fallthrough: no SF on this box, use the sans mapping */
    case SDL_GEN_SANS:
        if(sdl2_spec_ttc(spec, "/System/Library/Fonts/Helvetica.ttc", bold, italic)) return true;
        if(sdl2_spec_from_files(spec, &arial, bold, italic)) return true;
        if(sdl2_spec_from_files(spec, &liberation_sans, bold, italic)) return true;
        if(sdl2_spec_from_files(spec, &dejavu_sans, bold, italic)) return true;
        return false;
    case SDL_GEN_SERIF:
        if(sdl2_spec_from_files(spec, &times, bold, italic)) return true;
        if(sdl2_spec_from_files(spec, &liberation_serif, bold, italic)) return true;
        return false;
    case SDL_GEN_MONO:
        if(sdl2_spec_ttc(spec, "/System/Library/Fonts/Menlo.ttc", bold, italic)) return true;
        if(sdl2_spec_from_files(spec, &courier_new, bold, italic)) return true;
        if(sdl2_spec_from_files(spec, &dejavu_mono, bold, italic)) return true;
        return false;
    default:
        return false;
    }
}

/* Resolve the CSS family list + weight/style into prim (first installed
 * family, else the sans default) and fb (the CJK collection). Done once per
 * handle; it opens a handful of faces at a nominal size, which is cheap. */
static void sdl2_resolve_font(sdl_font_t* f) {
    const char* cjk = sdl2_find_font_path(f->family);
    const char* cur = f->family;
    char tok[96];
    bool italic = f->italic != 0;
    bool have_prim = false;
    f->resolved = 1;
    f->resolved_gen = s_webfont_gen;
    f->prim.path = f->fb.path = NULL;
    f->prim.wf = f->fb.wf = -1;
    /* Emoji last-resort face (bundled Noto Emoji); never synthesised. */
    f->em.path  = sdl2_emoji_font_path();
    f->em.index = 0;
    f->em.synth = TTF_STYLE_NORMAL;
    f->em.wf = -1;
    /* Symbols/dingbats face (bundled Noto Sans Symbols 2); never synthesised. */
    f->sy.path  = sdl2_symbols_font_path();
    f->sy.index = 0;
    f->sy.synth = TTF_STYLE_NORMAL;
    f->sy.wf = -1;
    /* EWEBVIEW_SDL2_FONT pins everything to one face, as before. */
    if(!SDL_getenv("EWEBVIEW_SDL2_FONT")) {
        while(sdl2_family_token(&cur, tok, sizeof(tok))) {
            if(sdl2_spec_for_family(&f->prim, tok, f->weight, italic)) { have_prim = true; break; }
        }
        if(!have_prim && sdl2_spec_for_family(&f->prim, "sans-serif", f->weight, italic)) have_prim = true;
    }
    if(cjk) {
        f->fb.path = cjk;
        sdl2_pick_ttc_face(&f->fb, f->weight >= 600, italic);
    }
    if(!have_prim) {
        /* No Latin face installed: the CJK collection is the only face. */
        f->prim = f->fb;
        f->fb.path = NULL;
    } else if(f->fb.path && f->prim.path && strcmp(f->fb.path, f->prim.path) == 0 && f->fb.index == f->prim.index) {
        f->fb.path = NULL;
    }
}

/* Decode one UTF-8 sequence; returns bytes consumed (>=1). Malformed input
 * yields U+FFFD one byte at a time so runs still terminate. */
static int sdl2_decode_utf8(const char* s, uint32_t* cp) {
    const unsigned char* p = (const unsigned char*)s;
    if(p[0] < 0x80) { *cp = p[0]; return 1; }
    if((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F); return 2;
    }
    if((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); return 3;
    }
    if((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
              ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F); return 4;
    }
    *cp = 0xFFFD;
    return 1;
}

/* Which face draws this code point: the primary whenever it has the glyph,
 * else the CJK fallback if THAT has it, else the symbols face (text-style
 * checkmarks/dingbats), else the emoji face for the picture characters none
 * of the others cover, else the primary (renders its notdef).
 * Control/format characters never trigger a fallback switch. */
static TTF_Font* sdl2_face_for(TTF_Font* prim, TTF_Font* fb, TTF_Font* sy, TTF_Font* em, uint32_t cp) {
    if(!fb && !sy && !em) return prim;
    if(cp < 0x80) return prim;
    if(TTF_GlyphIsProvided32(prim, cp)) return prim;
    if(fb && TTF_GlyphIsProvided32(fb, cp)) return fb;
    if(sy && TTF_GlyphIsProvided32(sy, cp)) return sy;
    if(em && TTF_GlyphIsProvided32(em, cp)) return em;
    return prim;
}

/* Split text into maximal same-face runs and call fn(face, run, len, ud).
 * Returns false only when the whole string is a single PRIMARY run (the
 * caller can then use the plain single-face API with no copying). A string
 * that is entirely fallback glyphs - litehtml hands us CJK one word at a
 * time, so a CJK word like "default font" arrives on its own - is emitted as one fallback run;
 * treating it as "not mixed" sent it to the Latin face and drew notdef boxes. */
typedef void (*sdl2_run_fn)(TTF_Font* face, const char* run, int len, void* ud);
static bool sdl2_for_each_run(TTF_Font* prim, TTF_Font* fb, TTF_Font* sy, TTF_Font* em, const char* text, sdl2_run_fn fn, void* ud) {
    const char* p = text;
    const char* run_start = text;
    TTF_Font* run_face = NULL;
    bool mixed = false;
    if(!fb && !sy && !em) return false;
    while(*p) {
        uint32_t cp;
        int n = sdl2_decode_utf8(p, &cp);
        TTF_Font* face = sdl2_face_for(prim, fb, sy, em, cp);
        if(!run_face) run_face = face;
        else if(face != run_face) {
            mixed = true;
            break;
        }
        p += n;
    }
    if(!mixed) {
        if(!run_face || run_face == prim) return false;
        fn(run_face, text, (int)(p - text), ud);
        return true;
    }
    /* Second pass, now known to be mixed: emit the runs. */
    p = text; run_face = NULL; run_start = text;
    while(*p) {
        uint32_t cp;
        int n = sdl2_decode_utf8(p, &cp);
        TTF_Font* face = sdl2_face_for(prim, fb, sy, em, cp);
        if(run_face && face != run_face) {
            fn(run_face, run_start, (int)(p - run_start), ud);
            run_start = p;
        }
        run_face = face;
        p += n;
    }
    if(run_face && p > run_start) fn(run_face, run_start, (int)(p - run_start), ud);
    return true;
}

/* Open (or fetch from the per-size cache) the primary + fallback (+ symbols
 * + emoji) faces for one pixel size. *fb / *sy / *em are NULL when there is
 * no such face. */
static TTF_Font* sdl_font_faces(sdl_font_t* f, int size, TTF_Font** fb, TTF_Font** sy, TTF_Font** em) {
    TTF_Font* face;
    int i;
    if(fb) *fb = NULL;
    if(sy) *sy = NULL;
    if(em) *em = NULL;
    if(!f) return NULL;
    if(size <= 0) size = 12;
    /* A webfont registered after this handle resolved its family list may
     * have turned an unknown family into a real face: drop every cached face
     * and re-resolve so the new glyphs take effect without a page reload. */
    if(f->resolved && f->resolved_gen != s_webfont_gen) {
        for(i = 0; i < f->face_count; i++) {
            if(f->faces[i].face) TTF_CloseFont(f->faces[i].face);
            if(f->faces[i].fb)   TTF_CloseFont(f->faces[i].fb);
            if(f->faces[i].sy)   TTF_CloseFont(f->faces[i].sy);
            if(f->faces[i].em)   TTF_CloseFont(f->faces[i].em);
            if(f->faces[i].rw)   SDL_FreeRW(f->faces[i].rw);
        }
        f->face_count = 0;
        f->resolved = 0;
    }
    /* Linear scan: cache is tiny (<=24) and hits are overwhelmingly repeat
     * sizes, so this is faster than any hash we'd write. */
    for(i = 0; i < f->face_count; i++) {
        if(f->faces[i].size == size) {
            if(fb) *fb = f->faces[i].fb;
            if(sy) *sy = f->faces[i].sy;
            if(em) *em = f->faces[i].em;
            return f->faces[i].face;
        }
    }
    if(f->face_count >= SDL_FONT_MAX_FACES) {
        /* Cache full: close slot 0 and reuse it. Safe because the HAL never
         * holds a TTF_Font* across calls - it only sees eweb_font_t. */
        TTF_CloseFont(f->faces[0].face);
        if(f->faces[0].fb) TTF_CloseFont(f->faces[0].fb);
        if(f->faces[0].sy) TTF_CloseFont(f->faces[0].sy);
        if(f->faces[0].em) TTF_CloseFont(f->faces[0].em);
        if(f->faces[0].rw) SDL_FreeRW(f->faces[0].rw);
        f->faces[0].face = NULL;
        f->faces[0].fb = NULL;
        f->faces[0].sy = NULL;
        f->faces[0].em = NULL;
        f->faces[0].rw = NULL;
        f->faces[0].size = 0;
        /* Compact: shift the rest down so the next miss fills slot 0 cleanly. */
        for(i = 1; i < f->face_count; i++) f->faces[i-1] = f->faces[i];
        f->face_count--;
    }
    if(!f->resolved) sdl2_resolve_font(f);
    if(f->prim.wf < 0 && !f->prim.path) return NULL;
    if(f->prim.wf >= 0) {
        /* Webfont: open from the registry bytes; the RWops must outlive the
         * TTF_Font (FreeType reads the tables lazily), so the slot owns it. */
        sdl_webfont_t* wfn = &s_webfonts[f->prim.wf];
        SDL_RWops* rw = SDL_RWFromMem(wfn->data, wfn->len);
        face = rw ? TTF_OpenFontRW(rw, SDL_FALSE, size) : NULL;
        if(!face) {
            /* Unopenable blob (woff2 without brotli, truncated download):
             * poison the registration, drop the resolved family list and
             * re-resolve so an installed face takes over. Without this the
             * handle returns NULL forever and every measurement of the
             * family collapses to zero width. */
            if(rw) SDL_FreeRW(rw);
            wfn->broken = 1;
            f->resolved = 0;
            return sdl_font_faces(f, size, fb, sy, em);
        }
        f->faces[f->face_count].rw = rw;
    } else {
        face = TTF_OpenFontIndex(f->prim.path, size, f->prim.index);
        if(!face) return NULL;
        f->faces[f->face_count].rw = NULL;
    }
    /* No hinting: browsers on macOS position glyphs by their unhinted
     * fractional advances (with kerning), and with hinting off SDL_ttf's
     * TTF_SizeUTF8 equals the rendered width AND that browser measurement,
     * so words measure and paint at the same width Chrome gives them.
     * Hinted advances snap every glyph to a whole device pixel, which made
     * words up to 5% wider than the reference. */
    TTF_SetFontHinting(face, TTF_HINTING_NONE);
    if(f->prim.synth != TTF_STYLE_NORMAL) TTF_SetFontStyle(face, f->prim.synth);
    f->faces[f->face_count].size = size;
    f->faces[f->face_count].face = face;
    f->faces[f->face_count].fb = NULL;
    f->faces[f->face_count].sy = NULL;
    f->faces[f->face_count].em = NULL;
    if(f->fb.path) {
        TTF_Font* fbf = TTF_OpenFontIndex(f->fb.path, size, f->fb.index);
        if(fbf) {
            TTF_SetFontHinting(fbf, TTF_HINTING_NONE);
            if(f->fb.synth != TTF_STYLE_NORMAL) TTF_SetFontStyle(fbf, f->fb.synth);
            f->faces[f->face_count].fb = fbf;
        }
    }
    if(f->sy.path) {
        TTF_Font* syf = TTF_OpenFontIndex(f->sy.path, size, f->sy.index);
        if(syf) {
            TTF_SetFontHinting(syf, TTF_HINTING_NONE);
            f->faces[f->face_count].sy = syf;
        }
    }
    if(f->em.path) {
        TTF_Font* emf = TTF_OpenFontIndex(f->em.path, size, f->em.index);
        if(emf) {
            TTF_SetFontHinting(emf, TTF_HINTING_NONE);
            f->faces[f->face_count].em = emf;
        }
    }
    if(fb) *fb = f->faces[f->face_count].fb;
    if(sy) *sy = f->faces[f->face_count].sy;
    if(em) *em = f->faces[f->face_count].em;
    f->face_count++;
    return face;
}

static TTF_Font* sdl_font_face(sdl_font_t* f, int size) {
    return sdl_font_faces(f, size, NULL, NULL, NULL);
}

static eweb_font_t* ek_font_create_styled(void* ud, const char* family, int weight, int italic) {
    sdl_font_t* f;
    (void)ud;
    if(!sdl2_ensure_libs()) return NULL;
    f = (sdl_font_t*)calloc(1, sizeof(*f));
    if(!f) return NULL;
    if(family) {
        strncpy(f->family, family, sizeof(f->family) - 1);
        f->family[sizeof(f->family) - 1] = 0;
    }
    f->weight = weight > 0 ? weight : 400;
    f->italic = italic ? 1 : 0;
    f->resolved = 0;   /* resolved lazily on the first face open */
    return FH(f);
}

static eweb_font_t* ek_font_create(void* ud, const char* family) {
    return ek_font_create_styled(ud, family, 400, 0);
}

static void ek_font_destroy(void* ud, eweb_font_t* h) {
    sdl_font_t* f;
    int i;
    (void)ud;
    if(!h) return;
    f = F(h);
    for(i = 0; i < f->face_count; i++) {
        if(f->faces[i].face) TTF_CloseFont(f->faces[i].face);
        if(f->faces[i].fb)   TTF_CloseFont(f->faces[i].fb);
        if(f->faces[i].sy)   TTF_CloseFont(f->faces[i].sy);
        if(f->faces[i].em)   TTF_CloseFont(f->faces[i].em);
        if(f->faces[i].rw)   SDL_FreeRW(f->faces[i].rw);
    }
    free(f);
}

static void ek_font_metrics(void* ud, eweb_font_t* h, int size, eweb_font_metrics_t* out) {
    sdl_font_t* f;
    TTF_Font* face;
    int minx = 0, maxx = 0, miny = 0, maxy = 0, adv = 0;
    (void)ud;
    if(!out) return;
    out->ascent = out->descent = out->height = out->x_height = 0;
    if(!h) return;
    /* font-size:0 (GitHub hides table headers with font-size:0!important):
     * report zero metrics so the line box collapses instead of rasterising
     * at the 12px backstop inside a 0-height row. */
    if(size <= 0) return;
    f = F(h);
    /* Rasterise at device resolution so glyphs are crisp on HiDPI, but report
     * LOGICAL metrics: litehtml lays out with these numbers, so the page keeps
     * its normal CSS-pixel geometry while the pixels come out at native dpi. */
    face = sdl_font_face(f, sdl2_font_px(size));
    if(!face) return;
    out->ascent  = sdl2_logical_px(TTF_FontAscent(face));
    out->descent = sdl2_logical_px(TTF_FontDescent(face));   /* negative below baseline, matches litehtml */
    out->height  = sdl2_logical_px(TTF_FontHeight(face));
    /* x_height: top of the 'x' glyph above the baseline. TTF_GlyphMetrics
     * returns maxy as the distance above baseline, which IS the x-height. */
    if(TTF_GlyphMetrics(face, (Uint16)'x', &minx, &maxx, &miny, &maxy, &adv) == 0) {
        out->x_height = sdl2_logical_px(maxy);
    }
}

static int ek_font_char_width(void* ud, eweb_font_t* h, int size, uint32_t codepoint) {
    sdl_font_t* f;
    TTF_Font* face;
    TTF_Font* fb = NULL;
    TTF_Font* sy = NULL;
    TTF_Font* em = NULL;
    int minx = 0, maxx = 0, miny = 0, maxy = 0, adv = 0;
    (void)ud;
    if(!h) return 0;
    if(size <= 0) return 0;   /* font-size:0 glyphs advance nothing */
    /* Zero-width format chars (ZWSP/ZWNJ/ZWJ/BOM/soft-hyphen) carry no glyph
     * and zero advance. FreeType does NOT error for them - it returns the
     * .notdef metrics (~11px hollow box), which is how MDN's content:"\200b"
     * anchor measured as a tofu square. Short-circuit to 0. */
    if(codepoint == 0x200B || codepoint == 0x200C || codepoint == 0x200D ||
       codepoint == 0xFEFF  || codepoint == 0x00AD) return 0;
    f = F(h);
    face = sdl_font_faces(f, sdl2_font_px(size), &fb, &sy, &em);   /* device-px face, logical result */
    if(!face) return 0;
    face = sdl2_face_for(face, fb, sy, em, codepoint);
    /* TTF_GlyphMetrics32 is O(1) (FreeType charmap lookup), which matters
     * because char_width is the hottest layout callback. */
    if(TTF_GlyphMetrics32(face, codepoint, &minx, &maxx, &miny, &maxy, &adv) < 0)
        return 0;
    return sdl2_logical_px(adv);
}

/* Run callbacks for the mixed-face paths: measure sums run widths, draw
 * blits each run at the running x. */
typedef struct { int w; int h; } sdl_measure_ud_t;
static void sdl2_measure_run(TTF_Font* face, const char* run, int len, void* ud) {
    sdl_measure_ud_t* m = (sdl_measure_ud_t*)ud;
    char buf[512];
    char* tmp = buf;
    int w = 0, h = 0;
    if(len >= (int)sizeof(buf)) { tmp = (char*)malloc((size_t)len + 1); if(!tmp) return; }
    memcpy(tmp, run, (size_t)len); tmp[len] = 0;
    if(TTF_SizeUTF8(face, tmp, &w, &h) == 0) { m->w += w; if(h > m->h) m->h = h; }
    if(tmp != buf) free(tmp);
}

typedef struct { sdl_surf_t* s; int x; int y; int ascent; SDL_Color c; } sdl_draw_ud_t;
static void sdl2_draw_run(TTF_Font* face, const char* run, int len, void* ud) {
    sdl_draw_ud_t* d = (sdl_draw_ud_t*)ud;
    char buf[512];
    char* tmp = buf;
    SDL_Surface* txt;
    SDL_Rect dst;
    if(len >= (int)sizeof(buf)) { tmp = (char*)malloc((size_t)len + 1); if(!tmp) return; }
    memcpy(tmp, run, (size_t)len); tmp[len] = 0;
    txt = TTF_RenderUTF8_Blended(face, tmp, d->c);
    if(txt) {
        int adv = 0, hh = 0;
        SDL_SetSurfaceBlendMode(txt, SDL_BLENDMODE_BLEND);
        /* Layout placed the line by the PRIMARY face's ascent; shift a
         * fallback run so its baseline lands on the same row. */
        dst.x = d->x; dst.y = d->y + (d->ascent - TTF_FontAscent(face)); dst.w = txt->w; dst.h = txt->h;
        SDL_BlitSurface(txt, NULL, d->s->surf, &dst);
        SDL_FreeSurface(txt);
        /* Advance by the run's advance width, not the bitmap width, so the
         * next run starts where layout measured it. */
        if(TTF_SizeUTF8(face, tmp, &adv, &hh) == 0) d->x += adv;
        else d->x += dst.w;
    }
    if(tmp != buf) free(tmp);
}

/* Zero-width format characters (U+200B ZWSP, U+200C ZWNJ, U+200D ZWJ,
 * U+FEFF BOM/ZWNBSP, U+00AD soft hyphen) carry no glyph and zero advance
 * width, but SDL_ttf has no cmap entry for them and falls back to a .notdef
 * hollow box. Sites use them as invisible anchors - MDN's a.external::after
 * is `content:"\200b"` behind a mask-image icon and rendered as a tofu
 * square. Strip them before measure/paint so such anchors measure 0 and draw
 * nothing. Returns the stripped byte length, or -1 when the input contains
 * no zero-width char (caller keeps the original buffer, no copy). */
static int sdl2_strip_zw(const char* in, char* out, int outcap) {
    const unsigned char* p = (const unsigned char*)in;
    int i, o = 0;
    bool has_zw = false;
    for(i = 0; p[i]; i++) {
        if((p[i] == 0xE2 && p[i+1] == 0x80 && (p[i+2] == 0x8B || p[i+2] == 0x8C || p[i+2] == 0x8D)) ||
           (p[i] == 0xEF && p[i+1] == 0xBB && p[i+2] == 0xBF) ||
           (p[i] == 0xC2 && p[i+1] == 0xAD)) { has_zw = true; break; }
    }
    if(!has_zw) return -1;
    for(i = 0; p[i]; ) {
        unsigned char c = p[i];
        int cl = 1;
        bool zw = false;
        if(c == 0xE2 && p[i+1] == 0x80 && (p[i+2] == 0x8B || p[i+2] == 0x8C || p[i+2] == 0x8D)) { cl = 3; zw = true; }
        else if(c == 0xEF && p[i+1] == 0xBB && p[i+2] == 0xBF) { cl = 3; zw = true; }
        else if(c == 0xC2 && p[i+1] == 0xAD) { cl = 2; zw = true; }
        if(zw) { i += cl; continue; }
        if((c & 0xE0) == 0xC0) cl = 2;
        else if((c & 0xF0) == 0xE0) cl = 3;
        else if((c & 0xF8) == 0xF0) cl = 4;
        if(o + cl >= outcap) return -1;   /* safety: never overflow */
        for(int k = 0; k < cl; k++) out[o++] = (char)p[i+k];
        i += cl;
    }
    out[o] = 0;
    return o;
}

static void ek_font_text_size(void* ud, eweb_font_t* h, int size, const char* text,
                               int* w, int* hh) {
    sdl_font_t* f;
    TTF_Font* face;
    TTF_Font* fb = NULL;
    TTF_Font* sy = NULL;
    TTF_Font* em = NULL;
    sdl_measure_ud_t m = { 0, 0 };
    int ww = 0, hgt = 0;
    char zwstack[512];
    char* zdyn = NULL;
    const char* ttext = text;
    (void)ud;
    if(w)  *w  = 0;
    if(hh) *hh = 0;
    if(!h || !text) return;
    if(size <= 0) return;   /* font-size:0 measures empty */
    if(strlen(text) + 1 <= sizeof(zwstack)) {
        if(sdl2_strip_zw(text, zwstack, (int)sizeof(zwstack)) >= 0) ttext = zwstack;
    } else {
        zdyn = (char*)malloc(strlen(text) + 1);
        if(zdyn && sdl2_strip_zw(text, zdyn, (int)strlen(text) + 1) >= 0) ttext = zdyn;
    }
    f = F(h);
    face = sdl_font_faces(f, sdl2_font_px(size), &fb, &sy, &em);
    if(!face) { free(zdyn); return; }
    if(sdl2_for_each_run(face, fb, sy, em, ttext, sdl2_measure_run, &m)) {
        ww = m.w; hgt = m.h;
    } else if(TTF_SizeUTF8(face, ttext, &ww, &hgt) < 0) {
        free(zdyn);
        return;
    }
    free(zdyn);
    if(w)  *w  = sdl2_logical_px(ww);
    if(hh) *hh = sdl2_logical_px(hgt);
}

static void ek_font_draw_text(void* ud, eweb_surface_t* sh, int x, int y, const char* text,
                               eweb_font_t* fh, int size, uint32_t color) {
    sdl_surf_t* s;
    sdl_font_t* f;
    TTF_Font* face;
    TTF_Font* fb = NULL;
    TTF_Font* sy = NULL;
    TTF_Font* em = NULL;
    SDL_Color c;
    SDL_Surface* txt;
    SDL_Rect dst;
    sdl_draw_ud_t d;
    char zwstack[512];
    char* zdyn = NULL;
    const char* ttext = text;
    (void)ud;
    if(!sh || !fh || !text || !text[0]) return;
    if(size <= 0) return;   /* font-size:0 draws nothing */
    if(strlen(text) + 1 <= sizeof(zwstack)) {
        if(sdl2_strip_zw(text, zwstack, (int)sizeof(zwstack)) >= 0) ttext = zwstack;
    } else {
        zdyn = (char*)malloc(strlen(text) + 1);
        if(zdyn && sdl2_strip_zw(text, zdyn, (int)strlen(text) + 1) >= 0) ttext = zdyn;
    }
    if(!ttext[0]) { free(zdyn); return; }   /* pure zero-width anchor: paint nothing */
    s = S(sh);
    if(!s->surf) { free(zdyn); return; }
    f = F(fh);
    /* Rasterise at the TARGET surface's device resolution and place the glyph
     * bitmap at the surface's device coordinates (s->dpr, not g_dpr: a surface
     * created before a ratio change keeps rendering consistently). */
    face = sdl_font_faces(f, sdl2_font_px_dpr(size, s->dpr), &fb, &sy, &em);
    if(!face) { free(zdyn); return; }
    c.r = (Uint8)((color >> 16) & 0xFF);
    c.g = (Uint8)((color >> 8)  & 0xFF);
    c.b = (Uint8)( color        & 0xFF);
    c.a = (Uint8)((color >> 24) & 0xFF);
    /* Mixed Latin/CJK text: one blit per same-face run. */
    d.s = s; d.x = sdl2_sp(s, x); d.y = sdl2_sp(s, y); d.ascent = TTF_FontAscent(face); d.c = c;
    if(sdl2_for_each_run(face, fb, sy, em, ttext, sdl2_draw_run, &d)) { free(zdyn); return; }
    /* TTF_RenderUTF8_Blended produces an ARGB8888 surface with per-pixel
     * alpha; blitting it with BLEND composites correctly onto our target.
     * The HAL anchors text at its TOP-LEFT (matching litehtml's baseline
     * convention via ascent), which is exactly where BlitSurface places it. */
    txt = TTF_RenderUTF8_Blended(face, ttext, c);
    if(!txt) { free(zdyn); return; }
    SDL_SetSurfaceBlendMode(txt, SDL_BLENDMODE_BLEND);
    dst.x = d.x; dst.y = d.y; dst.w = txt->w; dst.h = txt->h;
    SDL_BlitSurface(txt, NULL, s->surf, &dst);
    SDL_FreeSurface(txt);
    free(zdyn);
}

/* ------------------------------------------------------------------ */
/* Image decode                                                        */
/* ------------------------------------------------------------------ */

/* SVG is XML text with no binary magic; SDL_image's sniffer misses it unless
 * built with a SVG backend (rare). Detect the <svg root ourselves and let
 * SDL_image try anyway - if it fails, we return NULL and the core degrades
 * to a 0x0 image, matching the HAL contract. */
static bool sdl2_looks_like_svg(const uint8_t* data, int sz) {
    int n = sz < 1024 ? sz : 1024;
    int i;
    for(i = 0; i + 3 < n; i++) {
        if(data[i] == '<' &&
           (data[i+1] == 's' || data[i+1] == 'S') &&
           (data[i+2] == 'v' || data[i+2] == 'V') &&
           (data[i+3] == 'g' || data[i+3] == 'G'))
            return true;
    }
    return false;
}

/* Parse one SVG number ("12", "1.5", "-4"); returns the position after it or
 * NULL if the next token is not a number. Hand-rolled on purpose: strtod()
 * honours the locale decimal separator and SVG always uses '.'. */
static const char* sdl2_svg_num(const char* p, const char* end, double* out) {
    double v = 0.0, frac = 0.0, div = 1.0;
    int neg = 0;
    while(p < end && (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n' || *p == '\r')) p++;
    if(p < end && (*p == '-' || *p == '+')) { neg = (*p == '-'); p++; }
    if(p >= end || ((*p < '0' || *p > '9') && *p != '.')) return NULL;
    while(p < end && *p >= '0' && *p <= '9') { v = v * 10.0 + (*p - '0'); p++; }
    if(p < end && *p == '.') {
        p++;
        while(p < end && *p >= '0' && *p <= '9') { frac = frac * 10.0 + (*p - '0'); div *= 10.0; p++; }
    }
    *out = neg ? -(v + frac / div) : (v + frac / div);
    return p;
}

/* Intrinsic raster size of an SVG, for IMG_LoadSizedSVG_RW: absolute px
 * width/height attributes win; otherwise the viewBox extent; otherwise 0x0
 * (caller falls back to the unsized load, which lets nanosvg decide). Only the
 * <svg root tag is scanned - width/height/viewBox always live there. */
static void sdl2_svg_natural_size(const uint8_t* data, int sz, int* w, int* h) {
    const char* p = (const char*)data;
    const char* end = p + sz;
    const char* tag;
    const char* tend;
    double dw = 0.0, dh = 0.0, vb[4];
    int have_w = 0, have_h = 0, i;
    *w = 0; *h = 0;
    /* Locate the <svg root tag (same scan as sdl2_looks_like_svg). */
    tag = NULL;
    for(p = (const char*)data; p + 3 < end; p++) {
        if(p[0] == '<' && (p[1] == 's' || p[1] == 'S') &&
           (p[2] == 'v' || p[2] == 'V') && (p[3] == 'g' || p[3] == 'G')) {
            tag = p;
            break;
        }
    }
    if(!tag) return;
    tend = tag;
    while(tend < end && *tend != '>') tend++;
    for(p = tag; p < tend; p++) {
        int namelen;
        const char* vp;
        char quote;
        if(*p != 'w' && *p != 'h' && *p != 'v') continue;
        /* Attribute-name boundary: reject matches inside longer names such as
         * stroke-width / line-height. */
        if(p > tag) {
            char prev = p[-1];
            if((prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') ||
               (prev >= '0' && prev <= '9') || prev == '-' || prev == ':' || prev == '_')
                continue;
        }
        if(!strncmp(p, "width", 5)) namelen = 5;
        else if(!strncmp(p, "height", 6)) namelen = 6;
        else if(!strncmp(p, "viewBox", 7) || !strncmp(p, "viewbox", 7)) namelen = 7;
        else continue;
        vp = p + namelen;
        while(vp < tend && (*vp == ' ' || *vp == '\t')) vp++;
        if(vp >= tend || *vp != '=') continue;
        vp++;
        while(vp < tend && (*vp == ' ' || *vp == '\t')) vp++;
        if(vp >= tend || (*vp != '"' && *vp != '\'')) continue;
        quote = *vp++;
        if(namelen == 7) {
            const char* q = vp;
            for(i = 0; i < 4; i++) {
                q = sdl2_svg_num(q, tend, &vb[i]);
                if(!q) break;
            }
            if(i == 4 && vb[2] > 0 && vb[3] > 0) {
                if(!have_w) { dw = vb[2]; have_w = 2; }
                if(!have_h) { dh = vb[3]; have_h = 2; }
            }
        } else {
            double val = 0.0, mult = 1.0;
            const char* q = sdl2_svg_num(vp, tend, &val);
            if(!q || val <= 0) continue;
            /* Physical units convert to CSS px at 96dpi (w3c.svg ships
             * width="5in"); %/em/rem carry no intrinsic size. */
            if(q < tend && *q != quote && *q != ' ' && *q != '\t') {
                if(!strncmp(q, "px", 2))       mult = 1.0;
                else if(!strncmp(q, "in", 2))  mult = 96.0;
                else if(!strncmp(q, "cm", 2))  mult = 96.0 / 2.54;
                else if(!strncmp(q, "mm", 2))  mult = 96.0 / 25.4;
                else if(!strncmp(q, "pt", 2))  mult = 96.0 / 72.0;
                else if(!strncmp(q, "pc", 2))  mult = 16.0;
                else continue;
            }
            val *= mult;
            if(namelen == 5) { dw = val; have_w = 1; }
            else             { dh = val; have_h = 1; }
        }
        /* Resume scanning after the closing quote of this attribute. */
        p = vp;
        while(p < tend && *p != quote) p++;
        if(p >= tend) break;
    }
    if(have_w && have_h) {
        *w = (int)(dw + 0.5);
        *h = (int)(dh + 0.5);
        if(*w > 4096) *w = 4096;
        if(*h > 4096) *h = 4096;
    } else {
        *w = 0; *h = 0;
    }
}

static eweb_surface_t* ek_image_decode(void* ud, const uint8_t* data, int size) {
    SDL_RWops* rw;
    SDL_Surface* img;
    SDL_Surface* argb;
    sdl_surf_t* s;
    (void)ud;
    if(!data || size <= 0) return NULL;
    if(!sdl2_ensure_libs()) return NULL;

    if(sdl2_looks_like_svg(data, size)) {
        /* SVG is vector text: parse it with plutosvg and KEEP the document in
         * the surface handle, so scaled blits re-raster at the exact dst
         * device size (see sdl2_svg_surface_at) - the intrinsic raster below
         * only serves surface_dims (intrinsic CSS size) and 1:1/partial-rect
         * blits. Rasterising once and resampling that bitmap is exactly what
         * makes shrunk SVGs look aliased next to a real browser. */
        svg_doc_t* doc = svg_doc_load(data, (uint32_t)size);
        if(doc) {
            int vw = 0, vh = 0;
            svg_doc_get_size(doc, &vw, &vh);
            svg_image_t* ras = (vw > 0 && vh > 0) ? svg_doc_render(doc, vw, vh) : NULL;
            argb = sdl2_surface_from_svg_image(ras);
            svg_free(ras);
            if(argb) {
                s = (sdl_surf_t*)calloc(1, sizeof(*s));
                if(!s) { SDL_FreeSurface(argb); svg_doc_free(doc); return NULL; }
                s->magic = SURF_MAGIC;
                s->surf = argb;
                s->rend = NULL;   /* decoded images are blit sources only */
                /* Natural-pixel buffer: intrinsic size == pixel size, no HiDPI
                 * scaling; scaled draws re-raster the vector instead. */
                s->lw = argb->w; s->lh = argb->h; s->dpr = 1.0f;
                s->svg_doc = doc;
                return SH(s);
            }
            svg_doc_free(doc);
        }
        /* plutosvg could not parse/render it: fall back to SDL_image's
         * nanosvg backend. Rasterise at the intrinsic size so nanosvg gets
         * explicit dimensions even for roots that only carry a viewBox or
         * percentage sizes. The sized loader never closes the RWops, so we
         * own it in both outcomes. */
        int vw = 0, vh = 0;
        sdl2_svg_natural_size(data, size, &vw, &vh);
        img = NULL;
        if(vw > 0 && vh > 0) {
            rw = SDL_RWFromConstMem(data, size);
            if(rw) {
                img = IMG_LoadSizedSVG_RW(rw, vw, vh);
                SDL_RWclose(rw);
            }
        }
        if(!img) {
            rw = SDL_RWFromConstMem(data, size);
            if(!rw) return NULL;
            img = IMG_Load_RW(rw, 1);   /* frees rw */
        }
    } else {
        rw = SDL_RWFromConstMem(data, size);
        if(!rw) return NULL;
        img = IMG_Load_RW(rw, 1);   /* frees rw */
    }
    if(!img) return NULL;

    /* Normalise to ARGB8888 so surface_pixels / get_pixel can index the
     * buffer as uint32_t* with the HAL's 0xAARRGGBB layout, and so blits
     * between decoded images and viewport surfaces never trigger a format
     * conversion on the hot path. */
    argb = SDL_ConvertSurfaceFormat(img, SDL_PIXELFORMAT_ARGB8888, 0);
    SDL_FreeSurface(img);
    if(!argb) return NULL;

    /* Decoded images are only ever blit SOURCES (the core never draws into
     * them), so skip the software renderer to save the allocation. The
     * drawing paths NULL-check s->rend before touching it. */
    s = (sdl_surf_t*)calloc(1, sizeof(*s));
    if(!s) { SDL_FreeSurface(argb); return NULL; }
    s->magic = SURF_MAGIC;
    s->surf = argb;
    s->rend = NULL;
    /* Natural-pixel buffer: intrinsic size == pixel size, no HiDPI scaling. */
    s->lw = argb->w; s->lh = argb->h; s->dpr = 1.0f;
    return SH(s);
}

/* ------------------------------------------------------------------ */
/* Network                                                             */
/* ------------------------------------------------------------------ */

/* Per-request state kept alive between net.request() and net.free_response().
 * Identical to the EwokOS reference port: libtinyhttpsc owns the response
 * buffer and header strings, so we only hold the response handle plus the
 * (key,value) index array we copied out for the HAL. */
typedef struct {
    TinyHttpsResponse* response;
    eweb_http_header_t* headers;
    uint8_t* decoded;   /* inflate()d body copy; owns the buffer resp->body aliases */
    /* Apple TLS fallback ownership (response == NULL on that path): the
     * body/header strings/error text are malloc()d by port_sdl2_apple.m
     * instead of being borrowed from a BearSSL response. */
    uint8_t* body_copy;
    char* errbuf;
    char** strings;
    int string_count;
} sdl_http_t;

/* Inflate a gzip/zlib-wrapped HTTP body. CDNs (g.alicdn.com in particular)
 * gzip script and JSON payloads even when the client sent no
 * Accept-Encoding, and libtinyhttpsc hands the compressed bytes through
 * verbatim, so the decode has to happen here in the port. windowBits 15+32
 * makes zlib auto-detect the gzip vs zlib wrapper. Returns a malloc()d
 * buffer (caller frees) or NULL when the body is not compressed or the
 * stream is truncated/corrupt - the caller then keeps the raw bytes. */
static uint8_t* ek_inflate_body(const uint8_t* src, int src_len, int* out_len) {
    z_stream zs;
    uint8_t* out;
    size_t cap;
    int ret;
    if(!src || src_len <= 0 || !out_len) return NULL;
    memset(&zs, 0, sizeof(zs));
    if(inflateInit2(&zs, 15 + 32) != Z_OK) return NULL;
    cap = (size_t)src_len * 4 + 4096;
    out = (uint8_t*)malloc(cap);
    if(!out) { inflateEnd(&zs); return NULL; }
    zs.next_in  = (Bytef*)src;
    zs.avail_in = (uInt)src_len;
    for(;;) {
        zs.next_out  = out + zs.total_out;
        zs.avail_out = (uInt)(cap - zs.total_out);
        ret = inflate(&zs, Z_NO_FLUSH);
        if(ret == Z_STREAM_END) break;
        if(ret != Z_OK) { free(out); inflateEnd(&zs); return NULL; }
        if(zs.avail_out == 0) {
            size_t ncap = cap * 2;
            uint8_t* n = (uint8_t*)realloc(out, ncap);
            if(!n) { free(out); inflateEnd(&zs); return NULL; }
            out = n; cap = ncap;
            continue;
        }
        if(zs.avail_in == 0) { free(out); inflateEnd(&zs); return NULL; }
    }
    *out_len = (int)zs.total_out;
    inflateEnd(&zs);
    return out;
}

/* Percent-encode characters that are illegal raw in a URL but that pages do
 * emit unescaped in query strings (apple.com's webfont URL carries a literal
 * '|': .../wss/fonts?families=SF+Pro,v3|SF+Pro+Icons,v3). libtinyhttpsc sends
 * the request line verbatim, so the raw byte reached the server and the font
 * 404'd, leaving the nav bag glyph as a missing-glyph blob. Already-escaped
 * '%' sequences and the reserved set are left untouched to avoid double
 * encoding. Falls back to the input when it would not fit. */
static const char* ek_url_sanitize(const char* url, char* buf, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    const unsigned char* p = (const unsigned char*)url;
    for(; *p; p++) {
        unsigned char c = *p;
        bool unsafe = (c == ' ' || c == '"' || c == '<' || c == '>' || c == '|' ||
                       c == '{' || c == '}' || c == '\\' || c == '^' || c == '`' ||
                       c >= 0x80);
        if(unsafe) {
            if(o + 3 >= cap) return url;
            buf[o++] = '%';
            buf[o++] = hex[c >> 4];
            buf[o++] = hex[c & 0xF];
        } else {
            if(o + 1 >= cap) return url;
            buf[o++] = (char)c;
        }
    }
    buf[o] = '\0';
    return buf;
}

/* Per-host certificate exceptions: the core calls set_insecure after the
 * user clicks "continue anyway" on the load-error interstitial; download
 * workers consult the set per request. Written on the engine thread, read
 * on workers -> SDL mutex, created once at port wire-up. */
static SDL_mutex* s_insec_mutex = NULL;
static char s_insec_hosts[16][256];
static int s_insec_count = 0;

static void ek_net_set_insecure(void* ud, const char* host, int on) {
    (void)ud;
    if(host == NULL || host[0] == 0 || s_insec_mutex == NULL) return;
    SDL_LockMutex(s_insec_mutex);
    int i;
    for(i = 0; i < s_insec_count; i++)
        if(strcasecmp(s_insec_hosts[i], host) == 0) break;
    if(on) {
        if(i == s_insec_count && s_insec_count < 16) {
            snprintf(s_insec_hosts[s_insec_count], sizeof(s_insec_hosts[0]),
                     "%s", host);
            s_insec_count++;
        }
    } else if(i < s_insec_count) {
        memmove(&s_insec_hosts[i], &s_insec_hosts[i + 1],
                (size_t)(s_insec_count - i - 1) * sizeof(s_insec_hosts[0]));
        s_insec_count--;
    }
    SDL_UnlockMutex(s_insec_mutex);
}

/* True when the url's host carries a certificate exception. */
static bool ek_url_host_insecure(const char* url) {
    const char* h = strstr(url, "://");
    if(h == NULL || s_insec_mutex == NULL) return false;
    h += 3;
    const char* e = h;
    while(*e && *e != '/' && *e != ':' && *e != '?' && *e != '#') e++;
    size_t n = (size_t)(e - h);
    if(n == 0 || n >= sizeof(s_insec_hosts[0])) return false;
    char host[256];
    memcpy(host, h, n);
    host[n] = '\0';
    bool found = false;
    SDL_LockMutex(s_insec_mutex);
    for(int i = 0; i < s_insec_count; i++)
        if(strcasecmp(s_insec_hosts[i], host) == 0) { found = true; break; }
    SDL_UnlockMutex(s_insec_mutex);
    return found;
}

static bool ek_net_request(void* ud, const char* url, const char* method,
                           const char* req_body, int req_body_size,
                           const eweb_http_header_t* req_headers, int req_header_count,
                           eweb_http_response_t* resp) {
    TinyHttpsRequest* request;
    TinyHttpsResponse* response;
    sdl_http_t* st;
    int i, n, body_size, attempt;
    const char* body;
    /* EWEB_NET_REPLAY target. Function scope on purpose: `url` is repointed at
     * this buffer and stays live for the whole call. Declaring it inside the
     * rewrite block below left `url` dangling the moment the block closed, and
     * the client then parsed whatever the dead frame still held - observed as
     * the replay server receiving "GET / HTTP/1.1" with the whole /u/<encoded>
     * path gone. Stack, not static: the download worker pool and the engine
     * thread call this concurrently. */
    char replay_url[16384];
    (void)ud;
    if(!url || !resp) return false;
    memset(resp, 0, sizeof(*resp));

    /* Certificate exception check uses the ORIGINAL url: the replay gate
     * below may rewrite the transport target to a local http server. */
    const bool insec = ek_url_host_insecure(url);

    /* EWEB_NET_REPLAY (temp): send every http(s) request to a local
     * record/replay server instead of the live origin, so tile arrival timing
     * stops dominating content_ms. Measured before this existed: the same
     * binary and the same URL gave content_ms 20100 / 26125 / 28111 / 30111 /
     * 32127 / 32143 across consecutive runs - a 12 s spread that makes every
     * single-run A/B unreadable.
     *
     * Only the TRANSPORT TARGET changes. The core still hands us the original
     * url and still scopes cookies / redirects against it (it built the
     * Cookie: header for that url and it re-scopes Set-Cookie per hop), so
     * replaying the recorded bytes for that url keeps the cookie jar, the
     * redirect chain and the gzip handling exactly as they were.
     *
     * The whole original url is percent-encoded into ONE path segment, so the
     * replay server recovers it verbatim and its own query string cannot be
     * confused with the origin's. A url too long to encode falls through to
     * the live origin and says so, rather than silently truncating. */
    {
        const char* rb = getenv("EWEB_NET_REPLAY");
        if(rb != NULL && rb[0] != 0 &&
           (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0)) {
            static const char hex[] = "0123456789ABCDEF";
            size_t bl = strlen(rb);
            size_t need = bl + 3 + (strlen(url) * 3) + 1;
            if(need > sizeof(replay_url)) {
                fprintf(stderr, "[replay] SKIP too long (%zu) url=%.120s\n",
                        need, url);
            } else {
                size_t o = 0;
                memcpy(replay_url, rb, bl); o = bl;
                replay_url[o++] = '/'; replay_url[o++] = 'u'; replay_url[o++] = '/';
                for(const char* p = url; *p; p++) {
                    unsigned char c = (unsigned char)*p;
                    int keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                               (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                               c == '.' || c == '~';
                    if(keep) replay_url[o++] = (char)c;
                    else {
                        replay_url[o++] = '%';
                        replay_url[o++] = hex[c >> 4];
                        replay_url[o++] = hex[c & 0xF];
                    }
                }
                replay_url[o] = '\0';
                url = replay_url;
            }
        }
    }

    /* Transient TLS failures (a CDN edge whose certificate does not cover the
     * requested name - BR_ERR_X509_BAD_SERVER_NAME - or a handshake aborted by
     * a middlebox) fail the whole request, because the connect loop commits
     * to the first reachable address and never tries the next addrinfo. A
     * fresh request re-resolves and usually lands on a good edge, so retry
     * the transport before giving up: taobao's img.alicdn.com icons and card
     * pictures otherwise stay skeleton-grey for the entire session. Only
     * transport-level TLS errors retry, and only for idempotent methods. */
    response = NULL;
    for(attempt = 0; attempt < 3; attempt++) {
    {
        char safe[4096];
        request = NewHttpsRequest(ek_url_sanitize(url, safe, sizeof(safe)));
    }
    if(!request) return false;
    if(insec) HttpsRequestSetInsecure(request, 1);

    /* WeChat login checkLogin is a ~35s server-held long poll. libtinyhttpsc's
     * connection_timeout also drives SO_RCVTIMEO, so a 10s ceiling aborts the
     * poll with EAGAIN before the server can answer. 40s covers the long poll
     * and stays close to browser behavior; connect uses non-blocking + select
     * so live hosts still connect in milliseconds. */
    HttpsRequestSetTimeout(request, 40000);
    HttpsRequestSetMaxRedirections(request, 0);   /* the core follows redirects */
    if(method && method[0] && strcmp(method, "GET") != 0)
        HttpsRequestSetMethod(request, method);   /* copies internally */
    HttpsRequestAddHeader(request, "User-Agent", EWEB_PORT_HTTP_UA);
    HttpsRequestAddHeader(request, "Sec-CH-UA", EWEB_PORT_HTTP_CH_UA);
    HttpsRequestAddHeader(request, "Sec-CH-UA-Mobile", "?0");
    HttpsRequestAddHeader(request, "Sec-CH-UA-Platform", "\"" EWEB_PORT_HTTP_UA_PLATFORM "\"");
    for(i = 0; i < req_header_count; i++) {
        if(req_headers[i].key)
            HttpsRequestAddHeader(request, req_headers[i].key,
                                  req_headers[i].value ? req_headers[i].value : "");
    }
    if(getenv("EWEB_NETDBG") && strstr(url, "h5api.m.taobao.com")) {
        fprintf(stderr, "[netdbg] request-headers url=%s\n", url);
        fprintf(stderr, "[netdbg] request-header User-Agent: %s\n", EWEB_PORT_HTTP_UA);
        fprintf(stderr, "[netdbg] request-header Sec-CH-UA: %s\n", EWEB_PORT_HTTP_CH_UA);
        fprintf(stderr, "[netdbg] request-header Sec-CH-UA-Mobile: ?0\n");
        fprintf(stderr, "[netdbg] request-header Sec-CH-UA-Platform: \"%s\"\n",
                EWEB_PORT_HTTP_UA_PLATFORM);
        for(i = 0; i < req_header_count; i++) {
            if(req_headers[i].key)
                fprintf(stderr, "[netdbg] request-header %s: %s\n", req_headers[i].key,
                        req_headers[i].value ? req_headers[i].value : "");
        }
    }
    /* SendBodyStr copies the payload (default COPY strategy) and the client
     * emits Content-Length itself, so a borrowed pointer is safe here. */
    if(req_body && req_body_size > 0)
        HttpsRequestSendBodyStr(request, (char*)req_body);

    response = HttpsRequestFetch(request);
    HttpsRequestFree(request);
    if(!response) {
        if(attempt < 2 && (!method || !method[0] || strcmp(method, "GET") == 0))
            continue;
        return false;
    }
    if(HttpsResponseError(response)) {
        const char* em = HttpsResponseGetErrorMsg(response);
        int tls_fail = (em != NULL) && (strstr(em, "tls handshake failed") != NULL);
        /* CDN edges sometimes RST the connection right after the headers
         * (anti-bot / per-client connection limits), leaving a truncated
         * body. A fresh request re-resolves DNS and usually lands on a
         * different edge, so retry idempotent GETs on truncation too.
         * Kept identical to the ewokos port. */
        int truncated = (em != NULL) &&
                        (strstr(em, "truncated response body") != NULL);
        if((tls_fail || truncated) && attempt < 2 &&
           (!method || !method[0] || strcmp(method, "GET") == 0)) {
            HttpsResponseFree(response);
            response = NULL;
            continue;
        }
    }
    break;
    }
    if(!response) return false;

#ifdef __APPLE__
    /* TLS 1.3-only origins answer BearSSL's (<= TLS 1.2) ClientHello with
     * fatal alert protocol_version, so no certificate trust setting can
     * save that handshake. Retry through the platform stack, which speaks
     * TLS 1.3 and honours the per-host exception via `insec`. */
    if(HttpsResponseError(response) && strncmp(url, "https://", 8) == 0) {
        const char* em = HttpsResponseGetErrorMsg(response);
        if(em != NULL && strstr(em, "tls handshake") != NULL) {
            eweb_apple_http_t ar;
            memset(&ar, 0, sizeof(ar));
            if(eweb_apple_net_request(url, method, req_body, req_body_size,
                                      req_headers, req_header_count,
                                      insec ? 1 : 0, &ar)) {
                HttpsResponseFree(response);
                response = NULL;
                st = (sdl_http_t*)calloc(1, sizeof(sdl_http_t));
                if(!st) {
                    for(i = 0; i < ar.string_count; i++) free(ar.strings[i]);
                    free(ar.strings);
                    free(ar.headers);
                    free(ar.body);
                    free(ar.error_msg);
                    return false;
                }
                st->headers      = ar.headers;
                st->body_copy    = ar.body;
                st->strings      = ar.strings;
                st->string_count = ar.string_count;
                st->errbuf       = ar.error_msg;
                resp->headers      = ar.headers;
                resp->header_count = ar.header_count;
                resp->status       = ar.status;
                resp->error        = ar.error;
                resp->error_msg    = ar.error_msg;
                resp->body         = ar.body;
                resp->body_size    = ar.body_size;
                resp->native       = st;
                goto have_response;
            }
        }
    }
#endif

    st = (sdl_http_t*)calloc(1, sizeof(sdl_http_t));
    if(!st) { HttpsResponseFree(response); return false; }
    st->response = response;

    /* Copy the header key/value index out into an eweb_http_header_t array.
     * The strings themselves are owned by the response and stay valid until
     * free_response, so only the (key,value) pointer pairs are copied. */
    n = BearHttpsResponse_get_headers_size(response);
    if(n > 0) {
        st->headers = (eweb_http_header_t*)calloc((size_t)n, sizeof(eweb_http_header_t));
        if(st->headers) {
            for(i = 0; i < n; i++) {
                st->headers[i].key   = BearHttpsResponse_get_header_key_by_index(response, i);
                st->headers[i].value = BearHttpsResponse_get_header_value_by_index(response, i);
            }
            resp->headers = st->headers;
            resp->header_count = n;
        }
    }

    body_size = 0;
    body = HttpsResponseReadBody(response, &body_size);
    resp->status    = HttpsResponseGetStatusCode(response);
    resp->error     = HttpsResponseError(response);
    resp->error_msg = resp->error ? HttpsResponseGetErrorMsg(response) : NULL;
    /* DIAG (temp, EWEB_NETDBG): transport-level failure reason (status -1). */
    if(resp->error && getenv("EWEB_NETDBG") != NULL) {
        const char* em = HttpsResponseGetErrorMsg(response);
        fprintf(stderr, "[netdbg] REQ-ERR url=%s status=%d msg=%s\n",
                url, (int)resp->status, em ? em : "-");
    }
    resp->body      = (uint8_t*)body;   /* response-owned; freed with it */
    resp->body_size = (body && body_size > 0) ? body_size : 0;
    resp->native    = st;
    if(getenv("EWEB_NETDBG") && strstr(url, "api.m.jd.com")) {
        fprintf(stderr, "[netdbg] RESP-HDRS status=%d n=%d url=%.90s\n",
                resp->status, n, url);
        for(i = 0; i < n; i++) {
            if(st->headers[i].key)
                fprintf(stderr, "[netdbg]   resp-hdr %s: %s\n", st->headers[i].key,
                        st->headers[i].value ? st->headers[i].value : "");
        }
    }
have_response:
    n = resp->header_count;
    /* Compressed payload? Inflate into a port-owned buffer and hand THAT to
     * the core; the Content-Encoding header is rewritten to identity so the
     * (key,value) index stays truthful about the bytes we now expose. */
    if(resp->body_size > 2 && st->headers) {
        int compressed = 0;
        for(i = 0; i < n; i++) {
            const char* k = st->headers[i].key;
            const char* v = st->headers[i].value;
            if(!k || !v) continue;
            if(strcasecmp(k, "Content-Encoding") != 0) continue;
            if(strstr(v, "gzip") || strstr(v, "deflate")) compressed = 1;
        }
        if(compressed) {
            int dlen = 0;
            uint8_t* dec = ek_inflate_body(resp->body, resp->body_size, &dlen);
            if(dec) {
                st->decoded = dec;
                resp->body = dec;
                resp->body_size = dlen;
                for(i = 0; i < n; i++)
                    if(st->headers[i].key &&
                       strcasecmp(st->headers[i].key, "Content-Encoding") == 0)
                        st->headers[i].value = "identity";
            } else {
                fprintf(stderr, "[ewebview] net: Content-Encoding gzip but "
                        "inflate failed: url=%s bytes=%d\n", url, resp->body_size);
            }
        }
    }
    if(getenv("EWEB_NETDBG") != NULL) {
        fprintf(stderr, "[netdbg] url=%s status=%d body=%d\n", url,
                (int)resp->status, (int)resp->body_size);
        for(i = 0; i < resp->header_count; i++) {
            const char* k = resp->headers[i].key;
            const char* v = resp->headers[i].value;
            if(k != NULL && v != NULL && strcasecmp(k, "Set-Cookie") == 0)
                fprintf(stderr, "[netdbg] set-cookie url=%s value=%s\n", url, v);
        }
        if(strstr(url, "fourier.") != NULL) {
            for(i = 0; i < resp->header_count; i++) {
                const char* k = resp->headers[i].key;
                const char* v = resp->headers[i].value;
                if(k != NULL && v != NULL)
                    fprintf(stderr, "[netdbg] response header %s: %s\n", k, v);
            }
        }
        /* On a refusal, the first bytes of the body say WHO refused: a WAF
         * page carries a vendor reference id, an app-level refusal carries a
         * csrf/permission message. Dump a prefix so the layer is identifiable
         * without a rebuild. */
        /* MTOP (h5api) returns HTTP 200 even for logical refusals
         * (FAIL_SYS_TOKEN_EMPTY / LOGIN_FAILED / an empty result), so a 200
         * body prefix is needed to tell a real payload from an error
         * envelope. Dump for refusals and for every MTOP hop. */
        int want_body = (resp->status >= 400) ||
                        (strstr(url, "h5api") != NULL);
        if(want_body && resp->body && resp->body_size > 0) {
            int len = resp->body_size < 700 ? (int)resp->body_size : 700;
            fprintf(stderr, "[netdbg] body[0..%d]=\n%.*s\n", len, len,
                    (const char*)resp->body);
        }
    }
    return true;
}

static void ek_net_free_response(void* ud, eweb_http_response_t* resp) {
    sdl_http_t* st;
    (void)ud;
    if(!resp) return;
    st = (sdl_http_t*)resp->native;
    if(st) {
        if(st->decoded) free(st->decoded);
        if(st->body_copy) free(st->body_copy);
        if(st->errbuf) free(st->errbuf);
        for(int i = 0; i < st->string_count; i++) free(st->strings[i]);
        free(st->strings);
        if(st->headers) free(st->headers);
        if(st->response) HttpsResponseFree(st->response);
        free(st);
    }
    memset(resp, 0, sizeof(*resp));
}

/* file:// reads go through plain C stdio - portable across every desktop OS
 * SDL2 runs on, and free()able by the core with the matching free(). */
static uint8_t* ek_net_read_file(void* ud, const char* path, int* out_size) {
    FILE* fp;
    long sz;
    uint8_t* buf;
    size_t got;
    (void)ud;
    if(out_size) *out_size = 0;
    if(!path || !path[0]) return NULL;
    fp = fopen(path, "rb");
    if(!fp) return NULL;
    if(fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    sz = ftell(fp);
    if(sz < 0) { fclose(fp); return NULL; }
    rewind(fp);
    buf = (uint8_t*)malloc((size_t)sz + 1);   /* +1 so the core can NUL-terminate */
    if(!buf) { fclose(fp); return NULL; }
    got = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    buf[got] = 0;
    if(out_size) *out_size = (int)got;
    return buf;
}

/* "res://" is the port's private resource scheme. The core strips the scheme and
 * hands us the remainder (e.g. "default.css" for "res://default.css"); we resolve
 * it against the directory of the running program, i.e. <program-dir>/res/<name>,
 * mirroring the EwokOS port's x_get_res_name.
 *
 * g_res_base caches "<program-dir>/res/" (trailing slash), computed once in
 * eweb_port_sdl2() from SDL_GetBasePath() on the UI thread before ewebview_create
 * spawns the download worker, so this resolver stays lock-free and re-entrant.
 *
 * The result MUST be absolute: the core dresses it as "file:/" + <result> and
 * loadURL only treats a URL beginning with "file://" as a local read, which needs
 * <result> to start with '/'. SDL_GetBasePath() always returns an absolute path
 * with a trailing separator, so that holds. An absolute remainder is passed
 * through unchanged; if the base path was unavailable we return NULL (scheme
 * unsupported) rather than emit a broken relative path. */
static char g_res_base[1024] = {0};

static const char* ek_net_resolve_resource(void* ud, const char* res, char* buf, int bufsize) {
    int n;
    (void)ud;
    if(!res || !buf || bufsize <= 0) return NULL;
    if(res[0] == '/')
        n = snprintf(buf, (size_t)bufsize, "%s", res);
    else if(g_res_base[0])
        n = snprintf(buf, (size_t)bufsize, "%s%s", g_res_base, res);
    else
        return NULL;   /* base path unavailable; leave res:// unsupported */
    if(n <= 0 || n >= bufsize || buf[0] == 0) return NULL;
    return buf;
}

/* ------------------------------------------------------------------ */
/* Clock                                                               */
/* ------------------------------------------------------------------ */

/* The core's chunked style walk (litehtml document::update_master_styles_step)
 * compares an absolute deadline computed here against litehtml's internal
 * sys_tic_ms(), which reads clock_gettime(CLOCK_MONOTONIC). If the port clock
 * used a different epoch (SDL_GetTicks counts from SDL_Init, CLOCK_MONOTONIC
 * from boot), the deadline comparison would be meaningless - sys_tic_ms() would
 * always dwarf the deadline and every chunk would bail immediately, spinning the
 * engine thread at 100% without ever finishing the style pass. Reading the same
 * CLOCK_MONOTONIC keeps the two bases identical. Every other ticMs() use in the
 * core is difference-only, so the epoch choice is irrelevant to them. */
static uint64_t ek_clock_tic_ms(void* ud) {
    (void)ud;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void ek_clock_sleep_ms(void* ud, uint32_t ms) {
    (void)ud;
    SDL_Delay(ms);
}

/* ------------------------------------------------------------------ */
/* Platform utilities                                                  */
/* ------------------------------------------------------------------ */

/* Desktop OSes expose no cheap non-dereferencing heap-membership test (that
 * is an EwokOS libgloss extension). The HAL marks ptr_sane OPTIONAL and the
 * JS<->DOM bridge degrades to trusting the liveness tag alone when it is
 * NULL, so we leave it unset rather than ship a misleading "always true"
 * stub that would defeat the forgery check entirely. */

static void ek_sys_log(void* ud, const char* text) {
    (void)ud;
    if(text) SDL_Log("%s", text);
}

/* System clipboard. SDL hands back an SDL_malloc'd string; copy it into a
 * plain malloc'd buffer so the core can release it with the matching free(). */
static char* ek_sys_clipboard_get(void* ud) {
    (void)ud;
    if(!SDL_HasClipboardText()) return NULL;
    char* sdl = SDL_GetClipboardText();
    if(!sdl) return NULL;
    size_t n = strlen(sdl);
    char* buf = (char*)malloc(n + 1);
    if(buf) memcpy(buf, sdl, n + 1);
    SDL_free(sdl);
    return buf;
}

static void ek_sys_clipboard_set(void* ud, const char* text) {
    (void)ud;
    if(text) SDL_SetClipboardText(text);
}

/* ------------------------------------------------------------------ */
/* Bundle                                                              */
/* ------------------------------------------------------------------ */

/* eweb_port_init() (a plain memset) lives in the ewebview core, not here:
 * it is platform-independent and must exist even when no port is linked. */

void eweb_port_sdl2(eweb_port_t* port, void* ud) {
    if(!port) return;
    memset(port, 0, sizeof(*port));

    /* Cache "<program-dir>/res/" once for the res:// resolver (see
     * ek_net_resolve_resource). Read here on the UI thread - before
     * ewebview_create() spawns the download worker that later calls the resolver
     * - so g_res_base can be used lock-free. Guarded so repeat inits don't
     * re-query SDL_GetBasePath(). */
    if(g_res_base[0] == 0) {
        char* bp = SDL_GetBasePath();
        if(bp) {
            snprintf(g_res_base, sizeof(g_res_base), "%sres/", bp);
            SDL_free(bp);
        }
    }

    port->gfx.ud = ud;
    port->gfx.surface_new       = ek_surface_new;
    port->gfx.surface_free      = ek_surface_free;
    port->gfx.surface_dims      = ek_surface_dims;
    port->gfx.surface_pixels    = ek_surface_pixels;
    port->gfx.surface_native    = ek_surface_native;
    port->gfx.surface_clear     = ek_surface_clear;
    port->gfx.surface_set_clip  = ek_surface_set_clip;
    port->gfx.surface_unset_clip= ek_surface_unset_clip;
    port->gfx.fill_rect         = ek_fill_rect;
    port->gfx.clear_rect        = ek_clear_rect;
    port->gfx.rect              = ek_rect;
    port->gfx.line              = ek_line;
    port->gfx.wline             = ek_wline;
    port->gfx.circle            = ek_circle;
    port->gfx.fill_circle       = ek_fill_circle;
    port->gfx.arc               = ek_arc;
    port->gfx.fill_arc          = ek_fill_arc;
    port->gfx.round             = ek_round;
    port->gfx.fill_round        = ek_fill_round;
    port->gfx.stroke_quadratic  = ek_stroke_quadratic;
    port->gfx.stroke_bezier     = ek_stroke_bezier;
    port->gfx.flatten_quadratic = ek_flatten_quadratic;
    port->gfx.flatten_cubic     = ek_flatten_cubic;
    port->gfx.set_pixel         = ek_set_pixel;
    port->gfx.get_pixel         = ek_get_pixel;
    port->gfx.blit              = ek_blit;
    port->gfx.blit_fit_alpha    = ek_blit_fit_alpha;

    port->font.ud          = ud;
    port->font.create      = ek_font_create;
    port->font.destroy     = ek_font_destroy;
    port->font.metrics     = ek_font_metrics;
    port->font.char_width  = ek_font_char_width;
    port->font.text_size   = ek_font_text_size;
    port->font.draw_text   = ek_font_draw_text;
    port->font.create_styled = ek_font_create_styled;
    port->font.webfont_add   = ek_font_webfont_add;

    port->image.ud     = ud;
    port->image.decode = ek_image_decode;

    port->net.ud               = ud;
    port->net.request          = ek_net_request;
    port->net.free_response    = ek_net_free_response;
    port->net.read_file        = ek_net_read_file;
    port->net.resolve_resource = ek_net_resolve_resource;
    port->net.set_insecure     = ek_net_set_insecure;
    if(s_insec_mutex == NULL) s_insec_mutex = SDL_CreateMutex();

    port->clock.ud       = ud;
    port->clock.tic_ms   = ek_clock_tic_ms;
    port->clock.sleep_ms = ek_clock_sleep_ms;

    port->sys.ud       = ud;
    port->sys.ptr_sane = NULL;   /* no portable heap-membership test; OPTIONAL */
    port->sys.log      = ek_sys_log;
    port->sys.clipboard_get = ek_sys_clipboard_get;
    port->sys.clipboard_set = ek_sys_clipboard_set;
}
