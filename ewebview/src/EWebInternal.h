/* EWebInternal.h - shared internals of the ewebview core.
 *
 * The core is split across three translation units that all need the engine
 * type, exactly like the widget++ original (WidgetWebview.cc /
 * WidgetWebviewJs.cc / WidgetWebviewCanvas.cc):
 *
 *   ewebview.cc        - the public C API (ewebview.h), the engine thread and
 *                        its command/event queues, the download worker, the
 *                        build state machine, the frame pool, rendering.
 *   EWebJs.cc          - the mario VM lifecycle and the DOM/event/web bridge
 *                        callbacks (js_dom.h / js_event.h / js_web.h).
 *   EWebCanvasGlue.cc  - the Canvas 2D bridge trampolines (js_canvas.h), the
 *                        per-page EWebCanvas registry and the final composite.
 *
 * Nothing here names EwokOS: platform access goes through eweb_port_t, the
 * drawing surface is an opaque eweb_surface_t, and input arrives as the
 * public EWEB_MOUSE_x / EWEB_BUTTON_x enums. All methods are ENGINE-THREAD ONLY
 * unless a comment says otherwise; the embedder's UI thread reaches the
 * engine only through the post*()/tick()/releaseFrame() entry points.
 */

#pragma once

#include <ewebview.h>       /* public C API (event enums, listener, task kinds) */
#include <ewebview_port.h>  /* the porting HAL tables                            */

#include "EWebContainer.h"
#include "EWebCanvas.h"

#include <litehtml.h>
#include <litehtml/context.h>

#include <pthread.h>
#include <stdint.h>
#include <string>
#include <string.h>   /* memset: EWebCmd ctor */
#include <vector>
#include <utility>    /* std::pair: import-map entries */
#include <deque>
#include <unordered_map>

/* mario JavaScript VM handle; the full definition lives in <mario/mario.h>
 * (a C header) and is only pulled in by the .cc files that touch the VM. */
struct st_vm;
struct st_mstr;
struct st_var;   /* mario var_t; full definition lives in <mario/mario.h> */

