/* EWebCanvasGlue.cc - the Canvas 2D embedder half of ewebview.
 *
 * The glue between the pure-C bridge (mario natives/js_canvas.c) and the rest
 * of the engine:
 *
 *   - Thin C-callback trampolines. The bridge calls through
 *     js_canvas_callbacks_t function pointers; each trampoline just casts the
 *     opaque handle back to an EWebCanvas* and forwards to the matching
 *     method. All the actual drawing lives in the EWebCanvas class
 *     (EWebCanvas.h/.cc), which maps 1:1 onto the port's gfx/font tables -
 *     nothing is re-implemented here.
 *   - The two callbacks that need engine internals (canvas_create,
 *     bitmap_from_element) stay static members so they can reach the canvas
 *     registry and the active EWebContainer.
 *   - The canvas registry itself: getOrCreateCanvas / freeCanvases /
 *     drawCanvas / registerCanvasNatives.
 *
 * Threading: every callback runs synchronously on the engine thread inside a
 * VM run; the engine exclusively owns the VM and the documents, so no locking
 * is needed (and none may be taken). `ctx` is the owning EWebEngine; `canvas`
 * is the EWebCanvas* that jsCanvasCreate handed back. The EWebCanvas objects
 * are owned by the engine and freed per page load in cleanupBuildResources();
 * the bridge's per-context state is freed by vm_close().
 */

#include "EWebInternal.h"
#include "EWebLog.h"

#include <mario/js_canvas.h>

#include <string>
#include <string.h>

namespace eweb {

/* ==================================================================
 * C-callback trampolines -> EWebCanvas methods
 *
 * File-static (not EWebEngine members): they only need the EWebCanvas and the
 * port, never the engine's private state. `canvas` is the EWebCanvas* the
 * bridge stored; `ctx` is the EWebEngine (used only to reach the port).
 * ================================================================== */

static void jsCanvasCanvasDims(void* ctx, void* canvas, int* w, int* h)
{
    (void)ctx;
    EWebCanvas* cv = (EWebCanvas*)canvas;
    if(w) *w = (cv != nullptr) ? cv->width()  : 0;
    if(h) *h = (cv != nullptr) ? cv->height() : 0;
}

/* ---- Anonymous offscreen bitmaps (ImageData / pattern / drawImage src) ----
 * These are raw eweb_surface_t* the BRIDGE owns, not EWebCanvas objects, so
 * they go straight to the port's gfx table. Cleared to transparent so
 * putImageData / getImageData see a defined buffer; the surface is uint32_t
 * ARGB, matching the bridge's pixel format. */

static void* jsCanvasBitmapCreate(void* ctx, int w, int h)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(self == nullptr || w <= 0 || h <= 0) return nullptr;
    const eweb_gfx_t& gfx = self->m_port.gfx;
    eweb_surface_t* g = gfx.surface_new(gfx.ud, w, h);
    if(g == nullptr) return nullptr;
    if(gfx.surface_clear != nullptr)
        gfx.surface_clear(gfx.ud, g, 0x00000000u);   /* transparent black */
    return (void*)g;
}

static void jsCanvasBitmapFree(void* ctx, void* bitmap)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(self == nullptr || bitmap == nullptr) return;
    self->m_port.gfx.surface_free(self->m_port.gfx.ud, (eweb_surface_t*)bitmap);
}

static void jsCanvasBitmapDims(void* ctx, void* bitmap, int* w, int* h)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(w) *w = 0;
    if(h) *h = 0;
    if(self == nullptr || bitmap == nullptr) return;
    const eweb_gfx_t& gfx = self->m_port.gfx;
    if(gfx.surface_dims != nullptr)
        gfx.surface_dims(gfx.ud, (eweb_surface_t*)bitmap, w, h);
}

static uint32_t* jsCanvasBitmapData(void* ctx, void* bitmap, int* w, int* h)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(w) *w = 0;
    if(h) *h = 0;
    if(self == nullptr || bitmap == nullptr) return nullptr;
    const eweb_gfx_t& gfx = self->m_port.gfx;
    if(gfx.surface_pixels == nullptr) return nullptr;   /* bridge falls back to get/set_pixel */
    if(self->isJsCanvas(bitmap)) {
        /* Direct exposure of a live canvas: pending WebGL draws land first. */
        EWebCanvas* cv = (EWebCanvas*)bitmap;
        cv->ensureSync();
        return gfx.surface_pixels(gfx.ud, cv->bitmap(), w, h);
    }
    return gfx.surface_pixels(gfx.ud, (eweb_surface_t*)bitmap, w, h);
}

