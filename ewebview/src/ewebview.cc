/* ewebview.cc - the public C API and the engine core of the ewebview library.
 *
 * This translation unit owns:
 *   - the extern "C" API from <ewebview.h> (create/destroy/load/tick/...),
 *   - the engine thread and its command/event queues,
 *   - the download worker pool (0..kTaskPoolMax on-demand threads),
 *   - the page build state machine (BUILD_*),
 *   - the viewport frame pool and rasterization.
 *
 * The mario JS VM lifecycle and the DOM/event/web bridges live in EWebJs.cc,
 * the Canvas 2D glue in EWebCanvasGlue.cc, and the litehtml
 * document_container in EWebContainer.cc. Nothing here names EwokOS:
 * platform access goes through the eweb_port_t tables copied into the engine
 * at create time (see <ewebview_port.h>).
 *
 * Threading model (mirrors the original WidgetWebview):
 *   - the ENGINE thread exclusively owns the documents, the containers, the
 *     litehtml contexts, the mario VM and every surface it draws into;
 *   - the UI thread only signals (postCommand), drains events (tick) and
 *     returns adopted frames (releaseFrame);
 *   - the download workers touch only the mutex-guarded task/result queues.
 */

#include <ewebview.h>

#include "EWebInternal.h"
#include "EWebLog.h"
#include "eweb_el_input.h"

#include <pthread.h>
#include <sys/time.h>   /* gettimeofday: CLOCK_REALTIME abstime for the engine park */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strncasecmp: javascript: scheme test in queueNavigation */
#include <errno.h>      /* errno: fopen failure diagnostics in loadHtmlContent */

namespace eweb {

/* ------------------------------------------------------------------ */
/* <script> extraction (ported 1:1 from WidgetWebview.cc)              */
/* ------------------------------------------------------------------ */

/* Scan `html` for <script> blocks. The returned string is the page with every
 * <script>...</script> removed (litehtml has no JS engine, and el_script would
 * otherwise render nothing but keep the raw text as a child). Inline script
 * bodies are appended to `scripts` in document order so the caller can feed
 * them to the mario VM after the DOM is built.
 *
 * Only inline scripts are collected: a `<script src="...">` is dropped for now
 * (external fetch/execute is a follow-up). `type` attributes other than
 * text/javascript (e.g. application/json, module) are skipped so their text is
 * not run as code. Matching is case-insensitive on the tag delimiters.
 *
 * `has_inline_handlers`, when non-NULL, is set to whether the page carries an
 * inline event-handler attribute; the caller uses it to decide whether a JS VM
 * is needed at all (see runPageScripts). */
static bool html_has_inline_handlers(const std::string& lower);

/* Read an attribute's value out of a <script> open tag. `lower_tag` is the
 * lower-cased tag (case-insensitive name match), `orig_tag` the same span in
 * original case (URLs are case-sensitive); both start at the same offset, so an
 * offset found in one indexes the other. Matches only a whole attribute name -
 * preceded by start/whitespace and followed by optional space then '=' - so
 * data-src= / srcset= never false-match. Returns "" when absent or empty. */
/* HTML-decode an attribute value (&quot; &apos; &#39; &lt; &gt; &nbsp; &amp;
 * and numeric &#NN;/&#xNN;). Attribute values are entity-encoded in HTML; using
 * them raw as URLs mangles requests: src="a?x=1&amp;y=2" must fetch a real '&',
 * and CodePen fullpage emits src values wrapped in &quot; entities which then
 * resolve as relative paths against the page URL (404). Non-ASCII codepoints
 * are left encoded (URLs here stay byte-oriented). */
static std::string html_decode_attr(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for(size_t i = 0; i < in.size(); ) {
        if(in[i] != '&') { out += in[i++]; continue; }
        size_t semi = in.find(';', i);
        if(semi == std::string::npos || semi - i > 10) { out += in[i++]; continue; }
        std::string ent = in.substr(i + 1, semi - i - 1);
        char c = 0;
        if(ent == "quot") c = '"';
        else if(ent == "apos" || ent == "#39") c = '\'';
        else if(ent == "lt") c = '<';
        else if(ent == "gt") c = '>';
        else if(ent == "nbsp") c = ' ';
        else if(ent == "amp") c = '&';
        else if(ent.size() > 1 && ent[0] == '#') {
            bool hex = (ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X'));
            int cp = 0;
            bool bad = false;
            for(size_t k = hex ? 2 : 1; k < ent.size(); ++k) {
                int d;
                char ch = ent[k];
                if(ch >= '0' && ch <= '9') d = ch - '0';
                else if(hex && ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
                else if(hex && ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
                else { bad = true; break; }
                cp = cp * (hex ? 16 : 10) + d;
                if(cp > 127) { bad = true; break; }
            }
            if(!bad && cp > 0) c = (char)cp;
        }
        if(c == 0) { out += in[i++]; continue; }
        out += c;
        i = semi + 1;
    }
    /* A decoded value still wrapped in one quote pair (the &quot;-escaped form)
     * is not a URL: drop the quotes so the asset resolves absolutely. */
    if(out.size() >= 2 &&
       ((out.front() == '"' && out.back() == '"') || (out.front() == '\'' && out.back() == '\'')))
        out = out.substr(1, out.size() - 2);
    return out;
}

static std::string script_attr_value(const std::string& lower_tag,
                                     const std::string& orig_tag, const char* name)
{
    size_t nlen = strlen(name);
    size_t pos = 0;
    while(pos < lower_tag.size()) {
        size_t f = lower_tag.find(name, pos);
        if(f == std::string::npos) break;
        bool left_ok = (f == 0) || ::isspace((unsigned char)lower_tag[f - 1]) || lower_tag[f - 1] == '<';
        size_t after = f + nlen;
        while(after < lower_tag.size() && ::isspace((unsigned char)lower_tag[after])) after++;
        if(left_ok && after < lower_tag.size() && lower_tag[after] == '=') {
            size_t v = after + 1;
            while(v < orig_tag.size() && ::isspace((unsigned char)orig_tag[v])) v++;
            std::string val;
            if(v < orig_tag.size() && (orig_tag[v] == '"' || orig_tag[v] == '\'')) {
                char q = orig_tag[v++];
                while(v < orig_tag.size() && orig_tag[v] != q) val += orig_tag[v++];
            } else {
                while(v < orig_tag.size() && !::isspace((unsigned char)orig_tag[v]) && orig_tag[v] != '>') val += orig_tag[v++];
            }
            return html_decode_attr(val);
        }
        pos = f + 1;
    }
    return std::string();
}

/* ------------------------------------------------------------------ */
/* <noscript> unwrap  +  <picture>/<source srcSet> → <img src> lowering */
/* ------------------------------------------------------------------ */

/* Extract the first URL from a srcSet value string.
 * srcSet format: "url1.jpg, url2.jpg 2x, url3.jpg 3x"
 * Returns the first URL (before any whitespace descriptor). If the URL is
 * just "#" (Next.js placeholder), returns empty. */
static std::string first_srcset_url(const std::string& srcset)
{
    size_t start = 0;
    while(start < srcset.size() && ::isspace((unsigned char)srcset[start])) start++;
    size_t end = start;
    while(end < srcset.size() && srcset[end] != ',' && !::isspace((unsigned char)srcset[end])) end++;
    std::string url = srcset.substr(start, end - start);
    if(url == "#" || url.empty()) return std::string();
    return url;
}

/* Read an attribute value from an open tag (original case). The tag string
 * starts at '<' and ends at or past '>'. `lower_tag` must be the same span,
 * lower-cased. This is similar to script_attr_value but operates on any tag. */
static std::string tag_attr_value(const std::string& lower_tag,
                                  const std::string& orig_tag, const char* name)
{
    size_t nlen = strlen(name);
    size_t pos = 0;
    while(pos < lower_tag.size()) {
        size_t f = lower_tag.find(name, pos);
        if(f == std::string::npos) break;
        bool left_ok = (f == 0) || ::isspace((unsigned char)lower_tag[f - 1]) || lower_tag[f - 1] == '<';
        size_t after = f + nlen;
        while(after < lower_tag.size() && ::isspace((unsigned char)lower_tag[after])) after++;
        if(left_ok && after < lower_tag.size() && lower_tag[after] == '=') {
            size_t v = after + 1;
            while(v < orig_tag.size() && ::isspace((unsigned char)orig_tag[v])) v++;
            std::string val;
            if(v < orig_tag.size() && (orig_tag[v] == '"' || orig_tag[v] == '\'')) {
                char q = orig_tag[v++];
                while(v < orig_tag.size() && orig_tag[v] != q) val += orig_tag[v++];
            } else {
                while(v < orig_tag.size() && !::isspace((unsigned char)orig_tag[v]) && orig_tag[v] != '>') val += orig_tag[v++];
            }
            return val;
        }
        pos = f + 1;
    }
    return std::string();
}

/* End of the well-formed element whose open tag starts at `tag_start`
 * (index just past '>' is returned). Depth-counts every non-void open/close
 * tag pair; self-closing and void tags (img/br/source/...) are neutral. Used
 * by the Apple SSR fallbacks below to relocate whole subtrees (grid-area /
 * flex-order reordering that litehtml cannot express yet). */
static size_t element_span_end(const std::string& s, size_t tag_start)
{
    static const char* void_tags[] = { "img", "br", "source", "input", "meta",
                                       "link", "hr", "path", "circle", "rect",
                                       "ellipse", "use", "stop", "col", "wbr" };
    size_t p = s.find('>', tag_start);
    if(p == std::string::npos) return std::string::npos;
    if(p > 0 && s[p - 1] == '/') return p + 1;
    int depth = 1;
    size_t q = p + 1;
    while(q < s.size() && depth > 0) {
        size_t lt = s.find('<', q);
        if(lt == std::string::npos) return std::string::npos;
        /* HTML comments (Next.js SSR suspence markers <!--$--> / <!--/$-->)
         * are not elements: skip them whole or the depth count drifts. */
        if(s.compare(lt, 4, "<!--") == 0) {
            size_t ce = s.find("-->", lt + 4);
            if(ce == std::string::npos) return std::string::npos;
            q = ce + 3;
            continue;
        }
        size_t gt = s.find('>', lt);
        if(gt == std::string::npos) return std::string::npos;
        if(s[lt + 1] == '/') { depth--; q = gt + 1; continue; }
        if(s[lt + 1] == '!') { q = gt + 1; continue; }   /* doctype etc. */
        /* tag name */
        size_t ne = lt + 1;
        while(ne < gt && (::isalnum((unsigned char)s[ne]) || s[ne] == '-' || s[ne] == ':'))
            ne++;
        size_t nlen = ne - (lt + 1);
        bool self_close = (gt > lt + 1 && s[gt - 1] == '/');
        /* raw-text elements: their body is opaque (flight payloads carry
         * serialized HTML fragments whose tags must not be depth-counted). */
        if(!self_close && nlen == 6 && s.compare(lt + 1, 6, "script") == 0) {
            size_t ce = s.find("</script", gt);
            if(ce == std::string::npos) return std::string::npos;
            size_t ce_gt = s.find('>', ce);
            q = (ce_gt == std::string::npos) ? s.size() : ce_gt + 1;
            continue;
        }
        if(!self_close && nlen == 5 && s.compare(lt + 1, 5, "style") == 0) {
            size_t ce = s.find("</style", gt);
            if(ce == std::string::npos) return std::string::npos;
            size_t ce_gt = s.find('>', ce);
            q = (ce_gt == std::string::npos) ? s.size() : ce_gt + 1;
            continue;
        }
        bool is_void = false;
        for(const char* v : void_tags) {
            if(nlen == strlen(v) && s.compare(lt + 1, nlen, v) == 0) { is_void = true; break; }
        }
        if(!self_close && !is_void) depth++;
        q = gt + 1;
    }
    return q;
}

/* Preprocess the raw HTML before script extraction:
 *
 * 1. **<noscript> unwrap**: modern SSR pages (Next.js, Apple) ship real image
 *    URLs inside <noscript> for the no-JS fallback while the JS-side <picture>
 *    uses placeholder srcSet="#, # 2x". Since the VM cannot always complete
 *    async hydration, unwrapping <noscript> into the main DOM exposes those
 *    images. Only noscript blocks that actually carry an image fallback
 *    (<img>/<picture>/<source>) are unwrapped; every other block (plain-text
 *    "enable JavaScript" banners a la pinterest.com) is dropped whole, because
 *    a scripting-enabled browser never renders noscript content at all.
 *
 * 2. **<picture>/<source srcSet> lowering**: litehtml has no <picture> or srcSet
 *    support. For every <picture> element this pass finds the best <source>
 *    (prefer the one without a media attribute, else the last), extracts the
 *    first URL from its srcSet, and emits a plain <img> with src/width/height.
 *    Pictures whose sources are all placeholder ("#") are dropped entirely so
 *    only the no-JS fallback pictures (with real URLs) remain. The <picture>
 *    open/close tags themselves are KEPT (as a generic inline container) so the
 *    page's own "picture img{...}" / ".picture-class>img{object-fit..}" rules
 *    still reach the lowered <img>; apple.com bottom-anchors card art that way.
 *
 * 3. **Image-hiding CSS class strip**: the SSR HTML marks figures with classes
 *    like `responsive-picture--removed` / `responsive-picture--no-load` to hide
 *    them until JavaScript activates them. Since hydration may not complete, we
 *    strip those class tokens from the class attribute so the images are visible
 *    immediately. */
static std::string preprocess_noscript_picture(const std::string& html)
{
    if(html.empty()) return html;

    /* --- Pass 1: unwrap <noscript> ------------------------------------ */
    std::string stage1;
    stage1.reserve(html.size());
    {
        std::string lower = html;
        for(char& ch : lower) ch = (char)::tolower((unsigned char)ch);
        size_t pos = 0;
        while(pos < html.size()) {
            size_t open = lower.find("<noscript", pos);
            if(open == std::string::npos) {
                stage1.append(html, pos, html.size() - pos);
                break;
            }
            stage1.append(html, pos, open - pos);
            size_t tag_end = lower.find('>', open);
            if(tag_end == std::string::npos) { stage1.append(html, open, html.size() - open); break; }
            size_t close = lower.find("</noscript>", tag_end);
            if(close == std::string::npos) {
                stage1.append(html, tag_end + 1, html.size() - (tag_end + 1));
                break;
            }
            /* Unwrap only image-carrying fallbacks; drop text-only banners. */
            std::string inner_low = lower.substr(tag_end + 1, close - (tag_end + 1));
            if(inner_low.find("<img") != std::string::npos ||
               inner_low.find("<picture") != std::string::npos ||
               inner_low.find("<source") != std::string::npos) {
                stage1.append(html, tag_end + 1, close - (tag_end + 1));
            }
            pos = close + 11;
        }
    }

    /* --- Pass 2: drop all-placeholder <picture> blocks ---------------- */
    /* litehtml renders <picture>/<source srcSet> NATIVELY at paint time
     * (el_image::resolve_effective_src re-reads the <source> children and
     * picks the media-matching srcSet candidate). The SSR markup is therefore
     * kept VERBATIM. This pass used to lower each <picture> to a plain
     * <img src=resolved>, deleting the <source> children from the DOM; React's
     * hydration then walked a <picture> whose first child was <img> while its
     * virtual DOM expected <source> - a node-type mismatch that throws #418 and
     * forces a whole-root client re-render (#423). Only a picture whose sources
     * are ALL placeholders ("#") AND whose <img> carries no usable src is
     * discarded, so the <noscript> fallback unwrapped beside it (Pass 1) stays
     * the sole image. */
    std::string stage2;
    stage2.reserve(stage1.size());
    {
        std::string lower = stage1;
        for(char& ch : lower) ch = (char)::tolower((unsigned char)ch);
        size_t pos = 0;
        while(pos < stage1.size()) {
            size_t pic_open = lower.find("<picture", pos);
            if(pic_open == std::string::npos) {
                stage2.append(stage1, pos, stage1.size() - pos);
                break;
            }
            stage2.append(stage1, pos, pic_open - pos);
            size_t pic_close = lower.find("</picture>", pic_open);
            if(pic_close == std::string::npos) {
                stage2.append(stage1, pic_open, stage1.size() - pic_open);
                break;
            }
            size_t pic_end = pic_close + 10;
            std::string pic_orig = stage1.substr(pic_open, pic_end - pic_open);
            std::string pic_low  = lower.substr(pic_open, pic_end - pic_open);

            /* Does any <source> carry a real (non-placeholder) srcSet URL? */
            bool has_real_source = false;
            {
                size_t sp = 0;
                while(sp < pic_low.size()) {
                    size_t src_open = pic_low.find("<source", sp);
                    if(src_open == std::string::npos) break;
                    size_t src_end = pic_low.find('>', src_open);
                    if(src_end == std::string::npos) break;
                    std::string stag_low  = pic_low.substr(src_open, src_end - src_open + 1);
                    std::string stag_orig = pic_orig.substr(src_open, src_end - src_open + 1);
                    std::string url = first_srcset_url(tag_attr_value(stag_low, stag_orig, "srcset"));
                    if(!url.empty() && url != "#") { has_real_source = true; break; }
                    sp = src_end + 1;
                }
            }
            /* Does the wrapped <img> carry a usable src of its own? */
            bool img_has_src = false;
            {
                size_t img_pos = pic_low.find("<img");
                if(img_pos != std::string::npos) {
                    size_t img_gt = pic_low.find('>', img_pos);
                    if(img_gt != std::string::npos) {
                        std::string img_low  = pic_low.substr(img_pos, img_gt - img_pos + 1);
                        std::string img_orig = pic_orig.substr(img_pos, img_gt - img_pos + 1);
                        std::string src = tag_attr_value(img_low, img_orig, "src");
                        if(!src.empty() && src != "#") img_has_src = true;
                    }
                }
            }
            if(!has_real_source && !img_has_src) {
                /* All-placeholder picture with no usable <img src>: drop it so
                 * the unwrapped <noscript> fallback remains the only image. */
                pos = pic_end;
                continue;
            }
            /* Otherwise keep the SSR <picture> block byte-for-byte: <source>
             * children survive for hydration, el_image resolves the src. */
            stage2 += pic_orig;
            pos = pic_end;
        }
    }

    /* --- Pass 3: strip element-hiding CSS class tokens --------------- */
    /* SSR frameworks (Next.js, Apple Artisan) add class tokens that hide
     * elements via display:none or opacity:0 until JavaScript activates
     * them.  Since hydration may not complete, strip those tokens so the
     * SSR content is visible immediately.  Each pattern is a prefix; the
     * token extends through any non-whitespace suffix (__HASH). */
    static const char* const strip_patterns[] = {
        "responsive-picture--removed",   /* display:none on <figure>   */
        "responsive-picture--no-load",   /* display:none on <img>      */
        "enhanced--initial",             /* opacity:0 (StaggeredFadeInTween / MarcomSection) */
        "enhanced--active",              /* opacity:0 (same family)    */
    };
    static const size_t strip_count = sizeof(strip_patterns) / sizeof(strip_patterns[0]);

    std::string out;
    {
        /* Quick check: if none of the patterns appear, skip this pass. */
        bool need_strip = false;
        for(size_t k = 0; k < strip_count && !need_strip; ++k)
            need_strip = (stage2.find(strip_patterns[k]) != std::string::npos);

        if(need_strip) {
            out.reserve(stage2.size());
            size_t pos = 0;
            while(pos < stage2.size()) {
                /* Find the earliest occurrence of any pattern. */
                size_t best = std::string::npos;
                size_t best_plen = 0;
                for(size_t k = 0; k < strip_count; ++k) {
                    size_t f = stage2.find(strip_patterns[k], pos);
                    if(f != std::string::npos && f < best) {
                        best = f;
                        best_plen = strlen(strip_patterns[k]);
                    }
                }
                if(best == std::string::npos) {
                    out.append(stage2, pos, stage2.size() - pos);
                    break;
                }
                out.append(stage2, pos, best - pos);
                /* Back up to the start of the class token (preceding space
                 * or quote delimiter).  Then skip forward through the token's
                 * non-whitespace suffix (__HASH). This erases the *entire*
                 * CSS class token that contains the pattern. */
                size_t tok_start = best;
                while(tok_start > pos && !::isspace((unsigned char)stage2[tok_start - 1]) &&
                      stage2[tok_start - 1] != '"' && stage2[tok_start - 1] != '\'') --tok_start;
                /* Trim the output back to remove the already-appended prefix
                 * portion of this token (e.g. "StaggeredFadeInTween_"). */
                out.resize(out.size() - (best - tok_start));
                size_t end = best + best_plen;
                while(end < stage2.size() && !::isspace((unsigned char)stage2[end]) &&
                      stage2[end] != '"' && stage2[end] != '\'') ++end;
                if(end < stage2.size() && stage2[end] == ' ') ++end;
                pos = end;
            }
        } else {
            out = std::move(stage2);
        }
    }

    /* --- Pass 4: inject inline-style overrides for layout-challenged patterns.
     * Apple's product-tile gallery uses CSS features litehtml does not yet
     * handle (all:unset, width:fit-content, overflow-x:scroll on a grid with
     * no template).  Inject explicit inline styles so the gallery items
     * render as a horizontal flex row at their designed width. Also fix
     * section-content padding so headings don't stick to the left edge. */
    {
        std::string lower = out;
        for(char& ch : lower) ch = (char)::tolower((unsigned char)ch);

        /* Helper: inject " style=\"...\"" right before the closing '>' of a
         * tag that starts at `tag_pos` in `out`.  If the tag already has a
         * style attribute, append to it instead.  Returns the number of
         * characters inserted so callers can adjust their search positions. */
        auto inject_style = [&](size_t tag_pos, const char* css) -> size_t {
            size_t gt = out.find('>', tag_pos);
            if(gt == std::string::npos) return 0;
            /* Check for existing style= attribute */
            size_t style_attr = lower.find("style=", tag_pos);
            if(style_attr != std::string::npos && style_attr < gt) {
                char q = out[style_attr + 6];
                size_t end_q = out.find(q, style_attr + 7);
                if(end_q != std::string::npos && end_q <= gt) {
                    std::string inject = std::string(";") + css;
                    out.insert(end_q, inject);
                    lower.insert(end_q, inject);
                    return inject.size();
                }
            } else {
                std::string inject = std::string(" style=\"") + css + "\"";
                out.insert(gt, inject);
                std::string linject = inject;
                for(char& ch : linject) ch = (char)::tolower((unsigned char)ch);
                lower.insert(gt, linject);
                return inject.size();
            }
            return 0;
        };

        /* (a) section-content: add left/right padding so headings don't
         *     stick to the viewport edge (apple.com uses calc()+min()+vw). */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("class=\"", pos);
                if(f == std::string::npos) break;
                size_t v = f + 7;
                if(lower.substr(v, 15) == "section-content") {
                    size_t tag_start = out.rfind('<', f);
                    size_t added = 0;
                    if(tag_start != std::string::npos)
                        added = inject_style(tag_start, "max-width:87.5%;margin-left:auto;margin-right:auto");
                    pos = v + 30 + added;
                } else {
                    pos = v + 1;
                }
            }
        }

        /* (a2) globalnav-content: the Apple globalnav uses max-width:1024px +
         *      margin:0 auto + padding-inline with max().  Inject explicit
         *      centering so the nav bar sits centered in wide viewports. */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("globalnav-content", pos);
                if(f == std::string::npos) break;
                size_t tag_start = out.rfind('<', f);
                size_t added = 0;
                if(tag_start != std::string::npos)
                    added = inject_style(tag_start,
                        "max-width:1024px;margin-left:auto;margin-right:auto;"
                        "padding-left:22px;padding-right:22px;box-sizing:border-box");
                pos = f + 18 + added;
            }
        }

        /* (a3) globalnav-list: ensure flex row with space-between layout. */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("globalnav-list", pos);
                if(f == std::string::npos) break;
                /* Avoid matching globalnav-list- prefixed classes */
                if(f + 14 < lower.size() && lower[f + 14] != '"' && lower[f + 14] != ' ')
                    { pos = f + 15; continue; }
                size_t tag_start = out.rfind('<', f);
                size_t added = 0;
                if(tag_start != std::string::npos)
                    added = inject_style(tag_start,
                        "display:flex;justify-content:space-between;"
                        "height:44px;list-style:none;margin:0 -8px;padding:0");
                pos = f + 15 + added;
            }
        }

        /* (b) StickyFooterGallery_itemContainer (the <ul>): force flex row */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("stickyfootergallery_itemcontainer", pos);
                if(f == std::string::npos) break;
                size_t tag_start = out.rfind('<', f);
                size_t added = 0;
                if(tag_start != std::string::npos)
                    added = inject_style(tag_start,
                        "display:flex;flex-wrap:nowrap;list-style:none;"
                        "padding:0 6.25%;margin:0;gap:20px;overflow:hidden");
                pos = f + 35 + added;
            }
        }

        /* (b2) TabbedGallery's SSR panels are intentionally hidden until React
         *      hydration adds the active class. If hydration is unavailable,
         *      reveal only the first panel and put it back in normal flow so it
         *      contributes the gallery height instead of leaving a blank section. */
        {
            size_t f = lower.find("tabbedgallery_tabpanel");
            if(f != std::string::npos) {
                size_t tag_start = out.rfind('<', f);
                if(tag_start != std::string::npos)
                    inject_style(tag_start,
                        "position:relative;left:-7.142857%;width:114.285714%;"
                        "visibility:visible;opacity:1");
            }
        }

        /* (c) StickyFooterGallery_galleryItem (each <li>): fixed width */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("stickyfootergallery_galleryitem", pos);
                if(f == std::string::npos) break;
                size_t tag_start = out.rfind('<', f);
                size_t added = 0;
                if(tag_start != std::string::npos)
                    added = inject_style(tag_start,
                        "display:block;width:344px;flex-shrink:0;list-style:none");
                pos = f + 33 + added;
            }
        }

        /* (d) StickyFooterGallery_scrollContainer: drop grid in favour of
         *     plain block so the flex <ul> can drive the horizontal row. */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("stickyfootergallery_scrollcontainer", pos);
                if(f == std::string::npos) break;
                size_t tag_start = out.rfind('<', f);
                size_t added = 0;
                if(tag_start != std::string::npos)
                    added = inject_style(tag_start, "display:block;overflow:hidden");
                pos = f + 37 + added;
            }
        }

        /* (e) TabNav active pill: the black sliding indicator is sized and
         *     positioned by hydration (ResizeObserver measurement), so with
         *     JS dead it stays width:0 and the active tab loses its pill.
         *     Paint the pill on the active button itself instead. */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("tabnav_active", pos);
                if(f == std::string::npos) break;
                size_t tag_start = out.rfind('<', f);
                size_t added = 0;
                if(tag_start != std::string::npos)
                    added = inject_style(tag_start,
                        "background-color:rgb(29,29,31);border-radius:8px");
                pos = f + 13 + added;
            }
        }

        /* (f) ProductTile: the tile header is a grid whose template areas put
         *     the product art first (art, swatches, title, copy, price, cta).
         *     litehtml places grid children in source order, so move the title
         *     block after the swatch row to restore the designed order. */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f = lower.find("producttile_producttileproductid", pos);
                if(f == std::string::npos) break;
                size_t ts = out.rfind('<', f);
                size_t se = (ts == std::string::npos) ? std::string::npos
                                                      : element_span_end(out, ts);
                if(se == std::string::npos) { pos = f + 34; continue; }
                std::string blk = out.substr(ts, se - ts);
                std::string blk_low = blk;
                for(char& ch : blk_low) ch = (char)::tolower((unsigned char)ch);
                out.erase(ts, se - ts);
                lower.erase(ts, se - ts);
                size_t sw = lower.find("producttile_optionalindicatorelementgrid", ts);
                size_t sws = (sw == std::string::npos) ? std::string::npos
                                                       : out.rfind('<', sw);
                size_t swe = (sws == std::string::npos) ? std::string::npos
                                                        : element_span_end(out, sws);
                if(swe == std::string::npos) {
                    /* no swatch row in this tile: put the title back */
                    out.insert(ts, blk);
                    lower.insert(ts, blk_low);
                    pos = ts + blk.size();
                    continue;
                }
                out.insert(swe, blk);
                lower.insert(swe, blk_low);
                pos = swe + blk.size();
            }
        }

        /* (g) BannerCard oneUp ("Help me choose"): the medium-breakpoint card
         *     stacks the art above the copy lockup; the SSR DOM lists the copy
         *     first and the CSS reorders it (grid areas / absolute art). Move
         *     the figure ahead of the copy and size it from its own responsive
         *     picture variables so the card reads art-then-copy again. */
        {
            size_t f = lower.find("bannercard_oneup");
            if(f != std::string::npos) {
                size_t card = out.rfind('<', f);
                size_t fig = lower.find("<figure", card);
                size_t copy = lower.find("bannercard_copylockup__", card);
                if(fig != std::string::npos && copy != std::string::npos && fig > copy) {
                    size_t fig_se = element_span_end(out, fig);
                    if(fig_se != std::string::npos) {
                        std::string blk = out.substr(fig, fig_se - fig);
                        std::string blk_low = blk;
                        for(char& ch : blk_low) ch = (char)::tolower((unsigned char)ch);
                        out.erase(fig, fig_se - fig);
                        lower.erase(fig, fig_se - fig);
                        size_t copy_ts = out.rfind('<', copy);
                        out.insert(copy_ts, blk);
                        lower.insert(copy_ts, blk_low);
                        /* cardContent first (it opens before the moved figure,
                         * so its injection shifts everything after it); then
                         * the figure; then the copy lockup that now sits right
                         * after the figure span. Each inject_style return is
                         * the inserted length, folded into the next offset. */
                        size_t cc = lower.rfind("bannercard_cardcontent", copy_ts);
                        size_t added_cc = 0;
                        if(cc != std::string::npos)
                            added_cc = inject_style(out.rfind('<', cc), "display:block");
                        size_t fig_ts = copy_ts + added_cc;
                        size_t added_fig = inject_style(fig_ts,
                            "position:relative;left:auto;right:auto;top:auto;"
                            "width:calc(var(--vp-w-medium)*1px);"
                            "height:calc(var(--vp-h-medium)*1px);"
                            "margin:30px auto 0");
                        /* the copy lockup carries padding-block-start:
                         * var(--card-fixed-padding) (366px) to clear the
                         * absolute background art; with the figure now in
                         * flow that reserved space becomes a huge gap, so
                         * zero the padding and keep just a 40px margin. */
                        inject_style(fig_ts + blk.size() + added_fig,
                            "margin:40px auto 0;padding-block:0");
                    }
                }
            }
        }
    }

    /* --- Pass 5: web-component upgrade fallback (Google marketing pages).
     * workspace.google.com ships SSR content inside custom elements (gws-*,
     * md-*) whose visuals only exist once customElements upgrade builds their
     * shadow DOM.  Without a components runtime the pre-upgrade fallback
     * would stay forever, so emulate the upgraded state:
     *
     * (a) NewsletterIntakeForm: the form JS reveals the active step by adding
     *     .newsletter-step--visible (the page CSS carries the reveal rule,
     *     later in source order than the hidden base rule).  Add that class
     *     to the first step so the signup band is not an empty strip.
     * (b) md-outlined-text-field / gws-phone-input: empty custom elements
     *     whose shadow DOM would host the actual <input>.  Lower them to a
     *     native input carrying the label as placeholder.
     * (c) gws-details-group > li: upgraded accordion rows carry no UA list
     *     marker (the shadow CSS resets it); kill the disc bullet on the
     *     pre-upgrade fallback rows with an injected structural rule.
     * (d) gws-carousel: the page hides un-upgraded carousels outright
     *     (visibility:hidden), leaving blank bands where the upgraded
     *     component would show a horizontal card row.  Reveal it and lay the
     *     slides out as a static flex row (the pre-upgrade sheet absolutely
     *     stacks every slide but the first). */
    {
        std::string lower = out;
        for(char& ch : lower) ch = (char)::tolower((unsigned char)ch);

        auto escape_attr = [](const std::string& s) {
            std::string r;
            r.reserve(s.size());
            for(char c : s) {
                if(c == '&') r += "&amp;";
                else if(c == '"') r += "&quot;";
                else if(c == '<') r += "&lt;";
                else r += c;
            }
            return r;
        };

        /* (a) reveal the first newsletter form step */
        {
            size_t f = lower.find("class=\"newsletterintakeform_step\"");
            if(f != std::string::npos) {
                size_t quote = lower.find('"', f + 7); /* closing quote of the value */
                if(quote != std::string::npos) {
                    static const char add[] = " newsletter-step--visible";
                    out.insert(quote, add);
                    lower.insert(quote, add);
                }
            }
        }

        /* (b) lower empty material field components to native inputs */
        {
            size_t pos = 0;
            while(pos < lower.size()) {
                size_t f1 = lower.find("<md-outlined-text-field", pos);
                size_t f2 = lower.find("<gws-phone-input", pos);
                size_t f = std::min(f1, f2);
                if(f == std::string::npos) break;
                bool phone = (f != f1);
                size_t namelen = phone ? 16 : 23;
                char nxt = (f + namelen < lower.size()) ? lower[f + namelen] : '>';
                if(nxt != ' ' && nxt != '>' && nxt != '/') { pos = f + 1; continue; }
                size_t gt = lower.find('>', f);
                if(gt == std::string::npos) break;
                /* Only empty elements are lowered: light-DOM content means
                 * the page uses the tag as a container we must not drop. */
                size_t q = gt + 1;
                while(q < lower.size() && ::isspace((unsigned char)lower[q])) q++;
                const char* close = phone ? "</gws-phone-input>"
                                          : "</md-outlined-text-field>";
                size_t clen = strlen(close);
                if(lower.compare(q, clen, close) != 0) { pos = gt + 1; continue; }
                std::string tag_orig = out.substr(f, gt - f + 1);
                std::string tag_low  = lower.substr(f, gt - f + 1);
                std::string label = tag_attr_value(tag_low, tag_orig, "label");
                std::string name  = tag_attr_value(tag_low, tag_orig, "name");
                std::string id    = tag_attr_value(tag_low, tag_orig, "id");
                std::string type  = tag_attr_value(tag_low, tag_orig, "type");
                if(type.empty()) type = phone ? "tel" : "text";
                std::string rep = "<input class=\"ewv-wc-field\" type=\"" + type + "\"";
                if(!name.empty())  rep += " name=\""  + escape_attr(name) + "\"";
                if(!id.empty())    rep += " id=\""    + escape_attr(id) + "\"";
                if(!label.empty()) rep += " placeholder=\"" + escape_attr(label) + "\"";
                rep += ">";
                out.erase(f, (q + clen) - f);
                out.insert(f, rep);
                std::string rep_low = rep;
                for(char& ch : rep_low) ch = (char)::tolower((unsigned char)ch);
                lower.erase(f, (q + clen) - f);
                lower.insert(f, rep_low);
                pos = f + rep.size();
            }
        }

        /* (c) structural fallback styles for the component shells */
        {
            bool need_style = (lower.find("<gws-details-group") != std::string::npos) ||
                              (lower.find("<gws-carousel") != std::string::npos) ||
                              (lower.find("class=\"ewv-wc-field\"") != std::string::npos);
            if(need_style) {
                static const char wc_css[] =
                    "<style>"
                    "gws-details-group>li{list-style:none}"
                    "gws-carousel{visibility:visible !important;display:flex;overflow:hidden}"
                    "gws-carousel>[slot=slides]{position:static !important;flex:0 0 auto}"
                    "input.ewv-wc-field{box-sizing:border-box;height:56px;width:100%;"
                    "padding:0 16px;border:1px solid #dadce0;border-radius:8px;"
                    "background:#fff;color:#202124;font-size:1rem}"
                    "</style>";
                size_t head = lower.find("</head>");
                if(head == std::string::npos) head = 0;
                out.insert(head, wc_css);
                std::string wc_low = wc_css;
                for(char& ch : wc_low) ch = (char)::tolower((unsigned char)ch);
                lower.insert(head, wc_low);
            }
        }
    }

    return out;
}

/* Parse the "imports" object of an import-map JSON blob into (specifier, url)
 * pairs. Import maps (github.com maps bare "react-dom" etc. to CDN URLs) are
 * how browsers resolve bare module specifiers; without them every
 * `import "react-dom"` fails and the React bundles abort. Only the flat
 * string:string "imports" mapping is honoured (exact + trailing-slash prefix
 * keys); "scopes"/"integrity" are ignored - pages in the wild use plain
 * imports. Minimal scanner: keys/values are JSON strings, escapes folded. */
static void parse_import_map(const std::string& json,
                             std::vector<std::pair<std::string,std::string>>* out)
{
    if(out == nullptr) return;
    size_t k = json.find("\"imports\"");
    if(k == std::string::npos) return;
    size_t ob = json.find('{', k);
    if(ob == std::string::npos) return;
    /* Walk the imports object, tracking brace depth so nested objects (none
     * expected) cannot desync the pair scan. */
    int depth = 0;
    size_t p = ob;
    auto read_str = [&](size_t& i, std::string& dst) -> bool {
        if(i >= json.size() || json[i] != '"') return false;
        i++;
        dst.clear();
        for(; i < json.size(); ++i) {
            char c = json[i];
            if(c == '\\' && i + 1 < json.size()) { dst += json[i+1]; i++; continue; }
            if(c == '"') { i++; return true; }
            dst += c;
        }
        return false;
    };
    for(; p < json.size(); ++p) {
        char c = json[p];
        if(c == '{') { depth++; continue; }
        if(c == '}') { depth--; if(depth <= 0) break; continue; }
        if(depth != 1 || c != '"') continue;
        std::string key, val;
        size_t i = p;
        if(!read_str(i, key)) break;
        while(i < json.size() && (json[i] == ':' || json[i] == ' ' || json[i] == '\t' ||
                                  json[i] == '\n' || json[i] == '\r')) i++;
        if(!read_str(i, val)) break;
        if(!key.empty() && !val.empty()) out->push_back(std::make_pair(key, val));
        p = i - 1;
    }
}

static std::string extract_scripts(const std::string& html, std::vector<std::string>* scripts,
                                   std::vector<std::string>* script_srcs,
                                   std::vector<std::string>* script_ids,
                                   std::vector<bool>* script_deferred,
                                   std::vector<char>* script_async,
                                   std::vector<std::pair<std::string,std::string>>* import_map,
                                   bool* has_inline_handlers,
                                   bool* has_module_scripts)
{
    if(has_inline_handlers != nullptr) *has_inline_handlers = false;
    if(has_module_scripts != nullptr) *has_module_scripts = false;
    /* EWEB_RUN_MODULES gates type="module" execution: unset/"1" runs them all
     * (the default since github.com ships its whole app as modules), "0" strips
     * them, and any other value runs only modules whose src contains it (so a
     * single bundle can be exercised while the rest stay skipped). */
    static const char* run_modules_env = ::getenv("EWEB_RUN_MODULES");
    const bool run_modules_all = (run_modules_env != nullptr && run_modules_env[0] == '1');
    if(html.empty()) {
        return html;
    }

    std::string lower = html;
    for(char& ch : lower) {
        ch = (char)::tolower((unsigned char)ch);
    }
    /* Over the lower-cased copy, before any stripping: <script> bodies are
     * still in it here, and a handler may live anywhere in the markup. */
    if(has_inline_handlers != nullptr) {
        *has_inline_handlers = html_has_inline_handlers(lower);
    }

    std::string out;
    out.reserve(html.size());
    size_t pos = 0;
    int removed = 0;
    while(pos < html.size()) {
        /* An HTML comment swallows everything up to its '-->', including any
         * <script> tag inside it. IE conditional comments rely on exactly
         * that (<!--[if lte IE 6]><script src=ie6tip.js></script><![endif]-->):
         * running such a script would navigate away from pages whose real
         * content targets modern browsers, so copy the comment verbatim and
         * resume scanning after it. A '<!--' inside a script body cannot
         * reach this branch: the script span is consumed in one step below. */
        size_t comment_open = lower.find("<!--", pos);
        size_t script_open = lower.find("<script", pos);
        if(comment_open != std::string::npos &&
           (script_open == std::string::npos || comment_open < script_open)) {
            size_t comment_close = lower.find("-->", comment_open + 4);
            size_t end = (comment_close == std::string::npos)
                             ? html.size() : comment_close + 3;
            out.append(html, pos, end - pos);
            pos = end;
            continue;
        }
        if(script_open == std::string::npos) {
            out.append(html, pos, html.size() - pos);
            break;
        }

        /* Find the end of the opening tag so we can inspect its attributes
         * (src=, type=) before deciding whether to run the body. */
        size_t tag_end = lower.find('>', script_open);
        if(tag_end == std::string::npos) {
            /* Malformed: no closing '>' - drop the rest like the old stripper. */
            out.append(html, pos, script_open - pos);
            removed++;
            break;
        }
        std::string open_tag = lower.substr(script_open, tag_end - script_open + 1);
        std::string open_tag_orig = html.substr(script_open, tag_end - script_open + 1);

        out.append(html, pos, script_open - pos);
        size_t script_close = lower.find("</script>", tag_end);
        if(script_close == std::string::npos) {
            removed++;
            break;
        }

        /* Body is the text between '>' and '</script>' (original case). */
        size_t body_start = tag_end + 1;
        std::string body = html.substr(body_start, script_close - body_start);

        std::string src_val = script_attr_value(open_tag, open_tag_orig, "src");
        bool external = !src_val.empty();
        /* A type= that is present and not a JS mime means "do not execute".
         * type="module" is executable (the mario VM parses the ES2015+ syntax
         * these bundles use and implements import/export) and runs by default:
         * module-only apps (github.com) never execute otherwise. Pages whose
         * module bundles abort midway after mutating the DOM (the old
         * apple.com failure) can still opt out with EWEB_RUN_MODULES=0. */
        bool non_js = false;
        std::string type_val = script_attr_value(open_tag, open_tag_orig, "type");
        for(char& ch : type_val) ch = (char)::tolower((unsigned char)ch);
        if(!type_val.empty()) {
            bool js_mime = (type_val.find("javascript") != std::string::npos ||
                            type_val == "text/ecmascript" ||
                            type_val == "application/ecmascript");
            /* type="module" runs by default: github.com's entire app ships as
             * module scripts, and with them stripped the page sits on its SSR
             * skeleton forever (no JS ever executes). EWEB_RUN_MODULES=0 opts
             * out (strip all modules); any other non-"1" value keeps the
             * legacy substring filter on src. */
            bool module_ok = false;
            if(type_val == "module") {
                if(run_modules_env == nullptr || run_modules_all)
                    module_ok = true;
                else if(run_modules_env[0] == '0' && run_modules_env[1] == '\0')
                    module_ok = false;
                else
                    module_ok = (src_val.find(run_modules_env) != std::string::npos);
            }
            non_js = !(js_mime || module_ok);
        }
        /* Import maps are data islands (non_js, kept in the DOM) but the module
         * loader also needs their specifier->URL table to resolve bare imports
         * like "react-dom"; capture it here while the body is still at hand. */
        if(type_val == "importmap" && import_map != nullptr)
            parse_import_map(body, import_map);
        /* Remember a skipped type="module": if the VM still fails to parse one,
         * a page whose content lives in it renders blank; the engine arms a
         * plain notice for that case (decideModuleNotice). */
        if(has_module_scripts != nullptr && !*has_module_scripts) {
            if(type_val == "module") *has_module_scripts = true;
        }
        if(scripts != nullptr && !non_js) {
            /* A real browser runs module/defer scripts only after parsing ends,
             * so they see readyState=="interactive"; classic inline scripts run
             * mid-parse and see "loading". Record which flavour each extracted
             * script is so the JS runner can bracket it accordingly. */
            bool deferred = (type_val == "module");
            if(!deferred) {
                /* Word-boundary check for the defer attribute so a src URL
                 * containing "defer" as a substring doesn't match. */
                size_t dp = 0;
                while((dp = open_tag.find("defer", dp)) != std::string::npos) {
                    bool lb = (dp == 0 || ::isspace((unsigned char)open_tag[dp - 1]));
                    size_t nx = dp + 5;
                    bool rb = (nx >= open_tag.size() || open_tag[nx] == '=' ||
                               open_tag[nx] == '>' || ::isspace((unsigned char)open_tag[nx]));
                    if(lb && rb) { deferred = true; break; }
                    dp = nx;
                }
            }
            /* Word-boundary check for the async attribute. An async external
             * script holds NO document-order slot in a real browser: it runs
             * whenever its fetch lands and never blocks a later inline script.
             * Record it so the caller can order async externals after the
             * inline/sync scripts. React streaming SSR depends on exactly that
             * ordering - the end-of-body inline $RC(...) reveal scripts must
             * run before the async bundle that calls hydrateRoot, otherwise the
             * dehydrated Suspense boundaries are still pending at hydration and
             * only get revealed late, which flips a clean initial-pass recovery
             * into a stalled late-boundary hydration (React #418). */
            bool is_async = false;
            {
                size_t ap = 0;
                while((ap = open_tag.find("async", ap)) != std::string::npos) {
                    bool lb = (ap == 0 || ::isspace((unsigned char)open_tag[ap - 1]));
                    size_t nx = ap + 5;
                    bool rb = (nx >= open_tag.size() || open_tag[nx] == '=' ||
                               open_tag[nx] == '>' || ::isspace((unsigned char)open_tag[nx]));
                    if(lb && rb) { is_async = true; break; }
                    ap = nx;
                }
            }
            if(external) {
                /* External <script src>: reserve an ordered slot with an empty
                 * body (filled when the EWEB_TASK_SCRIPT fetch lands) and record
                 * the src so the caller resolves + queues it. scripts and
                 * script_srcs stay the same length. */
                scripts->push_back(std::string());
                if(script_srcs != nullptr) script_srcs->push_back(src_val);
                if(script_ids != nullptr)
                    script_ids->push_back(script_attr_value(open_tag, open_tag_orig, "id"));
                if(script_deferred != nullptr) script_deferred->push_back(deferred);
                if(script_async != nullptr) script_async->push_back(is_async ? 1 : 0);
            } else {
                /* Skip blank/whitespace-only bodies to avoid empty vm_load calls. */
                bool blank = true;
                for(size_t i = 0; i < body.size(); ++i) {
                    if(!::isspace((unsigned char)body[i])) { blank = false; break; }
                }
                if(!blank) {
                    scripts->push_back(body);
                    if(script_srcs != nullptr) script_srcs->push_back(std::string());
                    if(script_ids != nullptr)
                        script_ids->push_back(script_attr_value(open_tag, open_tag_orig, "id"));
                    if(script_deferred != nullptr) script_deferred->push_back(deferred);
                    /* An inline script is never async-deferred: it runs at its
                     * document position, so it stays in the first ordering group
                     * that async externals are moved behind. */
                    if(script_async != nullptr) script_async->push_back(0);
                }
            }
        }
        /* Non-JS script tags (type="application/json", "application/ld+json",
         * etc.) are data islands: they carry structured data that page scripts
         * read via getElementById + textContent. Next.js stores its SSR
         * props in <script id="__NEXT_DATA__" type="application/json"> and
         * calls JSON.parse(document.getElementById('__NEXT_DATA__').textContent)
         * during hydration. Keep such tags in the output HTML so litehtml
         * parses them into the DOM tree; only executable script bodies (the
         * !non_js path above) are extracted into the run queue. */
        /* Executable script elements are kept in the output HTML BY DEFAULT: a
         * real browser leaves every <script> node in the DOM (with its text
         * child) and React hydration walks the container's childNodes in order,
         * desyncing (#418) when the inline streaming reveal scripts Chrome keeps
         * are absent here. Execution still runs solely from the extracted queue,
         * so keeping the node is DOM-parity only - no double execution.
         * EWEB_KEEP_SCRIPTS=0 opts out (legacy stripping). */
        static const char* keep_env = ::getenv("EWEB_KEEP_SCRIPTS");
        const bool keep_executable = (keep_env == nullptr || keep_env[0] != '0');
        if(non_js || keep_executable) {
            out.append(html, script_open, (script_close + 9) - script_open);
        }

        pos = script_close + 9;
        removed++;
    }

    return removed > 0 ? out : html;
}

/* Stable-partition the parallel script vectors so every async external script
 * (asyncFlag[i] != 0) moves after all inline/sync/defer scripts, each group
 * keeping its relative document order. This mirrors a real browser, where an
 * `async` <script src> holds no document-order slot: it executes when its fetch
 * lands and never runs ahead of a later inline script. React streaming SSR
 * relies on that - the end-of-body inline $RC(...) reveals must run before the
 * async bundle's hydrateRoot. The body/src/id/deferred vectors are permuted by
 * the same index map so they stay index-aligned; m_jsScriptDone and
 * m_jsScriptEls are (re)assigned by the caller AFTER this, so they inherit the
 * new order automatically. Bails out unless every vector is exactly n long. */
static void ewebOrderAsyncScriptsLast(std::vector<std::string>& scripts,
                                      std::vector<std::string>& srcs,
                                      std::vector<std::string>& ids,
                                      std::vector<bool>& deferred,
                                      std::vector<char>& asyncFlag)
{
    size_t n = scripts.size();
    if(n < 2) return;
    if(srcs.size() != n || ids.size() != n || deferred.size() != n || asyncFlag.size() != n)
        return;
    bool any_async = false;
    for(size_t i = 0; i < n; ++i) if(asyncFlag[i]) { any_async = true; break; }
    if(!any_async) return;
    std::vector<size_t> order;
    order.reserve(n);
    for(size_t i = 0; i < n; ++i) if(!asyncFlag[i]) order.push_back(i);
    for(size_t i = 0; i < n; ++i) if(asyncFlag[i])  order.push_back(i);
    bool changed = false;
    for(size_t k = 0; k < n; ++k) if(order[k] != k) { changed = true; break; }
    if(!changed) return;
    std::vector<std::string> nscripts(n), nsrcs(n), nids(n);
    std::vector<bool> ndeferred(n);
    std::vector<char> nasync(n);
    for(size_t k = 0; k < n; ++k) {
        size_t s = order[k];
        nscripts[k]  = scripts[s];
        nsrcs[k]     = srcs[s];
        nids[k]      = ids[s];
        ndeferred[k] = deferred[s];
        nasync[k]    = asyncFlag[s];
    }
    scripts.swap(nscripts);
    srcs.swap(nsrcs);
    ids.swap(nids);
    deferred.swap(ndeferred);
    asyncFlag.swap(nasync);
}

/* Narrower sibling of ewebOrderAsyncScriptsLast (EWEB_CLIENT_LAST): move ONLY
 * the async bundle that carries the hydration entry (src contains "_client",
 * e.g. pinterest's pjs/_client-*.mjs) to the very end of the queue, after the
 * trailing inline $RC reveals, while every other async chunk keeps its
 * document-order slot. The good natural-timing runs show exactly this shape:
 * provider chunks land early (their registrations settle the app's data
 * thenables) and the hydrateRoot entry runs after the reveals (#418-free);
 * moving ALL async last instead starves the providers and the post-hydration
 * transition suspends forever. Sites without a matching src are untouched. */
static void ewebOrderClientBundleLast(std::vector<std::string>& scripts,
                                      std::vector<std::string>& srcs,
                                      std::vector<std::string>& ids,
                                      std::vector<bool>& deferred,
                                      std::vector<char>& asyncFlag)
{
    size_t n = scripts.size();
    if(n < 2) return;
    if(srcs.size() != n || ids.size() != n || deferred.size() != n || asyncFlag.size() != n)
        return;
    std::vector<size_t> order;
    order.reserve(n);
    bool any = false;
    for(size_t i = 0; i < n; ++i)
        if(!(asyncFlag[i] && srcs[i].find("_client") != std::string::npos))
            order.push_back(i);
    for(size_t i = 0; i < n; ++i)
        if(asyncFlag[i] && srcs[i].find("_client") != std::string::npos) {
            order.push_back(i);
            any = true;
        }
    if(!any) return;
    bool changed = false;
    for(size_t k = 0; k < n; ++k) if(order[k] != k) { changed = true; break; }
    if(!changed) return;
    std::vector<std::string> nscripts(n), nsrcs(n), nids(n);
    std::vector<bool> ndeferred(n);
    std::vector<char> nasync(n);
    for(size_t k = 0; k < n; ++k) {
        size_t s = order[k];
        nscripts[k]  = scripts[s];
        nsrcs[k]     = srcs[s];
        nids[k]      = ids[s];
        ndeferred[k] = deferred[s];
        nasync[k]    = asyncFlag[s];
    }
    scripts.swap(nscripts);
    srcs.swap(nsrcs);
    ids.swap(nids);
    deferred.swap(ndeferred);
    asyncFlag.swap(nasync);
}

/* Detect an inline event-handler attribute (`onclick=`, `onload=`, ...) so a
 * page with no <script> block still gets a VM. Only tag-shaped spans are
 * examined - a '<' that starts a name, up to the next '>' - which keeps prose
 * out of the match. An attribute name must start after whitespace and the "on"
 * prefix must be followed by at least one more letter and then '=', so neither
 * `data-onclick=` nor the word "only" can match. Getting this wrong in either
 * direction is cheap: a false positive builds a VM the page never uses, a false
 * negative only loses handlers on a page that has no script block at all. */
static bool html_has_inline_handlers(const std::string& lower)
{
    size_t pos = 0;
    while(pos < lower.size()) {
        size_t open = lower.find('<', pos);
        if(open == std::string::npos) return false;
        if(open + 1 >= lower.size() || !::isalpha((unsigned char)lower[open + 1])) {
            pos = open + 1;   /* '</', '<!', '<?', or a bare '<' inside text */
            continue;
        }
        size_t close = lower.find('>', open + 1);
        if(close == std::string::npos) return false;
        for(size_t i = open + 2; i + 3 < close; ++i) {
            char c = lower[i];
            if(c != ' ' && c != '\t' && c != '\n' && c != '\r') continue;
            if(lower[i + 1] != 'o' || lower[i + 2] != 'n') continue;
            size_t j = i + 3;
            while(j < close && ::isalpha((unsigned char)lower[j])) ++j;
            if(j == i + 3) continue;              /* "on" alone: not a handler */
            while(j < close && (lower[j] == ' ' || lower[j] == '\t')) ++j;
            if(j < close && lower[j] == '=') return true;
        }
        pos = close + 1;
    }
    return false;
}

static uint32_t debug_hash_text(const std::string& text)
{
    uint32_t hash = 2166136261u;
    for(size_t i = 0; i < text.size(); ++i) {
        hash ^= (uint8_t)text[i];
        hash *= 16777619u;
    }
    return hash;
}

/* ------------------------------------------------------------------ */
/* Construction / destruction                                          */
/* ------------------------------------------------------------------ */

/* The init list is kept in declaration order (EWebInternal.h) so that
 * -Wreorder stays quiet: members are constructed in the order they are
 * declared no matter how the init list reads. The std::string / std::vector /
 * std::unordered_map members are left out entirely and default-construct. */
EWebEngine::EWebEngine(const eweb_port_t* port)
    : m_port(port != nullptr ? *port : eweb_port_t())
    , m_container(nullptr)
    , m_doc(nullptr)
    , m_pendingDeleteContainer(nullptr)
    , m_pendingDeleteDoc(nullptr)
    , m_activeContext(&m_browser_context)
    , m_buildPhase(BUILD_IDLE)
    , m_buildContainer(nullptr)
    , m_buildDoc(nullptr)
    , m_buildTargetContext(nullptr)
    , m_taskThreads(0)
    , m_taskBusy(0)
    , m_holdScriptsForCss(false)
    , m_task_ended(false)
    , m_clientWidth(640)
    , m_clientHeight(480)
    , m_dpr(1.0f)
    , m_engineThread(0)
    , m_engineStarted(false)
    , m_engineStop(false)
    , m_pendingFrame(nullptr)
    , m_pendingFrameX(0)
    , m_pendingFrameY(0)
    , m_pendingDocW(0)
    , m_pendingDocH(0)
    , m_engineScrollX(0)
    , m_engineScrollY(0)
    , m_needsStyleUpdate(false)
    , m_styleNeedSince(0)
    , m_needsLayout(false)
    , m_pendingCss(0)
    , m_firstPaintCssWaitSince(0)
    , m_styleStepInFlight(false)
    , m_uiIdleSnap(false)
    , m_pressX(0)
    , m_pressY(0)
    , m_pressValid(false)
    , m_buildNeedsStyleUpdate(false)
    , m_buildNeedsLayout(false)
    , m_flushDeferredImages(false)
    , m_defaultCssPrepared(false)
    , m_defaultCssLoading(false)
    , m_deferBuildStep(false)
    , m_layoutDirtyAt(0)
    , m_buildLayoutDirtyAt(0)
    , m_layoutDirtySince(0)
    , m_buildLayoutDirtySince(0)
    , m_pageCache(nullptr)
    , m_cacheScrollX(0)
    , m_cacheScrollY(0)
    , m_cacheValid(false)
    , m_contentDirty(false)
    , m_contentDirtySince(0)
    , m_inputPaintUntil(0)
    , m_animActive(false)
    , m_jsVm(nullptr)
    , m_jsPrefetch(nullptr)
    , m_jsHasInlineHandlers(false)
    , m_jsEnabled(true)
    , m_jsReparseCount(0)
    , m_jsRunBeforePaint(false)
    , m_jsNextScript(0)
    , m_jsInjectDone(false)
    , m_jsScriptWaitSince(0)
    , m_jsPostSwapRun(false)
    , m_jsPostSwapAt(0)
    , m_postSwapSkelLatch(false)
    , m_jsInitialScriptCount(0)
    , m_jsLoadFired(false)
    , m_jsBuildHasModules(false)
    , m_jsPageHasModules(false)
    , m_moduleNoticeDecided(false)
    , m_showModuleNotice(false)
    , m_noticeKind(0)
    , m_swapAtMs(0)
    , m_noticeFont(nullptr)
    , m_jsProgressiveActive(false)
    , m_jsLastFlushAt(0)
    , m_jsFlushCostMs(0)
    , m_jsInScript(false)
    , m_jsEnterAt(0)
    , m_jsRunDeadline(0)
    , m_jsSkeletonProbeAt(0)
    , m_jsSkeletonProbeVal(false)
    , m_jsSkeletonAnyProbeAt(0)
    , m_jsSkeletonAnyProbeVal(false)
    , m_jsPrePaintAt(0)
    , m_jsAbortPrePaint(false)
    , m_jsPrePaintCut(false)
    , m_jsCurScriptSrc(nullptr)
    , m_jsEnterGen(0)
    , m_jsAbortCount(0)
    , m_jsPageDisabled(false)
    , m_jsDisabledAt(0)
    , m_buildAbort(false)
    , m_buildAbortGen(0)
    , m_jsScrollPending(false)
    , m_jsHoverElement(nullptr)
    , m_focusElement(nullptr)
    , m_caretValid(false)
    , m_caretDirty(false)
    , m_caretBlinkOn(true)
    , m_openSelect(nullptr)
    , m_rangeDragging(false)
    , m_textDragging(false)
    , m_dragWidget(nullptr)
    , m_iframeImageGen(0)
    , m_lastClientX(0)
    , m_lastClientY(0)
{
    eweb_listener_init(&m_listener);
    m_container = new EWebContainer(&m_port, this);
    /* Budget calibration times its probe workload against the port clock. */
    jsBudgetClockRegister(m_port.clock.tic_ms, m_port.clock.ud);

    pthread_mutex_init(&m_cssMediaMutex, NULL);
    pthread_mutex_init(&m_taskMutex, NULL);
    pthread_cond_init(&m_taskCond, NULL);
    pthread_mutex_init(&m_resultMutex, NULL);
    pthread_mutex_init(&m_cmdMutex, NULL);
    pthread_cond_init(&m_cmdCond, NULL);
    pthread_mutex_init(&m_uiMutex, NULL);

    /* Bring the engine thread up last: it exclusively owns everything above
     * and parks on m_cmdCond until the first command arrives, so nothing runs
     * before the engine is fully constructed. */
    engineStart();
}

EWebEngine::~EWebEngine()
{
    /* Termination path. The engine thread owns the documents, the VM and
     * every surface - all non-thread-safe and all built there - so IT tears
     * them down. engineStop() posts ECMD_SHUTDOWN, wakes the loop and joins
     * the thread; the loop runs engineTeardown() in the engine's own context
     * before returning. Only if the thread never came up do we tear down
     * right here. */
    bool engineWasStarted = m_engineStarted;
    engineStop();
    if(!engineWasStarted)
        engineTeardown();

    /* Reap the module prefetch workers (they only touch the port net
     * callbacks and the cookie jar, never the documents). */
    jsPrefetchStop();

    /* Reap the download worker pool. The workers only touch the mutex-guarded
     * task/result queues and the port's fetch/decode callbacks - never the
     * documents - so stopping them AFTER the engine is safe, and doing it
     * after means no addTask() can respawn a worker mid-teardown. Raise the
     * shutdown flag and broadcast so parked workers wake at once instead of
     * waiting out their idle timeout; pthread_detach is a no-op on some
     * targets, so poll m_taskThreads until the last worker decrements it on
     * exit. */
    m_task_ended = true;
    pthread_mutex_lock(&m_taskMutex);
    pthread_cond_broadcast(&m_taskCond);
    pthread_mutex_unlock(&m_taskMutex);
    for(;;) {
        pthread_mutex_lock(&m_taskMutex);
        int live = m_taskThreads;
        pthread_mutex_unlock(&m_taskMutex);
        if(live <= 0)
            break;
        portSleepMs(10);
    }

    if(m_noticeFont != nullptr && m_port.font.destroy != nullptr) {
        m_port.font.destroy(m_port.font.ud, m_noticeFont);
        m_noticeFont = nullptr;
    }

    pthread_cond_destroy(&m_cmdCond);
    pthread_cond_destroy(&m_taskCond);
    pthread_mutex_destroy(&m_cmdMutex);
    pthread_mutex_destroy(&m_uiMutex);
    pthread_mutex_destroy(&m_taskMutex);
    pthread_mutex_destroy(&m_resultMutex);
    pthread_mutex_destroy(&m_cssMediaMutex);
}

void EWebEngine::portSleepMs(uint32_t ms)
{
    if(m_port.clock.sleep_ms != nullptr) {
        m_port.clock.sleep_ms(m_port.clock.ud, ms);
        return;
    }
    /* The HAL marks sleep_ms OPTIONAL; fall back to a bounded wait on a
     * never-signalled local condition variable. */
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    pthread_mutex_init(&mtx, NULL);
    pthread_cond_init(&cond, NULL);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t deadline_us = (uint64_t)tv.tv_sec * 1000000ULL +
                           (uint64_t)tv.tv_usec + (uint64_t)ms * 1000ULL;
    struct timespec abstime;
    abstime.tv_sec = (time_t)(deadline_us / 1000000ULL);
    abstime.tv_nsec = (long)((deadline_us % 1000000ULL) * 1000ULL);
    pthread_mutex_lock(&mtx);
    pthread_cond_timedwait(&cond, &mtx, &abstime);
    pthread_mutex_unlock(&mtx);
    pthread_cond_destroy(&cond);
    pthread_mutex_destroy(&mtx);
}

/* ==================================================================
 * Engine thread core + cross-thread channels
 *
 * The engine thread exclusively owns the documents, the containers, the
 * contexts, the mario VM and every surface it draws into, so ALL of their
 * construction, mutation and destruction happens here - including the
 * termination cleanup for stop / navigate / reload / shutdown. The UI thread
 * only signals (postCommand) and joins (engineStop); tick / releaseFrame are
 * the UI-side counterparts further down.
 * ================================================================== */

static void* _ew_engine_thread(void* p)
{
    /* Trampoline: the loop body is a member (it reaches private state), so hop
     * through the engine. Returns once engineLoop() breaks on ECMD_SHUTDOWN,
     * after engineTeardown() has freed everything the engine owns - which is
     * why the destructor can join and then only destroy the mutexes. */
    EWebEngine* engine = (EWebEngine*)p;
    if(engine != nullptr)
        engine->engineLoop();
    return nullptr;
}

void EWebEngine::engineStart()
{
    /* Spawn the engine thread. Called at the END of the constructor so every
     * member it touches is already initialised; the thread parks on m_cmdCond
     * until the first command arrives (setDefaultCSS is a direct setter, the
     * first load posts ECMD_NAVIGATE), so nothing runs before the engine is
     * whole. If the spawn fails the engine still works as a blank viewport:
     * the destructor sees m_engineStarted == false and tears down inline. */
    m_engineStop = false;
    /* macOS pthreads default to a 512KB stack. The engine thread runs the mario
     * VM AND the mark phase of its GC (gc_mark recurses one C frame per link of
     * a captured-closure / object chain), and real bundles (webpack/React) build
     * chains deep enough to blow 512KB and die on the stack guard page. Give the
     * engine thread a browser-sized stack so deep-but-finite recursion survives. */
    pthread_attr_t eng_attr;
    pthread_attr_t* eng_attr_p = NULL;
    if(pthread_attr_init(&eng_attr) == 0) {
        pthread_attr_setstacksize(&eng_attr, 16 * 1024 * 1024);
        eng_attr_p = &eng_attr;
    }
    int eng_rc = pthread_create(&m_engineThread, eng_attr_p, _ew_engine_thread, this);
    if(eng_attr_p != NULL) pthread_attr_destroy(eng_attr_p);
    if(eng_rc != 0) {
        EWEB_LOG("[ewebview] engine thread create FAILED\n");
        m_engineStarted = false;
        return;
    }
    m_engineStarted = true;
}

void EWebEngine::engineStop()
{
    /* Signal the loop to stop, wake it with a SHUTDOWN command and join. The
     * loop runs engineTeardown() in the engine's own context before
     * returning, so every non-thread-safe object (documents, VM, surfaces) is
     * destroyed where it was built. Safe to call when the thread never came
     * up - the destructor then tears down inline instead. */
    if(!m_engineStarted)
        return;
    m_engineStop = true;
    EWebCmd cmd;
    cmd.kind = ECMD_SHUTDOWN;
    postCommand(cmd);
    pthread_join(m_engineThread, NULL);
    m_engineStarted = false;
}

void EWebEngine::postCommand(const EWebCmd& cmd)
{
    /* Any thread (in practice the UI thread: load/stop/reload, viewport
     * resize, scroll, input). Push onto m_cmdQueue and wake the engine.
     *
     * A termination command (STOP / NAVIGATE / RELOAD / SHUTDOWN) ALSO raises
     * the volatile m_buildAbort right here, BEFORE the queue lock: the single
     * engine thread cannot interrupt itself mid-createFromString / render /
     * vm_run, so this cross-thread signal is what lets a long parse or a
     * hostile script unwind the instant the user hits stop/back/reload
     * (jsOnVmStep and the EWebContainer hot callbacks poll
     * buildAbortRequested()). The engine clears the flag in
     * cleanupBuildResources() once the abort is consumed. */
    bool terminate = (cmd.kind == ECMD_STOP || cmd.kind == ECMD_NAVIGATE ||
                      cmd.kind == ECMD_RELOAD || cmd.kind == ECMD_SHUTDOWN);
    if(terminate) {
        m_buildAbort = true;
        /* Bump the generation so a VM run in flight RIGHT NOW (snapshotted in
         * jsVmEnter) can tell this fresh abort apart from a stale one. */
        m_buildAbortGen++;
    }

    pthread_mutex_lock(&m_cmdMutex);
    m_cmdQueue.push_back(cmd);
    pthread_cond_signal(&m_cmdCond);
    pthread_mutex_unlock(&m_cmdMutex);
}

void EWebEngine::postUiEvent(const EWebUiEvent& ev)
{
    /* Engine thread (and the download worker, for task status). Append to
     * m_uiQueue under the narrow UI mutex; the UI thread drains it in tick().
     * Only a POD/string copy crosses - never a call into litehtml, the VM or
     * the port - so the engine is never blocked behind embedder work and vice
     * versa. */
    pthread_mutex_lock(&m_uiMutex);
    m_uiQueue.push_back(ev);
    pthread_mutex_unlock(&m_uiMutex);
}

void EWebEngine::postScrollClamp()
{
    /* ENGINE-THREAD ONLY. Publish the engine's authoritative scroll offset and
     * the visible document's geometry as EUET_SCROLL_CLAMP so the UI thread
     * snaps its live offset to it and refreshes the scrollbar. Used on a page
     * swap (offset reset to 0), when a script scrolls (window.scrollTo /
     * scrollBy), and when a post-swap script run ends. */
    int docW = m_doc ? m_doc->width() : 0;
    int docH = m_doc ? m_doc->height() : 0;
    clampScrollLocked(docW, docH);
    EWebUiEvent ev;
    ev.kind = EUET_SCROLL_CLAMP;
    ev.x = m_engineScrollX;
    ev.y = m_engineScrollY;
    ev.w = docW;
    ev.h = docH;
    postUiEvent(ev);
}

/* EWEB_DOCID diagnostic: count elements under e (inclusive). */
static int ewebCountEls(litehtml::element* e)
{
    if(e == nullptr) return 0;
    int n = 1;
    const char* tn = e->get_tagName();
    if(tn != nullptr && tn[0] != 0 && strcmp(tn, "::") != 0) {
        litehtml::html_tag* tag = static_cast<litehtml::html_tag*>(e);
        for(auto& ch : tag->children())
            n += ewebCountEls((litehtml::element*)ch);
    }
    return n;
}

/* EWEB_DOCID diagnostic: print the first few boxes whose right edge exceeds
 * the viewport width (horizontal overflow contributors), walking in document
 * order. Bounded output; read-only. */
static int ewebDumpWideEls(litehtml::element* e, int vw, int* budget)
{
    if(e == nullptr || *budget <= 0) return 0;
    const litehtml::position& p = e->get_position();
    if(p.x + p.width > vw + 4) {
        const char* cls = e->get_attr("class");
        fprintf(stderr, "[WIDE] tag=%s cls=%s box=%d,%d %dx%d right=%d\n",
                e->get_tagName(), (cls != nullptr) ? cls : "",
                p.x, p.y, p.width, p.height, p.x + p.width);
        (*budget)--;
    }
    const char* tn = e->get_tagName();
    if(tn != nullptr && tn[0] != 0 && strcmp(tn, "::") != 0) {
        litehtml::html_tag* tag = static_cast<litehtml::html_tag*>(e);
        for(auto& ch : tag->children())
            ewebDumpWideEls((litehtml::element*)ch, vw, budget);
    }
    return 0;
}

/* EWEB_DOCID diagnostic: print elements whose overflow != visible (the boxes
 * that gate calc_document_size recursion and clip painted children), walking
 * in document order with a bounded output. */
static int ewebDumpOverflowEls(litehtml::element* e, int depth, int* budget)
{
    if(e == nullptr || *budget <= 0 || depth > 48) return 0;
    if(e->get_overflow() != litehtml::overflow_visible) {
        const litehtml::position& p = e->get_position();
        const char* cls = e->get_attr("class");
        fprintf(stderr, "[OVC] d=%d ov=%d tag=%s cls=%s box=%d,%d %dx%d\n",
                depth, (int)e->get_overflow(), e->get_tagName(),
                (cls != nullptr) ? cls : "", p.x, p.y, p.width, p.height);
        (*budget)--;
    }
    const char* tn = e->get_tagName();
    if(tn != nullptr && tn[0] != 0 && strcmp(tn, "::") != 0) {
        litehtml::html_tag* tag = static_cast<litehtml::html_tag*>(e);
        for(auto& ch : tag->children())
            ewebDumpOverflowEls((litehtml::element*)ch, depth + 1, budget);
    }
    return 0;
}

/* EWEB_RDDUMP: one-shot ancestor-chain layout dump for the README zero-height
 * investigation. Finds the first element whose class contains "markdown-body"
 * and walks UP the parent chain printing tag/class/display/position/overflow/
 * placement/css-height so the collapsing or clipping layer is visible. Pure
 * read (no DOM mutation), gated by the EWEB_RDDUMP env. */
static litehtml::element* rdFindMarkdown(litehtml::element* e)
{
    if(e == nullptr) return nullptr;
    const char* cls = e->get_attr("class", "");
    if(cls != nullptr && strstr(cls, "markdown-body") != nullptr) return e;
    for(size_t i = 0; i < e->get_children_count(); i++) {
        litehtml::element* c = e->get_child((int)i);
        litehtml::element* r = rdFindMarkdown(c);
        if(r != nullptr) return r;
    }
    return nullptr;
}

static void rdDumpChildren(litehtml::element* e, int depth)
{
    if(e == nullptr || depth > 6) return;
    for(size_t i = 0; i < e->get_children_count(); i++) {
        litehtml::element* c = e->get_child((int)i);
        if(c == nullptr || c->is_comment()) continue;
        litehtml::position pb = c->get_placement();
        if(pb.width > 1200) {
            fprintf(stderr, "[rdwide%d] tag=%s cls=%.36s disp=%s box=%d,%d %dx%d\n",
                    depth, c->get_tagName(), c->get_attr("class", ""),
                    c->get_style_property("display", false, "?"),
                    pb.x, pb.y, pb.width, pb.height);
        }
        rdDumpChildren(c, depth + 1);
    }
}

static void rdDumpChain(litehtml::element* e)
{
    for(litehtml::element* p = e; p != nullptr; p = p->parent()) {
        litehtml::position pb = p->get_placement();
        litehtml::css_length ch = p->get_css_height();
        litehtml::css_length cwd = p->get_css_width();
        const char* hspec = ch.is_predefined() ? "auto"
                            : (ch.units() == litehtml::css_units_percentage) ? "pct" : "px";
        const char* wspec = cwd.is_predefined() ? "auto"
                            : (cwd.units() == litehtml::css_units_percentage) ? "pct" : "px";
        fprintf(stderr, "[rddump] tag=%s cls=%.40s disp=%s pos=%s ov=%d box=%d,%d %dx%d h=%s(%g) w=%s(%g) fb=%s fg=%s fs=%s fd=%s ff=%s fw=%s mw=%s Mw=%s ai=%s\n",
                p->get_tagName(), p->get_attr("class", ""),
                p->get_style_property("display", false, "?"),
                p->get_style_property("position", false, "?"),
                (int)p->get_overflow(),
                pb.x, pb.y, pb.width, pb.height,
                hspec, (double)(ch.is_predefined() ? 0 : ch.val()),
                wspec, (double)(cwd.is_predefined() ? 0 : cwd.val()),
                p->get_style_property("flex-basis", false, "?"),
                p->get_style_property("flex-grow", false, "?"),
                p->get_style_property("flex-shrink", false, "?"),
                p->get_style_property("flex-direction", false, "?"),
                p->get_style_property("flex-flow", false, "?"),
                p->get_style_property("flex-wrap", false, "?"),
                p->get_style_property("min-width", false, "?"),
                p->get_style_property("max-width", false, "?"),
                p->get_style_property("align-items", false, "?"));
        if(!p->have_parent()) break;
    }
}

static size_t firstReadyResult(const std::vector<EWebResult>& q, bool hold_images);

void EWebEngine::engineLoop()
{
    /* The engine thread body. Each iteration:
     *   1. drain UI->engine commands (the termination cleanup runs here);
     *   2. flush deferred doc/container deletions from a previous swap;
     *   3. drain the download result queue into the build/visible doc;
     *   4. apply pending style/layout;
     *   5. drive the build state machine one step;
     *   6. service a script-requested navigation/scroll;
     *   7. poll JS timers (setInterval/setTimeout);
     *   8. flush images deferred during a build;
     *   9. render a frame if the page or the scroll offset changed;
     *  10. park on m_cmdCond when idle.
     * It NEVER touches the embedder's window. */
    while(!m_engineStop) {
        /* TEMP DIAG (EWEB_STEPDBG): per-step wall time so a ~25 s loop stall
         * can be attributed to the exact step that blocks. */
        static int s_stepdbg = -1;
        if(s_stepdbg < 0) s_stepdbg = (getenv("EWEB_STEPDBG") != nullptr) ? 1 : 0;
        uint64_t step_t0 = s_stepdbg ? ticMs() : 0;
#define STEPCHK(n) do { if(s_stepdbg) { uint64_t d = ticMs() - step_t0; \
            if(d >= 200) fprintf(stderr, "[stepdbg] step %s took %llu ms\n", n, (unsigned long long)d); \
            step_t0 = ticMs(); } } while(0)
        /* 1. commands. Drain the whole queue so a burst (resize + input +
         * stop) is handled in order before any rendering.
         * engineHandleCommand returns false only for ECMD_SHUTDOWN. */
        bool shutdown = false;
        for(;;) {
            pthread_mutex_lock(&m_cmdMutex);
            if(m_cmdQueue.empty()) {
                pthread_mutex_unlock(&m_cmdMutex);
                break;
            }
            EWebCmd cmd = m_cmdQueue.front();
            m_cmdQueue.pop_front();
            pthread_mutex_unlock(&m_cmdMutex);
            if(!engineHandleCommand(cmd)) {
                shutdown = true;
                break;
            }
        }
        if(shutdown)
            break;
        STEPCHK("1cmd");

        /* 2. deferred deletions parked by the last BUILD_SWAP_DOC (freeing
         * them inside the swap would re-enter the container while it is still
         * live). */
        if(m_pendingDeleteDoc) { delete m_pendingDeleteDoc; m_pendingDeleteDoc = nullptr; }
        if(m_pendingDeleteContainer) { delete m_pendingDeleteContainer; m_pendingDeleteContainer = nullptr; }

        /* 3. download results. Drain everything that has landed; stop early
         * if a termination was raised mid-drain so cleanup is not delayed. */
        bool more = processResults();
        while(more && !m_buildAbort) {
            more = processResults();
        }
        STEPCHK("3results");

        /* TEMP DIAGNOSTIC (taobao CNA): build-state heartbeat. A wedged
         * post-swap script queue (advanceBuildStep still pumping but
         * runNextPageScript never advancing) looks identical to a terminated
         * phase from the outside; this print tells them apart. Gated on
         * EWEB_SCRIPTDBG, 1 s throttle plus immediate print on change. */
        if(getenv("EWEB_SCRIPTDBG") != NULL) {
            static int s_hbPhase = -1, s_hbNext = -1, s_hbDefer = -1;
            static int s_hbAbort = -1, s_hbPostRun = -1, s_hbSize = -1;
            static uint64_t s_hbAt = 0;
            uint64_t hbNow = ticMs();
            if(hbNow - s_hbAt > 1000 ||
               (int)m_buildPhase != s_hbPhase ||
               (int)m_jsNextScript != s_hbNext ||
               (int)m_jsScripts.size() != s_hbSize ||
               (int)m_deferBuildStep != s_hbDefer ||
               (int)m_buildAbort != s_hbAbort ||
               (int)m_jsPostSwapRun != s_hbPostRun) {
                s_hbAt = hbNow;
                s_hbPhase = (int)m_buildPhase;
                s_hbNext = (int)m_jsNextScript;
                s_hbSize = (int)m_jsScripts.size();
                s_hbDefer = (int)m_deferBuildStep;
                s_hbAbort = (int)m_buildAbort;
                s_hbPostRun = (int)m_jsPostSwapRun;
                fprintf(stderr, "[ewebview] jsdbg: tick phase=%d abort=%d defer=%d postRun=%d next=%d/%d vm=%p skelLatch=%d\n",
                        (int)m_buildPhase, m_buildAbort ? 1 : 0,
                        m_deferBuildStep ? 1 : 0, m_jsPostSwapRun ? 1 : 0,
                        (int)m_jsNextScript, (int)m_jsScripts.size(),
                        (void*)m_jsVm, m_postSwapSkelLatch ? 1 : 0);
            }
        }

        /* 4. style/layout for both the build and the visible doc. */
        if(applyPendingLayoutUpdates())
            markContentDirty();
        STEPCHK("4layout");

        /* 5. build state machine (one phase step per iteration).
         * m_deferBuildStep skips a step right after a result drove the build,
         * so the results settle first. A currently runnable script is the
         * exception: processResults has already drained the result queue, and
         * spending another tick on layout/timers lets application work overtake
         * a body that a real browser would execute as soon as its fetch lands.
         * This covers both ordered SDKs (AWSC/fireye) and async JSONP callbacks
         * (wu.json), while jsFindReadyPageScript preserves ordered-script
         * blocking and gives a ready ordered script the same priority as the
         * actual runner. */
        bool readyPageScript = false;
        if(m_buildPhase == BUILD_RUN_JS && m_jsPostSwapRun)
            readyPageScript = (jsFindReadyPageScript() != m_jsScripts.size());
        if(m_buildPhase != BUILD_IDLE) {
            if(m_deferBuildStep && !readyPageScript) {
                m_deferBuildStep = false;
            } else {
                m_deferBuildStep = false;
                advanceBuildStep();
            }
        } else if(m_deferBuildStep) {
            /* A subresource result landed after the run phase went idle. A
             * script fetch fills an ordered queue slot (processResults), but
             * nothing re-arms the pump from IDLE, so the landed body sleeps in
             * the queue: taobao's lib-mtop JSONP login check wedges exactly
             * here - its callback never runs, isLoginByMtop() never settles,
             * the nav status class never lands and the left cluster stays
             * visibility:hidden. Consume the flag either way (a stale true
             * also pins busy/idle forever) and restart the post-swap pump
             * when scripts are still queued, as jsDynamicScriptInserted does
             * for a late insertion. */
            m_deferBuildStep = false;
            if(m_jsVm != nullptr && m_jsEnabled && !m_jsPageDisabled &&
               m_jsNextScript < m_jsScripts.size()) {
                m_jsPostSwapRun = true;
                m_jsPostSwapAt = ticMs();
                m_postSwapSkelLatch = false;
                m_buildPhase = BUILD_RUN_JS;
            }
        } else if(m_jsPageHasModules && !m_moduleNoticeDecided && !m_jsPostSwapRun &&
                  (ticMs() - m_swapAtMs) > 2500) {
            /* A page whose content is entirely produced by skipped ES module
             * scripts paints blank: once classic scripts had their chance and
             * the body still holds no text, say so on the page instead of
             * leaving an unexplained white viewport. */
            decideModuleNotice();
        } else if(!m_moduleNoticeDecided && !m_jsPostSwapRun &&
                  (ticMs() - m_swapAtMs) > 2500) {
            /* Client-rendered shell: the whole classic-script phase had its
             * chance (or was dropped by a budget) and what still paints is the
             * server-side skeleton placeholder the app was meant to replace.
             * Explain instead of letting grey blocks stand in for content. */
            decideCsrNotice();
        }

        STEPCHK("5build");
        /* 6. a navigation/scroll a script or an anchor click asked for. Runs
         * after the build step so a location.href set during a post-swap
         * script is honoured once that step unwinds. */
        jsRunPendingNavigation();

        /* Contenteditable caret blink: flip the bar every 530ms and repaint
         * only on the flip (an idle page otherwise stays parked). */
        if(m_caretValid) {
            bool on = ((ticMs() / 530) % 2) == 0;
            if(on != m_caretBlinkOn) {
                m_caretBlinkOn = on;
                markContentDirty();
            }
        }

        /* 7. setInterval()/setTimeout(). Drain the currently runnable script
         * queue before application timers. The build step above runs only one
         * script per tick; polling here while another downloaded body is ready
         * lets a timer observe the intermediate state between two network
         * callbacks. On taobao that made the main feed read an empty umid after
         * wu.json had landed but before its JSONP body ran. Re-evaluate the live
         * queue after the build step (not the pre-step readyPageScript flag),
         * and never gate an idle page on a stale flag. jsPollTimers returns how
         * many fired; a callback may have drawn without touching layout. */
        bool readyScriptBeforeTimers = false;
        if(m_buildPhase == BUILD_RUN_JS && m_jsPostSwapRun)
            readyScriptBeforeTimers = (jsFindReadyPageScript() != m_jsScripts.size());
        /* Cached stylesheet links appended by the script above receive load
         * now, outside its appendChild stack. In-flight links are fired by
         * processResults only after their sheet has been applied. */
        bool jsRanThisTick = jsFlushLinkElEvents() > 0;
        if(jsRanThisTick) markContentDirty();
        if(!readyScriptBeforeTimers && jsPollTimers() > 0) {
            markContentDirty();
            jsRanThisTick = true;
        }

        STEPCHK("7timers");
        /* 7b. Async fetch settlement: drain completed worker-thread HTTP jobs
         * and settle their promises on the VM thread. A settlement may trigger
         * React state updates that dirty the DOM, so mark content. */
        if(jsFetchPoll() > 0) {
            markContentDirty();
            jsRanThisTick = true;
        }

        STEPCHK("7bfetch");
        /* 7c. Custom-element insertion reactions. React's post-deferred-data
         * fill commit (driven by the timers/fetch above) appends <relative-time>
         * and other catalyst elements long after customElements.define() ran its
         * one-shot upgrade with matched=0, so they never get a connectedCallback
         * and render as permanent grey skeletons. Upgrade any registered custom
         * element inserted during the JS that just ran; mark content dirty so
         * the freshly-formatted text repaints. */
        if(jsRanThisTick && jsDrainCeUpgrades() > 0)
            markContentDirty();

        /* 8. images whose load was deferred during the build (set by
         * BUILD_SWAP_DOC): mount them now that the page is on screen. */
        if(m_flushDeferredImages && m_doc && m_container) {
            m_container->flushPendingImages();
            m_flushDeferredImages = false;
            markContentDirty();
        }

        /* 8b. CSS animation tick. Advance every running transition/@keyframes
         * entry on the visible document, write interpolated values onto the
         * target elements, and mark content dirty so step 9 re-renders.
         * m_animActive keeps the loop polling at 4ms while any animation is
         * in flight instead of parking for 200ms. */
        if(m_doc) {
            uint64_t anim_now = ticMs();
            bool anim_running = m_doc->tick_animations(anim_now);
            if(anim_running) {
                markContentDirty();
            }
            m_animActive = anim_running;

            /* Phase 3.1: animation-driven relayout. tick_animations wrote new
             * interpolated length values (width/height/margin/top/...) onto the
             * target elements' override layer and queued the geometry-changing
             * ones here. Re-run parse_styles on each so its box picks up the
             * animated value, then relayout the document once and repaint.
             * parse_styles is feedback-safe: the transition trigger only
             * watches opacity/transform and the @keyframes trigger only
             * restarts when the declaration set changes, so re-parsing for a
             * length never spawns a new animation. Paint-only props (opacity,
             * transform, border-radius) are never queued here, so a page that
             * only animates those skips this block entirely. */
            if(m_doc->has_anim_relayout()) {
                std::vector<litehtml::html_tag*> relayout;
                if(m_doc->drain_anim_relayout(relayout)) {
                    for(size_t i = 0; i < relayout.size(); i++) {
                        if(relayout[i]) relayout[i]->parse_styles(true);
                    }
                    m_doc->render(m_clientWidth);
                    clampScrollLocked(m_doc->width(), m_doc->height());
                    markContentDirty();
                }
            }
        } else {
            m_animActive = false;
        }

        STEPCHK("8anim");
        /* 9. render the viewport if the page changed or the scroll offset
         * moved away from what the cache holds. engineRenderFrame is a no-op
         * while a previous frame still awaits adoption (back-pressure).
         *
         * Defer the repaint while a one-shot ~0-ms JS macrotask is imminent
         * (jsHasImminentTimers): React's scheduler re-queues a MessageChannel
         * continuation after every work slice, and a browser runs that message-
         * task chain back-to-back, painting only once it drains. Repainting
         * between slices costs a full repaint of a large DOM each time
         * (github.com ~4.5 s), which stretched hydration to ~14 s and let
         * deferred route data resolve before React could suspend into its
         * dehydrated Suspense boundary - the mismatch then had no boundary to
         * recover into. The first frame (!m_cacheValid) always paints so a
         * capture hook never sees an empty surface.
         *
         * A SCROLL change is exempt from the imminent-timers defer: the cache
         * is viewport-local, so a frame rasterized at the old offset shows the
         * wrong slice of the page no matter how much JS is still running. Pages
         * with a persistent timer loop (Pinterest polls forever) would otherwise
         * never repaint after a scroll and pin the viewport to the top. Only
         * CONTENT churn is deferred until the macrotask chain drains. */
        /* EWEB_RDDUMP: one-shot ancestor-chain layout dump (diagnostic). */
        static bool rdDumped = false;
        if(!rdDumped && getenv("EWEB_RDDUMP") != nullptr && m_doc &&
           (ticMs() - m_swapAtMs) > 8000) {
            rdDumped = true;
            litehtml::element* art = rdFindMarkdown(m_doc->root());
            if(art != nullptr) {
                rdDumpChain(art);
                fprintf(stderr, "[rddump] --- wrapper children ---\n");
                rdDumpChildren(art->parent(), 0);
            } else fprintf(stderr, "[rddump] markdown-body NOT FOUND\n");
        }

        bool scrollMoved = m_doc && (m_engineScrollX != m_cacheScrollX ||
                                     m_engineScrollY != m_cacheScrollY);
        /* Cap the imminent-timers defer: content that has stayed dirty past
         * kRepaintDeferMaxMs without a paint is flushed anyway, so a page with
         * a perpetual ~0-ms macrotask chain cannot starve the surface of
         * content the DOM already committed. */
        bool deferPaint = jsHasImminentTimers() &&
                          ticMs() >= m_inputPaintUntil &&
                          (m_contentDirtySince == 0 ||
                           (ticMs() - m_contentDirtySince) < kRepaintDeferMaxMs);
        /* Adaptive repaint pacing: a perpetually-animating page (taobao) kept
         * m_animActive/m_contentDirty set every tick, so the engine re-rendered
         * the whole heavy DOM at the busy-tick rate (was 4ms = 250fps). That
         * flood saturates the single-threaded shared GUI services (xserverd /
         * fontd / consoled) and starves every OTHER window - the whole desktop
         * freezes while unrelated ssh stays alive. Pace full frames by measured
         * render cost (gap = 2x last cost, clamped 33..250ms) so a costly page
         * renders slower instead of monopolising the compositor; input-driven
         * paints (now < m_inputPaintUntil) bypass the gap to stay snappy. */
        {
            static uint64_t s_lastRenderAt = 0;
            static uint64_t s_renderCost = 0;
            uint64_t nowMs = ticMs();
            uint64_t gap = s_renderCost * 2;
            if(gap < 33) gap = 33;
            if(gap > 250) gap = 250;
            bool renderDue = (nowMs - s_lastRenderAt) >= gap ||
                             nowMs < m_inputPaintUntil;
            if(getenv("EWEB_GLDBG") != nullptr) {
                static uint64_t s_dbgAt = 0;
                if(nowMs - s_dbgAt >= 1000) {
                    s_dbgAt = nowMs;
                    pthread_mutex_lock(&m_uiMutex);
                    bool pend = (m_pendingFrame != nullptr);
                    pthread_mutex_unlock(&m_uiMutex);
                    fprintf(stderr, "[glpaint] due=%d defer=%d dirty=%d cache=%d pend=%d gap=%llu\n",
                            renderDue ? 1 : 0, deferPaint ? 1 : 0, m_contentDirty ? 1 : 0,
                            m_cacheValid ? 1 : 0, pend ? 1 : 0, (unsigned long long)gap);
                }
            }
            if(m_doc && renderDue && (!m_cacheValid || scrollMoved ||
                         (m_contentDirty && !deferPaint))) {
                uint64_t r0 = ticMs();
                engineRenderFrame(true);
                s_renderCost = ticMs() - r0;
                s_lastRenderAt = ticMs();
            }
        }

        STEPCHK("9render");
#undef STEPCHK
        /* 10. park when there is nothing to do, so an idle page costs no CPU.
         * The wait is ALWAYS bounded (timed) as a lost-wakeup safety net; the
         * timeout is chosen by state, and postCommand()/pushResult()/
         * releaseFrame() signal m_cmdCond so a real event wakes the loop
         * immediately. */
        bool blocked_on_adopt = false;
        pthread_mutex_lock(&m_uiMutex);
        blocked_on_adopt = (m_pendingFrame != nullptr);
        pthread_mutex_unlock(&m_uiMutex);

        bool busy = (m_buildPhase != BUILD_IDLE) ||
                    m_contentDirty || m_needsLayout || m_needsStyleUpdate ||
                    m_buildNeedsLayout || m_buildNeedsStyleUpdate ||
                    m_styleStepInFlight || m_deferBuildStep || m_flushDeferredImages ||
                    m_animActive ||
                    !m_jsPendingNav.empty() || m_jsScrollPending ||
                    (m_doc && (m_engineScrollX != m_cacheScrollX ||
                               m_engineScrollY != m_cacheScrollY || !m_cacheValid));
        /* Settled-state snapshot for ewebview_is_idle(): the same expression
         * minus m_animActive (an animating page IS settled as far as a
         * screenshot is concerned) plus the sub-resource queues, so a
         * capture hook can wait for the frame that reflects the final
         * resource set instead of a mid-cascade one. */
        m_uiIdleSnap = !((m_buildPhase != BUILD_IDLE) ||
                    m_contentDirty || m_needsLayout || m_needsStyleUpdate ||
                    m_buildNeedsLayout || m_buildNeedsStyleUpdate ||
                    m_styleStepInFlight || m_deferBuildStep || m_flushDeferredImages ||
                    !m_jsPendingNav.empty() || m_jsScrollPending ||
                    (m_doc && (m_engineScrollX != m_cacheScrollX ||
                               m_engineScrollY != m_cacheScrollY || !m_cacheValid))) &&
                    m_taskQueue.empty() && m_taskBusy == 0 && m_pendingCss == 0;
        bool vm_active = (m_jsVm != nullptr && m_jsEnabled && !m_jsPageDisabled);

        uint32_t timeout_ms;
        if(blocked_on_adopt)     timeout_ms = 16;   /* waiting for the UI to adopt */
        else if(busy)            timeout_ms = 16;   /* pace a build/wait at frame rate; 4ms (250fps) over-rendered animating pages into a 100% CPU spin */
        else if(vm_active)       timeout_ms = 16;   /* timer granularity */
        else                     timeout_ms = 200;  /* fully idle */

        /* Re-check the result queue before a long park (a fetch may have
         * landed since step 3). Lock order is result-then-cmd and never
         * nested, so it cannot deadlock with pushResult (result-only) or
         * postCommand (cmd-only). */
        /* Only a result step 3 can actually consume counts: held images
         * (see firstReadyResult) must not turn the park into a spin. */
        bool hold_images = (m_buildPhase != BUILD_IDLE && !m_jsPostSwapRun);
        pthread_mutex_lock(&m_resultMutex);
        bool have_results = firstReadyResult(m_resultQueue, hold_images) < m_resultQueue.size();
        pthread_mutex_unlock(&m_resultMutex);
        /* TEMPDIAG(loopdbg): why does the engine loop never park on heavy pages?
         * Dumps the park-decision inputs once per 2s under EWEB_LOOPDBG. */
        {
            static int s_dbg = -1;
            static uint64_t s_last = 0;
            if(s_dbg < 0) s_dbg = (getenv("EWEB_LOOPDBG") != nullptr) ? 1 : 0;
            uint64_t now = ticMs();
            if(s_dbg && now - s_last >= 2000) {
                s_last = now;
                fprintf(stderr, "[loopdbg] busy=%d adopt=%d res=%d hold=%d phase=%d dirty=%d lay=%d sty=%d anim=%d cache=%d tq=%u rq=%u nav=%u scroll=%d\n",
                    (int)busy, (int)blocked_on_adopt, (int)have_results, (int)hold_images,
                    (int)m_buildPhase, (int)m_contentDirty, (int)m_needsLayout, (int)m_needsStyleUpdate,
                    (int)m_animActive, (int)m_cacheValid,
                    (unsigned)m_taskQueue.size(), (unsigned)m_resultQueue.size(),
                    (unsigned)m_jsPendingNav.size(), (int)m_jsScrollPending);
            }
        }
        if(!have_results) {
            pthread_mutex_lock(&m_cmdMutex);
            if(m_cmdQueue.empty() && !m_engineStop) {
                struct timeval tv;
                gettimeofday(&tv, NULL);
                uint64_t deadline_us = (uint64_t)tv.tv_sec * 1000000ULL +
                                       (uint64_t)tv.tv_usec + (uint64_t)timeout_ms * 1000ULL;
                struct timespec abstime;
                abstime.tv_sec = (time_t)(deadline_us / 1000000ULL);
                abstime.tv_nsec = (long)((deadline_us % 1000000ULL) * 1000ULL);
                pthread_cond_timedwait(&m_cmdCond, &m_cmdMutex, &abstime);
            }
            pthread_mutex_unlock(&m_cmdMutex);
        }
    }

    /* Loop exit (ECMD_SHUTDOWN or m_engineStop): free everything the engine
     * owns in its own context before the thread returns and the destructor
     * joins. */
    engineTeardown();
}

/* Convert a viewport-relative client point (cx,cy) into a form control's
 * BORDER-box local coordinates, using the control's document placement and the
 * engine's scroll offset. Shared by every mouse-driven widget interaction.
 * m_pos is the CONTENT box (same convention as html_tag/el_image), so shift
 * the origin back over padding+border to land on the border-box corner. */
static void widgetLocalCoords(eweb_el_input* w, int cx, int cy,
                              int scrollX, int scrollY, int& lx, int& ly)
{
    litehtml::element* e = (litehtml::element*)w;
    litehtml::position pl = e->get_placement();
    litehtml::margins pad = e->get_paddings();
    litehtml::margins brd = e->get_borders();
    lx = cx + scrollX - pl.x + pad.left + brd.left;
    ly = cy + scrollY - pl.y + pad.top + brd.top;
}

/* Collect every form control (eweb_el_input) in the subtree under `e`, in
 * document order. Used for radio-group clearing and form field collection. */
static void collectWidgets(litehtml::element* e, std::vector<eweb_el_input*>& out)
{
    if(e == nullptr) return;
    void* w = e->eweb_form_widget();
    if(w != nullptr) out.push_back((eweb_el_input*)w);
    size_t n = e->get_children_count();
    for(size_t i = 0; i < n; ++i)
        collectWidgets(e->get_child((int)i), out);
}

/* application/x-www-form-urlencoded: space -> '+', unreserved verbatim,
 * everything else %XX. */
static std::string eweb_urlencode(const char* s)
{
    std::string out;
    if(s == nullptr) return out;
    for(const unsigned char* p = (const unsigned char*)s; *p != 0; ++p) {
        unsigned char c = *p;
        if(isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else if(c == ' ') out += '+';
        else { char b[4]; snprintf(b, sizeof(b), "%%%02X", c); out += b; }
    }
    return out;
}

bool EWebEngine::engineHandleCommand(const EWebCmd& cmd)
{
    /* ENGINE-THREAD ONLY. Consume one UI->engine command. Returns false only
     * for ECMD_SHUTDOWN, which breaks the loop and triggers engineTeardown().
     * The four termination triggers (STOP/NAVIGATE/RELOAD/SHUTDOWN) perform
     * the cleanup here, on the thread that owns the documents/VM/surfaces. */
    switch(cmd.kind) {
    case ECMD_NAVIGATE:
        /* Address bar / initial load / script-driven navigation. */
        engineNavigate(cmd.url);
        return true;

    case ECMD_RELOAD:
        /* Re-navigate to the page currently on screen. */
        engineNavigate(m_currentHtmlUrl);
        return true;

    case ECMD_STOP:
        /* Interrupt the in-flight build/fetches and discard the half-built
         * page, keeping whatever is already on screen. */
        {
            static int imgdbgA = -1;
            if(imgdbgA < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbgA = (e && e[0] == '1') ? 1 : 0; }
            if(imgdbgA)
                fprintf(stderr, "[IMGDBG] STOP cmd t=%u\n", (uint32_t)ticMs());
        }
        engineAbortBuild();
        engineDropPendingWork();
        return true;

    case ECMD_RESIZE: {
        /* The viewport changed size. The engine owns the client size, the
         * container, the document and window.onresize (which runs JS). */
        engineUpdateDpr();   /* display may have changed ratio (1x <-> Retina) */
        if(cmd.x > 0) m_clientWidth = cmd.x;
        if(cmd.y > 0) m_clientHeight = cmd.y;
        if(m_container) m_container->set_client_size(m_clientWidth, m_clientHeight);
        if(m_buildContainer) m_buildContainer->set_client_size(m_clientWidth, m_clientHeight);
        /* The frame pool is viewport-sized: drop it so engineRenderFrame
         * reallocates at the new size. The embedder drops its stale front
         * buffer when it adopts the first correctly-sized frame. */
        engineFreeFramePool();
        m_cacheValid = false;
        if(m_doc) {
            m_doc->render(m_clientWidth);
            clampScrollLocked(m_doc->width(), m_doc->height());
            markContentDirty();
        }
        if(m_buildDoc) {
            markLayoutDirty(true);
        }
        postScrollClamp();
        jsFireResizeEvent();
        return true;
    }

    case ECMD_SCROLL:
        /* The UI moved its live offset (wheel/drag); adopt it as the engine's
         * authoritative offset, re-render the exposed content and fire the
         * page's scroll handlers here (where the document lives). */
        m_engineScrollX = cmd.x;
        m_engineScrollY = cmd.y;
        clampScrollLocked(m_doc ? m_doc->width() : 0, m_doc ? m_doc->height() : 0);
        markContentDirty();
        jsFireScrollEvent();
        return true;

    case ECMD_INPUT: {
        /* Dispatch the DOM mouse events and drive the form-control default
         * actions. cx/cy are the viewport-relative client coords the embedder
         * pre-computed (the engine cannot walk the embedder's window geometry).
         * A local copy is taken because the dispatch may outlive `cmd`. */
        eweb_event_t ev = cmd.ev;
        int cx = cmd.x, cy = cmd.y;
        m_lastClientX = cx;
        m_lastClientY = cy;

        /* Discrete gestures (press/release/wheel) arm a short repaint-defer
         * override so their visual feedback lands promptly even while a 0-ms
         * macrotask chain is still draining. Hover moves don't arm it, so the
         * hydration-defer optimization stays intact when the pointer is idle. */
        if(ev.mouse_state != EWEB_MOUSE_MOVE)
            m_inputPaintUntil = ticMs() + 400;

        /* An open <select> popup floats above the page and is NOT part of the
         * litehtml tree, so it captures the pointer before the page hit-test. */
        if(m_openSelect != nullptr) {
            eweb_el_input* sel = (eweb_el_input*)m_openSelect;
            litehtml::position r; int rowH = 0, visible = 0;
            bool have = selectPopupRect(r, rowH, visible);
            bool inside = have && rowH > 0 &&
                          cx >= r.x && cx < r.x + r.width &&
                          cy >= r.y && cy < r.y + r.height;
            if(ev.mouse_state == EWEB_MOUSE_MOVE) {
                if(inside) {
                    int idx = (cy - r.y - 1) / rowH;
                    if(idx < 0) idx = 0;
                    if(idx >= sel->dropdownRowCount()) idx = sel->dropdownRowCount() - 1;
                    if(idx != sel->activeOption()) { sel->setActiveOption(idx); markContentDirty(); }
                }
                return true;   /* popup open: swallow hover, never hit the page */
            }
            if(ev.mouse_state == EWEB_MOUSE_DOWN) {
                if(inside && have) {
                    int idx = (cy - r.y - 1) / rowH;
                    if(idx >= 0 && idx < sel->dropdownRowCount()) {
                        sel->setActiveOption(idx);
                        markContentDirty();
                    }
                } else {
                    sel->toggleDropdown();   /* a click outside closes it */
                    m_openSelect = nullptr;
                    markContentDirty();
                }
                return true;
            }
            if(ev.mouse_state == EWEB_MOUSE_UP) {
                if(inside && have) {
                    int idx = (cy - r.y - 1) / rowH;
                    if(idx >= 0 && idx < sel->dropdownRowCount()) {
                        sel->setActiveOption(idx);
                        sel->chooseActiveOption();
                        m_openSelect = nullptr;
                        fireWidgetEvent((litehtml::element*)sel, "input");
                        fireWidgetEvent((litehtml::element*)sel, "change");
                        markContentDirty();
                    }
                }
                return true;
            }
            /* wheel / other states fall through to the page dispatch below */
        }

        /* A stale Angular $$phase from an interrupted $digest blocks every
         * later $apply; sweep it before this gesture's handlers run. */
        jsRecoverAngularPhase();

        if(ev.mouse_state == EWEB_MOUSE_WHEEL) {
            /* Wheel: dispatch wheel+mousewheel to the page first; unless a
             * listener preventDefault()'d, run the default scroll. ev.wheel
             * is notches, positive = content down. */
            bool wheelAllowed = jsDispatchWheelEvent(cx, cy, ev.wheel);
            if(wheelAllowed && ev.wheel != 0) {
                int dy = ev.wheel * 48;   /* SCROLL_STEP logical px per notch */
                /* Nearest SCROLLABLE overflow container under the pointer
                 * (wx's contact/chat lists are inner overflow boxes, not the
                 * document). Browser scroll chaining: an overflow ancestor
                 * that cannot move (clamped edge, or overflow:hidden with
                 * fitting content - wx's session/contact items) is skipped
                 * and the walk continues to the next one; only when none
                 * accepts does the gesture chain to the document. Stopping
                 * at the first overflow box pinned wx's lists: the item's
                 * overflow:hidden swallowed the wheel and the document
                 * fallback had nothing to scroll. */
                /* Fix22: a rendered sub-document under the pointer pages its
                 * own content first (the wx reader article lives in an iframe
                 * whose body is taller than the frame box). */
                bool scrolled = scrollIframeAt(cx, cy, dy);
                litehtml::element* target = hitElementAt(cx, cy);
                for(litehtml::element* e = target; e != nullptr && !scrolled; e = e->parent()) {
                    /* css-overflow / CSSOM View: overflow:hidden is scrollable
                     * programmatically but NEVER by the user's wheel - the
                     * gesture chains past it. apple.com's galleries clip a
                     * taller image in a hidden box; scrolling that box moved
                     * the picture while the page stayed put. Only auto/scroll
                     * containers accept the wheel. */
                    litehtml::overflow ov = e->get_overflow();
                    if(ov != litehtml::overflow_scroll && ov != litehtml::overflow_auto) continue;
                    int sx = 0, sy = 0;
                    e->eweb_get_scroll(&sx, &sy);
                    if(e->eweb_set_scroll(sx, sy + dy)) {
                        markContentDirty();
                        jsDispatchSimpleEvent(e, "scroll", false);
                        scrolled = true;
                    }
                }
                if(!scrolled) scrollByKey(0, dy);
            }
            return true;
        }

        bool allowed = jsDispatchMouseEvent(ev.mouse_state, ev.button, cx, cy);

        if(ev.mouse_state == EWEB_MOUSE_DOWN && ev.button == EWEB_BUTTON_LEFT) {
            /* Click-to-focus: a left press moves keyboard focus to the nearest
             * focusable element under the pointer (a form widget or <a href>),
             * or clears focus when the press lands on blank space. Runs AFTER
             * the DOM mouse events so a mousedown handler sees the old focus,
             * matching the browser order (focus changes between mousedown and
             * click). */
            litehtml::element* target = hitElementAt(cx, cy);
            setFocus(target != nullptr ? focusableAt(target) : nullptr);
            /* A press inside an editing host refreshes the caret even when
             * focus did not move (setFocus early-returns on the same element),
             * so click handlers that save the selection see a live range. */
            litehtml::element* eh = (target != nullptr) ? editableHostOf(target) : nullptr;
            if(eh != nullptr && (litehtml::element*)m_focusElement == eh)
                jsEditableCommand(eh, "focus", "");
            /* Caret placement + drag start for text fields and range sliders. */
            void* wv = (target != nullptr) ? widgetAt(target) : nullptr;
            if(wv != nullptr) {
                eweb_el_input* w = (eweb_el_input*)wv;
                int lx, ly;
                widgetLocalCoords(w, cx, cy, m_engineScrollX, m_engineScrollY, lx, ly);
                if(w->isTextEditing()) {
                    int sdir = 0;
                    if(w->spinnerHit(lx, ly, &sdir)) {
                        /* Spinner press: leave the caret/selection alone; the
                         * matching click steps the value (activateWidget). */
                    } else {
                        w->placeCaretAt(lx, ly);
                        m_textDragging = true;
                        m_dragWidget = wv;
                        markContentDirty();
                    }
                } else if(w->inputType() == EWEB_INPUT_RANGE) {
                    w->setRangeFromX(lx);
                    m_rangeDragging = true;
                    m_dragWidget = wv;
                    fireWidgetEvent((litehtml::element*)w, "input");
                    markContentDirty();
                }
            }
            /* Click-vs-drag bookkeeping for the anchor follow (below). */
            m_pressX = cx;
            m_pressY = cy;
            m_pressValid = true;
        } else if(ev.mouse_state == EWEB_MOUSE_DOUBLE_CLICK &&
                  ev.button == EWEB_BUTTON_LEFT) {
            litehtml::element* target = hitElementAt(cx, cy);
            void* wv = (target != nullptr) ? widgetAt(target) : nullptr;
            if(wv != nullptr && ((eweb_el_input*)wv)->isTextEditing()) {
                int lx, ly;
                widgetLocalCoords((eweb_el_input*)wv, cx, cy,
                                  m_engineScrollX, m_engineScrollY, lx, ly);
                ((eweb_el_input*)wv)->selectWordAtLocal(lx);
                markContentDirty();
            }
        } else if(ev.mouse_state == EWEB_MOUSE_MOVE) {
            if(m_dragWidget != nullptr && (m_rangeDragging || m_textDragging)) {
                eweb_el_input* w = (eweb_el_input*)m_dragWidget;
                int lx, ly;
                widgetLocalCoords(w, cx, cy, m_engineScrollX, m_engineScrollY, lx, ly);
                if(m_rangeDragging) {
                    w->setRangeFromX(lx);
                    fireWidgetEvent((litehtml::element*)w, "input");
                } else {
                    w->dragSelectTo(lx);
                }
                markContentDirty();
            }
        } else if(ev.mouse_state == EWEB_MOUSE_UP && ev.button == EWEB_BUTTON_LEFT) {
            /* End a drag: a completed range/text edit commits with "change". */
            if(m_dragWidget != nullptr && (m_rangeDragging || m_textDragging))
                fireWidgetEvent((litehtml::element*)(eweb_el_input*)m_dragWidget, "change");
            m_rangeDragging = false;
            m_textDragging = false;
            m_dragWidget = nullptr;
            /* The anchor follow lives here, NOT inside jsDispatchMouseEvent:
             * link clicking must keep working on pages with no VM (or JS
             * disabled), where the dispatch returns early. preventDefault
             * suppresses the follow. */
            if(allowed)
                handleAnchorClick(cx, cy);
            else
                m_pressValid = false;
        } else if(ev.mouse_state == EWEB_MOUSE_CLICK && ev.button == EWEB_BUTTON_LEFT) {
            /* Activation behaviour (checkbox/radio/select/button) runs on the
             * click, gated on the DOM click handler not cancelling it. Text and
             * range were already handled on the press/drag. */
            if(allowed) {
                litehtml::element* target = hitElementAt(cx, cy);
                void* wv = (target != nullptr) ? widgetAt(target) : nullptr;
                if(wv != nullptr) {
                    int lx, ly;
                    widgetLocalCoords((eweb_el_input*)wv, cx, cy,
                                      m_engineScrollX, m_engineScrollY, lx, ly);
                    activateWidget(wv, lx, ly);
                }
            }
        }
        return true;
    }

    case ECMD_KEY:
        /* Dispatch the DOM key events and run the default action (editing,
         * activation, focus traversal) on the engine thread, where the
         * document and VM live. A local copy is taken because the dispatch
         * may outlive `cmd`. */
        handleKeyEvent(cmd.kev);
        return true;

    case ECMD_SET_JS:
        /* Toggle JS execution. Disabling frees the VM; the next page load
         * honours the new setting (extract_scripts drops <script> bodies when
         * disabled). */
        m_jsEnabled = cmd.b;
        if(!m_jsEnabled)
            resetJsVm();
        return true;

    case ECMD_EVAL:
        /* Embedder-supplied script, run in the page's global scope on this
         * thread where the VM lives (see jsEvalExternal). */
        jsEvalExternal(cmd.url);
        return true;

    case ECMD_SHUTDOWN:
        return false;   /* break the loop; engineTeardown runs on the way out */

    default:
        return true;
    }
}

/* Host portion of an absolute http(s) url (no port), for the per-host
 * certificate exception table and the interstitial copy. */
static std::string ewebUrlHost(const std::string& url)
{
    size_t s = url.find("://");
    if(s == std::string::npos) return std::string();
    s += 3;
    size_t e = s;
    while(e < url.size() && url[e] != '/' && url[e] != ':' &&
          url[e] != '?' && url[e] != '#') e++;
    return url.substr(s, e - s);
}

static std::string ewebHtmlEscape(const std::string& s)
{
    std::string o;
    for(size_t i = 0; i < s.size(); i++) {
        switch(s[i]) {
        case '&': o += "&amp;"; break;
        case '<': o += "&lt;"; break;
        case '>': o += "&gt;"; break;
        case '"': o += "&quot;"; break;
        default: o += s[i]; break;
        }
    }
    return o;
}

/* Chrome-style load-error interstitial: a failed main-document fetch used to
 * build an EMPTY document (pure white window, no explanation). Paint the
 * reason instead; for https failures offer the per-host certificate
 * exception ("continue anyway"), which engineNavigate turns into a
 * net.set_insecure call plus a reload of the original url. */
static std::string ewebLoadErrorPage(const std::string& url, const std::string& err,
                                     bool canProceed)
{
    std::string host = ewebUrlHost(url);
    if(host.empty()) host = url;
    std::string eh = ewebHtmlEscape(host);
    std::string eu = ewebHtmlEscape(url);
    std::string em = ewebHtmlEscape(err.empty() ? std::string("unknown error") : err);
    bool https = url.compare(0, 8, "https://") == 0;
    std::string h;
    h += "<!DOCTYPE html><html><head><meta charset=\"utf-8\">";
    h += "<title>" + (https ? eh + " is not trusted" : eh + " can't be reached") + "</title>";
    h += "<style>body{margin:0;background:#fff;color:#202124;"
         "font-family:-apple-system,Helvetica,Arial,sans-serif;}"
         ".wrap{max-width:600px;margin:80px auto;padding:0 24px;}"
         "h1{font-size:22px;font-weight:600;margin:0 0 16px;}"
         "p{font-size:14px;line-height:1.5;color:#5f6368;margin:0 0 12px;}"
         ".code{font-size:12px;color:#80868b;margin:0 0 24px;}"
         "a.btn{display:inline-block;padding:8px 16px;border-radius:4px;"
         "font-size:13px;text-decoration:none;margin:0 8px 8px 0;}"
         "a.safe{background:#1a73e8;color:#fff;}"
         "a.proceed{border:1px solid #dadce0;color:#1a73e8;}</style></head><body>";
    h += "<div class=\"wrap\">";
    if(https) {
        h += "<h1>Your connection is not private</h1>";
        h += "<p>The certificate for <b>" + eh + "</b> is not trusted (self-signed "
             "or unknown authority). Attackers might be trying to steal your "
             "information.</p>";
        h += "<p class=\"code\">ERR_CERT_AUTHORITY_INVALID \xc2\xb7 " + em + "</p>";
        h += "<a class=\"btn safe\" href=\"about:blank\">Back to safety</a>";
        if(canProceed)
            h += "<a class=\"btn proceed\" href=\"eweb-proceed:" + eu +
                 "\">Continue to " + eh + " (unsafe)</a>";
    } else {
        h += "<h1>This site can't be reached</h1>";
        h += "<p>The connection to <b>" + eh + "</b> failed.</p>";
        h += "<p class=\"code\">" + em + "</p>";
        h += "<a class=\"btn safe\" href=\"" + eu + "\">Reload</a>";
        h += "<a class=\"btn proceed\" href=\"about:blank\">Back to safety</a>";
    }
    h += "</div></body></html>";
    return h;
}

void EWebEngine::engineNavigate(const std::string& url)
{
    /* Certificate interstitial "continue anyway": remember the per-host
     * exception in the port, then navigate to the original https url. */
    if(url.compare(0, 13, "eweb-proceed:") == 0) {
        std::string orig = url.substr(13);
        if(m_port.net.set_insecure != NULL) {
            std::string host = ewebUrlHost(orig);
            if(!host.empty())
                m_port.net.set_insecure(m_port.net.ud, host.c_str(), 1);
        }
        engineNavigate(orig);
        return;
    }
    /* ENGINE-THREAD ONLY. Backs ECMD_NAVIGATE / ECMD_RELOAD and script-driven
     * navigation (jsRunPendingNavigation). Terminate the page being left:
     * drop every queued/landed download, then reset the build machine (which
     * frees the old page's VM, canvases, detached nodes and any half-built
     * doc), reset the scroll offset, point the SameSite initiator at the page
     * being left and queue the HTML fetch.
     *
     * The visible page (m_doc) is deliberately NOT freed here - it stays on
     * screen under the build overlay until BUILD_SWAP_DOC replaces it and
     * defers its deletion to a later loop iteration. */

    /* The build container's srcset/media selection reads m_dpr: refresh it
     * here too so embedders that load without a prior resize still pick the
     * right density candidates. */
    engineUpdateDpr();

    /* Same-document / blocked navigations must never tear the page down.
     * Angular's $sanitize rewrites untrusted anchor hrefs to "unsafe:<href>"
     * in the DOM; a real browser refuses to navigate those, and wx's tab bar
     * is full of such anchors - following one used to reset the logged-in VM
     * (and trip the vm_close teardown crash). A fragment-only change against
     * the current URL is a same-document navigation: no refetch, no teardown.
     * A reload passes the identical current URL string, so it still proceeds. */
    if(strncasecmp(url.c_str(), "unsafe:", 7) == 0) {
        EWEB_LOG("[ewebview] navigate blocked (angular-sanitized href) -> %.60s\n", url.c_str());
        return;
    }
    if(!url.empty() && url[0] == '#') {
        EWEB_LOG("[ewebview] fragment-only navigation ignored -> %.60s\n", url.c_str());
        return;
    }
    {
        std::string a = url.substr(0, url.find('#'));
        std::string b = m_currentHtmlUrl.substr(0, m_currentHtmlUrl.find('#'));
        if(!a.empty() && a == b && url != m_currentHtmlUrl) {
            EWEB_LOG("[ewebview] same-document fragment navigation ignored -> %.60s\n", url.c_str());
            return;
        }
    }
    {
        static int imgdbg9 = -1;
        if(imgdbg9 < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg9 = (e && e[0] == '1') ? 1 : 0; }
        if(imgdbg9)
            fprintf(stderr, "[IMGDBG] NAVIGATE -> %.80s t=%u\n", url.c_str(), (uint32_t)ticMs());
    }
    engineDropPendingWork();
    cleanupBuildResources();

    m_engineScrollX = 0;
    m_engineScrollY = 0;
    m_cacheValid = false;

    /* Alternate the build context so the new page's master stylesheet set
     * starts clean without disturbing the one the visible page is still
     * using. */
    m_buildTargetContext = (m_activeContext == &m_browser_context) ? &m_buildContext : &m_browser_context;
    m_buildTargetContext->master_css().clear();
    pthread_mutex_lock(&m_cssMediaMutex);
    m_cssMedia.clear();
    pthread_mutex_unlock(&m_cssMediaMutex);

    /* The page being left is the initiator of this navigation, which is what
     * SameSite is defined against; loadHtmlContent moves it on to the new
     * document once the HTML arrives. */
    setTaskPageUrl(m_currentHtmlUrl);

    EWebTask task;
    task.url = url;
    task.type = EWEB_TASK_HTML;
    task.loading = false;
    addTask(task);
    EWEB_LOG("[ewebview] engine navigate -> %s\n", url.c_str());
}

void EWebEngine::engineAbortBuild()
{
    /* ENGINE-THREAD ONLY. Interrupt the in-flight parse/style/layout/VM run
     * and discard the half-built page. requestBuildAbort() raises
     * m_buildAbort + the build container's short-circuit flag (so a call the
     * engine is nested in unwinds fast), and cleanupBuildResources() frees
     * the build doc/container/VM/canvases and returns the machine to
     * BUILD_IDLE.
     *
     * The visible page (m_doc) is left untouched, so a STOP keeps whatever is
     * already on screen. When nothing was in flight the abort flag stays
     * raised (cleanupBuildResources is skipped), which kills a late in-flight
     * fetch result that would otherwise restart the abandoned build. */
    requestBuildAbort();
    if(m_buildPhase != BUILD_IDLE || m_buildDoc != nullptr || m_buildContainer != nullptr) {
        cleanupBuildResources();
    }
}

void EWebEngine::engineDropPendingWork()
{
    {
        static int imgdbg8 = -1;
        if(imgdbg8 < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg8 = (e && e[0] == '1') ? 1 : 0; }
        if(imgdbg8) {
            pthread_mutex_lock(&m_resultMutex);
            int qsz = (int)m_resultQueue.size();
            pthread_mutex_unlock(&m_resultMutex);
            fprintf(stderr, "[IMGDBG] DROP pending-work q=%d phase=%d t=%u\n",
                qsz, (int)m_buildPhase, (uint32_t)ticMs());
        }
    }
    /* ENGINE-THREAD ONLY. Discard the downloads queued or already fetched for
     * the page being terminated:
     *   - empty the not-yet-started task queue, releasing a dropped
     *     stylesheet's m_pendingCss slot and seen-CSS entry so the visible
     *     doc's style walk does not stall behind sheets that will never
     *     arrive and a reload does not skip them as duplicates;
     *   - drop the result queue, freeing any decoded image surface the worker
     *     produced but the engine never mounted, so a stop does not leak the
     *     hand-off.
     * The in-flight fetches (loading==true, up to one per pool worker) cannot
     * be cancelled mid-transfer; their results still land and are processed,
     * so a stopped page keeps whatever already arrived. Both queues are
     * guarded by the mutexes shared with the workers. */
    pthread_mutex_lock(&m_taskMutex);
    for(size_t i = 0; i < m_taskQueue.size(); ) {
        if(!m_taskQueue[i].loading) {
            if(m_taskQueue[i].type == EWEB_TASK_CSS) {
                forgetCSS(m_taskQueue[i].url);
                if(m_pendingCss > 0)
                    m_pendingCss--;
            }
            m_taskQueue.erase(m_taskQueue.begin() + i);
        } else {
            ++i;
        }
    }
    pthread_mutex_unlock(&m_taskMutex);
    releaseScriptHold();

    pthread_mutex_lock(&m_resultMutex);
    for(size_t i = 0; i < m_resultQueue.size(); ++i) {
        /* A stylesheet that was fetched but never consumed still holds its
         * m_pendingCss slot (loadCSSContent releases it). Dropping the result
         * without releasing the slot left the count stuck above zero for the
         * rest of the session: every later first paint waited out
         * kFirstPaintCssWaitMs on a sheet that no longer existed. */
        if(m_resultQueue[i].type == EWEB_TASK_CSS) {
            forgetCSS(m_resultQueue[i].url);
            if(m_pendingCss > 0)
                m_pendingCss--;
        }
        if(m_resultQueue[i].image != nullptr) {
            m_port.gfx.surface_free(m_port.gfx.ud, m_resultQueue[i].image);
            m_resultQueue[i].image = nullptr;
        }
    }
    m_resultQueue.clear();
    pthread_mutex_unlock(&m_resultMutex);
}

void EWebEngine::engineTeardown()
{
    /* ENGINE-THREAD ONLY, runs once as the loop exits (ECMD_SHUTDOWN) or, if
     * the thread never came up, from the destructor. Free everything the
     * engine owns in an order that respects the back-references: downloads
     * first, then the VM/element handles (they point into the documents, so
     * they must die first), then the build and visible documents/containers,
     * then the deferred-delete pair, then the frame pool. An adopted frame
     * the embedder still holds is the embedder's problem - the public API
     * requires releasing adopted frames before ewebview_destroy(). */
    engineDropPendingWork();
    cleanupBuildResources();   /* frees VM, canvases, detached nodes, build doc */
    clearIframeCaches();       /* static frame renders belong to the old page */

    if(m_doc) { delete m_doc; m_doc = nullptr; }
    if(m_container) { delete m_container; m_container = nullptr; }
    if(m_pendingDeleteDoc) { delete m_pendingDeleteDoc; m_pendingDeleteDoc = nullptr; }
    if(m_pendingDeleteContainer) { delete m_pendingDeleteContainer; m_pendingDeleteContainer = nullptr; }

    engineFreeFramePool();
}

void EWebEngine::engineUpdateDpr()
{
    /* ENGINE-THREAD ONLY. The HAL has no dpr query, but a HiDPI port allocates
     * surface_new(w,h) at w*dpr x h*dpr DEVICE pixels while surface_dims keeps
     * reporting the logical size - so one probe surface reveals the ratio the
     * port rasterises at. A port without surface_pixels (or a 1x port) leaves
     * m_dpr at 1.0, numerically identical to the old fixed-resolution path. */
    if(m_port.gfx.surface_new == nullptr || m_port.gfx.surface_pixels == nullptr ||
       m_port.gfx.surface_dims == nullptr || m_port.gfx.surface_free == nullptr)
        return;
    eweb_surface_t* probe = m_port.gfx.surface_new(m_port.gfx.ud, 64, 64);
    if(probe == nullptr)
        return;
    int dw = 0, dh = 0, lw = 0, lh = 0;
    m_port.gfx.surface_pixels(m_port.gfx.ud, probe, &dw, &dh);
    m_port.gfx.surface_dims(m_port.gfx.ud, probe, &lw, &lh);
    m_port.gfx.surface_free(m_port.gfx.ud, probe);
    if(dw > 0 && lw > 0) {
        float r = (float)dw / (float)lw;
        if(r >= 0.5f && r <= 8.0f)
            m_dpr = r;
    }
}

void EWebEngine::engineEnsureFramePool()
{
    /* ENGINE-THREAD ONLY. Keep at least one viewport-sized surface in
     * m_freeFrames for engineRenderFrame to draw into, and drop any spare
     * whose size no longer matches the client (a stale buffer the embedder
     * returned after a resize). Guarded by m_uiMutex because the UI thread
     * returns buffers to m_freeFrames there (releaseFrame).
     * The buffer is kFrameOverscan logical px TALLER on each side so the
     * embedder can shift-blit during scroll without exposing a gap. */
    int w = m_clientWidth > 0 ? m_clientWidth : 1;
    int h = (m_clientHeight > 0 ? m_clientHeight : 1) + 2 * kFrameOverscan;
    pthread_mutex_lock(&m_uiMutex);
    for(size_t i = 0; i < m_freeFrames.size(); ) {
        eweb_surface_t* b = m_freeFrames[i];
        if(b == nullptr || surfaceW(b) != w || surfaceH(b) != h) {
            if(b) m_port.gfx.surface_free(m_port.gfx.ud, b);
            m_freeFrames.erase(m_freeFrames.begin() + i);
        } else {
            ++i;
        }
    }
    if(m_freeFrames.empty()) {
        eweb_surface_t* b = m_port.gfx.surface_new(m_port.gfx.ud, w, h);
        if(b != nullptr)
            m_freeFrames.push_back(b);
    }
    pthread_mutex_unlock(&m_uiMutex);
}

void EWebEngine::engineFreeFramePool()
{
    /* ENGINE-THREAD ONLY. Release the engine side of the pool: the free
     * spares, any frame awaiting UI adoption (m_pendingFrame) and the buffer
     * currently being drawn (m_pageCache, normally null outside a render).
     * Frames the embedder has already adopted are its own. The pending frame
     * is freed under m_uiMutex so a UI tick that reads it cannot race the
     * free. */
    pthread_mutex_lock(&m_uiMutex);
    for(size_t i = 0; i < m_freeFrames.size(); ++i) {
        if(m_freeFrames[i] != nullptr)
            m_port.gfx.surface_free(m_port.gfx.ud, m_freeFrames[i]);
    }
    m_freeFrames.clear();
    if(m_pendingFrame != nullptr) {
        m_port.gfx.surface_free(m_port.gfx.ud, m_pendingFrame);
        m_pendingFrame = nullptr;
    }
    pthread_mutex_unlock(&m_uiMutex);
    if(m_pageCache != nullptr) {
        m_port.gfx.surface_free(m_port.gfx.ud, m_pageCache);
        m_pageCache = nullptr;
    }
    m_cacheValid = false;
}

void EWebEngine::engineRenderFrame(bool full)
{
    /* ENGINE-THREAD ONLY. Rasterize the visible doc into a pool surface at
     * the current engine scroll offset and post it to the UI as EUET_FRAME.
     * Skips while a previous frame still awaits adoption (m_pendingFrame !=
     * null) - natural back-pressure so a fast script/scroll cannot outrun the
     * display or grow the pool. `full` is currently always true: pool buffers
     * are recycled and hold a stale page, so every draw covers the whole
     * viewport; the embedder's blit-shift covers the interim during a
     * scroll. */
    (void)full;
    if(m_doc == nullptr)
        return;

    pthread_mutex_lock(&m_uiMutex);
    bool pending = (m_pendingFrame != nullptr);
    pthread_mutex_unlock(&m_uiMutex);
    if(pending) {
        return;   /* UI has not adopted the last frame yet */
    }

    /* Committing a frame must never paint a tree whose layout is still pending.
     * The paint walk dereferences every stacking context's m_positioned - a
     * list of raw, non-owning element pointers that only fetch_positioned()
     * (inside render()) rebuilds. A script can detach positioned elements
     * mid-tick (React's hydration-recovery root re-render does exactly this
     * inside jsPollTimers): removeChild unlinks them and jsMarkLayoutDirty sets
     * m_needsLayout + m_contentDirty, but the debounced re-layout in
     * applyPendingLayoutUpdates() has not run yet, so m_positioned still points
     * at elements no longer in the tree and this tick's rasterization walks
     * them -> SIGSEGV. Apply the pending layout FIRST so fetch_positioned()
     * rebuilds m_positioned against the live tree (and width()/height() below
     * are current). jsProgressiveFlush() already renders before it draws; this
     * closes the engine-loop draw path the same way. */
    if(m_needsLayout) {
        m_doc->render(m_clientWidth);
        m_needsLayout = false;
        m_layoutDirtyAt = 0;
        m_layoutDirtySince = 0;
    }

    engineEnsureFramePool();

    pthread_mutex_lock(&m_uiMutex);
    eweb_surface_t* buf = nullptr;
    if(!m_freeFrames.empty()) {
        buf = m_freeFrames.back();
        m_freeFrames.pop_back();
    }
    pthread_mutex_unlock(&m_uiMutex);
    if(buf == nullptr)
        return;   /* allocation failed; try again next iteration */

    m_pageCache = buf;
    int docW = m_doc->width();
    int docH = m_doc->height();
    clampScrollLocked(docW, docH);
    drawPageToCacheLocked(0, surfaceH(buf));
    m_pageCache = nullptr;

    m_cacheScrollX = m_engineScrollX;
    m_cacheScrollY = m_engineScrollY;
    m_cacheValid = true;
    m_contentDirty = false;
    m_contentDirtySince = 0;

    pthread_mutex_lock(&m_uiMutex);
    m_pendingFrame = buf;
    m_pendingFrameX = m_engineScrollX;
    m_pendingFrameY = m_engineScrollY;
    m_pendingDocW = docW;
    m_pendingDocH = docH;
    pthread_mutex_unlock(&m_uiMutex);

    EWebUiEvent ev;
    ev.kind = EUET_FRAME;
    ev.x = m_engineScrollX;
    ev.y = m_engineScrollY;
    ev.w = docW;
    ev.h = docH;
    postUiEvent(ev);
}

/* ==================================================================
 * UI thread: the other end of the engine->UI channel + frame recycling.
 * ================================================================== */

void EWebEngine::setListener(const eweb_listener_t* listener)
{
    /* UI-THREAD (ewebview_set_listener). Copy under the narrow UI mutex;
     * tick() snapshots it the same way, so a listener swapped mid-tick takes
     * effect on the next tick and never mid-callback. */
    pthread_mutex_lock(&m_uiMutex);
    if(listener != nullptr)
        m_listener = *listener;
    else
        eweb_listener_init(&m_listener);
    pthread_mutex_unlock(&m_uiMutex);
}

void EWebEngine::tick()
{
    /* UI-THREAD ONLY (ewebview_tick). Consume the engine->UI queue. Move the
     * whole queue out under the narrow mutex (so the engine is never blocked
     * appending while we process) and snapshot the listener, then fire each
     * callback OUTSIDE the lock: the listener runs embedding-app code that
     * may call back into the engine (e.g. load -> postCommand), which must
     * not deadlock on m_uiMutex. This is the ONLY place the embedder is
     * called back, so every listener hook fires on the UI thread.
     * (The minimal deque has no swap(): copy out, then clear - the queue
     * holds a handful of small events per tick, so the copy is cheap.) */
    std::deque<EWebUiEvent> events;
    eweb_listener_t listener;
    pthread_mutex_lock(&m_uiMutex);
    events = m_uiQueue;
    m_uiQueue.clear();
    listener = m_listener;
    pthread_mutex_unlock(&m_uiMutex);

    for(size_t i = 0; i < events.size(); ++i) {
        const EWebUiEvent& ev = events[i];
        switch(ev.kind) {
        case EUET_FRAME: {
            /* Adopt the freshly rendered surface (m_pendingFrame); its offset
             * and geometry are mirrored in the event. Ownership passes to the
             * listener; with no on_frame hook the surface goes straight back
             * to the pool so the engine is not starved. */
            pthread_mutex_lock(&m_uiMutex);
            eweb_surface_t* frame = m_pendingFrame;
            m_pendingFrame = nullptr;
            pthread_mutex_unlock(&m_uiMutex);
            if(frame == nullptr)
                break;   /* stale event (a resize freed it engine-side) */
            if(listener.on_frame != nullptr)
                listener.on_frame(listener.ud, frame, ev.x, ev.y, ev.w, ev.h);
            else
                releaseFrame(frame);
            /* Wake the engine so it can render the next frame immediately
             * rather than waiting out its blocked-on-adopt park. A signal
             * with no mutex held is safe here; a missed wake is covered by
             * the engine's bounded timedwait. */
            pthread_cond_signal(&m_cmdCond);
            break;
        }
        case EUET_SCROLL_CLAMP:
            /* Engine-authoritative scroll (page swap -> 0, window.scrollTo,
             * or a script run end). */
            if(listener.on_scroll != nullptr)
                listener.on_scroll(listener.ud, ev.x, ev.y, ev.w, ev.h);
            break;
        case EUET_URL:
            /* The visible page's URL changed. Mirror it for
             * ewebview_get_url() and fire the hook. */
            m_uiCurrentUrl = ev.text;
            if(listener.on_url != nullptr)
                listener.on_url(listener.ud, ev.text.c_str());
            break;
        case EUET_BUILD_STATUS:
            /* Build status text + progress; ev.w is the build-overlay flag. */
            if(listener.on_status != nullptr)
                listener.on_status(listener.ud, ev.text.c_str(), ev.progress);
            if(listener.on_build_status != nullptr)
                listener.on_build_status(listener.ud, ev.text.c_str(), ev.progress, ev.w != 0);
            break;
        case EUET_TITLE:
            if(listener.on_title != nullptr)
                listener.on_title(listener.ud, ev.text.c_str());
            break;
        case EUET_DIALOG:
            /* alert()/confirm()/prompt() text, surfaced non-blocking (the
             * engine never waits on a modal; the bridge keeps its
             * default/cancel reply). */
            if(listener.on_dialog != nullptr)
                listener.on_dialog(listener.ud, ev.text.c_str());
            break;
        case EUET_TASK_START:
            if(listener.on_task_start != nullptr)
                listener.on_task_start(listener.ud, ev.task.url.c_str(), ev.task.type);
            break;
        case EUET_TASK_END:
            if(listener.on_task_end != nullptr)
                listener.on_task_end(listener.ud, ev.task.url.c_str(), ev.task.type);
            break;
        case EUET_TASK_FAILED:
            if(listener.on_task_failed != nullptr)
                listener.on_task_failed(listener.ud, ev.task.url.c_str(), ev.task.type);
            break;
        case EUET_TASKS_END:
            if(listener.on_tasks_end != nullptr)
                listener.on_tasks_end(listener.ud);
            break;
        default:
            break;
        }
    }
}

void EWebEngine::releaseFrame(eweb_surface_t* frame)
{
    /* UI-THREAD ONLY (ewebview_release_frame). Return an adopted frame to the
     * pool. No size check here: the gfx table is engine-thread-only per the
     * HAL contract, and engineEnsureFramePool() revalidates every pooled
     * buffer against the current viewport size (surface_dims) before reuse,
     * so a stale-sized return is dropped there instead. */
    if(frame == nullptr)
        return;
    pthread_mutex_lock(&m_uiMutex);
    m_freeFrames.push_back(frame);
    pthread_mutex_unlock(&m_uiMutex);
    /* Wake the engine out of a possible blocked-on-adopt park. */
    pthread_cond_signal(&m_cmdCond);
}

/* ==================================================================
 * Embedder entry points (UI thread). Each just queues a command (or, for
 * setDefaultCSS, sets a field) and returns immediately - the window never
 * blocks on a fetch/parse.
 * ================================================================== */

void EWebEngine::setViewport(int w, int h)
{
    EWebCmd cmd;
    cmd.kind = ECMD_RESIZE;
    cmd.x = w;
    cmd.y = h;
    postCommand(cmd);
}

void EWebEngine::setDefaultCSS(const char* url)
{
    /* Direct setter (not a command): call it before the first load, while the
     * engine is still parked, exactly like the original widget API. */
    m_defaultCSSUrl = EWebContainer::normalizeURL(&m_port, url != nullptr ? url : "", "");
}

void EWebEngine::setJSEnabled(bool enabled)
{
    EWebCmd cmd;
    cmd.kind = ECMD_SET_JS;
    cmd.b = enabled;
    postCommand(cmd);
}

void EWebEngine::load(const char* url)
{
    /* Posts ECMD_NAVIGATE and returns immediately; the engine aborts + cleans
     * up any in-flight page and starts the new load in its own context (see
     * engineNavigate). */
    if(url == nullptr || url[0] == 0)
        return;
    EWEB_LOG("[ewebview] queue html: %s\n", url);
    EWebCmd cmd;
    cmd.kind = ECMD_NAVIGATE;
    cmd.url = url;
    postCommand(cmd);
}

void EWebEngine::stop()
{
    /* It must never reach into engine state or block on a fetch/parse, so it
     * only posts ECMD_STOP and returns. The engine performs the actual
     * cleanup in its own context; postCommand() also raises the volatile
     * m_buildAbort so a long parse/script run unwinds at once. */
    EWebCmd cmd;
    cmd.kind = ECMD_STOP;
    postCommand(cmd);
}

void EWebEngine::reload()
{
    EWebCmd cmd;
    cmd.kind = ECMD_RELOAD;
    postCommand(cmd);
}

void EWebEngine::evalJS(const char* js)
{
    /* Asynchronous like the input gestures: queue the script and let the
     * engine thread run it between page tasks. */
    if(js == nullptr || js[0] == 0)
        return;
    EWebCmd cmd;
    cmd.kind = ECMD_EVAL;
    cmd.url = js;
    postCommand(cmd);
}

void EWebEngine::scrollTo(int x, int y)
{
    /* The embedder has already clamped (x,y) to the last-known doc geometry
     * and moved its own live offset; the engine adopts it as the
     * authoritative offset, re-renders the exposed strip and fires the page's
     * scroll handlers. */
    EWebCmd cmd;
    cmd.kind = ECMD_SCROLL;
    cmd.x = x;
    cmd.y = y;
    postCommand(cmd);
}

void EWebEngine::postInput(const eweb_event_t& ev)
{
    /* Asynchronous: the UI never blocks on the page's verdict, so a heavy
     * handler cannot freeze the window. */
    EWebCmd cmd;
    cmd.kind = ECMD_INPUT;
    cmd.ev = ev;
    cmd.x = ev.cx;
    cmd.y = ev.cy;
    postCommand(cmd);
}

void EWebEngine::postKey(const eweb_key_event_t& ev)
{
    /* Asynchronous, exactly like postInput: queue the gesture and let the
     * engine thread dispatch the DOM key events + default action there. */
    EWebCmd cmd;
    cmd.kind = ECMD_KEY;
    cmd.kev = ev;
    postCommand(cmd);
}

void EWebEngine::handleKeyDefault(const eweb_key_event_t& kev, const char* domKey, unsigned mods)
{
    /* ENGINE-THREAD ONLY. The built-in response to a key the page did not
     * cancel: Tab focus traversal, arrow-key navigation of an open <select>,
     * text editing on the focused field, Space/Enter activation of a focused
     * control, and page scrolling when nothing editable has focus. */
    (void)domKey; (void)mods;
    const bool shift = (kev.mods & EWEB_MOD_SHIFT) != 0;
    const bool ctrl  = (kev.mods & EWEB_MOD_CTRL)  != 0;
    const bool alt   = (kev.mods & EWEB_MOD_ALT)   != 0;
    /* Space reaches the engine either as EWEB_KEY_SPACE or - from the IME /
     * SDL_TEXTINPUT path, which is how the real frontend delivers a printable
     * key - as a CHAR carrying " ". Treat both as the space key for control
     * activation and page scrolling (a focused text field inserts it instead,
     * handled in its own branch below). */
    const bool space = (kev.key == EWEB_KEY_SPACE) ||
                       (kev.key == EWEB_KEY_CHAR && kev.text[0] == ' ' && kev.text[1] == 0);

    /* Tab / Shift+Tab cycles focus regardless of what currently has it. */
    if(kev.key == EWEB_KEY_TAB) { focusNext(shift); return; }

    /* An open <select> popup captures the keyboard until it is chosen/closed. */
    if(m_openSelect != nullptr) {
        eweb_el_input* sel = (eweb_el_input*)m_openSelect;
        switch(kev.key) {
        case EWEB_KEY_UP:   sel->moveOption(-1); markContentDirty(); return;
        case EWEB_KEY_DOWN: sel->moveOption(+1); markContentDirty(); return;
        case EWEB_KEY_ENTER:
            sel->chooseActiveOption();
            m_openSelect = nullptr;
            fireWidgetEvent((litehtml::element*)sel, "input");
            fireWidgetEvent((litehtml::element*)sel, "change");
            markContentDirty();
            return;
        case EWEB_KEY_ESCAPE:
            sel->toggleDropdown();   /* closes */
            m_openSelect = nullptr;
            markContentDirty();
            return;
        default: break;
        }
        if(space) {
            sel->chooseActiveOption();
            m_openSelect = nullptr;
            fireWidgetEvent((litehtml::element*)sel, "input");
            fireWidgetEvent((litehtml::element*)sel, "change");
            markContentDirty();
            return;
        }
    }

    litehtml::element* focusEl = (litehtml::element*)m_focusElement;
    eweb_el_input* w = (focusEl != nullptr) ? (eweb_el_input*)widgetAt(focusEl) : nullptr;

    /* contenteditable editing host: the script-side editing model owns the
     * caret and the DOM mutations (EWebEditingJs.h); the engine only forwards
     * the key and fires `input` when the content changed. */
    if(w == nullptr && focusEl != nullptr && editableHostOf(focusEl) == focusEl) {
        const bool meta = (kev.mods & EWEB_MOD_META) != 0;
        auto ceChord = [&](char c) {
            return ctrl && !alt && !meta &&
                (kev.key == c || kev.key == c - 32 ||
                 (kev.key == EWEB_KEY_CHAR &&
                  (kev.text[0] == c || kev.text[0] == c - 32)));
        };
        const char* op = nullptr;
        const char* txt = "";
        if(ceChord('a')) op = "selall";
        else if(ceChord('v')) {
            if(m_port.sys.clipboard_get != nullptr) {
                char* clip = m_port.sys.clipboard_get(m_port.sys.ud);
                if(clip != nullptr) {
                    if(jsEditableCommand(focusEl, "text", clip))
                        fireWidgetEvent(focusEl, "input");
                    free(clip);   /* port contract: core releases it */
                    markContentDirty();
                    m_caretDirty = true;
                }
            }
            return;
        }
        else switch(kev.key) {
        case EWEB_KEY_CHAR:
            if(!ctrl && !alt && !meta) { op = "text"; txt = kev.text; }
            break;
        case EWEB_KEY_BACKSPACE: op = "back";  break;
        case EWEB_KEY_DELETE:    op = "del";   break;
        case EWEB_KEY_LEFT:      op = "left";  break;
        case EWEB_KEY_RIGHT:     op = "right"; break;
        case EWEB_KEY_HOME:      op = "home";  break;
        case EWEB_KEY_END:       op = "end";   break;
        case EWEB_KEY_ENTER:     op = "enter"; break;
        default: break;
        }
        if(op != nullptr) {
            litehtml::element* before = (litehtml::element*)m_focusElement;
            if(jsEditableCommand(focusEl, op, txt) &&
                    (litehtml::element*)m_focusElement == before)
                fireWidgetEvent(focusEl, "input");
            markContentDirty();
            m_caretDirty = true;
        }
        return;
    }

    /* Text editing on the focused field. */
    if(w != nullptr && w->isTextEditing()) {
        /* Ctrl+A arrives as the physical 'a' with CTRL from the frontend, or as
         * a CHAR "a" with CTRL from the injector; TEXTINPUT is suppressed for
         * command chords on the real path. */
        const bool ctrlA = ctrl && !alt &&
            (kev.key == 'a' || kev.key == 'A' ||
             (kev.key == EWEB_KEY_CHAR && (kev.text[0] == 'a' || kev.text[0] == 'A')));
        if(ctrlA) { w->selectAll(); markContentDirty(); return; }
        /* Ctrl+C / Ctrl+X / Ctrl+V ride the port's system clipboard
         * (sys.clipboard_set / sys.clipboard_get; OPTIONAL tables, so a port
         * without them leaves the chords inert). Like Ctrl+A they arrive as
         * the physical key with CTRL, or as a CHAR with CTRL from injection. */
        auto chord = [&](char c) {
            return ctrl && !alt &&
                (kev.key == c || kev.key == c - 32 ||
                 (kev.key == EWEB_KEY_CHAR &&
                  (kev.text[0] == c || kev.text[0] == c - 32)));
        };
        if(chord('c') || chord('x')) {
            if(m_port.sys.clipboard_set != nullptr) {
                std::string sel = w->selectedText();
                if(!sel.empty())
                    m_port.sys.clipboard_set(m_port.sys.ud, sel.c_str());
            }
            if(chord('x')) {
                w->deleteSelection();
                fireWidgetEvent(focusEl, "input");
                markContentDirty();
            }
            return;
        }
        if(chord('v')) {
            if(m_port.sys.clipboard_get != nullptr) {
                char* txt = m_port.sys.clipboard_get(m_port.sys.ud);
                if(txt != nullptr) {
                    w->insertText(txt);   /* replaces an active selection */
                    free(txt);            /* port contract: core releases it */
                    fireWidgetEvent(focusEl, "input");
                    markContentDirty();
                }
            }
            return;
        }
        bool edited = true;
        switch(kev.key) {
        case EWEB_KEY_CHAR:
            if(ctrl || alt) edited = false;   /* a shortcut chord, not text */
            else w->insertText(kev.text);
            break;
        case EWEB_KEY_BACKSPACE: w->deleteBack();    break;
        case EWEB_KEY_DELETE:    w->deleteForward(); break;
        case EWEB_KEY_LEFT:      w->moveCaret(-1, shift); edited = false; break;
        case EWEB_KEY_RIGHT:     w->moveCaret(+1, shift); edited = false; break;
        case EWEB_KEY_HOME:      w->moveCaret(-2, shift); edited = false; break;
        case EWEB_KEY_END:       w->moveCaret(+2, shift); edited = false; break;
        case EWEB_KEY_ENTER:
            if(w->inputType() == EWEB_INPUT_TEXTAREA) w->insertText("\n");
            else { submitForm(focusEl); return; }
            break;
        default: edited = false; break;
        }
        if(edited) fireWidgetEvent(focusEl, "input");
        markContentDirty();
        return;
    }

    /* Non-text form controls: Space/Enter activate, arrows adjust. */
    if(w != nullptr) {
        switch(w->inputType()) {
        case EWEB_INPUT_CHECKBOX:
            if(space) {
                w->keyActivate();
                fireWidgetEvent(focusEl, "input");
                fireWidgetEvent(focusEl, "change");
                markContentDirty(); return;
            }
            break;
        case EWEB_INPUT_RADIO:
            if(space && !w->isChecked()) {
                w->setChecked(true);
                clearRadioSiblings(w);
                fireWidgetEvent(focusEl, "input");
                fireWidgetEvent(focusEl, "change");
                markContentDirty(); return;
            }
            break;
        case EWEB_INPUT_SELECT:
            if(space || kev.key == EWEB_KEY_ENTER) {
                w->keyActivate();   /* opens the popup */
                m_openSelect = w->isDropdownOpen() ? (void*)w : nullptr;
                markContentDirty(); return;
            }
            if(kev.key == EWEB_KEY_UP || kev.key == EWEB_KEY_LEFT) {
                w->stepSelectedOption(-1);
                fireWidgetEvent(focusEl, "input");
                fireWidgetEvent(focusEl, "change");
                markContentDirty(); return;
            }
            if(kev.key == EWEB_KEY_DOWN || kev.key == EWEB_KEY_RIGHT) {
                w->stepSelectedOption(+1);
                fireWidgetEvent(focusEl, "input");
                fireWidgetEvent(focusEl, "change");
                markContentDirty(); return;
            }
            break;
        case EWEB_INPUT_RANGE:
            if(kev.key == EWEB_KEY_LEFT || kev.key == EWEB_KEY_DOWN) {
                w->stepRange(-1); fireWidgetEvent(focusEl, "input");
                markContentDirty(); return;
            }
            if(kev.key == EWEB_KEY_RIGHT || kev.key == EWEB_KEY_UP) {
                w->stepRange(+1); fireWidgetEvent(focusEl, "input");
                markContentDirty(); return;
            }
            break;
        case EWEB_INPUT_BUTTON:
            if(space || kev.key == EWEB_KEY_ENTER) {
                /* Keyboard activation fires a click, then the native action. */
                if(jsDispatchCancelableEvent(focusEl, "click", true))
                    activateWidget(w, 0, 0);
                return;
            }
            break;
        default: break;
        }
    }

    /* Escape drops focus (and any text selection). */
    if(kev.key == EWEB_KEY_ESCAPE) { clearFocus(); return; }

    /* Nothing editable focused: arrows / space / page keys scroll the document,
     * matching the browser default the embedder's wheel gesture also drives. */
    const int line = 24;
    const int page = (m_clientHeight > line) ? (m_clientHeight - line) : line;
    switch(kev.key) {
    case EWEB_KEY_DOWN:     scrollByKey(0, line);  return;
    case EWEB_KEY_UP:       scrollByKey(0, -line); return;
    case EWEB_KEY_RIGHT:    scrollByKey(line, 0);  return;
    case EWEB_KEY_LEFT:     scrollByKey(-line, 0); return;
    case EWEB_KEY_PAGEDOWN: scrollByKey(0, page);  return;
    case EWEB_KEY_PAGEUP:   scrollByKey(0, -page); return;
    case EWEB_KEY_HOME:     scrollByKey(0, -m_engineScrollY); return;
    case EWEB_KEY_END:      scrollByKey(0, m_doc ? m_doc->height() : 0); return;
    default: break;
    }
    if(space) { scrollByKey(0, shift ? -page : page); return; }
}

/* contenteditable="false" (any ASCII case) opts a subtree out of editing;
 * every other value - including the empty string - means editable. */
static bool ceAttrIsFalse(const litehtml::tchar_t* v)
{
    const char* f = "false";
    int i = 0;
    for(; v[i] != 0 && f[i] != 0; ++i) {
        litehtml::tchar_t c = v[i];
        if(c >= 'A' && c <= 'Z') c = (litehtml::tchar_t)(c + 32);
        if(c != f[i]) return false;
    }
    return v[i] == 0 && f[i] == 0;
}

/* Collect the focusable elements (form widgets + <a href> + contenteditable
 * hosts) under `e` in document order. Widgets are recognised through the
 * litehtml hook so a disabled/hidden control is skipped; anchors are matched
 * by tag + href. */
static void collectFocusable(litehtml::element* e, std::vector<litehtml::element*>& out)
{
    if(e == nullptr) return;
    void* w = e->eweb_form_widget();
    if(w != nullptr) {
        if(((eweb_el_input*)w)->isFocusable()) out.push_back(e);
    } else {
        const litehtml::tchar_t* tag = e->get_tagName();
        const litehtml::tchar_t* href = e->get_attr("href", nullptr);
        if(tag != nullptr && tag[0] == 'a' && tag[1] == 0 &&
                href != nullptr && href[0] != 0)
            out.push_back(e);
        const litehtml::tchar_t* ce = e->get_attr("contenteditable", nullptr);
        if(ce != nullptr && !ceAttrIsFalse(ce)) out.push_back(e);
    }
    size_t n = e->get_children_count();
    for(size_t i = 0; i < n; ++i) {
        litehtml::element::ptr c = e->get_child((int)i);
        collectFocusable(c, out);
    }
}

void* EWebEngine::widgetAt(litehtml::element* el) const
{
    /* Walk the hit element and its ancestors: a click on a <button>'s text
     * child must still resolve to the control. */
    for(litehtml::element* e = el; e != nullptr; e = e->parent()) {
        void* w = e->eweb_form_widget();
        if(w != nullptr) return w;
    }
    return nullptr;
}

litehtml::element* EWebEngine::hitElementAt(int cx, int cy)
{
    /* The hit tester works in unscrolled document coordinates, so add the
     * engine's scroll offsets; the client pair stays as-is for position:fixed. */
    litehtml::document* doc = jsActiveDoc();
    if(doc == nullptr) return nullptr;
    litehtml::element::ptr root = doc->root();
    if(root == nullptr) return nullptr;
    /* Note the scroll so position:sticky boxes hit-test where they are pinned. */
    doc->set_hit_scroll(m_engineScrollX, m_engineScrollY);
    litehtml::element::ptr t =
        root->get_element_by_point(cx + m_engineScrollX, cy + m_engineScrollY, cx, cy);
    return t;
}

litehtml::element* EWebEngine::focusableAt(litehtml::element* el) const
{
    for(litehtml::element* e = el; e != nullptr; e = e->parent()) {
        void* w = e->eweb_form_widget();
        if(w != nullptr)
            return ((eweb_el_input*)w)->isFocusable() ? e : nullptr;
        const litehtml::tchar_t* tag = e->get_tagName();
        const litehtml::tchar_t* href = e->get_attr("href", nullptr);
        if(tag != nullptr && tag[0] == 'a' && tag[1] == 0 &&
                href != nullptr && href[0] != 0)
            return e;
        const litehtml::tchar_t* ce = e->get_attr("contenteditable", nullptr);
        if(ce != nullptr)
            return ceAttrIsFalse(ce) ? nullptr : e;
    }
    return nullptr;
}

litehtml::element* EWebEngine::editableHostOf(litehtml::element* el)
{
    /* The editing host is the nearest ancestor-or-self carrying a
     * contenteditable attribute; an explicit "false" makes the subtree
     * non-editable even when a higher ancestor is editable. */
    for(litehtml::element* e = el; e != nullptr; e = e->parent()) {
        const litehtml::tchar_t* ce = e->get_attr("contenteditable", nullptr);
        if(ce != nullptr)
            return ceAttrIsFalse(ce) ? nullptr : e;
    }
    return nullptr;
}

bool EWebEngine::applyPseudoClassChain(litehtml::element* el, const char* name, bool add)
{
    /* ENGINE-THREAD ONLY. Toggle a runtime pseudo-class on `el` and every
     * ancestor, then re-run the cascade so :hover/:focus/:focus-within rules
     * that just started or stopped matching take effect. litehtml exposes
     * set_pseudo_class() on element; find_styles_changes() on the document
     * root walks the whole tree re-evaluating used selectors and calls
     * refresh_styles()/parse_styles() on any element whose match state
     * flipped. Returns true when at least one element's pseudo-class list
     * actually changed (so callers can skip the restyle walk on no-ops). */
    if(el == nullptr || name == nullptr || name[0] == 0) return false;
    litehtml::document* doc = jsActiveDoc();
    if(doc == nullptr) return false;

    bool changed = false;
    int guard = 0;
    for(litehtml::element* cur = el; cur != nullptr && guard++ < 256; cur = cur->parent()) {
        if(cur->set_pseudo_class(name, add)) changed = true;
    }
    if(getenv("EWEB_HOVERDBG") != nullptr) {
        fprintf(stderr, "[hoverdbg] applyPseudoClassChain name=%s add=%d el=%s changed=%d\n",
                name, (int)add, el != nullptr ? el->get_tagName() : "(null)", (int)changed);
    }
    if(!changed) return false;

    litehtml::element::ptr root = doc->root();
    if(root != nullptr) {
        litehtml::position::vector redraw_boxes;
        /* A flipped pseudo-class changes computed style without any DOM or
         * layout mutation, so nothing else schedules a repaint: a pure-CSS
         * :hover/:focus rule would restyle the tree but keep presenting the
         * stale raster until an unrelated dirty tick. Mark the content dirty
         * whenever the restyle walk actually changed an element. */
        bool restyled = root->find_styles_changes(redraw_boxes, 0, 0);
        if(getenv("EWEB_HOVERDBG") != nullptr) {
            fprintf(stderr, "[hoverdbg]   restyled=%d boxes=%zu\n", (int)restyled, redraw_boxes.size());
        }
        if(restyled)
            markContentDirty();
    }
    return true;
}

void EWebEngine::setFocus(litehtml::element* el)
{
    /* ENGINE-THREAD ONLY. Move keyboard focus, firing blur/focusout on the old
     * element and focus/focusin on the new one (the DOM order: the outgoing
     * element loses focus first). focus/blur do not bubble; focusin/focusout
     * do. The widget's own focus flag drives the caret / focus ring in draw(). */
    litehtml::element* old = (litehtml::element*)m_focusElement;
    if(old == el) return;

    /* EWEB_FOCUSDBG: trace every focus move (tag#id) to pin down focus
     * stealers on live pages (headless forensics). */
    if(getenv("EWEB_FOCUSDBG") != nullptr) {
        char bo[96], bn[96];
        const char* t = old != nullptr ? old->get_tagName() : nullptr;
        const char* id = old != nullptr ? old->get_attr("id", nullptr) : nullptr;
        snprintf(bo, sizeof(bo), "%s#%s",
                 old == nullptr ? "(none)" : ((t != nullptr && t[0] != 0) ? t : "(text)"),
                 (id != nullptr && id[0] != 0) ? id : "-");
        t = el != nullptr ? el->get_tagName() : nullptr;
        id = el != nullptr ? el->get_attr("id", nullptr) : nullptr;
        snprintf(bn, sizeof(bn), "%s#%s",
                 el == nullptr ? "(none)" : ((t != nullptr && t[0] != 0) ? t : "(text)"),
                 (id != nullptr && id[0] != 0) ? id : "-");
        fprintf(stderr, "[focusdbg] setFocus %s -> %s\n", bo, bn);
        if(el != nullptr) {
            litehtml::position p = el->get_placement();
            fprintf(stderr, "[focusdbg]   new rect=%d,%d %dx%d display=%d\n",
                    p.x, p.y, p.width, p.height, (int)el->get_display());
        }
    }

    if(old != nullptr) {
        void* w = widgetAt(old);
        if(w != nullptr) ((eweb_el_input*)w)->setFocused(false);
        jsDispatchSimpleEvent(old, "blur", false);
        jsDispatchSimpleEvent(old, "focusout", true);
    }
    m_focusElement = (void*)el;
    /* The painted caret belongs to the focused editable host: leaving one
     * drops the bar, entering one refreshes it on the next paint. */
    m_caretValid = false;
    m_caretDirty = true;
    if(el != nullptr) {
        void* w = widgetAt(el);
        if(w != nullptr) ((eweb_el_input*)w)->setFocused(true);
        jsDispatchSimpleEvent(el, "focus", false);
        jsDispatchSimpleEvent(el, "focusin", true);
        /* A focused editing host gets a caret through the script-side editing
         * model (EWebEditingJs.h) so page handlers that read the selection on
         * focus already see one. */
        if(editableHostOf(el) == el) jsEditableCommand(el, "focus", "");
    }
    /* Toggle the CSS :focus pseudo-class on both chains so pages that style
     * :focus / :focus-visible / :focus-within actually see the state change.
     * applyPseudoClassChain() also re-runs the cascade, so no explicit restyle
     * is needed here. Order matters: clear the old first so overlapping
     * ancestors don't briefly lose :focus-within. */
    applyPseudoClassChain(old, "focus", false);
    applyPseudoClassChain(el, "focus", true);
    /* Repaint so the caret / focus ring appears or disappears. */
    markContentDirty();
}

void EWebEngine::clearFocus()
{
    setFocus(nullptr);
}

void EWebEngine::focusNext(bool reverse)
{
    /* ENGINE-THREAD ONLY (Tab / Shift+Tab). Cycle through the focusable
     * elements in document order, wrapping at the ends. With nothing focused
     * the first (or last, when reversing) focusable takes focus. */
    litehtml::document* doc = jsActiveDoc();
    if(doc == nullptr) return;
    litehtml::element::ptr root = doc->root();
    if(root == nullptr) return;
    std::vector<litehtml::element*> list;
    collectFocusable(root, list);
    if(list.empty()) { clearFocus(); return; }

    litehtml::element* cur = (litehtml::element*)m_focusElement;
    int idx = -1;
    for(size_t i = 0; i < list.size(); ++i)
        if(list[i] == cur) { idx = (int)i; break; }

    int n = (int)list.size();
    int next;
    if(idx < 0)      next = reverse ? n - 1 : 0;
    else if(reverse) next = (idx - 1 + n) % n;
    else             next = (idx + 1) % n;
    setFocus(list[next]);
}

void EWebEngine::fireWidgetEvent(litehtml::element* el, const char* type)
{
    /* input/change bubble and are not cancelable (matching the DOM), so the
     * simple dispatch is exactly right. */
    jsDispatchSimpleEvent(el, type, true);
}

void EWebEngine::clearRadioSiblings(void* widget)
{
    /* A radio button belongs to the group of same-name radios in its tree; turn
     * the others off so only the newly-checked one stays selected. */
    if(widget == nullptr) return;
    eweb_el_input* w = (eweb_el_input*)widget;
    litehtml::element* wel = (litehtml::element*)w;
    const litehtml::tchar_t* name = wel->get_attr(_t("name"));
    if(name == nullptr || name[0] == 0) return;   /* unnamed radios form no group */
    litehtml::document* doc = jsActiveDoc();
    if(doc == nullptr) return;
    std::vector<eweb_el_input*> all;
    collectWidgets(doc->root(), all);
    for(size_t i = 0; i < all.size(); ++i) {
        eweb_el_input* o = all[i];
        if(o == w || o->inputType() != EWEB_INPUT_RADIO) continue;
        const litehtml::tchar_t* on = ((litehtml::element*)o)->get_attr(_t("name"));
        if(on != nullptr && !t_strcasecmp(on, name)) o->setChecked(false);
    }
}

void EWebEngine::activateWidget(void* widget, int localX, int localY)
{
    /* ENGINE-THREAD ONLY. The native activation for a control the user clicked
     * (or activated by key). localX/localY are the control's border-box local
     * coords. Text caret/editing is driven by the press + key paths instead. */
    if(widget == nullptr) return;
    eweb_el_input* w = (eweb_el_input*)widget;
    litehtml::element* el = (litehtml::element*)w;
    switch(w->inputType()) {
    case EWEB_INPUT_CHECKBOX:
        w->activate(localX, localY);   /* toggles */
        fireWidgetEvent(el, "input");
        fireWidgetEvent(el, "change");
        break;
    case EWEB_INPUT_RADIO:
        if(!w->isChecked()) {
            w->setChecked(true);
            clearRadioSiblings(w);
            fireWidgetEvent(el, "input");
            fireWidgetEvent(el, "change");
        }
        break;
    case EWEB_INPUT_SELECT:
        /* Only one popup is open at a time. */
        if(m_openSelect != nullptr && m_openSelect != widget)
            ((eweb_el_input*)m_openSelect)->toggleDropdown();
        w->toggleDropdown();
        m_openSelect = w->isDropdownOpen() ? widget : nullptr;
        break;
    case EWEB_INPUT_RANGE:
        w->setRangeFromX(localX);
        fireWidgetEvent(el, "input");
        break;
    case EWEB_INPUT_TEXT: {
        /* number input: a click on the UA spinner arrows steps the value
         * (clamped to min/max) and reports input+change, like a browser. */
        int dir = 0;
        if(w->spinnerHit(localX, localY, &dir)) {
            w->stepNumber(dir);
            fireWidgetEvent(el, "input");
            fireWidgetEvent(el, "change");
        }
        break;
    }
    case EWEB_INPUT_BUTTON: {
        /* <input type=submit> and a <button> with no type submit their form;
         * type=button/reset have no native navigation here. */
        const litehtml::tchar_t* ty = el->get_attr(_t("type"));
        const litehtml::tchar_t* tag = el->get_tagName();
        bool isSubmit;
        if(ty != nullptr && ty[0] != 0) isSubmit = !t_strcasecmp(ty, _t("submit"));
        else isSubmit = (tag != nullptr && !t_strcasecmp(tag, _t("button")));
        if(isSubmit) submitForm(el);
        break;
    }
    default:
        break;   /* text/hidden: nothing to activate on click */
    }
    markContentDirty();
}

void EWebEngine::submitForm(litehtml::element* field)
{
    if(field == nullptr) return;
    /* Walk up to the enclosing <form>; a control with no form does nothing. */
    litehtml::element* form = nullptr;
    for(litehtml::element* e = field; e != nullptr; e = e->parent()) {
        const litehtml::tchar_t* tag = e->get_tagName();
        if(tag != nullptr && !t_strcasecmp(tag, _t("form"))) { form = e; break; }
    }
    if(form == nullptr) return;

    /* A submit listener may preventDefault() (e.g. to run an XHR submit). */
    if(!jsDispatchCancelableEvent(form, "submit", true)) return;

    const litehtml::tchar_t* actionA = form->get_attr(_t("action"));
    std::string action = (actionA != nullptr && actionA[0] != 0)
                         ? std::string(actionA) : m_currentHtmlUrl;
    /* Drop any existing query/fragment before appending the new one. */
    size_t cut = action.find_first_of("?#");
    if(cut != std::string::npos) action = action.substr(0, cut);

    /* Collect the successful controls: named, not disabled, checked for
     * checkbox/radio, buttons excluded. */
    std::vector<eweb_el_input*> all;
    collectWidgets(form, all);
    std::string query;
    for(size_t i = 0; i < all.size(); ++i) {
        eweb_el_input* w = all[i];
        litehtml::element* we = (litehtml::element*)w;
        if(we->get_attr(_t("disabled")) != nullptr) continue;
        const litehtml::tchar_t* nameA = we->get_attr(_t("name"));
        if(nameA == nullptr || nameA[0] == 0) continue;
        EWebInputType t = w->inputType();
        if(t == EWEB_INPUT_BUTTON) continue;
        if((t == EWEB_INPUT_CHECKBOX || t == EWEB_INPUT_RADIO) && !w->isChecked()) continue;
        if(!query.empty()) query += "&";
        query += eweb_urlencode(nameA);
        query += "=";
        query += eweb_urlencode(w->value().c_str());
    }

    std::string url = action;
    if(!query.empty()) { url += "?"; url += query; }
    /* NOTE: only GET navigation is supported; a method=post form has no POST
     * navigation channel here, so it is submitted as GET (documented limit). */
    queueNavigation(url);
}

bool EWebEngine::selectPopupRect(litehtml::position& out, int& rowH, int& visibleRows)
{
    out = litehtml::position(0, 0, 0, 0);
    rowH = 0;
    visibleRows = 0;
    if(m_openSelect == nullptr) return false;
    eweb_el_input* w = (eweb_el_input*)m_openSelect;
    if(!w->isDropdownOpen()) return false;
    int rows = w->dropdownRowCount();
    if(rows <= 0) return false;
    const int maxRows = 8;
    visibleRows = (rows < maxRows) ? rows : maxRows;
    rowH = w->popupRowHeight();

    litehtml::position pl = ((litehtml::element*)w)->get_placement();
    /* m_pos is the content box: expand to the border box so the popup aligns
     * with the control's outer edge (same convention as html_tag/el_image). */
    litehtml::margins pad = ((litehtml::element*)w)->get_paddings();
    litehtml::margins brd = ((litehtml::element*)w)->get_borders();
    pl.x -= pad.left + brd.left;
    pl.y -= pad.top + brd.top;
    pl.width += pad.left + pad.right + brd.left + brd.right;
    pl.height += pad.top + pad.bottom + brd.top + brd.bottom;
    int px = pl.x - m_engineScrollX;
    int py = pl.y - m_engineScrollY + pl.height + kFrameOverscan;   /* just below the control, in cache coords (overscan-adjusted) */
    int h = visibleRows * rowH + 2;
    /* Flip above the control when it would overflow the viewport bottom. */
    if(py + h > m_clientHeight + kFrameOverscan) py = pl.y - m_engineScrollY - h + kFrameOverscan;
    if(py < 0) py = 0;
    out.x = px; out.y = py; out.width = pl.width; out.height = h;
    return true;
}

void EWebEngine::drawCaret(eweb_surface_t* cache)
{
    /* ENGINE-THREAD ONLY: the focused contenteditable host's insertion bar.
     * Refresh lazily here (focus/edit/arrow keys raise m_caretDirty) so the
     * rect always tracks the live selection and layout. */
    if(m_caretDirty) jsUpdateCaret();
    if(!m_caretValid || !m_caretBlinkOn) return;
    if(m_port.gfx.fill_rect == nullptr) return;
    int h = m_caretRect.height;
    if(h < 1) h = 1;
    int x = m_caretRect.x;
    int y = m_caretRect.y + kFrameOverscan;
    if(x < 0 || y < 0 || x >= surfaceW(cache) || y >= surfaceH(cache)) return;
    m_port.gfx.fill_rect(m_port.gfx.ud, cache, x, y, 2, h, 0xFF000000u);
}

void EWebEngine::drawSelectPopup(eweb_surface_t* cache)
{
    litehtml::position r; int rowH = 0, visible = 0;
    if(!selectPopupRect(r, rowH, visible)) return;
    ((eweb_el_input*)m_openSelect)->drawDropdown(cache, r.x, r.y, r.width, rowH, visible);
}

void EWebEngine::scrollByKey(int dx, int dy)
{
    /* ENGINE-THREAD ONLY. Adopt the stepped offset, repaint, fire the page's
     * scroll handlers and republish the authoritative offset to the embedder
     * (postScrollClamp clamps to the doc geometry and snaps the UI's offset). */
    /* Fix22: key paging over a rendered sub-document pages the article, not
     * the (already fitting) reader shell around it. */
    if(dy != 0 && scrollIframeAt(m_lastClientX, m_lastClientY, dy))
        return;
    m_engineScrollX += dx;
    m_engineScrollY += dy;
    markContentDirty();
    postScrollClamp();
    jsFireScrollEvent();
}

void EWebEngine::cleanupBuildResources()
{
    /* The build is over: never leave script fetches held for a page that
     * will not paint (stop / abort / navigate). */
    releaseScriptHold();
    /* Tear down any JS VM from the previous page so its globals and the
     * DOM-bridge element handles do not outlive the document they point into;
     * vm_close() frees the VM and resetJsVm() nulls the pointer. Also drop
     * the extracted scripts and reset the document.write reparse guard. */
    resetJsVm();
    /* The module prefetch pool is engine-lifetime, so without this flush the
     * page being left keeps up to kPrefetchBudget of fetched bundle bodies
     * (plus its queued import graph) resident under the NEW site. Drop it
     * all; jsSeedPrefetch re-seeds for the incoming page. */
    jsPrefetchFlush();
    m_caretValid = false;
    m_caretDirty = false;
    m_jsScripts.clear();
    m_jsScriptSrcs.clear();
    m_jsScriptIds.clear();
    m_jsScriptDeferred.clear();
    m_jsScriptAsync.clear();
    m_jsScriptAsyncProps.clear();
    m_jsImportMap.clear();
    m_jsScriptDone.clear();
    m_jsScriptRan.clear();
    m_jsScriptEls.clear();
    m_jsScriptComboBase.clear();
    m_jsScriptComboEnd.clear();
    /* The dynamic <link>/<img> waiters are element handles of the page being
     * left, parked for a VM that resetJsVm() just closed. Left behind, a late
     * same-url result (an in-flight fetch of the old page, or the next visit
     * re-requesting the sheet) fired through them on the NEW vm after the old
     * document was freed: heap-use-after-free in jsElIsLive. */
    m_jsLinkEls.clear();
    m_jsImgEls.clear();
    m_jsIframeLoadEls.clear();
    m_jsHasInlineHandlers = false;
    m_jsCurScriptEl = nullptr;
    m_jsCurScriptElUrl.clear();
    m_jsReparseCount = 0;
    m_jsRunBeforePaint = false;
    m_jsNextScript = 0;
    m_jsInjectDone = false;
    m_jsScriptWaitSince = 0;
    m_jsPostSwapRun = false;
    m_jsPostSwapAt = 0;
    m_postSwapSkelLatch = false;
    m_jsLoadFired = false;
    m_jsProgressiveActive = false;
    m_jsLastFlushAt = 0;
    m_jsFlushCostMs = 0;
    m_jsInScript = false;
    m_jsEnterAt = 0;
    m_jsRunDeadline = 0;
    m_jsPrePaintAt = 0;
    m_jsAbortPrePaint = false;
    m_jsPrePaintCut = false;
    m_jsCurScriptSrc = nullptr;
    m_jsRunawaySrcs.clear();
    m_jsAbortCount = 0;
    m_jsSpinCuts = 0;
    m_jsSkeletonProbeAt = 0;   /* new document: re-probe the skeleton state */
    m_jsSkeletonProbeVal = false;
    m_jsSkeletonAnyProbeAt = 0;
    m_jsSkeletonAnyProbeVal = false;
    m_jsPageDisabled = false;
    m_jsMutations.clear();
    /* Nodes removeChild() parked belong to the page being torn down, so they
     * go with it. Cookies (process-wide EWebCookieJar) and the two Web
     * Storage blobs deliberately SURVIVE: they are not VM state, so
     * document.cookie and localStorage persist across a navigation exactly as
     * they do in a browser. The deferred navigation/scroll requests die with
     * the page they were made from - load() is what calls us, so acting on
     * them again would loop. */
    jsFreeDetachedNodes();
    m_jsPendingNav.clear();
    m_jsScrollPending = false;
    /* Drop every handle that points into the page being torn down: the hover,
     * focus and drag elements are litehtml::element* and m_openSelect /
     * m_dragWidget are eweb_el_input* owned by that page's container, so they
     * all dangle once the document dies. Leaving them set would hand a stale
     * pointer to the next dispatch. */
    m_jsHoverElement = nullptr;
    m_focusElement = nullptr;
    m_openSelect = nullptr;
    m_rangeDragging = false;
    m_textDragging = false;
    m_dragWidget = nullptr;
    /* Drop canvas backing stores with the VM that references them (resetJsVm
     * above already freed the ctx objects holding these EWebCanvas
     * pointers). */
    freeCanvases();
    m_buildHtmlContent.clear();
    m_buildHtmlUrl.clear();
    m_buildNeedsStyleUpdate = false;
    m_buildNeedsLayout = false;
    m_needsLayout = false;
    m_needsStyleUpdate = false;
    m_styleNeedSince = 0;
    m_flushDeferredImages = false;
    m_defaultCssPrepared = false;
    m_defaultCssLoading = false;
    m_deferBuildStep = false;
    m_styleStepInFlight = false;
    m_firstPaintCssWaitSince = 0;
    m_layoutDirtyAt = 0;
    m_buildLayoutDirtyAt = 0;
    m_layoutDirtySince = 0;
    m_buildLayoutDirtySince = 0;
    m_seenCssUrls.clear();
    m_loadedCssUrls.clear();
    m_jsDeferredLinkEvents.clear();
    m_buildPhase = BUILD_IDLE;
    /* The abort (if any) is what brought us here: consumed. */
    m_buildAbort = false;
    m_buildTargetContext = nullptr;
    if(m_buildDoc) {
        delete m_buildDoc;
        m_buildDoc = nullptr;
    }
    if(m_buildContainer) {
        delete m_buildContainer;
        m_buildContainer = nullptr;
    }
    /* Clear the embedder's build overlay by posting an empty status
     * (m_buildPhase is BUILD_IDLE by this point, so the overlay flag goes
     * false with it). */
    setBuildStatus("", 0);
}

void EWebEngine::setBuildStatus(const std::string& status, int progress)
{
    /* ENGINE-THREAD ONLY. The status text, progress and the overlay flag are
     * mirrored to the UI thread via EUET_BUILD_STATUS (drained in tick(),
     * which fires the on_status/on_build_status hooks); the engine keeps no
     * copy. The overlay is suppressed during a post-swap script run
     * (m_jsPostSwapRun) so the page stays visible while its scripts execute -
     * the status text still reaches the status bar. */
    EWebUiEvent ev;
    ev.kind = EUET_BUILD_STATUS;
    ev.text = status;
    ev.progress = progress;
    ev.w = (m_buildPhase != BUILD_IDLE && !m_jsPostSwapRun) ? 1 : 0;
    postUiEvent(ev);
}

void EWebEngine::clampScrollLocked(int docWidth, int docHeight)
{
    /* ENGINE-THREAD ONLY: clamps the engine's authoritative scroll offset to
     * the document geometry and the client viewport. Uses m_clientWidth/
     * Height (the engine's own copy of the viewport size, kept in step by
     * ECMD_RESIZE). The "Locked" suffix is legacy: the engine exclusively
     * owns this state now, so no mutex is involved. */
    int maxX = docWidth - m_clientWidth;
    int maxY = docHeight - m_clientHeight;
    if(maxX < 0) {
        maxX = 0;
    }
    if(maxY < 0) {
        maxY = 0;
    }
    if(m_engineScrollX < 0) {
        m_engineScrollX = 0;
    } else if(m_engineScrollX > maxX) {
        m_engineScrollX = maxX;
    }
    if(m_engineScrollY < 0) {
        m_engineScrollY = 0;
    } else if(m_engineScrollY > maxY) {
        m_engineScrollY = maxY;
    }
}

bool EWebEngine::hasSeenCSS(const std::string& url) const
{
    for(const auto& seen_url : m_seenCssUrls) {
        if(seen_url == url) {
            return true;
        }
    }
    return false;
}

bool EWebEngine::hasLoadedCSS(const std::string& url) const
{
    for(const auto& loaded_url : m_loadedCssUrls) {
        if(loaded_url == url) return true;
    }
    return false;
}

void EWebEngine::rememberCSS(const std::string& url)
{
    if(url.empty() || hasSeenCSS(url)) {
        return;
    }
    m_seenCssUrls.push_back(url);
}

void EWebEngine::rememberLoadedCSS(const std::string& url)
{
    if(url.empty() || hasLoadedCSS(url)) return;
    m_loadedCssUrls.push_back(url);
}

void EWebEngine::forgetCSS(const std::string& url)
{
    for(size_t i = 0; i < m_seenCssUrls.size(); ++i) {
        if(m_seenCssUrls[i] == url) {
            m_seenCssUrls.erase(m_seenCssUrls.begin() + i);
            break;
        }
    }
}

/* ==================================================================
 * EWebContainerHost (engine thread, called from litehtml callbacks)
 * ================================================================== */

bool EWebEngine::queueImageTask(const std::string& url)
{
    /* EWebContainer::load_image / flushPendingImages -> here. Queue an async
     * image fetch; duplicates are dropped by addTask. */
    EWebTask task;
    task.url = url;
    task.type = EWEB_TASK_IMAGE;
    task.loading = false;
    return addTask(task);
}

bool EWebEngine::queueIframeTask(const std::string& url)
{
    /* EWebContainer::load_iframe -> here: the payload is an HTML document
     * rendered statically into the frame box (Fix20). Already-fetched frames
     * are not re-queued; a src change resolves to a different URL. */
    if(m_iframeHtml.find(url) != m_iframeHtml.end())
        return true;
    EWebTask task;
    task.url = url;
    task.type = EWEB_TASK_IFRAME;
    task.loading = false;
    return addTask(task);
}

void EWebEngine::loadCSS(const std::string& url)
{
    std::string full_url = EWebContainer::normalizeURL(&m_port, url, "");
    if(full_url.empty()) {
        return;
    }
    if(hasSeenCSS(full_url)) {
        return;
    }
    rememberCSS(full_url);
    m_pendingCss++;
    EWebTask task;
    task.url = full_url;
    task.type = EWEB_TASK_CSS;
    task.loading = false;
    if(!addTask(task)) {
        forgetCSS(full_url);
        m_pendingCss--;
        return;
    }
}

void EWebEngine::setCSSMedia(const std::string& url, const std::string& media)
{
    /* Runs on the engine thread during createFromString (el_link ->
     * EWebContainer::link -> here). m_cssMediaMutex guards the url->media
     * map; it is a dedicated lock (never held across document work) so this
     * callback stays safe regardless of what else the create path holds. */
    pthread_mutex_lock(&m_cssMediaMutex);
    if(media.empty()) {
        m_cssMedia.erase(url);
    } else {
        m_cssMedia[url] = media;
    }
    pthread_mutex_unlock(&m_cssMediaMutex);
}

void EWebEngine::queueNavigation(const std::string& url)
{
    if(url.empty())
        return;
    /* Blocked / same-document targets must be dropped BEFORE any abort is
     * raised: requestBuildAbort() lets the engine loop tear the live VM down
     * (advanceBuildStep's abort branch), and engineNavigate's matching guard
     * then refuses the navigation - leaving the page permanently JS-dead.
     * wx.qq.com's tab bar is full of Angular-$sanitize'd "unsafe:" hrefs whose
     * real action is the ng-click DOM handler; following one used to kill the
     * logged-in session. The guards mirror engineNavigate's. */
    if(strncasecmp(url.c_str(), "unsafe:", 7) == 0)
        return;
    if(url[0] == '#')
        return;
    {
        std::string a = url.substr(0, url.find('#'));
        std::string b = m_currentHtmlUrl.substr(0, m_currentHtmlUrl.find('#'));
        if(!a.empty() && a == b && url != m_currentHtmlUrl)
            return;
    }
    if(url.size() >= 11 && strncasecmp(url.c_str(), "javascript:", 11) == 0) {
        /* javascript: hrefs (wx.qq.com's <a class="btn_send"
         * href="javascript:;">) execute in the CURRENT page, they are not a
         * navigation: keep the raw URL pending and let
         * jsRunPendingNavigation run the body once the click dispatch
         * unwinds. No build abort - the page stays. */
        m_jsPendingNav = url;
        EWEB_LOG("[ewebview] javascript: URL queued -> %.60s\n", url.c_str());
        return;
    }
    /* ENGINE-THREAD ONLY: an <a href> click (EWebContainer::on_anchor_click)
     * or a script's location.href routes here. Resolve the target against the
     * page on screen and record it as pending; the engine loop acts on it
     * (abort + cleanup + load) once the current run unwinds - see
     * jsRunPendingNavigation. No locking: the engine exclusively owns this
     * state and the documents. */
    std::string full = EWebContainer::normalizeURL(&m_port, url, m_currentHtmlUrl);
    if(full.empty())
        full = url;
    m_jsPendingNav = full;
    EWEB_LOG("[ewebview] anchor navigation queued -> %s\n", full.c_str());
    /* Abort the in-flight build/script run so this navigation starts on the
     * next loop iteration instead of after seconds of dead parsing or
     * leftover scripts. No-op when nothing is in flight. */
    requestBuildAbort();
}

void EWebEngine::requestBuildAbort()
{
    /* ENGINE-THREAD ONLY. Raises the abort flags so the current
     * createFromString/render/VM run unwinds fast: m_buildAbort (also raised
     * from the UI thread by postCommand as a cross-thread signal) is what
     * jsOnVmStep and the EWebContainer hot callbacks poll, and the build
     * container's own short-circuit flag makes litehtml's callbacks bail. The
     * engine loop then discards the half-built page. Never called from the UI
     * thread (the UI signals via postCommand instead). */
    m_buildAbort = true;
    if(m_buildContainer)
        m_buildContainer->setAbort(true);
    EWEB_LOG("[ewebview] build abort requested (phase=%d)\n", (int)m_buildPhase);
}

/* ==================================================================
 * Download worker pool
 *
 * Zero workers by default. addTask() wakes a parked worker, or spawns a
 * new one when every live worker is busy (capped at kTaskPoolMax). A
 * worker with nothing to do parks on m_taskCond in bounded slices and
 * tears itself down once it has been idle for kTaskIdleExitMs, so the
 * pool shrinks back to zero after a page's fetches drain.
 * ================================================================== */

static void* _ew_task_thread(void* p)
{
    EWebEngine* engine = (EWebEngine*)p;
    if(engine != nullptr)
        engine->taskLoop();
    return nullptr;
}

/* URL authority (host[:port]) for per-host scheduling decisions. */
static std::string taskUrlAuthority(const std::string& url)
{
    size_t scheme = url.find("://");
    size_t a = (scheme == std::string::npos) ? 0 : scheme + 3;
    size_t slash = url.find('/', a);
    return url.substr(a, (slash == std::string::npos ? url.size() : slash) - a);
}

bool EWebEngine::taskClaimableLocked(const EWebTask& t) const
{
    /* Held scripts are invisible to claim/wait/spawn accounting alike, so
     * the pool neither fetches them nor grows parked workers for them.
     * (r11/r12 A/B: relaxing this hold - per-host or fully - let the script
     * burst contend for the CDN's ~960 KB/s per-IP pipe during the CSS drain
     * and pushed main.js / first real content LATER, so the full hold stays.
     * The wins come from kTaskScriptPerHostMax + telemetry demotion below.) */
    if(t.loading || (m_holdScriptsForCss && t.type == EWEB_TASK_SCRIPT))
        return false;
    /* Cap concurrent script fetches like a browser's per-host connection
     * limit. Letting the whole ~30-script burst open TLS handshakes at once
     * (taobao r2: 25+ simultaneous connects) pushed every request's cost
     * from ~100-450 ms to 2.4-3.7 s - handshake CPU contention plus CDN
     * new-connection throttling - so the ordered queue waited LONGER than
     * the old near-serial drain. A bounded window keeps per-request latency
     * low while still overlapping the CDN round trips. */
    if(t.type == EWEB_TASK_SCRIPT) {
        int loading = 0;
        int hostLoading = 0;
        std::string host = taskUrlAuthority(t.url);
        for(auto& q : m_taskQueue) {
            if(q.type == EWEB_TASK_SCRIPT && q.loading) {
                loading++;
                if(taskUrlAuthority(q.url) == host)
                    hostLoading++;
            }
        }
        if(loading >= kTaskScriptInflightMax)
            return false;
        /* One script in flight per host: the alicdn edges serve this client
         * at a ~670 KB/s AGGREGATE per-host cap (tbsolo/curl A/B: 6 parallel
         * tbnav fetches each drop to ~112 KB/s; a different host in parallel
         * keeps full speed). Sharing the pipe only delays the ordered
         * queue's head - tbnav took 4.7 s beside traceSDK vs 0.7 s solo -
         * while serialising in queue order lands each next blocker earliest
         * and lets keep-alive reuse the one connection. Cross-host
         * parallelism is untouched. */
        if(hostLoading >= kTaskScriptPerHostMax)
            return false;
    }
    return true;
}

void EWebEngine::releaseScriptHold()
{
    pthread_mutex_lock(&m_taskMutex);
    if(m_holdScriptsForCss) {
        m_holdScriptsForCss = false;
        /* The held script burst queued no workers while it was invisible to
         * claim/spawn accounting (addTask saw unclaimed=0), so only the few
         * CSS-era workers exist to drain it - taobao's ~30 script fetches ran
         * near-serially on them (max 6 in flight, ~5 s of CDN latency on the
         * boot critical path). Grow the pool for the now-claimable burst the
         * same way addTask does; the broadcast wakes the parked veterans. */
        int unclaimed = 0;
        for(auto& t : m_taskQueue) {
            if(taskClaimableLocked(t))
                unclaimed++;
        }
        while(unclaimed > m_taskThreads - m_taskBusy && m_taskThreads < kTaskPoolMax) {
            m_taskThreads++;   /* claimed here so concurrent addTask calls agree */
            pthread_mutex_unlock(&m_taskMutex);
            pthread_t tid;
            pthread_attr_t tattr;
            pthread_attr_init(&tattr);
            pthread_attr_setstacksize(&tattr, 8 * 1024 * 1024);
            int task_rc = pthread_create(&tid, &tattr, _ew_task_thread, this);
            pthread_attr_destroy(&tattr);
            if(task_rc != 0) {
                pthread_mutex_lock(&m_taskMutex);
                m_taskThreads--;
                break;
            }
            pthread_detach(tid);
            pthread_mutex_lock(&m_taskMutex);
            unclaimed--;
        }
        pthread_cond_broadcast(&m_taskCond);
    }
    pthread_mutex_unlock(&m_taskMutex);
}

/* Park on m_taskCond until a task is claimable, shutdown is raised or
 * timeout_ms elapses. Called with m_taskMutex held and returns with it
 * held. The wait is sliced (100 ms per chunk, timed with the port clock)
 * instead of using pthread_cond_timedwait: the HAL never promises a
 * realtime wall clock matching CLOCK_REALTIME, and the short slices keep
 * shutdown latency low. */
bool EWebEngine::taskWaitLocked(uint32_t timeout_ms)
{
    uint64_t deadline = ticMs() + timeout_ms;
    for(;;) {
        if(m_task_ended)
            return false;
        for(size_t i = 0; i < m_taskQueue.size(); i++) {
            if(taskClaimableLocked(m_taskQueue[i]))
                return true;
        }
        uint64_t now = ticMs();
        if(now >= deadline)
            return false;
        uint64_t slice = deadline - now;
        if(slice > 100)
            slice = 100;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        uint64_t abs_us = (uint64_t)tv.tv_sec * 1000000ULL +
                          (uint64_t)tv.tv_usec + slice * 1000ULL;
        struct timespec abstime;
        abstime.tv_sec = (time_t)(abs_us / 1000000ULL);
        abstime.tv_nsec = (long)((abs_us % 1000000ULL) * 1000ULL);
        pthread_cond_timedwait(&m_taskCond, &m_taskMutex, &abstime);
    }
}

void EWebEngine::taskLoop()
{
    /* One pool worker's body. Only touches the mutex-guarded task/result
     * queues and the port's fetch/decode callbacks - never the documents -
     * so several workers may run this concurrently. */
    EWebTask task;
    pthread_mutex_lock(&m_taskMutex);
    while(!m_task_ended) {
        if(getTaskLocked(task)) {
            m_taskBusy++;
            pthread_mutex_unlock(&m_taskMutex);

            bool res = false;
            {   /* Report on the UI thread: a worker must never call the
                 * listener hooks itself - it posts an event the UI drains in
                 * tick(), where the hook finally fires. */
                EWebUiEvent sev; sev.kind = EUET_TASK_START; sev.task = task;
                postUiEvent(sev);
            }
            // Process task
            if(task.type == EWEB_TASK_HTML) {
                res = loadHtmlTask(task.url);
            } else if(task.type == EWEB_TASK_CSS) {
                res = loadCSSTask(task.url);
            } else if(task.type == EWEB_TASK_IMAGE) {
                res = loadImageTask(task.url);
            } else if(task.type == EWEB_TASK_IFRAME) {
                res = loadIframeTask(task.url);
            } else if(task.type == EWEB_TASK_SCRIPT) {
                res = loadScriptTask(task.url);
            } else if(task.type == EWEB_TASK_FONT_FACE) {
                res = loadFontFaceTask(task.url);
            }

            EWebUiEvent sev; sev.task = task;
            sev.kind = res ? EUET_TASK_END : EUET_TASK_FAILED;
            postUiEvent(sev);

            pthread_mutex_lock(&m_taskMutex);
            m_taskBusy--;
            /* The whole pool is idle with an empty queue: this burst of
             * downloads is done, tell the embedder once. */
            if(m_taskQueue.empty() && m_taskBusy == 0) {
                EWEB_LOG("[ewebview] task pool idle: queue drained\n");
                EWebUiEvent done; done.kind = EUET_TASKS_END;
                postUiEvent(done);
            }
            continue;   /* straight back to the queue before parking */
        }
        /* Nothing claimable: park for work, but self-destruct once this
         * worker has been idle for kTaskIdleExitMs so the pool shrinks back
         * toward zero. */
        if(taskWaitLocked(kTaskIdleExitMs))
            continue;
        if(m_task_ended)
            break;
        /* Re-check under the same lock hold so a task queued (or a shutdown
         * raised) while the wait was ending cannot be missed. */
        bool claimable = false;
        for(size_t i = 0; i < m_taskQueue.size(); i++) {
            if(taskClaimableLocked(m_taskQueue[i])) {
                claimable = true;
                break;
            }
        }
        if(claimable)
            continue;
        /* Held scripts are not claimable yet: stay parked instead of
         * idle-exiting, so releaseScriptHold's broadcast always has live
         * workers to wake when the sheets drain. */
        if(m_holdScriptsForCss)
            continue;
        break;   /* idle timeout: leave the pool */
    }
    m_taskThreads--;
    pthread_mutex_unlock(&m_taskMutex);
}

/* Classify a queued fetch into a claim priority (see kTaskPrio* in
 * EWebInternal.h). The authority is matched against a short list of analytics
 * hosts whose responses never contribute pixels to the page; they still run,
 * but only once nothing render-useful is waiting. */
static int taskPriorityFor(const std::string& url, int type)
{
    /* First paint gates on m_pendingCss, so a render-blocking sheet must
     * outrank the script burst queued ahead of it during the build. */
    if(type == EWEB_TASK_CSS)
        return kTaskPrioCritical;
    /* Telemetry/analytics script bodies never contribute pixels; on a
     * bandwidth-capped CDN edge (o.alicdn ~670 KB/s aggregate) they must not
     * share the pipe with the ordered chain's next blocker. Fetch them only
     * once nothing render-useful is waiting. */
    if(type == EWEB_TASK_SCRIPT && jsUrlIsTelemetryBundle(url))
        return kTaskPrioLow;
    if(type == EWEB_TASK_HTML ||
       type == EWEB_TASK_SCRIPT || type == EWEB_TASK_FONT_FACE ||
       type == EWEB_TASK_IFRAME)
        return kTaskPrioHigh;
    size_t scheme = url.find("://");
    size_t a = (scheme == std::string::npos) ? 0 : scheme + 3;
    size_t slash = url.find('/', a);
    std::string host = url.substr(a, (slash == std::string::npos ? url.size() : slash) - a);
    static const char* const kBeaconHosts[] = { "mmstat.com", "aplus.", "mediav.com" };
    for(size_t i = 0; i < sizeof(kBeaconHosts)/sizeof(kBeaconHosts[0]); i++) {
        if(host.find(kBeaconHosts[i]) != std::string::npos)
            return kTaskPrioLow;
    }
    return kTaskPrioNormal;
}

bool EWebEngine::addTask(const EWebTask& task)
{
    pthread_mutex_lock(&m_taskMutex);

    for(auto& t : m_taskQueue) {
        if(t.url == task.url) {
            if(task.type == EWEB_TASK_IMAGE) {
                EWEB_LOG("[ewebview] queue image skipped: duplicate loading=%d queue=%d threads=%d\n",
                    t.loading ? 1 : 0, (int)m_taskQueue.size(), m_taskThreads);
            }
            pthread_mutex_unlock(&m_taskMutex);
            return false;
        }
    }

    EWebTask queued = task;
    queued.priority = taskPriorityFor(task.url, task.type);
    m_taskQueue.push_back(queued);
    if(task.type == EWEB_TASK_IMAGE) {
        EWEB_LOG("[ewebview] queue image added: pending=%d threads=%d busy=%d\n",
            (int)m_taskQueue.size(), m_taskThreads, m_taskBusy);
    }

    /* Pool policy: wake a parked worker when one can cover the new task;
     * otherwise grow the pool, up to kTaskPoolMax. "Idle" is measured against
     * the unclaimed queue depth, not just m_taskBusy: during a burst the
     * engine queues many tasks before fresh workers get scheduled to claim
     * them, so busy-count alone under-spawns (taobao's 26-task build burst
     * once ran on only 5 workers, leaving render-blocking CSS queued ~2.2 s).
     * Everything is decided under m_taskMutex, so the counts a departing
     * worker updates on its way out cannot race this into a lost wakeup or
     * an over-spawn. */
    int unclaimed = 0;
    for(auto& t : m_taskQueue) {
        if(taskClaimableLocked(t))
            unclaimed++;
    }
    bool spawn = false;
    if(unclaimed > m_taskThreads - m_taskBusy && m_taskThreads < kTaskPoolMax) {
        m_taskThreads++;   /* claimed here so concurrent addTask calls agree */
        spawn = true;
    } else {
        pthread_cond_signal(&m_taskCond);
    }
    pthread_mutex_unlock(&m_taskMutex);

    if(spawn) {
        pthread_t tid;
        /* Task bodies can recurse (module compile / layout off the engine
         * thread); the default 512 KB pthread stack overflows into the guard
         * page on deep github hydration work (EXC_BAD_ACCESS code=2 in
         * memmove). Give workers the same headroom class as the engine. */
        pthread_attr_t tattr;
        pthread_attr_init(&tattr);
        pthread_attr_setstacksize(&tattr, 8 * 1024 * 1024);
        int task_rc = pthread_create(&tid, &tattr, _ew_task_thread, this);
        pthread_attr_destroy(&tattr);
        if(task_rc != 0) {
            pthread_mutex_lock(&m_taskMutex);
            m_taskThreads--;
            /* The queued task stays; wake whoever can still take it. */
            pthread_cond_broadcast(&m_taskCond);
            pthread_mutex_unlock(&m_taskMutex);
            return false;
        }
        pthread_detach(tid);
    }
    return true;
}

void EWebEngine::removeTask(const std::string& url)
{
    pthread_mutex_lock(&m_taskMutex);
    for(size_t i = 0; i < m_taskQueue.size(); i++) {
        if(m_taskQueue[i].url == url) {
            m_taskQueue.erase(m_taskQueue.begin() + i);
            break;
        }
    }
    pthread_mutex_unlock(&m_taskMutex);
}

/* The download worker thread asks for these on every fetch, so both sides go
 * through m_taskMutex; a copy is returned because the caller then hands it to
 * EWebContainer::loadURL outside any lock. */
std::string EWebEngine::taskPageUrl()
{
    pthread_mutex_lock(&m_taskMutex);
    std::string url = m_taskPageUrl;
    pthread_mutex_unlock(&m_taskMutex);
    return url;
}

void EWebEngine::setTaskPageUrl(const std::string& url)
{
    pthread_mutex_lock(&m_taskMutex);
    m_taskPageUrl = url;
    pthread_mutex_unlock(&m_taskMutex);
}

/* Claim the first not-yet-loading queue entry and mark it loading. Called
 * with m_taskMutex held (taskLoop keeps the lock across claim/park so the
 * pool counts and the queue are always seen together). */
bool EWebEngine::getTaskLocked(EWebTask& task)
{
    // Check if we should exit
    if(m_task_ended && m_taskQueue.empty()) {
        return false;
    }

    // Get task from queue: highest priority first; FIFO within a priority
    // (the strictly-greater comparison keeps the earliest maximum).
    int best = -1;
    for(size_t i = 0; i < m_taskQueue.size(); i++) {
        if(!taskClaimableLocked(m_taskQueue[i])) continue;
        if(best < 0 || m_taskQueue[i].priority > m_taskQueue[best].priority)
            best = (int)i;
    }
    if(best < 0) return false;
    task = m_taskQueue[best];
    m_taskQueue[best].loading = true;
    if(task.type == EWEB_TASK_IMAGE) {
        EWEB_LOG("[ewebview] take image task: queue=%d prio=%d\n",
            (int)m_taskQueue.size(), task.priority);
    }
    return true;
}

bool EWebEngine::getTask(EWebTask& task)
{
    pthread_mutex_lock(&m_taskMutex);
    bool got = getTaskLocked(task);
    pthread_mutex_unlock(&m_taskMutex);
    return got;
}

bool EWebEngine::loadHtmlTask(const std::string& url)
{
    EWebResult result = {url, EWEB_TASK_HTML, false, "", nullptr, ""};
    int sz = 0;
    uint64_t fetch_start = ticMs();
    /* Top-level navigation: SameSite=Lax cookies may ride along even when the
     * initiator is another site, Strict ones may not. */
    std::string final_url;
    std::string fetch_err;
    uint8_t* content = EWebContainer::loadURL(&m_port, url, &sz, taskPageUrl(), true,
                                              &final_url, EWEB_REQUEST_DOCUMENT, &fetch_err);
    if(content != NULL) {
        if(sz > 0)
            result.content.assign((char*)content, sz);
        else
            result.content = (char*)content;
        free(content);
        result.ok = true;
        /* A redirect chain ends at final_url: publish IT as the page url so
         * the address bar, session history and the base for relative
         * resources match the document actually fetched (removeTask below
         * still keys the queue by the requested url). */
        if(!final_url.empty())
            result.url = final_url;
    } else {
        /* Failed fetch: paint the load-error interstitial instead of an
         * empty white document (Chrome shows a warning page, never blank). */
        result.content = ewebLoadErrorPage(url, fetch_err,
                                           m_port.net.set_insecure != NULL);
        result.ok = true;
    }
    EWEB_LOG("[ewebview] fetched html: url=%s ok=%d size=%d cost=%u ms\n",
        url.c_str(), result.ok ? 1 : 0, sz, (uint32_t)(ticMs() - fetch_start));
    pushResult(result);
    removeTask(url);
    return result.ok;
}

bool EWebEngine::loadCSSTask(const std::string& url)
{
    EWebResult result = {url, EWEB_TASK_CSS, false, "", nullptr, ""};
    int sz = 0;
    uint64_t fetch_start = ticMs();
    /* Subresource of the document being built: not a top-level navigation, so
     * Lax/Strict cookies both stay home when the sheet comes from another
     * site. */
    uint8_t* content = EWebContainer::loadURL(&m_port, url, &sz, taskPageUrl(), false,
                                              NULL, EWEB_REQUEST_STYLE);
    /* A render-blocking sheet that never lands leaves the page half-styled
     * (EwokOS sysinfo: the external /style.css carries the menubar/taskbar/
     * window chrome and the body centering, so a dropped connect renders an
     * unstyled, non-adaptive document). Embedded lighttpd boxes refuse some
     * connects under concurrent load, so retry a connect-level failure a few
     * times with backoff before giving up. m_pendingCss stays held for the
     * whole task, so first paint remains gated until the sheet lands or the
     * retries are exhausted - the page never flashes half-styled. */
    for(int attempt = 0; content == NULL && attempt < 3; attempt++) {
        static const int backoff_ms[3] = {250, 600, 1200};
        struct timespec ts;
        ts.tv_sec = backoff_ms[attempt] / 1000;
        ts.tv_nsec = (long)(backoff_ms[attempt] % 1000) * 1000000L;
        nanosleep(&ts, NULL);
        sz = 0;
        content = EWebContainer::loadURL(&m_port, url, &sz, taskPageUrl(), false,
                                         NULL, EWEB_REQUEST_STYLE);
        if(getenv("EWEB_NETDBG") != NULL)
            fprintf(stderr, "[netdbg] css retry %d url=%s ok=%d\n",
                    attempt + 1, url.c_str(), content != NULL ? 1 : 0);
    }
    if(content != NULL) {
        if(sz > 0)
            result.content.assign((char*)content, sz);
        else
            result.content = (char*)content;
        free(content);
        result.ok = true;
    }
    pushResult(result);
    removeTask(url);
    EWEB_LOG("[ewebview] fetched css: url=%s ok=%d size=%d cost=%u ms\n",
        url.c_str(), result.ok ? 1 : 0, sz, (uint32_t)(ticMs() - fetch_start));
    return result.ok;
}

/* True for the container formats a FreeType-backed port can open straight
 * from memory: TTF/OTF (sfnt), TTC, WOFF and WOFF2 magics. Anything else
 * (an HTML error page, a gzip wrapper the HTTP layer left alone) is rejected
 * so a bogus blob never reaches the font registry. */
static bool ewebIsFontMagic(const uint8_t* d, int n)
{
    if(n < 4) return false;
    if(d[0] == 0x00 && d[1] == 0x01 && d[2] == 0x00 && d[3] == 0x00) return true;  /* sfnt TTF */
    if(d[0] == 'O' && d[1] == 'T' && d[2] == 'T' && d[3] == 'O') return true;      /* sfnt OTF */
    if(d[0] == 't' && d[1] == 't' && d[2] == 'c' && d[3] == 'f') return true;      /* TTC */
    if(d[0] == 'w' && d[1] == 'O' && d[2] == 'F' && d[3] == 'F') return true;      /* WOFF */
    /* WOFF2 deliberately NOT accepted: FreeType needs brotli to open it, so a
     * registered woff2 blob resolves the family to a face that never opens -
     * every measurement returns NULL and all its text collapses to zero width
     * (Pinterest's Pin Sans is woff2-only; registering it blanked the whole
     * page). Skipping registration keeps the family unresolved so the port's
     * system-font fallback renders the text. */
    return false;
}

/* Trim whitespace and one layer of wrapping quotes off a descriptor value
 * (font-family:'iconfont' -> iconfont). */
static std::string ewebCleanFontToken(const std::string& v)
{
    size_t b = 0, e = v.size();
    while(b < e && (v[b] == ' ' || v[b] == '\t' || v[b] == '\n' || v[b] == '\r')) b++;
    while(e > b && (v[e-1] == ' ' || v[e-1] == '\t' || v[e-1] == '\n' || v[e-1] == '\r')) e--;
    if(e - b >= 2 && ((v[b] == '"' && v[e-1] == '"') || (v[b] == '\'' && v[e-1] == '\''))) {
        b++;
        e--;
    }
    return v.substr(b, e - b);
}

void EWebEngine::scanFontFaces(const std::string& text, const std::string& baseUrl)
{
    /* litehtml drops unknown at-rules, so @font-face never reaches the style
     * system: walk the raw text here instead. Every block yields its
     * font-family name plus the first url() of its src descriptor; the blob
     * is fetched as a FONT_FACE task and registered with the port under that
     * family, which is what turns iconfont PUA codepoints from tofu into
     * glyphs. Relative src urls resolve against the sheet (or document) url. */
    size_t pos = 0;
    for(;;) {
        size_t at = std::string::npos;
        for(size_t i = pos; i + 10 <= text.size(); i++) {
            if(text[i] != '@') continue;
            const char* kw = "font-face";
            size_t k = 0;
            while(k < 9 && tolower((unsigned char)text[i + 1 + k]) == kw[k]) k++;
            if(k == 9) { at = i; break; }
        }
        if(at == std::string::npos) break;
        size_t open = text.find('{', at);
        if(open == std::string::npos) break;
        /* @font-face bodies never nest braces. */
        size_t close = text.find('}', open);
        if(close == std::string::npos) break;
        pos = close + 1;
        std::string block = text.substr(open + 1, close - open - 1);
        std::string lower = block;
        for(size_t i = 0; i < lower.size(); i++)
            lower[i] = (char)tolower((unsigned char)lower[i]);
        size_t ff = lower.find("font-family:");
        if(ff == std::string::npos) continue;
        size_t fe = block.find(';', ff);
        std::string fam = ewebCleanFontToken(
            block.substr(ff + 12, (fe == std::string::npos ? block.size() : fe) - ff - 12));
        if(fam.empty()) continue;
        size_t su = lower.find("src:");
        if(su == std::string::npos) continue;
        /* The src descriptor usually lists several formats (woff2, woff, ttf).
         * FreeType/SDL_ttf opens sfnt (ttf/otf/ttc) and woff but NOT woff2
         * (needs brotli), so prefer the most-openable format rather than
         * blindly taking the first url(). */
        std::string rel;
        int best = 99;
        for(size_t scan = su; scan != std::string::npos; ) {
            size_t uo = block.find("url(", scan);
            size_t uo2 = block.find("url (", scan);
            if(uo2 != std::string::npos && (uo == std::string::npos || uo2 < uo)) uo = uo2;
            if(uo == std::string::npos) break;
            size_t ub = uo + (block[uo + 3] == '(' ? 4 : 5);
            size_t ue = block.find(')', ub);
            if(ue == std::string::npos) break;
            scan = ue + 1;
            std::string cand = ewebCleanFontToken(block.substr(ub, ue - ub));
            if(cand.empty() || cand.compare(0, 5, "data:") == 0) continue;
            std::string lc = cand;
            for(size_t i = 0; i < lc.size(); i++) lc[i] = (char)tolower((unsigned char)lc[i]);
            size_t q = lc.find_first_of("?#");
            if(q != std::string::npos) lc = lc.substr(0, q);
            int score;
            if(lc.size() > 4 && (lc.compare(lc.size()-4, 4, ".ttf") == 0 ||
                                 lc.compare(lc.size()-4, 4, ".otf") == 0 ||
                                 lc.compare(lc.size()-4, 4, ".ttc") == 0)) score = 0;
            else if(lc.size() > 5 && lc.compare(lc.size()-5, 5, ".woff") == 0) score = 1;
            else if(lc.size() > 6 && lc.compare(lc.size()-6, 6, ".woff2") == 0) score = 3;
            else score = 2;
            if(score < best) { best = score; rel = cand; }
            if(best == 0) break;
        }
        if(rel.empty()) continue;
        std::string url = EWebContainer::getFullURL(&m_port, rel, baseUrl);
        if(url.empty()) continue;
        pthread_mutex_lock(&m_taskMutex);
        bool seen = false;
        for(size_t i = 0; i < m_seenFontUrls.size(); i++)
            if(m_seenFontUrls[i] == url) { seen = true; break; }
        if(!seen) {
            m_seenFontUrls.push_back(url);
            m_fontFaceFamily[url] = fam;
        }
        pthread_mutex_unlock(&m_taskMutex);
        if(seen) continue;
        EWebTask task;
        task.url = url;
        task.type = EWEB_TASK_FONT_FACE;
        task.loading = false;
        addTask(task);
        EWEB_LOG("[ewebview] @font-face queued: family=%s url=%s\n", fam.c_str(), url.c_str());
        if(getenv("EWEB_FONTDBG") != nullptr)
            fprintf(stderr, "[fontdbg] queued family=%s url=%s\n", fam.c_str(), url.c_str());
    }
}

bool EWebEngine::loadFontFaceTask(const std::string& url)
{
    EWebResult result = {url, EWEB_TASK_FONT_FACE, false, "", nullptr, ""};
    int sz = 0;
    uint64_t fetch_start = ticMs();
    /* Subresource, same cookie reasoning as loadCSSTask(). */
    uint8_t* content = EWebContainer::loadURL(&m_port, url, &sz, taskPageUrl(), false,
                                              NULL, EWEB_REQUEST_FONT);
    if(content != NULL && sz > 4 && ewebIsFontMagic(content, sz)) {
        pthread_mutex_lock(&m_taskMutex);
        std::unordered_map<std::string, std::string>::iterator it = m_fontFaceFamily.find(url);
        if(it != m_fontFaceFamily.end()) result.family = it->second;
        pthread_mutex_unlock(&m_taskMutex);
        if(!result.family.empty()) {
            result.content.assign((char*)content, (size_t)sz);
            result.ok = true;
        }
    }
    if(content != NULL) free(content);
    pushResult(result);
    removeTask(url);
    EWEB_LOG("[ewebview] fetched font-face: url=%s ok=%d size=%d cost=%u ms\n",
        url.c_str(), result.ok ? 1 : 0, sz, (uint32_t)(ticMs() - fetch_start));
    return result.ok;
}

bool EWebEngine::loadScriptTask(const std::string& url)
{
    EWebResult result = {url, EWEB_TASK_SCRIPT, false, "", nullptr, ""};
    int sz = 0;
    uint64_t fetch_start = ticMs();
    /* Subresource of the document being built (a classic <script src>): not a
     * top-level navigation, so Lax/Strict cookies both stay home cross-site. */
    uint8_t* content = EWebContainer::loadURL(&m_port, url, &sz, taskPageUrl(), false,
                                              NULL, EWEB_REQUEST_SCRIPT);
    if(content != NULL) {
        if(sz > 0)
            result.content.assign((char*)content, sz);
        else
            result.content = (char*)content;
        free(content);
        result.ok = true;
    }
    pushResult(result);
    removeTask(url);
    if(getenv("EWEB_SCRIPTDBG") != nullptr &&
       (url.find("fireyejs") != std::string::npos ||
        url.find("et_f.js") != std::string::npos))
        fprintf(stderr, "[scripttime] fetch-done t=%llu ok=%d bytes=%d url=%s\n",
                (unsigned long long)ticMs(), result.ok ? 1 : 0, sz, url.c_str());
    EWEB_LOG("[ewebview] fetched script: url=%s ok=%d size=%d cost=%u ms\n",
        url.c_str(), result.ok ? 1 : 0, sz, (uint32_t)(ticMs() - fetch_start));
    return result.ok;
}

bool EWebEngine::loadImageTask(const std::string& url)
{
    EWebResult result = {url, EWEB_TASK_IMAGE, false, "", nullptr, ""};
    int sz = 0;
    uint64_t fetch_start = ticMs();
    /* Subresource, same reasoning as loadCSSTask(). */
    uint8_t* content = EWebContainer::loadURL(&m_port, url, &sz, taskPageUrl(), false,
                                              NULL, EWEB_REQUEST_IMAGE);
    if(content != NULL && sz > 0) {
        /* Decode on this worker thread (pure heap work): the engine thread
         * then only mounts the finished surface in O(1) instead of burning
         * tens of ms per image. */
        uint64_t decode_start = ticMs();
        result.image = EWebContainer::decodeImageData(&m_port, content, sz);
        EWEB_LOG("[ewebview] worker decode image: url=%s hash=%08x ok=%d size=%d cost=%u ms\n",
            url.c_str(), debug_hash_text(url), result.image ? 1 : 0, sz,
            (uint32_t)(ticMs() - decode_start));
        free(content);
        result.ok = true;
    }
    EWEB_LOG("[ewebview] image result ready: url=%s hash=%08x ok=%d size=%d\n",
        url.c_str(), debug_hash_text(url), result.ok ? 1 : 0, sz);
    static int imgdbg = -1;
    if(imgdbg < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg = (e && e[0] == '1') ? 1 : 0; }
    if(imgdbg)
        fprintf(stderr, "[IMGDBG] fetch done url=%.90s http_sz=%d decoded=%d ok=%d\n",
            url.c_str(), sz, result.image ? 1 : 0, result.ok ? 1 : 0);
    pushResult(result);
    removeTask(url);
    EWEB_LOG("[ewebview] fetched image: ok=%d size=%d cost=%u ms\n",
        result.ok ? 1 : 0, sz, (uint32_t)(ticMs() - fetch_start));
    return result.ok;
}

bool EWebEngine::loadIframeTask(const std::string& url)
{
    /* Worker thread: fetch the frame document as raw HTML (no decode). The
     * engine thread stores it and a later draw lays out the static render. */
    EWebResult result = {url, EWEB_TASK_IFRAME, false, "", nullptr, ""};
    int sz = 0;
    uint8_t* content = EWebContainer::loadURL(&m_port, url, &sz, taskPageUrl(), false,
                                              NULL, EWEB_REQUEST_DOCUMENT);
    if(content != NULL && sz > 0) {
        result.content.assign((const char*)content, (size_t)sz);
        free(content);
        result.ok = true;
    }
    if(getenv("EWEB_IFRAMEDBG") != nullptr)
        fprintf(stderr, "[IFRAMEDBG] fetch done url=%.100s sz=%d ok=%d\n",
            url.c_str(), sz, result.ok ? 1 : 0);
    pushResult(result);
    removeTask(url);
    return result.ok;
}

/* ------------------------------------------------------------------ */
/* Static <iframe> rendering (Fix20)                                   */
/* ------------------------------------------------------------------ */
/* The engine has no nested scripting/document lifecycle, so a frame is
 * rendered as a static sub-document snapshot painted into its box: fetch
 * the HTML, strip scripting/external sheets, lay out with the same font /
 * image services and blit the result. wx.qq.com's reader pane (subscription
 * articles in iframe#reader) is exactly this shape - server-rendered article
 * markup whose visibility gate and lazy images need a nudge to show. */

static size_t iframeTagFind(const std::string& h, const char* needle, size_t from)
{
    size_t nl = strlen(needle);
    if(h.size() < nl) return std::string::npos;
    for(size_t i = from; i + nl <= h.size(); i++) {
        if(strncasecmp(h.c_str() + i, needle, nl) == 0)
            return i;
    }
    return std::string::npos;
}

static std::string preprocessIframeHtml(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while(i < in.size()) {
        if(in[i] != '<') {
            out.push_back(in[i++]);
            continue;
        }
        /* <script>...</script>: drop the whole block (no nested VM). */
        if(strncasecmp(in.c_str() + i, "<script", 7) == 0) {
            size_t close = iframeTagFind(in, "</script", i + 7);
            if(close == std::string::npos) { i = in.size(); break; }
            size_t gt = in.find('>', close);
            i = (gt == std::string::npos) ? in.size() : gt + 1;
            continue;
        }
        /* <link>/<base>: external sheets would leak into the host page's
         * stylesheet pipeline and <base> would rewrite the host base URL. */
        if(strncasecmp(in.c_str() + i, "<link", 5) == 0 ||
           strncasecmp(in.c_str() + i, "<base", 5) == 0) {
            size_t gt = in.find('>', i);
            i = (gt == std::string::npos) ? in.size() : gt + 1;
            continue;
        }
        out.push_back(in[i++]);
    }
    /* Lazy images: wx article <img data-src=...> carries the real URL only
     * in data-src (the src is a placeholder or absent). Promote it. */
    {
        std::string tmp;
        tmp.reserve(out.size());
        size_t p = 0;
        while(p < out.size()) {
            size_t hit = iframeTagFind(out, "data-src=", p);
            if(hit == std::string::npos) { tmp.append(out, p, out.size() - p); break; }
            tmp.append(out, p, hit - p);
            tmp.append("src=");
            p = hit + 9;
        }
        out.swap(tmp);
    }
    /* Visibility gates the page's own JS would lift: mp.weixin.qq.com ships
     * #js_content style="visibility: hidden; opacity: 0;" until scripts run.
     * A static render must show the content, so lift both spellings. */
    static const char* lifts[][2] = {
        {"visibility: hidden", "visibility: visible"},
        {"visibility:hidden",  "visibility:visible"},
        {"opacity: 0;",        "opacity: 1;"},
        {"opacity:0;",         "opacity:1;"},
        {"opacity: 0}",        "opacity: 1}"},
    };
    for(size_t k = 0; k < sizeof(lifts) / sizeof(lifts[0]); k++) {
        std::string tmp;
        tmp.reserve(out.size());
        size_t p = 0;
        size_t nl = strlen(lifts[k][0]);
        while(p < out.size()) {
            size_t hit = iframeTagFind(out, lifts[k][0], p);
            if(hit == std::string::npos) { tmp.append(out, p, out.size() - p); break; }
            tmp.append(out, p, hit - p);
            tmp.append(lifts[k][1]);
            p = hit + nl;
        }
        out.swap(tmp);
    }
    /* @import inside kept <style> blocks would queue CSS into the host
     * document's pipeline: drop the statements. */
    {
        std::string tmp;
        tmp.reserve(out.size());
        size_t p = 0;
        while(p < out.size()) {
            size_t hit = iframeTagFind(out, "@import", p);
            if(hit == std::string::npos) { tmp.append(out, p, out.size() - p); break; }
            tmp.append(out, p, hit - p);
            size_t semi = out.find(';', hit);
            p = (semi == std::string::npos) ? out.size() : semi + 1;
        }
        out.swap(tmp);
    }
    return out;
}

void EWebEngine::clearIframeCaches()
{
    for(auto& kv : m_iframeRenders) {
        EWebIframeRender& r = kv.second;
        r.doc = nullptr;
        if(r.surf != nullptr && m_port.gfx.surface_free != nullptr)
            m_port.gfx.surface_free(m_port.gfx.ud, r.surf);
        r.surf = nullptr;
        delete r.ctx;
        r.ctx = nullptr;
    }
    m_iframeRenders.clear();
    m_iframeHtml.clear();
}

void EWebEngine::renderIframeSurface(const std::string& url, int w, int h)
{
    /* ENGINE-THREAD ONLY (draw path). Lay out the cached frame HTML at the
     * iframe's laid-out content size and paint it into an offscreen surface.
     * The surface is capped: a long article renders its first screenfuls -
     * there is no nested scroll yet, and an unbounded bitmap would pin tens
     * of MB per frame. */
    auto hit = m_iframeHtml.find(url);
    if(hit == m_iframeHtml.end() || w <= 0 || h <= 0)
        return;
    if(w > 4096) w = 4096;
    if(h > 4096) h = 4096;
    EWebIframeRender& r = m_iframeRenders[url];
    if(r.surf != nullptr && r.w == w && r.h == h)
        return;
    if(r.surf != nullptr && m_port.gfx.surface_free != nullptr)
        m_port.gfx.surface_free(m_port.gfx.ud, r.surf);
    r.surf = nullptr;
    r.doc = nullptr;
    delete r.ctx;
    r.ctx = nullptr;

    uint64_t t0 = ticMs();
    std::string html = preprocessIframeHtml(hit->second);
    /* Sub-documents need the same UA defaults as the main page (div/p block
     * flow, head/title hidden): without them every unstyled tag renders
     * inline and the <title> text leaks into the frame. */
    if(m_iframeUaCss.empty() && !m_defaultCSSUrl.empty()) {
        int usz = 0;
        uint8_t* ub = EWebContainer::loadURL(&m_port, m_defaultCSSUrl, &usz);
        if(ub != nullptr) {
            m_iframeUaCss.assign((const char*)ub, (size_t)usz);
            free(ub);
        }
    }
    r.ctx = new litehtml::context();
    if(!m_iframeUaCss.empty())
        r.ctx->load_master_stylesheet(m_iframeUaCss.c_str());
    r.doc = litehtml::document::createFromString(html.c_str(), m_container, r.ctx);
    if(!r.doc)
        return;
    r.doc->render(w);
    int docH = r.doc->height();
    /* Fix22: remember the full extent and keep the live offset inside it; the
     * surface stays viewport-sized and is re-painted at the offset on scroll. */
    r.docH = docH;
    int maxScroll = docH - h;
    if(maxScroll < 0) maxScroll = 0;
    if(r.scrollY > maxScroll) r.scrollY = maxScroll;
    if(r.scrollY < 0) r.scrollY = 0;
    int sh = (docH > 0 && docH < h) ? docH : h;
    if(sh < 1) sh = 1;
    r.surf = m_port.gfx.surface_new(m_port.gfx.ud, w, sh);
    r.w = w;
    r.h = h;
    r.imgGen = m_iframeImageGen;
    if(r.surf == nullptr)
        return;
    if(m_port.gfx.fill_rect != nullptr)
        m_port.gfx.fill_rect(m_port.gfx.ud, r.surf, 0, 0, w, sh, 0xFFFFFFFFu);
    litehtml::position clip(0, 0, w, sh);
    r.doc->set_draw_vp_origin_y(0);
    r.doc->draw((litehtml::uint_ptr)r.surf, 0, -r.scrollY, &clip);
    r.paintedScrollY = r.scrollY;
    if(getenv("EWEB_IFRAMEDBG") != nullptr)
        fprintf(stderr, "[IFRAMEDBG] render url=%.80s box=%dx%d docH=%d cost=%u ms\n",
            url.c_str(), w, h, docH, (uint32_t)(ticMs() - t0));

    /* Bound the cache: a reader session flips through articles; keep the
     * three most recent renders and drop the rest. */
    while(m_iframeRenders.size() > 3) {
        auto victim = m_iframeRenders.begin();
        if(victim->first == url)
            ++victim;
        if(victim == m_iframeRenders.end())
            break;
        EWebIframeRender& vr = victim->second;
        vr.doc = nullptr;
        if(vr.surf != nullptr && m_port.gfx.surface_free != nullptr)
            m_port.gfx.surface_free(m_port.gfx.ud, vr.surf);
        delete vr.ctx;
        m_iframeRenders.erase(victim);
    }
}

void EWebEngine::drawIframe(const std::string& url, litehtml::uint_ptr hdc,
                            const litehtml::position& pos, const litehtml::position* clip)
{
    /* ENGINE-THREAD ONLY (el_iframe::draw -> container -> here). */
    eweb_surface_t* target = (eweb_surface_t*)hdc;
    if(target == nullptr || pos.width <= 0 || pos.height <= 0)
        return;
    if(m_port.gfx.blit == nullptr)
        return;
    renderIframeSurface(url, pos.width, pos.height);
    auto it = m_iframeRenders.find(url);
    if(it == m_iframeRenders.end() || it->second.surf == nullptr)
        return;
    EWebIframeRender& r = it->second;
    int sw = surfaceW(r.surf);
    int sh = surfaceH(r.surf);
    if(sw <= 0 || sh <= 0)
        return;
    /* Late-arriving article images or a Fix22 scroll offset change: re-paint
     * the kept sub-document into the same surface (layout is unchanged, only
     * the bitmap cache grew or the visible band moved). */
    if((r.imgGen != m_iframeImageGen || r.paintedScrollY != r.scrollY) && r.doc) {
        if(m_port.gfx.fill_rect != nullptr)
            m_port.gfx.fill_rect(m_port.gfx.ud, r.surf, 0, 0, sw, sh, 0xFFFFFFFFu);
        litehtml::position c(0, 0, sw, sh);
        r.doc->set_draw_vp_origin_y(0);
        r.doc->draw((litehtml::uint_ptr)r.surf, 0, -r.scrollY, &c);
        r.imgGen = m_iframeImageGen;
        r.paintedScrollY = r.scrollY;
    }
    /* Confine the blit to the frame box AND the incoming draw clip (strip /
     * ancestor overflow): source sub-rect matches the intersected dest. */
    int dx = pos.x, dy = pos.y, dw = pos.width, dh = pos.height;
    if(clip != nullptr) {
        int cx = clip->x, cy = clip->y;
        int cr = clip->x + clip->width, cb = clip->y + clip->height;
        if(dx < cx) { dw -= cx - dx; dx = cx; }
        if(dy < cy) { dh -= cy - dy; dy = cy; }
        if(dx + dw > cr) dw = cr - dx;
        if(dy + dh > cb) dh = cb - dy;
    }
    if(dw <= 0 || dh <= 0)
        return;
    int sx = dx - pos.x, sy = dy - pos.y;
    if(sx >= sw || sy >= sh)
        return;
    if(sx + dw > sw) dw = sw - sx;
    if(sy + dh > sh) dh = sh - sy;
    if(dw <= 0 || dh <= 0)
        return;
    m_port.gfx.blit(m_port.gfx.ud, r.surf, sx, sy, dw, dh, target, dx, dy, dw, dh);
}

bool EWebEngine::scrollIframeAt(int cx, int cy, int dy)
{
    /* ENGINE-THREAD ONLY (Fix22). Walk the hit chain for a rendered iframe and
     * move its sub-document offset. A frame pinned at its edge (or shorter
     * than its box) does not consume the gesture: the walk continues so the
     * browser scroll chaining reaches overflow ancestors / the main document. */
    for(litehtml::element* e = hitElementAt(cx, cy); e != nullptr; e = e->parent()) {
        const char* tag = e->get_tagName();
        if(tag == nullptr || strcmp(tag, "iframe") != 0)
            continue;
        const char* src = e->get_attr("src", "");
        if(src == nullptr || src[0] == 0)
            continue;
        std::string full = EWebContainer::getFullURL(&m_port, std::string(src), taskPageUrl());
        auto it = m_iframeRenders.find(full);
        if(it == m_iframeRenders.end())
            continue;
        EWebIframeRender& r = it->second;
        int maxScroll = r.docH - r.h;
        if(maxScroll <= 0)
            continue;
        int ns = r.scrollY + dy;
        if(ns < 0) ns = 0;
        if(ns > maxScroll) ns = maxScroll;
        if(ns == r.scrollY)
            continue;
        r.scrollY = ns;
        markContentDirty();
        /* Key paging does not arm the gesture paint window elsewhere; keep the
         * sub-document's new band prompt even under a 0-ms macrotask chain. */
        m_inputPaintUntil = ticMs() + 400;
        if(getenv("EWEB_IFRAMEDBG") != nullptr)
            fprintf(stderr, "[IFRAMEDBG] scroll url=%.60s y=%d/%d\n", full.c_str(), ns, maxScroll);
        return true;
    }
    return false;
}

bool EWebEngine::loadCSSContent(const std::string& url, const std::string& content)
{
    /* ENGINE-THREAD ONLY (called from processResults). The engine exclusively
     * owns the documents and contexts: parsed CSS marks the target doc
     * style/layout-dirty and the engine loop re-renders a frame. */
    if(m_pendingCss > 0) {
        m_pendingCss--;
    }
    /* processResults calls this only for a successful fetch. Keep this state
     * separate from m_seenCssUrls, which is marked before the request starts. */
    rememberLoadedCSS(url);
    bool res = false;
    if(!content.empty()) {
        /* @font-face blocks live in this sheet: queue their src blobs before
         * parsing so the glyphs land as early as possible. Relative urls
         * resolve against the sheet's own url. */
        scanFontFaces(content, url);
        uint64_t parse_start = ticMs();
        litehtml::context* ctx = m_activeContext;
        litehtml::document::ptr target_doc = m_doc;
        bool target_build = false;
        /* During a post-swap script run the visible doc is the live target;
         * only a real build (doc not yet swapped) redirects CSS to the build
         * context. */
        if((m_buildPhase != BUILD_IDLE && !m_jsPostSwapRun) || m_buildDoc != nullptr || m_defaultCssLoading) {
            ctx = m_buildTargetContext ? m_buildTargetContext : &m_buildContext;
            target_doc = m_buildDoc;
            target_build = true;
        }
        /* An in-flight chunked style update is stale once new master css
         * arrives: its epoch stamps would skip elements against the old
         * stylesheet set, so restart it from scratch. */
        if(target_doc) {
            target_doc->abort_style_step();
        }
        /* A <link media="..."> sheet whose media never matches this device
         * must not reach the master stylesheet: master selectors carry no
         * media list, so print-only rules would render on screen. */
        bool media_matches = true;
        std::string media_attr;
        pthread_mutex_lock(&m_cssMediaMutex);
        std::unordered_map<std::string, std::string>::iterator mit = m_cssMedia.find(url);
        if(mit != m_cssMedia.end())
            media_attr = mit->second;
        pthread_mutex_unlock(&m_cssMediaMutex);
        if(!media_attr.empty()) {
            litehtml::media_query_list::ptr mlist =
                litehtml::media_query_list::create_from_string(media_attr.c_str(), nullptr);
            if(mlist) {
                EWebContainer* media_cont = target_build ? m_buildContainer : m_container;
                if(media_cont) {
                    litehtml::media_features feat;
                    media_cont->get_media_features(feat);
                    mlist->apply_media_features(feat);
                    media_matches = mlist->is_used();
                }
            }
        }
        if(media_matches) {
            ctx->load_master_stylesheet(content.c_str());
        } else {
            EWEB_LOG("[ewebview] skip css (media mismatch): url=%s media=%s\n",
                url.c_str(), media_attr.c_str());
        }
        uint32_t parse_ms = (uint32_t)(ticMs() - parse_start);
        bool is_default_css = (!m_defaultCSSUrl.empty() && url == m_defaultCSSUrl);
        if(is_default_css) {
            m_defaultCssPrepared = true;
            m_defaultCssLoading = false;
        }
        EWEB_LOG("[ewebview] parse css: url=%s size=%d cost=%u ms\n", url.c_str(), (int)content.size(), parse_ms);
        if(target_doc) {
            if(target_build) {
                m_buildNeedsStyleUpdate = true;
            } else {
                if(!m_needsStyleUpdate)
                    m_styleNeedSince = ticMs();
                m_needsStyleUpdate = true;
            }
            markLayoutDirty(target_build);
            res = true;
        } else if(is_default_css) {
            if(m_buildPhase == BUILD_PRELOAD_CSS) {
                m_buildPhase = BUILD_CREATE_DOC;
            }
            res = true;
        }
    }
    return res;
}

bool EWebEngine::loadImageContent(const std::string& url, uint8_t* content, int sz)
{
    /* ENGINE-THREAD ONLY (called from processResults). The decoded bytes go
     * to the owning container's image cache and layout is marked dirty; the
     * engine loop re-renders a frame. */
    bool res = false;
    if(m_doc == nullptr && m_buildDoc == nullptr) {
        EWEB_LOG("[ewebview] image content deferred: no-doc url=%s hash=%08x size=%d\n",
            url.c_str(), debug_hash_text(url), sz);
        return false;
    }
    EWebContainer* target_container = m_container;
    litehtml::document::ptr target_doc = m_doc;
    bool target_build = false;
    if(m_buildDoc != nullptr && m_buildContainer != NULL) {
        target_container = m_buildContainer;
        target_doc = m_buildDoc;
        target_build = true;
    }
    EWEB_LOG("[ewebview] image content target: url=%s hash=%08x build=%d doc=%p container=%p size=%d\n",
        url.c_str(), debug_hash_text(url), target_build ? 1 : 0, (void*)target_doc, (void*)target_container, sz);
    if(content != NULL && sz > 0 && target_container != NULL && target_doc != nullptr) {
        uint64_t decode_start = ticMs();
        res = target_container->loadImageData(url, content, sz);
        uint32_t decode_ms = (uint32_t)(ticMs() - decode_start);
        EWEB_LOG("[ewebview] decode image: ok=%d size=%d cost=%u ms build=%d\n",
            res ? 1 : 0, sz, decode_ms, target_build ? 1 : 0);
        if(res && target_doc) {
            /* The bitmap is in the cache now, but the element was measured
             * without it: layout has to run again or the image stays 0x0. */
            markLayoutDirty(target_build);
        }
    }
    if(!res)
        EWEB_LOG("[ewebview] image content failed: url=%s hash=%08x size=%d\n",
            url.c_str(), debug_hash_text(url), sz);
    return res;
}

bool EWebEngine::mountDecodedImage(const std::string& url, eweb_surface_t* img)
{
    /* ENGINE-THREAD half of the worker-side decode: cache the finished
     * surface and mark layout dirty. O(1) - no decoding, no allocation-heavy
     * work here. */
    bool res = false;
    if(m_doc == nullptr && m_buildDoc == nullptr) {
        static int imgdbg5 = -1;
        if(imgdbg5 < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg5 = (e && e[0] == '1') ? 1 : 0; }
        if(imgdbg5)
            fprintf(stderr, "[IMGDBG] mount-nodoc url=%.90s img=%d phase=%d\n",
                url.c_str(), img ? 1 : 0, (int)m_buildPhase);
        EWEB_LOG("[ewebview] image mount deferred: no-doc url=%s hash=%08x\n",
            url.c_str(), debug_hash_text(url));
        return false;
    }
    EWebContainer* target_container = m_container;
    bool target_build = false;
    if(m_buildDoc != nullptr && m_buildContainer != NULL) {
        target_container = m_buildContainer;
        target_build = true;
    }
    if(img != NULL && target_container != NULL) {
        res = target_container->mountImage(url, img);
        if(res) {
            markLayoutDirty(target_build);
        }
    }
    static int imgdbg2 = -1;
    if(imgdbg2 < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg2 = (e && e[0] == '1') ? 1 : 0; }
    if(imgdbg2)
        fprintf(stderr, "[IMGDBG] mount url=%.90s img=%d res=%d build=%d\n",
            url.c_str(), img ? 1 : 0, res ? 1 : 0, target_build ? 1 : 0);
    return res;
}

bool EWebEngine::loadHtmlContent(const std::string& content)
{
    /* ENGINE-THREAD ONLY (called from processResults after the HTML fetch
     * lands). It resets the build state, strips <script> bodies, picks the
     * target context and kicks the build state machine. The engine
     * exclusively owns the documents; the loop renders frames and posts them
     * to the UI. */
    cleanupBuildResources();
    clearIframeCaches();   /* a new main document invalidates all frame renders */
    /* Inline <style> blocks can carry @font-face too: scan the raw document
     * text (relative src urls resolve against the document url) before the
     * script-stripping rewrite so the fetches start during the build. */
    scanFontFaces(content, m_currentHtmlUrl);
    m_buildTargetContext = (m_activeContext == &m_browser_context) ? &m_buildContext : &m_browser_context;
    m_buildTargetContext->master_css().clear();
    pthread_mutex_lock(&m_cssMediaMutex);
    m_cssMedia.clear();
    pthread_mutex_unlock(&m_cssMediaMutex);
    int stripped_scripts = 0;
    /* extract_scripts and the m_js* fields are engine-owned; no locking. */
    m_jsScripts.clear();
    m_jsScriptSrcs.clear();
    m_jsScriptIds.clear();
    m_jsScriptDeferred.clear();
    m_jsScriptAsync.clear();
    m_jsScriptAsyncProps.clear();
    m_jsImportMap.clear();
    m_jsScriptDone.clear();
    m_jsScriptRan.clear();
    m_jsScriptEls.clear();
    m_jsScriptComboBase.clear();
    m_jsScriptComboEnd.clear();
    m_jsIframeLoadEls.clear();
    m_jsHasInlineHandlers = false;
    m_jsOrigHtmlHadNoJs = false;
    m_jsCurScriptEl = nullptr;
    m_jsCurScriptElUrl.clear();
    m_jsBuildHasModules = false;
    m_jsStreamingSsr = false;
    /* Detect the `no-js` progressive-enhancement class on <html> before any
     * script runs. Pages like apple.com ship `<html class="no-js">` plus an
     * inline handler that strips it once JS is confirmed; their CSS exposes
     * hidden content under `.no-js`. If the engine's VM cannot complete async
     * hydration, we re-add the class after all scripts finish (see
     * jsRestoreNoJsFallback). */
    {
        std::string lower = content;
        for(char& ch : lower) ch = (char)::tolower((unsigned char)ch);
        size_t html_tag = lower.find("<html");
        if(html_tag != std::string::npos) {
            size_t html_end = lower.find('>', html_tag);
            if(html_end != std::string::npos) {
                std::string tag = lower.substr(html_tag, html_end - html_tag + 1);
                m_jsOrigHtmlHadNoJs = (tag.find("no-js") != std::string::npos);
            }
        }
    }
    /* Pre-process: unwrap <noscript> (expose no-JS fallback images with real
     * URLs) and lower <picture>/<source srcSet> to plain <img src> for litehtml
     * (which has no <picture> or srcSet support). */
    std::string preprocessed = preprocess_noscript_picture(content);
    /* Streaming-SSR detection: React 18 streaming shells ship hidden
     * <div id="S:n"> segments plus trailing inline $RC("B:n","S:n") reveal
     * scripts (and <template id="B:n"> placeholders). The reveal inline scripts
     * are the LAST slots in the script queue; the post-swap live budget must not
     * drop them or the streamed content stays hidden and the page paints blank.
     * Flag the build so the script runner grants the large skeleton budget. */
    if(preprocessed.find("id=\"S:") != std::string::npos &&
       preprocessed.find("$RC(") != std::string::npos)
        m_jsStreamingSsr = true;
    /* EWEB_HTMLDUMP=1: write the raw and preprocessed HTML of every navigation
     * to /tmp/eweb_raw.html and /tmp/eweb_preprocessed.html so SSR-markup
     * parity questions (noscript/picture/script presence) can be answered
     * offline. Gated: an unconditional dump is overwritten by any local probe
     * run before the live capture can be copied away. */
    if(::getenv("EWEB_HTMLDUMP") != nullptr) {
        FILE* _r = fopen("/tmp/eweb_raw.html", "w");
        if(_r) { fwrite(content.data(), 1, content.size(), _r); fclose(_r); }
        FILE* _dbg = fopen("/tmp/eweb_preprocessed.html", "w");
        if(_dbg) { fwrite(preprocessed.data(), 1, preprocessed.size(), _dbg); fclose(_dbg); }
    }
    std::vector<char> scriptAsync;   /* per-slot: 1 = async external <script src> */
    m_buildHtmlContent = extract_scripts(preprocessed, m_jsEnabled ? &m_jsScripts : nullptr,
                                         m_jsEnabled ? &m_jsScriptSrcs : nullptr,
                                         m_jsEnabled ? &m_jsScriptIds : nullptr,
                                         m_jsEnabled ? &m_jsScriptDeferred : nullptr,
                                         m_jsEnabled ? &scriptAsync : nullptr,
                                         m_jsEnabled ? &m_jsImportMap : nullptr,
                                         m_jsEnabled ? &m_jsHasInlineHandlers : nullptr,
                                         &m_jsBuildHasModules);
    /* Browser async-script ordering (DEFAULT ON): an `async` <script src> holds
     * no document-order slot in a real browser - it executes when its fetch
     * lands, which in practice is after the parser has already run every inline
     * script (including the end-of-body React streaming-SSR $RC(...) reveals).
     * Pure document order can let an async bundle's hydrateRoot fire BEFORE
     * those reveals, so hydration diffs against un-revealed Suspense markup;
     * keeping "reveals before hydrateRoot" is a necessary invariant for every
     * streaming-SSR site (it is not sufficient on its own - rokid's residual
     * #418/#423 needed the react-dom t5-widen patch in EWebJs.cc). Two
     * known-good shapes:
     *   - sites whose hydration entry is a "_client" ESM bundle (pinterest):
     *     provider chunks must stay EARLY (they settle data thenables) and only
     *     the entry moves last -> ewebOrderClientBundleLast;
     *   - everyone else (rokid/Next): every async chunk belongs to the app and
     *     must follow the inline reveals -> ewebOrderAsyncScriptsLast.
     * Must happen before m_jsScriptDone/m_jsScriptEls are assigned below so
     * they inherit the reordered slots. EWEB_NO_ASYNC_REORDER disables for A/B. */
    if(m_jsEnabled && ::getenv("EWEB_NO_ASYNC_REORDER") == nullptr) {
        bool hasClientBundle = false;
        for(size_t i = 0; i < m_jsScriptSrcs.size() && i < scriptAsync.size(); ++i)
            if(scriptAsync[i] && m_jsScriptSrcs[i].find("_client") != std::string::npos)
                { hasClientBundle = true; break; }
        if(::getenv("EWEB_CLIENT_LAST") != nullptr || hasClientBundle) {
            ewebOrderClientBundleLast(m_jsScripts, m_jsScriptSrcs, m_jsScriptIds,
                                      m_jsScriptDeferred, scriptAsync);
        } else {
            ewebOrderAsyncScriptsLast(m_jsScripts, m_jsScriptSrcs, m_jsScriptIds,
                                      m_jsScriptDeferred, scriptAsync);
        }
    }
    /* Persist the (post-reorder) async flags parallel to m_jsScripts so the
     * run sites can bracket readyState per script flavour (see the member). */
    m_jsScriptAsync = scriptAsync;
    /* Mark each slot ready/pending: an external <script src> starts pending and
     * is filled when its EWEB_TASK_SCRIPT fetch lands; inline bodies are ready
     * now. extract_scripts keeps m_jsScriptSrcs the same length as m_jsScripts. */
    m_jsScriptDone.assign(m_jsScripts.size(), 1);
    m_jsScriptRan.assign(m_jsScripts.size(), 0);
    /* The combo-split loop below inserts into EVERY parallel vector at
     * begin()+(i+k); ComboBase/End were only cleared above, so inserting at
     * a nonzero position into the empty vector ran past end() and memmove'd
     * from NULL (Dec-9 amap generation: /??AWSC combo at slot 1, sig=11
     * addr=-0x20 in vector<int>::insert). Size them with the rest here; the
     * post-loop assign still normalises every slot to -1. */
    m_jsScriptComboBase.assign(m_jsScripts.size(), -1);
    m_jsScriptComboEnd.assign(m_jsScripts.size(), -1);
    for(size_t i = 0; i < m_jsScriptSrcs.size() && i < m_jsScriptDone.size(); ++i) {
        if(!m_jsScriptSrcs[i].empty()) m_jsScriptDone[i] = 0;
    }
    stripped_scripts = (int)m_jsScripts.size();
    if(stripped_scripts > 0) {
        EWEB_LOG("[ewebview] extracted scripts: count=%d html_size=%d -> %d\n",
            stripped_scripts, (int)content.size(), (int)m_buildHtmlContent.size());
    }
    m_jsReparseCount = 0;
    /* document.write() output must be spliced and reparsed before anything is
     * shown, so such pages keep the legacy run-before-paint path. Every other
     * page defers its scripts to after BUILD_SWAP_DOC: the content paints
     * first and script results appear progressively (see BUILD_RUN_JS). */
    m_jsRunBeforePaint = false;
    /* Arm the pre-paint wall clock only for the pages that actually take the
     * run-before-paint path; it is what bounds the first paint (see
     * kJsPrePaintBudgetMs). Reset by the next navigation. */
    for(size_t i = 0; i < m_jsScripts.size(); ++i) {
        if(m_jsScripts[i].find("document.write") != std::string::npos) {
            m_jsRunBeforePaint = true;
            break;
        }
    }
    /* Paint-first page: its scripts only run after BUILD_SWAP_DOC, so their
     * fetches must not contend with the render-blocking sheets first paint
     * waits on. Hold them queued until the sheets drain (releaseScriptHold
     * in BUILD_RENDER_DOC / swap / teardown). Run-before-paint pages keep
     * the parallel fetch: there the scripts themselves gate the paint. */
    pthread_mutex_lock(&m_taskMutex);
    m_holdScriptsForCss = !m_jsRunBeforePaint;
    pthread_mutex_unlock(&m_taskMutex);
    m_jsPrePaintAt = m_jsRunBeforePaint ? ticMs() : 0;
    m_jsAbortPrePaint = false;
    m_jsPrePaintCut = false;
    m_jsRunawaySrcs.clear();
    m_jsNextScript = 0;
    m_jsInjectDone = false;
    m_jsScriptWaitSince = 0;
    m_jsPostSwapRun = false;
    m_jsPostSwapAt = 0;
    m_postSwapSkelLatch = false;
    m_jsLoadFired = false;
    m_buildHtmlUrl = m_currentHtmlUrl;
    /* Kick the background ES-module prefetch (document URL is now set):
     * workers start pulling the module <script src>s and import-map targets,
     * and fan out along each fetched body's import graph, so the VM's
     * synchronous module evaluation mostly hits the cache instead of the
     * network. */
    jsSeedPrefetch();
    if(!m_defaultCSSUrl.empty()) {
        m_buildPhase = BUILD_PRELOAD_CSS;
    } else {
        m_defaultCssPrepared = true;
        m_buildPhase = BUILD_CREATE_DOC;
    }

    pthread_mutex_lock(&m_taskMutex);
    m_taskQueue.clear();
    /* This document is now the initiator for everything it queues while being
     * built (CSS, images), so its subresources are same-site requests of it. */
    m_taskPageUrl = m_buildHtmlUrl;
    pthread_mutex_unlock(&m_taskMutex);

    if(!m_defaultCSSUrl.empty()) {
        bool queued = false;
        if(!m_defaultCssPrepared && !m_defaultCssLoading) {
            rememberCSS(m_defaultCSSUrl);
            m_defaultCssLoading = true;
            queued = true;
        }
        if(queued) {
            m_pendingCss++;
            EWebTask task;
            task.url = m_defaultCSSUrl;
            task.type = EWEB_TASK_CSS;
            task.loading = false;
            if(!addTask(task)) {
                m_pendingCss--;
                m_defaultCssLoading = false;
                m_defaultCssPrepared = true;
                if(m_buildPhase == BUILD_PRELOAD_CSS) {
                    m_buildPhase = BUILD_CREATE_DOC;
                }
            }
        }
    }

    /* Queue external <script src> fetches in document order. Each resolves
     * against the page URL; the result fills the matching slot(s) and re-arms
     * the RUN_JS step so runNextPageScript proceeds past it. m_taskPageUrl was
     * just set to this document, so the fetch is a same-site subresource. */
    for(size_t i = 0; i < m_jsScriptSrcs.size(); ++i) {
        if(m_jsScriptSrcs[i].empty()) continue;
        std::string abs = EWebContainer::getFullURL(&m_port, m_jsScriptSrcs[i], m_currentHtmlUrl);
        if(abs.empty()) {
            if(i < m_jsScriptDone.size()) m_jsScriptDone[i] = 1;   /* unresolvable: skip, never block */
            continue;
        }
        /* CDN combo ("/??a,b,c"): one slot per component so a watchdog cut on a
         * hanging middle component cannot discard the ones after it. */
        std::vector<std::string> parts = ewebSplitComboUrl(abs);
        /* EWEB_COMBODBG (temp): the Dec-9 amap page generation crashes inside
         * the combo-split vector inserts (memmove src=NULL). Log the parallel
         * vector sizes and the insert position to find the misalignment. */
        if(::getenv("EWEB_COMBODBG") != nullptr)
            fprintf(stderr, "[combodbg] i=%zu parts=%zu srcs=%zu scripts=%zu ids=%zu defer=%zu async=%zu done=%zu ran=%zu cb=%zu ce=%zu url=%.100s\n",
                    i, parts.size(), m_jsScriptSrcs.size(), m_jsScripts.size(),
                    m_jsScriptIds.size(), m_jsScriptDeferred.size(),
                    m_jsScriptAsync.size(), m_jsScriptDone.size(),
                    m_jsScriptRan.size(), m_jsScriptComboBase.size(),
                    m_jsScriptComboEnd.size(), abs.c_str());
        m_jsScriptSrcs[i] = parts[0];
        for(size_t k = 1; k < parts.size(); ++k) {
            m_jsScriptSrcs.insert(m_jsScriptSrcs.begin() + (long)(i + k), parts[k]);
            m_jsScripts.insert(m_jsScripts.begin() + (long)(i + k), std::string());
            m_jsScriptIds.insert(m_jsScriptIds.begin() + (long)(i + k), std::string());
            /* Split parts inherit the parent tag's defer/module flavour. */
            m_jsScriptDeferred.insert(m_jsScriptDeferred.begin() + (long)(i + k),
                                      (i < m_jsScriptDeferred.size()) ? m_jsScriptDeferred[i] : false);
            m_jsScriptAsync.insert(m_jsScriptAsync.begin() + (long)(i + k),
                                   (i < m_jsScriptAsync.size()) ? m_jsScriptAsync[i] : 0);
            m_jsScriptDone.insert(m_jsScriptDone.begin() + (long)(i + k), 0);
            m_jsScriptRan.insert(m_jsScriptRan.begin() + (long)(i + k), 0);
            m_jsScriptComboBase.insert(m_jsScriptComboBase.begin() + (long)(i + k), -1);
            m_jsScriptComboEnd.insert(m_jsScriptComboEnd.begin() + (long)(i + k), -1);
        }
        i += parts.size() - 1;
        for(size_t k = 0; k < parts.size(); ++k) {
            EWebTask task;
            task.url = parts[k];
            task.type = EWEB_TASK_SCRIPT;
            task.loading = false;
            addTask(task);
        }
    }
    /* Parser-extracted slots have no live source element; keep this vector
     * index-aligned so later dynamically inserted scripts receive load/error
     * on the element that actually owns their queue slot. */
    m_jsScriptEls.assign(m_jsScripts.size(), nullptr);
    m_jsScriptComboBase.assign(m_jsScripts.size(), -1);
    m_jsScriptComboEnd.assign(m_jsScripts.size(), -1);

    setBuildStatus("preparing document", 5);
    EWEB_LOG("[ewebview] build queued: content_size=%d client=%dx%d\n",
        (int)content.size(), m_clientWidth, m_clientHeight);
    return true;
}

void EWebEngine::pushResult(const EWebResult& result)
{
    /* Download-worker thread. Hand the fetched/decoded payload to the engine
     * via the result queue, then wake the engine out of its park so a page
     * load never waits out an idle timeout for data that already arrived.
     * The signal is outside the result lock (no nesting: postCommand takes
     * only m_cmdMutex, the loop's park re-checks the result queue first). */
    pthread_mutex_lock(&m_resultMutex);
    m_resultQueue.push_back(result);
    if(result.type == EWEB_TASK_IMAGE) {
        static int imgdbg7 = -1;
        if(imgdbg7 < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg7 = (e && e[0] == '1') ? 1 : 0; }
        if(imgdbg7)
            fprintf(stderr, "[IMGDBG] push url=%.80s img=%d ok=%d q=%d\n",
                result.url.c_str(), result.image ? 1 : 0, result.ok ? 1 : 0, (int)m_resultQueue.size());
        EWEB_LOG("[ewebview] push image result: queue=%d url=%s hash=%08x ok=%d size=%d\n",
            (int)m_resultQueue.size(), result.url.c_str(), debug_hash_text(result.url),
            result.ok ? 1 : 0, (int)result.content.size());
    }
    pthread_mutex_unlock(&m_resultMutex);
    pthread_cond_signal(&m_cmdCond);
}

/* Index of the first result the engine can consume right now, or q.size().
 * An image result is HELD (left in place, skipped) during a pre-swap build
 * (hold_images): the page on screen owns the caches again only once
 * m_jsPostSwapRun starts.
 * It used to be popped and re-inserted at the HEAD instead, which wedged the
 * queue behind it: a late image of the page being left (in-flight fetches
 * survive engineDropPendingWork) landed ahead of the new page's stylesheets,
 * so BUILD_RENDER_DOC waited out kFirstPaintCssWaitMs on sheets that had
 * already arrived, and the non-empty queue kept the loop from parking - a
 * flat-out spin posting one EUET_BUILD_STATUS per iteration for the whole
 * wait (millions of UI events on a back-and-forth navigation). */
static size_t firstReadyResult(const std::vector<EWebResult>& q, bool hold_images)
{
    size_t i = 0;
    while(i < q.size() && hold_images && q[i].type == EWEB_TASK_IMAGE)
        ++i;
    return i;
}

bool EWebEngine::getResult(EWebResult& result)
{
    /* ENGINE-THREAD ONLY (reads the build state). */
    bool hold_images = (m_buildPhase != BUILD_IDLE && !m_jsPostSwapRun);
    pthread_mutex_lock(&m_resultMutex);
    size_t at = firstReadyResult(m_resultQueue, hold_images);
    if(at >= m_resultQueue.size()) {
        pthread_mutex_unlock(&m_resultMutex);
        return false;
    }
    result = m_resultQueue[at];
    m_resultQueue.erase(m_resultQueue.begin() + at);
    if(result.type == EWEB_TASK_IMAGE) {
        EWEB_LOG("[ewebview] pop image result: remain=%d url=%s hash=%08x ok=%d size=%d\n",
            (int)m_resultQueue.size(), result.url.c_str(), debug_hash_text(result.url),
            result.ok ? 1 : 0, (int)result.content.size());
    }
    pthread_mutex_unlock(&m_resultMutex);
    return true;
}

bool EWebEngine::processResults()
{
    EWebResult result;
    bool drive_build = false;
    {
        static int imgdbgB = -1;
        if(imgdbgB < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbgB = (e && e[0] == '1') ? 1 : 0; }
        if(imgdbgB) {
            static uint32_t s_pr_calls = 0;
            s_pr_calls++;
            /* Sample 1-in-2000 to keep the log readable; the point is to prove
             * the engine still reaches processResults while image results
             * pile up undelivered. */
            if(s_pr_calls % 2000 == 1) {
                pthread_mutex_lock(&m_resultMutex);
                int qsz = (int)m_resultQueue.size();
                pthread_mutex_unlock(&m_resultMutex);
                fprintf(stderr, "[IMGDBG] processResults poll#%u q=%d phase=%d postswap=%d t=%u\n",
                    s_pr_calls, qsz, (int)m_buildPhase, m_jsPostSwapRun ? 1 : 0, (uint32_t)ticMs());
            }
        }
    }
    if(!getResult(result)) {
        return false;
    }

    /* A post-swap script run (m_jsPostSwapRun) is not a build for results:
     * the page on screen owns the caches, so images must keep landing in it
     * instead of stalling behind a script that may run for many ticks.
     * Stylesheets are NOT deferred: loadCSSContent() routes them into the
     * build context while a build is in flight, and BUILD_RENDER_DOC waits
     * for them to drain so the first paint carries the author CSS instead
     * of an unstyled skeleton that restyles live seconds later.
     * Images that cannot land yet are held inside getResult() (see
     * firstReadyResult), never popped, so they do not block what follows. */

    uint64_t process_start = ticMs();
    EWEB_LOG("[ewebview] process result: type=%d ok=%d size=%d\n",
        result.type, result.ok ? 1 : 0, (int)result.content.size());
    if(result.type == EWEB_TASK_SCRIPT) {
        /* Fill every still-pending slot whose resolved src matches this URL
         * (addTask dedups by URL, so one fetch serves duplicate includes). A
         * failed fetch still marks the slot done with an empty body, so a
         * classic-script run never wedges behind a script that 404'd. Handled
         * before the ok/!ok split so both outcomes reach it. */
        bool filled = false;
        for(size_t i = 0; i < m_jsScriptSrcs.size(); ++i) {
            if(i < m_jsScriptDone.size() && !m_jsScriptDone[i] && m_jsScriptSrcs[i] == result.url) {
                if(i < m_jsScripts.size())
                    m_jsScripts[i] = result.ok ? result.content : std::string();
                m_jsScriptDone[i] = 1;
                filled = true;
                if(getenv("EWEB_SCRIPTDBG") != nullptr &&
                   (result.url.find("fireyejs") != std::string::npos ||
                    result.url.find("et_f.js") != std::string::npos))
                    fprintf(stderr, "[scripttime] ready t=%llu slot=%zu url=%s\n",
                            (unsigned long long)ticMs(), i, result.url.c_str());
            }
        }
        EWEB_LOG("[ewebview] script result: url=%s ok=%d size=%d\n",
            result.url.c_str(), result.ok ? 1 : 0, (int)result.content.size());
        /* A force-async dynamic <script> (browser default) does not block the
         * ordered queue, so the build may already be BUILD_IDLE when its fetch
         * lands (web.wechat.com's ~25s checkLogin long-poll). Re-arm the run
         * phase so the late body executes and fires load; otherwise the login
         * retry loop never sees the 408 and stalls. */
        if(filled && m_buildPhase == BUILD_IDLE && m_jsVm != nullptr) {
            m_jsPostSwapRun = true;
            m_jsPostSwapAt = ticMs();
            m_postSwapSkelLatch = false;
            m_buildPhase = BUILD_RUN_JS;
        }
        m_deferBuildStep = true;   /* resume BUILD_RUN_JS past the filled slot */
        pthread_mutex_lock(&m_resultMutex);
        bool has_more_scripts = !m_resultQueue.empty();
        pthread_mutex_unlock(&m_resultMutex);
        return has_more_scripts;
    }
    if(!result.ok) {
        if(result.type == EWEB_TASK_IMAGE) {
            EWEB_LOG("[ewebview] image load failed\n");
            /* The fetch itself failed (network error / 404): settle any img
             * parked on this url's onerror. */
            jsFireImgElEvent(result.url, "error");
        }
        if(result.type == EWEB_TASK_CSS) {
            forgetCSS(result.url);
            /* Release the pending-sheet slot on failure too: the first-paint
             * gate and the visible doc's style walk both wait on m_pendingCss,
             * and a 404'd sheet must not make them wait out their caps. */
            if(m_pendingCss > 0)
                m_pendingCss--;
            /* A dynamic <link> that parked its chunk promise on onerror must be
             * told the sheet failed, else the chunk promise strands forever. */
            jsFireLinkElEvent(result.url, "error");
            if(result.url == m_defaultCSSUrl) {
                m_defaultCssLoading = false;
                m_defaultCssPrepared = true;
                if(m_buildPhase == BUILD_PRELOAD_CSS) {
                    m_buildPhase = BUILD_CREATE_DOC;
                }
                drive_build = true;
            }
        }
    } else if(result.type == EWEB_TASK_HTML) {
        m_currentHtmlUrl = result.url;
        /* The visible page's URL changed: post it so the UI thread refreshes
         * the address bar / session history and fires the on_url hook there
         * (the engine never touches the embedder). */
        { EWebUiEvent uev; uev.kind = EUET_URL; uev.text = result.url; postUiEvent(uev); }
        loadHtmlContent(result.content);
        drive_build = true;
    }
    else if(result.type == EWEB_TASK_FONT_FACE) {
        /* ENGINE-THREAD ONLY: register the downloaded blob with the port
         * under its CSS family. The port bumps its webfont generation, which
         * invalidates every live font handle (their next measurement or draw
         * re-resolves the family list), so all that is left here is to mark
         * both documents dirty after refreshing the cached fallback metrics. */
        if(result.ok && !result.family.empty() && m_port.font.webfont_add) {
            m_port.font.webfont_add(m_port.font.ud, result.family.c_str(),
                (const unsigned char*)result.content.data(), (int)result.content.size());
            if(m_container) m_container->invalidate_font_widths();
            if(m_buildContainer) m_buildContainer->invalidate_font_widths();
            if(m_doc) m_doc->refresh_font_metrics();
            if(m_buildDoc) m_buildDoc->refresh_font_metrics();
            EWEB_LOG("[ewebview] webfont registered: family=%s size=%d\n",
                result.family.c_str(), (int)result.content.size());
            if(getenv("EWEB_FONTDBG") != nullptr)
                fprintf(stderr, "[fontdbg] registered family=%s size=%d\n",
                    result.family.c_str(), (int)result.content.size());
            m_needsStyleUpdate = true;
            m_needsLayout = true;
            if(m_buildPhase != BUILD_IDLE) {
                m_buildNeedsStyleUpdate = true;
                m_buildNeedsLayout = true;
            }
            drive_build = true;
        } else if(getenv("EWEB_FONTDBG") != nullptr) {
            fprintf(stderr, "[fontdbg] fetch-fail ok=%d family=%s url=%s\n",
                (int)result.ok, result.family.c_str(), result.url.c_str());
        }
    }
    else if(result.type == EWEB_TASK_CSS) {
        loadCSSContent(result.url, result.content);
        /* Settle any dynamic <link rel=stylesheet> that parked its chunk promise
         * on onload (Rspack miniCss): the sheet is now applied. */
        jsFireLinkElEvent(result.url, "load");
    }
    else if(result.type == EWEB_TASK_IFRAME) {
        /* Raw frame HTML landed: cache it and repaint so the next draw can
         * lay out the static sub-document at the frame's laid-out size. */
        if(result.ok && !result.content.empty()) {
            m_iframeHtml[result.url] = result.content;
            if(getenv("EWEB_IFRAMEDBG") != nullptr)
                fprintf(stderr, "[IFRAMEDBG] html cached url=%.100s sz=%d\n",
                    result.url.c_str(), (int)result.content.size());
            markContentDirty();
        }
    }
    else if(result.type == EWEB_TASK_IMAGE) {
        static int imgdbg4 = -1;
        if(imgdbg4 < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg4 = (e && e[0] == '1') ? 1 : 0; }
        if(imgdbg4)
            fprintf(stderr, "[IMGDBG] dispatch url=%.80s img=%d ok=%d mdoc=%d bdoc=%d phase=%d\n",
                result.url.c_str(), result.image ? 1 : 0, result.ok ? 1 : 0,
                m_doc ? 1 : 0, m_buildDoc ? 1 : 0, (int)m_buildPhase);
        bool mounted = false;
        if(result.image != nullptr) {
            mounted = mountDecodedImage(result.url, result.image);
            if(mounted) {
                result.image = nullptr; /* ownership moved into the cache */
            }
        } else {
            mounted = loadImageContent(result.url, (uint8_t*)result.content.data(), (int)result.content.size());
        }
        if(!mounted) {
            bool retry_later = (m_doc == nullptr && m_buildDoc == nullptr);
            static int imgdbg6 = -1;
            if(imgdbg6 < 0) { const char* e = getenv("EWEB_IMGDBG"); imgdbg6 = (e && e[0] == '1') ? 1 : 0; }
            if(imgdbg6)
                fprintf(stderr, "[IMGDBG] dispatch-fail url=%.80s retry=%d img=%d phase=%d\n",
                    result.url.c_str(), retry_later ? 1 : 0, result.image ? 1 : 0, (int)m_buildPhase);
            if(retry_later) {
                pthread_mutex_lock(&m_resultMutex);
                m_resultQueue.insert(m_resultQueue.begin(), result);
                pthread_mutex_unlock(&m_resultMutex);
                EWEB_LOG("[ewebview] image result requeued: url=%s hash=%08x size=%d\n",
                    result.url.c_str(), debug_hash_text(result.url), (int)result.content.size());
            } else {
                /* Permanent failure (no doc to retry into, or the decode/mount
                 * failed): settle any img parked on this url's onerror. */
                jsFireImgElEvent(result.url, "error");
                if(result.image != nullptr) {
                    /* Not requeued and not mounted: release the decoded surface. */
                    m_port.gfx.surface_free(m_port.gfx.ud, result.image);
                    result.image = nullptr;
                }
            }
        } else {
            /* Settle any img parked on this url's onload (React's preload-then-
             * append waits on it; see jsMaybePreloadImage). No-op when no script
             * set this src (a parser-path image never registers a waiter). */
            jsFireImgElEvent(result.url, "load");
            /* A newly mounted bitmap may belong to a cached static iframe
             * render: bump the generation so its next paint re-draws the
             * sub-document (article images arrive after the first render). */
            if(!m_iframeRenders.empty()) {
                m_iframeImageGen++;
                markContentDirty();
            }
        }
    }
    EWEB_LOG("[ewebview] process result total: type=%d cost=%u ms\n",
        result.type, (uint32_t)(ticMs() - process_start));

    if(drive_build) {
        m_deferBuildStep = true;
    }

    pthread_mutex_lock(&m_resultMutex);
    bool has_more_results = !m_resultQueue.empty();
    pthread_mutex_unlock(&m_resultMutex);
    return has_more_results;
}

void EWebEngine::markLayoutDirty(bool build)
{
    uint64_t now = ticMs();
    if(build) {
        m_buildNeedsLayout = true;
        /* Keep the original dirty-since stamp: it is what bounds the wait
         * when arrivals keep refreshing m_buildLayoutDirtyAt. */
        if(m_buildLayoutDirtySince == 0) {
            m_buildLayoutDirtySince = now;
        }
        m_buildLayoutDirtyAt = now;
    } else {
        m_needsLayout = true;
        if(m_layoutDirtySince == 0) {
            m_layoutDirtySince = now;
        }
        m_layoutDirtyAt = now;
    }
}

void EWebEngine::markContentDirty()
{
    m_contentDirty = true;
    if(m_contentDirtySince == 0) {
        m_contentDirtySince = ticMs();
    }
}

bool EWebEngine::applyPendingLayoutUpdates()
{
    /* ENGINE-THREAD ONLY. Runs the chunked master-style pass and the
     * debounced re-layout for both the build doc and the visible doc. On the
     * engine thread there is no UI-responsiveness constraint to trade
     * against: this thread exclusively owns the docs, and the wall-clock
     * budget now only bounds how long a single update_master_styles chunk
     * runs before the loop returns to drain commands and render a frame. */
    bool updated = false;
    uint64_t now = ticMs();

    /* One chunked style step per pass, shared by the build doc and the
     * visible doc (build first). A step already in flight skips the
     * debounce/pending gates so it always keeps making progress. */
    litehtml::document* style_doc = nullptr;
    bool style_build = false;
    if(m_buildDoc && m_buildNeedsStyleUpdate) {
        style_doc = m_buildDoc;
        style_build = true;
    } else if(m_doc && m_needsStyleUpdate &&
            (m_styleStepInFlight || m_pendingCss <= 0 ||
             (m_styleNeedSince != 0 && (now - m_styleNeedSince) > kStyleMaxWaitMs) ||
             (m_layoutDirtyAt != 0 && (now - m_layoutDirtyAt) > 3000))) {
        style_doc = m_doc;
    }
    bool style_step_running = m_styleStepInFlight ||
            (style_doc != nullptr && style_doc->style_step_active());
    if(style_doc != nullptr && !style_step_running &&
            !style_build && m_layoutDirtyAt != 0 &&
            (now - m_layoutDirtyAt) < kLayoutDebounceMs) {
        style_doc = nullptr; /* fresh start stays behind the debounce gate */
    }
    if(style_doc != nullptr && !style_build &&
            (m_styleStepInFlight || style_doc->style_step_active()) &&
            m_layoutDirtyAt != 0 && (now - m_layoutDirtyAt) > 3000) {
        /* 3s force point hit while a step was in flight: the stylesheet set
         * may have grown since it started, so restart the walk from scratch.
         * The next tick begins a fresh phase-0 chunk. */
        style_doc->abort_style_step();
        m_styleStepInFlight = false;
        style_doc = nullptr;
    }
    if(style_doc != nullptr) {
        uint64_t chunk_start = ticMs();
        bool done = style_doc->update_master_styles_step(chunk_start + kStyleBudgetIdleMs);
        uint32_t chunk_ms = (uint32_t)(ticMs() - chunk_start);
        m_styleStepInFlight = !done;
        if(done) {
            if(style_build) {
                EWEB_LOG("[ewebview] apply build styles: %u ms (chunked)\n", chunk_ms);
                m_buildNeedsStyleUpdate = false;
            } else {
                EWEB_LOG("[ewebview] apply css-update: chunk=%u ms (chunked)\n", chunk_ms);
                m_needsStyleUpdate = false;
                m_styleNeedSince = 0;
                /* Layout now reflects the final styles; ask for one render. */
                markLayoutDirty(false);
            }
            updated = true;
        } else {
            EWEB_LOG("[ewebview] style step chunk: %u ms phase=%d stamped=%u visits=%u\n",
                chunk_ms, style_doc->style_step_phase(),
                style_doc->style_step_stamped(), style_doc->style_step_visits());
        }
    }

    /* The style chunk above can take its whole budget, so re-read the clock:
     * the caps below are wall-clock promises to the user. */
    now = ticMs();

    if(m_buildDoc) {
        bool build_quiet = (m_buildLayoutDirtyAt == 0 ||
                (now - m_buildLayoutDirtyAt) >= kLayoutDebounceMs);
        bool build_forced = (m_buildLayoutDirtySince != 0 &&
                (now - m_buildLayoutDirtySince) >= kLayoutMaxWaitMs);
        if(!style_build && (m_buildNeedsStyleUpdate || m_buildNeedsLayout) &&
                !build_quiet && !build_forced) {
            return updated;
        }
        /* While the build doc's style step is in flight
         * m_buildNeedsStyleUpdate stays set, so the render below waits for
         * the walk to complete. */
        if(!m_buildAbort && !m_buildNeedsStyleUpdate && m_buildNeedsLayout) {
            uint64_t render_start = ticMs();
            m_buildDoc->render(m_clientWidth);
            uint32_t render_ms = (uint32_t)(ticMs() - render_start);
            EWEB_LOG("[ewebview] render(build-pending): %u ms forced=%d\n",
                render_ms, build_forced ? 1 : 0);
            m_buildNeedsLayout = false;
            m_buildLayoutDirtyAt = 0;
            m_buildLayoutDirtySince = 0;
            updated = true;
        }
    } else {
        m_buildNeedsStyleUpdate = false;
        m_buildNeedsLayout = false;
        m_buildLayoutDirtyAt = 0;
        m_buildLayoutDirtySince = 0;
    }

    if(m_doc) {
        /* Render only once this doc's chunked style update has completed;
         * laying out half-styled content would just be thrown away. A step
         * running for the build doc does not block the visible doc. */
        bool style_pending = m_needsStyleUpdate ||
                (m_styleStepInFlight && style_doc == m_doc);
        bool quiet = (m_layoutDirtyAt == 0 ||
                (now - m_layoutDirtyAt) >= kLayoutDebounceMs);
        bool forced = (m_layoutDirtySince != 0 &&
                (now - m_layoutDirtySince) >= kLayoutMaxWaitMs);
        /* Images keep landing while stylesheets are still in flight, and
         * m_pendingCss > 0 postpones the style walk itself. Without this cap
         * a freshly displayed page holds every image at its pre-arrival 0x0
         * box until the last sheet lands, so past the cap lay out
         * progressively; the style walk marks layout dirty again when it
         * finishes and the page settles on the fully styled layout. */
        bool behind_style = style_pending && m_layoutDirtySince != 0 &&
                (now - m_layoutDirtySince) >= kLayoutBehindStyleMs;
        /* A pending build abort skips the re-layout: the engine loop is about
         * to tear the build down and swap or keep the visible doc, so a full
         * render() pass here would be thrown away. buildAbortRequested() is
         * phase-gated, so the stale flag left by a STOP on an idle page does
         * not freeze the visible page - its layout, still marked dirty, runs
         * on the next pass once the flag clears in cleanupBuildResources. */
        if(!buildAbortRequested() && m_needsLayout && (quiet || forced) && (!style_pending || behind_style)) {
            uint64_t render_start = ticMs();
            m_doc->render(m_clientWidth);
            uint32_t layout_ms = (uint32_t)(ticMs() - render_start);
            EWEB_LOG("[ewebview] render(pending): %u ms forced=%d behind_style=%d\n",
                layout_ms, forced ? 1 : 0, behind_style ? 1 : 0);
            m_needsLayout = false;
            m_layoutDirtyAt = 0;
            m_layoutDirtySince = 0;
            markContentDirty();
            updated = true;
        }
    } else {
        m_needsStyleUpdate = false;
        m_styleNeedSince = 0;
        m_needsLayout = false;
        m_layoutDirtyAt = 0;
        m_layoutDirtySince = 0;
        m_styleStepInFlight = false;
    }

    return updated;
}

void EWebEngine::advanceBuildStep()
{
    if(m_buildPhase == BUILD_IDLE) {
        return;
    }

    /* A termination request (stop, address-bar load, reload, link click)
     * raised m_buildAbort - possibly from the UI thread while this build was
     * mid-parse. Throw the half-built page away in the engine's own context.
     * The pending navigation is the page the user just asked for, so it must
     * survive cleanupBuildResources(), which clears it as part of the
     * teardown. */
    if(m_buildAbort) {
        std::string pending_nav = m_jsPendingNav;
        cleanupBuildResources();
        m_jsPendingNav = pending_nav;
        EWEB_LOG("[ewebview] build aborted\n");
        return;
    }

    if(m_buildPhase == BUILD_PRELOAD_CSS) {
        setBuildStatus("loading styles", 15);
        bool ready = m_defaultCssPrepared || m_defaultCSSUrl.empty();
        bool waiting = m_defaultCssLoading;
        if(ready || !waiting) {
            m_buildPhase = BUILD_CREATE_DOC;
        }
        return;
    }

    if(m_buildPhase == BUILD_CREATE_DOC) {
        setBuildStatus("building document", 45);
        if(!m_buildTargetContext) {
            m_buildTargetContext = (m_activeContext == &m_browser_context) ? &m_buildContext : &m_browser_context;
            m_buildTargetContext->master_css().clear();
        }
        if(m_buildContainer) {
            delete m_buildContainer;
            m_buildContainer = nullptr;
        }
        if(m_buildDoc) {
            delete m_buildDoc;
            m_buildDoc = nullptr;
        }
        litehtml::context* build_ctx = m_buildTargetContext ? m_buildTargetContext : &m_buildContext;
        build_ctx->set_fast_mode(true);
        m_buildContainer = new EWebContainer(&m_port, this);
        m_buildContainer->set_client_size(m_clientWidth, m_clientHeight);
        /* Page URL drives relative/root-relative resolution for stylesheets
         * and images discovered while the DOM is being created. */
        m_buildContainer->set_base_url(m_buildHtmlUrl.c_str());
        m_buildContainer->setDeferImageLoad(true);
        m_buildContainer->resetPerfStats();
        if(m_buildHtmlContent.empty()) {
            EWEB_LOG("[ewebview] BUILD_CREATE_DOC: empty content, aborting build\n");
            m_buildPhase = BUILD_FAILED;
            setBuildStatus("no content to render", 100);
            return;
        }
        uint64_t create_start = ticMs();
        /* The parse is the longest single litehtml call (whole-DOM build). It
         * runs on the engine thread, so it can never freeze the embedder -
         * but it must still be interruptible: a STOP/NAVIGATE/RELOAD raised
         * m_buildAbort from the UI thread, and the container's
         * create_element/text_width callbacks poll it (buildAbortRequested)
         * so the parse unwinds fast. */
        if(getenv("MARIO_HTTPDBG") != nullptr) {
            const std::string& h = m_buildHtmlContent;
            fprintf(stderr, "[httpdbg] DOC len=%u tail=%.120s\n", (unsigned)h.size(),
                    h.size() > 120 ? h.c_str() + h.size() - 120 : h.c_str());
            const char* dp = getenv("MARIO_DOCDUMP");
            if(dp != nullptr) {
                FILE* f = fopen(dp, "wb");
                if(f != nullptr) { fwrite(h.data(), 1, h.size(), f); fclose(f); }
            }
        }
        m_buildDoc = litehtml::document::createFromString(m_buildHtmlContent.c_str(), m_buildContainer, build_ctx);
        uint32_t create_ms = (uint32_t)(ticMs() - create_start);
        if(m_buildAbort) {
            /* A termination request landed mid-parse; the half-built doc is
             * discarded at the top of the next advanceBuildStep. */
            return;
        }
        if(!m_buildDoc) {
            m_buildPhase = BUILD_FAILED;
            setBuildStatus("document build failed", 100);
            return;
        }
        EWEB_LOG("[ewebview] create dom: %u ms\n", create_ms);
        /* Restore script-applied DOM mutations lost when a document.write()
         * reparse rebuilt the doc from source; a no-op on the first pass. */
        replayJsMutations();
        /* Only document.write() pages still run their scripts before the
         * first paint; everything else paints first and runs its scripts in
         * the post-swap BUILD_RUN_JS phase so results show up
         * progressively. */
        m_buildPhase = (m_jsRunBeforePaint && !m_jsScripts.empty())
                     ? BUILD_RUN_JS : BUILD_RENDER_DOC;
        return;
    }

    if(m_buildPhase == BUILD_RUN_JS && !m_jsPostSwapRun) {
        /* Pre-render mode (document.write pages): run every inline script
         * against the freshly built DOM, then splice any document.write()
         * output back into the pending HTML and restart the build so the
         * written markup is parsed. Runs on the engine thread, which owns the
         * VM and m_buildDoc; the DOM-bridge callbacks touch it
         * synchronously. */
        setBuildStatus("running scripts", 60);
        if(m_buildDoc == nullptr) {
            m_buildPhase = BUILD_RENDER_DOC;
            return;
        }
        bool scripts_done = runPageScripts();
        if(m_buildAbort) {
            /* A termination request landed during the script run: skip the
             * write-splice, the page dies at the top of the next step. */
            return;
        }
        if(!scripts_done) {
            /* Parked on an in-flight <script src> fetch (document order): stay
             * in this phase and re-enter on the next tick or the instant
             * processResults re-arms the step via m_deferBuildStep. */
            m_buildPhase = BUILD_RUN_JS;
            return;
        }
        bool restart = false;
        if(m_jsPrePaintCut) {
            /* The phase ended on its wall clock, not on completion: splicing
             * the partial document.write() would restart the build with a
             * cleared script list and lose every script that still has to run
             * against the visible page. Drop the write and paint instead. */
            jsDropWriteBuffer();
            m_jsPrePaintCut = false;
        } else {
            restart = applyJsWriteBuffer();
        }
        /* applyJsWriteBuffer() already tore down buildDoc/buildContainer and
         * updated m_buildHtmlContent when it returns true; rebuild from
         * it. */
        m_buildPhase = restart ? BUILD_CREATE_DOC : BUILD_RENDER_DOC;
        return;
    }

    if(m_buildPhase == BUILD_RUN_JS) {
        /* Post-swap mode: the page is already on screen. Run one script per
         * engine step against the visible document; bridge mutations repaint
         * mid-script through jsProgressiveFlush(), so a test page shows its
         * results as they are produced instead of freezing on "loading". */
        setBuildStatus("running scripts", 100);
        bool more = runNextPageScript();
        if(m_buildAbort) {
            /* Stop/reload requested mid-script: run no further scripts and
             * fire no load events on a page the user just cancelled; the
             * teardown runs at the top of the next step. */
            return;
        }
        bool restart = false;
        if(!more) {
            /* A deferred script still reached document.write() (the substring
             * scan missed an indirect call): splice and rebuild as usual. */
            restart = applyJsWriteBuffer();
        }
        if(!more && !restart) {
            m_buildHtmlContent.clear();
            m_buildHtmlUrl.clear();
            m_jsPostSwapRun = false;
            m_postSwapSkelLatch = false;
            m_buildPhase = BUILD_IDLE;
        }
        if(more) {
            return;
        }
        if(restart) {
            m_jsPostSwapRun = false;
            m_buildPhase = BUILD_CREATE_DOC;
            return;
        }
        setBuildStatus("", 0);
        postScrollClamp();
        /* DOMContentLoaded / load fire only now, after the page's inline
         * scripts have finished - the order every page assumes. */
        jsRestoreNoJsFallback();
        jsFireLoadEvents();
        markContentDirty();
        return;
    }

    if(m_buildPhase == BUILD_RENDER_DOC) {
        setBuildStatus("layout and first paint", 80);
        /* The parse is done: a page with no render-blocking sheets releases
         * the script hold right away; otherwise it drops on the tick after
         * the last sheet lands (m_pendingCss == 0) or when the wait caps. */
        if(m_pendingCss == 0)
            releaseScriptHold();
        /* Render-blocking stylesheets: the <link> fetches queued during the
         * parse land in the build context now that processResults no longer
         * defers them, so hold the swap until they drain - the previous page
         * and the progress overlay stay on screen, which beats painting an
         * unstyled skeleton and restyling it live. The cap keeps a stuck
         * fetch from holding the view; whatever landed by then is painted. */
        if(m_pendingCss > 0) {
            if(m_firstPaintCssWaitSince == 0) {
                m_firstPaintCssWaitSince = ticMs();
                EWEB_LOG("[ewebview] first paint waits for %d stylesheet(s)\n", m_pendingCss);
            }
            if(ticMs() - m_firstPaintCssWaitSince < kFirstPaintCssWaitMs)
                return;
            EWEB_LOG("[ewebview] first paint css wait timed out with %d pending\n", m_pendingCss);
            releaseScriptHold();
        }
        m_firstPaintCssWaitSince = 0;
        if(m_buildDoc) {
            /* The DOM was created in fast mode, whose parse_styles path skips
             * the whole box model (height/width stay predef(0)), so layout
             * would collapse 100vh bodies and attribute-sized canvases to 0.
             * Clear fast mode and force one full style pass BEFORE the
             * initial render; render() only lays out, it never re-parses
             * styles. */
            if(m_buildTargetContext) {
                m_buildTargetContext->set_fast_mode(false);
            }
            /* Chunked style walk instead of one monolithic
             * update_master_styles(): each chunk is bounded by
             * kStyleBudgetIdleMs so the loop returns to drain commands often,
             * and m_buildAbort - raised by the UI thread the instant a
             * STOP/NAVIGATE/RELOAD is queued - breaks it mid-walk. */
            m_buildDoc->abort_style_step();
            bool styles_done = false;
            while(!styles_done && !m_buildAbort) {
                styles_done = m_buildDoc->update_master_styles_step(
                        ticMs() + kStyleBudgetIdleMs);
            }
            if(styles_done) {
                /* The monolithic walk finished: no chunked step remains in
                 * flight and no build style debt survives into the swap. */
                m_buildNeedsStyleUpdate = false;
                m_styleStepInFlight = false;
            }
            uint64_t render_start = ticMs();
            if(!m_buildAbort)
                m_buildDoc->render(m_clientWidth);
            uint32_t render_ms = (uint32_t)(ticMs() - render_start);
            uint32_t text_width_calls = 0, text_width_ms = 0, draw_text_calls = 0, draw_text_ms = 0;
            uint32_t text_width_hits = 0, text_width_misses = 0;
            uint32_t char_width_hits = 0, char_width_misses = 0;
            uint32_t create_font_calls = 0, create_font_ms = 0;
            m_buildContainer->getPerfStats(text_width_calls, text_width_ms, draw_text_calls, draw_text_ms,
                                           text_width_hits, text_width_misses,
                                           char_width_hits, char_width_misses,
                                           create_font_calls, create_font_ms);
            EWEB_LOG("[ewebview] doc ready: width=%d height=%d\n", m_buildDoc->width(), m_buildDoc->height());
            EWEB_LOG("[ewebview] render(initial): %u ms\n", render_ms);
            EWEB_LOG("[ewebview] build perf: text_width=%u/%u ms hit=%u miss=%u char_hit=%u char_miss=%u create_font=%u/%u ms\n",
                text_width_calls, text_width_ms, text_width_hits, text_width_misses,
                char_width_hits, char_width_misses,
                create_font_calls, create_font_ms);
        }
        if(m_buildAbort) {
            return;   /* consumed at the top of the next step */
        }
        m_buildPhase = BUILD_SWAP_DOC;
        return;
    }

    if(m_buildPhase == BUILD_SWAP_DOC) {
        setBuildStatus("displaying page", 100);
        /* The page is on screen: post-swap script fetches must flow even if
         * a sheet never landed (the css wait capped out above). */
        releaseScriptHold();
        // Save old pointers (engine-owned; freed on a later loop iteration)
        EWebContainer* old_container = m_container;
        litehtml::document::ptr old_doc = m_doc;

        /* Clear any running CSS animations on the outgoing page so the
         * timeline does not carry stale element pointers into the new doc. */
        if(old_doc) old_doc->clear_animations();
        m_animActive = false;

        // Install the new page.
        m_doc = m_buildDoc;
        m_container = m_buildContainer;
        m_buildDoc = nullptr;
        m_buildContainer = nullptr;

        if(m_buildTargetContext) {
            m_activeContext = m_buildTargetContext;
            m_activeContext->set_fast_mode(false);
        }
        if(m_container) {
            m_container->setDeferImageLoad(false);
        }
        /* Scripts that did not run before paint execute next, against the
         * page just put on screen. Keep the page source and URL around for
         * them: document.write() (applyJsWriteBuffer) splices into the source
         * and location.href reads the URL; both are cleared when the run
         * ends. */
        bool run_after = m_jsEnabled && !m_jsRunBeforePaint &&
                (m_jsNextScript < m_jsScripts.size() ||
                 (m_jsVm == nullptr && m_jsHasInlineHandlers));
        if(!run_after) {
            m_buildHtmlContent.clear();
            m_buildHtmlUrl.clear();
        }
        m_jsPostSwapRun = run_after;
        m_jsPostSwapAt = run_after ? ticMs() : 0;
        m_postSwapSkelLatch = false;   /* fresh phase re-latches from the probe */
        /* Load fires when this parser-extracted prefix finishes (see
         * m_jsInitialScriptCount); dynamic chunks appended later run post-load. */
        m_jsInitialScriptCount = m_jsScripts.size();
        m_jsLoadFired = false;
        m_buildPhase = run_after ? BUILD_RUN_JS : BUILD_IDLE;
        /* The page on screen changed: re-arm the blank-SPA notice decision
         * for whatever just swapped in. */
        m_jsPageHasModules = m_jsBuildHasModules;
        m_swapAtMs = ticMs();
        m_moduleNoticeDecided = false;
        m_showModuleNotice = false;
        m_noticeKind = 0;
        m_defaultCssPrepared = false;
        m_defaultCssLoading = false;
        m_buildTargetContext = nullptr;
        m_flushDeferredImages = true;
        /* A brand-new page starts at the top. m_engineScroll* is the engine's
         * authoritative offset; the UI mirror is reset by the SCROLL_CLAMP
         * posted below. The cache still holds the old page, so invalidate
         * it - the engine loop re-renders the new one and posts a fresh
         * frame. */
        m_engineScrollX = 0;
        m_engineScrollY = 0;
        m_cacheValid = false;
        /* A sheet that landed on the tick before the swap left the handed-
         * over document style-dirty under the BUILD flags; carry the debt
         * into the visible-doc flags, or the next applyPendingLayoutUpdates
         * (build doc now null) drops it and the fresh master CSS is never
         * walked on the page on screen. */
        if(m_buildNeedsStyleUpdate) {
            m_buildNeedsStyleUpdate = false;
            if(!m_needsStyleUpdate)
                m_styleNeedSince = ticMs();
            m_needsStyleUpdate = true;
        }

        // Defer deletion of the old page to a later loop iteration to prevent
        // re-entrant corruption (the engine loop flushes these at its top).
        if(m_pendingDeleteDoc) delete m_pendingDeleteDoc;
        if(m_pendingDeleteContainer) delete m_pendingDeleteContainer;
        m_pendingDeleteDoc = old_doc;
        m_pendingDeleteContainer = old_container;

        postScrollClamp();
        if(run_after) {
            /* Page is visible; the app status line shows the script run while
             * the overlay stays off (see the m_jsPostSwapRun gate in
             * setBuildStatus). Load events fire when the scripts finish. */
            setBuildStatus("running scripts", 100);
        } else {
            setBuildStatus("", 0);
            /* DOMContentLoaded, then window/document load (and <body onload>,
             * which the event bridge treats as the window's load slot). Fired
             * here rather than in BUILD_RUN_JS so handlers see the laid-out,
             * on-screen document - the same element pointers they will keep
             * using afterwards, since the swap above hands over the very same
             * document object. */
            jsRestoreNoJsFallback();
            jsFireLoadEvents();
        }
        markContentDirty();
        return;
    }

    if(m_buildPhase == BUILD_FAILED) {
        cleanupBuildResources();
    }
}

static void ewebDumpLayoutFile(FILE* f, litehtml::element* el, int depth);

/* Deterministic per-frame paint profiler (EWEB_DRAWPROF=1): counts full-page
 * cache repaints and sums their wall-clock cost, reporting the average at
 * exit. Noise-free A/B signal for paint-path changes (viewport cull etc.). */
static uint64_t g_drawprof_frames = 0, g_drawprof_ms = 0, g_drawprof_max = 0;
static void drawprof_report(void)
{
    if(g_drawprof_frames == 0) return;
    fprintf(stderr, "[drawprof] frames=%llu total_ms=%llu avg_ms=%.1f max_ms=%llu\n",
            (unsigned long long)g_drawprof_frames, (unsigned long long)g_drawprof_ms,
            (double)g_drawprof_ms / (double)g_drawprof_frames,
            (unsigned long long)g_drawprof_max);
}
static int drawprof_enabled(void)
{
    static int s = -1;
    if(s < 0) { s = (getenv("EWEB_DRAWPROF") != NULL) ? 1 : 0; if(s) atexit(drawprof_report); }
    return s;
}

void EWebEngine::drawPageToCacheLocked(int stripY, int stripH)
{
    /* ENGINE-THREAD ONLY: m_doc and m_pageCache (the pooled buffer the engine
     * is drawing into) are valid. The cache is viewport-local PLUS overscan:
     * the buffer is kFrameOverscan rows taller on each side so the embedder can
     * shift-blit during scroll without exposing a gap.  The document origin is
     * (-m_engineScrollX, kFrameOverscan - m_engineScrollY) in cache coordinates
     * and the clip strip is in cache coordinates. The surface clip backs up
     * litehtml's own per-element clipping (does_intersect) so a partial strip
     * draw can never spill over the shifted rows around it. */
    eweb_surface_t* cache = m_pageCache;
    int cacheW = surfaceW(cache);
    int cacheH = surfaceH(cache);
    if(stripY < 0) stripY = 0;
    if(stripY + stripH > cacheH) stripH = cacheH - stripY;
    if(stripH <= 0)
        return;

    if(m_port.gfx.surface_set_clip != nullptr)
        m_port.gfx.surface_set_clip(m_port.gfx.ud, cache, 0, stripY, cacheW, stripH);
    if(m_port.gfx.fill_rect != nullptr)
        m_port.gfx.fill_rect(m_port.gfx.ud, cache, 0, stripY, cacheW, stripH, 0xFFFFFFFFu);
    if(m_container) {
        m_container->resetPerfStats();
    }
    uint64_t draw_start = ticMs();
    litehtml::position pos(0, stripY, cacheW, stripH);
    /* Draw offset: the viewport origin sits at row kFrameOverscan in the
     * buffer, so the document is shifted down by that amount.  This renders
     * kFrameOverscan extra rows above and below the viewport. */
    int drawOfsX = -m_engineScrollX;
    int drawOfsY = kFrameOverscan - m_engineScrollY;
    /* Tell the document where the viewport sits inside the buffer so the
     * fixed-position paint path (anchored at the client rect, not at the
     * scrolled document origin) and the sticky pin math (true scroll =
     * vp_origin - y) land on their viewport rows instead of 128px high. */
    m_doc->set_draw_vp_origin_y(kFrameOverscan);
    if(getenv("EWEB_DOCID") != nullptr) {
        static int s_drawFp = 0;
        if((s_drawFp++ % 200) == 0) {
            fprintf(stderr, "[DRAWFP] doc=%p %dx%d els=%d scroll=%d,%d\n",
                    (void*)m_doc, m_doc->width(), m_doc->height(),
                    ewebCountEls(m_doc->root()), m_engineScrollX, m_engineScrollY);
            if(m_doc->width() > cacheW) {
                int budget = 48;
                ewebDumpWideEls(m_doc->root(), cacheW, &budget);
                int obudget = 10;
                ewebDumpOverflowEls(m_doc->root(), 0, &obudget);
            }
        }
    }
    m_doc->draw((litehtml::uint_ptr)cache, drawOfsX, drawOfsY, &pos);
    /* <canvas> backing stores are painted inside m_doc->draw (html_tag::draw
     * -> container draw_canvas) so they sit below positioned UI overlays. */
    /* The contenteditable caret rides above the laid-out text (viewport
     * coordinates; the overscan shift matches the viewport origin). */
    drawCaret(cache);
    /* An open <select> dropdown floats above the page: draw it last so it is
     * never covered by the laid-out document. No-op unless one is open. */
    drawSelectPopup(cache);
    /* Blank-SPA explanation, above everything else on the page. No-op unless
     * decideModuleNotice() armed it. */
    if(m_showModuleNotice)
        drawModuleNotice(cache, cacheW, cacheH);

    /* Fill the OVERSCAN rows that fall outside the document's painted extent
     * with the nearest viewport-edge colour, so a scroll-shift blit that runs
     * past the top/bottom of the page never exposes the raw white clear.
     *
     * The document was drawn at offset drawOfsY = kFrameOverscan - scrollY, so
     * document Y maps to cache row (Y + kFrameOverscan - scrollY).  Content
     * therefore occupies cache rows [kFrameOverscan - scrollY,
     * kFrameOverscan - scrollY + docHeight]; rows outside that range still hold
     * the initial white fill.  Only those blank rows are recoloured - real
     * overscan content (the strips above/below the viewport when scrolled into
     * the middle of a page) is left untouched. */
    if(m_port.gfx.get_pixel != nullptr && m_port.gfx.fill_rect != nullptr && m_doc != nullptr) {
        int clientH  = m_clientHeight > 0 ? m_clientHeight : 1;
        int docH     = m_doc->height();
        int contentTop = kFrameOverscan - m_engineScrollY;             /* cache row of doc Y=0   */
        int contentBot = contentTop + docH;                            /* cache row of doc Y=docH */
        int vpTop = kFrameOverscan;
        int vpBot = kFrameOverscan + clientH - 1;
        if(vpTop >= cacheH) vpTop = cacheH - 1;
        if(vpBot >= cacheH) vpBot = cacheH - 1;

        /* Blank rows ABOVE the document (only when scrolled near the top). */
        int topBlankEnd = contentTop;                 /* exclusive */
        if(topBlankEnd > vpTop) topBlankEnd = vpTop;  /* never touch the viewport */
        if(topBlankEnd > 0) {
            int sampleRow = contentTop;
            if(sampleRow < 0) sampleRow = 0;
            if(sampleRow >= cacheH) sampleRow = cacheH - 1;
            uint32_t col = m_port.gfx.get_pixel(m_port.gfx.ud, cache, cacheW / 2, sampleRow);
            col |= 0xFF000000u;
            m_port.gfx.fill_rect(m_port.gfx.ud, cache, 0, 0, cacheW, topBlankEnd, col);
        }

        /* Blank rows BELOW the document (only when scrolled near the bottom). */
        int botBlankStart = contentBot + 1;
        if(botBlankStart < vpBot + 1) botBlankStart = vpBot + 1;   /* never touch the viewport */
        if(botBlankStart < cacheH) {
            int sampleRow = contentBot;
            if(sampleRow < 0) sampleRow = 0;
            if(sampleRow >= cacheH) sampleRow = cacheH - 1;
            uint32_t col = m_port.gfx.get_pixel(m_port.gfx.ud, cache, cacheW / 2, sampleRow);
            col |= 0xFF000000u;
            m_port.gfx.fill_rect(m_port.gfx.ud, cache, 0, botBlankStart, cacheW, cacheH - botBlankStart, col);
        }
    }

    if(m_port.gfx.surface_unset_clip != nullptr)
        m_port.gfx.surface_unset_clip(m_port.gfx.ud, cache);
    static const char* layoutDump = getenv("EWEB_LAYOUTDUMP");
    if(layoutDump != nullptr) {
        FILE* lf = fopen(layoutDump, "w");
        if(lf != nullptr) { ewebDumpLayoutFile(lf, m_doc->root(), 0); fclose(lf); }
    }
    uint32_t draw_ms = (uint32_t)(ticMs() - draw_start);
    if(drawprof_enabled() && stripY == 0) {
        g_drawprof_frames++;
        g_drawprof_ms += draw_ms;
        if(draw_ms > g_drawprof_max) g_drawprof_max = draw_ms;
    }
    if(m_container != NULL && draw_ms >= 20) {
        uint32_t text_width_calls = 0, text_width_ms = 0, draw_text_calls = 0, draw_text_ms = 0;
        uint32_t text_width_hits = 0, text_width_misses = 0;
        uint32_t char_width_hits = 0, char_width_misses = 0;
        uint32_t create_font_calls = 0, create_font_ms = 0;
        m_container->getPerfStats(text_width_calls, text_width_ms, draw_text_calls, draw_text_ms,
                                  text_width_hits, text_width_misses,
                                  char_width_hits, char_width_misses,
                                  create_font_calls, create_font_ms);
        EWEB_LOG("[ewebview] draw(cache strip=%d+%d): %u ms text_width=%u/%u ms hit=%u miss=%u char_hit=%u char_miss=%u draw_text=%u/%u ms create_font=%u/%u ms\n",
            stripY, stripH, draw_ms, text_width_calls, text_width_ms, text_width_hits, text_width_misses,
            char_width_hits, char_width_misses,
            draw_text_calls, draw_text_ms, create_font_calls, create_font_ms);
    }
}

/* Collect the text a laid-out page SHOWS: walk the tree from <body>, skip
 * <style> and <script> subtrees (their source is not visible content) and
 * append leaf text. <head> is skipped whole: <title> text is chrome, not
 * page content. Tells a blank client-rendered shell apart from server
 * content. */
static void collectVisibleText(litehtml::element* el, std::string& out)
{
    if(el == nullptr)
        return;
    const litehtml::tchar_t* tag = el->get_tagName();
    if(tag != nullptr &&
       (t_strcasecmp(tag, _t("style")) == 0 ||
        t_strcasecmp(tag, _t("script")) == 0 ||
        t_strcasecmp(tag, _t("head")) == 0))
        return;
    size_t n = el->get_children_count();
    if(n == 0) {
        el->get_text(out);
        return;
    }
    for(size_t i = 0; i < n; ++i)
        collectVisibleText(el->get_child((int)i), out);
}

void EWebEngine::decideModuleNotice()
{
    /* ENGINE-THREAD ONLY. The page on screen skipped ES module scripts and
     * nothing has painted text since the swap: such a page is a client-
     * rendered SPA shell (<div id="app">) whose content the VM can never
     * produce. Arm the frame-level notice and repaint. A body that DOES hold
     * text (server-rendered content plus module enhancement) stays silent. */
    m_moduleNoticeDecided = true;
    if(m_doc == nullptr)
        return;
    litehtml::element::ptr root = m_doc->root();
    if(root == nullptr)
        return;
    std::string text;
    collectVisibleText(root, text);
    for(size_t i = 0; i < text.size(); ++i) {
        if(!::isspace((unsigned char)text[i]))
            return;   /* real content on screen: nothing to explain */
    }
    m_showModuleNotice = true;
    m_noticeKind = 1;
    EWEB_LOG("[ewebview] module-only page paints blank: notice armed url=%s\n",
        m_currentHtmlUrl.c_str());
    markContentDirty();
}

/* Case-insensitive substring test (strcasestr is not portable across the
 * libcs the ports build against). */
static bool ewebContainsNoCase(const char* hay, const char* needle)
{
    if(hay == nullptr || needle == nullptr || needle[0] == 0)
        return false;
    size_t n = strlen(needle);
    for(size_t i = 0; hay[i] != 0; ++i) {
        size_t k = 0;
        while(k < n && hay[i + k] != 0 &&
              tolower((unsigned char)hay[i + k]) == tolower((unsigned char)needle[k]))
            ++k;
        if(k == n)
            return true;
    }
    return false;
}

/* True when a laid-out subtree still shows a "skeleton" loading placeholder:
 * a VISIBLE element whose id/class carries "skeleton" and whose border box
 * covers at least minArea px2. Such placeholders are painted by the server
 * shell and faded out by the app once it boots; one still on screen after the
 * script phase ended means the app never replaced it. */
static bool pageHasVisibleSkeleton(litehtml::element* el, int minArea)
{
    if(el == nullptr)
        return false;
    const litehtml::tchar_t* tag = el->get_tagName();
    if(tag != nullptr &&
       (t_strcasecmp(tag, _t("style")) == 0 ||
        t_strcasecmp(tag, _t("script")) == 0 ||
        t_strcasecmp(tag, _t("head")) == 0))
        return false;
    if(el->is_visible()) {
        if(ewebContainsNoCase(el->get_attr(_t("id"), nullptr), "skeleton") ||
           ewebContainsNoCase(el->get_attr(_t("class"), nullptr), "skeleton")) {
            if(el->width() * el->height() >= minArea)
                return true;
        }
    }
    size_t n = el->get_children_count();
    for(size_t i = 0; i < n; ++i) {
        if(pageHasVisibleSkeleton(el->get_child((int)i), minArea))
            return true;
    }
    return false;
}

/* True when a laid-out subtree carries any real content: visible non-
 * whitespace text, a replaced element (img/canvas/svg/video/iframe) or a
 * visible element with a CSS background-image. Data-island <script> tags
 * (type="application/json") are kept in the tree by extract_scripts, so the
 * tag skip matters: their JSON bodies are not page content. Used by the
 * blank-shell probe below - early-exit on the first hit keeps the walk cheap
 * on content-heavy pages. */
static bool pageHasRealContent(litehtml::element* el)
{
    if(el == nullptr)
        return false;
    const litehtml::tchar_t* tag = el->get_tagName();
    if(tag != nullptr &&
       (t_strcasecmp(tag, _t("style")) == 0 ||
        t_strcasecmp(tag, _t("script")) == 0 ||
        t_strcasecmp(tag, _t("head")) == 0))
        return false;
    if(el->is_visible()) {
        if(tag != nullptr &&
           (t_strcasecmp(tag, _t("img")) == 0 ||
            t_strcasecmp(tag, _t("canvas")) == 0 ||
            t_strcasecmp(tag, _t("svg")) == 0 ||
            t_strcasecmp(tag, _t("video")) == 0 ||
            t_strcasecmp(tag, _t("iframe")) == 0))
            return true;
        const litehtml::tchar_t* bg = el->get_style_property(_t("background-image"), false, nullptr);
        if(bg != nullptr && bg[0] != 0 && t_strstr(bg, _t("none")) == nullptr &&
           el->width() * el->height() > 0)
            return true;
        /* Leaves only: an interior element's get_text would re-walk its whole
         * subtree, making the probe quadratic on large documents. */
        if(el->get_children_count() == 0) {
            std::string text;
            el->get_text(text);
            int nonws = 0;
            for(size_t i = 0; i < text.size() && nonws < kBlankShellTextChars; ++i) {
                if(!::isspace((unsigned char)text[i]))
                    ++nonws;
            }
            if(nonws >= kBlankShellTextChars)
                return true;
        }
    }
    size_t n = el->get_children_count();
    for(size_t i = 0; i < n; ++i) {
        if(pageHasRealContent(el->get_child((int)i)))
            return true;
    }
    return false;
}

bool EWebEngine::pageShowsSkeletonPlaceholder() const
{
    if(m_doc == nullptr || m_clientWidth <= 0 || m_clientHeight <= 0)
        return false;
    litehtml::element::ptr root = m_doc->root();
    if(root == nullptr)
        return false;
    /* A placeholder only misleads when it is most of the viewport; a small
     * spinner beside real content must never arm the notice. */
    if(pageHasVisibleSkeleton(root, m_clientWidth * m_clientHeight * 3 / 10))
        return true;
    /* Blank CSR shell without a "skeleton"-named placeholder (pinterest.com
     * ships an empty <div id="shell-loader"> plus an empty app root): the
     * viewport shows no text, no image and no background art at all, so the
     * script queue tail is still the ONLY path to content and deserves the
     * skeleton budgets just like a named placeholder does. A page that paints
     * a tiny header already fails the text probe and keeps the live budgets. */
    return !pageHasRealContent(root);
}

/* Any visible skeleton-named placeholder regardless of area. github.com ships
 * real chrome (nav, file names) AROUND dozens of small `.Skeleton` bars, so the
 * 30%-of-viewport probe above says "real page" while the content columns are
 * still placeholders; the post-swap script budget uses this weaker probe (only
 * for module pages) so the hydration bundles at the queue tail are not dropped
 * by the 8 s live budget. */
bool EWebEngine::pageHasSkeletonAny() const
{
    if(m_doc == nullptr)
        return false;
    litehtml::element::ptr root = m_doc->root();
    return root != nullptr && pageHasVisibleSkeleton(root, 1);
}

bool EWebEngine::jsSkeletonProbeCached()
{
    uint64_t now = ticMs();
    if(m_jsSkeletonProbeAt == 0 || (now - m_jsSkeletonProbeAt) >= kJsSkeletonProbeTtlMs) {
        m_jsSkeletonProbeAt = now;
        m_jsSkeletonProbeVal = pageShowsSkeletonPlaceholder();
    }
    return m_jsSkeletonProbeVal;
}

bool EWebEngine::jsSkeletonAnyProbeCached()
{
    uint64_t now = ticMs();
    if(m_jsSkeletonAnyProbeAt == 0 || (now - m_jsSkeletonAnyProbeAt) >= kJsSkeletonProbeTtlMs) {
        m_jsSkeletonAnyProbeAt = now;
        m_jsSkeletonAnyProbeVal = pageHasSkeletonAny();
    }
    return m_jsSkeletonAnyProbeVal;
}

/* Layout dump (EWEB_LAYOUTDUMP=<path>): one line per element with its tag,
 * id, class, computed display/position and the ABSOLUTE laid-out box, written
 * after every paint (last paint wins). Text nodes print their first words.
 * Pure diagnostic: lets a rendering defect be localised to the element whose
 * box is wrong without instrumenting litehtml itself. */
static void ewebDumpLayoutFile(FILE* f, litehtml::element* el, int depth)
{
    if(el == nullptr || depth > 40) return;
    if(el->is_white_space()) return;
    for(int d = 0; d < depth; ++d) fputc(' ', f);
    const litehtml::tchar_t* tag = el->get_tagName();
    litehtml::position p = el->get_placement();
    if(tag == nullptr || *tag == 0) {
        if(el->is_html_tag()) {
            /* anonymous table box: layout artifact, recurse for diagnosis */
            fprintf(f, "<anonymous> disp=%d [%d,%d %dx%d]\n", (int)el->get_display(), p.x, p.y, p.width, p.height);
            size_t ac = el->get_children_count();
            for(size_t i = 0; i < ac; ++i)
                ewebDumpLayoutFile(f, el->get_child((int)i), depth + 1);
            return;
        }
        litehtml::tstring txt;
        el->get_text(txt);
        for(char& ch : txt) if(ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        fprintf(f, "#text [%d,%d %dx%d] \"%.40s\"\n", p.x, p.y, p.width, p.height, txt.c_str());
        return;
    }
    static const char* DISP[] = { "none","block","inline","inline-block","inline-table","list-item",
        "table","table-caption","table-cell","table-column","table-column-group","table-footer-group",
        "table-header-group","table-row","table-row-group","flex","inline-flex","grid","inline-grid","contents","inline-text" };
    static const char* POS[] = { "static","relative","absolute","fixed" };
    int disp = (int)el->get_display();
    int epos = (int)el->get_element_position();
    fprintf(f, "<%s", tag);
    const litehtml::tchar_t* id = el->get_attr(_t("id"), nullptr);
    if(id != nullptr) fprintf(f, " id=%s", id);
    const litehtml::tchar_t* cls = el->get_attr(_t("class"), nullptr);
    if(cls != nullptr) fprintf(f, " class=\"%.80s\"", cls);
    const litehtml::tchar_t* inline_style = el->get_attr(_t("style"), nullptr);
    if(inline_style != nullptr) fprintf(f, " style=\"%.160s\"", inline_style);
    /* Replaced-element payload: whether an <img> carries a loadable src/srcset
     * (vs an empty/lazy placeholder) is the single fact that separates a real
     * picture from a grey box, so surface it in the dump. Truncated: data URIs
     * and signed CDN URLs are long. */
    if(tag != nullptr && !t_strcasecmp(tag, _t("img"))) {
        const litehtml::tchar_t* src = el->get_attr(_t("src"), nullptr);
        if(src != nullptr) fprintf(f, " src=\"%.140s\"", src);
        const litehtml::tchar_t* srcset = el->get_attr(_t("srcset"), nullptr);
        if(srcset != nullptr) fprintf(f, " srcset=\"%.140s\"", srcset);
    }
    fprintf(f, "> %s visible=%d", (disp >= 0 && disp < (int)(sizeof(DISP)/sizeof(DISP[0]))) ? DISP[disp] : "?", el->is_visible() ? 1 : 0);
    if(epos > 0 && epos < 4) fprintf(f, " pos=%s", POS[epos]);
    if(el->get_float() != litehtml::float_none) fprintf(f, " float");
    fprintf(f, " [%d,%d %dx%d]", p.x, p.y, p.width, p.height);
    /* Include the sizing declarations that explain flex/grid/percentage-height
     * failures. This remains behind EWEB_LAYOUTDUMP and has no runtime effect
     * unless that diagnostic output is explicitly requested. */
    static const char* SIZE_PROPS[] = {
        "display", "flex-direction", "flex-wrap", "overflow", "overflow-x",
        "width", "height", "min-width", "min-height", "max-width", "max-height",
        "flex", "flex-basis", "flex-grow", "flex-shrink", "align-items", "align-self",
        "grid-template-columns", "grid-template-rows",
        "clip", "clip-path", "white-space", "font-size", "line-height", "position"
    };
    for(const char* prop : SIZE_PROPS) {
        const litehtml::tchar_t* value = el->get_style_property(_t(prop), false, nullptr);
        if(value != nullptr) fprintf(f, " %s=%s", prop, value);
    }
    /* Own (non-inherited) color/background/border declarations, so a cascade
     * miss can be traced without rebuilding a repro around the element. */
    const litehtml::tchar_t* own_color = el->get_style_property_own(_t("color"));
    if(own_color != nullptr) fprintf(f, " color=%s", own_color);
    const litehtml::tchar_t* own_bg = el->get_style_property_own(_t("background-color"));
    if(own_bg != nullptr) fprintf(f, " bg=%s", own_bg);
    const litehtml::tchar_t* own_bw = el->get_style_property_own(_t("border-top-width"));
    if(own_bw != nullptr) fprintf(f, " bw=%s", own_bw);
    fputc('\n', f);
    if(disp == (int)litehtml::display_none) return;
    size_t c = el->get_children_count();
    for(size_t i = 0; i < c; ++i)
        ewebDumpLayoutFile(f, el->get_child((int)i), depth + 1);
}
void EWebEngine::decideCsrNotice()
{
    /* ENGINE-THREAD ONLY. Classic-script client-rendered shell (taobao.com):
     * every script ran or was dropped, the phase went idle, and what paints is
     * still the server-side skeleton placeholder - the VM cannot run the
     * site's bundle chain (core-js polyfill dies first, so the React app entry
     * never loads) and the data APIs are unreachable by design. Arm the notice
     * instead of leaving grey blocks standing in for content forever. */
    m_moduleNoticeDecided = true;
    if(!pageShowsSkeletonPlaceholder())
        return;
    /* Blanking is destructive (an opaque panel covers the viewport), so it must
     * never fire on a page that shows real text. The skeleton probe tolerates a
     * short-text-only page - a leaf below kBlankShellTextChars does not count as
     * "real content" there, which keeps granting script budgets to a shell that
     * painted only a tiny header. That tolerance is wrong for the notice: a
     * small static page (a nav of "Code"/"Issues" links) holds server content,
     * is not a CSR shell, and must render instead of being covered. Reuse the
     * same all-blank test decideModuleNotice() applies before it arms. */
    if(m_doc != nullptr) {
        litehtml::element::ptr root = m_doc->root();
        if(root != nullptr) {
            std::string text;
            collectVisibleText(root, text);
            for(size_t i = 0; i < text.size(); ++i) {
                if(!::isspace((unsigned char)text[i]))
                    return;   /* real text on screen: never blank it */
            }
        }
    }
    m_showModuleNotice = true;
    m_noticeKind = 2;
    EWEB_LOG("[ewebview] client-rendered shell stuck on its skeleton: notice armed url=%s\n",
        m_currentHtmlUrl.c_str());
    markContentDirty();
}

void EWebEngine::drawModuleNotice(eweb_surface_t* cache, int cacheW, int cacheH)
{
    /* ENGINE-THREAD ONLY (drawPageToCacheLocked). Two centred lines over the
     * blank viewport, inside the active strip clip so partial repaints tile
     * correctly. Plain port font calls: the notice is engine chrome, not
     * page content, so it bypasses litehtml and the DOM bridges. */
    if(m_port.font.create == nullptr || m_port.font.draw_text == nullptr ||
       m_port.font.metrics == nullptr || m_port.font.text_size == nullptr)
        return;
    if(m_noticeFont == nullptr)
        m_noticeFont = m_port.font.create(m_port.font.ud, "sans-serif");
    if(m_noticeFont == nullptr)
        return;
    static const char* LINES[2] = {
        "\xe6\x9c\xac\xe9\xa1\xb5\xe9\x9d\xa2\xe5\x86\x85\xe5\xae\xb9\xe5\xae\x8c\xe5\x85\xa8\xe7\x94\xb1 ES \xe6\xa8\xa1\xe5\x9d\x97\xe8\x84\x9a\xe6\x9c\xac (type=\"module\") \xe7\x94\x9f\xe6\x88\x90",
        "\xe5\xb5\x8c\xe5\x85\xa5\xe5\xbc\x8f JS \xe5\xbc\x95\xe6\x93\x8e\xe4\xb8\x8d\xe6\x94\xaf\xe6\x8c\x81 ES \xe6\xa8\xa1\xe5\x9d\x97\xef\xbc\x8c\xe5\x86\x85\xe5\xae\xb9\xe6\x97\xa0\xe6\xb3\x95\xe6\x98\xbe\xe7\xa4\xba"
    };
    static const char* CLINES[2] = {
        "\xe6\x9c\xac\xe9\xa1\xb5\xe9\x9d\xa2\xe4\xb8\xbb\xe4\xbd\x93\xe5\x86\x85\xe5\xae\xb9\xe7\x94\xb1\xe5\xae\xa2\xe6\x88\xb7\xe7\xab\xaf\xe8\x84\x9a\xe6\x9c\xac\xe8\xbf\x90\xe8\xa1\x8c\xe6\x97\xb6\xe7\x94\x9f\xe6\x88\x90\xef\xbc\x88" "CSR" "\xef\xbc\x89",
        "\xe5\xb5\x8c\xe5\x85\xa5\xe5\xbc\x8f JS \xe5\xbc\x95\xe6\x93\x8e\xe6\x97\xa0\xe6\xb3\x95\xe6\x89\xa7\xe8\xa1\x8c\xe5\x85\xb6\xe4\xbe\x9d\xe8\xb5\x96\xef\xbc\x8c\xe4\xbb\x85\xe6\x98\xbe\xe7\xa4\xba\xe6\x9c\x8d\xe5\x8a\xa1\xe5\x99\xa8\xe9\x9d\x99\xe6\x80\x81\xe5\x86\x85\xe5\xae\xb9"
    };
    const char** lines = LINES;
    if(m_noticeKind == 2) {
        /* The app may still boot after we armed (a timer-driven late render):
         * if the skeleton placeholder is gone the page shows real content
         * again - drop the notice instead of covering it. */
        if(!pageShowsSkeletonPlaceholder()) {
            m_showModuleNotice = false;
            m_noticeKind = 0;
            return;
        }
        /* Opaque panel over the viewport: the skeleton is a loading artefact
         * the app never replaced, so grey blocks must not stand in for
         * content. The caller's strip clip keeps partial repaints tiling. */
        if(m_port.gfx.fill_rect != nullptr)
            m_port.gfx.fill_rect(m_port.gfx.ud, cache, 0, 0, cacheW, cacheH, 0xFFFFFFFFu);
        lines = CLINES;
    }
    const int size = 16;
    eweb_font_metrics_t fm;
    m_port.font.metrics(m_port.font.ud, m_noticeFont, size, &fm);
    /* Centre the notice in the VIEWPORT portion of the cache (the buffer
     * includes kFrameOverscan rows above and below the visible area). */
    int vpTop = kFrameOverscan;
    int vpH = cacheH - 2 * kFrameOverscan;
    if(vpH < 1) vpH = cacheH;
    int y = vpTop + vpH / 2 - (fm.height + 4);
    for(int i = 0; i < 2; i++) {
        int w = 0, h = 0;
        m_port.font.text_size(m_port.font.ud, m_noticeFont, size, lines[i], &w, &h);
        m_port.font.draw_text(m_port.font.ud, cache, (cacheW - w) / 2, y,
                              lines[i], m_noticeFont, size, 0xFF606060u);
        y += fm.height + 8;
    }
}

void EWebEngine::handleAnchorClick(int cx, int cy)
{
    /* ENGINE-THREAD ONLY: follow an <a href> under a left-button release. The
     * UI thread forwarded the viewport-relative client coords (cx, cy);
     * hit-testing the document and starting the navigation both happen here,
     * where the document lives. */

    /* A drag-scroll that happens to release over a link must not navigate;
     * only treat the gesture as a click when the pointer barely moved since
     * the press (m_pressX/Y were captured on the matching ECMD_INPUT down).
     * Consumed either way so the next gesture starts clean. */
    const int slop = 8;
    bool moved = m_pressValid &&
        (cx - m_pressX > slop || cx - m_pressX < -slop ||
         cy - m_pressY > slop || cy - m_pressY < -slop);
    m_pressValid = false;
    if(moved)
        return;

    /* The page on screen (m_doc/m_container), not jsActiveDoc(): a build in
     * flight renders nothing new yet, so the user is clicking the old
     * page. */
    litehtml::document* doc = m_doc;
    EWebContainer* container = m_container;
    if(doc == nullptr || container == nullptr)
        return;

    litehtml::element::ptr root = doc->root();
    if(root == nullptr)
        return;

    /* Hit test in unscrolled document coordinates (add the engine scroll
     * offsets); the client-relative pair is what position:fixed elements test
     * against. Note the scroll first so sticky boxes test where they pin. */
    doc->set_hit_scroll(m_engineScrollX, m_engineScrollY);
    litehtml::element::ptr target =
        root->get_element_by_point(cx + m_engineScrollX, cy + m_engineScrollY, cx, cy);

    /* Walk up to the nearest <a href>, mirroring el_anchor::on_click()'s
     * parent recursion (html_tag::on_click bubbles to the parent). The hit
     * element is usually the text node inside the anchor, so the walk is what
     * finds it. */
    for(litehtml::element::ptr el = target; el != nullptr; el = el->parent()) {
        const litehtml::tchar_t* tag = el->get_tagName();
        if(tag == nullptr || t_strcasecmp(tag, _t("a")) != 0)
            continue;
        const litehtml::tchar_t* href = el->get_attr(_t("href"));
        if(href != nullptr && href[0] != 0) {
            /* on_anchor_click -> queueNavigation records m_jsPendingNav and
             * raises the abort; the engine loop performs the navigation once
             * this dispatch unwinds (jsRunPendingNavigation ->
             * engineNavigate). */
            container->on_anchor_click(href, el);
            break;
        }
    }
}

} /* namespace eweb */

/* ==================================================================
 * Public C API (ewebview.h)
 * ================================================================== */

struct ewebview {
    eweb::EWebEngine engine;
    explicit ewebview(const eweb_port_t* port) : engine(port) {}
};

extern "C" {

void eweb_port_init(eweb_port_t* port)
{
    /* Platform-independent (a plain memset), so it lives in the core and not
     * in any port. */
    if(port != NULL)
        memset(port, 0, sizeof(*port));
}

void eweb_listener_init(eweb_listener_t* l)
{
    if(l != NULL)
        memset(l, 0, sizeof(*l));
}

ewebview_t* ewebview_create(const eweb_port_t* port)
{
    if(port == NULL)
        return NULL;
    /* REQUIRED tables (see ewebview_port.h): surfaces, fonts, the clock, and
     * the two blits used for background images / canvas compositing. */
    if(port->gfx.surface_new == NULL || port->gfx.surface_free == NULL ||
       port->gfx.surface_dims == NULL ||
       port->gfx.blit == NULL || port->gfx.blit_fit_alpha == NULL)
        return NULL;
    if(port->font.create == NULL || port->font.destroy == NULL ||
       port->font.metrics == NULL || port->font.char_width == NULL ||
       port->font.draw_text == NULL)
        return NULL;
    if(port->clock.tic_ms == NULL)
        return NULL;
    return new ewebview(port);
}

void ewebview_destroy(ewebview_t* v)
{
    delete v;
}

void ewebview_set_listener(ewebview_t* v, const eweb_listener_t* listener)
{
    if(v != NULL)
        v->engine.setListener(listener);
}

void ewebview_set_viewport(ewebview_t* v, int width, int height)
{
    if(v != NULL)
        v->engine.setViewport(width, height);
}

void ewebview_set_default_css(ewebview_t* v, const char* url)
{
    if(v != NULL)
        v->engine.setDefaultCSS(url);
}

void ewebview_set_js_enabled(ewebview_t* v, bool enabled)
{
    if(v != NULL)
        v->engine.setJSEnabled(enabled);
}

void ewebview_load(ewebview_t* v, const char* url)
{
    if(v != NULL)
        v->engine.load(url);
}

void ewebview_stop(ewebview_t* v)
{
    if(v != NULL)
        v->engine.stop();
}

void ewebview_reload(ewebview_t* v)
{
    if(v != NULL)
        v->engine.reload();
}

const char* ewebview_get_url(ewebview_t* v)
{
    return (v != NULL) ? v->engine.currentUrlUi() : "";
}

void ewebview_post_event(ewebview_t* v, const eweb_event_t* ev)
{
    if(v != NULL && ev != NULL)
        v->engine.postInput(*ev);
}

void ewebview_post_key(ewebview_t* v, const eweb_key_event_t* ev)
{
    if(v != NULL && ev != NULL)
        v->engine.postKey(*ev);
}

void ewebview_eval_js(ewebview_t* v, const char* js)
{
    if(v != NULL && js != NULL)
        v->engine.evalJS(js);
}

void ewebview_scroll(ewebview_t* v, int x, int y)
{
    if(v != NULL)
        v->engine.scrollTo(x, y);
}

bool ewebview_is_idle(ewebview_t* v)
{
    return (v != NULL) && v->engine.uiIdleSnapshot();
}

void ewebview_tick(ewebview_t* v)
{
    if(v != NULL)
        v->engine.tick();
}

void ewebview_release_frame(ewebview_t* v, eweb_surface_t* frame)
{
    if(v != NULL)
        v->engine.releaseFrame(frame);
}

} /* extern "C" */