namespace eweb {

/* ------------------------------------------------------------------ */
/* Shared tuning constants (ported 1:1 from WidgetWebview.cc)          */
/* ------------------------------------------------------------------ */

/* document.write() reparse ceiling. Each drained write buffer splices into
 * the pending HTML and restarts the build once; this caps the restarts so a
 * script that writes in a loop cannot spin forever. */
static const int      kJsMaxReparse      = 8;

/* Progressive-flush pacing for the post-swap script run: the gap between two
 * mid-script repaints adapts to the measured cost of the previous flush
 * (cost x 3), clamped into this window. */
static const uint32_t kJsFlushMinGapMs   = 200;
static const uint32_t kJsFlushMaxGapMs   = 1500;

/* Ceiling for the step-9 imminent-timers repaint defer. A page whose JS keeps
 * a ~0-ms macrotask armed forever (github.com's react-query observer notify
 * loop re-arms one every slice) would otherwise defer the repaint
 * indefinitely, so a timed capture snapshots a stale surface even though the
 * DOM already committed the new content (the commit-columns "sidebar" state).
 * Content that has stayed dirty this long without a paint is flushed anyway;
 * short scheduler chains still run back-to-back unpainted. */
static const uint32_t kRepaintDeferMaxMs = 3000;

/* Vertical overscan (logical CSS px) rendered ABOVE and BELOW the viewport in
 * each frame surface.  The embedder positions the texture so the viewport
 * content aligns with the content rect; the overscan pixels absorb scroll-shift
 * blits without exposing a gap (white flash).  Frame buffer height ==
 * clientHeight + 2 * kFrameOverscan; the viewport origin sits at row
 * kFrameOverscan in the buffer.  The logical viewport (innerHeight, layout,
 * IntersectionObserver, scroll clamp) is unaffected. */
static const int kFrameOverscan = 128;

/* Hard wall-clock budget for ONE VM run (a page script, a timer callback or
 * an event handler). Past it the step hook terminates the VM; after
 * kJsRunAbortMax violations the page's JS is dropped until the next
 * navigation, so no script - broken or hostile - can pin the engine. */
static const uint32_t kJsRunBudgetMs     = 10000;
static const int      kJsRunAbortMax     = 3;
/* Per-run budget OUTSIDE the pre-paint phase (post-swap scripts, timer
 * callbacks, event handlers): those run against a live page whose input queue
 * the engine thread cannot drain while a VM run is in flight, so a runaway
 * body freezes clicks and scrolls for the whole budget. The pre-paint phase
 * keeps kJsRunBudgetMs because its own wall clock (kJsPrePaintBudgetMs) cuts
 * the run long before this one would. */
static const uint32_t kJsRunBudgetLiveMs = 3000;

/* Per-run budget while the viewport still shows ONLY the server-side skeleton
 * placeholder (client-rendered shells such as taobao.com). The bundle that
 * replaces the skeleton (the React/ice.js app entry: webpack bootstrap plus the
 * first synchronous render pass) is one single top-level body that legitimately
 * needs several seconds on this VM; cutting it at kJsRunBudgetLiveMs discards
 * the whole boot and the skeleton stays forever. Once real content paints the
 * ordinary short live budget applies again so input stays responsive.
 * 180s (was 60s): github.com's post-deferred-data client re-render (the fill
 * commit of the commit-message/date columns and sidebar) is a single VM run
 * that legitimately exceeds 60s on this interpreter; cutting it mid-render
 * leaves React's executionContext leaked at RenderContext (the terminated
 * unwind skips its restore), so every later performConcurrentWorkOnRoot throws
 * #327 and the fill commit NEVER happens - the dynamic columns stay skeleton
 * forever. Letting the run finish is what makes the deferred content appear. */
static const uint32_t kJsRunBudgetSkeletonMs = 180000;

/* Re-evaluation interval for jsSkeletonProbeCached(): short enough that the
 * budget drops back to the live one promptly once real content paints, long
 * enough that a timer-driven page does not re-walk the DOM every tick. */
static const uint32_t kJsSkeletonProbeTtlMs = 500;

/* Wall-clock budget for the WHOLE pre-paint script phase (the document.write()
 * pages that must run their scripts before the first paint). Past it the build
 * stops running scripts, splices whatever was written and paints; the scripts
 * that did not run move to the post-swap phase, where they execute one per
 * engine step against the visible page. Without this a page carrying a slow or
 * hanging script shows nothing for a run budget per script - minutes on an
 * ad-heavy portal - because nothing paints before the phase completes. */
static const uint32_t kJsPrePaintBudgetMs = 4000;

/* Wall-clock budget for the WHOLE post-swap script phase (BUILD_RUN_JS, one
 * script per engine step against the visible page). Each script already caps
 * at kJsRunBudgetLiveMs, but an ad-heavy portal carries dozens of them, so
 * without a phase cap the engine spends run-budget after run-budget on ad SDKs
 * and never returns to serving input, a queued navigation, or the blank-SPA
 * notice decision - the page looks frozen for tens of seconds. Past this the
 * phase stops STARTING new scripts (one already in flight still unwinds under
 * its own per-run budget), fires the load events and goes idle, exactly like
 * the pre-paint budget paints first and defers the rest. */
static const uint32_t kJsPostSwapBudgetMs = 8000;

/* Post-swap phase budget while the viewport still shows ONLY a server-side
 * skeleton placeholder (client-rendered shells such as taobao.com). Dropping
 * the tail of the script queue in that state guarantees a useless permanent
 * skeleton, because the bundle that replaces it (React app entry + its mtop
 * data call) sits behind the heavy telemetry/nav SDKs that consume the normal
 * budget. While nothing real is on screen we therefore keep starting scripts
 * up to this much larger cap; the moment real content paints the ordinary
 * kJsPostSwapBudgetMs applies again so ad-heavy portals still go idle fast.
 * 180s (was 90s): a classic CSR shell (taobao.com) carries several hundred-KB
 * app bundles (polyfill + react + framework + entry) that each need many
 * seconds on this interpreter; at 90s the phase clock expired while still in
 * the ahead-of-app SDKs and dropped the very bundles that replace the skeleton
 * ("post budget exhausted at script 4 of 36"), guaranteeing a permanent
 * placeholder. The window only applies while NOTHING real is on screen. */
static const uint32_t kJsPostSwapSkeletonBudgetMs = 180000;

/* Device-capability scaling for the wall-clock budgets above. The constants
 * are tuned on a fast desktop host; the SAME interpreter work takes several
 * times longer on a slow embedded CPU (or under emulation), so a fixed wall
 * clock there cuts legitimate scripts mid-boot and the page never renders.
 * jsBudgetScale() (EWebJs.cc) calibrates ONE fixed integer workload against
 * the port clock at first use and returns a multiplier clamped to [1, 8];
 * every WORK budget is consumed through EWEB_JS_BUDGET() so the hard ceiling
 * still exists on every device - it just buys the same amount of interpreter
 * work everywhere. Cadence constants (flush gaps, probe TTL) are NOT work
 * budgets and stay unscaled. EWEB_JS_BUDGET_SCALE=<n> overrides the probe. */
uint32_t jsBudgetScale();
void jsBudgetClockRegister(uint64_t (*tic)(void*), void* ud);
/* True when the URL names a telemetry/analytics bundle the script runner
 * skips or deprioritises (EWebJs.cc); used by taskPriorityFor to keep such
 * fetches off the render-critical bandwidth. */
bool jsUrlIsTelemetryBundle(const std::string& url);
#define EWEB_JS_BUDGET(ms) ((uint32_t)(ms) * jsBudgetScale())

/* Visible non-whitespace characters at or above which the blank-shell probe
 * (pageShowsSkeletonPlaceholder) counts a page as carrying real content.
 * A CSR shell paints at most chrome fragments (a skip-link, an empty aria
 * live region); real server content - even a bare <noscript> banner - easily
 * clears this bar, so the skeleton budgets stay armed only while the
 * viewport is effectively blank. */
static const int kBlankShellTextChars = 24;

/* Expand a CDN combo URL ("https://host/path/??a.js,b.js,c.js") into one URL
 * per component. A combo downloads as ONE script body, so a watchdog cut on a
 * hanging middle component (taobao's jstracker telemetry spins forever between
 * lib-mtop and lib-env in the same bundle) discards every component after it
 * and starves the page's data path. Queueing the components as separate slots
 * keeps document order while giving each its own run budget. Non-combo URLs
 * pass through untouched. */
inline std::vector<std::string> ewebSplitComboUrl(const std::string& url) {
    std::vector<std::string> out;
    size_t q = url.find("/??");
    if(q == std::string::npos) { out.push_back(url); return out; }
    std::string base = url.substr(0, q + 1);   /* through the trailing '/' */
    std::string rest = url.substr(q + 3);
    size_t start = 0;
    while(start <= rest.size()) {
        size_t comma = rest.find(',', start);
        std::string part = (comma == std::string::npos)
            ? rest.substr(start) : rest.substr(start, comma - start);
        if(!part.empty()) {
            if(part.compare(0, 7, "http://") == 0 || part.compare(0, 8, "https://") == 0)
                out.push_back(part);
            else
                out.push_back(base + part);
        }
        if(comma == std::string::npos) break;
        start = comma + 1;
    }
    if(out.empty()) out.push_back(url);
    return out;
}

/* Layout debounce / force caps (see applyPendingLayoutUpdates). */
static const uint32_t kLayoutDebounceMs    = 30;
static const uint32_t kLayoutMaxWaitMs     = 200;
static const uint32_t kLayoutBehindStyleMs = 500;
/* Cap on how long a pending master-style walk may wait for the remaining
 * <link> sheets (m_pendingCss) while subresources keep re-dirtying layout:
 * past it the walk starts anyway (new sheets restart it from scratch). */
static const uint32_t kStyleMaxWaitMs      = 1500;
/* How long BUILD_RENDER_DOC holds the first paint while the <link> sheets
 * queued during the parse (m_pendingCss) are still in flight: the previous
 * page and the progress overlay stay on screen instead of an unstyled
 * skeleton frame (default bullets/link colours, every normally-hidden
 * responsive duplicate visible) that would then restyle live for seconds.
 * Past the cap the paint proceeds with whatever landed - a stuck fetch must
 * not black the view out - and late sheets restyle the visible page. */
static const uint32_t kFirstPaintCssWaitMs = 6000;
/* Wall-clock budget for ONE chunk of a master-style pass, so the engine loop
 * returns to drain commands (STOP/NAVIGATE) and render frames even mid-walk. */
static const uint64_t kStyleBudgetIdleMs   = 25;

/* Download worker pool. The pool starts empty; addTask() wakes a parked
 * worker or spawns a new one (up to kTaskPoolMax) whenever unclaimed tasks
 * outnumber the idle workers. A worker idle for kTaskIdleExitMs tears itself
 * down, so the pool shrinks back to zero once a page's fetches drain. */
static const int      kTaskPoolMax         = 32;
static const uint32_t kTaskIdleExitMs      = 4000;
/* Concurrent in-flight SCRIPT fetches (browser-style connection window).
 * The whole boot burst handshaking at once inflated every request 5-10x
 * (see taskClaimableLocked); 6 overlaps the CDN round trips without the
 * thundering-herd TLS cost. */
static const int      kTaskScriptInflightMax = 6;
/* Per-host script window. The alicdn CDN edges cap aggregate per-host
 * throughput (~670 KB/s measured, curl identical), so extra same-host
 * connections only split the pipe and delay the ordered queue's head;
 * one in flight per host lands each next blocker earliest. */
static const int      kTaskScriptPerHostMax  = 1;

/* Download claim priority (higher wins in getTaskLocked). Render-blocking
 * documents/sheets/scripts/fonts and the images a reader can see must not
 * queue behind the hundreds of fire-and-forget analytics beacons a page
 * fires (taobao opens ~600 mmstat connections per visit); under a plain FIFO
 * claim order those beacons held the majority of the worker pool and starved
 * visible content, which is what made scrolling feel slow.
 * Render-blocking CSS sits one level above scripts: first paint waits on
 * m_pendingCss, while scripts on a paint-first page only run after the swap,
 * so a sheet must never queue behind a burst of script fetches (taobao's 5
 * sheets once waited ~2.2 s behind ~21 scripts for a worker to free up). */
enum {
    kTaskPrioLow      = 0,   /* analytics/tracking beacon: run only when idle */
    kTaskPrioNormal   = 1,   /* content image                                 */
    kTaskPrioHigh     = 2,   /* html / script / font-face                     */
    kTaskPrioCritical = 3,   /* render-blocking stylesheet                    */
};

/* ------------------------------------------------------------------ */
/* Download worker payload types                                       */
/* ------------------------------------------------------------------ */

/* A queued sub-resource fetch. type is one of the public EWEB_TASK_*. */
struct EWebTask {
    std::string url;
    int         type;
    bool        loading;
    int         priority = kTaskPrioNormal;
};

/* A completed fetch. Image tasks carry a bitmap decoded on the worker thread
 * (pure heap work), handed to the engine for an O(1) mount. Ownership stays
 * with the queue entry until consumed: a requeued result keeps the pointer, a
 * dropped one (engineDropPendingWork on a STOP/NAVIGATE) must free it. */
struct EWebResult {
    std::string      url;
    int              type;
    bool             ok;
    std::string      content;
    eweb_surface_t*  image;
    /* FONT_FACE results only: the CSS family name the blob registers under
     * (copied from m_fontFaceFamily on the worker so the engine thread needs
     * no lock to register it). */
    std::string      family;
};

/* ------------------------------------------------------------------ */
/* Engine <-> UI channels                                              */
/* ------------------------------------------------------------------ */

/* UI -> engine command kinds. The four termination triggers (STOP, NAVIGATE,
 * RELOAD, SHUTDOWN) all land here so the engine - which owns the documents,
 * the VM and the surfaces - performs the cleanup in its own context. */
enum EWebCmdKind {
    ECMD_NAVIGATE = 0,
    ECMD_STOP,
    ECMD_RELOAD,
    ECMD_RESIZE,
    ECMD_SCROLL,
    ECMD_INPUT,
    ECMD_KEY,
    ECMD_SET_JS,
    ECMD_EVAL,
    ECMD_SHUTDOWN,
};

struct EWebCmd {
    int          kind;   /* EWebCmdKind                                */
    std::string  url;    /* NAVIGATE target / EVAL script body         */
    int          x;      /* RESIZE w / SCROLL x                        */
    int          y;      /* RESIZE h / SCROLL y                        */
    bool         b;      /* SET_JS enabled                             */
    eweb_event_t ev;     /* INPUT: a copy of the pointer event         */
    eweb_key_event_t kev;/* KEY: a copy of the keyboard event          */
    EWebCmd() : kind(ECMD_NAVIGATE), x(0), y(0), b(false) {
        memset(&ev, 0, sizeof(ev));
        memset(&kev, 0, sizeof(kev));
    }
};

/* Engine -> UI event kinds, drained by ewebview_tick() which fires the
 * matching eweb_listener_t hook for each. */
enum EWebUiEventKind {
    EUET_FRAME = 0,      /* a rendered frame is ready to adopt (m_pendingFrame) */
    EUET_SCROLL_CLAMP,   /* engine-authoritative scroll offset + doc geometry   */
    EUET_URL,            /* visible page url changed                            */
    EUET_BUILD_STATUS,   /* status text + progress + overlay flag (in w)        */
    EUET_TITLE,          /* document.title changed                              */
    EUET_DIALOG,         /* alert/confirm/prompt text (non-blocking)            */
    EUET_TASK_START,
    EUET_TASK_END,
    EUET_TASK_FAILED,
    EUET_TASKS_END,
};

struct EWebUiEvent {
    int         kind;
    std::string text;      /* URL/TITLE/DIALOG/BUILD_STATUS payload */
    int         x;         /* FRAME render scroll X / SCROLL_CLAMP x */
    int         y;         /* FRAME render scroll Y / SCROLL_CLAMP y */
    int         w;         /* FRAME doc width  / BUILD_STATUS overlay flag */
    int         h;         /* FRAME doc height / SCROLL_CLAMP doc height   */
    int         progress;  /* BUILD_STATUS progress                        */
    EWebTask    task;      /* TASK_* payload                               */
    EWebUiEvent() : kind(EUET_FRAME), x(0), y(0), w(0), h(0), progress(0) {}
};

/* ------------------------------------------------------------------ */
/* The engine                                                          */
/* ------------------------------------------------------------------ */

class EWebEngine : public EWebContainerHost {
public:
    explicit EWebEngine(const eweb_port_t* port);
    ~EWebEngine();