/* ---- Drawing primitives -> EWebCanvas methods ---- */

static void jsCanvasFillRect(void* ctx, void* canvas, int x, int y, int w, int h, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->fillRect(x, y, w, h, color);
}

static void jsCanvasClearRect(void* ctx, void* canvas, int x, int y, int w, int h)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->clearRect(x, y, w, h);
}

static void jsCanvasStrokeRect(void* ctx, void* canvas, int x, int y, int w, int h, int lw, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->strokeRect(x, y, w, h, lw, color);
}

static void jsCanvasDrawLine(void* ctx, void* canvas, int x0, int y0, int x1, int y1, int w, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->drawLine(x0, y0, x1, y1, w, color);
}

static void jsCanvasFillCircle(void* ctx, void* canvas, int cx, int cy, int r, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->fillCircle(cx, cy, r, color);
}

static void jsCanvasStrokeCircle(void* ctx, void* canvas, int cx, int cy, int r, int lw, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->strokeCircle(cx, cy, r, lw, color);
}

static void jsCanvasFillArc(void* ctx, void* canvas, int cx, int cy, int r, float a0, float a1, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->fillArc(cx, cy, r, a0, a1, color);
}

static void jsCanvasStrokeArc(void* ctx, void* canvas, int cx, int cy, int r, int lw, float a0, float a1, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->strokeArc(cx, cy, r, lw, a0, a1, color);
}

static void jsCanvasFillRoundRect(void* ctx, void* canvas, int x, int y, int w, int h, int r, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->fillRoundRect(x, y, w, h, r, color);
}

static void jsCanvasStrokeRoundRect(void* ctx, void* canvas, int x, int y, int w, int h, int r, int lw, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->strokeRoundRect(x, y, w, h, r, lw, color);
}

static void jsCanvasStrokeQuadratic(void* ctx, void* canvas, int x0, int y0, int cx, int cy, int x1, int y1, int lw, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->strokeQuadratic(x0, y0, cx, cy, x1, y1, lw, color);
}

static void jsCanvasStrokeBezier(void* ctx, void* canvas, int x0, int y0, int cx1, int cy1, int cx2, int cy2, int x1, int y1, int lw, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->strokeBezier(x0, y0, cx1, cy1, cx2, cy2, x1, y1, lw, color);
}

/* ---- Curve flattening (pure math, no bitmap) ----
 * The bridge calls these to bake a curve into its device-space path so it can
 * scanline FILL it (the gfx curve strokers only draw). Forward to the port's
 * flatteners so the de Casteljau subdivision lives in exactly one place; the
 * HAL marks them OPTIONAL, so a missing hook degrades to a straight chord. */

static int jsCanvasFlattenQuadratic(void* ctx, float x0, float y0, float cx, float cy, float x1, float y1, float* xy, int max_pts)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(self != nullptr && self->m_port.gfx.flatten_quadratic != nullptr)
        return self->m_port.gfx.flatten_quadratic(self->m_port.gfx.ud,
                                                  x0, y0, cx, cy, x1, y1, xy, max_pts);
    /* Chord fallback: the end point only (start excluded per the contract). */
    if(xy == nullptr || max_pts < 1) return 0;
    xy[0] = x1;
    xy[1] = y1;
    return 1;
}

static int jsCanvasFlattenCubic(void* ctx, float x0, float y0, float cx1, float cy1, float cx2, float cy2, float x1, float y1, float* xy, int max_pts)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(self != nullptr && self->m_port.gfx.flatten_cubic != nullptr)
        return self->m_port.gfx.flatten_cubic(self->m_port.gfx.ud,
                                              x0, y0, cx1, cy1, cx2, cy2, x1, y1, xy, max_pts);
    if(xy == nullptr || max_pts < 1) return 0;
    xy[0] = x1;
    xy[1] = y1;
    return 1;
}

/* ---- Pixel access / blit ---- */

