/* EWebCanvas.cc - Canvas 2D backing store + drawing primitives.
 *
 * Every method maps 1:1 onto an eweb_port_t gfx/font callback (see
 * EWebCanvas.h for the full mapping). The pure-C bridge in the mario natives
 * (js_canvas.c) owns all the CanvasRenderingContext2D state and geometry; by
 * the time it calls us the coordinates are device-space and the op is a
 * single finished primitive, so we never re-implement tessellation, scanline
 * fill or blending here. */

#include "EWebCanvas.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

namespace eweb {

/* EWEB_CVRSZ / EWEB_CVPX (temp): the SDF atlas is a 4096x4096 canvas that the
 * page fills with 565 putImageData calls and then uploads as a GL texture, but
 * both the page-side readback and the upload see an all-zero bitmap. An in-page
 * self-test proved the Canvas 2D round-trip is correct at every size up to
 * 4096x4096 and that putImageData correctly ignores clip, so the remaining
 * suspects are the two places that can WIPE a populated bitmap: a width/height
 * assignment (resize resets the bitmap even at an unchanged size, per spec) and
 * clearRect. Neither is observable from JS - Object.getOwnPropertyDescriptor on
 * a canvas element throws under mario, which is why the probe lives here.
 * EWEB_CVPX counts the writes/reads that actually reach the backing store of a
 * >=2048-wide canvas, so "the page wrote 565 glyphs" and "the engine stored
 * them" can be told apart instead of inferred from the atlas looking empty. */
static long long cv_now()
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);   /* same base as Date.now(), so JS-side
                                           * timestamps line up with these */
    return (long long)ts.tv_sec * 1000 + (long long)(ts.tv_nsec / 1000000);
}
struct cvst_t {
    char id[48];
    int w, h;
    unsigned long long nw, nr;   /* writes / reads that reached the backing store */
    int wx0, wy0, wx1, wy1;      /* first and last written coordinate */
    long long t0, t1;            /* first / last write, CLOCK_REALTIME ms */
};
static cvst_t cvst[24];
static int cvst_n = 0;
static cvst_t* cvst_get(const std::string& id, int w, int h)
{
    for(int i = 0; i < cvst_n; ++i)
        if(id == cvst[i].id) { cvst[i].w = w; cvst[i].h = h; return &cvst[i]; }
    if(cvst_n >= 24) return &cvst[23];
    cvst_t* e = &cvst[cvst_n++];
    snprintf(e->id, sizeof(e->id), "%s", id.c_str());
    e->w = w; e->h = h; e->nw = 0; e->nr = 0;
    e->wx0 = e->wy0 = e->wx1 = e->wy1 = -1; e->t0 = e->t1 = 0;
    return e;
}
static void cvst_dump()
{
    for(int i = 0; i < cvst_n; ++i)
        fprintf(stderr, "[cvst] #%d id=%s %dx%d nw=%llu nr=%llu w0=(%d,%d) w1=(%d,%d) t0=%lld t1=%lld\n",
                i, cvst[i].id, cvst[i].w, cvst[i].h, cvst[i].nw, cvst[i].nr,
                cvst[i].wx0, cvst[i].wy0, cvst[i].wx1, cvst[i].wy1,
                cvst[i].t0, cvst[i].t1);
}
static bool cvrsz_on()
{
    static int v = -1;
    if(v < 0) v = (getenv("EWEB_CVRSZ") != nullptr) ? 1 : 0;
    return v == 1;
}
static bool cvpx_on()
{
    static int v = -1;
    if(v < 0) {
        v = (getenv("EWEB_CVPX") != nullptr) ? 1 : 0;
        if(v == 1) atexit(cvst_dump);
    }
    return v == 1;
}

/* ==================================================================
 * Lifecycle
 * ================================================================== */