    /* ---- embedder-facing entry points (UI thread unless noted) ---- */
    void        setListener(const eweb_listener_t* listener);
    void        tick();                              /* drain engine->UI queue */
    void        releaseFrame(eweb_surface_t* frame); /* return an adopted frame */
    void        setViewport(int w, int h);           /* posts ECMD_RESIZE  */
    void        setDefaultCSS(const char* url);      /* direct setter      */
    void        setJSEnabled(bool enabled);          /* posts ECMD_SET_JS  */
    void        load(const char* url);               /* posts ECMD_NAVIGATE */
    void        stop();                              /* posts ECMD_STOP    */
    void        reload();                            /* posts ECMD_RELOAD  */
    void        scrollTo(int x, int y);              /* posts ECMD_SCROLL  */
    void        postInput(const eweb_event_t& ev);   /* posts ECMD_INPUT   */
    void        postKey(const eweb_key_event_t& ev); /* posts ECMD_KEY     */
    void        evalJS(const char* js);              /* posts ECMD_EVAL    */
    /* UI-thread mirror of the visible page's URL (refreshed by EUET_URL). */
    const char* currentUrlUi() const { return m_uiCurrentUrl.c_str(); }

    /* Settled-state snapshot written by the engine loop each iteration and
     * read by the UI thread through ewebview_is_idle(): true when no build,
     * chunked style walk, layout, scroll catch-up or sub-resource task is
     * outstanding, i.e. the last delivered frame is the final visual state
     * for the current resource set. A stale read only shifts a heuristic
     * capture point, so the plain bool needs no synchronisation. */
    bool uiIdleSnapshot() const { return m_uiIdleSnap; }

    /* ---- EWebContainerHost (engine thread, called from litehtml) ---- */
    virtual bool queueImageTask(const std::string& url) override;
    virtual bool queueIframeTask(const std::string& url) override;
    virtual void drawIframe(const std::string& url, litehtml::uint_ptr hdc,
                            const litehtml::position& pos, const litehtml::position* clip) override;
    virtual void loadCSS(const std::string& url) override;
    virtual void setCSSMedia(const std::string& url, const std::string& media) override;
    virtual void queueNavigation(const std::string& url) override;
    virtual bool buildAbortRequested() const override {
        return m_buildAbort && m_buildPhase != BUILD_IDLE;
    }
    virtual float getDpr() const override { return m_dpr; }

    /* ---- small port accessors ----------------------------------------
     * ticMs: the monotonic millisecond clock (REQUIRED table).
     * portSleepMs: clock.sleep_ms, with a pthread timed-wait fallback when the
     * port leaves it NULL (used by the destructor's worker-reap spin).
     * surfaceW/H: pixel size of a surface (engine thread only - the gfx table
     * is engine-thread per the HAL contract). */
    uint64_t ticMs() const { return m_port.clock.tic_ms(m_port.clock.ud); }
    void     portSleepMs(uint32_t ms);
    int surfaceW(eweb_surface_t* s) const {
        int w = 0, h = 0;
        if (m_port.gfx.surface_dims) m_port.gfx.surface_dims(m_port.gfx.ud, s, &w, &h);
        return w;
    }
    int surfaceH(eweb_surface_t* s) const {
        int w = 0, h = 0;
        if (m_port.gfx.surface_dims) m_port.gfx.surface_dims(m_port.gfx.ud, s, &w, &h);
        return h;
    }

    /* ---- engine thread core (ewebview.cc) ---- */
    void engineLoop();
    void engineStart();
    void engineStop();
    /* Re-derive m_dpr from the port: a probe surface's device buffer size
     * (surface_pixels) over its logical size (surface_dims). Runs on resize
     * so a window moved between 1x/2x displays updates srcset selection. */
    void engineUpdateDpr();
    void taskLoop();                                 /* one pool worker's body */
    /* Park on m_taskCond (m_taskMutex held on entry AND exit) until a task is
     * claimable, shutdown is raised or timeout_ms elapses; true = a task is
     * waiting. */
    bool taskWaitLocked(uint32_t timeout_ms);
    void postCommand(const EWebCmd& cmd);            /* UI -> engine (any thread) */
    void postUiEvent(const EWebUiEvent& ev);         /* engine/worker -> UI */
    bool engineHandleCommand(const EWebCmd& cmd);    /* false on ECMD_SHUTDOWN */
    void engineNavigate(const std::string& url);
    void engineAbortBuild();
    void engineDropPendingWork();
    void engineTeardown();
    void engineRenderFrame(bool full);
    void engineEnsureFramePool();
    void engineFreeFramePool();

    void cleanupBuildResources();
    void setBuildStatus(const std::string& status, int progress);
    void advanceBuildStep();
    bool applyPendingLayoutUpdates();
    void markLayoutDirty(bool build);
    void markContentDirty();
    void drawPageToCacheLocked(int stripY, int stripH);
    void decideModuleNotice();
    void decideCsrNotice();
    bool pageShowsSkeletonPlaceholder() const;
    /* Weaker probe: any visible skeleton-named placeholder at any area (see
     * ewebview.cc); lets module pages keep the skeleton script budget while
     * real chrome surrounds the placeholder columns. */
    bool pageHasSkeletonAny() const;
    /* TTL-cached pageShowsSkeletonPlaceholder(): the probe is a full DOM walk,
     * and jsVmEnter() consults it on EVERY VM run (timer ticks included), so an
     * uncached call would re-walk the whole tree per tick on non-skeleton
     * pages. Re-evaluate at most once per kJsSkeletonProbeTtlMs. */
    bool jsSkeletonProbeCached();
    /* TTL-cached pageHasSkeletonAny(): same walk-cost reasoning as above. A
     * classic-script CSR shell (jd.com) paints its static chrome (search bar,
     * category sidebar, footer) at swap, so pageShowsSkeletonPlaceholder() says
     * "real page"; yet its carousel / recommend / user columns are still
     * skeleton-named placeholders that only the React bundle at the queue tail
     * fills. Latching the post-swap skeleton budget on this weaker probe lets
     * that bundle run - and lets a slow but legitimate anti-bot script ahead of
     * it (pc-tk.js, ~10 s of software canvas/WebGL fingerprinting on this VM)
     * finish defining getJsToken instead of being watchdog-cut at 3 s. */
    bool jsSkeletonAnyProbeCached();
    void drawModuleNotice(eweb_surface_t* cache, int cacheW, int cacheH);
    void clampScrollLocked(int docWidth, int docHeight);
    void postScrollClamp();
    void requestBuildAbort();

    bool hasSeenCSS(const std::string& url) const;
    bool hasLoadedCSS(const std::string& url) const;
    void rememberCSS(const std::string& url);
    void rememberLoadedCSS(const std::string& url);
    void forgetCSS(const std::string& url);

    bool addTask(const EWebTask& task);
    void removeTask(const std::string& url);
    bool getTask(EWebTask& task);
    bool getTaskLocked(EWebTask& task);   /* m_taskMutex held */
    /* A queued task a worker may claim right now (m_taskMutex held): script
     * fetches stay parked while m_holdScriptsForCss is raised. */
    bool taskClaimableLocked(const EWebTask& t) const;
    /* Drop the script-fetch hold and wake the pool (any thread). */
    void releaseScriptHold();
    std::string taskPageUrl();
    void setTaskPageUrl(const std::string& url);
    bool loadHtmlTask(const std::string& url);
    bool loadCSSTask(const std::string& url);
    bool loadImageTask(const std::string& url);
    bool loadIframeTask(const std::string& url);
    /* Static <iframe> rendering (engine thread): fetch lands raw HTML in
     * m_iframeHtml; drawIframe lazily lays out/paints a sub-document into a
     * cached surface at the frame's laid-out size. */
    void renderIframeSurface(const std::string& url, int w, int h);
    void clearIframeCaches();
    /* Fix22: wheel/key paging inside a rendered sub-document. Returns true when
     * an iframe under the pointer accepted the offset (browser scroll chaining
     * lets edges fall through to the ancestors / main document). */
    bool scrollIframeAt(int cx, int cy, int dy);
    bool loadFontFaceTask(const std::string& url);
    /* Scan raw CSS/HTML text for @font-face blocks and queue a FONT_FACE
     * fetch for every not-yet-seen src url (see ewebview.cc). baseUrl
     * resolves relative src urls (the stylesheet's own url, or the document
     * url for inline <style>). */
    void scanFontFaces(const std::string& text, const std::string& baseUrl);
    bool loadScriptTask(const std::string& url);
    void pushResult(const EWebResult& result);
    bool getResult(EWebResult& result);
    bool processResults();
    bool loadCSSContent(const std::string& url, const std::string& content);
    bool loadHtmlContent(const std::string& content);
    bool loadImageContent(const std::string& url, uint8_t* data, int sz);
    bool mountDecodedImage(const std::string& url, eweb_surface_t* img);

    /* ---- JavaScript (mario VM) integration (EWebJs.cc) ----
     * Everything below runs on the engine thread, which exclusively owns the
     * VM and the documents. */
    void initJsVm();
    void resetJsVm();
    bool runPageScripts();
    bool runNextPageScript();
    /* First script that may execute now under the post-swap ordered/async
     * rules, or m_jsScripts.size() when the queue has no ready candidate. */
    size_t jsFindReadyPageScript() const;
    /* A <script> spliced into the tree by a DOM mutation (appendChild /
     * insertBefore / replaceChild) must fetch+run like a parser-inserted one:
     * append an ordered slot (external src fetched async, inline body ready)
     * and re-arm BUILD_RUN_JS if the page had already gone idle. */
    void jsDynamicScriptInserted(void* script_el);
    void jsProgressiveFlush(bool force);
    bool applyJsWriteBuffer();
    void jsDropWriteBuffer();
    bool jsIsRunaway(const std::string& src) const;
    void jsVmEnter(bool appScript = false);
    bool jsVmExit();
    void jsOnVmStep(struct st_vm* vm);
    static void jsVmStepHook(struct st_vm* vm, void* data);
    /* Await spin tick (mario vm->on_await_pending): pump the DOM timer /
     * message-queue so a promise awaited by __await() settles instead of
     * degrading to undefined. See EWebJs.cc. */
    static int  jsAwaitPendingTick(struct st_vm* vm, struct st_var* promise);
    int         jsPumpAwaitScript();
    void registerEventNatives(struct st_vm* vm);
    void registerWebNatives(struct st_vm* vm);