static void jsCanvasSetPixel(void* ctx, void* canvas, int x, int y, uint32_t color)
{
    if(canvas == nullptr) return;
    EWebEngine* self = (EWebEngine*)ctx;
    /* The bridge routes BOTH handle kinds through set_pixel: the ctx's canvas
     * (a registered EWebCanvas*) and anonymous ImageData bitmaps (a raw
     * eweb_surface_t* from bitmap_create). Casting a raw surface to EWebCanvas*
     * writes into a misinterpreted object and silently drops the pixel, which
     * is why getImageData/putImageData round-trips read back all zero. Branch
     * on registry membership; raw surfaces go straight to the port gfx table. */
    if(self != nullptr && self->isJsCanvas(canvas)) {
        ((EWebCanvas*)canvas)->setPixel(x, y, color);
        return;
    }
    if(self != nullptr && self->m_port.gfx.set_pixel != nullptr)
        self->m_port.gfx.set_pixel(self->m_port.gfx.ud, (eweb_surface_t*)canvas, x, y, color);
}

static uint32_t jsCanvasGetPixel(void* ctx, void* canvas, int x, int y)
{
    if(canvas == nullptr) return 0;
    EWebEngine* self = (EWebEngine*)ctx;
    if(self != nullptr && self->isJsCanvas(canvas))
        return ((EWebCanvas*)canvas)->getPixel(x, y);
    if(self != nullptr && self->m_port.gfx.get_pixel != nullptr)
        return self->m_port.gfx.get_pixel(self->m_port.gfx.ud, (eweb_surface_t*)canvas, x, y);
    return 0;
}

static void jsCanvasBlit(void* ctx, void* canvas, void* src,
                         int sx, int sy, int sw, int sh,
                         int dx, int dy, int dw, int dh,
                         uint8_t alpha, int smooth)
{
    (void)smooth;
    EWebEngine* self = (EWebEngine*)ctx;
    EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv == nullptr) return;
    cv->ensureSync();   /* destination may carry pending WebGL draws */
    eweb_surface_t* sb = (eweb_surface_t*)src;
    if(self != nullptr && self->isJsCanvas(src)) {
        /* drawImage(otherCanvas): the source handle is an EWebCanvas*, not a
         * raw surface — sync its pending WebGL draws and blit its backing. */
        EWebCanvas* scv = (EWebCanvas*)src;
        scv->ensureSync();
        sb = scv->bitmap();
    }
    cv->blit(sb, sx, sy, sw, sh, dx, dy, dw, dh, alpha);
}

/* ---- Deferred WebGL sync + bulk pixel push ---- */

static void jsCanvasSetSync(void* ctx, void* canvas, void (*sync)(void* ud), void* ud)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(getenv("EWEB_GLDBG") != nullptr)
        fprintf(stderr, "[glsetsync] cv=%p fn=%p\n", canvas, (void*)(uintptr_t)sync);
    if(self != nullptr && self->isJsCanvas(canvas))
        ((EWebCanvas*)canvas)->setSync(sync, ud);
}

static void jsCanvasSetPixels(void* ctx, void* canvas, int x, int y, int w, const uint32_t* argb)
{
    if(canvas == nullptr || argb == nullptr || w <= 0) return;
    EWebEngine* self = (EWebEngine*)ctx;
    if(self != nullptr && self->isJsCanvas(canvas)) {
        ((EWebCanvas*)canvas)->setPixels(x, y, w, argb);
        return;
    }
    /* Raw ImageData-style surface: per-pixel through the port. */
    if(self != nullptr && self->m_port.gfx.set_pixel != nullptr)
        for(int i = 0; i < w; ++i)
            self->m_port.gfx.set_pixel(self->m_port.gfx.ud, (eweb_surface_t*)canvas, x + i, y, argb[i]);
}

/* ---- Text ---- */

static void jsCanvasSetFont(void* ctx, void* canvas, const char* family, int weight, int italic)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->setFont(family, weight, italic);
}

static void jsCanvasDrawText(void* ctx, void* canvas, int x, int y, const char* text, float size, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->drawText(x, y, text, size, color);
}

static void jsCanvasStrokeText(void* ctx, void* canvas, int x, int y, const char* text, float size, int lw, uint32_t color)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->strokeText(x, y, text, size, lw, color);
}