EWebCanvas::EWebCanvas(const eweb_port_t* port, const std::string& id, int w, int h)
    : m_port(port), m_id(id), m_bmp(nullptr), m_font(nullptr), m_w(w), m_h(h)
{
    if(m_w <= 0) m_w = 300;   /* HTML canvas default */
    if(m_h <= 0) m_h = 150;
    if(m_port->gfx.surface_new == nullptr)
        return;
    m_bmp = m_port->gfx.surface_new(m_port->gfx.ud, m_w, m_h);
    if(m_bmp != nullptr && m_port->gfx.surface_clear)
        m_port->gfx.surface_clear(m_port->gfx.ud, m_bmp, 0x00000000u);   /* transparent: canvas starts empty per HTML */
    if(cvrsz_on())
        fprintf(stderr, "[cvrsz] t=%lld new id=%s %dx%d bmp=%p\n",
                cv_now(), m_id.c_str(), m_w, m_h, (void*)m_bmp);
}

void EWebCanvas::resize(int w, int h)
{
    if(w <= 0) w = 300;   /* HTML canvas default */
    if(h <= 0) h = 150;
    if(m_port->gfx.surface_new == nullptr) return;
    if(cvrsz_on())
        fprintf(stderr, "[cvrsz] t=%lld resize id=%s %dx%d cur=%dx%d same=%d bmp=%p\n",
                cv_now(), m_id.c_str(), w, h, m_w, m_h, (w == m_w && h == m_h) ? 1 : 0, (void*)m_bmp);
    if(w == m_w && h == m_h) {
        /* The spec resets the bitmap on EVERY width/height assignment, not only
         * when the size changes. Returning early here left the previous ink in
         * place, so code that reuses one canvas per glyph and relies on the
         * reset to drop the previous glyph (tiny-sdf, which reads each glyph
         * back with getImageData) read back every glyph drawn so far.
         * Only the bitmap is reset: the 2D context state (font, transform,
         * styles, clip) is deliberately left alone, because resetting it here
         * would silently discard a font the caller set before the resize. */
        if(m_bmp != nullptr && m_port->gfx.surface_clear)
            m_port->gfx.surface_clear(m_port->gfx.ud, m_bmp, 0x00000000u);
        return;
    }
    eweb_surface_t* nb = m_port->gfx.surface_new(m_port->gfx.ud, w, h);
    if(nb == nullptr) {
        if(cvrsz_on()) fprintf(stderr, "[cvrsz] resize FAIL id=%s %dx%d\n", m_id.c_str(), w, h);
        return;
    }
    if(m_port->gfx.surface_clear)
        m_port->gfx.surface_clear(m_port->gfx.ud, nb, 0x00000000u);
    if(m_bmp != nullptr && m_port->gfx.surface_free)
        m_port->gfx.surface_free(m_port->gfx.ud, m_bmp);
    m_bmp = nb;
    m_w = w;
    m_h = h;
}

EWebCanvas::~EWebCanvas()
{
    if(m_bmp != nullptr && m_port->gfx.surface_free)
        m_port->gfx.surface_free(m_port->gfx.ud, m_bmp);
    for(size_t i = 0; i < m_fontCache.size(); ++i) {
        if(m_fontCache[i].f != nullptr && m_port->font.destroy)
            m_port->font.destroy(m_port->font.ud, m_fontCache[i].f);
    }
    m_fontCache.clear();
    m_font = nullptr;
}

eweb_font_t* EWebCanvas::ensureFont()
{
    if(m_font == nullptr)
        m_font = findOrCreateFont("sans-serif", 400, 0);
    return m_font;
}

eweb_font_t* EWebCanvas::findOrCreateFont(const char* family, int weight, int italic)
{
    if(family == nullptr) family = "sans-serif";
    /* Build cache key: "family|weight|italic" */
    char keybuf[256];
    snprintf(keybuf, sizeof(keybuf), "%s|%d|%d", family, weight, italic);
    std::string key(keybuf);
    for(size_t i = 0; i < m_fontCache.size(); ++i) {
        if(m_fontCache[i].key == key)
            return m_fontCache[i].f;
    }
    /* Create via the port: prefer create_styled when available */
    eweb_font_t* f = nullptr;
    if(m_port->font.create_styled)
        f = m_port->font.create_styled(m_port->font.ud, family, weight, italic);
    if(f == nullptr && m_port->font.create)
        f = m_port->font.create(m_port->font.ud, family);
    FontEntry e; e.key = key; e.f = f;
    m_fontCache.push_back(e);
    return f;
}