    /* The document a script operates on: the build doc while a build is in
     * flight, the visible doc afterwards. BUILD_SWAP_DOC hands over the SAME
     * document object, so element handles stay valid for the page's life. */
    litehtml::document* jsActiveDoc() const { return (m_buildDoc != nullptr) ? m_buildDoc : m_doc; }
    bool jsActiveIsBuild() const { return m_buildDoc != nullptr; }
    /* URL of the document a script is talking to (document.cookie scoping). */
    const std::string& jsDocumentUrl() const {
        return (!m_buildHtmlUrl.empty()) ? m_buildHtmlUrl : m_currentHtmlUrl;
    }
    void jsMarkLayoutDirty() { markLayoutDirty(jsActiveIsBuild()); jsProgressiveFlush(false); }
    /* A <style> element's text was rewritten from JS (gestalt injects per-field
     * sheets like `#label-x > div{color:transparent}` this way). litehtml's
     * add_stylesheet grows the master sheet but only the engine loop drives the
     * chunked restyle, so flag it here or the new rules never reach the tree. */
    void jsMarkStyleDirty() {
        if(jsActiveIsBuild()) { m_buildNeedsStyleUpdate = true; return; }
        if(!m_needsStyleUpdate) m_styleNeedSince = ticMs();
        m_needsStyleUpdate = true;
    }
    /* Forced reflow: geometry reads (getBoundingClientRect and the offset,
     * client, scroll families via jsElGetRect, and getComputedStyle
     * used-values via jsElGetStyle) must reflect pending layout, as in a real
     * browser. Runs a synchronous layout-only flush (no raster) when the
     * visible doc is dirty. Defined in EWebJs.cc. */
    void jsForceReflow();

    void jsFireLoadEvents();
    void jsRestoreNoJsFallback();
    void jsFireResizeEvent();
    void jsFireScrollEvent();
    /* Poll setInterval/setTimeout callbacks (engine loop step 7). Brackets the
     * poll with jsVmEnter/jsVmExit and returns how many timers fired (0 when
     * the VM is off/disabled/page-disabled). */
    int  jsPollTimers();
    /* Drain completed async-fetch jobs and settle their promises on the VM
     * thread (engine loop step 7b, right after jsPollTimers). Returns how many
     * promises were settled. */
    int  jsFetchPoll();
    /* Run the connectedCallback upgrade reaction for custom elements inserted
     * after their define() one-shot upgrade (engine loop step 7c, after
     * jsFetchPoll). github's React fill commit appends <relative-time> etc.
     * long after define() saw matched=0; without this they never format and
     * stay grey skeletons. Returns how many element names were processed. */
    int  jsDrainCeUpgrades();
    /* True while a one-shot ~0-ms JS macrotask (a queued MessageChannel post -
     * React's scheduler continuation) is armed to fire on the next poll. Engine
     * loop step 9 defers the repaint while this holds, so a JS task chain runs
     * back-to-back and paints once it drains instead of after every slice. */
    bool jsHasImminentTimers();
    /* Fire "load"/"error" on the dynamic <script> element of slot i so
     * webpack's d.l chunk loader settles (see m_jsScriptEls). */
    void jsFireScriptElEvent(size_t i, const char* type);
    /* Fire the queued "load" events of javascript:/data:/about:blank iframes
     * (see m_jsIframeLoadEls). The container only loads http(s) frames, so a
     * size-watcher shim's `iframe.onload` (amap watchSize) would never run
     * without this dispatch. */
    void jsFlushIframeLoadEvents();
    /* Record a dynamically-inserted <link rel=stylesheet> (url -> element) so
     * its load/error event can be fired when the sheet fetch settles. Rspack's
     * miniCss chunk loader parks the chunk promise on link.onload/onerror;
     * without this dispatch a CSS chunk never settles and every await on
     * __webpack_require__.e() strands. */
    void jsNoteDynamicStylesheet(const std::string& url, void* link_el);
    /* Fire "load"/"error" on every tracked <link> for url and untrack them. */
    void jsFireLinkElEvent(const std::string& url, const char* type);
    /* A sheet already applied before this link was inserted still needs load,
     * but dispatching inside appendChild would re-enter the DOM mutation. */
    void jsDeferLinkElEvent(const std::string& url, const char* type);
    int  jsFlushLinkElEvents();
    /* Record an <img> whose src was set from script (url -> element) so its
     * load/error event can be fired when the image fetch settles. React's
     * preload pattern (new Image(); img.onload=...; img.src=...) parks the
     * commit that appends the real <img> on that onload; without this dispatch
     * a detached image's onload never fires and the carousel cover never
     * mounts (pinterest.com left column stays a grey placeholder). */
    void jsNoteImageEl(const std::string& url, void* img_el);
    /* Fire "load"/"error" on every <img> tracked for url and untrack them. */
    void jsFireImgElEvent(const std::string& url, const char* type);
    /* Dispatch the DOM mouse events for one pointer gesture (state/button are
     * the public EWEB_MOUSE_x / EWEB_BUTTON_x values). Returns false when a
     * listener cancelled it. */
    bool jsDispatchMouseEvent(int mouseState, int button, int cx, int cy);
    /* Dispatch "wheel" + legacy "mousewheel" at the element under the client
     * point (lines: notches, positive = content down). Returns false when a
     * listener cancelled the gesture, so the caller skips the default scroll. */
    bool jsDispatchWheelEvent(int cx, int cy, int lines);
    /* Clear a stale Angular 1.x $rootScope.$$phase left behind when an
     * uncaught error interrupted a $digest mid-run (every later $apply then
     * throws "inprog" forever). Throttled page-scope sweep between engine
     * ticks, when no JS is on the stack so any set phase is leaked garbage;
     * a cheap no-op on pages without the angular global. */
    void jsRecoverAngularPhase();
    /* Run an embedder-supplied script in the page's global scope on the
     * engine thread (ECMD_EVAL). Same between-ticks safety as the phase
     * sweep: skipped while a VM run is in flight. Results reach the embedder
     * through the page's console (JSMIRROR) or DOM mutations. */
    void jsEvalExternal(const std::string& js);
    void jsMaybeRecoverPage();
    /* Fire a non-cancelable DOM event (focus/blur/focusin/focusout/...) at an
     * element. No-op without a VM. */
    void jsDispatchSimpleEvent(litehtml::element* el, const char* type, bool bubbles);
    /* Fire a cancelable DOM event (e.g. "submit") at an element; returns false
     * when a listener called preventDefault(). True (no-op) without a VM. */
    bool jsDispatchCancelableEvent(litehtml::element* el, const char* type, bool bubbles);
    /* Follow an <a href> under a left-button release. cx/cy are client coords. */
    void handleAnchorClick(int cx, int cy);

    /* ---- keyboard + focus + form-control interaction (engine thread) ----
     * One keyboard gesture: dispatch the DOM key events to the focused element
     * and, unless cancelled, run the default action (text editing, control
     * activation, focus traversal). */
    void handleKeyEvent(const eweb_key_event_t& kev);
    /* The engine's built-in response to a key that was not cancelled: text
     * editing on the focused field, Space/Enter activation of a focused
     * control, Tab focus traversal, arrow-key handling in an open <select>.
     * `domKey`/`mods` are the already-mapped DOM key string and JS_EVENT_MOD_*
     * bits computed by handleKeyEvent. */
    void handleKeyDefault(const eweb_key_event_t& kev, const char* domKey, unsigned mods);
    /* Move focus to `el` (NULL clears it), firing blur/focusout on the old and
     * focus/focusin on the new element. Repaints when the caret changes. */
    void setFocus(litehtml::element* el);
    void clearFocus();
    /* Toggle a runtime pseudo-class (e.g. "hover", "focus") on `el` and every
     * ancestor up to the root, then re-run the CSS cascade so :hover/:focus/
     * :focus-within selectors that just started or stopped matching take
     * effect. Returns true when any element's pseudo-class list actually
     * changed. Safe to call with el=NULL. */
    bool applyPseudoClassChain(litehtml::element* el, const char* name, bool add);
    /* Focus traversal across focusable elements (form widgets + <a href>) in
     * document order; reverse walks backwards (Shift+Tab). */
    void focusNext(bool reverse);
    /* Map a hit element to the form control it belongs to (walks up ancestors),
     * or NULL. The pointer is an eweb_el_input* (see eweb_el_input.h). */
    void* widgetAt(litehtml::element* el) const;
    /* Nearest focusable element at/above `el` (a form widget, an <a href>,
     * or a contenteditable editing host). */
    litehtml::element* focusableAt(litehtml::element* el) const;
    /* The contenteditable editing host `el` belongs to: the nearest
     * ancestor-or-self carrying the attribute, unless that says "false". */
    static litehtml::element* editableHostOf(litehtml::element* el);
    /* Run one editing command against a focused editing host through the
     * script-side editing model (see EWebEditingJs.h for the ops). Returns true
     * when the host's content changed. False (no-op) without a VM. */
    bool jsEditableCommand(litehtml::element* host, const char* op, const char* text);
    /* Refresh the contenteditable caret rect from the script-side selection
     * (hook op "caretrect"); viewport coordinates, valid only while the
     * focused editable host keeps a collapsed selection. */
    void jsUpdateCaret();
    /* Paint the caret bar into the page cache (viewport coords + overscan). */
    void drawCaret(eweb_surface_t* cache);
    /* The element under the given client coords (viewport-relative), or NULL.
     * Same hit test jsDispatchMouseEvent uses. */
    litehtml::element* hitElementAt(int cx, int cy);
    /* Run a form control's click default action (toggle/activate/open/caret). */
    void activateWidget(void* widget, int localX, int localY);
    /* Submit the <form> enclosing `field` (GET -> action?query navigation). */
    void submitForm(litehtml::element* field);
    /* Draw an open <select>'s dropdown overlay onto the frame (after the page). */
    void drawSelectPopup(eweb_surface_t* cache);
    /* Compute the open <select>'s dropdown overlay rect (logical/cache coords)
     * plus its row height and visible row count; false when nothing is open.
     * Shared by drawSelectPopup() and the popup mouse hit-test so they agree. */
    bool selectPopupRect(litehtml::position& out, int& rowH, int& visibleRows);
    /* Uncheck the same-name radio siblings of `widget` across the active doc. */
    void clearRadioSiblings(void* widget);
    /* Fire a bubbling, non-cancelable input/change event at a form control. */
    void fireWidgetEvent(litehtml::element* el, const char* type);
    /* Keyboard page scroll (line/page step): adopts the offset, repaints, fires
     * the page's scroll handlers and republishes it to the embedder. */
    void scrollByKey(int dx, int dy);
    void jsRunPendingNavigation();
    void jsInvalidateHandles();
    void jsFreeDetachedNodes();