static void jsCanvasTextSize(void* ctx, void* canvas, const char* text, float size, int* w, int* h)
{
    (void)ctx;
    EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv == nullptr) { if(w) *w = 0; if(h) *h = 0; return; }
    cv->textSize(text, size, w, h);
}

/* ---- Clipping ---- */

static void jsCanvasSetClip(void* ctx, void* canvas, int x, int y, int w, int h)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->setClip(x, y, w, h);
}

static void jsCanvasClearClip(void* ctx, void* canvas)
{
    (void)ctx; EWebCanvas* cv = (EWebCanvas*)canvas;
    if(cv) cv->clearClip();
}

/* ==================================================================
 * Callbacks that need EWebEngine internals (static members)
 * ================================================================== */

/* canvas_create: look up (or lazily create) the EWebCanvas backing the
 * <canvas> element whose id the bridge passes. Needs the engine's registry. */
void* EWebEngine::jsCanvasCreate(void* ctx, const char* id, int w, int h)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(self == nullptr) return nullptr;
    return (void*)self->getOrCreateCanvas((id != nullptr) ? id : "", w, h);
}

/* Resolve an <img> Element handle to its decoded bitmap. The element handle is
 * the litehtml::element* the DOM bridge stashed on the Element instance's
 * ->value; read its src attr, resolve against the container's base URL, and
 * look it up in the same cache litehtml uses for layout. The returned
 * eweb_surface_t* is owned by the EWebContainer - the bridge must NOT free it.
 * Needs the engine's active container, so it stays a member. */
void* EWebEngine::jsCanvasBitmapFromElement(void* ctx, void* el)
{
    EWebEngine* self = (EWebEngine*)ctx;
    if(self == nullptr || el == nullptr) return nullptr;
    litehtml::element* e = (litehtml::element*)el;
    const char* src = e->get_attr("src", nullptr);
    if(src == nullptr || src[0] == 0) return nullptr;
    /* Pick the container that owns the element: build container while a build
     * is in flight (scripts run in BUILD_RUN_JS), else the visible container. */
    EWebContainer* container = (self->m_buildContainer != nullptr) ? self->m_buildContainer : self->m_container;
    if(container == nullptr) return nullptr;
    std::string url = container->resolveUrl(std::string(src));
    return (void*)container->getImage(url);
}

/* ==================================================================
 * EWebEngine canvas registry
 * ================================================================== */

EWebCanvas* EWebEngine::getOrCreateCanvas(const std::string& id, int w, int h)
{
    /* Negative dims mean LOOKUP ONLY: resolve an existing backing store, never
     * create one and never resize. This matters because an id hit used to call
     * resize() unconditionally, and EWebCanvas::resize resets the bitmap even
     * when the size is unchanged - which is required for the width/height
     * setters (spec: every assignment resets the bitmap) but is destructive for
     * the read-only paths that merely need the handle. texImage2D(canvas) went
     * through here to resolve its upload source and therefore WIPED the atlas it
     * was about to upload, so every SDF glyph the page had drawn was cleared
     * before a single texel was read. */
    if(w < 0 && h < 0) {
        for(size_t i = 0; i < m_jsCanvases.size(); ++i)
            if(m_jsCanvases[i] != nullptr && m_jsCanvases[i]->id() == id) return m_jsCanvases[i];
        return nullptr;
    }
    for(size_t i = 0; i < m_jsCanvases.size(); ++i) {
        if(m_jsCanvases[i] != nullptr && m_jsCanvases[i]->id() == id) {
            /* Same id, new dims: the canvas.width/height setters re-enter
             * canvas_create to resize the live backing store. */
            m_jsCanvases[i]->resize(w, h);
            return m_jsCanvases[i];
        }
    }
    EWebCanvas* cv = new EWebCanvas(&m_port, id, w, h);   /* ctor clamps to the 300x150 default */
    if(!cv->valid()) { delete cv; return nullptr; }
    m_jsCanvases.push_back(cv);
    return cv;
}

bool EWebEngine::isJsCanvas(void* h) const
{
    if(h == nullptr) return false;
    for(size_t i = 0; i < m_jsCanvases.size(); ++i)
        if((void*)m_jsCanvases[i] == h) return true;
    return false;
}

bool EWebEngine::jsWebGlActive() const
{
    for(size_t i = 0; i < m_jsCanvases.size(); ++i)
        if(m_jsCanvases[i] != nullptr && m_jsCanvases[i]->hasWebGl()) return true;
    return false;
}