void EWebCanvas::setFont(const char* family, int weight, int italic)
{
    eweb_font_t* f = findOrCreateFont(family, weight, italic);
    if(f != nullptr) m_font = f;
}

/* ==================================================================
 * Rects / lines
 * ================================================================== */

void EWebCanvas::fillRect(int x, int y, int w, int h, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.fill_rect == nullptr) return;
    m_port->gfx.fill_rect(m_port->gfx.ud, m_bmp, x, y, w, h, color);
}

void EWebCanvas::clearRect(int x, int y, int w, int h)
{
    if(m_bmp == nullptr || w <= 0 || h <= 0) return;
    if(cvrsz_on())
        fprintf(stderr, "[cvrsz] t=%lld clear id=%s x=%d y=%d %dx%d\n",
                cv_now(), m_id.c_str(), x, y, w, h);
    if(m_port->gfx.clear_rect != nullptr) {
        m_port->gfx.clear_rect(m_port->gfx.ud, m_bmp, x, y, w, h);
        return;
    }
    /* No erase primitive on this port: set_pixel writes the word verbatim (see
     * ek_set_pixel), so a zero word is a real erase - just without clip
     * support, which fill_rect would have honoured. */
    for(int yy = y; yy < y + h; ++yy)
        for(int xx = x; xx < x + w; ++xx) setPixel(xx, yy, 0x00000000u);
}

/* gfx.rect draws a 1px outline only, so compose the lw-wide border from 4
 * wline edges, centered on the rect edge. */
void EWebCanvas::strokeRect(int x, int y, int w, int h, int lw, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.wline == nullptr) return;
    if(lw < 1) lw = 1;
    int half = lw / 2;
    int x0 = x - half, y0 = y - half;
    int x1 = x + w - 1 + (lw - half), y1 = y + h - 1 + (lw - half);
    m_port->gfx.wline(m_port->gfx.ud, m_bmp, x0, y0, x1, y0, lw, color);   /* top */
    m_port->gfx.wline(m_port->gfx.ud, m_bmp, x0, y1, x1, y1, lw, color);   /* bottom */
    m_port->gfx.wline(m_port->gfx.ud, m_bmp, x0, y0, x0, y1, lw, color);   /* left */
    m_port->gfx.wline(m_port->gfx.ud, m_bmp, x1, y0, x1, y1, lw, color);   /* right */
}

void EWebCanvas::drawLine(int x0, int y0, int x1, int y1, int w, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.wline == nullptr) return;
    m_port->gfx.wline(m_port->gfx.ud, m_bmp, x0, y0, x1, y1, w, color);
}

/* ==================================================================
 * Circles / arcs
 * ================================================================== */

void EWebCanvas::fillCircle(int cx, int cy, int r, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.fill_circle == nullptr) return;
    m_port->gfx.fill_circle(m_port->gfx.ud, m_bmp, cx, cy, r, color);
}

void EWebCanvas::strokeCircle(int cx, int cy, int r, int lw, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.circle == nullptr) return;
    if(lw < 1) lw = 1;
    m_port->gfx.circle(m_port->gfx.ud, m_bmp, cx, cy, r, lw, color);
}

/* Canvas arc angles are clockwise from +x in radians, the same convention the
 * gfx arc hooks use. */
void EWebCanvas::fillArc(int cx, int cy, int r, float a0, float a1, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.fill_arc == nullptr) return;
    m_port->gfx.fill_arc(m_port->gfx.ud, m_bmp, cx, cy, r, a0, a1, color);
}

void EWebCanvas::strokeArc(int cx, int cy, int r, int lw, float a0, float a1, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.arc == nullptr) return;
    if(lw < 1) lw = 1;
    m_port->gfx.arc(m_port->gfx.ud, m_bmp, cx, cy, r, lw, a0, a1, color);
}

/* ==================================================================
 * Round rects
 * ================================================================== */

void EWebCanvas::fillRoundRect(int x, int y, int w, int h, int r, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.fill_round == nullptr) return;
    m_port->gfx.fill_round(m_port->gfx.ud, m_bmp, x, y, w, h, r, color);
}