    /* DOM bridge callbacks (js_dom_callbacks_t signatures). `ctx` is always
     * the owning EWebEngine; element handles are litehtml::element*. */
    static void  jsAlert(void* ctx, const char* msg);
    static void  jsDocumentWrite(void* ctx, const char* html);
    static char* jsGetTitle(void* ctx);
    static void  jsSetTitle(void* ctx, const char* title);
    static char* jsGetUrl(void* ctx);
    static void* jsGetElementById(void* ctx, const char* id);
    static char* jsElGetText(void* ctx, void* el);
    static void  jsElSetText(void* ctx, void* el, const char* text);
    static char* jsElGetHtml(void* ctx, void* el);
    static void  jsElSetHtml(void* ctx, void* el, const char* html);
    static char* jsElGetAttr(void* ctx, void* el, const char* name);
    static void  jsElSetAttr(void* ctx, void* el, const char* name, const char* value);
    static char* jsElGetTag(void* ctx, void* el);
    static void  jsElGetImageSize(void* ctx, void* el, int* w, int* h);
    static void* jsGetRoot(void* ctx);
    static void* jsGetBody(void* ctx);
    static void* jsGetHead(void* ctx);
    static int   jsQueryAll(void* ctx, void* root, const char* selector,
                            int skip, void** out, int max);
    static bool  jsElMatches(void* ctx, void* el, const char* selector);
    static void* jsCreateElement(void* ctx, const char* tag);
    static void* jsCreateTextNode(void* ctx, const char* text);
    static void* jsCreateComment(void* ctx, const char* text);
    static void* jsElParent(void* ctx, void* el);
    static int   jsElChildCount(void* ctx, void* el);
    static void* jsElChild(void* ctx, void* el, int idx);
    static bool  jsElIsTag(void* ctx, void* el);
    static bool  jsElIsComment(void* ctx, void* el);
    static bool  jsElIsLive(void* ctx, void* el);
    static bool  jsElAppendChild(void* ctx, void* parent, void* child);
    static bool  jsElInsertBefore(void* ctx, void* parent, void* child, void* ref);
    static void* jsElCloneNode(void* ctx, void* el, int deep);
    static bool  jsElRemoveChild(void* ctx, void* parent, void* child);
    static void  jsElRemoveAttr(void* ctx, void* el, const char* name);
    static int   jsElGetScriptAsync(void* ctx, void* el);
    static void  jsElSetScriptAsync(void* ctx, void* el, bool async);
    static void  jsElGetRect(void* ctx, void* el, int* x, int* y, int* w, int* h);
    static bool  jsElCaretRect(void* ctx, void* el, int offset, int* x, int* y, int* w, int* h);
    static void  jsElTransformRect(void* ctx, void* el, int* x, int* y, int* w, int* h);
    static void  jsElOffsetParentOrigin(void* ctx, void* el, int* x, int* y);
    static void* jsElFromPoint(void* ctx, int x, int y);
    static void  jsElGetClientSize(void* ctx, void* el, int* w, int* h);
    static void  jsElGetClientOffset(void* ctx, void* el, int* left, int* top);
    static void  jsGetScroll(void* ctx, int* x, int* y);
    static void  jsGetDocumentSize(void* ctx, int* w, int* h);
    static char* jsElGetStyle(void* ctx, void* el, const char* prop);
    static void  jsElFocus(void* ctx, void* el);
    /* HTML autofocus insertion step: focus the first [autofocus] focus
     * candidate inside `root` (bridge insertion hooks + load scan). */
    void         jsAutofocusInserted(litehtml::element* root);
    static void  jsElBlur(void* ctx, void* el);
    static void* jsGetActiveElement(void* ctx);
    /* document.currentScript backend: the <script> element whose body is
     * executing right now (nullptr outside a script run). */
    static void* jsGetCurrentScript(void* ctx);
    void*        jsCurrentScriptEl();
    /* Stand-in <script src> element for a stripped static script tag: searches
     * the live tree for a <script> carrying this src, else materialises one in
     * <head> and returns it (nullptr if the doc/host is gone). The parser also
     * retains the original id so self-locating bundles can find their own tag
     * through getElementById (Google Workspace's `base-js`). Pre-materialising
     * every queued external script makes document.getElementsByTagName("script")
     * and document.scripts see real attached nodes - SDKs that locate themselves
     * via the script list otherwise get an empty list and dereference undefined
     * (taobao baxia: `ref.parentNode.insertBefore(...)` -> "can not find
     * function 'insertBefore'"). */
    void*        jsScriptStandInEl(const std::string& url,
                                   const std::string& id = std::string());
    void         jsMaterializeScriptStandIns();
    /* selectionStart/End + setSelectionRange()/select() backends: codepoint
     * offsets into the focused text control's live value. */
    static bool  jsElGetSel(void* ctx, void* el, int* s, int* e);
    static void  jsElSetSel(void* ctx, void* el, int s, int e);
    /* Element.dataset seed: packs the element's data-* attributes (keys
     * camelCased) as "key\x1fvalue\x1e" in a mario_malloc'd buffer. */
    static char* jsElGetDataset(void* ctx, void* el);
    static char* jsElAttrSnapshot(void* ctx, void* el);
    static void  jsElScrollIntoView(void* ctx, void* el);
    /* Element-level overflow scrolling (js_dom.h el_scroll_* hooks): live
     * offset read, clamped write (true = moved, bridge fires "scroll") and
     * the laid-out content extent behind scrollWidth/scrollHeight. */
    static void  jsElScrollGet(void* ctx, void* el, int* x, int* y);
    static bool  jsElScrollSet(void* ctx, void* el, int x, int y);
    static void  jsElScrollExtent(void* ctx, void* el, int* w, int* h);