void EWebEngine::freeCanvases()
{
    for(size_t i = 0; i < m_jsCanvases.size(); ++i)
        delete m_jsCanvases[i];   /* ~EWebCanvas frees the bitmap + font */
    m_jsCanvases.clear();
}

/* Paint one live <canvas> backing store into the element's box during the
 * document's own draw pass (html_tag::draw -> container draw_canvas), so
 * positioned UI overlays paint on top of the map bitmap. The backing is
 * keyed by id, or by the synthetic "@cv<element>" key getContext uses for
 * id-less canvases (amap's map canvas has no id). The blit is src-over:
 * untouched transparent backing pixels let the page background show. */
void EWebEngine::drawCanvas(litehtml::uint_ptr hdc, const litehtml::element* el,
                            const litehtml::position& pos, const litehtml::position* clip)
{
    eweb_surface_t* g = (eweb_surface_t*)hdc;
    if(g == nullptr || el == nullptr || m_jsCanvases.empty()) return;
    if(m_port.gfx.blit_fit_alpha == nullptr) return;
    if(pos.width <= 0 || pos.height <= 0) return;
    litehtml::element* e = const_cast<litehtml::element*>(el);
    const char* aid = e->get_attr("id", nullptr);
    char idbuf[48];
    std::string key;
    if(aid != nullptr && aid[0] != 0) {
        key = aid;
    } else {
        snprintf(idbuf, sizeof(idbuf), "@cv%p", (void*)e);
        key = idbuf;
    }
    EWebCanvas* cv = nullptr;
    for(size_t j = 0; j < m_jsCanvases.size(); ++j) {
        if(m_jsCanvases[j] != nullptr && m_jsCanvases[j]->id() == key) {
            cv = m_jsCanvases[j];
            break;
        }
    }
    if(cv == nullptr || cv->bitmap() == nullptr) return;
    cv->ensureSync();   /* land pending WebGL draws before compositing */
    int sw = cv->width(), sh = cv->height();
    if(sw <= 0 || sh <= 0) return;
    /* Confine the blit to the incoming draw clip (strip / ancestor overflow);
     * the source sub-rect matches the intersected dest proportionally. */
    int dx = pos.x, dy = pos.y, dw = pos.width, dh = pos.height;
    if(clip != nullptr) {
        int cx = clip->x, cy = clip->y;
        int cr = clip->x + clip->width, cb = clip->y + clip->height;
        if(dx < cx) { dw -= cx - dx; dx = cx; }
        if(dy < cy) { dh -= cy - dy; dy = cy; }
        if(dx + dw > cr) dw = cr - dx;
        if(dy + dh > cb) dh = cb - dy;
    }
    if(dw <= 0 || dh <= 0) return;
    int sx = (int)((int64_t)(dx - pos.x) * sw / pos.width);
    int sy = (int)((int64_t)(dy - pos.y) * sh / pos.height);
    int cw = (int)((int64_t)dw * sw / pos.width);
    int ch = (int)((int64_t)dh * sh / pos.height);
    if(sx >= sw || sy >= sh) return;
    if(sx + cw > sw) cw = sw - sx;
    if(sy + ch > sh) ch = sh - sy;
    if(cw <= 0 || ch <= 0) return;
    if(getenv("EWEB_CVDBG") != nullptr)
        fprintf(stderr, "[cvdbg] key=%s cv=%p %dx%d place=%d,%d %dx%d\n",
                key.c_str(), (void*)cv, sw, sh, pos.x, pos.y, pos.width, pos.height);
    m_port.gfx.blit_fit_alpha(m_port.gfx.ud, cv->bitmap(), sx, sy, cw, ch,
                              g, dx, dy, dw, dh, 255);
    if(getenv("EWEB_CVDBG") != nullptr && m_port.gfx.get_pixel != nullptr) {
        uint32_t sc = cv->getPixel(sw / 2, sh / 2);
        uint32_t dc = m_port.gfx.get_pixel(m_port.gfx.ud, g, dx + dw / 2, dy + dh / 2);
        fprintf(stderr, "[cvdbg] src=%08x dst=%08x clip=%p\n", sc, dc, (const void*)clip);
        if(clip != nullptr)
            fprintf(stderr, "[cvdbg] cliprect=%d,%d %dx%d dst=%d,%d %dx%d\n",
                    clip->x, clip->y, clip->width, clip->height, dx, dy, dw, dh);
        m_port.gfx.blit_fit_alpha(m_port.gfx.ud, cv->bitmap(), sw / 2, sh / 2, 1, 1,
                                  g, dx + dw / 2, dy + dh / 2, 1, 1, 255);
        uint32_t dc2 = m_port.gfx.get_pixel(m_port.gfx.ud, g, dx + dw / 2, dy + dh / 2);
        fprintf(stderr, "[cvdbg] dot1x1 dst=%08x\n", dc2);
    }
}