void EWebCanvas::strokeRoundRect(int x, int y, int w, int h, int r, int lw, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.round == nullptr) return;
    if(lw < 1) lw = 1;
    m_port->gfx.round(m_port->gfx.ud, m_bmp, x, y, w, h, r, lw, color);
}

/* ==================================================================
 * Bezier curves
 * The port flattens (adaptive de Casteljau) and strokes, so clipping + alpha
 * match the straight-line primitives. We hand it device-space control points
 * and never re-implement the subdivision. */

void EWebCanvas::strokeQuadratic(int x0, int y0, int cx, int cy, int x1, int y1,
                                 int lw, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.stroke_quadratic == nullptr) return;
    if(lw < 1) lw = 1;
    m_port->gfx.stroke_quadratic(m_port->gfx.ud, m_bmp, x0, y0, cx, cy, x1, y1, lw, color);
}

void EWebCanvas::strokeBezier(int x0, int y0, int cx1, int cy1, int cx2, int cy2,
                              int x1, int y1, int lw, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.stroke_bezier == nullptr) return;
    if(lw < 1) lw = 1;
    m_port->gfx.stroke_bezier(m_port->gfx.ud, m_bmp, x0, y0, cx1, cy1, cx2, cy2, x1, y1, lw, color);
}

/* ==================================================================
 * Pixels / blit
 * set_pixel alpha-blends; the bridge uses setPixel for gradient spans whose
 * alpha it has already resolved, so blending over the existing bitmap is the
 * right match. */

void EWebCanvas::setPixel(int x, int y, uint32_t color)
{
    if(m_bmp == nullptr || m_port->gfx.set_pixel == nullptr) return;
    if(cvpx_on()) {
        cvst_t* e = cvst_get(m_id, m_w, m_h);
        e->nw++;
        if(e->nw == 1) { e->wx0 = x; e->wy0 = y; e->t0 = cv_now(); }
        e->wx1 = x; e->wy1 = y; e->t1 = cv_now();
    }
    m_port->gfx.set_pixel(m_port->gfx.ud, m_bmp, x, y, color);
}

uint32_t EWebCanvas::getPixel(int x, int y) const
{
    ensureSync();   /* pending WebGL draws must land before any readback */
    if(m_bmp == nullptr || m_port->gfx.get_pixel == nullptr) return 0;
    if(cvpx_on()) { cvst_t* e = cvst_get(m_id, m_w, m_h); e->nr++; }
    return m_port->gfx.get_pixel(m_port->gfx.ud, m_bmp, x, y);
}

/* Bulk row push for the software WebGL flush: one call per framebuffer row
 * instead of one indirect call per pixel. Writes straight into the backing
 * store with the SAME logical->device mapping as gfx.set_pixel: a dpr-scaled
 * backing gets each logical pixel's whole dpr x dpr device block filled, so
 * the box-average composite cannot dilute the alpha (see ek_set_pixel). */
void EWebCanvas::setPixels(int x, int y, int w, const uint32_t* argb)
{
    if(m_bmp == nullptr || argb == nullptr || w <= 0) return;
    int dw = 0, dh = 0;
    uint32_t* px = (m_port->gfx.surface_pixels != nullptr)
        ? m_port->gfx.surface_pixels(m_port->gfx.ud, m_bmp, &dw, &dh)
        : nullptr;
    if(px == nullptr || dw <= 0 || dh <= 0 || m_w <= 0 || dw % m_w != 0) {
        /* No direct buffer (or non-integral scale): fall back to set_pixel. */
        if(m_port->gfx.set_pixel != nullptr)
            for(int i = 0; i < w; ++i)
                m_port->gfx.set_pixel(m_port->gfx.ud, m_bmp, x + i, y, argb[i]);
        return;
    }
    int d = dw / m_w; if(d < 1) d = 1;
    int dy = y * d;
    if(dy < 0 || dy >= dh) return;
    int bh = d; if(dy + bh > dh) bh = dh - dy;
    for(int i = 0; i < w; ++i) {
        int bx = (x + i) * d;
        if(bx < 0 || bx >= dw) continue;
        int bw = d; if(bx + bw > dw) bw = dw - bx;
        uint32_t c = argb[i];
        for(int by = 0; by < bh; ++by) {
            uint32_t* row = px + (size_t)(dy + by) * (size_t)dw + bx;
            for(int k = 0; k < bw; ++k) row[k] = c;
        }
    }
}