    /* Web/BOM bridge callbacks (js_web_callbacks_t signatures). */
    static bool  jsWebConfirm(void* ctx, const char* message);
    static char* jsWebPrompt(void* ctx, const char* message, const char* def);
    static void  jsWebGetViewport(void* ctx, int* w, int* h);
    static int   jsWebGetColorScheme(void* ctx);
    static float jsWebGetDpr(void* ctx);
    static void  jsWebGetScreen(void* ctx, int* w, int* h, int* depth);
    static void  jsWebGetScroll(void* ctx, int* x, int* y);
    static void  jsWebScrollTo(void* ctx, int x, int y);
    static void  jsWebNavigate(void* ctx, const char* url);
    static void  jsWebReload(void* ctx);
    static void  jsWebUpdateUrl(void* ctx, const char* url);
    static char* jsWebGetCookie(void* ctx);
    static void  jsWebSetCookie(void* ctx, const char* cookie);
    static char* jsWebStorageLoad(void* ctx, bool session);
    static void  jsWebStorageSave(void* ctx, bool session, const char* blob);
    /* Synchronous XHR/fetch backend: performs one blocking request on the
     * engine thread (direct port->net.request call, never the download task
     * queue). out_body/out_headers are mario_malloc'd; false = network
     * error. Redirects are followed here, cookies scoped per hop.
     * out_body_len (when non-NULL) receives the body byte length including
     * embedded NULs, so binary responses survive the bridge intact. */
    static bool  jsWebRequest(void* ctx, const char* method, const char* url,
                              const char* headers, const char* body,
                              int* status, char** out_body, char** out_headers,
                              int* out_body_len);
    /* Thread-safe core of jsWebRequest: same redirect/cookie handling but the
     * document base URL is passed in (workers have no script context) and the
     * outputs are plain malloc'd (mario's allocator is engine-thread only). */
    static bool  jsWebRequestRaw(const eweb_port_t* port, const char* method,
                                 const std::string& url, const char* headers,
                                 const char* body, const std::string& base_url,
                                 int* status, char** out_body, char** out_headers,
                                 int* out_body_len);
    /* createImageBitmap decode hook: port image.decode + optional vertical
     * mirror; the surface is released through jsWebImageFree. */
    static void* jsWebImageDecode(void* ctx, const uint8_t* data, int size,
                                  int flip_y, int* w, int* h);
    static void  jsWebImageFree(void* ctx, void* bitmap);
    /* createImageBitmap(img) source: dims of the container-owned surface
     * from jsCanvasBitmapFromElement (borrowed, never freed). */
    static void  jsWebBitmapDims(void* ctx, void* bitmap, int* w, int* h);
    /* ES module loader hooks (mario `_resolve_m_func` / `_load_m_func`): a
     * static `import` / dynamic `import()` in a running script canonicalises
     * its specifier to an absolute URL against the importing module (falling
     * back to the <script src> in flight, then the document) and fetches the
     * source synchronously through jsWebRequest. Both are process-wide in
     * mario, so the engine is recovered from vm->on_step_data. */
    static struct st_mstr* jsModuleResolve(struct st_vm* vm, const char* spec, const char* base);
    static struct st_mstr* jsModuleLoad(struct st_vm* vm, const char* spec);
    /* Background ES-module prefetch: worker threads pull module bodies into a
     * URL-keyed cache ahead of the VM's synchronous import evaluation, and
     * each fetched body is scanned for further import specifiers so the graph
     * fans out without waiting for execution. jsModuleLoad takes cache hits
     * (waiting only when a worker is already fetching that exact URL) and
     * falls back to the direct synchronous fetch otherwise. EWEB_MODULE_PREFETCH=0
     * disables it; EWEB_MODULE_PREFETCH=N sets the worker count (default 4). */
    struct ModulePrefetch;
    ModulePrefetch*           m_jsPrefetch;
    void jsPrefetchStart();
    void jsPrefetchStop();
    /* Drop all cached bodies + queued fetches of the page being left (every
     * navigation/reload); in-flight old-page fetches discard their results. */
    void jsPrefetchFlush();
    static void* jsPrefetchWorker(void* arg);
    /* Scan a fetched module body for import specifiers and enqueue them.
     * gen is the page generation the body belongs to; a flush (navigation)
     * makes stale specifiers drop instead of entering the new page's queue. */
    void jsPrefetchScan(const std::string& module_url, const char* body, uint64_t gen);
    /* Enqueue one absolute-or-relative specifier (resolved against base, or
     * the import map for bare specifiers) for background fetch. */
    void jsPrefetchEnqueue(const std::string& spec, const std::string& base, uint64_t gen);
    /* Seed workers + enqueue every parser-extracted module <script src>. */
    void jsSeedPrefetch();
    /* Cache lookup: 1 = hit (*body/*status malloc'd copies), -1 = waited for
     * an in-flight worker fetch that failed, 0 = not cached (fetch sync). */
    int  jsPrefetchTake(const std::string& url, int* status, char** body);
    /* Resolve a bare module specifier through the page import map (exact key,
     * then longest trailing-slash prefix). Empty string when unmapped. */
    std::string jsImportMapLookup(const char* spec);
    /* Run one queued script body. Module/defer scripts are registered in the
     * mario module registry under their absolute URL (vm_load_run_module) so a
     * later `import` of the same chunk URL from another bundle shares THIS
     * evaluation's webpack runtime state instead of re-evaluating a second,
     * registry-less copy (github rspack chunks). Classic scripts use the plain
     * vm_load_run global-scope path. */
    bool jsRunScriptBody(const std::string& src, bool moduleish);
    /* Point vm->cur_module_spec at the absolute URL of the top-level script
     * about to run (import.meta.url / relative-import base); NULL clears it. */
    void jsSetModuleBase(bool on);

    /* ---- Canvas 2D (EWebCanvasGlue.cc) ---- */
    void registerCanvasNatives(struct st_vm* vm);
    EWebCanvas* getOrCreateCanvas(const std::string& id, int w, int h);
    /* True if `h` is one of the registered EWebCanvas* handles. The canvas
     * bridge routes both EWebCanvas* and raw eweb_surface_t* (anonymous
     * ImageData bitmaps) through set_pixel/get_pixel, so the glue must tell
     * them apart before casting. */
    bool isJsCanvas(void* h) const;
    /* True when any live canvas is driven by a software WebGL context: its
     * per-frame rasterization runs INSIDE JS callbacks and legitimately needs
     * the long run budget (see jsVmEnter). */
    bool jsWebGlActive() const;
    void freeCanvases();
    /* Paint one live canvas backing store into its element box (device space),
     * src-over blended, from html_tag::draw via the container. */
    void drawCanvas(litehtml::uint_ptr hdc, const litehtml::element* el,
                    const litehtml::position& pos, const litehtml::position* clip);
    static void* jsCanvasCreate(void* ctx, const char* id, int w, int h);
    static void* jsCanvasBitmapFromElement(void* ctx, void* el);

    /* DOM-mutation journal: survives a document.write() reparse so the rebuilt
     * page keeps script-applied state. Cleared per page load. */
    struct JsMutation {
        int         kind;    /* 0 = text, 1 = attribute, 2 = document title */
        std::string id;      /* target element id (empty for kind 2)        */
        std::string name;    /* attribute name (kind 1 only)                */
        std::string value;
    };
    void recordJsMutation(int kind, const std::string& id,
                          const std::string& name, const std::string& value);
    void replayJsMutations();

    enum BuildPhase {
        BUILD_IDLE = 0,
        BUILD_PRELOAD_CSS,
        BUILD_CREATE_DOC,
        BUILD_RUN_JS,
        BUILD_RENDER_DOC,
        BUILD_SWAP_DOC,
        BUILD_FAILED,
    };

    /* The port, copied by value at create time. Containers and canvases keep
     * a pointer to this member, so it must never move: EWebEngine lives
     * inside struct ewebview and is addressed through it. */
    eweb_port_t                 m_port;

    std::string                 m_defaultCSSUrl;
    /* Authoritative URL of the visible page. ENGINE-THREAD ONLY. */
    std::string                 m_currentHtmlUrl;
    /* UI-thread mirror of m_currentHtmlUrl, refreshed from EUET_URL in
     * tick(); what ewebview_get_url() hands the embedder. */
    std::string                 m_uiCurrentUrl;

    EWebContainer*              m_container;
    litehtml::document::ptr     m_doc;
    EWebContainer*              m_pendingDeleteContainer;
    litehtml::document::ptr     m_pendingDeleteDoc;
    litehtml::context           m_browser_context;
    litehtml::context*          m_activeContext;
    BuildPhase                  m_buildPhase;
    std::string                 m_buildHtmlContent;
    std::string                 m_buildHtmlUrl;
    EWebContainer*              m_buildContainer;
    litehtml::document::ptr     m_buildDoc;
    litehtml::context           m_buildContext;
    litehtml::context*          m_buildTargetContext;

    /* Download worker-pool lifecycle (all guarded by m_taskMutex):
     * m_taskThreads counts the live pool workers (0 by default, grown by
     * addTask up to kTaskPoolMax, each worker decrements it on exit);
     * m_taskBusy counts the ones mid-fetch; m_taskCond wakes parked workers
     * (new task queued / shutdown). m_task_ended is the shutdown flag - read
     * outside the lock by the workers' wait loops, hence volatile. */
    int                         m_taskThreads;
    int                         m_taskBusy;
    /* Paint-first build: script fetches stay queued (taskClaimableLocked)
     * until the render-blocking sheets drain, so a burst of ~20 script TLS
     * connections cannot contend with the handful of sheets first paint
     * waits on (taobao: 5 sheets fetched in ~0.4 s alone vs ~1.4 s alongside
     * 21 scripts). Raised by loadHtmlContent, dropped by releaseScriptHold
     * once m_pendingCss reaches 0 / the css wait caps / the build ends.
     * Guarded by m_taskMutex. */
    bool                        m_holdScriptsForCss;
    volatile bool               m_task_ended;
    pthread_cond_t              m_taskCond;
    int                         m_clientWidth;
    int                         m_clientHeight;
    /* Device pixels per logical (CSS) pixel, derived from the frame pool
     * surfaces (device buffer size / logical size). The port rasterises at
     * this ratio; media queries, srcset selection and devicePixelRatio all
     * read it so a Retina display fetches the 2x image candidates. */
    float                       m_dpr;

    std::vector<EWebTask>       m_taskQueue;
    /* Document the download worker judges cookies against (guarded by
     * m_taskMutex; the worker reads it on every fetch). */
    std::string                 m_taskPageUrl;
    std::vector<std::string>    m_seenCssUrls;
    /* Successfully fetched/applied sheets; seen alone also includes in-flight. */
    std::vector<std::string>    m_loadedCssUrls;
    /* @font-face bookkeeping (m_taskMutex-guarded): urls already queued or
     * fetched, and url -> CSS family name for in-flight font fetches. */
    std::vector<std::string>    m_seenFontUrls;
    std::unordered_map<std::string, std::string> m_fontFaceFamily;
    /* url -> <link media> attribute for in-flight stylesheet fetches. */
    std::unordered_map<std::string, std::string> m_cssMedia;
    pthread_mutex_t             m_cssMediaMutex;
    pthread_mutex_t             m_taskMutex;
    std::vector<EWebResult>     m_resultQueue;
    pthread_mutex_t             m_resultMutex;