void EWebEngine::registerCanvasNatives(struct st_vm* vm)
{
    if(vm == nullptr) return;

    /* Hand the pure-C bridge (natives/js_canvas.c) the platform callbacks; it
     * registers the CanvasRenderingContext2D class plus getContext()/width/
     * height on the Element class js_dom.c already created. el_get_attr reuses
     * the DOM bridge's attribute reader verbatim.
     *
     * fill_polygon / stroke_polygon are left NULL on purpose: the bridge's
     * scanline fill / polyline stroke path via fill_rect/draw_line is the same
     * work the port would do, and not implementing them keeps the dispatch
     * surface minimal. */
    js_canvas_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    /* Lifecycle (static members: need the engine registry / container) */
    cb.canvas_create         = jsCanvasCreate;
    cb.canvas_dims           = jsCanvasCanvasDims;
    cb.el_get_attr           = jsElGetAttr;
    cb.el_set_attr           = jsElSetAttr;
    cb.bitmap_from_element   = jsCanvasBitmapFromElement;
    /* Anonymous offscreen bitmaps (raw eweb_surface_t*) */
    cb.bitmap_create         = jsCanvasBitmapCreate;
    cb.bitmap_free           = jsCanvasBitmapFree;
    cb.bitmap_dims           = jsCanvasBitmapDims;
    cb.bitmap_data           = jsCanvasBitmapData;
    /* Drawing primitives -> EWebCanvas methods (port gfx/font tables) */
    cb.fill_rect             = jsCanvasFillRect;
    cb.clear_rect            = jsCanvasClearRect;
    cb.stroke_rect           = jsCanvasStrokeRect;
    cb.draw_line             = jsCanvasDrawLine;
    cb.fill_circle           = jsCanvasFillCircle;
    cb.stroke_circle         = jsCanvasStrokeCircle;
    cb.fill_arc              = jsCanvasFillArc;
    cb.stroke_arc            = jsCanvasStrokeArc;
    cb.fill_round_rect       = jsCanvasFillRoundRect;
    cb.stroke_round_rect     = jsCanvasStrokeRoundRect;
    /* Curves: stroke via the port's strokers; flatten via the port's
     * flatteners so the bridge's fill path reuses the same de Casteljau
     * subdivision instead of duplicating it. */
    cb.stroke_quadratic      = jsCanvasStrokeQuadratic;
    cb.stroke_bezier         = jsCanvasStrokeBezier;
    cb.flatten_quadratic     = jsCanvasFlattenQuadratic;
    cb.flatten_cubic         = jsCanvasFlattenCubic;
    /* Polygon ops: left NULL (bridge handles via fill_rect/draw_line). */
    /* Pixel access */
    cb.set_pixel             = jsCanvasSetPixel;
    cb.get_pixel             = jsCanvasGetPixel;
    /* Deferred WebGL sync + bulk row push */
    cb.canvas_set_sync       = jsCanvasSetSync;
    cb.set_pixels            = jsCanvasSetPixels;
    /* Blit */
    cb.blit                  = jsCanvasBlit;
    /* Text */
    cb.set_font              = jsCanvasSetFont;
    cb.draw_text             = jsCanvasDrawText;
    cb.stroke_text           = jsCanvasStrokeText;
    cb.text_size             = jsCanvasTextSize;
    /* Clipping */
    cb.set_clip              = jsCanvasSetClip;
    cb.clear_clip            = jsCanvasClearClip;

    if(!js_register_canvas_natives(vm, this, &cb)) {
        EWEB_LOG("[ewebview] js: canvas native registration failed\n");
    }
}

} /* namespace eweb */