/* drawImage / patterns. `src` is always an eweb_surface_t* - an anonymous
 * bitmap, a decoded <img>, or another EWebCanvas's bitmap - that the bridge
 * resolved before calling. blit_fit_alpha does the scaled blit with a global
 * alpha multiplier and respects our clip. */
void EWebCanvas::blit(eweb_surface_t* src, int sx, int sy, int sw, int sh,
                      int dx, int dy, int dw, int dh, uint8_t alpha)
{
    if(m_bmp == nullptr || src == nullptr || m_port->gfx.blit_fit_alpha == nullptr) return;
    if(sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    m_port->gfx.blit_fit_alpha(m_port->gfx.ud, src, sx, sy, sw, sh, m_bmp, dx, dy, dw, dh, alpha);
}

/* ==================================================================
 * Text
 * ================================================================== */

void EWebCanvas::drawText(int x, int y, const char* text, float size, uint32_t color)
{
    if(m_bmp == nullptr || text == nullptr || m_port->font.draw_text == nullptr) return;
    eweb_font_t* f = ensureFont();
    if(f == nullptr) return;
    uint32_t sz = (uint32_t)(size + 0.5f); if(sz < 1) sz = 1;
    m_port->font.draw_text(m_port->font.ud, m_bmp, x, y, text, f, (int)sz, color);
}

/* The font table has no glyph-outline stroke, so approximate with 4 offset
 * draws at +/-lw/2 plus the center (the same trick litehtml uses for
 * text-shadow). Correct-looking for the 1-3px lineWidths canvas text uses. */
void EWebCanvas::strokeText(int x, int y, const char* text, float size, int lw, uint32_t color)
{
    if(m_bmp == nullptr || text == nullptr || m_port->font.draw_text == nullptr) return;
    eweb_font_t* f = ensureFont();
    if(f == nullptr) return;
    uint32_t sz = (uint32_t)(size + 0.5f); if(sz < 1) sz = 1;
    if(lw < 1) lw = 1;
    int d = (lw + 1) / 2;
    m_port->font.draw_text(m_port->font.ud, m_bmp, x - d, y, text, f, (int)sz, color);
    m_port->font.draw_text(m_port->font.ud, m_bmp, x + d, y, text, f, (int)sz, color);
    m_port->font.draw_text(m_port->font.ud, m_bmp, x, y - d, text, f, (int)sz, color);
    m_port->font.draw_text(m_port->font.ud, m_bmp, x, y + d, text, f, (int)sz, color);
    m_port->font.draw_text(m_port->font.ud, m_bmp, x, y, text, f, (int)sz, color);
}

void EWebCanvas::textSize(const char* text, float size, int* w, int* h)
{
    if(w != nullptr) *w = 0;
    if(h != nullptr) *h = 0;
    if(text == nullptr || m_port->font.text_size == nullptr) return;
    eweb_font_t* f = ensureFont();
    if(f == nullptr) return;
    uint32_t sz = (uint32_t)(size + 0.5f); if(sz < 1) sz = 1;
    m_port->font.text_size(m_port->font.ud, f, (int)sz, text, w, h);
}

/* ==================================================================
 * Clip
 * surface_set_clip persists on the surface until surface_unset_clip; the
 * bridge tracks its own device-space clip rect and calls these on
 * save/restore, so we just forward. */

void EWebCanvas::setClip(int x, int y, int w, int h)
{
    if(m_bmp == nullptr || m_port->gfx.surface_set_clip == nullptr) return;
    m_port->gfx.surface_set_clip(m_port->gfx.ud, m_bmp, x, y, w, h);
}

void EWebCanvas::clearClip()
{
    if(m_bmp == nullptr || m_port->gfx.surface_unset_clip == nullptr) return;
    m_port->gfx.surface_unset_clip(m_port->gfx.ud, m_bmp);
}

}