    /* Engine thread + cross-thread channels. */
    pthread_t                   m_engineThread;
    bool                        m_engineStarted;
    volatile bool               m_engineStop;
    std::deque<EWebCmd>         m_cmdQueue;
    pthread_mutex_t             m_cmdMutex;
    pthread_cond_t              m_cmdCond;
    std::deque<EWebUiEvent>     m_uiQueue;
    pthread_mutex_t             m_uiMutex;
    /* The listener table (copied). Written by setListener, read by tick - both
     * UI-thread per the public contract; m_uiMutex guards it anyway. */
    eweb_listener_t             m_listener;

    /* Viewport frame pool (double-buffer). The engine renders into a surface
     * taken from m_freeFrames and posts it as m_pendingFrame; tick() hands it
     * to the listener (ownership transfer) and ewebview_release_frame()
     * returns it to the pool. Only pointer ownership crosses m_uiMutex. */
    std::vector<eweb_surface_t*> m_freeFrames;   /* guarded by m_uiMutex */
    eweb_surface_t*             m_pendingFrame;  /* engine-produced, awaiting adoption */
    int                         m_pendingFrameX;
    int                         m_pendingFrameY;
    int                         m_pendingDocW;
    int                         m_pendingDocH;

    /* The engine's authoritative scroll offset (the embedder keeps its own
     * live offset and blits frames shifted by the difference). */
    int                         m_engineScrollX;
    int                         m_engineScrollY;

    /* Dirty flags consumed by the engine loop so render stays draw-only. */
    bool                        m_needsStyleUpdate;
    uint64_t                    m_styleNeedSince;
    bool                        m_needsLayout;
    int                         m_pendingCss;
    /* Wall-clock anchor of the BUILD_RENDER_DOC render-blocking stylesheet
     * wait (kFirstPaintCssWaitMs); 0 = not waiting yet. */
    uint64_t                    m_firstPaintCssWaitSince;
    bool                        m_styleStepInFlight;
    /* Engine-loop settled-state snapshot; see uiIdleSnapshot(). */
    bool                        m_uiIdleSnap;
    /* Click-vs-drag bookkeeping (ECMD_INPUT). */
    int                         m_pressX;
    int                         m_pressY;
    bool                        m_pressValid;
    bool                        m_buildNeedsStyleUpdate;
    bool                        m_buildNeedsLayout;
    bool                        m_flushDeferredImages;
    bool                        m_defaultCssPrepared;
    bool                        m_defaultCssLoading;
    bool                        m_deferBuildStep;
    uint64_t                    m_layoutDirtyAt;
    uint64_t                    m_buildLayoutDirtyAt;
    uint64_t                    m_layoutDirtySince;
    uint64_t                    m_buildLayoutDirtySince;

    /* Engine render target: the pool surface currently being drawn into. */
    eweb_surface_t*             m_pageCache;
    int                         m_cacheScrollX;
    int                         m_cacheScrollY;
    bool                        m_cacheValid;
    bool                        m_contentDirty;
    uint64_t                    m_contentDirtySince;
    /* Wall-clock deadline (ticMs) until which an imminent-timers repaint
     * defer is overridden because the user just gave input. A click/wheel
     * must show its visual feedback promptly even while a 0-ms macrotask
     * chain (wx $digest / React scheduler) is still draining; otherwise the
     * defer can hold the frame up to kRepaintDeferMaxMs and the gesture feels
     * dead. Set on ECMD_INPUT; 0 = no recent input. */
    uint64_t                    m_inputPaintUntil;
    /* True when the visible document's animation timeline has at least one
     * running entry. Set by the engine-loop animation tick; included in the
     * busy check so the loop polls at 4ms instead of parking for 200ms while
     * an animation is in flight. */
    bool                        m_animActive;

    /* ---- JavaScript (mario VM) state ---- */
    struct st_vm*               m_jsVm;
    std::vector<std::string>    m_jsScripts;
    /* Parallel to m_jsScripts: the resolved absolute src of an external
     * <script src> ("" for an inline body) and whether its body is ready
     * (1) or still awaiting its EWEB_TASK_SCRIPT fetch (0). runNextPageScript
     * blocks on a pending slot so classic scripts run in document order. */
    std::vector<std::string>    m_jsScriptSrcs;
    /* Parallel to m_jsScripts: id from each parser-extracted executable script
     * tag (empty when absent or dynamically inserted). Executable tags are
     * stripped before litehtml parses the document, so stand-ins must restore
     * the id for getElementById/self-locating bundle bootstrap code. */
    std::vector<std::string>    m_jsScriptIds;
    /* Parallel to m_jsScripts: true for a parser-extracted type="module" or
     * defer script. A real browser runs those only after parsing ends, so the
     * JS runner flips document.readyState to "interactive" when the first one
     * executes (github's client-env module gates its JSON island read on
     * that). False for dynamically inserted scripts (classic semantics). */
    std::vector<bool>           m_jsScriptDeferred;
    /* Parallel to m_jsScripts: 1 for a parser-extracted `async` external
     * <script src>. In a real browser an async chunk executes only once its
     * fetch lands, which for app-sized bundles is after the parser finished,
     * so it observes readyState=="interactive" (NOT "loading") and any
     * "loading?-wait-for-DOMContentLoaded:run-now" bootstrap takes its
     * immediate branch. Next.js's inlined flight bootstrap closes its RSC
     * ReadableStream on exactly that test; keeping "loading" until the async
     * chunk runs defers the close past hydrateRoot and the root use(stream)
     * suspends into a dehydrated boundary (rokid #418). Flipped monotonically
     * with m_jsScriptDeferred at the run sites. */
    std::vector<char>           m_jsScriptAsync;
    /* Dynamic HTMLScriptElement.async state, including the default
     * force-async=true bit that cannot be represented by the attribute alone.
     * Entries are erased with their nodes and cleared on document rebuild. */
    std::map<void*, int>         m_jsScriptAsyncProps;
    /* Import-map specifier->URL pairs parsed from <script type="importmap">.
     * jsModuleResolve consults it for bare specifiers ("react-dom") that have
     * no relative/URL form; github.com ships react/react-dom/scheduler here. */
    std::vector<std::pair<std::string,std::string>> m_jsImportMap;
    std::vector<char>           m_jsScriptDone;
    /* Parallel to m_jsScripts: whether this slot has already executed. Unlike
     * m_jsNextScript (the first unfinished document-order slot), this also
     * tracks ready async scripts that ran while an earlier fetch was pending. */
    std::vector<char>           m_jsScriptRan;
    /* Parallel to m_jsScripts (kept the same length at every mutation):
     * the litehtml element of a dynamically inserted <script>, nullptr for
     * parser-extracted slots. The ordered run fires "load"/"error" on it so
     * webpack's d.l chunk loader (script.onload = resolve) settles - without
     * it a chunk promise stays pending forever and e.g. Next.js RSC module
     * deps never resolve, stalling hydration (rokid.com's Header). Validate
     * with jsElIsLive before use: the node may have been removed. */
    std::vector<void*>          m_jsScriptEls;
    /* Split CDN combo group range per slot (-1 = not a split combo part).
     * A combo is ONE <script> in the page: its load must fire only after
     * EVERY part ran, not after part 0 (amap's Next Script onLoad runs
     * __initAES__ which constructs the plugin classes the later parts
     * define - firing early left them undefined and killed AES init). */
    std::vector<int>            m_jsScriptComboBase;
    std::vector<int>            m_jsScriptComboEnd;
    /* <iframe> elements whose FIRST src assignment was a non-network scheme
     * (javascript:/data:/about:blank). load_iframe drops those payloads, so
     * their "load" event is queued here and fired asynchronously by
     * jsFlushIframeLoadEvents - the size-watcher recovery chain (amap
     * watchSize: iframe.onload -> contentWindow.onresize) parks on it.
     * Validate with jsElIsLive before use. */
    std::vector<void*>          m_jsIframeLoadEls;
    /* url -> element for dynamically-inserted <link rel=stylesheet> (see
     * jsNoteDynamicStylesheet). The sheet's load/error event is fired when the
     * fetch settles so Rspack's miniCss chunk loader (link.onload = resolve)
     * can settle its chunk promise. Validate with jsElIsLive before use. */
    std::vector<std::pair<std::string, void*>> m_jsLinkEls;
    std::vector<std::pair<std::string, std::string>> m_jsDeferredLinkEvents;
    /* url -> element for <img> nodes whose src was set from script (see
     * jsNoteImageEl). The image's load/error event is fired when the fetch
     * settles so a script that parked work on img.onload (React's preload-
     * then-append) can proceed. Validate with jsElIsLive before use. */
    std::vector<std::pair<std::string, void*>> m_jsImgEls;
    bool                        m_jsHasInlineHandlers;
    /* True when the original <html> tag carried the `no-js` CSS class. Pages
     * (e.g. Next.js) that ship with this class assume their client JS will
     * remove it once the full enhancement pipeline runs; if the engine cannot
     * complete async hydration, the class is re-added after all scripts finish
     * so the no-js fallback CSS remains in effect and the SSR content stays
     * visible instead of being masked by opacity:0 stagger-in tweens. */
    bool                        m_jsOrigHtmlHadNoJs;
    bool                        m_jsEnabled;
    int                         m_jsReparseCount;
    bool                        m_jsRunBeforePaint;
    size_t                      m_jsNextScript;
    bool                        m_jsInjectDone;   /* EWEB_INJECT_JS diagnostic ran once */
    uint64_t                    m_jsScriptWaitSince;
    bool                        m_jsPostSwapRun;
    /* Wall-clock anchor for the post-swap script phase (kJsPostSwapBudgetMs).
     * Set when the phase is armed - at BUILD_SWAP_DOC and again when a
     * dynamically injected <script> re-arms it - so a late lazy-load gets its
     * own budget instead of inheriting a stale one. */
    uint64_t                    m_jsPostSwapAt;
    /* Latched true for the whole post-swap phase once the viewport is observed
     * as a blank CSR shell (pageShowsSkeletonPlaceholder). A client-rendered
     * app paints its chrome (nav/header) FIRST and streams its main content
     * from lazy chunks still queued behind it, so "has real content now" must
     * not collapse the skeleton budget mid-phase: doing so drops the tail that
     * carries the content (pinterest.com's shell-loader placeholder is not
     * *-skeleton-* named, so once React painted the nav the phase budget fell
     * 90s->8s and the already-elapsed clock instantly exhausted at script 60
     * of 74, dropping the lazy chunk that registers the feed's module). Reset
     * wherever m_jsPostSwapAt is (re)armed or cleared; only meaningful while
     * m_jsPostSwapRun is true. */
    bool                        m_postSwapSkelLatch;
    /* Streaming-SSR (React $RC) pages keep appending lazy chunks to the script
     * queue for the whole 90s skeleton budget, so gating DOMContentLoaded/load
     * on "queue drained" delays them up to 90s and any script polling
     * document.readyState=="complete" spins that entire window (pinterest.com
     * wedges on exactly such a poll, starving React's post-load work). A real
     * browser fires load once the INITIAL document's scripts have run; later
     * dynamically-added chunks do not delay it. Record the parser-extracted
     * queue length at swap and fire the load events when that prefix finishes,
     * letting the dynamic tail run post-load. */
    size_t                      m_jsInitialScriptCount;
    bool                        m_jsLoadFired;
    /* ES-module awareness: extract_scripts flags a build whose scripts were
     * skipped as type="module". When such a page is on screen and its body
     * still holds no text a few seconds after the swap, the engine draws a
     * plain notice instead of leaving an unexplained blank viewport (the VM
     * cannot parse ES2020 module bundles, so SPAs render nothing). */
    bool                        m_jsBuildHasModules;
    /* Streaming-SSR awareness: the build's HTML carries React streaming reveal
     * segments (hidden <div id="S:n"> swapped in by trailing inline $RC(...)
     * scripts, with <template id="B:n"> placeholders). The reveal inline
     * scripts sit at the VERY tail of the script queue; if the post-swap live
     * budget drops them the streamed content stays hidden forever and the page
     * paints blank (pinterest.com). Such pages get the large skeleton budget so
     * the reveal tail always runs. */
    bool                        m_jsStreamingSsr;
    bool                        m_jsPageHasModules;
    bool                        m_moduleNoticeDecided;
    bool                        m_showModuleNotice;
    /* Which explanation drawModuleNotice() paints: 1 = the page's content is
     * entirely ES-module generated, 2 = a client-rendered shell whose classic
     * scripts ran (or were dropped) without ever replacing the server-side
     * skeleton placeholder. 0 while no notice is armed. */
    int                         m_noticeKind;
    uint64_t                    m_swapAtMs;
    eweb_font_t*                m_noticeFont;
    bool                        m_jsProgressiveActive;
    uint64_t                    m_jsLastFlushAt;
    uint32_t                    m_jsFlushCostMs;
    bool                        m_jsInScript;
    uint64_t                    m_jsEnterAt;
    uint64_t                    m_jsRunDeadline;  /* wall clock at which the step hook cuts this run */
    bool                        m_jsRunLong;      /* this run was granted a >live budget (spin detector armed) */
    uint32_t                    m_jsSpinPc;       /* spin detector: pc anchor of the current tight-loop window */
    uint64_t                    m_jsSpinAt;       /* spin detector: wall clock when the anchor was (re)set */
    unsigned long               m_jsSpinGl;       /* spin detector: GL work sequence at the anchor */
    int                         m_jsSpinCuts;     /* per-page spin cuts so far (cap lets a true long loop run) */
    uint64_t                    m_jsSkeletonProbeAt;   /* last jsSkeletonProbeCached() evaluation, 0 = never */
    bool                        m_jsSkeletonProbeVal;  /* cached result of the above */
    uint64_t                    m_jsSkeletonAnyProbeAt;  /* last jsSkeletonAnyProbeCached() evaluation, 0 = never */
    bool                        m_jsSkeletonAnyProbeVal; /* cached result of the above */
    uint64_t                    m_jsPrePaintAt;   /* pre-paint phase start (0 = not in it) */
    bool                        m_jsAbortPrePaint; /* last termination was the pre-paint budget */
    bool                        m_jsPrePaintCut;  /* pre-paint phase ended on the budget, not on completion */
    const std::string*          m_jsCurScriptSrc; /* body in flight, for runaway bookkeeping */
    /* Resolved src of the <script> body in flight ("" for inline): backs
     * document.currentScript, which security SDKs use to insert their loader
     * next to themselves. */
    std::string                 m_jsCurScriptUrl;
    /* Run-queue index of the body in flight (-1 = none): lets currentScript
     * find the kept-in-DOM element of an INLINE script (empty src URL) by its
     * original id, so getAttribute('data-*') on it works (amap SDK starter). */
    int                         m_jsCurScriptIdx = -1;
    /* Absolute URL backing vm->cur_module_spec while a top-level script runs
     * (see jsSetModuleBase); stable storage the VM points into. */
    std::string                 m_jsModuleBase;
    /* Stand-in element handed out as document.currentScript for a stripped
     * static <script src> (see jsCurrentScriptEl): the URL it was built for
     * and the cached node, so repeated reads see one stable element. */
    std::string                 m_jsCurScriptElUrl;
    void*                       m_jsCurScriptEl = nullptr;
    std::vector<std::string>    m_jsRunawaySrcs;  /* bodies the run budget terminated: never re-run */
    std::vector<std::string>    m_jsRequeuedSrcs; /* bodies already requeued once after a watchdog cut (see runNextPageScript) */
    uint32_t                    m_jsEnterGen;
    int                         m_jsAbortCount;
    bool                        m_jsPageDisabled;
    /* ticMs() when the watchdog disabled the page's JS; user activity after
     * a short cooldown re-enables it (jsMaybeRecoverPage) so a runaway body
     * can never leave the page permanently deaf to input/eval. */
    uint64_t                    m_jsDisabledAt;
    volatile bool               m_buildAbort;
    volatile uint32_t           m_buildAbortGen;
    std::vector<JsMutation>     m_jsMutations;

    /* ---- Web/BOM bridge state (engine thread only) ----
     * The storage blobs deliberately OUTLIVE the VM (rebuilt on every
     * navigation) so localStorage persists across page loads; they die with
     * the engine. Cookies live in the process-wide EWebCookieJar. */
    std::string                 m_jsLocalStorage;
    std::string                 m_jsSessionStorage;
    std::string                 m_jsPendingNav;
    bool                        m_jsScrollPending;
    void*                       m_jsHoverElement;  /* litehtml::element* */

    /* ---- keyboard / focus / form-control interaction (engine thread) ---- */
    void*                       m_focusElement;    /* focused litehtml::element* */
    /* Contenteditable caret (viewport coords): refreshed on focus/edit/arrow
     * keys, painted with a 530ms blink while the editable host is focused. */
    litehtml::position          m_caretRect;
    bool                        m_caretValid;
    bool                        m_caretDirty;
    bool                        m_caretBlinkOn;
    void*                       m_openSelect;      /* eweb_el_input* with its dropdown open */
    bool                        m_rangeDragging;   /* a range slider is being dragged */
    bool                        m_textDragging;    /* a text control selection is being dragged */
    void*                       m_dragWidget;      /* eweb_el_input* the drag belongs to */
    /* Nodes removeChild() detached but could not free (JS may still hold
     * handles/listeners on them); freed by jsFreeDetachedNodes(). */
    std::vector<litehtml::element*> m_jsDetached;

    /* ---- Canvas 2D registry: one EWebCanvas per live <canvas> id ---- */
    std::vector<EWebCanvas*>    m_jsCanvases;

    /* ---- Static <iframe> renders (Fix20) ---- */
    struct EWebIframeRender {
        int                     w;
        int                     h;
        int                     scrollY;        /* Fix22: sub-doc vertical offset */
        int                     paintedScrollY; /* offset the surface currently shows */
        int                     docH;           /* sub-doc full content height */
        uint64_t                imgGen;   /* m_iframeImageGen at last paint */
        eweb_surface_t*         surf;
        litehtml::context*      ctx;      /* owns the sub-doc's stylesheet set */
        litehtml::document::ptr doc;
        EWebIframeRender() : w(0), h(0), scrollY(0), paintedScrollY(0), docH(0),
            imgGen(0), surf(nullptr), ctx(nullptr) {}
    };
    std::unordered_map<std::string, std::string>      m_iframeHtml;
    std::unordered_map<std::string, EWebIframeRender> m_iframeRenders;
    /* UA sheet text for sub-documents (lazy copy of the default css). */
    std::string                 m_iframeUaCss;
    /* Bumped whenever an image mounts: cached iframe paints re-draw their
     * sub-document so late-arriving article images appear without re-layout. */
    uint64_t                    m_iframeImageGen;
    /* Fix22: last pointer client coords, so key paging can route into the
     * sub-document under the pointer just like the wheel gesture does. */
    int                         m_lastClientX;
    int                         m_lastClientY;
};

} /* namespace eweb */
