/*
 * js_web.c - Browser "BOM" natives for the mario JavaScript VM.
 *
 * See js_web.h for the contract. Pure C; the embedder context and the DOM
 * callback table come from the DOM bridge (js_dom_ctx()/js_dom_callbacks()),
 * and the extra hooks live in a js_web_state hung off vm->root under
 * WEB_BRIDGE_KEY.
 *
 * Layout note: a browser's `window` IS the global object, so everything this
 * bridge installs has to be reachable both as `window.foo` and as a bare
 * `foo`. js_dom aliases `window` onto vm->root itself, so the two names are
 * one object; singletons are created once and then linked from both, and
 * the value accessors are registered on both targets from one table.
 */

#ifdef __cplusplus
extern "C" {
#endif

#include "js_web.h"
#include "js_event.h"
#include "js_dom.h"            /* js_dom_has_pending_timers / monotonic ms */
#include "js_natives_priv.h"
#include "Promise/native_Promise.h"   /* promise_new_deferred(): async fetch */
#include "TypedArray/native_TypedArray.h" /* AudioBuffer Float32Array channels */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <pthread.h>
#include <zlib.h>   /* __ewebInflate: native RFC1950/1951 for pako.Nni tile packets */
#ifdef __has_include
#  if __has_include(<unistd.h>)
#    include <unistd.h>
#    define WEB_HAVE_UNISTD 1
#  endif
#else
#  include <unistd.h>
#  define WEB_HAVE_UNISTD 1
#endif

#define CLS_STORAGE   "Storage"
#define CLS_LOCATION  "Location"
#define CLS_HISTORY   "History"
#define CLS_NAVIGATOR "Navigator"
#define CLS_SCREEN    "Screen"
#define CLS_PERF      "Performance"
#define CLS_CONSOLE   "Console"
#define CLS_XHR       "XMLHttpRequest"
#define CLS_ELEMENT   "Element"
#define CLS_DOMEXCEPTION "DOMException"
/* Class names owned by the sibling bridges, repeated here because the lookup
 * goes through vm->root by name. */
#define CLS_DOCUMENT  "Document"

#define WEB_BRIDGE_KEY "@@web_bridge"
/* Storage entries live in a hidden array of {k,v} objects on the Storage
 * instance itself, so the instance - a member of vm->root - roots them. */
#define STORAGE_ITEMS  "@@items"
#define STORAGE_KEY    "@@k"
#define STORAGE_VAL    "@@v"
/* XHR per-instance state. */
#define XHR_HEADERS    "@@headers"
#define XHR_RESP_HDRS  "@@respHeaders"

/* Fallbacks for the identity strings, so feature detection that reads
 * navigator.userAgent unconditionally always sees something sane. The OS
 * token must match the host we actually run on: Chrome derives both the UA
 * platform substring and navigator.platform from the real OS, and bot
 * detectors cross-check them against other signals. A Linux UA on a macOS
 * build (or a bespoke product token like "MyEwokoBrowser") is an immediate
 * headless/custom-engine tell, so pick the Chrome-shaped string per host.
 * The product token is plain "Chrome/<ver>": the "HeadlessChrome" token is
 * emitted ONLY by legacy automation-driven headless shells and by no real
 * (headed or new-headless) Chrome nor Safari, and it directly contradicts
 * this engine's own navigator.webdriver===false + window.chrome presence -
 * a self-inconsistency risk SDKs match on. A standard non-automated browser
 * reports the ordinary Chrome token. */
#if defined(__APPLE__)
#define DEFAULT_UA      "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/157.0.0.0 Safari/537.36"
#define DEFAULT_PLATFORM "MacIntel"
#define DEFAULT_UA_PLATFORM "macOS"
#elif defined(_WIN32)
#define DEFAULT_UA      "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/157.0.0.0 Safari/537.36"
#define DEFAULT_PLATFORM "Win32"
#define DEFAULT_UA_PLATFORM "Windows"
#else
#define DEFAULT_UA      "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/157.0.0.0 Safari/537.36"
#define DEFAULT_PLATFORM "Linux x86_64"
#define DEFAULT_UA_PLATFORM "Linux"
#endif
#define DEFAULT_LANG    "en-US"

typedef struct {
    vm_t*              vm;
    js_web_callbacks_t cb;
    int64_t            t0_ms;       /* performance.timeOrigin */
    var_t*             window;      /* borrowed: the DOM bridge's global */
    var_t*             document;    /* borrowed */
    var_t*             location;    /* borrowed: window.location */
    var_t*             storage_local;
    var_t*             storage_session;
    var_t*             history_state;   /* pushState/replaceState payload */
    var_t*             console_counters; /* console.count() labels -> n */
    var_t*             console_timers;   /* console.time() labels -> ms */
} js_web_state;

static void web_state_free(void* p) {
    js_web_state* st = (js_web_state*)p;
    if(st == NULL) return;
    mario_free(st);
}

static js_web_state* web_state(vm_t* vm) {
    if(vm == NULL || vm->root == NULL) return NULL;
    var_t* bridge = var_find_own_member_var(vm->root, WEB_BRIDGE_KEY);
    return (bridge != NULL) ? (js_web_state*)bridge->value : NULL;
}

static void* web_ctx(vm_t* vm) { return js_dom_ctx(vm); }

/* ------------------------------------------------------------------ */
/* Number / value coercion                                            */
/* ------------------------------------------------------------------ */

/* JS ToNumber(), NaN included. Unlike js_num() (which is for CSS lengths and
 * deliberately maps junk to 0) this follows the spec, because isNaN() and
 * arithmetic helpers must be able to tell "not a number" apart from 0. */
static double js_tonum(var_t* v) {
    if(v == NULL) return NAN;
    switch(v->type) {
        case V_UNDEF: return NAN;
        case V_NULL:  return 0.0;
        case V_BOOL:  return var_get_bool(v) ? 1.0 : 0.0;
        case V_STRING: {
            const char* s = var_get_str(v);
            if(s == NULL) return NAN;
            while(*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\f' || *s == '\v') s++;
            if(*s == 0) return 0.0;                 /* ToNumber("") == 0 */
            char* end = NULL;
            double d = strtod(s, &end);
            if(end == s) return NAN;
            while(*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r' || *end == '\f' || *end == '\v') end++;
            return (*end == 0) ? d : NAN;           /* trailing junk -> NaN */
        }
        default: return var_get_float64(v);
    }
}

/* Build the narrowest numeric var that holds `d` exactly: small integers stay
 * V_INT (so `parseInt("3") === 3` and string coercion both look right),
 * everything else becomes the canonical double. */
static var_t* js_num_var(vm_t* vm, double d) {
    if(d != d) return var_new_float64(vm, NAN);
    if(d == (double)(int32_t)d && d >= -2147483648.0 && d <= 2147483647.0)
        return var_new_int(vm, (int32_t)d);
    return var_new_float64(vm, d);
}

/* ------------------------------------------------------------------ */
/* URL parsing                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char* protocol;   /* "http:" / "file:" / "" */
    char* hostname;   /* host without the port */
    char* port;       /* "" when absent */
    char* host;       /* hostname[:port] */
    char* pathname;   /* always starts with '/' for a hierarchical URL */
    char* search;     /* "?..." or "" */
    char* hash;       /* "#..." or "" */
    char* origin;     /* "http://host[:port]" or "null" */
} js_url_t;

static void url_free(js_url_t* u) {
    if(u == NULL) return;
    if(u->protocol) mario_free(u->protocol);
    if(u->hostname) mario_free(u->hostname);
    if(u->port)     mario_free(u->port);
    if(u->host)     mario_free(u->host);
    if(u->pathname) mario_free(u->pathname);
    if(u->search)   mario_free(u->search);
    if(u->hash)     mario_free(u->hash);
    if(u->origin)   mario_free(u->origin);
    memset(u, 0, sizeof(*u));
}

/* Split a URL into its parts. Deliberately tolerant: file:// and relative
 * URLs both show up here, and pages read location.pathname off them without
 * checking. Every field is set (possibly to ""), so url_free() is always safe. */
static void url_parse(const char* url, js_url_t* u) {
    memset(u, 0, sizeof(*u));
    u->protocol = js_strdup("");
    u->hostname = js_strdup("");
    u->port     = js_strdup("");
    u->host     = js_strdup("");
    u->pathname = js_strdup("");
    u->search   = js_strdup("");
    u->hash     = js_strdup("");
    u->origin   = js_strdup("null");
    if(url == NULL) return;

    const char* p = url;

    /* scheme: everything up to "://" (or ":" for the opaque ones) */
    const char* colon = strchr(p, ':');
    const char* slash = strchr(p, '/');
    const char* qmark = strchr(p, '?');
    const char* hash  = strchr(p, '#');
    bool has_scheme = (colon != NULL) && (slash == NULL || colon < slash) &&
                      (qmark == NULL || colon < qmark) && (hash == NULL || colon < hash);
    if(has_scheme) {
        char* sch = js_strndup(p, (uint32_t)(colon - p));
        if(sch != NULL) {
            mstr_t* m = mstr_new("");
            mstr_append(m, sch);
            mstr_add(m, ':');
            mario_free(sch);
            mario_free(u->protocol);
            u->protocol = js_strdup(m->cstr);
            mstr_free(m);
        }
        p = colon + 1;
    }

    if(p[0] == '/' && p[1] == '/') {
        /* authority: //host[:port]/path */
        p += 2;
        const char* aend = p;
        while(*aend != 0 && *aend != '/' && *aend != '?' && *aend != '#') aend++;
        const char* pc = (const char*)memchr(p, ':', (size_t)(aend - p));
        if(pc != NULL) {
            mario_free(u->hostname);
            u->hostname = js_strndup(p, (uint32_t)(pc - p));
            mario_free(u->port);
            u->port = js_strndup(pc + 1, (uint32_t)(aend - pc - 1));
        }
        else {
            mario_free(u->hostname);
            u->hostname = js_strndup(p, (uint32_t)(aend - p));
        }
        mario_free(u->host);
        u->host = js_strdup(u->hostname);
        if(u->port != NULL && u->port[0] != 0) {
            mstr_t* m = mstr_new(u->host);
            mstr_add(m, ':');
            mstr_append(m, u->port);
            mario_free(u->host);
            u->host = js_strdup(m->cstr);
            mstr_free(m);
        }
        if(u->protocol != NULL && u->protocol[0] != 0 && u->hostname[0] != 0) {
            mstr_t* m = mstr_new(u->protocol);
            mstr_append(m, "//");
            mstr_append(m, u->host);
            mario_free(u->origin);
            u->origin = js_strdup(m->cstr);
            mstr_free(m);
        }
        p = aend;
    }

    /* fragment first, so it never leaks into search/pathname */
    const char* h2 = strchr(p, '#');
    if(h2 != NULL) {
        mario_free(u->hash);
        u->hash = js_strdup(h2);
        /* pathname/search are the part before '#' */
        char* head = js_strndup(p, (uint32_t)(h2 - p));
        const char* q = (head != NULL) ? strchr(head, '?') : NULL;
        if(q != NULL) {
            mario_free(u->search);
            u->search = js_strdup(q);
            mario_free(u->pathname);
            u->pathname = js_strndup(head, (uint32_t)(q - head));
        }
        else {
            mario_free(u->pathname);
            u->pathname = head;
            head = NULL;
        }
        if(head != NULL) mario_free(head);
    }
    else {
        const char* q = strchr(p, '?');
        if(q != NULL) {
            mario_free(u->search);
            u->search = js_strdup(q);
            mario_free(u->pathname);
            u->pathname = js_strndup(p, (uint32_t)(q - p));
        }
        else {
            mario_free(u->pathname);
            u->pathname = js_strdup(p);
        }
    }
    if(u->pathname == NULL) u->pathname = js_strdup("");
    if(u->pathname[0] == 0 && u->host[0] != 0) {
        mario_free(u->pathname);
        u->pathname = js_strdup("/");
    }
}

/* The current document URL, from the DOM bridge's get_url hook. */
static char* web_current_url(vm_t* vm) {
    const js_dom_callbacks_t* dom = js_dom_callbacks(vm);
    void* ctx = web_ctx(vm);
    if(dom == NULL || dom->get_url == NULL) return js_strdup("");
    char* u = dom->get_url(ctx);
    if(u == NULL) return js_strdup("");
    return u;
}

/* ------------------------------------------------------------------ */
/* Global functions: parseInt / parseFloat / isNaN / isFinite         */
/* ------------------------------------------------------------------ */

static var_t* native_parseInt(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* s = mstr_new("");
    const char* str = js_arg_cstr(env, 0, s);
    int radix = (js_arg_count(env) > 1) ? (int)js_tonum(js_arg(env, 1)) : 0;

    const char* p = str;
    while(*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v') p++;
    bool neg = false;
    if(*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    if(radix == 0 || radix == 16) {
        if(p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { p += 2; radix = 16; }
    }
    if(radix == 0) radix = 10;

    double acc = 0.0;
    bool any = false;
    if(radix >= 2 && radix <= 36) {
        while(*p != 0) {
            char c = *p;
            int d;
            if(c >= '0' && c <= '9') d = c - '0';
            else if(c >= 'a' && c <= 'z') d = c - 'a' + 10;
            else if(c >= 'A' && c <= 'Z') d = c - 'A' + 10;
            else break;
            if(d >= radix) break;
            acc = acc * (double)radix + (double)d;
            any = true;
            p++;
        }
    }
    mstr_free(s);
    if(!any) return var_new_float64(vm, NAN);
    return js_num_var(vm, neg ? -acc : acc);
}

static var_t* native_parseFloat(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* s = mstr_new("");
    const char* str = js_arg_cstr(env, 0, s);
    const char* p = str;
    while(*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    /* strtod stops at the first byte that cannot be part of a number, which
     * is exactly parseFloat's "trailing junk is ignored" rule. */
    char* end = NULL;
    double d = strtod(p, &end);
    mstr_free(s);
    if(end == p) return var_new_float64(vm, NAN);
    return js_num_var(vm, d);
}

static var_t* native_isNaN(vm_t* vm, var_t* env, void* data) {
    (void)data;
    double d = js_tonum(js_arg(env, 0));
    return var_new_bool(vm, d != d);
}

static var_t* native_isFinite(vm_t* vm, var_t* env, void* data) {
    (void)data;
    double d = js_tonum(js_arg(env, 0));
    return var_new_bool(vm, d == d && d != INFINITY && d != -INFINITY);
}

/* ------------------------------------------------------------------ */
/* URI / base64 encoding                                              */
/* ------------------------------------------------------------------ */

static bool uri_unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '!' || c == '~' || c == '*' ||
           c == '\'' || c == '(' || c == ')';
}
/* Set encodeURI leaves alone but encodeURIComponent escapes. */
static bool uri_reserved(unsigned char c) {
    return c == ';' || c == '/' || c == '?' || c == ':' || c == '@' || c == '&' ||
           c == '=' || c == '+' || c == '$' || c == ',' || c == '[' || c == ']' ||
           c == '#';
}

static void uri_append_escaped(mstr_t* out, unsigned char c) {
    static const char hex[] = "0123456789ABCDEF";
    mstr_add(out, '%');
    mstr_add(out, hex[(c >> 4) & 0xF]);
    mstr_add(out, hex[c & 0xF]);
}

/* ToString arg 0 into `s` unconditionally: js_arg_cstr would return a
 * V_STRING's internal buffer and leave `s` empty, so the byte-length walk
 * below must read the coerced copy (same shape as the CLI's uri_arg_cstr). */
static const char* uri_arg_cstr(var_t* env, mstr_t* s) {
    var_t* arg = js_arg(env, 0);
    if(arg != NULL)
        var_to_str(arg, s);
    return s->cstr;
}

static var_t* uri_encode(vm_t* vm, var_t* env, bool component) {
    mstr_t* s = mstr_new("");
    const char* str = uri_arg_cstr(env, s);
    mstr_t* out = mstr_new("");
    /* Walk the stored byte length: an embedded U+0000 must encode to %00,
     * not terminate the scan (strlen semantics would drop the tail). */
    uint32_t sn = s->len, si;
    for(si = 0; si < sn; ++si) {
        unsigned char c = (unsigned char)str[si];
        if(uri_unreserved(c) || (!component && uri_reserved(c)))
            mstr_add(out, (char)c);
        else
            uri_append_escaped(out, c);
    }
    mstr_free(s);
    var_t* r = var_new_str(vm, out->cstr);
    mstr_free(out);
    return r;
}

static var_t* native_encodeURIComponent(vm_t* vm, var_t* env, void* data) { (void)data; return uri_encode(vm, env, true); }
static var_t* native_encodeURI(vm_t* vm, var_t* env, void* data)           { (void)data; return uri_encode(vm, env, false); }

static int hex_val(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static var_t* uri_decode(vm_t* vm, var_t* env, bool component) {
    mstr_t* s = mstr_new("");
    const char* str = uri_arg_cstr(env, s);
    mstr_t* out = mstr_new("");
    for(const char* p = str; *p != 0; ) {
        if(p[0] == '%' && hex_val(p[1]) >= 0 && hex_val(p[2]) >= 0) {
            unsigned char c = (unsigned char)((hex_val(p[1]) << 4) | hex_val(p[2]));
            /* decodeURI must not unescape the reserved set: %2F in a path has
             * to stay %2F or it would change the URL's meaning. */
            if(!component && uri_reserved(c)) {
                mstr_add(out, p[0]); mstr_add(out, p[1]); mstr_add(out, p[2]);
            }
            else {
                mstr_add(out, (char)c);
            }
            p += 3;
        }
        else {
            /* Unlike form decoding, decodeURIComponent preserves '+'. */
            mstr_add(out, *p);
            p += 1;
        }
    }
    mstr_free(s);
    /* NUL-safe: %00 decodes to a real U+0000 code unit; the strlen-bounded
     * var_new_str would cut the result there (mapTracker's decoder finishes
     * its byte strings through decodeURIComponent). */
    var_t* r = var_new_str_bin(vm, out->cstr, out->len);
    mstr_free(out);
    return r;
}

static var_t* native_decodeURIComponent(vm_t* vm, var_t* env, void* data) { (void)data; return uri_decode(vm, env, true); }
static var_t* native_decodeURI(vm_t* vm, var_t* env, void* data)           { (void)data; return uri_decode(vm, env, false); }

/* Legacy escape(): alphanumerics and @*_+-./ pass through, every other byte
 * becomes %XX, and code points above U+00FF become %uXXXX (which is why it
 * has to decode UTF-8 rather than work byte-wise). */
static bool escape_keep(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '@' || c == '*' || c == '_' || c == '+' || c == '-' || c == '.' || c == '/';
}

static var_t* native_escape(vm_t* vm, var_t* env, void* data) {
    (void)data;
    static const char hex[] = "0123456789ABCDEF";
    mstr_t* s = mstr_new("");
    const char* str = js_arg_cstr(env, 0, s);
    mstr_t* out = mstr_new("");
    const unsigned char* p = (const unsigned char*)str;
    while(*p != 0) {
        unsigned char c = *p;
        if(c < 0x80) {
            if(escape_keep(c)) mstr_add(out, (char)c);
            else uri_append_escaped(out, c);
            p += 1;
            continue;
        }
        /* Decode one UTF-8 sequence and emit it as %uXXXX. */
        uint32_t cp = c;
        uint32_t extra = 0;
        if((c >> 5) == 0x6)       { cp = c & 0x1F; extra = 1; }
        else if((c >> 4) == 0xE)  { cp = c & 0x0F; extra = 2; }
        else if((c >> 3) == 0x1E) { cp = c & 0x07; extra = 3; }
        p += 1;
        for(uint32_t i = 0; i < extra && *p != 0; ++i, ++p)
            cp = (cp << 6) | (uint32_t)(*p & 0x3F);
        mstr_append(out, "%u");
        mstr_add(out, hex[(cp >> 12) & 0xF]);
        mstr_add(out, hex[(cp >> 8) & 0xF]);
        mstr_add(out, hex[(cp >> 4) & 0xF]);
        mstr_add(out, hex[cp & 0xF]);
    }
    mstr_free(s);
    var_t* r = var_new_str(vm, out->cstr);
    mstr_free(out);
    return r;
}

static var_t* native_unescape(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* s = mstr_new("");
    const char* str = js_arg_cstr(env, 0, s);
    mstr_t* out = mstr_new("");
    for(const char* p = str; *p != 0; ) {
        if(p[0] == '%' && (p[1] == 'u' || p[1] == 'U') &&
           hex_val(p[2]) >= 0 && hex_val(p[3]) >= 0 && hex_val(p[4]) >= 0 && hex_val(p[5]) >= 0) {
            uint32_t cp = (uint32_t)((hex_val(p[2]) << 12) | (hex_val(p[3]) << 8) |
                                     (hex_val(p[4]) << 4) | hex_val(p[5]));
            /* Re-encode as UTF-8: the rest of the engine speaks UTF-8. */
            if(cp < 0x80) mstr_add(out, (char)cp);
            else if(cp < 0x800) {
                mstr_add(out, (char)(0xC0 | (cp >> 6)));
                mstr_add(out, (char)(0x80 | (cp & 0x3F)));
            }
            else {
                mstr_add(out, (char)(0xE0 | (cp >> 12)));
                mstr_add(out, (char)(0x80 | ((cp >> 6) & 0x3F)));
                mstr_add(out, (char)(0x80 | (cp & 0x3F)));
            }
            p += 6;
        }
        else if(p[0] == '%' && hex_val(p[1]) >= 0 && hex_val(p[2]) >= 0) {
            mstr_add(out, (char)((hex_val(p[1]) << 4) | hex_val(p[2])));
            p += 3;
        }
        else {
            mstr_add(out, *p);
            p += 1;
        }
    }
    mstr_free(s);
    var_t* r = var_new_str(vm, out->cstr);
    mstr_free(out);
    return r;
}

static const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_index(char c) {
    if(c >= 'A' && c <= 'Z') return c - 'A';
    if(c >= 'a' && c <= 'z') return c - 'a' + 26;
    if(c >= '0' && c <= '9') return c - '0' + 52;
    if(c == '+') return 62;
    if(c == '/') return 63;
    return -1;
}

/* btoa(): encode the string's code units as Latin-1 bytes then base64 (WHATWG).
 * NUL-safe + Chrome-parity: read the argument's stored byte length (not strlen,
 * which cuts at the first 0x00) and decode UTF-8 code units, so a byte-buffer
 * string (String.fromCharCode over 0..255) round-trips; a code unit > 0xFF
 * throws InvalidCharacterError exactly like Chrome. The taobao AWSC VMP builds
 * its tables with fromCharCode over byte arrays containing 0x00, so the old
 * strlen-bounded path emptied them and aborted the script. */
static var_t* native_btoa(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* av = get_func_arg(env, 0);
    mstr_t* tmp = NULL;
    const char* str; uint32_t bytes;
    if(av != NULL && av->type == V_STRING) { str = var_get_str(av); bytes = av->size; }
    else { tmp = mstr_new(""); var_to_str(av, tmp); str = tmp->cstr; bytes = tmp->len; }
    mstr_t* bin = mstr_new("");
    const char* p = str;
    const char* end = str + bytes;
    while(p < end) {
        uint32_t cp = (unsigned char)p[0];
        if(cp < 0x80) { p += 1; }
        else if((cp & 0xE0) == 0xC0 && p + 1 < end) { cp = ((cp & 0x1F) << 6) | ((unsigned char)p[1] & 0x3F); p += 2; }
        else if((cp & 0xF0) == 0xE0 && p + 2 < end) { cp = ((cp & 0x0F) << 12) | (((unsigned char)p[1] & 0x3F) << 6) | ((unsigned char)p[2] & 0x3F); p += 3; }
        else if((cp & 0xF8) == 0xF0 && p + 3 < end) { cp = ((cp & 0x07) << 18) | (((unsigned char)p[1] & 0x3F) << 12) | (((unsigned char)p[2] & 0x3F) << 6) | ((unsigned char)p[3] & 0x3F); p += 4; }
        else { p += 1; }
        if(cp > 0xFF) {
            mstr_free(bin);
            if(tmp != NULL) mstr_free(tmp);
            vm_throw_type_native(vm, "InvalidCharacterError", "The string to be encoded contains characters outside of the Latin1 range.");
            return NULL;
        }
        mstr_add(bin, (char)cp);
    }
    if(tmp != NULL) mstr_free(tmp);
    uint32_t len = bin->len;
    const char* b = bin->cstr;
    mstr_t* out = mstr_new("");
    for(uint32_t i = 0; i < len; i += 3) {
        unsigned b0 = (unsigned char)b[i];
        unsigned b1 = (i + 1 < len) ? (unsigned char)b[i+1] : 0;
        unsigned b2 = (i + 2 < len) ? (unsigned char)b[i+2] : 0;
        mstr_add(out, kB64[(b0 >> 2) & 0x3F]);
        mstr_add(out, kB64[((b0 << 4) | (b1 >> 4)) & 0x3F]);
        mstr_add(out, (i + 1 < len) ? kB64[((b1 << 2) | (b2 >> 6)) & 0x3F] : '=');
        mstr_add(out, (i + 2 < len) ? kB64[b2 & 0x3F] : '=');
    }
    mstr_free(bin);
    var_t* r = var_new_str(vm, out->cstr);
    mstr_free(out);
    return r;
}

static var_t* native_atob(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* s = mstr_new("");
    const char* str = js_arg_cstr(env, 0, s);
    mstr_t* bytes = mstr_new("");
    int acc = 0, bits = 0;
    for(const char* p = str; *p != 0; ++p) {
        if(*p == '=' || *p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') continue;
        int v = b64_index(*p);
        if(v < 0) continue;                  /* tolerate malformed input */
        acc = (acc << 6) | v;
        bits += 6;
        if(bits >= 8) {
            bits -= 8;
            mstr_add(bytes, (char)((acc >> bits) & 0xFF));
        }
    }
    /* Each decoded byte becomes one code unit: UTF-8-encode it so charCodeAt /
     * length read it back, and keep embedded 0x00 via the binary ctor (Chrome's
     * atob("AAEC/w==") is a 4-char string with charCodeAt [0,1,2,255]). */
    mstr_t* out = mstr_new("");
    for(uint32_t i = 0; i < bytes->len; i++) {
        uint32_t cp = (unsigned char)bytes->cstr[i];
        if(cp < 0x80) mstr_add(out, (char)cp);
        else { mstr_add(out, (char)(0xC0 | (cp >> 6))); mstr_add(out, (char)(0x80 | (cp & 0x3F))); }
    }
    mstr_free(s);
    mstr_free(bytes);
    var_t* r = var_new_str_bin(vm, out->cstr, out->len);
    mstr_free(out);
    return r;
}

/* queueMicrotask(fn): rides the DOM bridge's timer table flagged as a microtask,
 * so js_dom_poll_timers drains it ahead of every 0-ms macrotask (setTimeout /
 * MessageChannel) - the spec microtask-checkpoint ordering pages depend on. */
static var_t* native_queueMicrotask(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* fn = js_arg_func(env, 0);
    if(fn != NULL) {
        int id = js_dom_add_microtask(vm, fn);
        if(getenv("MARIO_TIMERDBG") != NULL)
            fprintf(stderr, "[timerdbg] qmt fn=%p -> id=%d\n", (void*)fn, id);
    }
    return NULL;
}

/* __ewebCompute(ms): spin-cut exemption lease for engine-scheduled JS compute.
 * The amap SDF task-queue drain is a microtask chain that legitimately freezes
 * the GL work sequence for seconds (glyph EDT ~28 ms each); the watchdog cut
 * it 8x3 s and the throw tore React's commitPassiveEffects (amap207). The
 * drain renews the lease every slice; if the chain dies the lease expires on
 * its own, so a wedged page is never permanently exempt. */
static uint64_t g_compute_exempt_until = 0;
static uint64_t compute_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static var_t* native_ewebCompute(vm_t* vm, var_t* env, void* data) {
    (void)data;
    double ms = js_arg_num(env, 0);
    if(ms < 0) ms = 0;
    if(ms > 5000) ms = 5000;
    g_compute_exempt_until = compute_now_ms() + (uint64_t)ms;
    return NULL;
}
bool js_web_compute_exempt(void) {
    return g_compute_exempt_until != 0 && compute_now_ms() < g_compute_exempt_until;
}

/* ------------------------------------------------------------------ */
/* setImmediate / clearImmediate                                       */
/*                                                                     */
/* react-dom 18's scheduler picks setImmediate AHEAD of MessageChannel */
/* whenever the global exists. taobao's webpack shim installs a        */
/* setImmediate polyfill whose drain path never fires in this engine   */
/* (probe: setImmediate(cb) left cb uncalled), so every async render   */
/* starves while flushSync still commits - exactly the "#ice-container */
/* stays empty forever" signature. The setimmediate/core-js shims only */
/* install when the global is MISSING, so a working native one here    */
/* pre-empts the broken polyfill. Rides the DOM timer table at 0 ms    */
/* (macrotask, behind microtasks). GC anchoring mirrors MessageChannel:*/
/* the captured fn+args pair lives in a hidden @@si_pending array on   */
/* the bridge until dispatch removes it.                               */
/* ------------------------------------------------------------------ */
#define SI_PENDING "@@si_pending"

typedef struct si_disp { var_t* pair; var_t* bridge; } si_disp_t;

static var_t* si_pending_of(vm_t* vm, var_t* bridge, bool create) {
    var_t* pend = (bridge != NULL) ? var_find_own_member_var(bridge, SI_PENDING) : NULL;
    if(pend == NULL && create && bridge != NULL) {
        node_t* n = var_add(bridge, SI_PENDING, var_new_array(vm));
        if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
        pend = var_find_own_member_var(bridge, SI_PENDING);
    }
    return pend;
}

static void si_unanchor(vm_t* vm, var_t* bridge, var_t* pair) {
    var_t* pend = si_pending_of(vm, bridge, false);
    if(pend == NULL) return;
    /* Do not delete an element in place: array storage is keyed by its numeric
     * index while var_array_add uses the element COUNT as the next key. Removing
     * [0] from [fired, pending] leaves pending at key 1 with count 1, so the next
     * setImmediate replaces key 1 and silently drops the still-pending callback.
     * Its timer later fires with a recycled non-function pair and React's root
     * retry never runs. Rebuild a compact anchor, as the timer and MessageChannel
     * roots already do, preserving every callback that has not dispatched. */
    vm->gc.gc_defer++;
    var_t* fresh = var_new_array(vm);
    uint32_t sz = var_array_size(pend);
    for(uint32_t i = 0; i < sz; ++i) {
        node_t* nd = var_array_get(pend, (int32_t)i);
        if(nd != NULL && nd->var != NULL && nd->var != pair)
            var_array_add(fresh, nd->var);
    }
    node_t* n = var_add(bridge, SI_PENDING, fresh);
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    vm->gc.gc_defer--;
}

static var_t* native_si_dispatch(vm_t* vm, var_t* env, void* data) {
    (void)env;
    si_disp_t* d = (si_disp_t*)data;
    if(d == NULL) return NULL;
    if(getenv("EWEB_TBERRDBG") != NULL)
        fprintf(stderr, "[SICHED] dispatch enter pair=%p\n", (void*)d->pair);
    var_t* pair = d->pair;
    var_t* bridge = d->bridge;
    mario_free(d);
    if(pair == NULL) return NULL;
    node_t* fn = var_array_get(pair, 0);
    node_t* an = var_array_get(pair, 1);
    var_t* f = (fn != NULL) ? fn->var : NULL;
    var_t* args = (an != NULL) ? an->var : NULL;
    if(f == NULL || !f->is_func) { si_unanchor(vm, bridge, pair); return NULL; }
    var_ref(f);
    if(args != NULL) var_ref(args);
    si_unanchor(vm, bridge, pair);   /* pair (and its refs) may die here */
    if(getenv("EWEB_TBERRDBG") != NULL)
        fprintf(stderr, "[SICHED] callback before fn=%p\n", (void*)f);
    var_t* r = call_m_func(vm, NULL, f, args);
    if(getenv("EWEB_TBERRDBG") != NULL)
        fprintf(stderr, "[SICHED] callback after fn=%p\n", (void*)f);
    if(r != NULL) var_unref(r);
    var_unref(f);
    if(args != NULL) var_unref(args);
    return NULL;
}

static var_t* native_setImmediate(vm_t* vm, var_t* env, void* data) {
    var_t* bridge = (var_t*)data;
    var_t* fn = js_arg_func(env, 0);
    if(fn == NULL) return var_new_int(vm, 0);
    var_t* in = get_func_args(env);
    var_t* rest = var_new_array(vm);
    uint32_t n = (in != NULL) ? var_array_size(in) : 0;
    for(uint32_t i = 1; i < n; ++i) {
        node_t* nd = var_array_get(in, (int32_t)i);
        if(nd != NULL && nd->var != NULL) {
            var_ref(nd->var);
            var_array_add(rest, nd->var);
        }
    }
    var_t* pair = var_new_array(vm);
    var_ref(fn);   var_array_add(pair, fn);
    var_ref(rest); var_array_add(pair, rest);
    var_t* pend = si_pending_of(vm, bridge, true);
    if(pend != NULL) {
        vm->gc.gc_defer++;
        var_array_add(pend, pair);   /* adopts the pair's only ref */
        vm->gc.gc_defer--;
    }
    si_disp_t* d = (si_disp_t*)mario_malloc(sizeof(si_disp_t));
    if(d == NULL) return var_new_int(vm, 0);
    d->pair = pair;
    d->bridge = bridge;
    var_t* tr = var_new_native_func(vm, native_si_dispatch, d);
    int id = js_dom_add_timer(vm, tr, 0, false);
    if(getenv("EWEB_TBERRDBG") != NULL)
        fprintf(stderr, "[SICHED] add id=%d fn=%p tr=%p\n", id, (void*)fn, (void*)tr);
    if(id == 0) {
        mario_free(d);
        var_unref(tr);          /* not anchored: release the trampoline */
        si_unanchor(vm, bridge, pair);
    }
    /* Success: the @@timers reanchor holds tr, @@si_pending holds pair. */
    return var_new_int(vm, id);
}

static var_t* native_clearImmediate(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* idv = get_func_arg(env, 0);
    if(idv != NULL) js_dom_clear_timer(vm, var_get_int(idv));
    return NULL;
}

/* ------------------------------------------------------------------ */
/* MessageChannel / MessagePort                                        */
/*                                                                     */
/* React's scheduler and taobao's lib-promise polyfill both flush      */
/* microtasks through a MessageChannel loop (port1.postMessage() ->    */
/* port2.onmessage); with the constructor missing the polyfill's asap  */
/* path degrades and every promise chain stalls, so the mtop bundle    */
/* never finishes init. Posts ride the DOM timer table at 0 ms like    */
/* queueMicrotask(). GC anchoring: the in-flight message lives in a    */
/* hidden @@mc_pending array on the target port, the port itself in    */
/* the bridge's @@mcports array, and the trampoline closure in the     */
/* timer table's @@timers anchor - all three rooted until dispatch.    */
/* ------------------------------------------------------------------ */
#define CLS_MSGPORT   "MessagePort"
#define CLS_MSGCHAN   "MessageChannel"
#define MC_PENDING    "@@mc_pending"
#define MC_PEER       "@@mc_peer"
#define MC_PORTS_KEY  "@@mcports"

typedef struct mc_disp { var_t* port; var_t* bridge; } mc_disp_t;

static void mc_hide(node_t* n) {
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
}

static var_t* mc_pending_of(vm_t* vm, var_t* port, bool create) {
    var_t* pend = var_find_own_member_var(port, MC_PENDING);
    if(pend == NULL && create)
        mc_hide(var_add(port, MC_PENDING, var_new_array(vm)));
    return var_find_own_member_var(port, MC_PENDING);
}

static void mc_anchor(vm_t* vm, var_t* bridge, var_t* port) {
    if(bridge == NULL) return;
    var_t* arr = var_find_own_member_var(bridge, MC_PORTS_KEY);
    if(arr == NULL) {
        mc_hide(var_add(bridge, MC_PORTS_KEY, var_new_array(vm)));
        arr = var_find_own_member_var(bridge, MC_PORTS_KEY);
    }
    if(arr == NULL) return;
    uint32_t sz = var_array_size(arr);
    uint32_t i;
    for(i = 0; i < sz; ++i) {
        node_t* nd = var_array_get(arr, (int32_t)i);
        if(nd != NULL && nd->var == port) return;
    }
    vm->gc.gc_defer++;
    var_array_add(arr, port);
    vm->gc.gc_defer--;
}

/* Rebuild the anchor array without `port` (mirrors js_reanchor_timers). */
static void mc_unanchor(vm_t* vm, var_t* bridge, var_t* port) {
    if(bridge == NULL) return;
    var_t* arr = var_find_own_member_var(bridge, MC_PORTS_KEY);
    if(arr == NULL) return;
    vm->gc.gc_defer++;
    var_t* fresh = var_new_array(vm);
    uint32_t sz = var_array_size(arr);
    uint32_t i;
    for(i = 0; i < sz; ++i) {
        node_t* nd = var_array_get(arr, (int32_t)i);
        if(nd != NULL && nd->var != NULL && nd->var != port)
            var_array_add(fresh, nd->var);
    }
    mc_hide(var_add(bridge, MC_PORTS_KEY, fresh));
    vm->gc.gc_defer--;
}

/* Timer trampoline: deliver one queued message to the port's onmessage. */
static var_t* native_mc_dispatch(vm_t* vm, var_t* env, void* data) {
    (void)env;
    mc_disp_t* d = (mc_disp_t*)data;
    if(d == NULL) return NULL;
    bool mcdbg = getenv("MARIO_MCDBG") != NULL;
    if(mcdbg)
        fprintf(stderr, "[mcdbg] dispatch port=%p\n", (void*)d->port);
    var_t* port = d->port;
    var_t* bridge = d->bridge;
    mario_free(d);
    if(port == NULL || port->status <= V_ST_GC_FREE) {
        if(mcdbg) fprintf(stderr, "[mcdbg] dispatch DROP dead-port\n");
        return NULL;
    }
    var_t* pend = mc_pending_of(vm, port, false);
    var_t* msg = NULL;
    if(pend != NULL && var_array_size(pend) > 0) {
        node_t* nd = var_array_get(pend, 0);
        msg = (nd != NULL) ? nd->var : NULL;
    }
    var_t* handler = var_find_own_member_var(port, "onmessage");
    if(mcdbg)
        fprintf(stderr, "[mcdbg] dispatch handler=%p isfunc=%d pendLeft=%u\n",
            (void*)handler, (handler != NULL && handler->is_func) ? 1 : 0,
            (unsigned)(pend != NULL ? var_array_size(pend) : 0));
    if(handler != NULL && handler->is_func) {
        var_t* ev = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(ev, "type", var_new_str(vm, "message"));
        var_add(ev, "data", (msg != NULL) ? msg : var_new(vm));
        var_add(ev, "origin", var_new_str(vm, ""));
        var_add(ev, "source", var_new_null(vm));
        var_add(ev, "ports", var_new_array(vm));
        var_t* args = var_new_array(vm);
        var_array_add(args, ev);
        var_t* r = call_m_func(vm, port, handler, args);
        if(r != NULL) var_unref(r);
        var_unref(args);
    }
    if(pend != NULL) {
        if(var_array_size(pend) > 0) var_array_del(pend, 0);
        if(var_array_size(pend) == 0) mc_unanchor(vm, bridge, port);
    }
    return NULL;
}

static var_t* native_mc_postMessage(vm_t* vm, var_t* env, void* data) {
    bool mcdbg = getenv("MARIO_MCDBG") != NULL;
    var_t* self = js_this(env);
    if(self == NULL) {
        if(mcdbg) fprintf(stderr, "[mcdbg] post DROP no-self\n");
        return NULL;
    }
    var_t* closed = var_find_own_member_var(self, "@@mc_closed");
    if(closed != NULL && var_get_int(closed) != 0) {
        if(mcdbg) fprintf(stderr, "[mcdbg] post DROP closed self=%p\n", (void*)self);
        return NULL;
    }
    var_t* peer = var_find_own_member_var(self, MC_PEER);
    if(peer == NULL || peer->status <= V_ST_GC_FREE) {
        if(mcdbg) fprintf(stderr, "[mcdbg] post DROP dead-peer self=%p peer=%p\n",
            (void*)self, (void*)peer);
        return NULL;
    }
    var_t* msg = get_func_arg(env, 0);
    var_t* pend = mc_pending_of(vm, peer, true);
    if(pend == NULL) {
        if(mcdbg) fprintf(stderr, "[mcdbg] post DROP no-pend peer=%p\n", (void*)peer);
        return NULL;
    }
    var_array_add(pend, (msg != NULL) ? msg : var_new(vm));
    mc_anchor(vm, (var_t*)data, peer);
    mc_disp_t* d = (mc_disp_t*)mario_malloc(sizeof(mc_disp_t));
    if(d == NULL) return NULL;
    d->port = peer;
    d->bridge = (var_t*)data;
    var_t* tr = var_new_native_func(vm, native_mc_dispatch, d);
    if(mcdbg) {
        var_t* h = var_find_own_member_var(peer, "onmessage");
        fprintf(stderr, "[mcdbg] post self=%p peer=%p tr=%p pend=%u handler=%d\n",
            (void*)self, (void*)peer, (void*)tr,
            (unsigned)var_array_size(pend), (h != NULL && h->is_func) ? 1 : 0);
    }
    int mc_id = js_dom_add_timer(vm, tr, 0, false);
    if(mcdbg)
        fprintf(stderr, "[mcdbg] add_timer -> %d\n", mc_id);
    if(mc_id == 0) {
        mario_free(d);   /* table full: no dispatch, drop the capture */
        var_unref(tr);   /* not anchored: release the trampoline ourselves */
    }
    /* On success js_add_timer's @@timers reanchor holds the ONLY reference to
     * tr (var_new_* starts at refs==0). Unrefing here would drop it to zero and
     * free the trampoline before it fires, so the due slot's cb reads as
     * recycled non-func heap and poll_timers silently skips it - which is
     * exactly how React 18's MessageChannel scheduler never ran. */
    return NULL;
}

static var_t* native_mc_close(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    mc_hide(var_add(self, "@@mc_closed", var_new_int(vm, 1)));
    return NULL;
}

static var_t* native_mc_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return NULL;
}

/* addEventListener("message", f): the single-slot onmessage covers the
 * scheduler/polyfill usage; a second listener on the same port is rare. */
static var_t* native_mc_addEventListener(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* type = get_func_arg(env, 0);
    var_t* fn = js_arg_func(env, 1);
    if(type == NULL || fn == NULL) return NULL;
    const char* t = var_get_str(type);
    if(t != NULL && strcmp(t, "message") == 0) {
        var_t* cur = var_find_own_member_var(self, "onmessage");
        if(cur == NULL || cur->type == V_NULL)
            var_add(self, "onmessage", fn);
    }
    return NULL;
}

static var_t* mc_new_port(vm_t* vm) {
    var_t* p = new_obj(vm, CLS_MSGPORT, 0);
    if(p == NULL) return NULL;
    var_add(p, "onmessage", var_new_null(vm));
    mc_hide(var_add(p, MC_PENDING, var_new_array(vm)));
    return p;
}

static var_t* native_mc_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* p1 = mc_new_port(vm);
    var_t* p2 = mc_new_port(vm);
    if(p1 == NULL || p2 == NULL) return NULL;
    mc_hide(var_add(p1, MC_PEER, p2));
    mc_hide(var_add(p2, MC_PEER, p1));
    var_add(self, "port1", p1);
    var_add(self, "port2", p2);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* console extras                                                     */
/*                                                                    */
/* The engine's Console only has write()/log(); every other level pages */
/* use is added here on the Console prototype so both the global        */
/* `console` and any `new Console()` see them.                          */
/* ------------------------------------------------------------------ */

static mstr_t* console_args_to_str(var_t* env) {
    mstr_t* ret = mstr_new("");
    var_t* args = get_func_args(env);
    if(args == NULL || !args->is_array) return ret;
    uint32_t n = var_array_size(args);
    mstr_t* one = mstr_new("");
    for(uint32_t i = 0; i < n; ++i) {
        node_t* nd = var_array_get(args, (int32_t)i);
        if(nd == NULL) continue;
        var_to_str(nd->var, one);
        if(i > 0) mstr_add(ret, ' ');
        mstr_append(ret, one->cstr);
        mstr_reset(one);
    }
    mstr_free(one);
    return ret;
}

static void console_emit(const char* prefix, var_t* env) {
    mstr_t* msg = console_args_to_str(env);
    mstr_t* line = mstr_new("");
    mstr_append(line, prefix);
    mstr_append(line, msg->cstr);
    mstr_add(line, '\n');
    if(_platform_out != NULL) _platform_out(line->cstr);
    mstr_free(line);
    mstr_free(msg);
}

static var_t* native_console_log(vm_t* vm, var_t* env, void* data) { (void)vm; (void)data; console_emit("", env); return NULL; }

/* ------------------------------------------------------------------ */
/* Native glyph SDF kernel                                             */
/*                                                                     */
/* TinySDF.Ce measured 22.9 ms per 32x32 glyph in this engine: canvas  */
/* fillText+getImageData 0.08 ms, the 1024-px seeding loop 2.6 ms, the */
/* two edt() passes plus the pack loop 20.2 ms. Over a boot that is    */
/* 13.65 s of the 24.5 s the SDF task queue spends, and it is pure     */
/* double arithmetic over a w*h grid, so it ports 1:1. The modpatch in */
/* EWebJs.cc swaps both JS loops for one call here and leaves the      */
/* canvas read and the `info` construction in JS.                       */
/*                                                                     */
/* Bit-exactness against the JS path was proven in-page before this    */
/* kernel was made unconditional: the first 40 glyphs of a real boot   */
/* were computed both ways and diffed (bitmap bytes + bbox) with 0     */
/* mismatch and 0 native NULL, reproduced across two independent runs. */
/* The arithmetic below must therefore stay in the bundle's exact      */
/* operation order.                                                    */
/* fp contraction is disabled: an FMA fused into `t[a]+a*a-(t[r]+r*r)`  */
/* would move the last bit of every parabola intersection and shift    */
/* the whole distance transform.                                       */
/* ------------------------------------------------------------------ */
#pragma STDC FP_CONTRACT OFF

#define SDF_INF   1e20          /* the bundle's INF */
#define SDF_MAXDIM 4096

/* Raw bytes of a TypedArray view, borrowed for the call (same shape as
 * web_bytes, minus the copy: this kernel writes through the pointers). */
static uint8_t* sdf_ta_raw(var_t* v, uint32_t* len) {
    *len = 0;
    if(v == NULL || !var_is_typedarray(v)) return NULL;
    var_t* buf = var_find_own_member_var(v, "buffer");
    if(buf == NULL || buf->value == NULL) return NULL;
    int64_t off = var_get_int64(var_find_own_member_var(v, "byteOffset"));
    int64_t bl  = var_get_int64(var_find_own_member_var(v, "byteLength"));
    if(off < 0 || bl < 0 || (uint64_t)off + (uint64_t)bl > (uint64_t)buf->size) return NULL;
    *len = (uint32_t)bl;
    return (uint8_t*)buf->value + off;
}

/* 1D squared distance transform, Felzenszwalb & Huttenlocher - the same
 * shape as the bundle's edt1d(t,e,r,n,i): grid t, output e, parabola
 * vertices r, intersection boundaries n, length i. */
static void sdf_edt1d(const double* t, double* e, int* r, double* n, int i) {
    n[0] = -SDF_INF;
    n[1] = SDF_INF;
    r[0] = 0;
    int o = 0;
    for(int a = 1; a < i; a++) {
        double s;
        for(;;) {
            double ta = t[a] + (double)(a * a);
            double tr = t[r[o]] + (double)(r[o] * r[o]);
            s = (ta - tr) / (2.0 * (double)a - 2.0 * (double)r[o]);
            /* n[0] is -INF, so the bundle's unguarded `o--` stops at 0; keep
             * the explicit guard rather than rely on that for the first slot. */
            if(s <= n[o] && o > 0) { o--; continue; }
            break;
        }
        r[++o] = a;
        n[o] = s;
        n[o + 1] = SDF_INF;
    }
    o = 0;
    for(int a = 0; a < i; a++) {
        while(n[o + 1] < (double)a) o++;
        e[a] = (double)((a - r[o]) * (a - r[o])) + t[r[o]];
    }
}

/* 2D transform of a w*h grid in place: columns first (length h), then rows
 * (length w) with the final sqrt - exactly the bundle's edt(t,e,r). */
static bool sdf_edt(double* t, int w, int h) {
    int m = (w > h) ? w : h;
    double* f = (double*)mario_malloc(sizeof(double) * (size_t)(m + 2));
    double* d = (double*)mario_malloc(sizeof(double) * (size_t)(m + 2));
    double* z = (double*)mario_malloc(sizeof(double) * (size_t)(m + 3));
    int*    v = (int*)mario_malloc(sizeof(int) * (size_t)(m + 3));
    if(f == NULL || d == NULL || z == NULL || v == NULL) {
        if(f != NULL) mario_free(f);
        if(d != NULL) mario_free(d);
        if(z != NULL) mario_free(z);
        if(v != NULL) mario_free(v);
        return false;
    }
    for(int n = 0; n < w; n++) {
        for(int i = 0; i < h; i++) f[i] = t[i * w + n];
        sdf_edt1d(f, d, v, z, h);
        for(int i = 0; i < h; i++) t[i * w + n] = d[i];
    }
    for(int i = 0; i < h; i++) {
        for(int n = 0; n < w; n++) f[n] = t[i * w + n];
        sdf_edt1d(f, d, v, z, w);
        for(int n = 0; n < w; n++) t[i * w + n] = sqrt(d[n]);
    }
    mario_free(f); mario_free(d); mario_free(z); mario_free(v);
    return true;
}

/* Math.round: floor(x + 0.5), not C round() (which rounds half away from
 * zero and so differs on the negative half-integers this pack can produce
 * before the clamp). */
static double sdf_jsround(double x) { return floor(x + 0.5); }

/* __ewebSDF(w, h, rgba, TU, AU, radius, mu, out) -> [minRow, minCol, maxRow,
 * maxCol]. rgba is the ImageData bytes (alpha at 4*i+3), TU/AU are the
 * w*h Float64Array scratch grids the bundle keeps on the instance, out is the
 * w*h Uint8ClampedArray bitmap. Returns NULL (undefined) on a shape the
 * kernel refuses, so the JS path can fall back. */
static var_t* native_ewebSDF(vm_t* vm, var_t* env, void* data) {
    (void)data;
    int w = (int)js_arg_num(env, 0);
    int h = (int)js_arg_num(env, 1);
    var_t* rgba = js_arg(env, 2);
    var_t* tu   = js_arg(env, 3);
    var_t* au   = js_arg(env, 4);
    double radius = js_arg_num(env, 5);
    double mu     = js_arg_num(env, 6);
    var_t* out  = js_arg(env, 7);
    if(w <= 0 || h <= 0 || w > SDF_MAXDIM || h > SDF_MAXDIM || radius == 0.0)
        return NULL;
    int n = w * h;
    uint32_t rl = 0, tl = 0, al = 0, ol = 0;
    uint8_t* rp = sdf_ta_raw(rgba, &rl);
    double*  tp = (double*)(void*)sdf_ta_raw(tu, &tl);
    double*  ap = (double*)(void*)sdf_ta_raw(au, &al);
    uint8_t* op = sdf_ta_raw(out, &ol);
    if(rp == NULL || tp == NULL || ap == NULL || op == NULL)
        return NULL;
    if(rl < (uint32_t)n * 4u || tl < (uint32_t)n * 8u ||
       al < (uint32_t)n * 8u || ol < (uint32_t)n)
        return NULL;

    /* Seed: alpha/255 -> inside/outside squared distances, plus the glyph
     * bbox the caller turns into `info`. */
    double minRow = SDF_INF, minCol = SDF_INF, maxRow = 0, maxCol = 0;
    for(int i = 0; i < n; i++) {
        int row = i / w;
        int col = i - row * w;
        double g = (double)rp[4 * i + 3] / 255.0;
        if(g > 0) {
            if((double)row < minRow) minRow = (double)row;
            if((double)col < minCol) minCol = (double)col;
            if((double)row > maxRow) maxRow = (double)row;
            if((double)col > maxCol) maxCol = (double)col;
        }
        double in, outd;
        if(g == 1.0)      { in = 0.0;     outd = SDF_INF; }
        else if(g == 0.0) { in = SDF_INF; outd = 0.0;     }
        else {
            double x = 0.5 - g; if(x < 0.0) x = 0.0;
            double y = g - 0.5; if(y < 0.0) y = 0.0;
            in   = x * x;
            outd = y * y;
        }
        tp[i] = in;
        ap[i] = outd;
    }
    if(!sdf_edt(tp, w, h) || !sdf_edt(ap, w, h)) return NULL;
    for(int i = 0; i < n; i++) {
        double p = tp[i] - ap[i];
        double q = 255.0 - 255.0 * (p / radius + mu);
        q = sdf_jsround(q);
        if(q > 255.0) q = 255.0;
        if(q < 0.0) q = 0.0;
        op[i] = (uint8_t)q;
    }
    var_t* box = var_new_array(vm);
    if(box == NULL) return NULL;
    var_array_add(box, var_new_float64(vm, minRow));
    var_array_add(box, var_new_float64(vm, minCol));
    var_array_add(box, var_new_float64(vm, maxRow));
    var_array_add(box, var_new_float64(vm, maxCol));
    return box;
}
#pragma STDC FP_CONTRACT ON

/* __ewebInflate(src) -> Uint8Array, or null when the kernel refuses the shape.
 * UnzipAndDecodeTiles inflates EVERY nebula tile packet through pako.Nni (JS
 * inflate); MARIO_BLDGPH keys that whole call at ~2.2 s of the ~10 s pre-picture
 * decode. Native zlib does the same RFC1950/1951 work at C speed. windowBits
 * 15+32 accepts zlib and gzip wrappers (pako's default wrapper is zlib); a
 * stream pako would reject fails here too and yields null so JS falls back.
 * Byte-identity against pako is proven in the real page by the MARIO_INFGATE
 * diff (__ewebEq) before this becomes the default path. */
static var_t* native_ewebInflate(vm_t* vm, var_t* env, void* data) {
    (void)data;
    uint32_t sl = 0;
    uint8_t* sp = sdf_ta_raw(js_arg(env, 0), &sl);
    if(sp == NULL || sl == 0 || sl > 16u * 1024u * 1024u) return NULL;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if(inflateInit2(&zs, 15 + 32) != Z_OK) return NULL;
    uint32_t cap = sl * 4 + 4096;
    uint8_t* out = (uint8_t*)mario_malloc(cap);
    if(out == NULL) { inflateEnd(&zs); return NULL; }
    zs.next_in = sp; zs.avail_in = sl;
    zs.next_out = out; zs.avail_out = cap;
    int ok = 0;
    for(;;) {
        int rc = inflate(&zs, Z_NO_FLUSH);
        if(rc == Z_STREAM_END) { ok = 1; break; }
        if(rc != Z_OK && rc != Z_BUF_ERROR) break;
        if(zs.avail_out != 0) break;   /* wants more input but input is exhausted */
        if(cap >= 64u * 1024u * 1024u) break;
        uint32_t oc = cap;
        cap = cap + (cap >> 1) + 4096;   /* geometric: mario_realloc copies fully */
        uint8_t* no = (uint8_t*)mario_realloc(out, oc, cap);
        if(no == NULL) { cap = oc; break; }
        out = no;
        zs.next_out = out + oc;
        zs.avail_out = cap - oc;
    }
    uint32_t n = (uint32_t)zs.total_out;
    inflateEnd(&zs);
    if(!ok) { mario_free(out); return NULL; }
    var_t* r = native_TypedArray_from_bytes(vm, TA_UINT8, out, (int64_t)n);
    mario_free(out);
    return r;
}

/* __ewebEq(a, b) -> 1 when both TypedArray views hold identical bytes, else 0.
 * memcmp-speed diff gate for native kernels: a per-element JS compare loop over
 * megabyte tile payloads would itself cost seconds and perturb the reading. */
static var_t* native_ewebEq(vm_t* vm, var_t* env, void* data) {
    (void)data;
    uint32_t al = 0, bl = 0;
    uint8_t* ap = sdf_ta_raw(js_arg(env, 0), &al);
    uint8_t* bp = sdf_ta_raw(js_arg(env, 1), &bl);
    int eq = (ap != NULL && bp != NULL && al == bl && (al == 0 || memcmp(ap, bp, al) == 0));
    return var_new_int(vm, eq);
}

/* __ewebEqOff(a, aoff, b, boff, n) -> 1 when n BYTES at aoff/boff match.
 * The LB gate diffs APPENDED index regions whose absolute values differ by
 * the bucket's vertex base (native indices are L0-relative, the fresh
 * reference bucket's are 0-relative); a JS normalize loop over megabyte
 * index buffers would itself cost seconds and perturb the reading. */
static var_t* native_ewebEqOff(vm_t* vm, var_t* env, void* data) {
    (void)data;
    uint32_t al = 0, bl = 0;
    uint8_t* ap = sdf_ta_raw(js_arg(env, 0), &al);
    uint8_t* bp = sdf_ta_raw(js_arg(env, 2), &bl);
    int64_t ao = js_arg_num(env, 1), bo = js_arg_num(env, 3), n = js_arg_num(env, 4);
    int eq = (ap != NULL && bp != NULL && ao >= 0 && bo >= 0 && n >= 0 &&
              (uint64_t)ao + (uint64_t)n <= al && (uint64_t)bo + (uint64_t)n <= bl &&
              (n == 0 || memcmp(ap + ao, bp + bo, (size_t)n) == 0));
    return var_new_int(vm, eq);
}

/* __ewebDiffOff(a,ao,b,bo,n) -> -(i+2) of the first differing BYTE, 1 when
 * equal, 0 on bad args. fbgate6 f2 forensics: where do the Mb bytes flip? */
static var_t* native_ewebDiffOff(vm_t* vm, var_t* env, void* data) {
    (void)data;
    uint32_t al = 0, bl = 0;
    uint8_t* ap = sdf_ta_raw(js_arg(env, 0), &al);
    uint8_t* bp = sdf_ta_raw(js_arg(env, 2), &bl);
    int64_t ao = js_arg_num(env, 1), bo = js_arg_num(env, 3), n = js_arg_num(env, 4);
    if(ap == NULL || bp == NULL || ao < 0 || bo < 0 || n < 0 ||
       (uint64_t)ao + (uint64_t)n > al || (uint64_t)bo + (uint64_t)n > bl)
        return var_new_int(vm, 0);
    for(int64_t i = 0; i < n; i++)
        if(ap[ao + i] != bp[bo + i]) return var_new_int(vm, (int)(-(i + 2)));
    return var_new_int(vm, 1);
}

/* __ewebEqIdx(a, aoff, b, boff, n, delta) -> 1 when n uint32 ELEMENTS satisfy
 * a[aoff+i] == b[boff+i] + delta; otherwise -(i+2) of the first offending
 * element (0 is reserved for bad args). Index buffers hold absolute vertex
 * indices: the native bucket appends at base L0 while the fresh reference
 * bucket starts at 0, so the same triangles differ by exactly L0 per element. */
static var_t* native_ewebEqIdx(vm_t* vm, var_t* env, void* data) {
    (void)data;
    uint32_t al = 0, bl = 0;
    uint32_t* ap = (uint32_t*)(void*)sdf_ta_raw(js_arg(env, 0), &al);
    uint32_t* bp = (uint32_t*)(void*)sdf_ta_raw(js_arg(env, 2), &bl);
    int64_t ao = js_arg_num(env, 1), bo = js_arg_num(env, 3);
    int64_t n = js_arg_num(env, 4), delta = js_arg_num(env, 5);
    if(ap == NULL || bp == NULL || ao < 0 || bo < 0 || n < 0 ||
       (uint64_t)(ao + n) * 4u > al || (uint64_t)(bo + n) * 4u > bl)
        return var_new_int(vm, 0);
    for(int64_t i = 0; i < n; i++)
        if((int64_t)ap[ao + i] != (int64_t)bp[bo + i] + delta)
            return var_new_int(vm, (int)(-(i + 2)));
    return var_new_int(vm, 1);
}

/* ------------------------------------------------------------------ */
/* __ewebLB: PolylineBucket.hb polyline tessellation (mapbox line      */
/* bucket). MARIO_LBSPLIT measured hb at 3709 ms of LB's 3987 ms       */
/* (16499 calls) - 93% of the largest single decode item. The whole    */
/* hb/IM/SM/CM/DI chain runs here on double scratch (the bundle's      */
/* ARRAY_TYPE is Float64Array); every helper keeps the bundle's exact  */
/* operation order so the Float32 vertex bytes match bit-for-bit.      */
/* fp contraction stays OFF: an FMA in normalize/angle/rotate would    */
/* move the last bit and flip a join branch.                           */
/* ------------------------------------------------------------------ */
#pragma STDC FP_CONTRACT OFF

#define LB_COS_HALF_SHARP (cos(M_PI / 180.0 * 75.0))
#define LB_MIN_ROUND      (M_PI / 9.0)

/* vec2 helpers, literal transcriptions of the bundle's gl-matrix subset
 * (copy$1/add/sub$1/scale$2/negate/normalize/dot/dist$1/angle/rotate and
 * the two perp transformMat2 products - the 0*x terms are kept because
 * they fix the sign of zero in the result). */
static void lb_copy(double* t, const double* e) { t[0] = e[0]; t[1] = e[1]; }
static void lb_add(double* t, const double* e, const double* r) { t[0] = e[0] + r[0]; t[1] = e[1] + r[1]; }
static void lb_sub(double* t, const double* e, const double* r) { t[0] = e[0] - r[0]; t[1] = e[1] - r[1]; }
static void lb_scale(double* t, const double* e, double r) { t[0] = e[0] * r; t[1] = e[1] * r; }
static void lb_neg(double* t, const double* e) { t[0] = -e[0]; t[1] = -e[1]; }
static void lb_norm(double* t, const double* e) {
    double r = e[0], n = e[1];
    r = r * r + n * n;
    if(0.0 < r) r = 1.0 / sqrt(r);
    t[0] = e[0] * r; t[1] = e[1] * r;
}
static double lb_dot(const double* t, const double* e) { return t[0] * e[0] + t[1] * e[1]; }
/* distance(): Math.hypot(dx,dy) - mario's hypot is sqrt(sum of squares). */
static double lb_dist(const double* t, const double* e) {
    double r = e[0] - t[0], n = e[1] - t[1];
    return sqrt(r * r + n * n);
}
/* perpCounterClockwise: transformMat2 with (0,1,-1,0); clockwise (0,-1,1,0). */
static void lb_perp_ccw(double* t, const double* e) {
    double n = e[0], i = e[1];
    t[0] = 0.0 * n + -1.0 * i;
    t[1] = 1.0 * n + 0.0 * i;
}
static void lb_perp_cw(double* t, const double* e) {
    double n = e[0], i = e[1];
    t[0] = 0.0 * n + 1.0 * i;
    t[1] = -1.0 * n + 0.0 * i;
}
/* angle(): the zero-length factor is the length itself (0), not 1. */
static double lb_angle(const double* t, const double* e) {
    double r = t[0], tt = t[1], n = e[0], ee = e[1];
    double i = r * r + tt * tt, a = n * n + ee * ee;
    r = (r * n + tt * ee) * (0.0 < i ? 1.0 / sqrt(i) : i) * (0.0 < a ? 1.0 / sqrt(a) : a);
    if(1.0 < r) return 0.0;
    if(r < -1.0) return M_PI;
    return acos(r);
}
static void lb_rotate(double* t, const double* e, double ang) {
    double i = e[0], ee = e[1];
    double a = sin(ang), n = cos(ang);
    t[0] = i * n - ee * a;
    t[1] = i * a + ee * n;
}
/* l.OM / l.xM */
static void lb_OM(double* t, const double* e, const double* r) {
    lb_sub(t, e, r); lb_norm(t, t); lb_perp_ccw(t, t);
}
static void lb_xM(double* t, const double* e, const double* r) {
    lb_add(t, e, r);
    if(!(t[0] == 0.0 && t[1] == 0.0)) lb_norm(t, t);
}

/* Emission state: scratch vertices (7 doubles each, the Mb layout) and
 * triangle indices, plus the bucket's running length/e1/e2/e3. Capacity is
 * checked once up front; a refusal returns NULL and JS runs the original. */
typedef struct {
    double*  v;
    uint32_t* ix;
    uint32_t nv, ni, vcap, icap;
    int64_t L0, M0;         /* _b.length / Qx.length at entry */
    int e1, e2, e3;
    int ok;
} lb_emit_t;

static void lb_vert(lb_emit_t* em, const double* pos, const double* nrm, double d, const double* ext) {
    if(em->nv >= em->vcap) { em->ok = 0; return; }
    double* p = em->v + (size_t)em->nv * 7;
    p[0] = pos[0]; p[1] = pos[1]; p[2] = nrm[0]; p[3] = nrm[1];
    p[4] = d; p[5] = ext[0]; p[6] = ext[1];
    em->nv++;
}
static void lb_tri(lb_emit_t* em, int a, int b, int c) {
    if(em->ni + 3 > em->icap) { em->ok = 0; return; }
    em->ix[em->ni] = (uint32_t)a; em->ix[em->ni + 1] = (uint32_t)b; em->ix[em->ni + 2] = (uint32_t)c;
    em->ni += 3;
}
/* the two-triangle block shared by IM's non-start bevel/round/miter arms */
static void lb_two_tris(lb_emit_t* em) {
    int64_t len = em->L0 + em->nv;
    em->e3 = (int)(len - 2); em->e2 = em->e3 - 1; em->e1 = em->e2 - 1;
    lb_tri(em, em->e1, em->e2, em->e3);
    em->e1 = em->e2; em->e2 = em->e3; em->e3 = em->e3 + 1;
    lb_tri(em, em->e1, em->e2, em->e3);
}
/* SM: two vertices (left/right extruded normals). */
static void lb_SM(lb_emit_t* em, const double* pos, const double* nrm, double d,
                  double f, double c, const double* dir) {
    double left[2], right[2], off[2];
    lb_copy(left, nrm);
    lb_copy(right, nrm);
    lb_scale(right, nrm, -1.0);
    off[0] = 0.0; off[1] = 0.0;
    if(f != 0.0) {
        double o2[2];
        lb_perp_ccw(o2, left);
        lb_scale(off, o2, f);
        lb_add(left, off, left);
    }
    off[0] = 0.0; off[1] = 0.0;
    if(c != 0.0) {
        double o2[2];
        lb_perp_cw(o2, right);
        lb_scale(off, o2, c);
        lb_add(right, off, right);
    }
    lb_vert(em, pos, left, d, dir);
    lb_vert(em, pos, right, d, dir);
}
/* CM: center vertex + two (possibly negated) normal vertices, one triangle. */
static void lb_CM(lb_emit_t* em, const double* pos, const double* cn, const double* nn, double d) {
    double zero[2] = {0.0, 0.0}, c[2], n[2];
    lb_copy(c, cn); lb_copy(n, nn);
    double cr = c[0] * n[1] - c[1] * n[0];
    lb_vert(em, pos, zero, d, zero);
    if(0.0 < cr) { lb_neg(c, c); lb_neg(n, n); }
    lb_vert(em, pos, c, d, zero);
    lb_vert(em, pos, n, d, zero);
    int64_t len = em->L0 + em->nv;
    em->e3 = (int)(len - 1); em->e2 = em->e3 - 1; em->e1 = em->e2 - 1;
    lb_tri(em, em->e1, em->e2, em->e3);
}
/* DI: round-join fan - center vertex, then the rotated-normal arc. */
static void lb_DI(lb_emit_t* em, const double* pos, const double* cn, const double* nn, double d) {
    double c[2], n[2], zero[2] = {0.0, 0.0};
    lb_copy(c, cn); lb_copy(n, nn);
    double ang = lb_angle(c, n);
    double cr = c[0] * n[1] - c[1] * n[0];
    int ccw = (0.0 < cr);
    int cap = (int)(ang / LB_MIN_ROUND) + 4;
    if(cap < 4) cap = 4;
    double* arc = (double*)mario_malloc(sizeof(double) * 2 * (size_t)cap);
    if(arc == NULL) { em->ok = 0; return; }
    int no = 0;
    lb_copy(arc, c); no++;
    for(double s = LB_MIN_ROUND; s < ang; s += LB_MIN_ROUND) {
        if(no >= cap) { em->ok = 0; break; }
        lb_rotate(arc + 2 * no, c, ccw ? s : -s);
        no++;
    }
    if(em->ok) { lb_copy(arc + 2 * no, n); no++; }
    if(em->ok && ccw)
        for(int i = 0; i < no; i++) lb_neg(arc + 2 * i, arc + 2 * i);
    if(em->ok) {
        lb_vert(em, pos, zero, d, zero);
        int64_t f = em->L0 + em->nv - 1;
        lb_vert(em, pos, arc, d, zero);
        em->e3 = (int)(em->L0 + em->nv - 1); em->e2 = em->e3 - 1;
        for(int k = 1; k < no; k++) {
            lb_vert(em, pos, arc + 2 * k, d, zero);
            em->e3 = (int)(em->L0 + em->nv - 1); em->e2 = em->e3 - 1;
            lb_tri(em, (int)f, em->e2, em->e3);
        }
    }
    mario_free(arc);
}
/* IM: join/cap dispatcher - the bundle's exact branch structure. */
static void lb_IM(lb_emit_t* em, const double* pos, const double* cn, const double* nn,
                  double d, const double* dir, int start, double o, const char* join) {
    double jn[2] = {0.0, 0.0};
    lb_xM(jn, cn, nn);
    double u = lb_dot(jn, cn);
    if(u == 0.0) { em->ok = 0; return; }   /* 1/u would be Infinity: refuse */
    lb_scale(jn, jn, 1.0 / u);
    double f = 0.0, c = 0.0;
    if(o != 0.0) { f = o; c = o; }
    int bev = (strcmp(join, "bevel") == 0) ||
              (strcmp(join, "miter") == 0 && u < LB_COS_HALF_SHARP);
    if(bev) {
        if(start) lb_SM(em, pos, nn, d, f, c, dir);
        else {
            lb_SM(em, pos, cn, d, f, c, dir);
            lb_two_tris(em);
            lb_CM(em, pos, cn, nn, d);
        }
    } else if(strcmp(join, "round") == 0) {
        if(start) lb_SM(em, pos, nn, d, f, c, dir);
        else {
            lb_SM(em, pos, cn, d, f, c, dir);
            lb_two_tris(em);
            lb_DI(em, pos, cn, nn, d);
        }
    } else {
        lb_SM(em, pos, jn, d, f, c, dir);
        if(!start) lb_two_tris(em);
    }
}

/* __ewebLB(bucket, path, x, cap, join) -> {Iw, distance}, or NULL when the
 * kernel refuses (non-array/non-finite path, missing buffers, capacity too
 * small) so the wrapper falls back to the original JS hb. The wrapper owns
 * the hb prologue (distance$1 reset, opts defaults, "auto"->"miter" mutation,
 * lineJoin/lineCap module globals); the kernel starts at the vertex loop. */
static var_t* native_ewebLB(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* bucket = js_arg(env, 0);
    var_t* path   = js_arg(env, 1);
    double x      = js_arg_num(env, 2);
    var_t* capv   = js_arg(env, 3);
    var_t* joinv  = js_arg(env, 4);
    const int kdbg = getenv("MARIO_LBKDBG") != NULL;
    if(bucket == NULL || path == NULL || !path->is_array) { if(kdbg) fprintf(stderr, "[lbk] SHAPE\n"); return NULL; }
    uint32_t a = var_array_size(path);
    if(a < 4 || (a & 1) != 0) { if(kdbg) fprintf(stderr, "[lbk] LEN a=%u\n", a); return NULL; }
    const char* cap  = (capv != NULL && capv->type == V_STRING) ? var_get_str(capv) : "butt";
    const char* join = (joinv != NULL && joinv->type == V_STRING) ? var_get_str(joinv) : "miter";
    var_t* b = var_find_own_member_var(bucket, "_b");
    var_t* q = var_find_own_member_var(bucket, "Qx");
    if(b == NULL || q == NULL) { if(kdbg) fprintf(stderr, "[lbk] BQ b=%d q=%d\n", b != NULL, q != NULL); return NULL; }
    int64_t L  = var_get_int64(var_find_own_member_var(b, "length"));
    int64_t yM = var_get_int64(var_find_own_member_var(b, "yM"));
    int64_t M  = var_get_int64(var_find_own_member_var(q, "length"));
    int64_t yq = var_get_int64(var_find_own_member_var(q, "yM"));
    uint32_t ml = 0, ul = 0;
    float*    mb = (float*)(void*)sdf_ta_raw(var_find_own_member_var(b, "Mb"), &ml);
    uint32_t* ui = (uint32_t*)(void*)sdf_ta_raw(var_find_own_member_var(q, "UI"), &ul);
    if(mb == NULL || ui == NULL || L < 0 || M < 0) { if(kdbg) fprintf(stderr, "[lbk] BUF mb=%d ui=%d L=%lld M=%lld\n", mb != NULL, ui != NULL, (long long)L, (long long)M); return NULL; }
    if((uint64_t)L * 28u > ml || (uint64_t)M * 12u > ul) { if(kdbg) fprintf(stderr, "[lbk] VIEW L=%lld ml=%u M=%lld ul=%u\n", (long long)L, ml, (long long)M, ul); return NULL; }
    uint32_t np = a / 2;
    /* worst-case emission bound: per point two IM arms (2+3+fan vertices);
     * the fan is bounded by PI/minRoundAngle+2. Refuse instead of growing. */
    uint64_t vneed = (uint64_t)np * 80u + 8u;
    uint64_t ineed = vneed * 3u;
    if((uint64_t)L + vneed > (uint64_t)yM || (uint64_t)M + ineed > (uint64_t)yq) {
        if(getenv("MARIO_LBKDBG") != NULL)
            fprintf(stderr, "[lbk] CAP L=%lld vneed=%llu yM=%lld M=%lld ineed=%llu yq=%lld\n",
                (long long)L, (unsigned long long)vneed, (long long)yM,
                (long long)M, (unsigned long long)ineed, (long long)yq);
        return NULL;
    }
    if(vneed > 4u * 1024u * 1024u) return NULL;
    double* pts = (double*)mario_malloc(sizeof(double) * a);
    double* vs  = (double*)mario_malloc(sizeof(double) * 7u * (size_t)vneed);
    uint32_t* is = (uint32_t*)mario_malloc(sizeof(uint32_t) * (size_t)ineed);
    if(pts == NULL || vs == NULL || is == NULL) {
        if(pts != NULL) mario_free(pts);
        if(vs != NULL) mario_free(vs);
        if(is != NULL) mario_free(is);
        return NULL;
    }
    for(uint32_t i = 0; i < a; i++) {
        var_t* el = var_array_get_var(path, (int32_t)i);
        if(el == NULL || !var_is_number(el)) { if(kdbg) fprintf(stderr, "[lbk] EL i=%u\n", i); mario_free(pts); mario_free(vs); mario_free(is); return NULL; }
        double v = var_get_float64(el);
        if(!isfinite(v)) { if(kdbg) fprintf(stderr, "[lbk] NAN i=%u\n", i); mario_free(pts); mario_free(vs); mario_free(is); return NULL; }
        pts[i] = v;
    }
    lb_emit_t em;
    em.v = vs; em.ix = is;
    em.nv = 0; em.ni = 0;
    em.vcap = (uint32_t)vneed; em.icap = (uint32_t)ineed;
    em.L0 = L; em.M0 = M;
    em.e1 = var_get_int(var_find_own_member_var(bucket, "e1"));
    em.e2 = var_get_int(var_find_own_member_var(bucket, "e2"));
    em.e3 = var_get_int(var_find_own_member_var(bucket, "e3"));
    em.ok = 1;
    double cur[2], nxt[2], prev[2], cn[2], nn[2], nd[2], cd[2], neg[2];
    double dist = 0.0;
    int sq = (strcmp(cap, "square") == 0), rd = (strcmp(cap, "round") == 0);
    for(uint32_t i = 0; i < a && em.ok; i += 2) {
        if(i == 0) {
            cur[0] = pts[i]; cur[1] = pts[i + 1];
            nxt[0] = pts[i + 2]; nxt[1] = pts[i + 3];
            lb_OM(nn, nxt, cur);
            lb_copy(cn, nn);
            lb_sub(nd, nxt, cur); lb_norm(nd, nd);
            if(sq) lb_IM(&em, cur, cn, nn, dist, nd, 1, x, "bevel");
            else {
                if(rd) {
                    lb_copy(neg, cn); lb_neg(neg, cn);
                    lb_DI(&em, cur, neg, cn, dist);
                }
                lb_IM(&em, cur, cn, nn, dist, nd, 1, 0.0, "bevel");
            }
            lb_copy(cd, nd);
            lb_copy(prev, cur);
        } else if(i == a - 2) {
            cur[0] = pts[i]; cur[1] = pts[i + 1];
            dist += lb_dist(cur, prev);
            if(sq) lb_IM(&em, cur, cn, nn, dist, nd, 0, -1.0 * x, "miter");
            else if(rd) {
                lb_IM(&em, cur, cn, nn, dist, nd, 0, 0.0, "miter");
                lb_copy(neg, nn); lb_neg(neg, nn);
                lb_DI(&em, cur, nn, neg, dist);
            } else lb_IM(&em, cur, cn, nn, dist, cd, 0, 0.0, "miter");
        } else {
            cur[0] = pts[i]; cur[1] = pts[i + 1];
            nxt[0] = pts[i + 2]; nxt[1] = pts[i + 3];
            lb_OM(nn, nxt, cur);
            if(!(nn[0] == 0.0 && nn[1] == 0.0)) {
                dist += lb_dist(cur, prev);
                lb_sub(nd, nxt, cur); lb_norm(nd, nd);
                lb_IM(&em, cur, cn, nn, dist, cd, 0, 0.0, join);
                lb_IM(&em, cur, cn, nn, dist, nd, 1, 0.0, join);
                lb_copy(prev, cur);
                lb_copy(cn, nn);
                lb_copy(cd, nd);
            }
        }
    }
    var_t* ret = NULL;
    if(em.ok) {
        /* Build the result FIRST, under gc_defer: a newborn object whose only
         * reference is this C frame can be swept by a GC tripped inside
         * var_new_int/var_new_float64 (nav_get_languages precedent), and
         * var_new itself returns NULL under memory pressure. Constructing
         * after the buffer writes meant a lost result still advanced _b.length
         * and the JS fallback appended a SECOND copy (lbdiag3: L=24->60->76
         * with every call "refused"). No side effect unless ret exists.
         * var_new_obj, NOT var_new: a bare var_new stays V_UNDEF even after
         * var_add members, so JS read the result as undefined and every call
         * "refused" while the kernel had already written (lbdiag5 OK nv=4). */
        vm->gc.gc_defer++;
        ret = var_new_obj(vm, NULL, NULL, NULL);
        if(ret != NULL) {
            var_add(ret, "Iw", var_new_int(vm, (int)(em.ni)));
            var_add(ret, "distance", var_new_float64(vm, dist));
        }
        vm->gc.gc_defer--;
        if(ret == NULL) {
            if(getenv("MARIO_LBKDBG") != NULL)
                fprintf(stderr, "[lbk] RETNULL nv=%u ni=%u\n", em.nv, em.ni);
        } else {
            /* direct write into the raw buffers: capacity was checked up front,
             * so no StructArray.resize/mM() view rebuild is needed. */
            for(uint32_t k = 0; k < em.nv; k++) {
                const double* p = vs + (size_t)k * 7;
                float* o = mb + (size_t)(L + k) * 7;
                o[0] = (float)p[0]; o[1] = (float)p[1]; o[2] = (float)p[2]; o[3] = (float)p[3];
                o[4] = (float)p[4]; o[5] = (float)p[5]; o[6] = (float)p[6];
            }
            memcpy(ui + (size_t)M * 3, is, sizeof(uint32_t) * em.ni);
            var_set_int64(var_find_own_member_var(b, "length"), L + em.nv);
            var_set_int64(var_find_own_member_var(q, "length"), M + em.ni / 3);
            /* var_add REPLACE, not var_set_int in place: the ctor's chained
             * `this.e1=this.e2=this.e3=-1` can leave the three members sharing
             * one numeric box, so an in-place set of e1 is clobbered by the
             * e2/e3 sets that follow (lbgate9: e1w=21 read back 23 = e3).
             * Replacing each member with a fresh var breaks the alias. */
            var_add(bucket, "e1", var_new_int(vm, em.e1));
            var_add(bucket, "e2", var_new_int(vm, em.e2));
            var_add(bucket, "e3", var_new_int(vm, em.e3));
            if(kdbg) { static int s_okn = 0; if(s_okn < 3) { s_okn++; var_t* e1v = var_find_own_member_var(bucket, "e1"); fprintf(stderr, "[lbk] OK nv=%u ni=%u L=%lld e1w=%d e1r=%d\n", em.nv, em.ni, (long long)L, em.e1, e1v != NULL ? var_get_int(e1v) : -999); } }
        }
    } else if(getenv("MARIO_LBKDBG") != NULL) {
        fprintf(stderr, "[lbk] EMFAIL nv=%u ni=%u vcap=%u icap=%u\n", em.nv, em.ni, em.vcap, em.icap);
    }
    mario_free(pts); mario_free(vs); mario_free(is);
    return ret;
}

/* ---- earcut C port (bundle's mapbox earcut, minified names kept in comments)
 * for __ewebFillNx. Field map: NM=prev, DM/RM=z-order prev/next, LM=steiner.
 * FP_CONTRACT OFF: clang arm64 fuses a*b<=c*d in area/pointInTriangle into
 * fma and flips critical comparisons vs the JS engine (ec_stress precedent:
 * 2/600 random cases). The port must stay bit-identical to earcut_1. */
#pragma STDC FP_CONTRACT OFF
typedef struct ec_node {
    int32_t i;
    double x, y;
    int32_t z;
    struct ec_node *prev, *next, *zp, *zn;
    int steiner;
} ec_node;

typedef struct {
    ec_node* pool;
    uint32_t used, cap;
    uint32_t dataLen;
    int ok;
    uint32_t steps;   /* fbgate3: first Nx (len=12) hung the worker - ENTRY
                       * logged, POST never. Budget every ring walk so a port
                       * bug refuses (observable) instead of spinning. */
} ec_arena;

static ec_node* ec_new(ec_arena* ar, int32_t i, double x, double y) {
    if(ar->used >= ar->cap) { ar->ok = 0; return NULL; }
    ec_node* n = &ar->pool[ar->used++];
    n->i = i; n->x = x; n->y = y; n->z = 0;
    n->prev = n->next = n->zp = n->zn = NULL;
    n->steiner = 0;
    return n;
}
static double ec_area(const ec_node* p, const ec_node* q, const ec_node* r) {
    return (q->y - p->y) * (r->x - q->x) - (q->x - p->x) * (r->y - q->y);
}
static int ec_equals(const ec_node* a, const ec_node* b) {
    return a->x == b->x && a->y == b->y;
}
static int ec_sign(double v) { return 0.0 < v ? 1 : v < 0.0 ? -1 : 0; }
static void ec_remove(ec_node* p) {
    p->next->prev = p->prev;
    p->prev->next = p->next;
    if(p->zp) p->zp->zn = p->zn;
    if(p->zn) p->zn->zp = p->zp;
}
static ec_node* ec_insert(ec_arena* ar, int32_t i, double x, double y, ec_node* last) {
    ec_node* p = ec_new(ar, i, x, y);
    if(p == NULL) return NULL;
    if(last) {
        p->next = last->next;
        p->prev = last;
        last->next->prev = p;
        last->next = p;
    } else {
        p->prev = p;
        p->next = p;
    }
    return p;
}
static double ec_signed_area(const double* data, uint32_t start, uint32_t end, uint32_t dim) {
    double sum = 0.0;
    uint32_t j = end - dim;
    for(uint32_t i = start; i < end; i += dim) {
        sum += (data[j] - data[i]) * (data[i + 1] + data[j + 1]);
        j = i;
    }
    return sum;
}
static ec_node* ec_linked_list(ec_arena* ar, const double* data, uint32_t start, uint32_t end,
                               uint32_t dim, int clockwise) {
    ec_node* last = NULL;
    if(clockwise == (0.0 < ec_signed_area(data, start, end, dim))) {
        for(uint32_t i = start; i < end; i += dim)
            last = ec_insert(ar, (int32_t)i, data[i], data[i + 1], last);
    } else {
        /* fbgate5 root cause: i was uint32_t and (int64_t)i ZERO-extends -
         * the wrap at 0 became +4294967294, the guard stayed true and
         * data[i] read ~34 GB out (SIGSEGV on every reverse-linked ring,
         * e.g. the first len=12 rectangle). Keep the index SIGNED. */
        for(int64_t i = (int64_t)end - (int64_t)dim; i >= (int64_t)start; i -= (int64_t)dim)
            last = ec_insert(ar, (int32_t)i, data[i], data[i + 1], last);
    }
    if(last && ec_equals(last, last->next)) {
        ec_remove(last);
        last = last->next;
    }
    return last;
}
static ec_node* ec_filter_points(ec_arena* ar, ec_node* start, ec_node* end) {
    if(!start) return start;
    if(!end) end = start;
    ec_node* p = start;
    int again;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return end; }
        again = 0;
        if(!p->steiner && (ec_equals(p, p->next) || 0.0 == ec_area(p->prev, p, p->next))) {
            ec_remove(p);
            p = end = p->prev;
            if(p == p->next) break;
            again = 1;
        } else {
            p = p->next;
        }
    } while(again || p != end);
    return end;
}
static int ec_point_in_triangle(double ax, double ay, double bx, double by,
                                double cx, double cy, double px, double py) {
    /* Bundle term order (fbgate1 blank root cause: the first term was a
     * wrong rearrangement - triangle (0,0),(1,0),(0,1) with exterior point
     * (1,1) tested INSIDE, isEar rejected valid ears, fills went blank):
     * (ax-px)*(cy-py)<=(cx-px)*(ay-py) && (bx-px)*(ay-py)<=(ax-px)*(by-py)
     * && (cx-px)*(by-py)<=(bx-px)*(cy-py). */
    return (ax - px) * (cy - py) <= (cx - px) * (ay - py) &&
           (bx - px) * (ay - py) <= (ax - px) * (by - py) &&
           (cx - px) * (by - py) <= (bx - px) * (cy - py);
}
static int ec_on_segment(const ec_node* p, const ec_node* q, const ec_node* r) {
    double lox = p->x < r->x ? p->x : r->x, hix = p->x < r->x ? r->x : p->x;
    double loy = p->y < r->y ? p->y : r->y, hiy = p->y < r->y ? r->y : p->y;
    return q->x <= hix && q->x >= lox && q->y <= hiy && q->y >= loy;
}
static int ec_intersects(const ec_node* p1, const ec_node* q1, const ec_node* p2, const ec_node* q2) {
    int s1 = ec_sign(ec_area(p1, q1, p2)), s2 = ec_sign(ec_area(p1, q1, q2));
    int s3 = ec_sign(ec_area(p2, q2, p1)), s4 = ec_sign(ec_area(p2, q2, q1));
    return (s1 != s2 && s3 != s4) ||
           (s1 == 0 && ec_on_segment(p1, p2, q1)) ||
           (s2 == 0 && ec_on_segment(p1, q2, q1)) ||
           (s3 == 0 && ec_on_segment(p2, p1, q2)) ||
           (s4 == 0 && ec_on_segment(p2, q1, q2));
}
static int ec_locally_inside(const ec_node* a, const ec_node* b) {
    return ec_area(a->prev, a, a->next) < 0.0
        ? 0.0 <= ec_area(a, b, a->next) && 0.0 <= ec_area(a, a->prev, b)
        : ec_area(a, b, a->prev) < 0.0 || ec_area(a, a->next, b) < 0.0;
}
static int ec_middle_inside(ec_arena* ar, const ec_node* a, const ec_node* b) {
    const ec_node* p = a;
    int inside = 0;
    double px = (a->x + b->x) / 2.0, py = (a->y + b->y) / 2.0;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return 0; }
        if(((p->y > py) != (p->next->y > py)) && p->next->y != p->y &&
           px < (p->next->x - p->x) * (py - p->y) / (p->next->y - p->y) + p->x)
            inside = !inside;
        p = p->next;
    } while(p != a);
    return inside;
}
static int ec_intersects_polygon(ec_arena* ar, const ec_node* a, const ec_node* b) {
    const ec_node* p = a;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return 0; }
        if(p->i != a->i && p->next->i != a->i && p->i != b->i && p->next->i != b->i &&
           ec_intersects(p, p->next, a, b)) return 1;
        p = p->next;
    } while(p != a);
    return 0;
}
static int ec_sector_contains_sector(const ec_node* a, const ec_node* b) {
    return ec_area(a->prev, a, b->prev) < 0.0 && ec_area(b->next, a, a->next) < 0.0;
}
static int ec_is_valid_diagonal(ec_arena* ar, const ec_node* a, const ec_node* b) {
    return a->next->i != b->i && a->prev->i != b->i && !ec_intersects_polygon(ar, a, b) &&
           ((ec_locally_inside(a, b) && ec_locally_inside(b, a) && ec_middle_inside(ar, a, b) &&
             (ec_area(a->prev, a, b->prev) != 0.0 || ec_area(a, b->prev, b) != 0.0)) ||
            (ec_equals(a, b) && 0.0 < ec_area(a->prev, a, a->next) && 0.0 < ec_area(b->prev, b, b->next)));
}
static ec_node* ec_split_polygon(ec_arena* ar, ec_node* a, ec_node* b) {
    ec_node* a2 = ec_new(ar, a->i, a->x, a->y);
    ec_node* b2 = ec_new(ar, b->i, b->x, b->y);
    if(a2 == NULL || b2 == NULL) return NULL;
    ec_node* an = a->next, *bp = b->prev;
    a->next = b; b->prev = a;
    a2->next = an; an->prev = a2;
    b2->next = a2; a2->prev = b2;
    bp->next = b2; b2->prev = bp;
    return b2;
}
static int32_t ec_zorder(double x, double y, double minx, double miny, double inv) {
    int32_t ix = (int32_t)((x - minx) * inv);
    int32_t iy = (int32_t)((y - miny) * inv);
    ix = (ix | (ix << 8)) & 16711935;
    ix = (ix | (ix << 4)) & 252645135;
    ix = (ix | (ix << 2)) & 858993459;
    ix = (ix | (ix << 1)) & 1431655765;
    iy = (iy | (iy << 8)) & 16711935;
    iy = (iy | (iy << 4)) & 252645135;
    iy = (iy | (iy << 2)) & 858993459;
    iy = (iy | (iy << 1)) & 1431655765;
    return ix | (iy << 1);
}
static void ec_sort_linked(ec_arena* ar, ec_node* list) {
    uint32_t numMerges;
    int32_t inSize = 1;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return; }
        ec_node* p = list;
        list = NULL;
        ec_node* tail = NULL;
        numMerges = 0;
        while(p) {
            numMerges++;
            ec_node* q = p;
            int32_t psize = 0;
            for(int32_t i = 0; i < inSize; i++) {
                psize++;
                q = q->zn;
                if(!q) break;
            }
            int32_t qsize = inSize;
            while(0 < psize || (0 < qsize && q)) {
                if(++ar->steps > 2000000u) { ar->ok = 0; return; }
                ec_node* e;
                if(psize != 0 && (qsize == 0 || !q || p->z <= q->z)) {
                    e = p; p = p->zn; psize--;
                } else {
                    e = q; q = q->zn; qsize--;
                }
                if(tail) tail->zn = e; else list = e;
                e->zp = tail;
                tail = e;
            }
            p = q;
        }
        tail->zn = NULL;
        inSize *= 2;
    } while(1 < numMerges);
}
static void ec_index_curve(ec_arena* ar, ec_node* start, double minx, double miny, double inv) {
    ec_node* p = start;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return; }
        if(p->z == 0) p->z = ec_zorder(p->x, p->y, minx, miny, inv);
        p->zp = p->prev;
        p->zn = p->next;
        p = p->next;
    } while(p != start);
    p->zp->zn = NULL;
    p->zp = NULL;
    ec_sort_linked(ar, p);
}
static int ec_is_ear(ec_arena* ar, ec_node* ear) {
    const ec_node* a = ear->prev, *b = ear, *c = ear->next;
    if(0.0 <= ec_area(a, b, c)) return 0;
    double minx = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
    double miny = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
    double maxx = b->x < a->x ? (c->x < a->x ? a->x : c->x) : (c->x < b->x ? b->x : c->x);
    double maxy = b->y < a->y ? (c->y < a->y ? a->y : c->y) : (c->y < b->y ? b->y : c->y);
    const ec_node* p = c->next;
    while(p != a) {
        if(++ar->steps > 2000000u) { ar->ok = 0; return 0; }
        if(p->x >= minx && p->x <= maxx && p->y >= miny && p->y <= maxy &&
           ec_point_in_triangle(a->x, a->y, b->x, b->y, c->x, c->y, p->x, p->y) &&
           0.0 <= ec_area(p->prev, p, p->next)) return 0;
        p = p->next;
    }
    return 1;
}
static int ec_is_ear_hashed(ec_arena* ar, ec_node* ear, double minx, double miny, double inv) {
    const ec_node* a = ear->prev, *b = ear, *c = ear->next;
    if(0.0 <= ec_area(a, b, c)) return 0;
    double minx0 = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
    double miny0 = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
    double maxx0 = b->x < a->x ? (c->x < a->x ? a->x : c->x) : (c->x < b->x ? b->x : c->x);
    double maxy0 = b->y < a->y ? (c->y < a->y ? a->y : c->y) : (c->y < b->y ? b->y : c->y);
    int32_t pmin = ec_zorder(minx0, miny0, minx, miny, inv);
    int32_t pmax = ec_zorder(maxx0, maxy0, minx, miny, inv);
    ec_node* p = ear->zp, *n = ear->zn;
    while(p && p->z >= pmin && n && n->z <= pmax) {
        if(++ar->steps > 2000000u) { ar->ok = 0; return 0; }
        if(p->x >= minx0 && p->x <= maxx0 && p->y >= miny0 && p->y <= maxy0 &&
           p != a && p != c &&
           ec_point_in_triangle(a->x, a->y, b->x, b->y, c->x, c->y, p->x, p->y) &&
           0.0 <= ec_area(p->prev, p, p->next)) return 0;
        p = p->zp;
        if(n->x >= minx0 && n->x <= maxx0 && n->y >= miny0 && n->y <= maxy0 &&
           n != a && n != c &&
           ec_point_in_triangle(a->x, a->y, b->x, b->y, c->x, c->y, n->x, n->y) &&
           0.0 <= ec_area(n->prev, n, n->next)) return 0;
        n = n->zn;
    }
    while(p && p->z >= pmin) {
        if(++ar->steps > 2000000u) { ar->ok = 0; return 0; }
        if(p->x >= minx0 && p->x <= maxx0 && p->y >= miny0 && p->y <= maxy0 &&
           p != a && p != c &&
           ec_point_in_triangle(a->x, a->y, b->x, b->y, c->x, c->y, p->x, p->y) &&
           0.0 <= ec_area(p->prev, p, p->next)) return 0;
        p = p->zp;
    }
    while(n && n->z <= pmax) {
        if(++ar->steps > 2000000u) { ar->ok = 0; return 0; }
        if(n->x >= minx0 && n->x <= maxx0 && n->y >= miny0 && n->y <= maxy0 &&
           n != a && n != c &&
           ec_point_in_triangle(a->x, a->y, b->x, b->y, c->x, c->y, n->x, n->y) &&
           0.0 <= ec_area(n->prev, n, n->next)) return 0;
        n = n->zn;
    }
    return 1;
}
static ec_node* ec_cure_local_intersections(ec_arena* ar, ec_node* start, uint32_t* out, uint32_t* onum,
                                            uint32_t dim, uint32_t ocap) {
    ec_node* p = start;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return NULL; }
        const ec_node* a = p->prev, *b = p->next->next;
        if(!ec_equals(a, b) && ec_intersects(a, p, p->next, b) &&
           ec_locally_inside(a, b) && ec_locally_inside(b, a)) {
            if(*onum + 3 > ocap) { ar->ok = 0; return NULL; }
            out[(*onum)++] = (uint32_t)(a->i / (int32_t)dim);
            out[(*onum)++] = (uint32_t)(p->i / (int32_t)dim);
            out[(*onum)++] = (uint32_t)(b->i / (int32_t)dim);
            ec_remove(p);
            ec_remove(p->next);
            p = start = b;
        }
        p = p->next;
    } while(p != start);
    return ec_filter_points(ar, p, NULL);
}
static void ec_earcut_linked(ec_arena* ar, ec_node* ear, uint32_t* out, uint32_t* onum,
                             uint32_t dim, double minx, double miny, double inv, int pass, uint32_t ocap);
static void ec_split_earcut(ec_arena* ar, ec_node* start, uint32_t* out, uint32_t* onum,
                            uint32_t dim, double minx, double miny, double inv, uint32_t ocap) {
    ec_node* a = start;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return; }
        ec_node* b = a->next->next;
        while(b != a->prev) {
            if(++ar->steps > 2000000u) { ar->ok = 0; return; }
            if(a->i != b->i && ec_is_valid_diagonal(ar, a, b)) {
                ec_node* c = ec_split_polygon(ar, a, b);
                if(c == NULL || !ar->ok) return;
                a = ec_filter_points(ar, a, a->next);
                c = ec_filter_points(ar, c, c->next);
                ec_earcut_linked(ar, a, out, onum, dim, minx, miny, inv, 0, ocap);
                ec_earcut_linked(ar, c, out, onum, dim, minx, miny, inv, 0, ocap);
                return;
            }
            b = b->next;
        }
        a = a->next;
    } while(a != start);
}
static void ec_earcut_linked(ec_arena* ar, ec_node* ear, uint32_t* out, uint32_t* onum,
                             uint32_t dim, double minx, double miny, double inv, int pass, uint32_t ocap) {
    if(!ear || !ar->ok) return;
    if(!pass && inv) ec_index_curve(ar, ear, minx, miny, inv);
    ec_node* stop = ear;
    while(ear->prev != ear->next && ar->ok) {
        if(++ar->steps > 2000000u) { ar->ok = 0; return; }
        ec_node* prev = ear->prev, *next = ear->next;
        int isear = inv ? ec_is_ear_hashed(ar, ear, minx, miny, inv) : ec_is_ear(ar, ear);
        if(isear) {
            if(*onum + 3 > ocap) { ar->ok = 0; return; }
            out[(*onum)++] = (uint32_t)(prev->i / (int32_t)dim);
            out[(*onum)++] = (uint32_t)(ear->i / (int32_t)dim);
            out[(*onum)++] = (uint32_t)(next->i / (int32_t)dim);
            ec_remove(ear);
            ear = next->next;
            stop = next->next;
        } else {
            ear = next;
            if(ear == stop) {
                if(!pass) {
                    ec_earcut_linked(ar, ec_filter_points(ar, ear, NULL), out, onum, dim, minx, miny, inv, 1, ocap);
                } else if(pass == 1) {
                    /* bundle: cureLocalIntersections(filterPoints(t),...) -
                     * the PRE-filter is part of the pass-1 arm. */
                    ec_node* cured = ec_cure_local_intersections(ar, ec_filter_points(ar, ear, NULL), out, onum, dim, ocap);
                    ec_earcut_linked(ar, cured, out, onum, dim, minx, miny, inv, 2, ocap);
                } else if(pass == 2) {
                    ec_split_earcut(ar, ear, out, onum, dim, minx, miny, inv, ocap);
                }
                break;
            }
        }
    }
}
static ec_node* ec_get_leftmost(ec_arena* ar, ec_node* start) {
    ec_node* p = start, *left = start;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return left; }
        if(p->x < left->x || (p->x == left->x && p->y < left->y)) left = p;
        p = p->next;
    } while(p != start);
    return left;
}
static ec_node* ec_find_hole_bridge(ec_arena* ar, ec_node* hole, ec_node* outer) {
    ec_node* p = outer;
    double hx = hole->x, hy = hole->y;
    double best = -INFINITY;
    ec_node* found = NULL;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return NULL; }
        if(hy <= p->y && hy >= p->next->y && p->next->y != p->y) {
            double x = p->x + (hy - p->y) * (p->next->x - p->x) / (p->next->y - p->y);
            if(x <= hx && best < x) {
                found = p->x < p->next->x ? p : p->next;
                best = x;
                if(best == hx) return found;
            }
        }
        p = p->next;
    } while(p != outer);
    if(!found) return NULL;
    ec_node* stop = found;
    double rx = found->x, ry = found->y;
    double tan = INFINITY;
    p = found;
    do {
        if(++ar->steps > 2000000u) { ar->ok = 0; return found; }
        if(hx >= p->x && p->x >= rx && hx != p->x &&
           ec_point_in_triangle(hy < ry ? hx : best, hy, rx, ry, hy < ry ? best : hx, hy, p->x, p->y)) {
            double t = fabs(hy - p->y) / (hx - p->x);
            if(ec_locally_inside(p, hole) &&
               (t < tan || (t == tan && (p->x > found->x ||
                (p->x == found->x && ec_sector_contains_sector(found, p)))))) {
                found = p;
                tan = t;
            }
        }
        p = p->next;
    } while(p != stop);
    return found;
}
static ec_node* ec_eliminate_hole(ec_arena* ar, ec_node* hole, ec_node* outer) {
    ec_node* bridge = ec_find_hole_bridge(ar, hole, outer);
    if(!bridge) return outer;
    ec_node* split = ec_split_polygon(ar, bridge, hole);
    if(split == NULL || !ar->ok) return outer;
    ec_filter_points(ar, split, split->next);
    return ec_filter_points(ar, bridge, bridge->next);
}
static int ec_cmp_x(const void* va, const void* vb) {
    const ec_node* a = *(const ec_node* const*)va;
    const ec_node* b = *(const ec_node* const*)vb;
    return a->x < b->x ? -1 : a->x > b->x ? 1 : 0;
}
static ec_node* ec_eliminate_holes(ec_arena* ar, const double* data, const uint32_t* holeIdx,
                                   uint32_t holeN, ec_node* outer, uint32_t dim) {
    uint32_t len = holeN;
    ec_node** queue = (ec_node**)mario_malloc(sizeof(ec_node*) * (len ? len : 1));
    if(queue == NULL) { ar->ok = 0; return outer; }
    uint32_t qn = 0;
    for(uint32_t i = 0; i < len; i++) {
        uint32_t start = holeIdx[i] * dim;
        uint32_t end = i < len - 1 ? holeIdx[i + 1] * dim : (uint32_t)0;
        /* the bundle passes t.length as the last hole's end; the caller fixes
         * end via dataLen below (kept identical to earcut's linkedList call). */
        ec_node* list = ec_linked_list(ar, data, start, end ? end : ar->dataLen, dim, 0);
        if(!ar->ok) break;
        if(list == NULL) { ar->ok = 0; break; }
        if(list == list->next) list->steiner = 1;
        queue[qn++] = ec_get_leftmost(ar, list);
    }
    if(ar->ok && qn > 1) qsort(queue, qn, sizeof(ec_node*), ec_cmp_x);
    for(uint32_t i = 0; i < qn && ar->ok; i++)
        outer = ec_eliminate_hole(ar, queue[i], outer);
    mario_free(queue);
    return outer;
}
/* earcut(data, holeIdx, dim) -> malloc'd uint32 index array; *num set.
 * Returns NULL on refusal (arena overflow / alloc failure). */
static uint32_t* ec_earcut(const double* data, uint32_t dataLen, const uint32_t* holeIdx,
                           uint32_t holeN, uint32_t dim, uint32_t* num) {
    *num = 0;
    uint32_t outerEnd = holeN ? holeIdx[0] * dim : dataLen;
    ec_arena ar;
    /* nodes: outer + holes + 2 per hole bridge + 2 per split; splits are
     * bounded by the triangle count (<= dataLen/dim), so 4x+8 is generous. */
    ar.cap = (dataLen / dim) * 4u + 8u;
    ar.pool = (ec_node*)mario_malloc(sizeof(ec_node) * ar.cap);
    if(ar.pool == NULL) return NULL;
    ar.used = 0; ar.ok = 1; ar.dataLen = dataLen; ar.steps = 0;
    ec_node* outer = ec_linked_list(&ar, data, 0, outerEnd, dim, 1);
    uint32_t cap = (dataLen / dim) * 3u + 8u;
    uint32_t* out = (uint32_t*)mario_malloc(sizeof(uint32_t) * cap);
    if(outer == NULL || out == NULL || !ar.ok) {
        mario_free(ar.pool);
        if(out) mario_free(out);
        return NULL;
    }
    if(outer->next != outer->prev) {
        if(holeN) outer = ec_eliminate_holes(&ar, data, holeIdx, holeN, outer, dim);
        double minx = 0, miny = 0, maxx = 0, maxy = 0, inv = 0;
        if(ar.ok && dataLen > 80u * dim) {
            minx = maxx = data[0];
            miny = maxy = data[1];
            for(uint32_t i = dim; i < outerEnd; i += dim) {
                double x = data[i], y = data[i + 1];
                if(x < minx) minx = x;
                if(y < miny) miny = y;
                if(x > maxx) maxx = x;
                if(y > maxy) maxy = y;
            }
            double span = maxx - minx > maxy - miny ? maxx - minx : maxy - miny;
            inv = span != 0.0 ? 32767.0 / span : 0.0;
        }
        if(ar.ok) ec_earcut_linked(&ar, outer, out, num, dim, minx, miny, inv, 0, cap);
    }
    mario_free(ar.pool);
    if(!ar.ok || *num > cap) {
        if(getenv("MARIO_FBKDBG") != NULL) {
            fprintf(stderr, "[fbk] ECBUDGET len=%u hn=%u steps=%u num=%u\n",
                dataLen, holeN, ar.steps, *num);
            fprintf(stderr, "[fbk] ECDATA");
            for(uint32_t i = 0; i < dataLen && i < 40u; i++) fprintf(stderr, " %.17g", data[i]);
            fprintf(stderr, "\n");
        }
        mario_free(out); *num = 0; return NULL;
    }
    return out;
}
#pragma STDC FP_CONTRACT ON

/* __ewebFillNx(bucket, coords, holes) -> appended triangle-index COUNT, or
 * NULL to refuse (shape/capacity/alloc) so the wrapper falls back to the
 * renamed __NxOrig. The hot CoreFillBucket.Nx: earcut_1 over the FLAT coord
 * array, then Qx.kb/_b.kb append loops (FBSPLIT2: earcut 1598 ms + loops
 * ~512 ms of FBNxT 2110 ms, 6054 calls). The kernel runs the C earcut port
 * and writes Qx.UI (uint32 triples, base n) and _b.Mb (float pairs, base L)
 * directly; the wrapper pre-grows via the bucket's own resize and owns the
 * `0<(e=3*(Qx.length-r))&&(uploaded=!1),e` tail. FillArray stride is 2
 * floats (Rb=8), TriangleIndexArrayUint 3 uint32 (Rb=12) - NOT the line
 * bucket's 7-float layout. */
static var_t* native_ewebFillNx(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* bucket = js_arg(env, 0);
    var_t* path   = js_arg(env, 1);
    var_t* holes  = js_arg(env, 2);
    const int kdbg = getenv("MARIO_FBKDBG") != NULL;
    if(bucket == NULL || path == NULL || !path->is_array) { if(kdbg) fprintf(stderr, "[fbk] SHAPE\n"); return NULL; }
    uint32_t a = var_array_size(path);
    if(a < 6 || (a & 1) != 0) { if(kdbg) fprintf(stderr, "[fbk] LEN a=%u\n", a); return NULL; }
    var_t* b = var_find_own_member_var(bucket, "_b");
    var_t* q = var_find_own_member_var(bucket, "Qx");
    if(b == NULL || q == NULL) { if(kdbg) fprintf(stderr, "[fbk] BQ\n"); return NULL; }
    int64_t L  = var_get_int64(var_find_own_member_var(b, "length"));
    int64_t yM = var_get_int64(var_find_own_member_var(b, "yM"));
    int64_t M  = var_get_int64(var_find_own_member_var(q, "length"));
    int64_t yq = var_get_int64(var_find_own_member_var(q, "yM"));
    uint32_t ml = 0, ul = 0;
    float*    mb = (float*)(void*)sdf_ta_raw(var_find_own_member_var(b, "Mb"), &ml);
    uint32_t* ui = (uint32_t*)(void*)sdf_ta_raw(var_find_own_member_var(q, "UI"), &ul);
    if(mb == NULL || ui == NULL || L < 0 || M < 0) { if(kdbg) fprintf(stderr, "[fbk] BUF\n"); return NULL; }
    if((uint64_t)L * 8u > ml || (uint64_t)M * 12u > ul) { if(kdbg) fprintf(stderr, "[fbk] VIEW\n"); return NULL; }
    uint32_t np = a / 2;
    /* earcut emits <= np-2 triangles per ring (holes only add); the wrapper
     * pre-grows to these exact bounds, refuse instead of growing here. */
    uint64_t vneed = np;
    uint64_t ineed = (uint64_t)np * 3u;
    if((uint64_t)L + vneed > (uint64_t)yM || (uint64_t)M + ineed > (uint64_t)yq) {
        if(kdbg) fprintf(stderr, "[fbk] CAP L=%lld vneed=%llu yM=%lld M=%lld ineed=%llu yq=%lld\n",
            (long long)L, (unsigned long long)vneed, (long long)yM,
            (long long)M, (unsigned long long)ineed, (long long)yq);
        return NULL;
    }
    uint32_t hn = 0;
    uint32_t* hi = NULL;
    if(holes != NULL && holes->type != V_UNDEF && holes->type != V_NULL) {
        if(!holes->is_array) { if(kdbg) fprintf(stderr, "[fbk] HSHAPE\n"); return NULL; }
        hn = var_array_size(holes);
        if(hn > 0) {
            hi = (uint32_t*)mario_malloc(sizeof(uint32_t) * hn);
            if(hi == NULL) return NULL;
            for(uint32_t i = 0; i < hn; i++) {
                var_t* el = var_array_get_var(holes, (int32_t)i);
                if(el == NULL || !var_is_number(el)) { if(kdbg) fprintf(stderr, "[fbk] HEL\n"); mario_free(hi); return NULL; }
                double v = var_get_float64(el);
                if(!isfinite(v) || v < 0.0 || v >= (double)a || v != (double)(uint32_t)v || ((uint32_t)v & 1) != 0) {
                    if(kdbg) fprintf(stderr, "[fbk] HVAL\n"); mario_free(hi); return NULL;
                }
                hi[i] = (uint32_t)v;
            }
        }
    }
    double* pts = (double*)mario_malloc(sizeof(double) * a);
    if(pts == NULL) { if(hi) mario_free(hi); return NULL; }
    for(uint32_t i = 0; i < a; i++) {
        var_t* el = var_array_get_var(path, (int32_t)i);
        if(el == NULL || !var_is_number(el)) { if(kdbg) fprintf(stderr, "[fbk] EL i=%u\n", i); mario_free(pts); if(hi) mario_free(hi); return NULL; }
        double v = var_get_float64(el);
        if(!isfinite(v)) { if(kdbg) fprintf(stderr, "[fbk] NAN i=%u\n", i); mario_free(pts); if(hi) mario_free(hi); return NULL; }
        pts[i] = v;
    }
    uint32_t ni = 0;
    uint32_t* ix = ec_earcut(pts, a, hi, hn, 2, &ni);
    if(hi) mario_free(hi);
    if(ix == NULL) { if(kdbg) fprintf(stderr, "[fbk] ECREFUSE a=%u hn=%u\n", a, hn); mario_free(pts); return NULL; }
    /* Same gc_defer / result-first / direct-write protocol as __ewebLB.
     * The JS Nx appends EVERY input coord (_b.kb loop over t.length) and
     * earcut's raw indices + base n - fbgate6's L=31/25 was just `this`
     * carrying 6 earlier verts while __ref starts empty, NOT filtering. */
    vm->gc.gc_defer++;
    var_t* ret = var_new_int(vm, (int)ni);
    vm->gc.gc_defer--;
    if(ret != NULL && ni <= ineed && (uint64_t)L + np <= (uint64_t)yM) {
        for(uint32_t k = 0; k < ni; k++) ui[(size_t)M * 3 + k] = ix[k] + (uint32_t)L;
        for(uint32_t k = 0; k < a; k++) mb[(size_t)L * 2 + k] = (float)pts[k];
        var_set_int64(var_find_own_member_var(b, "length"), L + np);
        var_set_int64(var_find_own_member_var(q, "length"), M + ni / 3);
    } else {
        if(kdbg) fprintf(stderr, "[fbk] WRITE ni=%u\n", ni);
        ret = NULL;
    }
    mario_free(ix);
    mario_free(pts);
    return ret;
}

/* ------------------------------------------------------------------ */
/* __ewebHTX: batched tile-inner -> projected-local coord transform.  */
/* HTSPLIT: HT's 1.8 s is HTP (polygon rings) + HTR (road lines), both */
/* running the SAME per-vertex chain in the interpreter:              */
/*   delta-accumulate -> tileInnerCoord2LngLat (getTileSWCoord /      */
/*   lnglat2WGSCoord2 / degree2Coord / coord2Degree / <<shift) ->     */
/*   SphericalMercator.project -> (zoom>=LocalZoom ? -= lcs.center).  */
/* The kernel runs the whole flat ring/line in one call with the      */
/* bundle's exact operation order; FP_CONTRACT OFF because an FMA in  */
/* the mercator log/tan chain or the *2147483648/180 scale would flip */
/* last-ulp bytes vs the VM (ec_stress / FB precedent). Object        */
/* construction stays in JS - only the math loop is cut.              */
/* __ewebHTX(ctx, res, coords, out) -> coords.length on success, NULL */
/* to refuse (shape / non-number / capacity); out must be a JS array  */
/* pre-resized to coords.length by the wrapper.                       */
#pragma STDC FP_CONTRACT OFF
static var_t* native_ewebHTX(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* ctx = js_arg(env, 0);
    var_t* resv = js_arg(env, 1);
    var_t* src = js_arg(env, 2);
    var_t* out = js_arg(env, 3);
    const int kdbg = getenv("MARIO_HTXDBG") != NULL;
    if(ctx == NULL || src == NULL || out == NULL || !src->is_array || !out->is_array ||
       resv == NULL || !var_is_number(resv)) { if(kdbg) fprintf(stderr, "[htx] SHAPE\n"); return NULL; }
    uint32_t n = var_array_size(src);
    if(n < 2 || (n & 1) != 0 || var_array_size(out) < n) { if(kdbg) fprintf(stderr, "[htx] LEN n=%u\n", n); return NULL; }
    var_t* tc = var_find_own_member_var(ctx, "tileCoord");
    var_t* zv = var_find_own_member_var(ctx, "zoom");
    var_t* zs = var_find_own_member_var(ctx, "zS");
    if(tc == NULL || zv == NULL || zs == NULL || !var_is_number(zv)) { if(kdbg) fprintf(stderr, "[htx] CTX\n"); return NULL; }
    var_t* xv = var_find_own_member_var(tc, "x");
    var_t* yv = var_find_own_member_var(tc, "y");
    var_t* zzv = var_find_own_member_var(tc, "z");
    var_t* cen = var_find_own_member_var(zs, "center");
    if(xv == NULL || yv == NULL || zzv == NULL || cen == NULL || !cen->is_array ||
       var_array_size(cen) < 2 || !var_is_number(xv) || !var_is_number(yv) || !var_is_number(zzv)) {
        if(kdbg) fprintf(stderr, "[htx] CTX2\n"); return NULL;
    }
    double tx = var_get_float64(xv), ty = var_get_float64(yv), tz = var_get_float64(zzv);
    double zoom = var_get_float64(zv), res = var_get_float64(resv);
    var_t* c0 = var_array_get_var(cen, 0);
    var_t* c1 = var_array_get_var(cen, 1);
    if(c0 == NULL || c1 == NULL || !var_is_number(c0) || !var_is_number(c1)) { if(kdbg) fprintf(stderr, "[htx] CEN\n"); return NULL; }
    double cx = var_get_float64(c0), cy = var_get_float64(c1);
    if(!isfinite(tx) || !isfinite(ty) || !isfinite(tz) || !isfinite(zoom) || !isfinite(res) ||
       !isfinite(cx) || !isfinite(cy)) { if(kdbg) fprintf(stderr, "[htx] NAN\n"); return NULL; }
    /* getCoordShift + JS << semantics: shift count masked to 5 bits; a
     * negative count would be a bundle shape we do not model - refuse. */
    int32_t shift = (int32_t)(33.0 - res - tz);
    if(shift < 0 || shift > 31) { if(kdbg) fprintf(stderr, "[htx] SHIFT %d\n", shift); return NULL; }
    /* lnglat2WGSCoord2(z + res) - cache key is the SUM, value identical. */
    double rr = 33.0 - (zoom + res);
    double pw = ldexp(1.0, -(int)rr);
    if(!isfinite(pw)) { if(kdbg) fprintf(stderr, "[htx] PW\n"); return NULL; }
    double ex = 180.0 * 2147483648.0 / 180.0 * pw;
    double ey = 90.0 * 2147483648.0 / 180.0 * pw;
    ex = 0.0 < ex ? floor(0.5 + ex) : floor(ex - 0.5);
    ey = 0.0 < ey ? floor(0.5 + ey) : floor(ey - 0.5);
    double ww = 2.0 * ex, wh = 2.0 * ey;
    /* getTileSWCoord: n = 1 << t.z as a DOUBLE (2^z), division order kept. */
    double tn = ldexp(1.0, (int)tz);
    double swx = -ww / 2.0 + tx * ww / tn;
    double swy = wh / 2.0 - (ty + 1.0) * wh / tn;
    double bx = 0.0, by = 0.0;
    int sub = 13.0 <= zoom; /* LocalZoom=13 */
    vm->gc.gc_defer++;
    var_t* ret = var_new_int(vm, (int)n);
    for(uint32_t k = 0; k < n; k += 2) {
        var_t* va = var_array_get_var(src, (int32_t)k);
        var_t* vb = var_array_get_var(src, (int32_t)(k + 1));
        if(va == NULL || vb == NULL || !var_is_number(va) || !var_is_number(vb)) { ret = NULL; break; }
        double vx = var_get_float64(va), vy = var_get_float64(vb);
        if(!isfinite(vx) || !isfinite(vy)) { ret = NULL; break; }
        if(k != 0) { vx += bx; vy += by; }
        bx = vx; by = vy;
        /* tileInnerCoord2LngLat: JS << truncates to int32 FIRST (the shift
         * operand can exceed 2^31); the wrap guard is kept verbatim. */
        int32_t ax = (int32_t)(vx + swx), ay = (int32_t)(vy + swy);
        int32_t sx = (int32_t)((uint32_t)ax << shift);
        int32_t sy = (int32_t)((uint32_t)ay << shift);
        if(0 < ax && sx < 0) sx = (int32_t)(2147483648.0 - 1.0);
        double lng = (double)sx * 180.0 / 2147483648.0;
        double lat = (double)sy * 180.0 / 2147483648.0;
        /* SphericalMercator.project, bundle op order: clamp lat, rad both,
         * log(tan(pi/4 + latRad/2)), then *6378137 each. */
        double cl = lat < -85.0511287798 ? -85.0511287798 : (lat > 85.0511287798 ? 85.0511287798 : lat);
        double lx = lng * (M_PI / 180.0);
        double ly = cl * (M_PI / 180.0);
        double my = log(tan(M_PI / 4.0 + ly / 2.0));
        double px = lx * 6378137.0;
        double py = my * 6378137.0;
        if(sub) { px -= cx; py -= cy; }
        if(ret != NULL) {
            var_t* nx = var_new_float64(vm, px);
            var_t* ny = var_new_float64(vm, py);
            if(nx == NULL || ny == NULL) { ret = NULL; break; }
            var_array_set(out, (int32_t)k, nx);
            var_array_set(out, (int32_t)(k + 1), ny);
        }
    }
    vm->gc.gc_defer--;
    if(ret == NULL && kdbg) fprintf(stderr, "[htx] ELEM n=%u\n", n);
    return ret;
}
#pragma STDC FP_CONTRACT ON

static var_t* native_console_warn(vm_t* vm, var_t* env, void* data)  { (void)vm; (void)data; console_emit("[warn] ", env);  return NULL; }
static var_t* native_console_error(vm_t* vm, var_t* env, void* data) {
    (void)data;
    /* DIAG (temp): identify what page code actually passed to console.error
     * (React logs the raw thrown value during hydration recovery). */
    var_t* a0 = js_arg(env, 0);
    mstr_t* msg = console_args_to_str(env);
    mstr_t* line = mstr_new("");
    mstr_append(line, "[error] ");
    mstr_append(line, msg->cstr);
    if(a0 != NULL && a0->type == V_OBJECT) {
        var_t* nm = var_find_member_var(a0, "name");
        var_t* ms = var_find_member_var(a0, "message");
        char extra[256] = {0};
        snprintf(extra, sizeof(extra)-1, "  {obj name=%s message=%s}",
            (nm != NULL && nm->type == V_STRING) ? var_get_str(nm) : "-",
            (ms != NULL && ms->type == V_STRING) ? var_get_str(ms) : "-");
        mstr_append(line, extra);
    } else if(a0 != NULL) {
        char extra[64] = {0};
        snprintf(extra, sizeof(extra)-1, "  {type=%u}", (unsigned)a0->type);
        mstr_append(line, extra);
        /* DIAG (temp): a bare number passed to console.error - dump the VM
         * call chain so the calling site can be identified. */
        if(a0->type == V_INT) {
            char hb[96] = {0};
            snprintf(hb, sizeof(hb)-1, "[cerrdbg] int=%d scope_top=%d run_scope_base=%d pc=%u\n",
                (int)var_get_int(a0), (int)vm->scope_stack_top, (int)vm->run_scope_base, (unsigned)vm->pc);
            if(_platform_out != NULL) _platform_out(hb);
            if(getenv("MARIO_CERRBC") != NULL) {
                void bc_dump_window(bytecode_t* bc, PC center, PC radius);
                bc_dump_window(&vm->bc, vm->pc, 30);
            }
            scope_t* dsc = (vm->scope_stack_top > 0) ? vm->scope_stack[vm->scope_stack_top - 1] : NULL;
            int dd = 0;
            while(dsc != NULL && dd < 24) {
                char fb[128] = {0};
                snprintf(fb, sizeof(fb)-1,
                    "[cerrdbg]   sc[%d] func=%d block=%d try=%d loop=%d pc=%u func_pc=%u\n",
                    dd, (int)dsc->is_func, (int)dsc->is_block, (int)dsc->is_try, (int)dsc->is_loop,
                    (unsigned)dsc->pc, (dsc->func != NULL ? (unsigned)dsc->func->pc : 0u));
                if(_platform_out != NULL) _platform_out(fb);
                dsc = dsc->prev;
                dd++;
            }
        }
    }
    mstr_add(line, '\n');
    if(_platform_out != NULL) _platform_out(line->cstr);
    mstr_free(line);
    mstr_free(msg);
    return NULL;
}
static var_t* native_console_info(vm_t* vm, var_t* env, void* data)  { (void)vm; (void)data; console_emit("[info] ", env);  return NULL; }
static var_t* native_console_debug(vm_t* vm, var_t* env, void* data) { (void)vm; (void)data; console_emit("[debug] ", env); return NULL; }
static var_t* native_console_trace(vm_t* vm, var_t* env, void* data) { (void)vm; (void)data; console_emit("[trace] ", env); return NULL; }

/* dir(): the engine's var_to_str renders an object as "[object Object]", so
 * structured inspection goes through the JSON serializer instead. */
static var_t* native_console_dir(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* v = js_arg(env, 0);
    mstr_t* out = mstr_new("");
    if(v != NULL && v->type == V_OBJECT)
        var_to_json_str(v, out, 2, false);
    else
        var_to_str(v, out);
    if(_platform_out != NULL) _platform_out(out->cstr);
    if(_platform_out != NULL) _platform_out("\n");
    mstr_free(out);
    return NULL;
}

static var_t* native_console_assert(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    if(js_truthy(js_arg(env, 0))) return NULL;
    /* The first argument is the condition, so the message starts at 1. */
    mstr_t* msg = mstr_new("Assertion failed");
    if(js_arg_count(env) > 1) {
        mstr_t* s = mstr_new("");
        mstr_append(msg, ": ");
        mstr_append(msg, js_arg_cstr(env, 1, s));
        mstr_free(s);
    }
    mstr_add(msg, '\n');
    if(_platform_out != NULL) _platform_out(msg->cstr);
    mstr_free(msg);
    return NULL;
}

static var_t* native_console_clear(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return NULL;   /* no scrollback to clear on a kernel-log console */
}

static var_t* native_console_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return NULL;   /* group()/groupEnd(): indentation only, nothing to do */
}

/* console.count([label]) - the label counters live in a hidden object on the
 * bridge var so they survive across calls without a C-side table. */
static var_t* native_console_count(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL || st->console_counters == NULL) return NULL;
    mstr_t* s = mstr_new("");
    const char* label = (js_arg_count(env) > 0) ? js_arg_cstr(env, 0, s) : "default";
    var_t* cur = get_obj(st->console_counters, label);
    int n = (cur != NULL) ? (int)js_tonum(cur) + 1 : 1;
    var_add(st->console_counters, label, var_new_int(vm, n));
    mstr_t* line = mstr_new("");
    mstr_append(line, label);
    mstr_append(line, ": ");
    mstr_append(line, mstr_from_int(n, 10));
    mstr_add(line, '\n');
    if(_platform_out != NULL) _platform_out(line->cstr);
    mstr_free(line);
    mstr_free(s);
    return NULL;
}

static var_t* native_console_countReset(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL || st->console_counters == NULL) return NULL;
    mstr_t* s = mstr_new("");
    const char* label = (js_arg_count(env) > 0) ? js_arg_cstr(env, 0, s) : "default";
    var_add(st->console_counters, label, var_new_int(vm, 0));
    mstr_free(s);
    return NULL;
}

/* console.time()/timeLog()/timeEnd() */
static var_t* native_console_time(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL || st->console_timers == NULL) return NULL;
    mstr_t* s = mstr_new("");
    const char* label = (js_arg_count(env) > 0) ? js_arg_cstr(env, 0, s) : "default";
    var_add(st->console_timers, label,
            var_new_float64(vm, (double)(js_dom_monotonic_ms() - st->t0_ms)));
    mstr_free(s);
    return NULL;
}

static bool console_time_report(vm_t* vm, var_t* env, const char* suffix, bool clear) {
    js_web_state* st = web_state(vm);
    if(st == NULL || st->console_timers == NULL) return false;
    mstr_t* s = mstr_new("");
    const char* label = (js_arg_count(env) > 0) ? js_arg_cstr(env, 0, s) : "default";
    var_t* t0 = get_obj(st->console_timers, label);
    if(t0 == NULL) { mstr_free(s); return false; }
    double now = (double)(js_dom_monotonic_ms() - st->t0_ms);
    double elapsed = now - js_tonum(t0);
    mstr_t* line = mstr_new("");
    mstr_append(line, label);
    mstr_append(line, suffix);
    mstr_append(line, mstr_from_float64(elapsed));
    mstr_append(line, "ms\n");
    if(_platform_out != NULL) _platform_out(line->cstr);
    mstr_free(line);
    if(clear) var_add(st->console_timers, label, var_new_float64(vm, now));
    mstr_free(s);
    return true;
}

static var_t* native_console_timeLog(vm_t* vm, var_t* env, void* data) {
    (void)data;
    console_time_report(vm, env, ": ", false);
    return NULL;
}
static var_t* native_console_timeEnd(vm_t* vm, var_t* env, void* data) {
    (void)data;
    console_time_report(vm, env, ": ", true);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Web Storage (localStorage / sessionStorage)                        */
/*                                                                    */
/* Entries are kept as {k,v} objects inside a hidden array on the      */
/* Storage instance. An array (rather than a plain object) keeps        */
/* insertion order - which key(i)/length depend on - and needs no hash    */
/* iteration API. Persistence goes through the embedder as a            */
/* length-prefixed blob, so values may contain any byte.                */
/* ------------------------------------------------------------------ */

static var_t* storage_items(var_t* self) {
    if(self == NULL) return NULL;
    var_t* items = get_obj(self, STORAGE_ITEMS);
    return (items != NULL && items->is_array) ? items : NULL;
}

static int storage_find(var_t* items, const char* key) {
    if(items == NULL || key == NULL) return -1;
    int n = (int)var_array_size(items);
    for(int i = 0; i < n; ++i) {
        node_t* nd = var_array_get(items, i);
        if(nd == NULL || nd->var == NULL) continue;
        var_t* k = get_obj(nd->var, STORAGE_KEY);
        if(k != NULL && k->type == V_STRING) {
            const char* ks = var_get_str(k);
            if(ks != NULL && strcmp(ks, key) == 0) return i;
        }
    }
    return -1;
}

static var_t* storage_entry_at(var_t* items, int i) {
    if(items == NULL || i < 0) return NULL;
    node_t* nd = var_array_get(items, i);
    return (nd != NULL) ? nd->var : NULL;
}

/* Which of the two stores `self` is, so a mutation can be persisted to the
 * right backing store. */
static bool storage_is_session(vm_t* vm, var_t* self) {
    js_web_state* st = web_state(vm);
    return (st != NULL && st->storage_session != NULL && self == st->storage_session);
}

static void storage_persist(vm_t* vm, var_t* self) {
    js_web_state* st = web_state(vm);
    if(st == NULL || st->cb.storage_save == NULL) return;
    bool session = storage_is_session(vm, self);
    char* blob = js_web_storage_dump(vm, session);
    if(blob != NULL) {
        st->cb.storage_save(web_ctx(vm), session, blob);
        mario_free(blob);
    }
}

static var_t* native_storage_getItem(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* items = storage_items(js_this(env));
    mstr_t* s = mstr_new("");
    const char* key = js_arg_cstr(env, 0, s);
    int i = storage_find(items, key);
    mstr_free(s);
    if(i < 0) return var_new_null(vm);
    var_t* v = get_obj(storage_entry_at(items, i), STORAGE_VAL);
    return (v != NULL) ? v : var_new_null(vm);
}

static var_t* native_storage_setItem(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* items = storage_items(self);
    if(items == NULL) return NULL;
    mstr_t* ks = mstr_new("");
    mstr_t* vs = mstr_new("");
    const char* key = js_arg_cstr(env, 0, ks);
    const char* val = js_arg_cstr(env, 1, vs);
    int i = storage_find(items, key);
    if(i < 0) {
        var_t* entry = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(entry, STORAGE_KEY, var_new_str(vm, key));
        var_add(entry, STORAGE_VAL, var_new_str(vm, val));
        var_array_add(items, entry);
    }
    else {
        var_add(storage_entry_at(items, i), STORAGE_VAL, var_new_str(vm, val));
    }
    mstr_free(ks);
    mstr_free(vs);
    storage_persist(vm, self);
    return NULL;
}

static var_t* native_storage_removeItem(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* items = storage_items(self);
    mstr_t* s = mstr_new("");
    const char* key = js_arg_cstr(env, 0, s);
    int i = storage_find(items, key);
    mstr_free(s);
    if(i < 0) return NULL;
    var_array_del(items, i);
    storage_persist(vm, self);
    return NULL;
}

static var_t* native_storage_clear(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* items = storage_items(self);
    if(items != NULL) {
        /* Remove from the back so the shifting indices stay valid. */
        for(int i = (int)var_array_size(items) - 1; i >= 0; --i)
            var_array_del(items, i);
    }
    storage_persist(vm, self);
    return NULL;
}

static var_t* native_storage_key(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* items = storage_items(js_this(env));
    int i = js_arg_int(env, 0);
    var_t* entry = storage_entry_at(items, i);
    if(entry == NULL) return var_new_null(vm);
    var_t* k = get_obj(entry, STORAGE_KEY);
    return (k != NULL) ? k : var_new_null(vm);
}

static var_t* native_storage_get_length(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* items = storage_items(js_this(env));
    return var_new_int(vm, (items != NULL) ? (int)var_array_size(items) : 0);
}

char* js_web_storage_dump(vm_t* vm, bool session) {
    js_web_state* st = web_state(vm);
    mstr_t* out = mstr_new("");
    var_t* items = NULL;
    if(st != NULL)
        items = storage_items(session ? st->storage_session : st->storage_local);
    if(items != NULL) {
        int n = (int)var_array_size(items);
        for(int i = 0; i < n; ++i) {
            var_t* e = storage_entry_at(items, i);
            if(e == NULL) continue;
            var_t* k = get_obj(e, STORAGE_KEY);
            var_t* v = get_obj(e, STORAGE_VAL);
            const char* ks = (k != NULL) ? var_get_str(k) : NULL;
            const char* vs = (v != NULL) ? var_get_str(v) : NULL;
            if(ks == NULL) ks = "";
            if(vs == NULL) vs = "";
            uint32_t kl = (uint32_t)strlen(ks), vl = (uint32_t)strlen(vs);
            mstr_add_int(out, (int)kl, 10); mstr_add(out, ':');
            js_mstr_append(out, ks, kl);
            mstr_add_int(out, (int)vl, 10); mstr_add(out, ':');
            js_mstr_append(out, vs, vl);
        }
    }
    char* r = js_strdup(out->cstr);
    mstr_free(out);
    return (r != NULL) ? r : js_strdup("");
}

void js_web_storage_restore(vm_t* vm, bool session, const char* blob) {
    js_web_state* st = web_state(vm);
    if(st == NULL) return;
    var_t* store = session ? st->storage_session : st->storage_local;
    var_t* items = storage_items(store);
    if(items == NULL) return;
    for(int i = (int)var_array_size(items) - 1; i >= 0; --i)
        var_array_del(items, i);
    if(blob == NULL) return;

    const char* p = blob;
    while(*p != 0) {
        /* "<klen>:<key><vlen>:<value>" - bail out on anything malformed so a
         * truncated blob can never feed a bogus length into memcpy. */
        char* end = NULL;
        long kl = strtol(p, &end, 10);
        if(end == p || *end != ':' || kl < 0) break;
        const char* key = end + 1;
        p = key + kl;
        long vl = strtol(p, &end, 10);
        if(end == p || *end != ':' || vl < 0) break;
        const char* val = end + 1;
        if(*val == 0 && vl > 0) break;
        var_t* entry = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(entry, STORAGE_KEY, var_new_str2(vm, key, (uint32_t)kl));
        var_add(entry, STORAGE_VAL, var_new_str2(vm, val, (uint32_t)vl));
        var_array_add(items, entry);
        p = val + vl;
    }
}

var_t* js_web_storage(vm_t* vm, bool session) {
    js_web_state* st = web_state(vm);
    if(st == NULL) return var_new_null(vm);
    var_t* s = session ? st->storage_session : st->storage_local;
    return (s != NULL) ? s : var_new_null(vm);
}

/* ------------------------------------------------------------------ */
/* location                                                           */
/* ------------------------------------------------------------------ */

/* 0 href, 1 protocol, 2 host, 3 hostname, 4 port, 5 pathname, 6 search,
 * 7 hash, 8 origin. Every one re-reads the document URL, so a navigation
 * that happened outside the VM is reflected without any cache to invalidate. */
static var_t* loc_get(vm_t* vm, var_t* env, void* data) {
    (void)env;
    int which = (int)(intptr_t)data;
    char* url = web_current_url(vm);
    js_url_t u;
    url_parse(url, &u);
    const char* r = "";
    switch(which) {
        case 0:  r = url;        break;
        case 1:  r = u.protocol; break;
        case 2:  r = u.host;     break;
        case 3:  r = u.hostname; break;
        case 4:  r = u.port;     break;
        case 5:  r = u.pathname; break;
        case 6:  r = u.search;   break;
        case 7:  r = u.hash;     break;
        default: r = u.origin;   break;
    }
    var_t* out = var_new_str(vm, (r != NULL) ? r : "");
    url_free(&u);
    mario_free(url);
    return out;
}

/* window.isSecureContext: true for potentially-trustworthy schemes (https and
 * file/localhost), false otherwise. A live getter, not a snapshot: the page
 * URL is only known after navigation begins, and anti-bot code cross-checks
 * it against location.protocol - a hard-coded false on an https page is an
 * immediate inconsistency tell. */
static var_t* win_secure_get(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    char* url = web_current_url(vm);
    bool secure = false;
    if(url != NULL) {
        js_url_t u;
        url_parse(url, &u);
        secure = (u.protocol != NULL &&
                  (strcmp(u.protocol, "https:") == 0 ||
                   strcmp(u.protocol, "wss:") == 0 ||
                   strcmp(u.protocol, "file:") == 0 ||
                   strcmp(u.protocol, "about:") == 0));
        url_free(&u);
        mario_free(url);
    }
    return var_new_bool(vm, secure);
}

static void web_navigate(vm_t* vm, const char* url) {
    js_web_state* st = web_state(vm);
    if(st == NULL || url == NULL || url[0] == 0) return;
    if(st->cb.navigate != NULL) st->cb.navigate(web_ctx(vm), url);
}

/* history.pushState/replaceState URL adoption: updates the URL location.*
 * reports WITHOUT navigating (no refetch, no document teardown). Falls back
 * to a no-op when the embedder provides no soft-update hook. */
static void web_update_url(vm_t* vm, const char* url) {
    js_web_state* st = web_state(vm);
    if(st == NULL || url == NULL || url[0] == 0) return;
    if(st->cb.update_url != NULL) st->cb.update_url(web_ctx(vm), url);
}

static var_t* loc_set_href(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* s = mstr_new("");
    web_navigate(vm, js_arg_cstr(env, 0, s));
    mstr_free(s);
    return NULL;
}

/* location.hash / search / pathname setters splice the new part into the
 * current URL, which is what a browser does before it navigates. */
static var_t* loc_set_part(vm_t* vm, var_t* env, void* data) {
    int which = (int)(intptr_t)data;
    mstr_t* s = mstr_new("");
    const char* v = js_arg_cstr(env, 0, s);
    char* url = web_current_url(vm);
    js_url_t u;
    url_parse(url, &u);

    mstr_t* nu = mstr_new("");
    if(u.protocol[0] != 0) { mstr_append(nu, u.protocol); mstr_append(nu, "//"); }
    mstr_append(nu, u.host);

    const char* pathname = u.pathname;
    const char* search   = u.search;
    const char* hash     = u.hash;
    mstr_t* pbuf = mstr_new("");
    mstr_t* sbuf = mstr_new("");
    mstr_t* hbuf = mstr_new("");
    if(which == 5) { mstr_append(pbuf, v); pathname = pbuf->cstr; }
    if(which == 6) {
        mstr_append(sbuf, (v[0] == '?' || v[0] == 0) ? v : "?");
        if(v[0] != '?' && v[0] != 0) mstr_append(sbuf, v);
        search = sbuf->cstr;
    }
    if(which == 7) {
        mstr_append(hbuf, (v[0] == '#' || v[0] == 0) ? v : "#");
        if(v[0] != '#' && v[0] != 0) mstr_append(hbuf, v);
        hash = hbuf->cstr;
    }
    mstr_append(nu, pathname);
    mstr_append(nu, search);
    mstr_append(nu, hash);

    web_navigate(vm, nu->cstr);
    mstr_free(hbuf);
    mstr_free(sbuf);
    mstr_free(pbuf);
    mstr_free(nu);
    url_free(&u);
    mario_free(url);
    mstr_free(s);
    return NULL;
}

static var_t* native_loc_assign(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* s = mstr_new("");
    web_navigate(vm, js_arg_cstr(env, 0, s));
    mstr_free(s);
    return NULL;
}

static var_t* native_loc_reload(vm_t* vm, var_t* env, void* data) {
    (void)data; (void)env;
    js_web_state* st = web_state(vm);
    if(st == NULL) return NULL;
    if(st->cb.reload != NULL) st->cb.reload(web_ctx(vm));
    else {
        char* url = web_current_url(vm);
        web_navigate(vm, url);
        mario_free(url);
    }
    return NULL;
}

static var_t* native_loc_toString(vm_t* vm, var_t* env, void* data) {
    return loc_get(vm, env, (void*)(intptr_t)0);
}

/* ------------------------------------------------------------------ */
/* history                                                            */
/* ------------------------------------------------------------------ */

static var_t* native_history_get_length(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL || st->cb.history_length == NULL) return var_new_int(vm, 1);
    int n = st->cb.history_length(web_ctx(vm));
    return var_new_int(vm, (n > 0) ? n : 1);
}

static var_t* native_history_get_state(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL || st->history_state == NULL) return var_new_null(vm);
    return st->history_state;
}

static var_t* native_history_back(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    if(st != NULL && st->cb.history_back != NULL) st->cb.history_back(web_ctx(vm));
    return NULL;
}

static var_t* native_history_forward(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    if(st != NULL && st->cb.history_forward != NULL) st->cb.history_forward(web_ctx(vm));
    return NULL;
}

static var_t* native_history_go(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL) return NULL;
    int n = js_arg_int(env, 0);
    /* Without a session history stack the only meaningful delta is -1/+1. */
    if(n < 0 && st->cb.history_back != NULL) st->cb.history_back(web_ctx(vm));
    else if(n > 0 && st->cb.history_forward != NULL) st->cb.history_forward(web_ctx(vm));
    return NULL;
}

/* pushState/replaceState cannot create a real session-history entry here, but
 * they must at least remember the state object and drive the navigation, so
 * single-page apps that route through history keep working. */
static var_t* native_history_pushState(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL) return NULL;
    var_t* state = js_arg(env, 0);
    /* Root the payload on the rooted bridge var, exactly like @@counters and
     * @@local: var_add on the existing key node_replace()s it, taking a ref on
     * the new state and releasing the previous one. The payload is otherwise
     * held only by the call's args, so the next gc would sweep it and leave
     * st->history_state dangling - the recycled (zeroed) var then faults in
     * hash_map_add/hash_map_get on the next state access. */
    var_t* bridge = var_find_own_member_var(vm->root, WEB_BRIDGE_KEY);
    if(bridge != NULL)
        var_add(bridge, "@@state", (state != NULL) ? state : var_new_null(vm));
    st->history_state = state;
    mstr_t* s = mstr_new("");
    const char* url = (js_arg_count(env) > 2) ? js_arg_cstr(env, 2, s) : "";
    if(url[0] != 0) web_update_url(vm, url);
    mstr_free(s);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* navigator / screen                                                 */
/* ------------------------------------------------------------------ */

/* 0 userAgent, 1 appVersion, 2 platform, 3 language, 4 vendor, 5 product,
 * 6 appCodeName, 7 appName, 8 productSub, 9 doNotTrack */
static var_t* nav_get(vm_t* vm, var_t* env, void* data) {
    (void)env;
    int which = (int)(intptr_t)data;
    js_web_state* st = web_state(vm);
    void* ctx = web_ctx(vm);
    char* owned = NULL;
    const char* r = "";

    switch(which) {
        case 0:
            if(st != NULL && st->cb.get_user_agent != NULL) owned = st->cb.get_user_agent(ctx);
            r = (owned != NULL && owned[0] != 0) ? owned : DEFAULT_UA;
            break;
        case 1: {
            /* appVersion is the UA with the leading "Mozilla/" token dropped,
             * exactly as Chrome reports it. */
            if(st != NULL && st->cb.get_user_agent != NULL) owned = st->cb.get_user_agent(ctx);
            r = (owned != NULL && owned[0] != 0) ? owned : DEFAULT_UA;
            if(strncmp(r, "Mozilla/", 8) == 0) r += 8;
            break;
        }
        case 2:
            if(st != NULL && st->cb.get_platform != NULL) owned = st->cb.get_platform(ctx);
            r = (owned != NULL && owned[0] != 0) ? owned : DEFAULT_PLATFORM;
            break;
        case 3:
            if(st != NULL && st->cb.get_language != NULL) owned = st->cb.get_language(ctx);
            r = (owned != NULL && owned[0] != 0) ? owned : DEFAULT_LANG;
            break;
        case 4:  r = "Google Inc.";      break;   /* vendor: Chrome reports this */
        case 5:  r = "Gecko";              break;
        case 6:  r = "Mozilla";            break;
        case 7:  r = "Netscape";           break;
        case 8:  r = "20030107";           break;
        default: r = "";                   break;   /* doNotTrack: unset */
    }
    var_t* out = var_new_str(vm, r);
    if(owned != NULL) mario_free(owned);
    return out;
}

/* Integer navigator/screen facts. 0 hardwareConcurrency, 1 maxTouchPoints,
 * 2 deviceMemory, 3 screen.width, 4 screen.height, 5 availWidth,
 * 6 availHeight, 7 colorDepth, 8 pixelDepth */
static var_t* metric_get(vm_t* vm, var_t* env, void* data) {
    (void)env;
    int which = (int)(intptr_t)data;
    js_web_state* st = web_state(vm);
    void* ctx = web_ctx(vm);
    int w = 0, h = 0, depth = 0;

    switch(which) {
        case 0: {                       /* hardwareConcurrency: report the real
                                         * core count. A single-core value is a
                                         * classic headless/bot tell that bot
                                         * detectors (e.g. taobao baxia) probe. */
            int n = 0;
#ifdef WEB_HAVE_UNISTD
#  ifdef _SC_NPROCESSORS_ONLN
            long sc = sysconf(_SC_NPROCESSORS_ONLN);
            if(sc > 0) n = (int)sc;
#  endif
#endif
            if(n <= 0) n = 8;
            return var_new_int(vm, n);
        }
        case 1:  return var_new_int(vm, 0);      /* no touch device hook */
        case 2:  return var_new_int(vm, 8);      /* deviceMemory: 8 GiB, the
                                                  * Chrome desktop default. 0 is
                                                  * another headless tell. */
        default: break;
    }
    if(st != NULL && st->cb.get_screen != NULL) st->cb.get_screen(ctx, &w, &h, &depth);
    if(w <= 0 || h <= 0) {
        /* No screen hook: fall back to the viewport so media queries and
         * layout maths still have something sane to work with. */
        int vw = 0, vh = 0;
        if(st != NULL && st->cb.get_viewport != NULL) st->cb.get_viewport(ctx, &vw, &vh);
        if(w <= 0) w = vw;
        if(h <= 0) h = vh;
    }
    if(depth <= 0) depth = 32;
    switch(which) {
        case 3:  return var_new_int(vm, w);
        case 4:  return var_new_int(vm, h);
        case 5:  return var_new_int(vm, w);
        case 6:  return var_new_int(vm, h);
        case 7:  return var_new_int(vm, depth);
        default: return var_new_int(vm, depth);
    }
}

static var_t* nav_javaEnabled(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return var_new_bool(vm, false);
}
static var_t* nav_sendBeacon(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return var_new_bool(vm, false);   /* no beacon transport */
}
static var_t* nav_vibrate(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return var_new_bool(vm, false);
}

/* navigator.languages is an array; build it fresh so a page mutating it
 * cannot corrupt anything persistent. */
static var_t* nav_get_languages(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    char* lang = (st != NULL && st->cb.get_language != NULL)
               ? st->cb.get_language(web_ctx(vm)) : NULL;
    var_t* arr = var_new_array(vm);
    /* Protect the array while its only reference is this C frame. */
    vm->gc.gc_defer++;
    var_array_add(arr, var_new_str(vm, (lang != NULL && lang[0] != 0) ? lang : DEFAULT_LANG));
    if(lang != NULL) {
        /* Report the bare language too, as browsers do ("en-US", "en"). */
        const char* dash = strchr(lang, '-');
        if(dash != NULL && dash != lang)
            var_array_add(arr, var_new_str2(vm, lang, (uint32_t)(dash - lang)));
        mario_free(lang);
    }
    vm->gc.gc_defer--;
    return arr;
}

static var_t* nav_get_bool(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    /* Both navigator.onLine (which==0) and navigator.cookieEnabled (which==1)
     * report true in a working embedder: the network stack is up and the cookie
     * jar accepts reads/writes (document.cookie round-trips csrftoken). The old
     * `which == 0` returned true for onLine but FALSE for cookieEnabled, so
     * cookie-gated apps (pinterest.com renders an "enable cookies" wall when
     * navigator.cookieEnabled is false) refused to boot even though cookies
     * actually worked. */
    return var_new_bool(vm, true);
}

/* navigator.plugins / navigator.mimeTypes: Chrome desktop exposes five PDF
 * plugins and two matching mime types. An empty (or missing) PluginArray is one
 * of the most reliable headless-browser tells, so bot detectors read
 * navigator.plugins.length very early when fingerprinting. Built fresh per
 * access, like navigator.languages. */
static const char* const kPdfPluginNames[] = {
    "PDF Viewer", "Chrome PDF Viewer", "Chromium PDF Viewer",
    "Microsoft Edge PDF Viewer", "WebKit built-in PDF"
};

/* PluginArray/MimeTypeArray item(i): this[i]. */
static var_t* nav_al_item(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return var_new_null(vm);
    int i = js_arg_int(env, 0);
    if(i < 0 || i >= (int)var_array_size(self)) return var_new_null(vm);
    var_t* e = var_array_get_var(self, i);
    return (e != NULL) ? e : var_new_null(vm);
}

/* namedItem(key): scan a member ("name" for plugins, "type" for mimeTypes);
 * the member name comes from `data` so one native serves both array kinds. */
static var_t* nav_al_namedItem(vm_t* vm, var_t* env, void* data) {
    const char* key = (const char*)data;
    var_t* self = js_this(env);
    if(self == NULL || key == NULL) return var_new_null(vm);
    mstr_t* s = mstr_new("");
    const char* want = js_arg_cstr(env, 0, s);
    uint32_t n = var_array_size(self);
    var_t* hit = var_new_null(vm);
    for(uint32_t i = 0; i < n; ++i) {
        var_t* e = var_array_get_var(self, (int32_t)i);
        if(e == NULL) continue;
        var_t* kv = var_find_member_var(e, key);
        const char* ks = (kv != NULL) ? var_get_str(kv) : NULL;
        if(ks != NULL && want != NULL && strcmp(ks, want) == 0) { hit = e; break; }
    }
    mstr_free(s);
    return hit;
}

static var_t* nav_get_plugins(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* arr = var_new_array(vm);
    vm->gc.gc_defer++;
    for(int i = 0; i < (int)(sizeof(kPdfPluginNames) / sizeof(kPdfPluginNames[0])); ++i) {
        var_t* p = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(p, "name",        var_new_str(vm, kPdfPluginNames[i]));
        var_add(p, "description", var_new_str(vm, "Portable Document Format"));
        var_add(p, "filename",    var_new_str(vm, "internal-pdf-viewer"));
        var_add(p, "length",      var_new_int(vm, 1));
        var_array_add(arr, p);
    }
    vm_reg_native_on(vm, arr, "item(i)",      nav_al_item,      NULL);
    vm_reg_native_on(vm, arr, "namedItem(n)", nav_al_namedItem, (void*)"name");
    vm->gc.gc_defer--;
    return arr;
}

static var_t* nav_get_mimeTypes(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    static const char* const kTypes[] = { "application/pdf", "text/pdf" };
    var_t* arr = var_new_array(vm);
    vm->gc.gc_defer++;
    for(int i = 0; i < 2; ++i) {
        var_t* m = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(m, "type",        var_new_str(vm, kTypes[i]));
        var_add(m, "description", var_new_str(vm, "Portable Document Format"));
        var_add(m, "suffixes",    var_new_str(vm, "pdf"));
        var_array_add(arr, m);
    }
    vm_reg_native_on(vm, arr, "item(i)",      nav_al_item,      NULL);
    vm_reg_native_on(vm, arr, "namedItem(n)", nav_al_namedItem, (void*)"type");
    vm->gc.gc_defer--;
    return arr;
}

/* navigator.connection: a minimal NetworkInformation. Capability probes read
 * it to confirm a real desktop browser; the values are the Chrome-on-wifi
 * defaults. */
static var_t* nav_get_connection(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* o = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_add(o, "effectiveType",     var_new_str(vm, "4g"));
    var_add(o, "rtt",               var_new_int(vm, 50));
    var_add(o, "downlink",          var_new_float(vm, 10.0f));
    var_add(o, "saveData",          var_new_bool(vm, false));
    var_add(o, "type",              var_new_str(vm, "wifi"));
    vm->gc.gc_defer--;
    return o;
}

/* navigator.userAgentData: the Chromium client-hints object. Analytics and
 * bot-detection code reads `navigator.userAgentData.brands` and calls
 * getHighEntropyValues(); leaving it undefined makes the engine look like a
 * pre-Chromium browser and can flip a page onto a degraded path. The brand
 * version is taken from the reported UA so the two never disagree.
 * web_promise() is defined further down (Promise.resolve/reject helper). */
static var_t* web_promise(vm_t* vm, const char* which, var_t* value);

static void ua_brand_list(vm_t* vm, var_t* arr, const char* ver) {
    vm->gc.gc_defer++;
    for(int i = 0; i < 3; ++i) {
        var_t* b = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(b, "brand", var_new_str(vm,
                (i == 0) ? "Not-A.Brand" : ((i == 1) ? "Google Chrome" : "Chromium")));
        /* Match the current Chrome reference's low-entropy brand list. */
        char v[32];
        if(i != 0) snprintf(v, sizeof(v), "%s.0.0", ver);
        else       snprintf(v, sizeof(v), "99.0.0");
        var_add(b, "version", var_new_str(vm, v));
        var_array_add(arr, b);
    }
    vm->gc.gc_defer--;
}

static void ua_major(char* out, size_t cap, const char* ua) {
    const char* p = (ua != NULL) ? strstr(ua, "Chrome/") : NULL;
    size_t n = 0;
    if(p != NULL) {
        p += 7;
        while(*p >= '0' && *p <= '9' && n + 1 < cap) out[n++] = *p++;
    }
    if(n == 0 && cap >= 4) { out[n++] = '1'; out[n++] = '5'; out[n++] = '7'; }
    out[n] = 0;
}

/* The high-entropy value object (an owned var). `full` decides between the
 * low-entropy set every browser exposes and the getHighEntropyValues() one. */
static var_t* nav_ua_values(vm_t* vm, int full) {
    js_web_state* st = web_state(vm);
    void* ctx = web_ctx(vm);
    char* owned = (st != NULL && st->cb.get_user_agent != NULL) ? st->cb.get_user_agent(ctx) : NULL;
    char* plat  = (full && st != NULL && st->cb.get_platform != NULL) ? st->cb.get_platform(ctx) : NULL;
    char* lang  = (full && st != NULL && st->cb.get_language != NULL) ? st->cb.get_language(ctx) : NULL;
    char major[16];
    ua_major(major, sizeof(major), (owned != NULL && owned[0] != 0) ? owned : DEFAULT_UA);

    var_t* o = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_t* brands = var_new_array(vm);
    ua_brand_list(vm, brands, major);
    var_add(o, "brands", brands);
    var_add(o, "mobile", var_new_bool(vm, false));
    var_add(o, "platform", var_new_str(vm,
            (plat != NULL && plat[0] != 0) ? plat : DEFAULT_UA_PLATFORM));
    if(full) {
        var_t* full_list = var_new_array(vm);
        ua_brand_list(vm, full_list, major);
        var_add(o, "architecture",    var_new_str(vm, "x86"));
        var_add(o, "bitness",         var_new_str(vm, "64"));
        var_add(o, "model",           var_new_str(vm, ""));
        var_add(o, "platformVersion", var_new_str(vm, "15.5.0"));
        var_add(o, "uaFullVersion",   var_new_str(vm, major));
        var_add(o, "fullVersionList", full_list);
        var_add(o, "wow64",           var_new_bool(vm, false));
        var_t* lv = var_new_array(vm);
        var_array_add(lv, var_new_str(vm, (lang != NULL && lang[0] != 0) ? lang : DEFAULT_LANG));
        var_add(o, "languages", lv);
    }
    vm->gc.gc_defer--;
    if(owned != NULL) mario_free(owned);
    if(plat  != NULL) mario_free(plat);
    if(lang  != NULL) mario_free(lang);
    return o;
}

static var_t* nav_ua_getHighEntropyValues(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* o = nav_ua_values(vm, 1);
    var_t* p = web_promise(vm, "resolve", o);
    return (p != NULL) ? p : o;   /* no Promise in the engine: hand back the value */
}

static var_t* nav_ua_toJSON(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    return nav_ua_values(vm, 1);
}

static var_t* nav_get_userAgentData(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* o = nav_ua_values(vm, 0);
    vm->gc.gc_defer++;
    vm_reg_native_on(vm, o, "getHighEntropyValues(h)", nav_ua_getHighEntropyValues, NULL);
    vm_reg_native_on(vm, o, "toJSON()",                nav_ua_toJSON,               NULL);
    vm->gc.gc_defer--;
    return o;
}

static var_t* screen_get_orientation(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* o = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_add(o, "type", var_new_str(vm, "landscape-primary"));
    var_add(o, "angle", var_new_int(vm, 0));
    vm->gc.gc_defer--;
    return o;
}

/* ------------------------------------------------------------------ */
/* performance                                                        */
/* ------------------------------------------------------------------ */

static var_t* perf_now(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    int64_t t0 = (st != NULL) ? st->t0_ms : 0;
    return var_new_float64(vm, (double)(js_dom_monotonic_ms() - t0));
}

static var_t* perf_timeOrigin_get(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    /* Wall-clock ms of VM creation: timeOrigin + now() has to line up with
     * Date.now(), so derive it from the same monotonic reading. */
    int64_t mono = js_dom_monotonic_ms();
    int64_t t0 = (st != NULL) ? st->t0_ms : mono;
    return var_new_float64(vm, (double)(js_dom_wall_ms() - (mono - t0)));
}

static var_t* perf_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return NULL;   /* mark/measure/clearMarks: no timeline is kept */
}

/* performance.getEntries*(): no timeline is kept; hand back an empty list so
 * instrumentation that filters entry types does not throw. */
static var_t* perf_entries_empty(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    return var_new_array(vm);
}

/* ---- PerformanceObserver ----
 * Bundles read the static `supportedEntryTypes` array during chunk eval (e.g.
 * `PerformanceObserver.supportedEntryTypes.includes("soft-navigation")`). With
 * the global absent the member access lands on an empty object, `.includes`
 * throws, and webpack's chunk-eval wrapper rethrows it - rejecting the chunk
 * promise and silently stalling the whole bootstrap. Provide the class with a
 * real entry-type array; no observation is performed (callbacks never fire). */
static var_t* perfobs_supported_types(vm_t* vm) {
    static const char* const types[] = {"mark", "measure", "navigation", "resource",
                                        "paint", "longtask", "event", "first-input",
                                        "layout-shift", "largest-contentful-paint",
                                        "soft-navigation"};
    var_t* arr = var_new_array(vm);
    vm->gc.gc_defer++;
    for(unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        var_array_add(arr, var_new_str(vm, types[i]));
    vm->gc.gc_defer--;
    return arr;
}

static var_t* native_perfobs_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* obj = var_new_obj(vm, get_obj(env, THIS), NULL, NULL);
    /* Park the callback in a hidden member so takeRecords/observe stay inert. */
    node_t* n = var_add(obj, "@@cb", get_func_arg(env, 0));
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    return obj;
}

static var_t* native_perfobs_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return NULL;   /* observe/disconnect: no timeline is kept */
}

static var_t* native_perfobs_takeRecords(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    return var_new_array(vm);
}

static var_t* native_perfobs_supported(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    return perfobs_supported_types(vm);
}

/* ------------------------------------------------------------------ */
/* Element argument helper                                            */
/*                                                                    */
/* The DOM bridge keeps element_arg() private, so this repeats its two */
/* checks against the public class lookup: reject anything that is not */
/* an object, then reject anything that is not an Element wrapper.     */
/* ------------------------------------------------------------------ */

static js_element_t web_element_arg(vm_t* vm, var_t* v) {
    if(v == NULL || v->type != V_OBJECT || v->is_func) return NULL;
    var_t* cls = js_dom_element_class(vm);
    if(cls != NULL && !var_instanceof(v, cls)) return NULL;
    return (js_element_t)v->value;
}

/* ToNumber then to int, with the non-finite and out-of-range cases clamped
 * rather than invoking C's undefined float->int conversion. */
static int js_toint(var_t* v) {
    double d = js_tonum(v);
    if(d != d) return 0;
    if(d >= 2147483647.0)  return 2147483647;
    if(d <= -2147483648.0) return -2147483648;
    return (int)d;
}

/* ------------------------------------------------------------------ */
/* window metrics / scrolling / dialogs                               */
/* ------------------------------------------------------------------ */

static void web_viewport(vm_t* vm, int* w, int* h) {
    js_web_state* st = web_state(vm);
    *w = 0; *h = 0;
    if(st != NULL && st->cb.get_viewport != NULL) st->cb.get_viewport(web_ctx(vm), w, h);
}

/* 0 = dark, 1 = light (the litehtml media_features encoding). Must agree with
 * the CSS side: a page that picks its theme through matchMedia while its
 * stylesheets gate on the media query paints a mismatched pair otherwise. */
static int web_color_scheme(vm_t* vm) {
    js_web_state* st = web_state(vm);
    if(st != NULL && st->cb.get_color_scheme != NULL)
        return st->cb.get_color_scheme(web_ctx(vm));
    return 1;   /* no hook: light, the CSS-side default */
}

/* Device pixels per CSS pixel. Must agree with the CSS side
 * (media_features.resolution / 96): a page that gates retina assets on
 * matchMedia while its <img srcset> selection reads the media features
 * would otherwise fetch two different densities. */
static float web_dpr(vm_t* vm) {
    js_web_state* st = web_state(vm);
    if(st != NULL && st->cb.get_dpr != NULL) {
        float r = st->cb.get_dpr(web_ctx(vm));
        if(r >= 0.5f && r <= 8.0f) return r;
    }
    return 1.0f;   /* no hook: 1 CSS px == 1 device px */
}

static void web_scroll_pos(vm_t* vm, int* x, int* y) {
    js_web_state* st = web_state(vm);
    *x = 0; *y = 0;
    if(st != NULL && st->cb.get_scroll != NULL) st->cb.get_scroll(web_ctx(vm), x, y);
}

static void web_scroll_to(vm_t* vm, int x, int y) {
    js_web_state* st = web_state(vm);
    if(x < 0) x = 0;
    if(y < 0) y = 0;
    if(st != NULL && st->cb.scroll_to != NULL) st->cb.scroll_to(web_ctx(vm), x, y);
}

/* Index into kWinProps (see the registration loop): 0 innerWidth, 1 innerHeight,
 * 2 outerWidth, 3 outerHeight, 4 screenX, 5 screenY, 6 scrollX, 7 scrollY,
 * 8 pageXOffset, 9 pageYOffset, 10 devicePixelRatio, 11 length.
 * pageXOffset/pageYOffset are the legacy aliases of scrollX/scrollY. The switch
 * MUST stay in lockstep with that list: it once assumed a 10-entry layout
 * (devicePixelRatio at 8, length at 9), so adding pageXOffset/pageYOffset
 * silently shifted devicePixelRatio onto the scroll branch - it read back the
 * scrollY offset (0 at the top of the page). Responsive/retina code and any
 * `devicePixelRatio >= 1` guard then saw 0 and took the wrong branch. */
static var_t* win_metric_get(vm_t* vm, var_t* env, void* data) {
    (void)env;
    int which = (int)(intptr_t)data;
    switch(which) {
        case 4: case 5: return var_new_int(vm, 0);      /* no window-manager hook */
        case 10: return var_new_float(vm, web_dpr(vm)); /* real display density */
        case 11: return var_new_int(vm, 0);             /* no frames, no workers */
        default: break;
    }
    int w = 0, h = 0;
    if(which <= 3) {
        /* No viewport hook: fall back to the screen size, which is what a
         * maximised kiosk browser reports anyway. */
        web_viewport(vm, &w, &h);
        if(w <= 0 || h <= 0) {
            js_web_state* st = web_state(vm);
            int d = 0;
            if(st != NULL && st->cb.get_screen != NULL)
                st->cb.get_screen(web_ctx(vm), &w, &h, &d);
        }
        return var_new_int(vm, (which & 1) ? h : w);
    }
    int sx = 0, sy = 0;
    web_scroll_pos(vm, &sx, &sy);
    /* 6 scrollX, 7 scrollY, 8 pageXOffset, 9 pageYOffset: even index -> X. */
    return var_new_int(vm, (which == 6 || which == 8) ? sx : sy);
}

/* scrollTo()/scrollBy()/scroll() take either (x, y) or one options object -
 * the object form is what current pages emit, so both have to work. */
static void scroll_args(vm_t* vm, var_t* env, int* x, int* y) {
    (void)vm;
    var_t* a0 = js_arg(env, 0);
    if(a0 != NULL && a0->type == V_OBJECT && !a0->is_array && !a0->is_func) {
        var_t* l = get_obj(a0, "left");
        var_t* t = get_obj(a0, "top");
        var_t* ox = get_obj(a0, "x");
        var_t* oy = get_obj(a0, "y");
        *x = js_toint((l != NULL) ? l : ox);
        *y = js_toint((t != NULL) ? t : oy);
        return;
    }
    *x = js_toint(a0);
    *y = js_toint(js_arg(env, 1));
}

static var_t* native_win_scrollTo(vm_t* vm, var_t* env, void* data) {
    (void)data;
    int x = 0, y = 0;
    scroll_args(vm, env, &x, &y);
    web_scroll_to(vm, x, y);
    return NULL;
}

static var_t* native_win_scrollBy(vm_t* vm, var_t* env, void* data) {
    (void)data;
    int dx = 0, dy = 0, cx = 0, cy = 0;
    scroll_args(vm, env, &dx, &dy);
    web_scroll_pos(vm, &cx, &cy);
    web_scroll_to(vm, cx + dx, cy + dy);
    return NULL;
}

/* moveTo/moveBy/resizeTo/resizeBy/close/stop/blur/focus/print: a browser
 * refuses all of these for a script that did not open the window, so the
 * correct behaviour here is to accept the call and do nothing. print() has no
 * output device to talk to. */
static var_t* native_win_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return NULL;
}

/* window.open(url): there is one window, so this navigates it and hands back
 * `window` - callers that only test the return for null keep working. */
static var_t* native_win_open(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    mstr_t* s = mstr_new("");
    const char* url = js_arg_cstr(env, 0, s);
    if(url[0] != 0) web_navigate(vm, url);
    mstr_free(s);
    return (st != NULL && st->window != NULL) ? st->window : var_new_null(vm);
}

static var_t* native_win_confirm(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    mstr_t* s = mstr_new("");
    const char* msg = js_arg_cstr(env, 0, s);
    /* No dialog hook: answer yes. Refusing by default would make every
     * "are you sure?" gate in a page dead-end. */
    bool ok = (st != NULL && st->cb.confirm != NULL) ? st->cb.confirm(web_ctx(vm), msg) : true;
    mstr_free(s);
    return var_new_bool(vm, ok);
}

static var_t* native_win_prompt(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    mstr_t* s = mstr_new("");
    mstr_t* d = mstr_new("");
    const char* msg = js_arg_cstr(env, 0, s);
    const char* def = (js_arg_count(env) > 1) ? js_arg_cstr(env, 1, d) : "";
    char* answer = (st != NULL && st->cb.prompt != NULL)
                 ? st->cb.prompt(web_ctx(vm), msg, def) : NULL;
    mstr_free(d);
    mstr_free(s);
    var_t* r = (answer != NULL) ? var_new_str(vm, answer) : var_new_null(vm);
    if(answer != NULL) mario_free(answer);
    return r;
}

/* getComputedStyle(el) returns the same CSSStyleDeclaration type el.style
 * does; the DOM bridge's el_get_style callback already resolves computed
 * values, so there is nothing extra to do here. The pseudo-element argument
 * is accepted and ignored - ::before/::after have no box to measure. */
static var_t* native_getComputedStyle(vm_t* vm, var_t* env, void* data) {
    (void)data;
    return js_dom_wrap_style(vm, web_element_arg(vm, js_arg(env, 0)));
}

/* ------------------------------------------------------------------ */
/* matchMedia                                                         */
/*                                                                    */
/* Only the subset pages actually feature-test: a media type plus      */
/* "and"-joined (min-width: Npx) / (max-width: Npx) / (width: Npx) /   */
/* (orientation: ...) / (min-height: ...) conditions, comma-separated  */
/* alternatives OR'd together. A condition we cannot parse reports     */
/* false, which sends the page down its fallback path rather than      */
/* throwing.                                                           */
/* ------------------------------------------------------------------ */

static void mq_trim(char* s) {
    char* p = s;
    while(*p == ' ' || *p == '\t') p++;
    if(p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while(n > 0 && (s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = 0;
}

/* `c` points just past '('; the condition text runs to the next ')'. */
static bool mq_cond_match(vm_t* vm, const char* c, int vw, int vh) {
    char buf[128];
    size_t i = 0;
    while(c[i] != 0 && c[i] != ')' && i + 1 < sizeof(buf)) { buf[i] = c[i]; ++i; }
    buf[i] = 0;

    char* colon = strchr(buf, ':');
    if(colon == NULL) return false;   /* boolean context like (color): not modelled */
    *colon = 0;
    char* name = buf;
    char* val  = colon + 1;
    mq_trim(name);
    mq_trim(val);

    /* "640px" -> 640 (strtod stops at the unit suffix); font-relative units
     * resolve against the initial font size exactly like litehtml's stylesheet
     * media queries do (media_range_value multiplies by the container default,
     * 16px here), so "(min-width: 64em)" means 1024px and NOT 64. w3.org's
     * navigation.js flips the mobile hamburger on matchMedia("(min-width:
     * 64em)"); with em read as px it matched at every viewport width, pinning
     * aria-expanded="true" + display:none on the trigger and leaving the
     * horizontal nav unfolded on narrow viewports. */
    char* unit = NULL;
    double dv = strtod(val, &unit);
    if(unit != NULL) {
        while(*unit == ' ' || *unit == '\t') unit++;
        if((unit[0] == 'e' || unit[0] == 'E') && (unit[1] == 'm' || unit[1] == 'M') && unit[2] == 0)
            dv *= 16.0;   /* em  */
        else if((unit[0] == 'r' || unit[0] == 'R') && (unit[1] == 'e' || unit[1] == 'E') &&
                (unit[2] == 'm' || unit[2] == 'M') && unit[3] == 0)
            dv *= 16.0;   /* rem */
    }
    int n = (int)dv;
    if(js_ascii_casecmp(name, "min-width") == 0)  return vw >= n;
    if(js_ascii_casecmp(name, "max-width") == 0)  return vw <= n;
    if(js_ascii_casecmp(name, "width") == 0)      return vw == n;
    if(js_ascii_casecmp(name, "min-height") == 0) return vh >= n;
    if(js_ascii_casecmp(name, "max-height") == 0) return vh <= n;
    if(js_ascii_casecmp(name, "height") == 0)     return vh == n;
    if(js_ascii_casecmp(name, "orientation") == 0)
        return (js_ascii_casecmp(val, "landscape") == 0) ? (vw >= vh) : (vh > vw);
    /* Display density: compare against the real device pixel ratio (the
     * hook the CSS media features read too), not a pinned 1. Fractional
     * ratios (1.25/1.5 Windows scaling) need the double, not the int. */
    {
        float dpr = web_dpr(vm);
        if(js_ascii_casecmp(name, "device-pixel-ratio") == 0)      return (dpr == (float)dv);
        if(js_ascii_casecmp(name, "min-device-pixel-ratio") == 0)  return (dpr >= (float)dv);
        if(js_ascii_casecmp(name, "max-device-pixel-ratio") == 0)  return (dpr <= (float)dv);
        if(js_ascii_casecmp(name, "resolution") == 0 ||
           js_ascii_casecmp(name, "min-resolution") == 0 ||
           js_ascii_casecmp(name, "max-resolution") == 0) {
            /* Normalise the query value to dppx: 1dppx == 1x == 96dpi ==
             * 37.795dpcm, then compare against the device ratio. */
            double q = dv;
            if(unit != NULL) {
                if(js_ascii_casecmp(unit, "dpi") == 0)       q = dv / 96.0;
                else if(js_ascii_casecmp(unit, "dpcm") == 0) q = dv / 2.54 / 96.0;
                /* dppx / x / bare number: already dppx */
            }
            if(js_ascii_casecmp(name, "resolution") == 0)     return (dpr == (float)q);
            if(js_ascii_casecmp(name, "min-resolution") == 0) return (dpr >= (float)q);
            return (dpr <= (float)q);
        }
    }
    /* Interaction media features, pinned like litehtml's media_query: the
     * shell is mouse-driven desktop (fine/hover/browser). w3.org gates its
     * advanced stylesheet bootstrap on matchMedia("... (pointer: fine) ...");
     * reporting false left <html> at class="no-js" and hid the nav carets. */
    if(js_ascii_casecmp(name, "pointer") == 0)     return (js_ascii_casecmp(val, "fine") == 0);
    if(js_ascii_casecmp(name, "any-pointer") == 0) return (js_ascii_casecmp(val, "fine") == 0);
    if(js_ascii_casecmp(name, "hover") == 0)       return (js_ascii_casecmp(val, "hover") == 0);
    if(js_ascii_casecmp(name, "any-hover") == 0)   return (js_ascii_casecmp(val, "hover") == 0);
    if(js_ascii_casecmp(name, "display-mode") == 0) return (js_ascii_casecmp(val, "browser") == 0);
    /* prefers-color-scheme reads the same OS-seeded scheme the stylesheet
     * media queries see; github.com's theme bootstrap sets data-color-mode
     * from it and paints the opposite theme from its CSS when it lies. */
    if(js_ascii_casecmp(name, "prefers-color-scheme") == 0)
        return (js_ascii_casecmp(val, "dark") == 0)
                   ? (web_color_scheme(vm) == 0)
                   : (web_color_scheme(vm) != 0);
    return false;
}

static bool mq_eval_one(vm_t* vm, const char* s, size_t len, int vw, int vh) {
    char buf[256];
    if(len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, s, len);
    buf[len] = 0;

    char* p = buf;
    while(*p == ' ' || *p == '\t') p++;
    /* Leading media type. "print" never matches; "not" inverts the rest. */
    bool negate = false;
    char word[32];
    for(;;) {
        size_t wi = 0;
        while(*p != 0 && *p != ' ' && *p != '(' && wi + 1 < sizeof(word)) word[wi++] = *p++;
        word[wi] = 0;
        if(wi == 0) break;
        if(js_ascii_casecmp(word, "not") == 0) { negate = !negate; continue; }
        if(js_ascii_casecmp(word, "only") == 0) continue;
        if(js_ascii_casecmp(word, "and") == 0)  break;
        if(js_ascii_casecmp(word, "print") == 0) return false;
        break;   /* "all" / "screen" / anything else: keep evaluating */
    }

    bool ok = true;
    while(*p != 0) {
        char* open = strchr(p, '(');
        if(open == NULL) break;
        if(!mq_cond_match(vm, open + 1, vw, vh)) { ok = false; break; }
        char* close = strchr(open, ')');
        p = (close != NULL) ? close + 1 : open + 1;
    }
    return negate ? !ok : ok;
}

static bool mq_eval(vm_t* vm, const char* q) {
    if(q == NULL || q[0] == 0) return true;   /* matchMedia("") matches */
    int vw = 0, vh = 0;
    web_viewport(vm, &vw, &vh);
    const char* p = q;
    while(*p != 0) {
        const char* comma = strchr(p, ',');
        size_t len = (comma != NULL) ? (size_t)(comma - p) : strlen(p);
        if(len > 0 && mq_eval_one(vm, p, len, vw, vh)) return true;
        p = (comma != NULL) ? comma + 1 : p + len;
    }
    return false;
}

/* CSS.supports() is primarily an optional-feature probe. Without the global
 * object, a probe throws before the caller can choose its fallback path. The
 * renderer has no public declaration parser here, so report unsupported
 * conservatively instead of claiming features that may render incorrectly. */
static var_t* native_css_supports(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    return var_new_bool(vm, false);
}

/* CSS.escape(ident): the CSSOM serializer for identifiers, used to build a
 * selector out of an untrusted name (`[name="..."]` from a form field, an id
 * with a dot in it). Without it the caller either throws or feeds the raw
 * string to querySelector, which is a syntax error for the common cases. */
static var_t* native_css_escape(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* v = js_arg(env, 0);
    const char* s = (v != NULL) ? var_get_str(v) : NULL;
    if(s == NULL) return var_new_str(vm, "undefined");   /* String(undefined) per spec */
    size_t n = strlen(s);
    char* out = (char*)mario_malloc(n * 6 + 3);
    if(out == NULL) return var_new_str(vm, "");
    size_t o = 0;
    for(size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if(c == 0) {                                  /* NUL -> REPLACEMENT CHAR */
            out[o++] = (char)0xEF; out[o++] = (char)0xBF; out[o++] = (char)0xBD;
        } else if((c >= 0x01 && c <= 0x1F) || c == 0x7F ||
                  (i == 0 && c >= '0' && c <= '9') ||
                  (i == 1 && c >= '0' && c <= '9' && s[0] == '-')) {
            o += (size_t)sprintf(out + o, "\\%x ", (unsigned)c);
        } else if(i == 0 && c == '-' && n == 1) {
            out[o++] = '\\'; out[o++] = '-';
        } else if(c >= 0x80 || c == '-' || c == '_' ||
                  (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            out[o++] = (char)c;
        } else {
            out[o++] = '\\'; out[o++] = (char)c;
        }
    }
    out[o] = 0;
    var_t* r = var_new_str(vm, out);
    mario_free(out);
    return r;
}

static var_t* native_matchMedia(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* s = mstr_new("");
    const char* q = js_arg_cstr(env, 0, s);
    bool matches = mq_eval(vm, q);

    var_t* mql = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_add(mql, "media", var_new_str(vm, q));
    var_add(mql, "matches", var_new_bool(vm, matches));
    /* The viewport can change after this returns, but there is no re-layout
     * hook to observe, so the listener slots exist only to keep
     * addListener()/addEventListener() from throwing. w3.org's navigation
     * module registers its breakpoint watcher through the legacy
     * addListener(), so the methods must exist or main.js dies mid-init. */
    var_add(mql, "addListener",           var_new_native_func(vm, perf_noop, NULL));
    var_add(mql, "removeListener",        var_new_native_func(vm, perf_noop, NULL));
    var_add(mql, "addEventListener",       var_new_native_func(vm, perf_noop, NULL));
    var_add(mql, "removeEventListener",    var_new_native_func(vm, perf_noop, NULL));
    var_add(mql, "onchange",               var_new_null(vm));
    mstr_free(s);
    vm->gc.gc_defer--;
    return mql;
}

/* ------------------------------------------------------------------ */
/* document extras                                                    */
/* ------------------------------------------------------------------ */

static var_t* native_doc_get_cookie(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    js_web_state* st = web_state(vm);
    char* c = (st != NULL && st->cb.get_cookie != NULL) ? st->cb.get_cookie(web_ctx(vm)) : NULL;
    var_t* r = var_new_str(vm, (c != NULL) ? c : "");
    if(c != NULL) mario_free(c);
    return r;
}

static var_t* native_doc_set_cookie(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL || st->cb.set_cookie == NULL) return NULL;
    mstr_t* s = mstr_new("");
    const char* c = js_arg_cstr(env, 0, s);
    /* Pass the whole "k=v; path=/; max-age=60" string on, as js_web.h promises:
     * the attributes are exactly what a real cookie store needs (Path/Domain/
     * Max-Age/Expires/SameSite), and an embedder that only wants the pair can
     * cut at the first ';' itself. Stripping them here used to make every
     * attribute silently unreachable from the store.
     *
     * Leading whitespace has to go as well as trailing. The getter hands back a
     * jar joined with "; ", so the ubiquitous delete-everything loop
     *     var a = document.cookie.split(";");
     *     for (i...) document.cookie = a[i].slice(0, eq) + "=";
     * feeds " name=" straight back in. Trimmed only at the end, that reaches the
     * embedder as a *different* cookie name, so the old entry is kept and a
     * stray " name" appears beside it. Trimming here rather than in every
     * embedder keeps the two halves of the accessor symmetric. */
    while(*c == ' ' || *c == '\t') ++c;
    /* Copy before trimming the tail: js_arg_cstr may hand back the argument's
     * own buffer, which must not be written to. */
    mstr_t* pair = mstr_new(c);
    char* trimmed = pair->cstr;
    size_t n = strlen(trimmed);
    while(n > 0 && (trimmed[n-1] == ' ' || trimmed[n-1] == '\t')) trimmed[--n] = 0;
    if(n > 0) st->cb.set_cookie(web_ctx(vm), trimmed);
    mstr_free(pair);
    mstr_free(s);
    return NULL;
}

/* 0 hidden, 1 visibilityState, 2 compatMode, 3 contentType, 4 lastModified */
static var_t* doc_info_get(vm_t* vm, var_t* env, void* data) {
    (void)env;
    int which = (int)(intptr_t)data;
    switch(which) {
        case 0: return var_new_bool(vm, false);          /* never backgrounded */
        case 1: return var_new_str(vm, "visible");
        case 2: return var_new_str(vm, "CSS1Compat");    /* standards mode */
        case 3: return var_new_str(vm, "text/html");
        default: break;
    }
    /* lastModified: the browser format is "MM/DD/YYYY HH:MM:SS", local time. */
    time_t now = (time_t)(js_dom_wall_ms() / 1000);
    struct tm tmv;
    char buf[32];
    if(localtime_r(&now, &tmv) == NULL ||
       strftime(buf, sizeof(buf), "%m/%d/%Y %H:%M:%S", &tmv) == 0)
        return var_new_str(vm, "");
    return var_new_str(vm, buf);
}

static var_t* native_doc_hasFocus(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return var_new_bool(vm, true);   /* the webview owns the input focus */
}

static var_t* native_doc_get_activeElement(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    /* The engine tracks focus, so ask the DOM bridge for the focused element
     * first. Fall back to <body> - what a browser reports when nothing else
     * has focus - then the document root. */
    const js_dom_callbacks_t* dom = js_dom_callbacks(vm);
    void* ctx = web_ctx(vm);
    js_element_t el = NULL;
    if(dom != NULL) {
        if(dom->get_active_element != NULL) el = dom->get_active_element(ctx);
        if(el == NULL && dom->get_body != NULL) el = dom->get_body(ctx);
        if(el == NULL && dom->get_element_by_id != NULL) el = dom->get_element_by_id(ctx, "body");
        if(el == NULL && dom->get_root != NULL) el = dom->get_root(ctx);
    }
    return js_dom_wrap_element(vm, el);
}

/* document.forms/images/scripts/links/anchors/embeds: 0 form, 1 img,
 * 2 script, 3 a[href], 4 a[name], 5 object. All go through the DOM bridge's
 * query_all callback, so they stay in document order like a real collection. */
static var_t* doc_collection_get(vm_t* vm, var_t* env, void* data) {
    (void)env;
    int which = (int)(intptr_t)data;
    static const char* kSelectors[] = {
        "form", "img", "script", "a[href]", "a[name]", "object"
    };
    const js_dom_callbacks_t* dom = js_dom_callbacks(vm);
    void* ctx = web_ctx(vm);
    var_t* arr = var_new_array(vm);
    if(dom == NULL || dom->query_all == NULL) return arr;
    if(which < 0 || which >= (int)(sizeof(kSelectors) / sizeof(kSelectors[0]))) return arr;

    vm->gc.gc_defer++;
    js_element_t buf[JS_DOM_QUERY_CHUNK];
    int skip = 0;
    /* Same page bound the DOM bridge uses: a hard stop against an embedder
     * that keeps reporting a full batch. */
    for(int page = 0; page < 256; ++page) {
        memset(buf, 0, sizeof(buf));
        int n = dom->query_all(ctx, NULL, kSelectors[which], skip, buf, JS_DOM_QUERY_CHUNK);
        if(n <= 0) break;
        if(n > JS_DOM_QUERY_CHUNK) n = JS_DOM_QUERY_CHUNK;
        for(int i = 0; i < n; ++i)
            var_array_add(arr, js_dom_wrap_element(vm, buf[i]));
        if(n < JS_DOM_QUERY_CHUNK) break;
        skip += n;
    }
    vm->gc.gc_defer--;
    return arr;
}

/* ------------------------------------------------------------------ */
/* Promise / class-static helpers                                     */
/* ------------------------------------------------------------------ */

/* vm_reg_static's is_static flag is inert: the engine registers the function
 * on the class PROTOTYPE and relies on var_find_member falling through to it.
 * A C-side call therefore has to do the same lookup by hand. */
static var_t* web_static_func(vm_t* vm, const char* cls_name, const char* func_name) {
    var_t* cls = var_find_own_member_var(vm->root, cls_name);
    if(cls == NULL) return NULL;
    var_t* fn = NULL;
    var_t* proto = var_get_prototype(cls);
    if(proto != NULL) fn = get_obj(proto, func_name);
    if(fn == NULL || !fn->is_func) fn = get_obj(cls, func_name);
    return (fn != NULL && fn->is_func) ? fn : NULL;
}

/* Promise.resolve(value) / Promise.reject(reason). Returns an OWNED var (the
 * caller hands it straight back as the native's result) or NULL when the
 * engine has no Promise, so callers can fall back to the bare value. */
static var_t* web_promise(vm_t* vm, const char* which, var_t* value) {
    var_t* cls = var_find_own_member_var(vm->root, "Promise");
    var_t* fn = web_static_func(vm, "Promise", which);
    if(cls == NULL || fn == NULL) return NULL;
    var_t* args = var_new_array(vm);
    var_array_add(args, value);
    var_t* p = call_m_func(vm, cls, fn, args);
    var_unref(args);
    return p;
}

/* navigator.credentials (Web Credentials): the FedCM / credential probe calls
 * `navigator.credentials.get(opts).then(noop, noop)`. Without the container the
 * read of `.get` off undefined aborts the probe inside its try/catch and the
 * page records a failed capability. A real browser with no stored credential
 * resolves get() with null and store()/create()/preventSilentAccess() with
 * undefined, so mirror that with already-settled promises. */
static var_t* nav_cred_get(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* p = web_promise(vm, "resolve", var_new_null(vm));
    return (p != NULL) ? p : var_new_null(vm);
}
static var_t* nav_cred_settle(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* p = web_promise(vm, "resolve", var_new(vm));
    return (p != NULL) ? p : var_new(vm);
}

/* ---- XHR EventTarget listener registry ----------------------------
 * addEventListener callbacks live in a hidden @@listeners array of {type,fn}
 * records on the instance. web_fire_handler dispatches them right after the
 * inline on* property, so `xhr.addEventListener("load",f)` fires alongside
 * `xhr.onload=f`, matching the DOM EventTarget contract. */
#define XHR_LISTENERS "@@listeners"

static var_t* xhr_listeners(vm_t* vm, var_t* self, bool create) {
    var_t* arr = get_obj(self, XHR_LISTENERS);
    if(arr != NULL && arr->is_array) return arr;
    if(!create) return NULL;
    vm->gc.gc_defer++;
    arr = var_new_array(vm);
    node_t* n = var_add(self, XHR_LISTENERS, arr);
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    vm->gc.gc_defer--;
    return arr;
}

/* Call every listener registered for `type`, passing `ev` (NULL for the
 * zero-argument inline-handler path). A neutralised record (fn set to null by
 * removeEventListener) is skipped. */
static void xhr_dispatch_listeners(vm_t* vm, var_t* self, const char* type, var_t* ev) {
    var_t* arr = xhr_listeners(vm, self, false);
    if(arr == NULL) return;
    int n = (int)var_array_size(arr);
    for(int i = 0; i < n; ++i) {
        node_t* nd = var_array_get(arr, i);
        if(nd == NULL || nd->var == NULL) continue;
        var_t* tv = get_obj(nd->var, "type");
        var_t* fv = get_obj(nd->var, "fn");
        if(fv == NULL || !fv->is_func) continue;
        const char* ts = (tv != NULL) ? var_get_str(tv) : NULL;
        if(ts == NULL || strcmp(ts, type) != 0) continue;
        var_t* args = var_new_array(vm);
        if(ev != NULL) var_array_add(args, ev);
        var_t* ret = call_m_func(vm, self, fv, args);
        var_unref(args);
        if(ret != NULL) var_unref(ret);
    }
}

/* Invoke a zero-argument `on*` handler stored on `self` with `this` bound to
 * it, then any addEventListener callbacks for the same event type. Same release
 * contract js_event.c uses for listener calls. */
static void web_fire_handler(vm_t* vm, var_t* self, const char* prop) {
    if(self == NULL) return;
    var_t* fn = get_obj(self, prop);
    if(fn != NULL && fn->is_func) {
        var_t* args = var_new_array(vm);
        var_t* ret = call_m_func(vm, self, fn, args);
        var_unref(args);
        if(ret != NULL) var_unref(ret);
    }
    if(prop[0] == 'o' && prop[1] == 'n' && prop[2] != 0)
        xhr_dispatch_listeners(vm, self, prop + 2, NULL);
}

static void web_set_int(vm_t* vm, var_t* self, const char* name, int v) {
    var_add(self, name, var_new_int(vm, v));
}

static void web_set_str(vm_t* vm, var_t* self, const char* name, const char* v) {
    var_add(self, name, var_new_str(vm, (v != NULL) ? v : ""));
}

/* Defined with the crypto/Buffer machinery further down; the XHR completion
 * paths need it to hand binary responses back as real ArrayBuffers. */
static var_t* web_arraybuffer(vm_t* vm, const uint8_t* bytes, uint32_t len);

/* XHR `response` per responseType: "arraybuffer" must hand back the raw
 * bytes (amap's pbf tile loader does `new Uint8Array(xhr.response)`); a
 * stringified/NUL-truncated body fails the protobuf parse and every tile
 * stays LOADING forever, leaving the map canvas blank. Other types keep
 * the historical text behaviour. */
static void xhr_set_response(vm_t* vm, var_t* self, const char* body, int body_len) {
    /* responseType may sit in either place: the accessor's hidden backing
     * key ("@@responseType", written by native_xhr_attr_set) or a plain own
     * member when the VM's assignment path bypasses the prototype setter.
     * Read both, own member first. */
    var_t* rt = get_obj(self, "responseType");
    if(rt == NULL) rt = get_obj(self, "@@responseType");
    const char* rts = (rt != NULL) ? var_get_str(rt) : NULL;
    if(getenv("EWEB_WKDBG") != NULL) { /* TEMP: tile leg responseType/body census */
        var_t* uv = get_obj(self, "@@url");
        fprintf(stderr, "[wkdbg] setresp rt=%s len=%d url=%.100s\n",
                rts ? rts : "-", body_len,
                (uv != NULL && var_get_str(uv) != NULL) ? var_get_str(uv) : "?");
    }
    if(rts != NULL && strcmp(rts, "arraybuffer") == 0) {
        vm->gc.gc_defer++;
        var_t* ab = web_arraybuffer(vm, (const uint8_t*)(body != NULL ? body : ""),
                                    (uint32_t)(body_len > 0 ? body_len : 0));
        if(ab != NULL) var_add(self, "response", ab);
        else web_set_str(vm, self, "response", "");
        vm->gc.gc_defer--;
        return;
    }
    web_set_str(vm, self, "response", (body != NULL) ? body : "");
}

/* ------------------------------------------------------------------ */
/* XMLHttpRequest                                                     */
/*                                                                    */
/* The embedder's http_request hook blocks until the response is       */
/* complete, so the network leg is synchronous. The EVENT dispatch     */
/* honours open()'s async flag: async==false fires readyState 1->4 and */
/* every handler inline before send() returns (responseText is usable  */
/* immediately); async==true (the default) sets the response fields    */
/* inline but defers the completion events to a 0-ms macrotask, so a   */
/* page handler wrapped in Angular's $rootScope.$apply runs outside    */
/* the digest that was active during send() instead of re-entering it  */
/* ([$rootScope:inprog]). No worker thread is needed either way.       */
/* ------------------------------------------------------------------ */

#define XHR_METHOD "@@method"
#define XHR_URL    "@@url"
#define XHR_READY  "@@readyState"
#define XHR_ASYNC  "@@async"

/* ---- Standard XMLHttpRequest prototype surface --------------------
 * A browser exposes ~32 own property names on XMLHttpRequest.prototype: the
 * WebIDL attributes as accessors, the event handlers, the EventTarget methods
 * and the readyState constants. Anti-bot SDKs such as JD's h5st xhrProxy walk
 * them with Object.getOwnPropertyNames() and ABANDON the XHR hook when fewer
 * than 20 are present (their shouldAbandonHook / PROPS_TOO_FEW guard), which
 * silently disables all of their response post-processing - including reading
 * the `x-rp-sdtoken` header off a 403 to set the sdtoken cookie and retry. A
 * thin prototype therefore leaves the page stuck on 403 with gray skeletons.
 * Exposing the full standard shape lets the hook install.
 *
 * Each attribute is a prototype accessor backed by a hidden @@ field. An
 * instance that already keeps a live own data property for it (status,
 * responseText, the on* handlers, ...) simply shadows the accessor, so the
 * existing request/response path is untouched; attributes with no own property
 * (timeout, withCredentials, upload) round-trip through the accessor. Invoking
 * a getter on the prototype itself - which the SDK's `typeof` probe does to
 * classify each member - reads an absent @@ field and returns the WebIDL
 * default, so it can never recurse into itself. */
#define XA_INT  0
#define XA_STR  1
#define XA_BOOL 2
#define XA_OBJ  3
typedef struct { const char* back; int kind; } xhr_attr_t;

static const xhr_attr_t kXA_status             = {"@@status",             XA_INT};
static const xhr_attr_t kXA_statusText         = {"@@statusText",         XA_STR};
static const xhr_attr_t kXA_responseType       = {"@@responseType",       XA_STR};
static const xhr_attr_t kXA_response           = {"@@response",           XA_STR};
static const xhr_attr_t kXA_responseText       = {"@@responseText",       XA_STR};
static const xhr_attr_t kXA_responseXML        = {"@@responseXML",        XA_OBJ};
static const xhr_attr_t kXA_responseURL        = {"@@responseURL",        XA_STR};
static const xhr_attr_t kXA_timeout            = {"@@timeout",            XA_INT};
static const xhr_attr_t kXA_withCredentials    = {"@@withCredentials",    XA_BOOL};
static const xhr_attr_t kXA_upload             = {"@@upload",             XA_OBJ};
static const xhr_attr_t kXA_onreadystatechange = {"@@onreadystatechange", XA_OBJ};
static const xhr_attr_t kXA_onloadstart        = {"@@onloadstart",        XA_OBJ};
static const xhr_attr_t kXA_onprogress         = {"@@onprogress",         XA_OBJ};
static const xhr_attr_t kXA_onabort            = {"@@onabort",            XA_OBJ};
static const xhr_attr_t kXA_onerror            = {"@@onerror",            XA_OBJ};
static const xhr_attr_t kXA_onload             = {"@@onload",             XA_OBJ};
static const xhr_attr_t kXA_ontimeout          = {"@@ontimeout",          XA_OBJ};
static const xhr_attr_t kXA_onloadend          = {"@@onloadend",          XA_OBJ};

static var_t* native_xhr_attr_get(vm_t* vm, var_t* env, void* data) {
    const xhr_attr_t* d = (const xhr_attr_t*)data;
    var_t* self = js_this(env);
    int kind = (d != NULL) ? d->kind : XA_OBJ;
    var_t* b = (self != NULL && d != NULL && kind != XA_OBJ) ? get_obj(self, d->back) : NULL;
    switch(kind) {
        case XA_INT:  return var_new_int(vm, (b != NULL) ? var_get_int(b) : 0);
        case XA_BOOL: return var_new_bool(vm, (b != NULL) ? var_get_bool(b) : false);
        case XA_STR:  return var_new_str(vm, (b != NULL) ? var_get_str(b) : "");
        default:      return var_new_null(vm);   /* object / handler attributes */
    }
}

static var_t* native_xhr_attr_set(vm_t* vm, var_t* env, void* data) {
    const xhr_attr_t* d = (const xhr_attr_t*)data;
    var_t* self = js_this(env);
    if(self == NULL || d == NULL || d->kind == XA_OBJ) return NULL;
    var_t* v = js_arg(env, 0);
    switch(d->kind) {
        case XA_INT:
            web_set_int(vm, self, d->back, (v != NULL) ? var_get_int(v) : 0);
            break;
        case XA_BOOL:
            var_add(self, d->back, var_new_bool(vm, (v != NULL) ? var_get_bool(v) : false));
            break;
        case XA_STR: {
            mstr_t* s = mstr_new("");
            const char* cs = js_arg_cstr(env, 0, s);
            web_set_str(vm, self, d->back, (cs != NULL) ? cs : "");
            mstr_free(s);
            break;
        }
        default: break;
    }
    return NULL;
}

/* EventTarget methods. The DOM bridge owns element listeners; XMLHttpRequest
 * is not an element, so it keeps the small registry above. */
static var_t* native_xhr_addEventListener(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    mstr_t* ts = mstr_new("");
    const char* type = js_arg_cstr(env, 0, ts);
    var_t* fn = js_arg(env, 1);
    if(type != NULL && type[0] != 0 && fn != NULL && fn->is_func) {
        var_t* arr = xhr_listeners(vm, self, true);
        if(arr != NULL) {
            vm->gc.gc_defer++;
            var_t* rec = var_new_obj(vm, NULL, NULL, NULL);
            var_add(rec, "type", var_new_str(vm, type));
            var_add(rec, "fn", fn);
            var_array_add(arr, rec);
            vm->gc.gc_defer--;
        }
    }
    mstr_free(ts);
    return NULL;
}

static var_t* native_xhr_removeEventListener(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* arr = xhr_listeners(vm, self, false);
    if(arr == NULL) return NULL;
    mstr_t* ts = mstr_new("");
    const char* type = js_arg_cstr(env, 0, ts);
    var_t* fn = js_arg(env, 1);
    int n = (int)var_array_size(arr);
    for(int i = 0; i < n; ++i) {
        node_t* nd = var_array_get(arr, i);
        if(nd == NULL || nd->var == NULL) continue;
        var_t* tv = get_obj(nd->var, "type");
        var_t* fv = get_obj(nd->var, "fn");
        const char* tstr = (tv != NULL) ? var_get_str(tv) : NULL;
        if(tstr != NULL && type != NULL && strcmp(tstr, type) == 0 && fv == fn)
            var_add(nd->var, "fn", var_new_null(vm));   /* neutralise in place */
    }
    mstr_free(ts);
    return NULL;
}

static var_t* native_xhr_dispatchEvent(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return var_new_bool(vm, true);
    var_t* ev = js_arg(env, 0);
    char type[64]; type[0] = 0;
    if(ev != NULL) {
        var_t* tv = get_obj(ev, "type");
        const char* t = (tv != NULL) ? var_get_str(tv) : NULL;
        if(t != NULL) snprintf(type, sizeof(type), "%s", t);
    }
    if(type[0] != 0) {
        char onname[72];
        snprintf(onname, sizeof(onname), "on%s", type);
        var_t* fn = get_obj(self, onname);
        if(fn != NULL && fn->is_func) {
            var_t* args = var_new_array(vm);
            var_array_add(args, ev);
            var_t* ret = call_m_func(vm, self, fn, args);
            var_unref(args);
            if(ret != NULL) var_unref(ret);
        }
        xhr_dispatch_listeners(vm, self, type, ev);
    }
    return var_new_bool(vm, true);
}

/* ---- BroadcastChannel (WHATWG Messaging) ----------------------------
 * A real same-VM same-origin channel: postMessage() arms a 0-ms task that
 * dispatches a "message" event (data/origin/lastEventId/source/ports) on
 * every OTHER open channel with the same name; close() stops delivery and
 * a postMessage() after close throws InvalidStateError per spec. The
 * structured clone is approximated by sharing the posted var (the VM is
 * single-threaded and senders post fresh objects). The EventTarget surface
 * reuses the XHR listener registry helpers. GitHub's app-runtime runs
 * `new BroadcastChannel("shared-worker-error").addEventListener("message",
 * ...)` at module top level: with the old inert placeholder class that call
 * threw uncaught, aborting the bundle and leaving react-partial lists on
 * skeleton cards. */
#define BC_CLOSED   "@@bc_closed"
#define BC_REGISTRY "@@bc_registry"

static var_t* bc_registry(vm_t* vm, bool create) {
    var_t* arr = get_obj(vm->root, BC_REGISTRY);
    if(arr != NULL && arr->is_array) return arr;
    if(!create) return NULL;
    vm->gc.gc_defer++;
    arr = var_new_array(vm);
    node_t* n = var_add(vm->root, BC_REGISTRY, arr);
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    vm->gc.gc_defer--;
    return arr;
}

static bool bc_is_open(var_t* ch) {
    var_t* c = (ch != NULL) ? get_obj(ch, BC_CLOSED) : NULL;
    return !(c != NULL && var_get_bool(c));
}

typedef struct { var_t* ch; var_t* ev; } bc_disp_t;

/* 0-ms task: fire onmessage + addEventListener("message") on the target
 * channel, then release the refs the dispatch record took. */
static var_t* native_bc_deliver(vm_t* vm, var_t* env, void* data) {
    (void)env;
    bc_disp_t* d = (bc_disp_t*)data;
    if(d != NULL) {
        if(d->ch != NULL && bc_is_open(d->ch)) {
            var_t* on = get_obj(d->ch, "onmessage");
            if(on != NULL && on->is_func) {
                var_t* args = var_new_array(vm);
                var_array_add(args, d->ev);
                var_t* ret = call_m_func(vm, d->ch, on, args);
                var_unref(args);
                if(ret != NULL) var_unref(ret);
            }
            xhr_dispatch_listeners(vm, d->ch, "message", d->ev);
        }
        var_unref(d->ev);
        var_unref(d->ch);
        mario_free(d);
    }
    return NULL;
}

static var_t* native_bc_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    mstr_t* ns = mstr_new("");
    const char* nm = js_arg_cstr(env, 0, ns);
    var_add(self, "name", var_new_str(vm, (nm != NULL) ? nm : ""));
    mstr_free(ns);
    var_add(self, "onmessage", var_new_null(vm));
    node_t* cn = var_add(self, BC_CLOSED, var_new_bool(vm, false));
    if(cn != NULL) { cn->invisable = 1; cn->be_unenumerable = 1; }
    var_t* reg = bc_registry(vm, true);
    if(reg != NULL) {
        vm->gc.gc_defer++;
        var_array_add(reg, self);
        vm->gc.gc_defer--;
    }
    return self;
}

static var_t* native_bc_postMessage(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    if(!bc_is_open(self)) {
        vm_throw_type_native(vm, "InvalidStateError",
                             "BroadcastChannel: postMessage on a closed channel");
        return NULL;
    }
    var_t* msg = js_arg(env, 0);
    var_t* reg = bc_registry(vm, false);
    if(reg == NULL) return NULL;
    var_t* nv = get_obj(self, "name");
    const char* my = (nv != NULL) ? var_get_str(nv) : "";
    int n = (int)var_array_size(reg);
    for(int i = 0; i < n; ++i) {
        node_t* nd = var_array_get(reg, i);
        var_t* ch = (nd != NULL) ? nd->var : NULL;
        if(ch == NULL || ch == self || !bc_is_open(ch)) continue;
        var_t* cv = get_obj(ch, "name");
        const char* cn = (cv != NULL) ? var_get_str(cv) : "";
        if(my == NULL || cn == NULL || strcmp(my, cn) != 0) continue;
        vm->gc.gc_defer++;
        var_t* ev = var_new_obj(vm, NULL, NULL, NULL);
        var_add(ev, "type", var_new_str(vm, "message"));
        var_add(ev, "data", (msg != NULL) ? msg : var_new_null(vm));
        var_add(ev, "origin", var_new_str(vm, ""));
        var_add(ev, "lastEventId", var_new_str(vm, ""));
        var_add(ev, "source", var_new_null(vm));
        var_add(ev, "ports", var_new_array(vm));
        bc_disp_t* d = (bc_disp_t*)mario_malloc(sizeof(bc_disp_t));
        if(d == NULL) {
            var_unref(ev);
            vm->gc.gc_defer--;
            continue;
        }
        var_ref(ch);
        var_ref(ev);
        d->ch = ch;
        d->ev = ev;
        var_t* tr = var_new_native_func(vm, native_bc_deliver, d);
        int id = js_dom_add_timer(vm, tr, 0, false);
        if(id == 0) {   /* timer table full/dead: drop this delivery cleanly */
            var_unref(tr);
            var_unref(ch);
            var_unref(ev);
            mario_free(d);
        }
        vm->gc.gc_defer--;
    }
    return NULL;
}

static var_t* native_bc_close(vm_t* vm, var_t* env, void* data) {
    (void)vm;
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_add(self, BC_CLOSED, var_new_bool(vm, true));
    return NULL;
}

/* Case-insensitive "Name: value" lookup inside a "\r\n"-joined header block.
 * Returns a mario_malloc'd copy of the value, or NULL when absent. */
static char* hdr_find(const char* block, const char* name) {
    if(block == NULL || name == NULL) return NULL;
    size_t nlen = strlen(name);
    const char* p = block;
    while(*p != 0) {
        const char* eol = strstr(p, "\r\n");
        size_t line_len = (eol != NULL) ? (size_t)(eol - p) : strlen(p);
        const char* colon = (const char*)memchr(p, ':', line_len);
        if(colon != NULL) {
            size_t klen = (size_t)(colon - p);
            char key[128];
            if(klen < sizeof(key)) {
                memcpy(key, p, klen);
                key[klen] = 0;
                if(js_ascii_casecmp(key, name) == 0 ||
                   (klen == nlen && js_ascii_casecmp(key, name) == 0)) {
                    const char* v = colon + 1;
                    const char* lend = p + line_len;
                    while(v < lend && (*v == ' ' || *v == '\t')) v++;
                    size_t vlen = (size_t)(lend - v);
                    while(vlen > 0 && (v[vlen-1] == ' ' || v[vlen-1] == '\t')) vlen--;
                    return js_strndup(v, (uint32_t)vlen);
                }
            }
        }
        if(eol == NULL) break;
        p = eol + 2;
    }
    (void)nlen;
    return NULL;
}

static var_t* xhr_req_headers(vm_t* vm, var_t* self) {
    var_t* h = get_obj(self, XHR_HEADERS);
    if(h != NULL && h->is_array) return h;
    vm->gc.gc_defer++;
    h = var_new_array(vm);
    node_t* n = var_add(self, XHR_HEADERS, h);
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    vm->gc.gc_defer--;
    return h;
}

static var_t* native_xhr_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    web_set_int(vm, self, XHR_READY, 0);
    web_set_int(vm, self, "status", 0);
    web_set_str(vm, self, "statusText", "");
    web_set_str(vm, self, "responseText", "");
    web_set_str(vm, self, "response", "");
    web_set_str(vm, self, "responseURL", "");
    web_set_str(vm, self, "responseType", "");
    var_add(self, "responseXML", var_new_null(vm));
    var_add(self, "onreadystatechange", var_new_null(vm));
    var_add(self, "onload", var_new_null(vm));
    var_add(self, "onerror", var_new_null(vm));
    var_add(self, "onabort", var_new_null(vm));
    var_add(self, "ontimeout", var_new_null(vm));
    var_add(self, "onloadstart", var_new_null(vm));
    var_add(self, "onprogress", var_new_null(vm));
    var_add(self, "onloadend", var_new_null(vm));
    xhr_req_headers(vm, self);
    var_add(self, XHR_RESP_HDRS, var_new_str(vm, ""));
    var_add(self, XHR_METHOD, var_new_str(vm, "GET"));
    var_add(self, XHR_URL, var_new_str(vm, ""));
    return NULL;
}

/* readyState is a WebIDL prototype accessor, not an own data property. Keeping
 * the state hidden lets libraries wrap the native descriptor just like Chrome. */
static var_t* native_xhr_get_readyState(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* v = (self != NULL) ? get_obj(self, XHR_READY) : NULL;
    return var_new_int(vm, (v != NULL) ? var_get_int(v) : 0);
}

/* readyState transitions fire onreadystatechange, so the assignment and the
 * notification live in one place. */
static void xhr_set_ready(vm_t* vm, var_t* self, int state) {
    web_set_int(vm, self, XHR_READY, state);
    web_fire_handler(vm, self, "onreadystatechange");
}

static var_t* native_xhr_open(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    mstr_t* m = mstr_new("");
    mstr_t* u = mstr_new("");
    const char* method = js_arg_cstr(env, 0, m);
    const char* url    = js_arg_cstr(env, 1, u);
    web_set_str(vm, self, XHR_METHOD, (method[0] != 0) ? method : "GET");
    web_set_str(vm, self, XHR_URL, url);
    /* open(method, url, async): the third arg defaults to true. Record it so
     * send() knows whether to defer the completion events (async) or fire them
     * inline (sync). */
    var_t* av = (js_arg_count(env) > 2) ? js_arg(env, 2) : NULL;
    bool is_async = (av == NULL || av->type == V_UNDEF || av->type == V_NULL)
                    ? true : var_get_bool(av);
    node_t* an = var_add(self, XHR_ASYNC, var_new_bool(vm, is_async));
    if(an != NULL) { an->invisable = 1; an->be_unenumerable = 1; }
    /* open() discards the previous response and any pending request headers. */
    web_set_int(vm, self, "status", 0);
    web_set_str(vm, self, "statusText", "");
    web_set_str(vm, self, "responseText", "");
    web_set_str(vm, self, "response", "");
    web_set_str(vm, self, XHR_RESP_HDRS, "");
    var_t* hdrs = xhr_req_headers(vm, self);
    if(hdrs != NULL)
        for(int i = (int)var_array_size(hdrs) - 1; i >= 0; --i) var_array_del(hdrs, i);
    xhr_set_ready(vm, self, 1);
    mstr_free(u);
    mstr_free(m);
    return NULL;
}

/* Completion event sequence shared by the synchronous and deferred paths:
 * walk readyState to DONE, fire onload (or onerror for a network failure),
 * then onloadend. Each readyState transition fires onreadystatechange. */
static void xhr_fire_completion(vm_t* vm, var_t* self, bool ok) {
    if(getenv("EWEB_WKDBG") != NULL) {
        var_t* uv = get_obj(self, XHR_URL);
        var_t* sv = get_obj(self, "status");
        fprintf(stderr, "[wkdbg] xhr done ok=%d status=%d url=%.120s\n",
                ok ? 1 : 0, sv ? var_get_int(sv) : -1,
                (uv != NULL && var_get_str(uv) != NULL) ? var_get_str(uv) : "?");
    }
    if(ok) {
        xhr_set_ready(vm, self, 2);
        xhr_set_ready(vm, self, 3);
        xhr_set_ready(vm, self, 4);
        web_fire_handler(vm, self, "onload");
    } else {
        xhr_set_ready(vm, self, 4);
        web_fire_handler(vm, self, "onerror");
    }
    web_fire_handler(vm, self, "onloadend");
}

/* Deferred async-XHR completion record. Holds a ref on the instance so it
 * survives until the 0-ms task fires even if the page dropped its reference;
 * mirrors the BroadcastChannel delivery record (native_bc_deliver). */
typedef struct { var_t* self; bool ok; } xhr_disp_t;

static var_t* native_xhr_deliver(vm_t* vm, var_t* env, void* data) {
    (void)env;
    xhr_disp_t* d = (xhr_disp_t*)data;
    if(d == NULL) return NULL;
    if(d->self != NULL)
        xhr_fire_completion(vm, d->self, d->ok);
    var_unref(d->self);
    mario_free(d);
    return NULL;
}

static var_t* native_xhr_setRequestHeader(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* hdrs = xhr_req_headers(vm, self);
    if(hdrs == NULL) return NULL;
    mstr_t* k = mstr_new("");
    mstr_t* v = mstr_new("");
    const char* key = js_arg_cstr(env, 0, k);
    const char* val = js_arg_cstr(env, 1, v);
    if(key[0] != 0) {
        /* Repeating a header appends ", value" rather than replacing it, which
         * is what the XHR spec asks for (Cookie/Accept stacking). */
        int found = -1;
        int n = (int)var_array_size(hdrs);
        for(int i = 0; i < n; ++i) {
            node_t* nd = var_array_get(hdrs, i);
            if(nd == NULL || nd->var == NULL) continue;
            var_t* ek = get_obj(nd->var, STORAGE_KEY);
            const char* eks = (ek != NULL) ? var_get_str(ek) : NULL;
            if(eks != NULL && js_ascii_casecmp(eks, key) == 0) { found = i; break; }
        }
        if(found >= 0) {
            var_t* e = var_array_get(hdrs, found)->var;
            var_t* ev = get_obj(e, STORAGE_VAL);
            mstr_t* merged = mstr_new((ev != NULL) ? var_get_str(ev) : "");
            mstr_append(merged, ", ");
            mstr_append(merged, val);
            var_add(e, STORAGE_VAL, var_new_str(vm, merged->cstr));
            mstr_free(merged);
        }
        else {
            vm->gc.gc_defer++;
            var_t* entry = var_new_obj_no_proto(vm, NULL, NULL);
            var_add(entry, STORAGE_KEY, var_new_str(vm, key));
            var_add(entry, STORAGE_VAL, var_new_str(vm, val));
            var_array_add(hdrs, entry);
            vm->gc.gc_defer--;
        }
    }
    mstr_free(v);
    mstr_free(k);
    return NULL;
}

static var_t* native_xhr_getResponseHeader(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return var_new_null(vm);
    mstr_t* s = mstr_new("");
    const char* name = js_arg_cstr(env, 0, s);
    var_t* block = get_obj(self, XHR_RESP_HDRS);
    char* v = hdr_find((block != NULL) ? var_get_str(block) : NULL, name);
    mstr_free(s);
    var_t* r = (v != NULL) ? var_new_str(vm, v) : var_new_null(vm);
    if(v != NULL) mario_free(v);
    return r;
}

static var_t* native_xhr_getAllResponseHeaders(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* block = (self != NULL) ? get_obj(self, XHR_RESP_HDRS) : NULL;
    return var_new_str(vm, (block != NULL) ? var_get_str(block) : "");
}

static var_t* native_xhr_overrideMimeType(vm_t* vm, var_t* env, void* data) {
    (void)data; (void)env; (void)vm;
    return NULL;   /* the response is always handed back as text */
}

static var_t* native_xhr_abort(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    /* send() is blocking, so abort() can only ever run before or after it.
     * Reset to UNSENT and notify, which is what a browser leaves behind. */
    web_set_int(vm, self, XHR_READY, 0);
    web_fire_handler(vm, self, "onabort");
    web_fire_handler(vm, self, "onreadystatechange");
    return NULL;
}

/* Defined after the fetch worker machinery below (C declaration order). */
static bool xhr_spawn_async(vm_t* vm, var_t* self, js_web_state* st,
                            const char* method, const char* url,
                            const char* hdrs, const char* body);

static var_t* native_xhr_send(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    var_t* self = js_this(env);
    if(st == NULL || self == NULL) return NULL;

    var_t* mv = get_obj(self, XHR_METHOD);
    var_t* uv = get_obj(self, XHR_URL);
    const char* method = (mv != NULL) ? var_get_str(mv) : "GET";
    const char* url    = (uv != NULL) ? var_get_str(uv) : "";
    if(method == NULL) method = "GET";
    if(url == NULL || url[0] == 0) return NULL;

    /* Flatten the request header array into the "\r\n" block the hook wants. */
    mstr_t* hdrs = mstr_new("");
    var_t* hl = xhr_req_headers(vm, self);
    if(hl != NULL) {
        int n = (int)var_array_size(hl);
        for(int i = 0; i < n; ++i) {
            node_t* nd = var_array_get(hl, i);
            if(nd == NULL || nd->var == NULL) continue;
            var_t* k = get_obj(nd->var, STORAGE_KEY);
            var_t* v = get_obj(nd->var, STORAGE_VAL);
            const char* ks = (k != NULL) ? var_get_str(k) : NULL;
            const char* vs = (v != NULL) ? var_get_str(v) : NULL;
            if(ks == NULL || ks[0] == 0) continue;
            mstr_append(hdrs, ks);
            mstr_append(hdrs, ": ");
            mstr_append(hdrs, (vs != NULL) ? vs : "");
            mstr_append(hdrs, "\r\n");
        }
    }

    mstr_t* body = mstr_new("");
    const char* bs = NULL;
    var_t* bv = (js_arg_count(env) > 0) ? js_arg(env, 0) : NULL;
    if(bv != NULL && bv->type != V_UNDEF && bv->type != V_NULL) {
        bs = js_arg_cstr(env, 0, body);
    }

    web_fire_handler(vm, self, "onloadstart");
    xhr_set_ready(vm, self, 1);

    /* Async XHR: run the blocking network leg on a fetch worker thread so the
     * engine loop keeps draining input/eval commands while wx's CGI chain
     * (webwxinit / batchgetcontact / synccheck long-poll) is in flight. The
     * old inline http_request hook blocked the engine thread for every RTT -
     * profiler samples showed ~92% of the busy time inside recvfrom under
     * jsPollTimers, which starved clicks/wheel of any feedback and stretched
     * the contact-list load. MARIO_XHR_SYNC=1 restores the blocking path for
     * A/B. Completion is delivered by js_web_fetch_poll on the VM thread. */
    var_t* asv = get_obj(self, XHR_ASYNC);
    bool is_async = (asv == NULL) ? true : var_get_bool(asv);
    if(is_async && getenv("MARIO_XHR_SYNC") == NULL &&
       xhr_spawn_async(vm, self, st, method, url,
                       (hdrs->len > 0) ? hdrs->cstr : NULL, bs)) {
        mstr_free(body);
        mstr_free(hdrs);
        return NULL;
    }

    int status = 0;
    char* out_body = NULL;
    char* out_hdrs = NULL;
    int body_len = 0;
    /* No hook at all: report a network failure (status 0), which is what a
     * browser does for an unreachable URL, rather than throwing. */
    if(getenv("MARIO_HTTPDBG") != NULL) {
        fprintf(stderr, "[httpdbg] XHR %s %s\n", method, url ? url : "(null)");
        /* The JS-set header block: shows whether the page supplied its own
         * Content-Type / X-CSRFToken / Accept before the hook adds Cookie. */
        if(hdrs->len > 0)
            fprintf(stderr, "[httpdbg] reqhdrs:\n%s", hdrs->cstr);
        /* The request body (first 1200 bytes): needed to diff the exact
         * JSON.stringify output the server rejects (e.g. Pinterest's
         * ApiCResource 400 "Expected ',' or '}' at position N"). */
        if(bs != NULL && bs[0] != 0)
            fprintf(stderr, "[httpdbg] reqbody[0..%d]=\n%.1200s\n",
                    (int)strlen(bs), bs);
    }
    bool ok = (st->cb.http_request != NULL) &&
              st->cb.http_request(web_ctx(vm), method, url,
                                  (hdrs->len > 0) ? hdrs->cstr : NULL, bs,
                                  &status, &out_body, &out_hdrs, &body_len);
    mstr_free(body);
    mstr_free(hdrs);

    if(ok) {
        web_set_str(vm, self, XHR_RESP_HDRS, (out_hdrs != NULL) ? out_hdrs : "");
        web_set_int(vm, self, "status", status);
        web_set_str(vm, self, "statusText", "");
        web_set_str(vm, self, "responseText", (out_body != NULL) ? out_body : "");
        xhr_set_response(vm, self, out_body, body_len);
        web_set_str(vm, self, "responseURL", url);
    }
    else {
        /* Failed request: readyState 4 with status 0, per the XHR spec. */
        web_set_str(vm, self, XHR_RESP_HDRS, "");
        web_set_int(vm, self, "status", 0);
        web_set_str(vm, self, "statusText", "");
        web_set_str(vm, self, "responseText", "");
        web_set_str(vm, self, "response", "");
    }

    /* Async XHR defers the completion events to a 0-ms macrotask so the page's
     * handler runs outside any $digest active during send(). Firing inline (the
     * old behaviour) made Angular $http's $apply-wrapped onload re-enter the
     * digest -> [$rootScope:inprog] uncaught, which halted webwxinit and left
     * the chat/contact list on Loading forever. Sync XHR (async==false) keeps
     * the inline fire. If the timer table is full/dead, fall back to inline so
     * the response is never silently lost. */
    bool deferred = false;
    if(is_async) {
        xhr_disp_t* d = (xhr_disp_t*)mario_malloc(sizeof(xhr_disp_t));
        if(d != NULL) {
            vm->gc.gc_defer++;
            var_ref(self);
            d->self = self;
            d->ok   = ok;
            var_t* tr = var_new_native_func(vm, native_xhr_deliver, d);
            int id = js_dom_add_timer(vm, tr, 0, false);
            if(id != 0) {
                deferred = true;
            } else {
                var_unref(tr);
                var_unref(self);
                mario_free(d);
            }
            vm->gc.gc_defer--;
        }
    }
    if(!deferred)
        xhr_fire_completion(vm, self, ok);

    if(out_body != NULL) mario_free(out_body);
    if(out_hdrs != NULL) mario_free(out_hdrs);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* fetch() / Response / Headers                                       */
/*                                                                    */
/* Built in C on top of the same synchronous hook rather than as a JS   */
/* shim: the Response methods have to close over the response body, and */
/* a per-instance hidden member does that without relying on the        */
/* engine's closure handling during a registration-time prelude.        */
/* ------------------------------------------------------------------ */

#define CLS_RESPONSE "Response"
#define CLS_HEADERS  "Headers"
#define RESP_TEXT    "@@text"
#define RESP_HDR_OBJ "@@headers"
#define RESP_BODYBUF "@@bodybuf"   /* hidden: full-byte ArrayBuffer of the body */

/* Request/Blob/FormData hidden-member keys (definitions further below;
 * native_fetch above them reads Request bodies off the instance). */
#define CLS_REQUEST  "Request"
#define CLS_BLOB     "Blob"
#define CLS_FORMDATA "FormData"
#define REQ_BODY     "@@reqbody"    /* hidden: request body text or null */
#define BLOB_TEXT    "@@blobtext"    /* hidden: blob payload as string */
#define BLOB_BUF     "@@blobbuf"     /* hidden: binary blob payload ArrayBuffer */
#define FD_ENTRIES   "@@fdentries"   /* hidden: array of [name, value] */

/* Forward decls: native_fetch uses the header-flattening and URLSearchParams
 * pair-list helpers that are defined further down the file. */
static void web_headers_into(vm_t* vm, var_t* h, mstr_t* hdrs);
static bool web_has_hidden(var_t* v, const char* key);
static bool web_hdr_block_has(const char* block, const char* name);
static void usp_serialize_into(var_t* e, mstr_t* out);
static void usp_add_entry(vm_t* vm, var_t* entries, const char* name, const char* value);
static const char* usp_pair_at(var_t* pair, int idx);
#define usp_pair_name(pair)  usp_pair_at((pair), 0)
#define usp_pair_value(pair) usp_pair_at((pair), 1)

static var_t* headers_new(vm_t* vm, const char* block) {
    var_t* h = new_obj(vm, CLS_HEADERS, 0);
    if(h == NULL) return var_new_obj_no_proto(vm, NULL, NULL);
    var_add(h, XHR_RESP_HDRS, var_new_str(vm, (block != NULL) ? block : ""));
    return h;
}

static var_t* native_headers_get(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    mstr_t* s = mstr_new("");
    const char* name = js_arg_cstr(env, 0, s);
    var_t* block = (self != NULL) ? get_obj(self, XHR_RESP_HDRS) : NULL;
    char* v = hdr_find((block != NULL) ? var_get_str(block) : NULL, name);
    mstr_free(s);
    var_t* r = (v != NULL) ? var_new_str(vm, v) : var_new_null(vm);
    if(v != NULL) mario_free(v);
    return r;
}

static var_t* native_headers_has(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    mstr_t* s = mstr_new("");
    const char* name = js_arg_cstr(env, 0, s);
    var_t* block = (self != NULL) ? get_obj(self, XHR_RESP_HDRS) : NULL;
    char* v = hdr_find((block != NULL) ? var_get_str(block) : NULL, name);
    mstr_free(s);
    bool has = (v != NULL);
    if(v != NULL) mario_free(v);
    return var_new_bool(vm, has);
}

static var_t* response_new(vm_t* vm, int status, const char* url,
                           const char* body, const char* hdrs, int body_len) {
    var_t* r = new_obj(vm, CLS_RESPONSE, 0);
    if(r == NULL) return var_new_obj_no_proto(vm, NULL, NULL);
    web_set_int(vm, r, "status", status);
    web_set_int(vm, r, "redirected", 0);
    var_add(r, "ok", var_new_bool(vm, status >= 200 && status < 300));
    web_set_str(vm, r, "statusText", "");
    web_set_str(vm, r, "url", (url != NULL) ? url : "");
    web_set_str(vm, r, "type", "basic");
    var_add(r, RESP_TEXT, var_new_str(vm, (body != NULL) ? body : ""));
    var_add(r, RESP_HDR_OBJ, headers_new(vm, hdrs));
    /* Keep the full byte body (embedded NULs included) for arrayBuffer():
     * the text copy above truncates binary payloads at the first NUL. */
    if(body != NULL && body_len > 0) {
        vm->gc.gc_defer++;
        var_t* ab = web_arraybuffer(vm, (const uint8_t*)body, (uint32_t)body_len);
        if(ab != NULL) {
            node_t* bn = var_add(r, RESP_BODYBUF, ab);
            if(bn != NULL) { bn->invisable = 1; bn->be_unenumerable = 1; }
        }
        vm->gc.gc_defer--;
    }
    return r;
}

/* text()/json() hand back a Promise, which is the only part of the fetch
 * contract pages actually depend on. */
static var_t* native_resp_text(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* t = (self != NULL) ? get_obj(self, RESP_TEXT) : NULL;
    var_t* s = (t != NULL) ? t : var_new_str(vm, "");
    var_t* p = web_promise(vm, "resolve", s);
    return (p != NULL) ? p : s;
}

/* arrayBuffer(): Promise over a copy of the full byte body. Binary fetch
 * consumers (pbf/protobuf loaders) need the bytes the text copy lost at the
 * first NUL; a fresh copy per call matches the spec's "new ArrayBuffer". */
static var_t* native_resp_arrayBuffer(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* ab = (self != NULL) ? get_obj(self, RESP_BODYBUF) : NULL;
    var_t* copy = NULL;
    if(ab != NULL && var_is_arraybuffer(ab))
        copy = web_arraybuffer(vm, (const uint8_t*)ab->value, (uint32_t)ab->size);
    if(copy == NULL) copy = web_arraybuffer(vm, NULL, 0);
    var_t* p = web_promise(vm, "resolve", copy);
    return (p != NULL) ? p : copy;
}

/* Blob instance over raw bytes (binary payloads keep embedded NULs). */
static var_t* blob_from_bytes(vm_t* vm, const uint8_t* bytes, uint32_t len,
                              const char* type) {
    var_t* cls = var_find_own_member_var(vm->root, CLS_BLOB);
    if(cls == NULL) return NULL;
    var_t* obj = var_new_obj(vm, var_get_prototype(cls), NULL, NULL);
    if(obj == NULL) return NULL;
    vm->gc.gc_defer++;
    var_t* ab = web_arraybuffer(vm, bytes, len);
    if(ab != NULL) {
        node_t* bn = var_add(obj, BLOB_BUF, ab);
        if(bn != NULL) { bn->invisable = 1; bn->be_unenumerable = 1; }
    }
    web_set_int(vm, obj, "size", (int)len);
    web_set_str(vm, obj, "type", (type != NULL) ? type : "");
    vm->gc.gc_defer--;
    return obj;
}

/* blob(): Promise<Blob> over the full byte body. baidu mapgl's worker fetches
 * per-tile text atlas PNGs and reads them back through response.blob() before
 * createImageBitmap; the text copy would NUL-truncate the PNG. */
static var_t* native_resp_blob(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* ab = (self != NULL) ? get_obj(self, RESP_BODYBUF) : NULL;
    const uint8_t* bytes = NULL; uint32_t len = 0;
    if(ab != NULL && var_is_arraybuffer(ab)) {
        bytes = (const uint8_t*)ab->value; len = (uint32_t)ab->size;
    } else {
        var_t* t = (self != NULL) ? get_obj(self, RESP_TEXT) : NULL;
        const char* s = (t != NULL) ? var_get_str(t) : NULL;
        if(s != NULL) { bytes = (const uint8_t*)s; len = (uint32_t)strlen(s); }
    }
    mstr_t* ty = mstr_new("");
    var_t* hdr = (self != NULL) ? get_obj(self, RESP_HDR_OBJ) : NULL;
    if(hdr != NULL) {
        var_t* gf = var_find_member_var(hdr, "get");
        if(gf != NULL && gf->is_func) {
            vm->gc.gc_defer++;
            var_t* args = var_new_array(vm);
            var_array_add(args, var_new_str(vm, "content-type"));
            var_array_reverse(args);
            var_t* r = call_m_func(vm, hdr, gf, args);
            if(r != NULL) {
                if(var_get_str(r) != NULL) mstr_append(ty, var_get_str(r));
                var_unref(r);
            }
            var_unref(args);
            vm->gc.gc_defer--;
        }
    }
    var_t* blob = blob_from_bytes(vm, bytes, len, ty->cstr);
    if(getenv("EWEB_IBDBG") != NULL)
        fprintf(stderr, "[ibdbg] resp.blob len=%u type=%s blob=%p\n",
                len, ty->cstr, (void*)blob);
    mstr_free(ty);
    if(blob == NULL) blob = var_new_null(vm);
    var_t* p = web_promise(vm, "resolve", blob);
    return (p != NULL) ? p : blob;
}

static var_t* native_resp_json(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* t = (self != NULL) ? get_obj(self, RESP_TEXT) : NULL;
    var_t* json_cls = var_find_own_member_var(vm->root, "JSON");
    var_t* parse = web_static_func(vm, "JSON", "parse");
    var_t* parsed = NULL;
    if(json_cls != NULL && parse != NULL && t != NULL) {
        var_t* args = var_new_array(vm);
        var_array_add(args, t);
        parsed = call_m_func(vm, json_cls, parse, args);
        var_unref(args);
        if(getenv("MARIO_RESPJSONDBG") != NULL) {
            const char* ts = var_get_str(t);
            int has_n = 0, has_list = 0;
            if(parsed != NULL && parsed->type == V_OBJECT) {
                var_t* nn = var_find_own_member_var(parsed, "n");
                var_t* ll = var_find_own_member_var(parsed, "list");
                has_n = (nn != NULL); has_list = (ll != NULL);
            }
            fprintf(stderr, "[respjson] tlen=%d ts=%.40s parsed=%p type=%d has_n=%d has_list=%d\n",
                ts ? (int)strlen(ts) : -1, ts ? ts : "(null)",
                (void*)parsed, parsed ? (int)parsed->type : -1, has_n, has_list);
        }
    }
    if(parsed == NULL || parsed->type == V_UNDEF) {
        /* Malformed body: reject, exactly as JSON.parse throwing would. */
        var_t* reason = var_new_str(vm, "SyntaxError: unexpected token in JSON");
        var_t* p = web_promise(vm, "reject", reason);
        return (p != NULL) ? p : reason;
    }
    var_t* p = web_promise(vm, "resolve", parsed);
    if(p != NULL) return p;
    return parsed;
}

static var_t* native_resp_get_headers(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* self = js_this(env);
    var_t* h = (self != NULL) ? get_obj(self, RESP_HDR_OBJ) : NULL;
    return (h != NULL) ? h : headers_new(vm, "");
}

/* clone(): a second Response over the same body text. taobao's container
 * loader fans one fetch response out to several parsers via clone(); with
 * the method missing the call throws "can not find function 'clone' on
 * object{status,prototype,type,redirected}" inside the loader's promise
 * chain, the suspense promise never settles and the root render commits
 * nothing (#ice-container stays empty). The spec forbids cloning after the
 * body was read; our body is an immutable string, so both copies stay
 * readable - exactly the semantics the fan-out relies on. */
static var_t* native_resp_clone(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* t  = get_obj(self, RESP_TEXT);
    var_t* h  = get_obj(self, RESP_HDR_OBJ);
    var_t* u  = get_obj(self, "url");
    var_t* sv = get_obj(self, "status");
    var_t* r = response_new(vm, (sv != NULL) ? var_get_int(sv) : 200,
                            (u != NULL) ? var_get_str(u) : "",
                            (t != NULL) ? var_get_str(t) : "", NULL, 0);
    if(r != NULL && h != NULL) {
        var_ref(h);   /* var_add adopts one ref; keep the original alive */
        var_add(r, RESP_HDR_OBJ, h);
    }
    /* Carry the byte body over so arrayBuffer() works on the clone too. */
    var_t* bb = get_obj(self, RESP_BODYBUF);
    if(r != NULL && bb != NULL) {
        vm->gc.gc_defer++;
        var_ref(bb);
        node_t* bn = var_add(r, RESP_BODYBUF, bb);
        if(bn != NULL) { bn->invisable = 1; bn->be_unenumerable = 1; }
        vm->gc.gc_defer--;
    }
    return r;
}

/* bodyUsed: the body is an immutable string here, so it is never consumed
 * in the spec's sense; loaders only read this to decide whether clone()
 * or text() is still allowed, and both always are. */
static var_t* native_resp_bodyused(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return var_new_bool(vm, false);
}

/* hash_map_iterate callback that flattens one `{Name: value}` entry into the
 * "\r\n"-joined header block. Hidden/internal members (the "@@"-prefixed ones
 * the bridges hang state off) are skipped so they can never leak into a
 * request. */
typedef struct { mstr_t* out; } hdr_obj_ctx;

static void hdr_obj_each(const char* key, void* value, void* user_data) {
    hdr_obj_ctx* hc = (hdr_obj_ctx*)user_data;
    if(hc == NULL || hc->out == NULL || key == NULL || key[0] == 0) return;
    if(key[0] == '@') return;
    node_t* nd = (node_t*)value;
    if(nd == NULL || nd->var == NULL) return;
    if(nd->invisable || nd->be_unenumerable) return;
    mstr_t* tmp = mstr_new("");
    mstr_append(hc->out, key);
    mstr_append(hc->out, ": ");
    mstr_append(hc->out, js_cstr(nd->var, tmp));
    mstr_append(hc->out, "\r\n");
    mstr_free(tmp);
}

/* ------------------------------------------------------------------ */
/* Async fetch: off-thread HTTP via pthread worker                     */
/*                                                                     */
/* When cb.http_request_worker is set, native_fetch spawns a detached   */
/* pthread that performs the blocking HTTP call off the VM thread and   */
/* returns a pending Promise immediately. The engine loop calls          */
/* js_web_fetch_poll() to drain completed jobs and settle promises on   */
/* the VM thread (avoiding UAF: resolve/reject are var_ref'd and held   */
/* in the job struct which is only freed after settlement).             */
/* ------------------------------------------------------------------ */

typedef struct fetch_job {
    struct fetch_job* next;
    /* Request parameters (owned, strdup'd) */
    char*   method;
    char*   url;
    char*   headers;   /* may be NULL */
    char*   body;      /* may be NULL */
    void*   ctx;       /* embedder context for the callback */
    bool  (*worker_fn)(void*, const char*, const char*, const char*,
                       const char*, int*, char**, char**, int*);
    /* Result (filled by worker thread) */
    volatile int done;   /* 0=pending, 1=complete */
    bool    ok;
    int     status;
    char*   rbody;       /* mario_malloc'd or NULL */
    char*   rhdrs;       /* mario_malloc'd or NULL */
    int     body_len;    /* rbody byte length incl. embedded NULs (binary-safe) */
    /* Promise settlement handles (owned refs, VM-thread only) */
    var_t*  resolve;
    var_t*  reject;
    /* Async-XHR instance (owned ref, VM-thread only). Non-NULL marks a job
     * spawned by xhr_spawn_async: poll delivers the response + fires the
     * completion events instead of settling a promise; purge_vm drops the
     * ref on navigation. resolve/reject stay NULL for these jobs. */
    var_t*  xhr_self;
    vm_t*   vm;          /* borrowed: for response_new in poll */
} fetch_job_t;

static pthread_mutex_t g_fetch_mtx = PTHREAD_MUTEX_INITIALIZER;
static fetch_job_t*    g_fetch_head = NULL;  /* jobs awaiting worker completion */
static fetch_job_t*    g_fetch_done = NULL;  /* completed jobs awaiting poll */

/* DIAG (EWEB_FETCHDBG): monotonic ms so worker-spawn / worker-done / settle
 * timestamps can be compared against the engine's timestamped [js] logs to
 * tell "HTTP finished late" from "poll starved by a long synchronous task". */
static double fetch_dbg_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
#define FETCHDBG() (getenv("EWEB_FETCHDBG") != NULL)

/* Set by the embedder (EWebJs) once the initial hydration render has committed
 * (first react-query observer subscribe). js_web_fetch_poll defers settlement
 * until then; see the first-commit gate in js_web_fetch_poll. */
extern int g_eweb_first_commit;
/* Set on the first async-fetch spawn. The embedder combines it with its
 * commitRoot probe so the settlement gate opens at the first commit AFTER a
 * suspended render actually issued its query (a commit before any fetch would
 * be a pre-hydration partial render, and opening the gate there reproduces the
 * settle-before-hydration mismatch). */
int g_eweb_fetch_spawned = 0;

/* Host policy: pinterest.com is set here (at fetch spawn or document-URL check)
 * to mark hosts whose initial data fetch is on the critical path to the first
 * hydration commit. For those hosts the settlement gate (defer-until-commit AND
 * the post-commit 2 s grace) is skipped entirely - browser-like immediate
 * settlement - because deferring deadlocks to the 60 s deadline and the grace
 * window still misorders the fetch relative to hydration. github.com leaves this
 * 0 and keeps the deferred path that fixes #519/#156. */
static int s_pin_nogate = 0;

static char* fetch_strdup(const char* s) {
    if(s == NULL) return NULL;
    size_t n = strlen(s) + 1;
    char* p = (char*)mario_malloc(n);
    if(p) memcpy(p, s, n);
    return p;
}

static void fetch_job_free(fetch_job_t* j) {
    if(j == NULL) return;
    if(j->method)  mario_free(j->method);
    if(j->url)     mario_free(j->url);
    if(j->headers) mario_free(j->headers);
    if(j->body)    mario_free(j->body);
    if(j->rbody)   mario_free(j->rbody);
    if(j->rhdrs)   mario_free(j->rhdrs);
    /* resolve/reject and xhr_self are unref'd by poll/purge before free */
    mario_free(j);
}

/* Worker thread entry: performs the blocking HTTP call, then moves the job
 * from g_fetch_head to g_fetch_done. Detached; no join needed. */
static void* fetch_worker_main(void* arg) {
    fetch_job_t* j = (fetch_job_t*)arg;
    /* Perform the actual HTTP request off the VM thread. */
    j->ok = j->worker_fn(j->ctx, j->method, j->url,
                         j->headers, j->body,
                         &j->status, &j->rbody, &j->rhdrs, &j->body_len);
    /* Mark done and move to the done list. */
    if(FETCHDBG())
        fprintf(stderr, "[fetchdbg] %.1f WORKER-DONE url=%s ok=%d status=%d\n",
                fetch_dbg_ms(), j->url ? j->url : "-", (int)j->ok, (int)j->status);
    pthread_mutex_lock(&g_fetch_mtx);
    /* Unlink from head list */
    fetch_job_t** pp = &g_fetch_head;
    while(*pp != NULL) {
        if(*pp == j) { *pp = j->next; break; }
        pp = &(*pp)->next;
    }
    /* Prepend to done list */
    j->next = g_fetch_done;
    g_fetch_done = j;
    j->done = 1;
    pthread_mutex_unlock(&g_fetch_mtx);
    return NULL;
}

/* Async XHR on the fetch worker pool: same detached-pthread shape as
 * native_fetch's async path, but the job carries the XHR instance (owned
 * ref) instead of promise closures. Returns true when the worker owns the
 * request; false means the caller must fall back to the blocking hook. */
static bool xhr_spawn_async(vm_t* vm, var_t* self, js_web_state* st,
                            const char* method, const char* url,
                            const char* hdrs, const char* body) {
    if(st->cb.http_request_worker == NULL) return false;
    fetch_job_t* j = (fetch_job_t*)mario_malloc(sizeof(fetch_job_t));
    if(j == NULL) return false;
    memset(j, 0, sizeof(*j));
    j->method    = fetch_strdup(method);
    j->url       = fetch_strdup(url);
    j->headers   = fetch_strdup(hdrs);
    j->body      = fetch_strdup(body);
    j->ctx       = web_ctx(vm);
    j->worker_fn = st->cb.http_request_worker;
    j->vm        = vm;
    vm->gc.gc_defer++;
    var_ref(self);
    vm->gc.gc_defer--;
    j->xhr_self  = self;   /* owned ref; poll settles / purge drops */
    pthread_mutex_lock(&g_fetch_mtx);
    j->next = g_fetch_head;
    g_fetch_head = j;
    pthread_mutex_unlock(&g_fetch_mtx);
    if(FETCHDBG())
        fprintf(stderr, "[fetchdbg] %.1f XHR-SPAWN url=%s\n",
                fetch_dbg_ms(), j->url ? j->url : "-");
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* Same 8 MB stack as fetch: BearSSL TLS recurses deep. */
    pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    int rc = pthread_create(&tid, &attr, fetch_worker_main, j);
    pthread_attr_destroy(&attr);
    if(rc != 0) {
        /* Spawn failed: unlink, drop the ref, let the caller block inline. */
        pthread_mutex_lock(&g_fetch_mtx);
        fetch_job_t** pp = &g_fetch_head;
        while(*pp) { if(*pp == j) { *pp = j->next; break; } pp = &(*pp)->next; }
        pthread_mutex_unlock(&g_fetch_mtx);
        var_unref(self);
        fetch_job_free(j);
        return false;
    }
    return true;
}

static var_t* native_fetch(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    if(st == NULL) return var_new_null(vm);

    /* fetch(url) or fetch(Request-ish object with a .url). */
    mstr_t* us = mstr_new("");
    var_t* a0 = js_arg(env, 0);
    const char* url = js_arg_cstr(env, 0, us);
    if((a0 != NULL && a0->type == V_OBJECT) && (url == NULL || url[0] == 0)) {
        var_t* u = get_obj(a0, "url");
        if(u != NULL) url = var_get_str(u);
    }
    char method[16] = "GET";
    mstr_t* body = mstr_new("");
    mstr_t* hdrs = mstr_new("");
    const char* bs = NULL;
    int fd_body = 0;

    /* A Request instance carries method/headers/body of its own; the init
     * object below overrides each of them. */
    var_t* req = (a0 != NULL && a0->type == V_OBJECT && get_obj(a0, REQ_BODY) != NULL) ? a0 : NULL;
    if(req != NULL) {
        var_t* m = get_obj(req, "method");
        if(m != NULL && m->type == V_STRING && var_get_str(m) != NULL && var_get_str(m)[0] != 0)
            snprintf(method, sizeof(method), "%s", var_get_str(m));
        web_headers_into(vm, get_obj(req, "headers"), hdrs);
        var_t* rb = get_obj(req, REQ_BODY);
        if(rb != NULL && var_get_str(rb) != NULL && var_get_str(rb)[0] != 0) {
            mstr_append(body, var_get_str(rb));
            bs = body->cstr;
        }
    }

    var_t* init = js_arg(env, 1);
    if(init != NULL && init->type == V_OBJECT) {
        var_t* m = get_obj(init, "method");
        if(m != NULL && m->type == V_STRING) {
            const char* ms = var_get_str(m);
            if(ms != NULL && ms[0] != 0) snprintf(method, sizeof(method), "%s", ms);
        }
        var_t* b = get_obj(init, "body");
        if(b != NULL && b->type != V_UNDEF && b->type != V_NULL) {
            mstr_reset(body);
            bs = NULL;
            if(web_has_hidden(b, FD_ENTRIES)) {
                usp_serialize_into(get_obj(b, FD_ENTRIES), body);
                fd_body = 1;
                bs = body->cstr;
            }
            else if(web_has_hidden(b, BLOB_TEXT)) {
                var_t* t = get_obj(b, BLOB_TEXT);
                if(t != NULL && var_get_str(t) != NULL) mstr_append(body, var_get_str(t));
                bs = body->cstr;
            }
            else bs = js_cstr(b, body);
        }
        /* headers: a plain {Name: value} object, a "N: v\r\n" string, an
         * [[n,v],...] array or a Headers instance. init replaces whatever
         * the Request carried (duplicating header lines would confuse the
         * server). */
        var_t* h = get_obj(init, "headers");
        if(h != NULL) {
            mstr_reset(hdrs);
            web_headers_into(vm, h, hdrs);
        }
    }
    if(fd_body && !web_hdr_block_has(hdrs->cstr, "Content-Type"))
        mstr_append(hdrs, "Content-Type: application/x-www-form-urlencoded\r\n");

    int status = 0;
    char* out_body = NULL;
    char* out_hdrs = NULL;
    if(getenv("MARIO_HTTPDBG") != NULL) {
        fprintf(stderr, "[httpdbg] FETCH %s %s\n", method, url ? url : "(null)");
        fprintf(stderr, "[httpdbg] fetch hdrs(len=%d):\n%s", (int)hdrs->len,
                (hdrs->len > 0) ? hdrs->cstr : "(empty)\n");
    }

    /* ---- Async path: spawn a worker thread, return pending Promise ---- */
    if(st->cb.http_request_worker != NULL) {
        var_t* resolve_fn = NULL;
        var_t* reject_fn = NULL;
        var_t* promise = promise_new_deferred(vm, &resolve_fn, &reject_fn);
        if(promise != NULL && resolve_fn != NULL && reject_fn != NULL) {
            fetch_job_t* j = (fetch_job_t*)mario_malloc(sizeof(fetch_job_t));
            if(j != NULL) {
                memset(j, 0, sizeof(*j));
                j->method  = fetch_strdup(method);
                j->url     = fetch_strdup(url);
                j->headers = (hdrs->len > 0) ? fetch_strdup(hdrs->cstr) : NULL;
                j->body    = fetch_strdup(bs);
                j->ctx     = web_ctx(vm);
                j->worker_fn = st->cb.http_request_worker;
                j->resolve = resolve_fn;  /* owned ref from promise_new_deferred */
                j->reject  = reject_fn;   /* owned ref */
                j->vm      = vm;
                j->done    = 0;
                /* Link into global list and spawn worker. */
                pthread_mutex_lock(&g_fetch_mtx);
                j->next = g_fetch_head;
                g_fetch_head = j;
                pthread_mutex_unlock(&g_fetch_mtx);
                g_eweb_fetch_spawned = 1;
                /* Host policy (earliest open): pinterest.com puts the initial data
                 * fetch on the critical path to the first hydration commit, so open
                 * the settlement gate at the first fetch spawn for that host instead
                 * of waiting for a commit that depends on the fetch. Complements the
                 * document-URL check in js_web_fetch_poll. */
                if(strstr(url, "pinterest.com") != NULL) {
                    g_eweb_first_commit = 1;
                    s_pin_nogate = 1;
                }

                pthread_t tid;
                pthread_attr_t attr;
                pthread_attr_init(&attr);
                pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                /* BearSSL TLS + response buffering recurse deeper than the
                 * default 512 KB pthread stack on some bundles; a stack-guard
                 * fault here surfaces as EXC_BAD_ACCESS(code=2) in memmove. */
                pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
                if(FETCHDBG())
                    fprintf(stderr, "[fetchdbg] %.1f SPAWN url=%s\n",
                            fetch_dbg_ms(), j->url ? j->url : "-");
                int rc = pthread_create(&tid, &attr, fetch_worker_main, j);
                pthread_attr_destroy(&attr);
                if(rc != 0) {
                    /* Spawn failed: unlink, settle synchronously as fallback. */
                    pthread_mutex_lock(&g_fetch_mtx);
                    fetch_job_t** pp = &g_fetch_head;
                    while(*pp) { if(*pp == j) { *pp = j->next; break; } pp = &(*pp)->next; }
                    pthread_mutex_unlock(&g_fetch_mtx);
                    /* Perform sync request as fallback */
                    j->ok = st->cb.http_request_worker(j->ctx, j->method, j->url,
                                                       j->headers, j->body,
                                                       &j->status, &j->rbody, &j->rhdrs,
                                                       &j->body_len);
                    j->done = 1;
                    /* Put on done list so poll settles it next tick */
                    pthread_mutex_lock(&g_fetch_mtx);
                    j->next = g_fetch_done;
                    g_fetch_done = j;
                    pthread_mutex_unlock(&g_fetch_mtx);
                }
                mstr_free(hdrs);
                mstr_free(body);
                mstr_free(us);
                return promise;  /* pending; poll will settle it */
            }
            /* malloc failed: release refs, fall through to sync */
            var_unref(resolve_fn);
            var_unref(reject_fn);
            var_unref(promise);
        }
        /* promise creation failed: fall through to sync path */
    }

    /* ---- Sync path (fallback or no worker callback) ---- */
    int sync_body_len = 0;
    bool ok = (st->cb.http_request != NULL) &&
              st->cb.http_request(web_ctx(vm), method, url,
                                  (hdrs->len > 0) ? hdrs->cstr : NULL, bs,
                                  &status, &out_body, &out_hdrs, &sync_body_len);
    mstr_free(hdrs);
    mstr_free(body);

    var_t* result = NULL;
    if(ok) {
        result = response_new(vm, status, url,
                              (out_body != NULL) ? out_body : "",
                              (out_hdrs != NULL) ? out_hdrs : "",
                              sync_body_len);
    }
    mstr_free(us);
    if(out_body != NULL) mario_free(out_body);
    if(out_hdrs != NULL) mario_free(out_hdrs);

    if(!ok) {
        /* A network failure rejects; an HTTP 4xx/5xx resolves with ok == false,
         * matching fetch's contract. */
        var_t* reason = var_new_str(vm, "TypeError: network request failed");
        var_t* p = web_promise(vm, "reject", reason);
        if(p != NULL) return p;
        return reason;
    }
    var_t* p = web_promise(vm, "resolve", result);
    if(p != NULL) return p;
    return result;
}

/* Abandon every fetch job owned by `vm` before vm_close() frees it. The job's
 * __resolve/__reject closures are var_ref'd into `vm`, and the global job lists
 * outlive the VM, so settling them after a navigation would call dangling
 * closures (heap-use-after-free on the freed VM region). Runs on the engine
 * thread (resetJsVm), serialized with js_web_fetch_poll and the detached
 * workers by g_fetch_mtx. */
void js_web_fetch_purge_vm(vm_t* vm) {
    if(vm == NULL) return;
    pthread_mutex_lock(&g_fetch_mtx);
    /* Completed jobs: no worker touches them any more, so free them outright.
     * Drop the closure refs first - still valid because `vm` is not closed
     * until after this returns; the promise object keeps its own ref, so this
     * only releases the job's extra reference. */
    fetch_job_t* d = g_fetch_done;
    g_fetch_done = NULL;
    while(d != NULL) {
        fetch_job_t* n = d->next;
        if(d->vm == vm) {
            if(d->resolve != NULL) var_unref(d->resolve);
            if(d->reject  != NULL) var_unref(d->reject);
            d->resolve = NULL; d->reject = NULL;
            if(d->xhr_self != NULL) { var_unref(d->xhr_self); d->xhr_self = NULL; }
            fetch_job_free(d);
        } else {
            d->next = g_fetch_done;   /* belongs to another live VM: keep */
            g_fetch_done = d;
        }
        d = n;
    }
    /* In-flight jobs: a detached worker still owns the struct and will write
     * results into it, then move it to g_fetch_done. Do NOT free it here - only
     * drop the VM-owned closure refs and clear vm so the poll treats it as
     * abandoned (releases the struct unsettled once the worker is done). */
    for(fetch_job_t* h = g_fetch_head; h != NULL; h = h->next) {
        if(h->vm == vm) {
            if(h->resolve != NULL) var_unref(h->resolve);
            if(h->reject  != NULL) var_unref(h->reject);
            h->resolve = NULL; h->reject = NULL;
            if(h->xhr_self != NULL) { var_unref(h->xhr_self); h->xhr_self = NULL; }
            h->vm = NULL;
        }
    }
    pthread_mutex_unlock(&g_fetch_mtx);
}

/* ------------------------------------------------------------------ */
/* js_web_fetch_poll: drain completed async-fetch jobs on the VM thread */
/* ------------------------------------------------------------------ */

int js_web_fetch_poll(vm_t* vm) {
    if(vm == NULL) return 0;

    fetch_job_t* xhr_batch = NULL;   /* completed XHR jobs: always drain */
    int gate_closed = 0;             /* plain fetch settlement held by the gate */

    /* First-commit gate. Settling a fetch BEFORE the initial hydration render has
     * committed flips the react-query cache mid-render: client output diverges
     * from SSR (#519) or a setState lands in a live workInProgress and corrupts
     * the fiber tree (#156). A browser cannot hit this because its hydration is
     * an atomic ~ms pass; ours spans tens of seconds of wall time. The QADD
     * probe (observer subscribe, i.e. the first commit's passive flush) sets
     * g_eweb_first_commit, so defer settlement until then. A 60 s deadline
     * force-drains so a page that never commits can't stall the network. */
    {
        static uint64_t s_defer_since = 0;
        static uint64_t s_gate_open_at = 0;
        int have_plain = 0;
        /* A/B switch: settle fetches immediately (browser-like) instead of waiting for
         * the first hydration commit. Used to test whether the deferred settlement is
         * what lets React clear suspendedLanes / commit the fallback before the
         * suspense wakeable resolves (making ping+retry no-ops). */
        static int s_nogate = -1;
        if(s_nogate < 0) s_nogate = (getenv("EWEB_FETCH_NOGATE") != NULL) ? 1 : 0;
        if(s_nogate) g_eweb_first_commit = 1;
        /* Host policy: some SPAs put the initial data fetch on the critical path to
         * the first hydration commit - pinterest.com's landing page suspends the
         * whole tree on /_/graphql/, so deferring settlement until a commit that can
         * only happen after that fetch deadlocks to the 60 s deadline, by which time
         * hydration has wedged and the page renders blank. Pure-CSR apps are the same
         * shape one step further: taobao.com/tmall.com (ice.js, renderMode=CSR) ship an
         * empty #ice-container, so the FIRST commit itself is driven by the data fetch
         * and the defer-until-commit gate is circular. For those hosts the deferred
         * path is strictly worse than the (browser-like) immediate path, so open the
         * gate at once; github.com keeps the deferred path that fixes #519/#156. */
        static int s_host_nogate = -1;
        if(s_host_nogate < 0) {
            char* u = web_current_url(vm);
            if(u != NULL) {
                if(u[0] != '\0')
                    s_host_nogate = (strstr(u, "pinterest.com") != NULL ||
                                     strstr(u, "taobao.com")    != NULL ||
                                     strstr(u, "tmall.com")     != NULL) ? 1 : 0;
                mario_free(u);
            }
        }
        if(s_host_nogate == 1) { g_eweb_first_commit = 1; s_pin_nogate = 1; }
        uint64_t now = (uint64_t)js_dom_monotonic_ms();
        /* The hydration gate only governs plain fetch() promise settlement.
         * Async XHR jobs must drain regardless: amap's tile/style/init XHRs
         * were parked behind a gate that never opened (no react-query commit
         * on that page), leaving every request pending and the map gray.
         * Split the completed XHR jobs off the done list up front so the
         * defer/grace holds below cannot starve them. */
        pthread_mutex_lock(&g_fetch_mtx);
        fetch_job_t** pp = &g_fetch_done;
        while(*pp != NULL) {
            fetch_job_t* q = *pp;
            if(q->xhr_self != NULL) {
                *pp = q->next;
                q->next = xhr_batch;
                xhr_batch = q;
            } else {
                /* data: URLs are in-memory payloads (baidu-map's text atlas
                 * PNG is fetched this way inside the tile worker): no network,
                 * no react-query cache to flip - the gate only applies to
                 * real http(s) fetch jobs. */
                if(q->url == NULL || strncmp(q->url, "data:", 5) != 0)
                    have_plain = 1;
                pp = &q->next;
            }
        }
        pthread_mutex_unlock(&g_fetch_mtx);
        /* Async XHR bypasses the hydration gate entirely: it serves Angular
         * CGI chains (wx) whose completion events must land promptly, and the
         * gate's react-query/SSR rationale does not apply to XHR. */
        if(have_plain && !g_eweb_first_commit) {
            if(s_defer_since == 0) s_defer_since = now;
            if(now - s_defer_since < 60000) gate_closed = 1;  /* wait for commit */
        }
        if(!gate_closed) s_defer_since = 0;
        /* Post-commit grace period: the gate opens at commitRoot entry, but the
         * suspended boundary's passive effects (observer subscribe, wakeable
         * attach) flush after the commit returns. Settling inside that window
         * flips the query cache mid-flush and yields hydration mismatch #519,
         * so hold settlement a moment longer - still seconds earlier than the
         * old 60 s deadline. */
        if(!gate_closed && g_eweb_first_commit && have_plain && !s_pin_nogate) {
            static int s_grace_ms = -1;
            if(s_grace_ms < 0) {
                const char* ge = getenv("EWEB_FETCH_GRACE_MS");
                s_grace_ms = ge ? atoi(ge) : 2000;
                if(s_grace_ms < 0) s_grace_ms = 0;
            }
            if(s_gate_open_at == 0) s_gate_open_at = now;
            if(now - s_gate_open_at < (uint64_t)s_grace_ms) gate_closed = 1;
        }
    }

    /* Snapshot the done list under the mutex (only when the gate is open;
     * while it is closed the plain fetch jobs stay parked for a later poll).
     * The XHR batch split off above always drains. */
    fetch_job_t* batch = NULL;
    if(!gate_closed) {
        pthread_mutex_lock(&g_fetch_mtx);
        batch = g_fetch_done;
        g_fetch_done = NULL;
        pthread_mutex_unlock(&g_fetch_mtx);
    }
    if(xhr_batch != NULL) {
        fetch_job_t* tail = xhr_batch;
        while(tail->next != NULL) tail = tail->next;
        tail->next = batch;
        batch = xhr_batch;
    }

    int settled = 0;
    while(batch != NULL) {
        fetch_job_t* j = batch;
        batch = j->next;
        j->next = NULL;

        /* Async XHR job: write the response fields on the VM thread and fire
         * the completion events. xhr_self holds the owned ref taken at spawn;
         * purge_vm unrefs+nulls it on navigation, so a purged job falls into
         * the abandoned branch below. */
        if(j->xhr_self != NULL) {
            if(j->vm == vm) {
                var_t* self = j->xhr_self;
                if(vm->propagating_err != NULL) vm_report_uncaught(vm);
                if(j->ok) {
                    web_set_str(vm, self, XHR_RESP_HDRS, (j->rhdrs != NULL) ? j->rhdrs : "");
                    web_set_int(vm, self, "status", j->status);
                    web_set_str(vm, self, "statusText", "");
                    web_set_str(vm, self, "responseText", (j->rbody != NULL) ? j->rbody : "");
                    xhr_set_response(vm, self, j->rbody, j->body_len);
                    web_set_str(vm, self, "responseURL", j->url);
                } else {
                    web_set_str(vm, self, XHR_RESP_HDRS, "");
                    web_set_int(vm, self, "status", 0);
                    web_set_str(vm, self, "statusText", "");
                    web_set_str(vm, self, "responseText", "");
                    web_set_str(vm, self, "response", "");
                }
                xhr_fire_completion(vm, self, j->ok);
                if(vm->propagating_err != NULL) vm_report_uncaught(vm);
                var_unref(self);
                /* TEMP EWEB_FETCHDBG: name the drained XHR (the plain-fetch
                 * SETTLE line below never fires on this branch). */
                if(FETCHDBG())
                    fprintf(stderr, "[fetchdbg] %.1f XHR-SETTLE url=%s ok=%d status=%d\n",
                            fetch_dbg_ms(), j->url ? j->url : "-", (int)j->ok, (int)j->status);
            } else if(FETCHDBG()) {
                fprintf(stderr, "[fetchdbg] %.1f XHR-VM-MISMATCH url=%s\n",
                        fetch_dbg_ms(), j->url ? j->url : "-");
            }
            fetch_job_free(j);
            settled++;
            continue;
        }

        /* Abandoned job: js_web_fetch_purge_vm() closed out its owning VM (a
         * navigation freed the VM that held these closures) and dropped the
         * resolve/reject refs, nulling them. There is nothing to settle on -
         * building a Response or calling a NULL/dangling closure here would
         * touch the dead VM. Release the struct (its rbody/rhdrs/strings are
         * plain heap, not VM memory) and move on. */
        if(j->resolve == NULL && j->reject == NULL) {
            fetch_job_free(j);
            settled++;
            continue;
        }

        /* Error-state isolation (same pattern as js_fire_timer): clear any
         * residual propagating_err so one failed settlement does not poison
         * the next. */
        if(vm->propagating_err != NULL) vm_report_uncaught(vm);

        if(j->ok) {
            /* Build the Response object on the VM thread. */
            var_t* resp = response_new(vm, j->status, j->url,
                                       (j->rbody != NULL) ? j->rbody : "",
                                       (j->rhdrs != NULL) ? j->rhdrs : "",
                                       j->body_len);
            /* Settle: call resolve(response) */
            var_t* args = var_new_array(vm);
            var_array_add(args, resp);
            var_t* ret = call_m_func(vm, NULL, j->resolve, args);
            var_unref(args);
            if(ret != NULL) var_unref(ret);
        } else {
            /* Network failure: call reject(TypeError) */
            var_t* reason = var_new_str(vm, "TypeError: network request failed");
            var_t* args = var_new_array(vm);
            var_array_add(args, reason);
            var_t* ret = call_m_func(vm, NULL, j->reject, args);
            var_unref(args);
            if(ret != NULL) var_unref(ret);
        }

        if(vm->propagating_err != NULL) vm_report_uncaught(vm);

        if(FETCHDBG())
            fprintf(stderr, "[fetchdbg] %.1f SETTLE url=%s ok=%d\n",
                    fetch_dbg_ms(), j->url ? j->url : "-", (int)j->ok);

        /* Release owned refs and free the job. */
        var_unref(j->resolve);
        var_unref(j->reject);
        fetch_job_free(j);
        settled++;
    }
    return settled;
}

/* ------------------------------------------------------------------ */
/* Request / Blob / FormData                                          */
/*                                                                    */
/* github's fetch-utilities wrapper builds `new Request(url, init)`   */
/* before calling fetch() and react-query's queryFn dies on the       */
/* missing global with a TypeError it swallows - the tree-commit-info */
/* Deferred queries then never reach the network. These are the       */
/* minimum-faithful shapes: Request carries url/method/headers/body   */
/* (fetch() reads them back off the instance), Blob is a string       */
/* wrapper, FormData a name/value list that fetch serialises as       */
/* application/x-www-form-urlencoded.                                 */
/* ------------------------------------------------------------------ */
static bool web_has_hidden(var_t* v, const char* key) {
    return (v != NULL && v->type == V_OBJECT && get_obj(v, key) != NULL);
}
static void web_hide(node_t* n) {
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
}

/* Flatten any headers init form (string block, [[k,v],...], Headers
 * instance, plain {k: v}) into the "\r\n"-joined request block. */
static void web_headers_into(vm_t* vm, var_t* h, mstr_t* hdrs) {
    (void)vm;
    if(h == NULL) return;
    if(h->type == V_STRING) {
        const char* hs = var_get_str(h);
        if(hs != NULL) mstr_append(hdrs, hs);
        return;
    }
    if(h->type != V_OBJECT) return;
    var_t* blk = get_obj(h, XHR_RESP_HDRS);   /* Headers instance */
    if(blk != NULL && blk->type == V_STRING) {
        const char* hs = var_get_str(blk);
        if(hs != NULL) mstr_append(hdrs, hs);
        return;
    }
    if(h->is_array) {
        int n = (int)var_array_size(h);
        for(int i = 0; i < n; ++i) {
            node_t* nd = var_array_get(h, i);
            if(nd == NULL || nd->var == NULL || !nd->var->is_array) continue;
            node_t* kn = var_array_get(nd->var, 0);
            node_t* vn = var_array_get(nd->var, 1);
            if(kn == NULL || kn->var == NULL) continue;
            mstr_t* tmp = mstr_new("");
            mstr_append(hdrs, js_cstr(kn->var, tmp));
            mstr_append(hdrs, ": ");
            mstr_reset(tmp);
            if(vn != NULL && vn->var != NULL) mstr_append(hdrs, js_cstr(vn->var, tmp));
            mstr_append(hdrs, "\r\n");
            mstr_free(tmp);
        }
        return;
    }
    hdr_obj_ctx hc;
    hc.out = hdrs;
    hash_map_iterate(&h->children, hdr_obj_each, &hc);
}

/* true when the header block already carries `name` (case-insensitive). */
static bool web_hdr_block_has(const char* block, const char* name) {
    if(block == NULL || name == NULL) return false;
    size_t nl = strlen(name);
    const char* p = block;
    while(p != NULL && *p != 0) {
        const char* eol = strstr(p, "\r\n");
        size_t llen = (eol != NULL) ? (size_t)(eol - p) : strlen(p);
        if(llen > nl + 1 && p[nl] == ':' && strncasecmp(p, name, nl) == 0) return true;
        p = (eol != NULL) ? eol + 2 : NULL;
    }
    return false;
}

static var_t* native_request_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* input = js_arg(env, 0);
    var_t* init  = js_arg(env, 1);

    const char* url = "";
    const char* method = "GET";
    var_t* src_headers = NULL;
    var_t* src_body = NULL;
    const char* credentials = "same-origin";
    const char* mode = "cors";
    const char* cache = "default";
    const char* redirect = "follow";
    var_t* signal = NULL;   /* AbortSignal passthrough: request.signal must stay
                             * the caller's live signal (react-router attaches an
                             * "abort" listener to it inside callLoader). */
    if(input != NULL && input->type == V_OBJECT) {
        var_t* u = get_obj(input, "url");
        if(u != NULL && var_get_str(u) != NULL) url = var_get_str(u);
        var_t* m = get_obj(input, "method");
        if(m != NULL && var_get_str(m) != NULL) method = var_get_str(m);
        src_headers = get_obj(input, "headers");
        src_body = get_obj(input, REQ_BODY);
        var_t* c = get_obj(input, "credentials");
        if(c != NULL && var_get_str(c) != NULL) credentials = var_get_str(c);
        var_t* sg = get_obj(input, "signal");
        if(sg != NULL && sg->type == V_OBJECT) signal = sg;
    }
    else if(input != NULL && input->type == V_STRING) {
        url = var_get_str(input);
    }
    if(init != NULL && init->type == V_OBJECT) {
        var_t* m = get_obj(init, "method");
        if(m != NULL && var_get_str(m) != NULL) method = var_get_str(m);
        var_t* h = get_obj(init, "headers");
        if(h != NULL) src_headers = h;
        var_t* b = get_obj(init, "body");
        if(b != NULL && b->type != V_UNDEF && b->type != V_NULL) src_body = b;
        var_t* c = get_obj(init, "credentials");
        if(c != NULL && var_get_str(c) != NULL) credentials = var_get_str(c);
        var_t* mo = get_obj(init, "mode");
        if(mo != NULL && var_get_str(mo) != NULL) mode = var_get_str(mo);
        var_t* ca = get_obj(init, "cache");
        if(ca != NULL && var_get_str(ca) != NULL) cache = var_get_str(ca);
        var_t* rd = get_obj(init, "redirect");
        if(rd != NULL && var_get_str(rd) != NULL) redirect = var_get_str(rd);
        var_t* sg = get_obj(init, "signal");
        if(sg != NULL && sg->type == V_OBJECT) signal = sg;
    }

    web_set_str(vm, self, "url", (url != NULL) ? url : "");
    web_set_str(vm, self, "method", (method != NULL) ? method : "GET");
    web_set_str(vm, self, "credentials", credentials);
    web_set_str(vm, self, "mode", mode);
    web_set_str(vm, self, "cache", cache);
    web_set_str(vm, self, "redirect", redirect);
    web_set_str(vm, self, "referrer", "");
    web_set_str(vm, self, "integrity", "");
    web_set_str(vm, self, "destination", "");
    var_add(self, "signal", (signal != NULL) ? signal : var_new_null(vm));
    var_add(self, "bodyUsed", var_new_bool(vm, false));

    /* headers: always expose a Headers instance. */
    mstr_t* hb = mstr_new("");
    web_headers_into(vm, src_headers, hb);
    var_add(self, "headers", headers_new(vm, hb->cstr));
    mstr_free(hb);

    /* body: FormData/Blob/Request collapse to their text form. */
    mstr_t* bb = mstr_new("");
    if(src_body != NULL) {
        if(web_has_hidden(src_body, FD_ENTRIES)) {
            var_t* e = get_obj(src_body, FD_ENTRIES);
            usp_serialize_into(e, bb);
        }
        else if(web_has_hidden(src_body, BLOB_TEXT)) {
            var_t* t = get_obj(src_body, BLOB_TEXT);
            if(t != NULL && var_get_str(t) != NULL) mstr_append(bb, var_get_str(t));
        }
        else if(src_body->type == V_STRING) {
            mstr_append(bb, var_get_str(src_body));
        }
        else {
            mstr_t* tmp = mstr_new("");
            mstr_append(bb, js_cstr(src_body, tmp));
            mstr_free(tmp);
        }
    }
    web_hide(var_add(self, REQ_BODY, var_new_str(vm, bb->cstr)));
    mstr_free(bb);
    return NULL;
}

static var_t* native_request_clone(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return var_new_null(vm);
    var_t* r = new_obj(vm, CLS_REQUEST, 0);
    if(r == NULL) return var_new_null(vm);
    const char* keys[] = { "url", "method", "credentials", "mode", "cache",
                           "redirect", "referrer", "integrity", "destination" };
    for(int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); ++i) {
        var_t* v = get_obj(self, keys[i]);
        web_set_str(vm, r, keys[i], (v != NULL && var_get_str(v) != NULL) ? var_get_str(v) : "");
    }
    var_t* h = get_obj(self, "headers");
    var_add(r, "headers", (h != NULL) ? h : headers_new(vm, ""));
    var_t* b = get_obj(self, REQ_BODY);
    web_hide(var_add(r, REQ_BODY, var_new_str(vm, (b != NULL && var_get_str(b) != NULL) ? var_get_str(b) : "")));
    var_add(r, "bodyUsed", var_new_bool(vm, false));
    var_t* sg = get_obj(self, "signal");
    var_add(r, "signal", (sg != NULL && sg->type == V_OBJECT) ? sg : var_new_null(vm));
    return r;
}

static var_t* native_request_text(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* b = (self != NULL) ? get_obj(self, REQ_BODY) : NULL;
    var_t* s = var_new_str(vm, (b != NULL && var_get_str(b) != NULL) ? var_get_str(b) : "");
    var_t* p = web_promise(vm, "resolve", s);
    return (p != NULL) ? p : s;
}

static var_t* native_request_json(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* b = (self != NULL) ? get_obj(self, REQ_BODY) : NULL;
    var_t* t = var_new_str(vm, (b != NULL && var_get_str(b) != NULL) ? var_get_str(b) : "");
    var_t* json_cls = var_find_own_member_var(vm->root, "JSON");
    var_t* parse = web_static_func(vm, "JSON", "parse");
    var_t* parsed = NULL;
    if(json_cls != NULL && parse != NULL) {
        var_t* args = var_new_array(vm);
        var_array_add(args, t);
        parsed = call_m_func(vm, json_cls, parse, args);
        var_unref(args);
    }
    if(parsed == NULL || parsed->type == V_UNDEF) {
        var_t* reason = var_new_str(vm, "SyntaxError: unexpected token in JSON");
        var_t* p = web_promise(vm, "reject", reason);
        return (p != NULL) ? p : reason;
    }
    var_t* p = web_promise(vm, "resolve", parsed);
    return (p != NULL) ? p : parsed;
}

static var_t* native_blob_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    mstr_t* txt = mstr_new("");
    mstr_t* bin = mstr_new("");
    int has_bin = 0;
    var_t* parts = js_arg(env, 0);
    if(parts != NULL && parts->type == V_OBJECT && parts->is_array) {
        int n = (int)var_array_size(parts);
        for(int i = 0; i < n; ++i) {
            node_t* nd = var_array_get(parts, i);
            if(nd == NULL || nd->var == NULL) continue;
            if(web_has_hidden(nd->var, BLOB_TEXT)) {
                var_t* t = get_obj(nd->var, BLOB_TEXT);
                if(t != NULL && var_get_str(t) != NULL) {
                    mstr_append(txt, var_get_str(t));
                    mstr_append(bin, var_get_str(t));
                }
            }
            else if(web_has_hidden(nd->var, BLOB_BUF)) {
                var_t* ab = get_obj(nd->var, BLOB_BUF);
                if(ab != NULL && var_is_arraybuffer(ab)) {
                    mstr_append_n(bin, (const char*)ab->value, (uint32_t)ab->size);
                    has_bin = 1;
                }
            }
            else if(var_is_arraybuffer(nd->var)) {
                mstr_append_n(bin, (const char*)nd->var->value, (uint32_t)nd->var->size);
                has_bin = 1;
            }
            else if(var_is_typedarray(nd->var) || var_is_dataview(nd->var)) {
                /* BlobPart includes ArrayBufferView: amap's icon loader does
                 * new Blob([new Uint8Array(pngBytes)]). Without this the view
                 * fell into the string coercion below ("[object Uint8Array]"),
                 * the PNG decode failed and every map icon stayed LOADING. */
                var_t* buf = var_find_member_var(nd->var, "buffer");
                var_t* offv = var_find_member_var(nd->var, "byteOffset");
                var_t* blv = var_find_member_var(nd->var, "byteLength");
                int64_t off = (offv != NULL) ? var_get_int64(offv) : 0;
                int64_t bl = (blv != NULL) ? var_get_int64(blv) : 0;
                if(buf != NULL && buf->value != NULL && off >= 0 && bl > 0 &&
                   (uint64_t)(off + bl) <= (uint64_t)buf->size) {
                    mstr_append_n(bin, (const char*)buf->value + off, (uint32_t)bl);
                    has_bin = 1;
                }
            }
            else if(nd->var->type == V_STRING) {
                mstr_append(txt, var_get_str(nd->var));
                mstr_append(bin, var_get_str(nd->var));
            }
            else {
                mstr_t* tmp = mstr_new("");
                mstr_append(txt, js_cstr(nd->var, tmp));
                mstr_append(bin, tmp->cstr);
                mstr_free(tmp);
            }
        }
    }
    else if(parts != NULL && parts->type == V_STRING) {
        mstr_append(txt, var_get_str(parts));
        mstr_append(bin, var_get_str(parts));
    }
    const char* type = "";
    var_t* opts = js_arg(env, 1);
    if(opts != NULL && opts->type == V_OBJECT) {
        var_t* t = get_obj(opts, "type");
        if(t != NULL && var_get_str(t) != NULL) type = var_get_str(t);
    }
    vm->gc.gc_defer++;
    if(has_bin) {
        /* Binary payload: keep the bytes (embedded NULs included). */
        var_t* ab = web_arraybuffer(vm, (const uint8_t*)bin->cstr, (uint32_t)bin->len);
        if(ab != NULL) {
            node_t* bn = var_add(self, BLOB_BUF, ab);
            if(bn != NULL) { bn->invisable = 1; bn->be_unenumerable = 1; }
        }
        web_set_int(vm, self, "size", (int)bin->len);
    } else {
        web_hide(var_add(self, BLOB_TEXT, var_new_str(vm, txt->cstr)));
        web_set_int(vm, self, "size", (int)txt->len);
    }
    web_set_str(vm, self, "type", type);
    vm->gc.gc_defer--;
    mstr_free(txt);
    mstr_free(bin);
    return NULL;
}

static var_t* native_blob_text(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* t = (self != NULL) ? get_obj(self, BLOB_TEXT) : NULL;
    var_t* s = NULL;
    if(t != NULL && var_get_str(t) != NULL) s = var_new_str(vm, var_get_str(t));
    else {
        var_t* ab = (self != NULL) ? get_obj(self, BLOB_BUF) : NULL;
        if(ab != NULL && var_is_arraybuffer(ab))
            s = var_new_str_bin(vm, (const char*)ab->value, (uint32_t)ab->size);
    }
    if(s == NULL) s = var_new_str(vm, "");
    var_t* p = web_promise(vm, "resolve", s);
    return (p != NULL) ? p : s;
}

static var_t* native_blob_slice(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* t = (self != NULL) ? get_obj(self, BLOB_TEXT) : NULL;
    const char* s = (t != NULL) ? var_get_str(t) : NULL;
    int len = (s != NULL) ? (int)strlen(s) : 0;
    int beg = 0, end = len;
    var_t* a0 = js_arg(env, 0);
    var_t* a1 = js_arg(env, 1);
    if(a0 != NULL && (a0->type == V_INT || a0->type == V_FLOAT || a0->type == V_FLOAT64))
        beg = var_get_int(a0);
    if(a1 != NULL && (a1->type == V_INT || a1->type == V_FLOAT || a1->type == V_FLOAT64))
        end = var_get_int(a1);
    if(beg < 0) beg = len + beg;
    if(end < 0) end = len + end;
    if(beg < 0) beg = 0;
    if(end > len) end = len;
    var_t* r = new_obj(vm, CLS_BLOB, 0);
    if(r == NULL) return var_new_null(vm);
    char* sub = js_strndup((s != NULL) ? s + beg : "", (uint32_t)(end > beg ? end - beg : 0));
    web_hide(var_add(r, BLOB_TEXT, var_new_str(vm, sub)));
    web_set_int(vm, r, "size", (int)strlen(sub));
    web_set_str(vm, r, "type", "");
    mario_free(sub);
    return r;
}

/* ------------------------------------------------------------------ */
/* ImageBitmap (createImageBitmap)                                     */
/* ------------------------------------------------------------------ */
#define CLS_IMAGEBITMAP "ImageBitmap"
typedef struct {
    void* surf;          /* embedder-owned decoded surface */
    int   w, h;
    int   closed;
    int   flip;          /* imageOrientation:flipY applied at decode (surface pre-flipped) */
    int   borrowed;      /* surface owned by the container (img element source): never image_free */
    void* ctx;           /* embedder ctx for image_free */
    js_web_state* st;
} web_ib_t;

static void web_ib_free(void* p) {
    web_ib_t* ib = (web_ib_t*)p;
    if(ib == NULL) return;
    if(!ib->closed && !ib->borrowed && ib->surf != NULL && ib->st != NULL &&
       ib->st->cb.image_free != NULL)
        ib->st->cb.image_free(ib->ctx, ib->surf);
    mario_free(ib);
}

/* Cross-bridge accessor: the GL texImage2D / 2D drawImage source resolvers
 * hand the decoded surface back to the embedder pixel paths. */
void* js_web_imagebitmap_surface(var_t* v, int* w, int* h) {
    if(w != NULL) *w = 0;
    if(h != NULL) *h = 0;
    if(v == NULL || v->value == NULL) return NULL;
    var_t* proto = var_get_prototype(v);
    const char* cn = (proto != NULL)
        ? var_get_str(var_find_own_member_var(proto, "__class_name")) : NULL;
    if(cn == NULL || strcmp(cn, CLS_IMAGEBITMAP) != 0) return NULL;
    web_ib_t* ib = (web_ib_t*)v->value;
    if(ib->closed || ib->surf == NULL) return NULL;
    if(w != NULL) *w = ib->w;
    if(h != NULL) *h = ib->h;
    return ib->surf;
}

/* Whether the ImageBitmap's surface was pre-flipped at decode
 * (imageOrientation:flipY). The GL upload path XORs this with
 * UNPACK_FLIP_Y_WEBGL so a flipY bitmap is not flipped twice (which rendered
 * baidu's glyph atlas upside down). 0 for any non-ImageBitmap var. */
int js_web_imagebitmap_flipped(var_t* v) {
    if(v == NULL || v->value == NULL) return 0;
    var_t* proto = var_get_prototype(v);
    const char* cn = (proto != NULL)
        ? var_get_str(var_find_own_member_var(proto, "__class_name")) : NULL;
    if(cn == NULL || strcmp(cn, CLS_IMAGEBITMAP) != 0) return 0;
    web_ib_t* ib = (web_ib_t*)v->value;
    return ib->closed ? 0 : ib->flip;
}

static var_t* native_ib_close(vm_t* vm, var_t* env, void* data) {
    (void)data; (void)vm;
    var_t* self = js_this(env);
    web_ib_t* ib = (self != NULL) ? (web_ib_t*)self->value : NULL;
    if(ib != NULL && !ib->closed) {
        if(!ib->borrowed && ib->surf != NULL && ib->st != NULL &&
           ib->st->cb.image_free != NULL)
            ib->st->cb.image_free(ib->ctx, ib->surf);
        ib->surf = NULL;
        ib->closed = 1;
    }
    return NULL;
}

static var_t* web_ib_reject(vm_t* vm, const char* name, const char* msg) {
    if(getenv("EWEB_IBDBG") != NULL)
        fprintf(stderr, "[ibdbg] reject %s: %s\n", name, msg);
    var_t* ecls = var_find_member_var(vm->root, "Error");
    var_t* err = (ecls != NULL)
        ? var_new_obj(vm, var_get_prototype(ecls), NULL, NULL) : NULL;
    if(err == NULL) err = var_new_str(vm, msg);
    else {
        vm->gc.gc_defer++;
        var_add(err, "name", var_new_str(vm, name));
        var_add(err, "message", var_new_str(vm, msg));
        vm->gc.gc_defer--;
    }
    var_t* p = web_promise(vm, "reject", err);
    return (p != NULL) ? p : var_new_null(vm);
}

/* createImageBitmap(source, options): decode an encoded-image Blob (or
 * ArrayBuffer) through the embedder image decoder. baidu mapgl's tile worker
 * gates its whole text-atlas leg on self.createImageBitmap && self.Promise
 * and uploads the result as the symbol-layer texture; without it the map
 * renders geometry but never any labels. */
static var_t* native_createImageBitmap(vm_t* vm, var_t* env, void* data) {
    (void)data;
    js_web_state* st = web_state(vm);
    var_t* src = js_arg(env, 0);
    /* HTMLImageElement source: amap's DOM icon loader calls
     * createImageBitmap(img) once the <img> loaded. The container already
     * decoded it for layout - borrow that surface instead of re-decoding.
     * It stays container-owned (web_ib_t.borrowed guards image_free). */
    void* elem_surf = NULL; int elem_w = 0, elem_h = 0;
    if(src != NULL && src->value != NULL && st != NULL &&
       st->cb.bitmap_from_element != NULL && st->cb.bitmap_dims != NULL) {
        var_t* proto = var_get_prototype(src);
        const char* cn = (proto != NULL)
            ? var_get_str(var_find_own_member_var(proto, "__class_name")) : NULL;
        /* Some <img> wrappers (amap's `new Image()` icon loader) carry an empty
         * __class_name on their prototype but a correct @@S:toStringTag, so the
         * "Element" class check alone misses them and createImageBitmap rejects
         * a perfectly good HTMLImageElement. Accept the HTML*Element tag too;
         * bitmap_from_element still validates via the element's src attribute. */
        var_t* tagv = var_find_member_var(src, "@@S:toStringTag");
        const char* tag = (tagv != NULL) ? var_get_str(tagv) : NULL;
        int is_elem = (cn != NULL && strcmp(cn, "Element") == 0) ||
                      (tag != NULL && strncmp(tag, "HTML", 4) == 0 &&
                       strstr(tag, "Element") != NULL);
        if(is_elem) {
            elem_surf = st->cb.bitmap_from_element(web_ctx(vm), src->value);
            if(elem_surf != NULL)
                st->cb.bitmap_dims(web_ctx(vm), elem_surf, &elem_w, &elem_h);
            if(elem_surf == NULL || elem_w <= 0 || elem_h <= 0)
                return web_ib_reject(vm, "InvalidStateError",
                                     "createImageBitmap: image not loaded");
        }
    }
    const uint8_t* bytes = NULL; uint32_t len = 0;
    var_t* ab = (src != NULL) ? get_obj(src, BLOB_BUF) : NULL;
    if(ab != NULL && var_is_arraybuffer(ab)) {
        bytes = (const uint8_t*)ab->value; len = (uint32_t)ab->size;
    } else {
        var_t* t = (src != NULL) ? get_obj(src, BLOB_TEXT) : NULL;
        const char* s = (t != NULL) ? var_get_str(t) : NULL;
        if(s != NULL) { bytes = (const uint8_t*)s; len = (uint32_t)strlen(s); }
        else if(src != NULL && var_is_arraybuffer(src)) {
            bytes = (const uint8_t*)src->value; len = (uint32_t)src->size;
        }
        else if(src != NULL && (var_is_typedarray(src) || var_is_dataview(src))) {
            /* ImageBitmapSource includes ArrayBufferView: amap's SDF worker
             * decodes its icon atlas from a Uint8Array slice. Resolve the
             * backing buffer + byteOffset/byteLength like TextDecoder does. */
            var_t* buf = var_find_member_var(src, "buffer");
            var_t* offv = var_find_member_var(src, "byteOffset");
            var_t* blv = var_find_member_var(src, "byteLength");
            int64_t off = (offv != NULL) ? var_get_int64(offv) : 0;
            int64_t bl = (blv != NULL) ? var_get_int64(blv) : 0;
            if(buf != NULL && buf->value != NULL && off >= 0 && bl > 0 &&
               (uint64_t)(off + bl) <= (uint64_t)buf->size) {
                bytes = (const uint8_t*)buf->value + off;
                len = (uint32_t)bl;
            }
        }
    }
    if(elem_surf == NULL && (st == NULL || st->cb.image_decode == NULL))
        return web_ib_reject(vm, "NotSupportedError", "createImageBitmap: no decoder");
    if(elem_surf == NULL && (bytes == NULL || len == 0)) {
        /* TEMP DIAG: what source shape reached the unsupported branch? */
        if(getenv("EWEB_IBDBG") != NULL) {
            var_t* pr = (src != NULL) ? var_get_prototype(src) : NULL;
            const char* cn = (pr != NULL)
                ? var_get_str(var_find_own_member_var(pr, "__class_name")) : NULL;
            var_t* tag = (src != NULL) ? var_find_member_var(src, "@@S:toStringTag") : NULL;
            fprintf(stderr, "[ibdbg] unsupported src type=%d cls=%s tag=%s keys=",
                    src ? (int)src->type : -1, cn ? cn : "-",
                    (tag != NULL && var_get_str(tag) != NULL) ? var_get_str(tag) : "-");
            if(src != NULL && src->children.buckets != NULL) {
                int shown = 0;
                for(uint32_t b = 0; b < src->children.capacity && shown < 8; ++b)
                    for(hash_entry_t* e = src->children.buckets[b];
                        e != NULL && shown < 8; e = e->next)
                        if(e->key != NULL) { fprintf(stderr, "%s ", e->key); shown++; }
            }
            fprintf(stderr, " protokeys=");
            if(pr != NULL && pr->children.buckets != NULL) {
                int shown = 0;
                for(uint32_t b = 0; b < pr->children.capacity && shown < 12; ++b)
                    for(hash_entry_t* e = pr->children.buckets[b];
                        e != NULL && shown < 12; e = e->next)
                        if(e->key != NULL) { fprintf(stderr, "%s ", e->key); shown++; }
            }
            fprintf(stderr, "\n");
        }
        return web_ib_reject(vm, "TypeError", "createImageBitmap: unsupported source");
    }
    int flip = 0;
    var_t* opts = js_arg(env, 1);
    if(opts != NULL && opts->type == V_OBJECT) {
        var_t* o = get_obj(opts, "imageOrientation");
        const char* os = (o != NULL) ? var_get_str(o) : NULL;
        if(os != NULL && !strcmp(os, "flipY")) flip = 1;
    }
    int w = 0, h = 0;
    void* surf; int borrowed = 0;
    if(elem_surf != NULL) {
        /* Borrowed element surface: already decoded by the container, not
         * pre-flipped; image_free must never run on it. */
        surf = elem_surf; w = elem_w; h = elem_h; borrowed = 1; flip = 0;
    } else {
        surf = st->cb.image_decode(web_ctx(vm), bytes, (int)len, flip, &w, &h);
    }
    if(getenv("EWEB_IBDBG") != NULL)
        fprintf(stderr, "[ibdbg] create len=%u flip=%d surf=%p wh=%dx%d borrowed=%d\n",
                len, flip, surf, w, h, borrowed);
    if(surf == NULL || w <= 0 || h <= 0)
        return web_ib_reject(vm, "InvalidStateError", "createImageBitmap: decode failed");
    web_ib_t* ib = (web_ib_t*)mario_malloc((uint32_t)sizeof(web_ib_t));
    if(ib == NULL) {
        if(!borrowed && st->cb.image_free != NULL) st->cb.image_free(web_ctx(vm), surf);
        return web_ib_reject(vm, "InvalidStateError", "createImageBitmap: oom");
    }
    memset(ib, 0, sizeof(*ib));
    ib->surf = surf; ib->w = w; ib->h = h; ib->flip = flip; ib->borrowed = borrowed;
    ib->ctx = web_ctx(vm); ib->st = st;
    vm->gc.gc_defer++;
    var_t* obj = new_obj(vm, CLS_IMAGEBITMAP, 0);
    if(obj == NULL) {
        vm->gc.gc_defer--;
        if(!borrowed && st->cb.image_free != NULL) st->cb.image_free(web_ctx(vm), surf);
        mario_free(ib);
        return web_ib_reject(vm, "InvalidStateError", "createImageBitmap: oom");
    }
    obj->value = ib;
    obj->free_func = web_ib_free;
    web_set_int(vm, obj, "width", w);
    web_set_int(vm, obj, "height", h);
    var_t* p = web_promise(vm, "resolve", obj);
    vm->gc.gc_defer--;
    return (p != NULL) ? p : obj;
}

static var_t* fd_entries_var(vm_t* vm, var_t* self) {
    var_t* e = (self != NULL) ? get_obj(self, FD_ENTRIES) : NULL;
    if(e == NULL && self != NULL) {
        e = var_new_array(vm);
        web_hide(var_add(self, FD_ENTRIES, e));
    }
    return e;
}

static var_t* native_fd_ctor(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    fd_entries_var(vm, self);
    return NULL;
}

static var_t* native_fd_append(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = fd_entries_var(vm, self);
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    var_t* n = js_arg(env, 0);
    var_t* v = js_arg(env, 1);
    const char* ns = (n != NULL) ? js_cstr(n, a) : "";
    const char* vs = (v != NULL) ? js_cstr(v, b) : "";
    usp_add_entry(vm, e, ns, vs);
    mstr_free(a);
    mstr_free(b);
    return var_new_null(vm);
}

static var_t* native_fd_set(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = fd_entries_var(vm, self);
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    var_t* n = js_arg(env, 0);
    var_t* v = js_arg(env, 1);
    const char* ns = (n != NULL) ? js_cstr(n, a) : "";
    const char* vs = (v != NULL) ? js_cstr(v, b) : "";
    /* drop every existing pair with this name, then append the new one */
    int cnt = (int)var_array_size(e);
    for(int i = cnt - 1; i >= 0; --i) {
        node_t* pn = var_array_get(e, i);
        if(pn != NULL && pn->var != NULL &&
           strcmp(usp_pair_name(pn->var), ns) == 0)
            var_array_del(e, i);
    }
    usp_add_entry(vm, e, ns, vs);
    mstr_free(a);
    mstr_free(b);
    return var_new_null(vm);
}

static var_t* native_fd_get(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = (self != NULL) ? get_obj(self, FD_ENTRIES) : NULL;
    mstr_t* a = mstr_new("");
    var_t* n = js_arg(env, 0);
    const char* ns = (n != NULL) ? js_cstr(n, a) : "";
    var_t* r = NULL;
    int cnt = (e != NULL) ? (int)var_array_size(e) : 0;
    for(int i = 0; i < cnt && r == NULL; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn != NULL && pn->var != NULL &&
           strcmp(usp_pair_name(pn->var), ns) == 0)
            r = var_new_str(vm, usp_pair_value(pn->var));
    }
    mstr_free(a);
    return (r != NULL) ? r : var_new_null(vm);
}

static var_t* native_fd_getall(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = (self != NULL) ? get_obj(self, FD_ENTRIES) : NULL;
    mstr_t* a = mstr_new("");
    var_t* n = js_arg(env, 0);
    const char* ns = (n != NULL) ? js_cstr(n, a) : "";
    var_t* out = var_new_array(vm);
    int cnt = (e != NULL) ? (int)var_array_size(e) : 0;
    for(int i = 0; i < cnt; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn != NULL && pn->var != NULL &&
           strcmp(usp_pair_name(pn->var), ns) == 0)
            var_array_add(out, var_new_str(vm, usp_pair_value(pn->var)));
    }
    mstr_free(a);
    return out;
}

static var_t* native_fd_has(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = (self != NULL) ? get_obj(self, FD_ENTRIES) : NULL;
    mstr_t* a = mstr_new("");
    var_t* n = js_arg(env, 0);
    const char* ns = (n != NULL) ? js_cstr(n, a) : "";
    bool has = false;
    int cnt = (e != NULL) ? (int)var_array_size(e) : 0;
    for(int i = 0; i < cnt && !has; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn != NULL && pn->var != NULL &&
           strcmp(usp_pair_name(pn->var), ns) == 0)
            has = true;
    }
    mstr_free(a);
    return var_new_bool(vm, has);
}

static var_t* native_fd_delete(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = (self != NULL) ? get_obj(self, FD_ENTRIES) : NULL;
    mstr_t* a = mstr_new("");
    var_t* n = js_arg(env, 0);
    const char* ns = (n != NULL) ? js_cstr(n, a) : "";
    int cnt = (e != NULL) ? (int)var_array_size(e) : 0;
    for(int i = cnt - 1; i >= 0; --i) {
        node_t* pn = var_array_get(e, i);
        if(pn != NULL && pn->var != NULL &&
           strcmp(usp_pair_name(pn->var), ns) == 0)
            var_array_del(e, i);
    }
    mstr_free(a);
    return var_new_null(vm);
}

static var_t* native_fd_foreach(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = (self != NULL) ? get_obj(self, FD_ENTRIES) : NULL;
    var_t* cb = js_arg(env, 0);
    if(cb == NULL || !cb->is_func) return var_new_null(vm);
    int cnt = (e != NULL) ? (int)var_array_size(e) : 0;
    for(int i = 0; i < cnt; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn == NULL || pn->var == NULL) continue;
        var_t* args = var_new_array(vm);
        var_array_add(args, var_new_str(vm, usp_pair_value(pn->var)));
        var_array_add(args, var_new_str(vm, usp_pair_name(pn->var)));
        var_array_add(args, self);
        var_array_reverse(args); /* call_m_func expects the last arg at index 0 */
        var_t* r = call_m_func(vm, NULL, cb, args);
        var_unref(args);
        if(r != NULL) var_unref(r);
    }
    return var_new_null(vm);
}

/* ------------------------------------------------------------------ */
/* URLSearchParams / URL                                              */
/*                                                                    */
/* Both are real browser globals that pages (and core-js's URL        */
/* modules) reference by bare name. mario resolves a bare global      */
/* against vm->root, NOT against `window`/globalThis, so a polyfill   */
/* that only does `globalThis.URLSearchParams = ...` stays invisible  */
/* to `var kO = URLSearchParams` - which is exactly the top-level     */
/* reference in core-js's web.url-search-params.iterable module that  */
/* surfaced as `Uncaught Error: 'URLSearchParams' undefined!`. These  */
/* natives live on vm->root (vm_new_class) so the bare name resolves. */
/* ------------------------------------------------------------------ */

#define CLS_URLSP   "URLSearchParams"
#define CLS_URL     "URL"
#define USP_ENTRIES "@@entries"   /* array of [name, value] string pairs */
#define URL_SP      "@@sp"        /* URL's live URLSearchParams */

/* application/x-www-form-urlencoded serializer: keep the alphanumerics and
 * "*-._", turn space into '+', percent-escape everything else (upper hex). */
static bool usp_plain(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '*' || c == '-' || c == '.' || c == '_';
}
static void usp_encode_into(mstr_t* out, const char* s) {
    if(s == NULL) return;
    static const char hex[] = "0123456789ABCDEF";
    for(const unsigned char* p = (const unsigned char*)s; *p != 0; ++p) {
        if(usp_plain(*p))       mstr_add(out, (char)*p);
        else if(*p == ' ')      mstr_add(out, '+');
        else {
            mstr_add(out, '%');
            mstr_add(out, hex[(*p >> 4) & 0xF]);
            mstr_add(out, hex[*p & 0xF]);
        }
    }
}
/* Inverse: '+' -> space, %XX -> byte; a stray '%' that is not a valid escape
 * is kept literally (browsers are tolerant here). */
static void usp_decode_into(mstr_t* out, const char* s) {
    if(s == NULL) return;
    for(const char* p = s; *p != 0; ) {
        if(*p == '+') { mstr_add(out, ' '); ++p; }
        else if(p[0] == '%' && hex_val(p[1]) >= 0 && hex_val(p[2]) >= 0) {
            mstr_add(out, (char)((hex_val(p[1]) << 4) | hex_val(p[2])));
            p += 3;
        }
        else { mstr_add(out, *p); ++p; }
    }
}

static var_t* usp_entries(var_t* self) {
    return (self != NULL) ? var_find_own_member_var(self, USP_ENTRIES) : NULL;
}
static const char* usp_pair_at(var_t* pair, int idx) {
    if(pair == NULL) return "";
    node_t* n = var_array_get(pair, idx);
    if(n == NULL || n->var == NULL) return "";
    const char* s = var_get_str(n->var);
    return (s != NULL) ? s : "";
}
#define usp_pair_name(pair)  usp_pair_at((pair), 0)
#define usp_pair_value(pair) usp_pair_at((pair), 1)

/* Freshly-created vars start at refs==0 and var_array_add()/var_add() ref them
 * to 1, transferring ownership to the container - so no matching var_unref()
 * (the storage_new()/response_new() convention). */
static void usp_add_entry(vm_t* vm, var_t* entries, const char* name, const char* value) {
    if(entries == NULL) return;
    var_t* pair = var_new_array(vm);
    var_array_add(pair, var_new_str(vm, (name != NULL) ? name : ""));
    var_array_add(pair, var_new_str(vm, (value != NULL) ? value : ""));
    var_array_add(entries, pair);
}

static void usp_replace_entries(var_t* self, var_t* keep) {
    node_t* n = var_add(self, USP_ENTRIES, keep);
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
}

static void usp_serialize_into(var_t* e, mstr_t* out) {
    if(e == NULL) return;
    int cnt = (int)var_array_size(e);
    bool first = true;
    for(int i = 0; i < cnt; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn == NULL || pn->var == NULL) continue;
        if(!first) mstr_add(out, '&');
        first = false;
        usp_encode_into(out, usp_pair_name(pn->var));
        mstr_add(out, '=');
        usp_encode_into(out, usp_pair_value(pn->var));
    }
}

/* Parse a query string ("?a=1&b=2" or "a=1&b=2") into the entries array. */
static void usp_parse(vm_t* vm, var_t* entries, const char* q) {
    if(q == NULL || entries == NULL) return;
    if(*q == '?') ++q;
    const char* p = q;
    while(*p != 0) {
        const char* amp = strchr(p, '&');
        const char* seg_end = (amp != NULL) ? amp : p + strlen(p);
        if(seg_end > p) {
            const char* eq = (const char*)memchr(p, '=', (size_t)(seg_end - p));
            char* rawn;
            char* rawv;
            if(eq != NULL) {
                rawn = js_strndup(p, (uint32_t)(eq - p));
                rawv = js_strndup(eq + 1, (uint32_t)(seg_end - eq - 1));
            }
            else {
                rawn = js_strndup(p, (uint32_t)(seg_end - p));
                rawv = js_strdup("");
            }
            mstr_t* nm = mstr_new("");
            mstr_t* vv = mstr_new("");
            usp_decode_into(nm, rawn);
            usp_decode_into(vv, rawv);
            usp_add_entry(vm, entries, nm->cstr, vv->cstr);
            mstr_free(nm);
            mstr_free(vv);
            if(rawn != NULL) mario_free(rawn);
            if(rawv != NULL) mario_free(rawv);
        }
        if(amp == NULL) break;
        p = amp + 1;
    }
}

typedef struct { vm_t* vm; var_t* entries; } usp_obj_ctx;
static void usp_obj_each(const char* key, void* value, void* ud) {
    usp_obj_ctx* c = (usp_obj_ctx*)ud;
    if(c == NULL || key == NULL || key[0] == 0 || key[0] == '@') return;
    node_t* nd = (node_t*)value;
    if(nd == NULL || nd->var == NULL || nd->invisable || nd->be_unenumerable) return;
    mstr_t* tmp = mstr_new("");
    usp_add_entry(c->vm, c->entries, key, js_cstr(nd->var, tmp));
    mstr_free(tmp);
}

static bool usp_is_usp(var_t* v) {
    return (v != NULL && v->type == V_OBJECT && usp_entries(v) != NULL);
}

static var_t* native_usp_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* entries = var_new_array(vm);
    node_t* n = var_add(self, USP_ENTRIES, entries);
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    var_t* init = js_arg(env, 0);
    if(init == NULL) return NULL;
    if(init->type == V_STRING) {
        usp_parse(vm, entries, var_get_str(init));
    }
    else if(init->type == V_OBJECT && init->is_array) {
        int cnt = (int)var_array_size(init);
        for(int i = 0; i < cnt; ++i) {
            node_t* pn = var_array_get(init, i);
            if(pn == NULL || pn->var == NULL || !pn->var->is_array) continue;
            mstr_t* a = mstr_new("");
            mstr_t* b = mstr_new("");
            node_t* kn = var_array_get(pn->var, 0);
            node_t* vn = var_array_get(pn->var, 1);
            const char* ks = (kn != NULL && kn->var != NULL) ? js_cstr(kn->var, a) : "";
            const char* vs = (vn != NULL && vn->var != NULL) ? js_cstr(vn->var, b) : "";
            usp_add_entry(vm, entries, ks, vs);
            mstr_free(a);
            mstr_free(b);
        }
    }
    else if(usp_is_usp(init)) {
        var_t* src = usp_entries(init);
        int cnt = (int)var_array_size(src);
        for(int i = 0; i < cnt; ++i) {
            node_t* pn = var_array_get(src, i);
            if(pn == NULL || pn->var == NULL) continue;
            usp_add_entry(vm, entries, usp_pair_name(pn->var), usp_pair_value(pn->var));
        }
    }
    else if(init->type == V_OBJECT) {
        usp_obj_ctx c; c.vm = vm; c.entries = entries;
        hash_map_iterate(&init->children, usp_obj_each, &c);
    }
    return NULL;
}

static var_t* native_usp_append(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* e = usp_entries(js_this(env));
    if(e == NULL) return NULL;
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    usp_add_entry(vm, e, js_arg_cstr(env, 0, a), js_arg_cstr(env, 1, b));
    mstr_free(a);
    mstr_free(b);
    return NULL;
}

static var_t* native_usp_delete(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = usp_entries(self);
    if(e == NULL) return NULL;
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    const char* name = js_arg_cstr(env, 0, a);
    bool has_val = (js_arg_count(env) > 1);
    const char* val = has_val ? js_arg_cstr(env, 1, b) : "";
    var_t* keep = var_new_array(vm);
    int cnt = (int)var_array_size(e);
    for(int i = 0; i < cnt; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn == NULL || pn->var == NULL) continue;
        bool match = (strcmp(usp_pair_name(pn->var), name) == 0) &&
                     (!has_val || strcmp(usp_pair_value(pn->var), val) == 0);
        if(!match) var_array_add(keep, pn->var);
    }
    usp_replace_entries(self, keep);
    mstr_free(a);
    mstr_free(b);
    return NULL;
}

static var_t* native_usp_get(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* e = usp_entries(js_this(env));
    mstr_t* a = mstr_new("");
    const char* name = js_arg_cstr(env, 0, a);
    var_t* r = var_new_null(vm);
    if(e != NULL) {
        int cnt = (int)var_array_size(e);
        for(int i = 0; i < cnt; ++i) {
            node_t* pn = var_array_get(e, i);
            if(pn == NULL || pn->var == NULL) continue;
            if(strcmp(usp_pair_name(pn->var), name) == 0) {
                r = var_new_str(vm, usp_pair_value(pn->var));
                break;
            }
        }
    }
    mstr_free(a);
    return r;
}

static var_t* native_usp_getAll(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* e = usp_entries(js_this(env));
    mstr_t* a = mstr_new("");
    const char* name = js_arg_cstr(env, 0, a);
    var_t* arr = var_new_array(vm);
    if(e != NULL) {
        int cnt = (int)var_array_size(e);
        for(int i = 0; i < cnt; ++i) {
            node_t* pn = var_array_get(e, i);
            if(pn == NULL || pn->var == NULL) continue;
            if(strcmp(usp_pair_name(pn->var), name) == 0)
                var_array_add(arr, var_new_str(vm, usp_pair_value(pn->var)));
        }
    }
    mstr_free(a);
    return arr;
}

static var_t* native_usp_has(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* e = usp_entries(js_this(env));
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    const char* name = js_arg_cstr(env, 0, a);
    bool has_val = (js_arg_count(env) > 1);
    const char* val = has_val ? js_arg_cstr(env, 1, b) : "";
    bool found = false;
    if(e != NULL) {
        int cnt = (int)var_array_size(e);
        for(int i = 0; i < cnt; ++i) {
            node_t* pn = var_array_get(e, i);
            if(pn == NULL || pn->var == NULL) continue;
            if(strcmp(usp_pair_name(pn->var), name) == 0 &&
               (!has_val || strcmp(usp_pair_value(pn->var), val) == 0)) { found = true; break; }
        }
    }
    mstr_free(a);
    mstr_free(b);
    return var_new_bool(vm, found);
}

static var_t* native_usp_set(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = usp_entries(self);
    if(e == NULL) return NULL;
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    const char* name = js_arg_cstr(env, 0, a);
    const char* val  = js_arg_cstr(env, 1, b);
    var_t* keep = var_new_array(vm);
    bool done = false;
    int cnt = (int)var_array_size(e);
    for(int i = 0; i < cnt; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn == NULL || pn->var == NULL) continue;
        if(strcmp(usp_pair_name(pn->var), name) == 0) {
            if(!done) { usp_add_entry(vm, keep, name, val); done = true; }
        }
        else var_array_add(keep, pn->var);
    }
    if(!done) usp_add_entry(vm, keep, name, val);
    usp_replace_entries(self, keep);
    mstr_free(a);
    mstr_free(b);
    return NULL;
}

static var_t* native_usp_toString(vm_t* vm, var_t* env, void* data) {
    (void)data;
    mstr_t* out = mstr_new("");
    usp_serialize_into(usp_entries(js_this(env)), out);
    var_t* r = var_new_str(vm, out->cstr);
    mstr_free(out);
    return r;
}

static var_t* native_usp_get_size(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* e = usp_entries(js_this(env));
    return var_new_int(vm, (e != NULL) ? (int)var_array_size(e) : 0);
}

static var_t* native_usp_forEach(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* cb = js_arg_func(env, 0);
    if(self == NULL || cb == NULL) return NULL;
    var_t* thisArg = js_arg(env, 1);
    /* The callback may mutate `self` (delete()/append()), which swaps the
     * entries array out from under us, so re-read it every step and copy the
     * name/value into C locals before the call. */
    for(int i = 0; ; ++i) {
        var_t* e = usp_entries(self);
        if(e == NULL || i >= (int)var_array_size(e)) break;
        node_t* pn = var_array_get(e, i);
        if(pn == NULL || pn->var == NULL) continue;
        char* nm = js_strdup(usp_pair_name(pn->var));
        char* vl = js_strdup(usp_pair_value(pn->var));
        var_t* args = var_new_array(vm);
        var_array_add(args, var_new_str(vm, (vl != NULL) ? vl : ""));
        var_array_add(args, var_new_str(vm, (nm != NULL) ? nm : ""));
        var_array_add(args, self);
        var_array_reverse(args);
        var_t* res = call_m_func(vm, thisArg, cb, args);
        var_unref(args);
        if(res != NULL) var_unref(res);
        if(nm != NULL) mario_free(nm);
        if(vl != NULL) mario_free(vl);
    }
    return NULL;
}

/* keys()/values()/entries() hand back a plain array (mario iterates arrays
 * with for..of); core-js's iterable module layers the real iterator protocol
 * and Symbol.iterator on top of the prototype. */
static var_t* usp_collect(vm_t* vm, var_t* e, int mode) {
    var_t* arr = var_new_array(vm);
    if(e == NULL) return arr;
    int cnt = (int)var_array_size(e);
    for(int i = 0; i < cnt; ++i) {
        node_t* pn = var_array_get(e, i);
        if(pn == NULL || pn->var == NULL) continue;
        if(mode == 0)       var_array_add(arr, var_new_str(vm, usp_pair_name(pn->var)));
        else if(mode == 1)  var_array_add(arr, var_new_str(vm, usp_pair_value(pn->var)));
        else {
            var_t* pair = var_new_array(vm);
            var_array_add(pair, var_new_str(vm, usp_pair_name(pn->var)));
            var_array_add(pair, var_new_str(vm, usp_pair_value(pn->var)));
            var_array_add(arr, pair);
        }
    }
    return arr;
}
static var_t* native_usp_keys(vm_t* vm, var_t* env, void* data)    { (void)data; return usp_collect(vm, usp_entries(js_this(env)), 0); }
static var_t* native_usp_values(vm_t* vm, var_t* env, void* data)  { (void)data; return usp_collect(vm, usp_entries(js_this(env)), 1); }
static var_t* native_usp_entries(vm_t* vm, var_t* env, void* data) { (void)data; return usp_collect(vm, usp_entries(js_this(env)), 2); }

/* for..of over a URLSearchParams walks [name, value] pairs: github's query
 * builders do `for (const [k, v] of params)`. mario's iteration protocol
 * looks up "@@S:iterator" and then drives next(), so the symbol method hands
 * back a small cursor object over the collected pair array. */
static var_t* native_usp_iter_next(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* arr = (self != NULL) ? var_find_own_member_var(self, "@@it_arr") : NULL;
    var_t* iv = (self != NULL) ? var_find_own_member_var(self, "@@it_i") : NULL;
    int i = (iv != NULL && iv->type == V_INT && iv->value != NULL) ? *(int*)iv->value : 0;
    int n = (arr != NULL) ? (int)var_array_size(arr) : 0;
    var_t* step = var_new_obj_no_proto(vm, NULL, NULL);
    if(step == NULL) return NULL;
    if(i < n) {
        node_t* pn = var_array_get(arr, i);
        var_add(step, "value", (pn != NULL && pn->var != NULL) ? pn->var : var_new(vm));
        var_add(step, "done", var_new_bool(vm, 0));
    }
    else {
        var_add(step, "value", var_new(vm));
        var_add(step, "done", var_new_bool(vm, 1));
    }
    if(iv != NULL && iv->type == V_INT && iv->value != NULL)
        *(int*)iv->value = i + 1;
    return step;
}

static var_t* native_usp_symbol_iterator(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* arr = usp_collect(vm, usp_entries(js_this(env)), 2);
    var_t* it = var_new_obj_no_proto(vm, NULL, NULL);
    if(it == NULL) return arr;
    var_add(it, "@@it_arr", arr);
    var_add(it, "@@it_i", var_new_int(vm, 0));
    /* vm_reg_native_on: the cursor is a no-proto object, so vm_reg_static would
     * resolve var_get_prototype(it)==NULL and fall through to vm->root, leaving
     * the iterator without a callable next() ("can not find function 'next' on
     * object{}"). */
    vm_reg_native_on(vm, it, "next()", native_usp_iter_next, NULL);
    return it;
}

/* Stable insertion sort of the entries by name (spec: sort by code units). */
static var_t* native_usp_sort(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* e = usp_entries(self);
    if(e == NULL) return NULL;
    int cnt = (int)var_array_size(e);
    if(cnt <= 1) return NULL;
    var_t** items = (var_t**)mario_malloc(sizeof(var_t*) * (size_t)cnt);
    if(items == NULL) return NULL;
    for(int i = 0; i < cnt; ++i) {
        node_t* pn = var_array_get(e, i);
        items[i] = (pn != NULL) ? pn->var : NULL;
    }
    for(int i = 1; i < cnt; ++i) {
        var_t* cur = items[i];
        const char* cn = usp_pair_name(cur);
        int j = i - 1;
        while(j >= 0 && items[j] != NULL && strcmp(usp_pair_name(items[j]), cn) > 0) {
            items[j + 1] = items[j];
            --j;
        }
        items[j + 1] = cur;
    }
    var_t* keep = var_new_array(vm);
    for(int i = 0; i < cnt; ++i)
        if(items[i] != NULL) var_array_add(keep, items[i]);
    mario_free(items);
    usp_replace_entries(self, keep);
    return NULL;
}

/* ---- URL ---------------------------------------------------------- */

typedef struct {
    char* protocol; char* username; char* password;
    char* hostname; char* port; char* pathname;
    char* search; char* hash;
} url_parts_t;

static void url_parts_free(url_parts_t* p) {
    if(p == NULL) return;
    if(p->protocol) mario_free(p->protocol);
    if(p->username) mario_free(p->username);
    if(p->password) mario_free(p->password);
    if(p->hostname) mario_free(p->hostname);
    if(p->port)     mario_free(p->port);
    if(p->pathname) mario_free(p->pathname);
    if(p->search)   mario_free(p->search);
    if(p->hash)     mario_free(p->hash);
    memset(p, 0, sizeof(*p));
}

static void url_lower(char* s) {
    if(s == NULL) return;
    for(char* p = s; *p != 0; ++p) *p = js_ascii_lower(*p);
}

/* Parse an ABSOLUTE url into parts. Handles the userinfo ("user:pass@host")
 * that url_parse() (used for location) deliberately ignores. Every field is
 * set (possibly ""), so url_parts_free() is always safe. */
static void url_parse2(const char* url, url_parts_t* p) {
    memset(p, 0, sizeof(*p));
    p->protocol = js_strdup("");
    p->username = js_strdup("");
    p->password = js_strdup("");
    p->hostname = js_strdup("");
    p->port     = js_strdup("");
    p->pathname = js_strdup("");
    p->search   = js_strdup("");
    p->hash     = js_strdup("");
    if(url == NULL) return;

    const char* colon = strchr(url, ':');
    const char* slash = strchr(url, '/');
    const char* qm    = strchr(url, '?');
    const char* hs    = strchr(url, '#');
    bool has_scheme = (colon != NULL) && (slash == NULL || colon < slash) &&
                      (qm == NULL || colon < qm) && (hs == NULL || colon < hs);
    const char* rest = url;
    if(has_scheme) {
        char* sch = js_strndup(url, (uint32_t)(colon - url));
        mstr_t* m = mstr_new((sch != NULL) ? sch : "");
        mstr_add(m, ':');
        if(sch != NULL) mario_free(sch);
        mario_free(p->protocol);
        url_lower(m->cstr);
        p->protocol = js_strdup(m->cstr);
        mstr_free(m);
        rest = colon + 1;
    }

    bool hier = (rest[0] == '/' && rest[1] == '/');
    if(hier) {
        rest += 2;
        const char* aend = rest;
        while(*aend != 0 && *aend != '/' && *aend != '?' && *aend != '#') ++aend;
        const char* hoststart = rest;
        const char* at = (const char*)memchr(rest, '@', (size_t)(aend - rest));
        if(at != NULL) {
            const char* uc = (const char*)memchr(rest, ':', (size_t)(at - rest));
            if(uc != NULL) {
                mario_free(p->username);
                p->username = js_strndup(rest, (uint32_t)(uc - rest));
                mario_free(p->password);
                p->password = js_strndup(uc + 1, (uint32_t)(at - uc - 1));
            }
            else {
                mario_free(p->username);
                p->username = js_strndup(rest, (uint32_t)(at - rest));
            }
            hoststart = at + 1;
        }
        const char* pc = (const char*)memchr(hoststart, ':', (size_t)(aend - hoststart));
        if(pc != NULL) {
            mario_free(p->hostname);
            p->hostname = js_strndup(hoststart, (uint32_t)(pc - hoststart));
            mario_free(p->port);
            p->port = js_strndup(pc + 1, (uint32_t)(aend - pc - 1));
        }
        else {
            mario_free(p->hostname);
            p->hostname = js_strndup(hoststart, (uint32_t)(aend - hoststart));
        }
        url_lower(p->hostname);
        rest = aend;
    }

    const char* base_end = rest + strlen(rest);
    const char* hh = strchr(rest, '#');
    if(hh != NULL) {
        mario_free(p->hash);
        p->hash = js_strdup(hh);
        base_end = hh;
    }
    const char* qq = (const char*)memchr(rest, '?', (size_t)(base_end - rest));
    if(qq != NULL) {
        mario_free(p->pathname);
        p->pathname = js_strndup(rest, (uint32_t)(qq - rest));
        mario_free(p->search);
        p->search = js_strndup(qq, (uint32_t)(base_end - qq));
    }
    else {
        mario_free(p->pathname);
        p->pathname = js_strndup(rest, (uint32_t)(base_end - rest));
    }
    if(p->pathname == NULL) p->pathname = js_strdup("");
    if(p->pathname[0] == 0 && (hier || p->hostname[0] != 0)) {
        mario_free(p->pathname);
        p->pathname = js_strdup("/");
    }
}

static bool url_special(const char* proto) {
    return strcmp(proto, "http:") == 0 || strcmp(proto, "https:") == 0 ||
           strcmp(proto, "ftp:") == 0 || strcmp(proto, "file:") == 0 ||
           strcmp(proto, "ws:") == 0 || strcmp(proto, "wss:") == 0;
}
static bool url_default_port(const char* proto, const char* port) {
    if(port == NULL || port[0] == 0) return false;
    if(strcmp(proto, "http:") == 0 || strcmp(proto, "ws:") == 0)   return strcmp(port, "80") == 0;
    if(strcmp(proto, "https:") == 0 || strcmp(proto, "wss:") == 0) return strcmp(port, "443") == 0;
    if(strcmp(proto, "ftp:") == 0)                                  return strcmp(port, "21") == 0;
    return false;
}

/* Resolve `ref` against `base` into an absolute URL string (mario_malloc'd).
 * Approximate but covers the forms pages and core-js actually use. */
static char* url_resolve2(const char* base, const char* ref) {
    if(ref == NULL) ref = "";
    if(base == NULL) base = "";
    const char* colon = strchr(ref, ':');
    const char* slash = strchr(ref, '/');
    const char* qm    = strchr(ref, '?');
    const char* hs    = strchr(ref, '#');
    bool ref_abs = (colon != NULL) && (slash == NULL || colon < slash) &&
                   (qm == NULL || colon < qm) && (hs == NULL || colon < hs);
    if(ref_abs || base[0] == 0) return js_strdup(ref);

    url_parts_t b;
    url_parse2(base, &b);
    mstr_t* auth = mstr_new("");
    if(b.username[0] != 0) {
        mstr_append(auth, b.username);
        if(b.password[0] != 0) { mstr_add(auth, ':'); mstr_append(auth, b.password); }
        mstr_add(auth, '@');
    }
    mstr_t* out = mstr_new("");
    if(ref[0] == '/' && ref[1] == '/') {
        mstr_append(out, b.protocol);
        mstr_append(out, ref);
    }
    else {
        mstr_append(out, b.protocol);
        if(b.hostname[0] != 0 || url_special(b.protocol)) {
            mstr_append(out, "//");
            mstr_append(out, auth->cstr);
            mstr_append(out, b.hostname);
            if(b.port[0] != 0) { mstr_add(out, ':'); mstr_append(out, b.port); }
        }
        if(ref[0] == '/') {
            mstr_append(out, ref);
        }
        else if(ref[0] == '?') {
            mstr_append(out, b.pathname);
            mstr_append(out, ref);
        }
        else if(ref[0] == '#') {
            mstr_append(out, b.pathname);
            mstr_append(out, b.search);
            mstr_append(out, ref);
        }
        else {
            const char* last = NULL;
            for(const char* z = b.pathname; *z != 0; ++z)
                if(*z == '/') last = z;
            if(last != NULL) {
                for(const char* z = b.pathname; z <= last; ++z) mstr_add(out, *z);
            }
            else mstr_add(out, '/');
            mstr_append(out, ref);
        }
    }
    char* r = js_strdup(out->cstr);
    mstr_free(out);
    mstr_free(auth);
    url_parts_free(&b);
    return r;
}

enum { UP_HREF, UP_PROTOCOL, UP_HOST, UP_HOSTNAME, UP_PORT, UP_PATHNAME,
       UP_SEARCH, UP_HASH, UP_ORIGIN, UP_USERNAME, UP_PASSWORD };

static const char* url_part(var_t* self, const char* key) {
    var_t* v = (self != NULL) ? var_find_own_member_var(self, key) : NULL;
    if(v == NULL || v->type != V_STRING) return "";
    const char* s = var_get_str(v);
    return (s != NULL) ? s : "";
}
static void url_store(vm_t* vm, var_t* self, const char* key, const char* val) {
    node_t* n = var_add(self, key, var_new_str(vm, (val != NULL) ? val : ""));
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
}
static void url_store_parts(vm_t* vm, var_t* self, url_parts_t* p) {
    url_store(vm, self, "@@protocol", p->protocol);
    url_store(vm, self, "@@username", p->username);
    url_store(vm, self, "@@password", p->password);
    url_store(vm, self, "@@hostname", p->hostname);
    url_store(vm, self, "@@port",     p->port);
    url_store(vm, self, "@@pathname", p->pathname);
    url_store(vm, self, "@@hash",     p->hash);
}

static void url_host_into(var_t* self, mstr_t* out) {
    mstr_append(out, url_part(self, "@@hostname"));
    const char* port = url_part(self, "@@port");
    const char* proto = url_part(self, "@@protocol");
    if(port[0] != 0 && !url_default_port(proto, port)) {
        mstr_add(out, ':');
        mstr_append(out, port);
    }
}
static void url_href_into(var_t* self, mstr_t* out) {
    const char* proto = url_part(self, "@@protocol");
    mstr_append(out, proto);
    if(url_special(proto)) {
        mstr_append(out, "//");
        const char* un = url_part(self, "@@username");
        if(un[0] != 0) {
            mstr_append(out, un);
            const char* pw = url_part(self, "@@password");
            if(pw[0] != 0) { mstr_add(out, ':'); mstr_append(out, pw); }
            mstr_add(out, '@');
        }
        url_host_into(self, out);
    }
    mstr_append(out, url_part(self, "@@pathname"));
    mstr_t* ss = mstr_new("");
    usp_serialize_into(usp_entries(get_obj(self, URL_SP)), ss);
    if(ss->len > 0) { mstr_add(out, '?'); mstr_append(out, ss->cstr); }
    mstr_free(ss);
    mstr_append(out, url_part(self, "@@hash"));
}

static var_t* native_url_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    const char* ref  = js_arg_cstr(env, 0, a);
    const char* base = (js_arg_count(env) > 1) ? js_arg_cstr(env, 1, b) : "";
    char* abs = url_resolve2(base, ref);
    url_parts_t p;
    url_parse2((abs != NULL) ? abs : "", &p);
    vm->gc.gc_defer++;
    url_store_parts(vm, self, &p);
    var_t* sp = new_obj(vm, CLS_URLSP, 0);
    if(sp != NULL) {
        var_t* e = usp_entries(sp);
        if(e == NULL) {
            e = var_new_array(vm);
            node_t* n = var_add(sp, USP_ENTRIES, e);
            if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
        }
        usp_parse(vm, e, p.search);
        node_t* sn = var_add(self, URL_SP, sp);
        if(sn != NULL) { sn->invisable = 1; sn->be_unenumerable = 1; }
    }
    vm->gc.gc_defer--;
    url_parts_free(&p);
    if(abs != NULL) mario_free(abs);
    mstr_free(a);
    mstr_free(b);
    return NULL;
}

static var_t* native_url_get(vm_t* vm, var_t* env, void* data) {
    var_t* self = js_this(env);
    if(self == NULL) return var_new_str(vm, "");
    int idx = (int)(intptr_t)data;
    mstr_t* out = mstr_new("");
    switch(idx) {
        case UP_PROTOCOL: mstr_append(out, url_part(self, "@@protocol")); break;
        case UP_USERNAME: mstr_append(out, url_part(self, "@@username")); break;
        case UP_PASSWORD: mstr_append(out, url_part(self, "@@password")); break;
        case UP_HOSTNAME: mstr_append(out, url_part(self, "@@hostname")); break;
        case UP_PORT:     mstr_append(out, url_part(self, "@@port")); break;
        case UP_PATHNAME: mstr_append(out, url_part(self, "@@pathname")); break;
        case UP_HASH:     mstr_append(out, url_part(self, "@@hash")); break;
        case UP_HOST:     url_host_into(self, out); break;
        case UP_ORIGIN: {
            const char* proto = url_part(self, "@@protocol");
            if(url_special(proto) && url_part(self, "@@hostname")[0] != 0) {
                mstr_append(out, proto);
                mstr_append(out, "//");
                url_host_into(self, out);
            }
            else mstr_append(out, "null");
            break;
        }
        case UP_SEARCH: {
            usp_serialize_into(usp_entries(get_obj(self, URL_SP)), out);
            if(out->len > 0) {
                mstr_t* q = mstr_new("?");
                mstr_append(q, out->cstr);
                mstr_reset(out);
                mstr_append(out, q->cstr);
                mstr_free(q);
            }
            break;
        }
        case UP_HREF: url_href_into(self, out); break;
    }
    var_t* r = var_new_str(vm, out->cstr);
    mstr_free(out);
    return r;
}

static var_t* native_url_toString(vm_t* vm, var_t* env, void* data) {
    (void)data;
    return native_url_get(vm, env, (void*)(intptr_t)UP_HREF);
}

static var_t* native_url_set(vm_t* vm, var_t* env, void* data) {
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    int idx = (int)(intptr_t)data;
    mstr_t* s = mstr_new("");
    const char* v = js_arg_cstr(env, 0, s);
    if(idx == UP_HREF) {
        char* abs = url_resolve2("", v);
        url_parts_t p;
        url_parse2((abs != NULL) ? abs : v, &p);
        url_store_parts(vm, self, &p);
        var_t* sp = get_obj(self, URL_SP);
        var_t* e = (sp != NULL) ? usp_entries(sp) : NULL;
        if(e == NULL && sp != NULL) {
            e = var_new_array(vm);
            node_t* n = var_add(sp, USP_ENTRIES, e);
            if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
        }
        if(e != NULL) {
            var_t* fresh = var_new_array(vm);
            usp_parse(vm, fresh, p.search);
            usp_replace_entries(sp, fresh);
        }
        url_parts_free(&p);
        if(abs != NULL) mario_free(abs);
    }
    else if(idx == UP_SEARCH) {
        var_t* sp = get_obj(self, URL_SP);
        if(sp != NULL) {
            var_t* fresh = var_new_array(vm);
            usp_parse(vm, fresh, v);
            usp_replace_entries(sp, fresh);
        }
    }
    else if(idx == UP_PATHNAME) {
        mstr_t* pn = mstr_new("");
        if(v[0] != '/') mstr_add(pn, '/');
        mstr_append(pn, v);
        url_store(vm, self, "@@pathname", pn->cstr);
        mstr_free(pn);
    }
    else if(idx == UP_HASH) {
        mstr_t* hh = mstr_new("");
        if(v[0] != 0 && v[0] != '#') mstr_add(hh, '#');
        mstr_append(hh, v);
        url_store(vm, self, "@@hash", hh->cstr);
        mstr_free(hh);
    }
    else if(idx == UP_HOSTNAME) { char* c = js_strdup(v); url_lower(c); url_store(vm, self, "@@hostname", c); if(c) mario_free(c); }
    else if(idx == UP_PROTOCOL) { char* c = js_strdup(v); url_lower(c); url_store(vm, self, "@@protocol", c); if(c) mario_free(c); }
    else if(idx == UP_HOST) {
        const char* cc = strchr(v, ':');
        if(cc != NULL) {
            char* hn = js_strndup(v, (uint32_t)(cc - v));
            url_lower(hn);
            url_store(vm, self, "@@hostname", hn);
            url_store(vm, self, "@@port", cc + 1);
            if(hn != NULL) mario_free(hn);
        }
        else { char* hn = js_strdup(v); url_lower(hn); url_store(vm, self, "@@hostname", hn); url_store(vm, self, "@@port", ""); if(hn) mario_free(hn); }
    }
    else if(idx == UP_PORT)     url_store(vm, self, "@@port", v);
    else if(idx == UP_USERNAME) url_store(vm, self, "@@username", v);
    else if(idx == UP_PASSWORD) url_store(vm, self, "@@password", v);
    mstr_free(s);
    return NULL;
}

static var_t* native_url_get_searchParams(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    var_t* sp = (self != NULL) ? get_obj(self, URL_SP) : NULL;
    if(sp != NULL) return sp;
    return new_obj(vm, CLS_URLSP, 0);
}

/* blob: URL registry. A Worker built from URL.createObjectURL(blob) has to be
 * able to get the script text back from the URL it was handed, so each URL
 * maps to its blob payload instead of every blob sharing the literal "blob:"
 * (with the literal, the worker source was unrecoverable and the thread could
 * never start, silently stalling any SDK that awaits a worker reply). */
typedef struct bloburl { char* url; char* text; } bloburl;
static bloburl* g_bloburl = NULL;
static int      g_bloburl_n = 0, g_bloburl_cap = 0;
static const char* bloburl_lookup(const char* url) {
    if(url == NULL) return NULL;
    for(int i = 0; i < g_bloburl_n; ++i)
        if(g_bloburl[i].url != NULL && strcmp(g_bloburl[i].url, url) == 0)
            return g_bloburl[i].text;
    return NULL;
}
static var_t* native_url_createObjectURL(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* b = js_arg(env, 0);
    const char* text = "";
    if(b != NULL && web_has_hidden(b, BLOB_TEXT)) {
        var_t* t = get_obj(b, BLOB_TEXT);
        if(t != NULL && var_get_str(t) != NULL) text = var_get_str(t);
    }
    if(g_bloburl_n == g_bloburl_cap) {
        int nc = g_bloburl_cap ? g_bloburl_cap * 2 : 8;
        bloburl* na = (bloburl*)realloc(g_bloburl, (size_t)nc * sizeof(bloburl));
        if(na == NULL) return var_new_str(vm, "blob:");
        g_bloburl = na; g_bloburl_cap = nc;
    }
    char url[64];
    snprintf(url, sizeof url, "blob:eweb/%d", g_bloburl_n);
    g_bloburl[g_bloburl_n].url = strdup(url);
    g_bloburl[g_bloburl_n].text = strdup(text);
    /* TEMP EWEB_WKDBG: dump blob worker bundles for offline repro. */
    if(getenv("EWEB_WKDBG") != NULL) {
        char path[128];
        snprintf(path, sizeof path, "/tmp/eweb_blob_%d.js", g_bloburl_n);
        FILE* f = fopen(path, "w");
        if(f != NULL) { fputs(text, f); fclose(f); }
        fprintf(stderr, "[wkdbg] blob dump %s len=%zu\n", path, strlen(text));
    }
    g_bloburl_n++;
    return var_new_str(vm, url);
}
static var_t* native_url_revokeObjectURL(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data;
    return NULL;
}

static void web_register_url(vm_t* vm, var_t* bridge) {
    var_t* cls = vm_new_class(vm, CLS_URLSP);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(init)",   native_usp_ctor,     bridge);
        vm_reg_native(vm, cls, "append(n, v)",        native_usp_append,   bridge);
        vm_reg_native(vm, cls, "delete(n, v)",        native_usp_delete,   bridge);
        vm_reg_native(vm, cls, "get(n)",              native_usp_get,      bridge);
        vm_reg_native(vm, cls, "getAll(n)",           native_usp_getAll,   bridge);
        vm_reg_native(vm, cls, "has(n, v)",           native_usp_has,      bridge);
        vm_reg_native(vm, cls, "set(n, v)",           native_usp_set,      bridge);
        vm_reg_native(vm, cls, "sort()",              native_usp_sort,     bridge);
        vm_reg_native(vm, cls, "forEach(f, t)",       native_usp_forEach,  bridge);
        vm_reg_native(vm, cls, "keys()",              native_usp_keys,     bridge);
        vm_reg_native(vm, cls, "values()",            native_usp_values,   bridge);
        vm_reg_native(vm, cls, "entries()",           native_usp_entries,  bridge);
        vm_reg_native(vm, cls, "toString()",          native_usp_toString, bridge);
        js_acc_cls(vm, cls, "size", native_usp_get_size, NULL, bridge);
        /* for..of over the params object itself (not just entries()). Must be a
         * NORMAL prototype method: vm_reg_native(vm, cls, ...) already targets
         * var_get_prototype(cls), i.e. URLSearchParams.prototype. The old code
         * passed the prototype object itself as the "class", so vm_reg_native
         * re-resolved var_get_prototype(proto) == Object.prototype and, worse,
         * vm_reg_static flagged it is_static - which the Object.prototype
         * pollution fix deliberately hides from instance member lookup. Net
         * effect: instances had no @@S:iterator and github's query builders
         * (`for (const [k,v] of new URLSearchParams(...))`) threw "object is not
         * iterable", rejecting every Deferred route query (tree-commit-info,
         * latest-commit, branch-and-tag-count, sidebarAbout) so the commit
         * column and sidebar sections stayed skeleton. */
        vm_reg_native(vm, cls, "@@S:iterator()", native_usp_symbol_iterator, bridge);
    }

    cls = vm_new_class(vm, CLS_URL);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(u, b)", native_url_ctor, bridge);
        js_acc_cls(vm, cls, "href",        native_url_get, native_url_set, (void*)(intptr_t)UP_HREF);
        js_acc_cls(vm, cls, "protocol",    native_url_get, native_url_set, (void*)(intptr_t)UP_PROTOCOL);
        js_acc_cls(vm, cls, "username",    native_url_get, native_url_set, (void*)(intptr_t)UP_USERNAME);
        js_acc_cls(vm, cls, "password",    native_url_get, native_url_set, (void*)(intptr_t)UP_PASSWORD);
        js_acc_cls(vm, cls, "host",        native_url_get, native_url_set, (void*)(intptr_t)UP_HOST);
        js_acc_cls(vm, cls, "hostname",    native_url_get, native_url_set, (void*)(intptr_t)UP_HOSTNAME);
        js_acc_cls(vm, cls, "port",        native_url_get, native_url_set, (void*)(intptr_t)UP_PORT);
        js_acc_cls(vm, cls, "pathname",    native_url_get, native_url_set, (void*)(intptr_t)UP_PATHNAME);
        js_acc_cls(vm, cls, "search",      native_url_get, native_url_set, (void*)(intptr_t)UP_SEARCH);
        js_acc_cls(vm, cls, "hash",        native_url_get, native_url_set, (void*)(intptr_t)UP_HASH);
        js_acc_cls(vm, cls, "origin",      native_url_get, NULL,           (void*)(intptr_t)UP_ORIGIN);
        js_acc_cls(vm, cls, "searchParams", native_url_get_searchParams, NULL, bridge);
        vm_reg_native(vm, cls, "toString()", native_url_toString, bridge);
        vm_reg_native(vm, cls, "toJSON()",   native_url_toString, bridge);
        vm_reg_static(vm, cls, "createObjectURL(b)",  native_url_createObjectURL, bridge);
        vm_reg_static(vm, cls, "revokeObjectURL(u)",  native_url_revokeObjectURL, bridge);
    }
}

/* ------------------------------------------------------------------ */
/* crypto                                                             */
/* ------------------------------------------------------------------ */

/* No entropy source is wired through the bridge, so randomness comes from the
 * monotonic clock mixed with a counter. That is fine for the two things pages
 * use these for - keys for client-side state and cache-busting ids - and it is
 * explicitly NOT offered as a cryptographic source. */
static uint32_t web_rand_seed = 0;

static uint32_t web_rand_next(void) {
    if(web_rand_seed == 0)
        web_rand_seed = (uint32_t)(js_dom_monotonic_ms() & 0xFFFFFFFFu) ^ 0x9E3779B9u;
    /* xorshift32: cheap, no libm, good enough for non-security ids. */
    uint32_t x = web_rand_seed;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    web_rand_seed = x;
    return x;
}

/* crypto.getRandomValues(array): fills a JS array (or a TypedArray's backing
 * array) with bytes 0..255. The WebIDL integer types are not modelled, so the
 * values stay plain numbers. */
static var_t* native_crypto_getRandomValues(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* arr = js_arg(env, 0);
    if(arr == NULL) return arr;
    /* WebCrypto fills the view's backing buffer with random bytes. A TypedArray
     * is NOT is_array (its elements live in the buffer, not the hidden _ARRAY_
     * member), so the old `!is_array -> return unfilled` path handed back an
     * all-zero Uint8/Uint32Array. JD's h5st risk SDK seeds a jsbn RNG pool via
     * `crypto.getRandomValues(new Uint32Array(256))`; an all-zero pool made the
     * generated token degenerate (long runs of a single base64 char), so the
     * server rejected the signature -> api.m.jd.com 403 -> home-page gray
     * skeletons. Fill the full element width for TypedArrays (one 32-bit draw
     * per element; set_at truncates to the view's own width). */
    if(var_is_typedarray(arr)) {
        int n = var_get_int(var_find_own_member_var(arr, "length"));
        for(int i = 0; i < n; ++i) {
            uint32_t r = web_rand_next();
            var_typedarray_set_at(vm, arr, (int64_t)i,
                var_new_int64(vm, (int64_t)(uint64_t)r));
        }
        return arr;
    }
    if(!arr->is_array) return arr;
    int n = (int)var_array_size(arr);
    for(int i = 0; i < n; ++i) {
        node_t* nd = var_array_get(arr, i);
        uint32_t r = web_rand_next();
        if(nd != NULL && nd->var != NULL)
            node_replace(nd, var_new_int(vm, (int)(r & 0xff)));
        else
            var_array_add(arr, var_new_int(vm, (int)(r & 0xff)));
    }
    return arr;
}

/* crypto.randomUUID(): RFC 4122 shape with the version/variant nibbles set. */
static var_t* native_crypto_randomUUID(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    unsigned char b[16];
    for(int i = 0; i < 16; ++i) b[i] = (unsigned char)(web_rand_next() & 0xFF);
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40);   /* version 4 */
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);   /* variant 10 */
    char out[40];
    static const char hex[] = "0123456789abcdef";
    int o = 0;
    for(int i = 0; i < 16; ++i) {
        if(i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hex[(b[i] >> 4) & 0xF];
        out[o++] = hex[b[i] & 0xF];
    }
    out[o] = 0;
    return var_new_str(vm, out);
}

/* ------------------------------------------------------------------ */
/* crypto.subtle.digest (SHA-1 / SHA-256 / SHA-512)                    */
/*                                                                     */
/* Self-contained FIPS 180-4 implementations: the rest of the engine    */
/* hashes through BearSSL inside libtinyhttpsc, which is not visible    */
/* from this bridge and is TLS-only by contract. digests are the only   */
/* SubtleCrypto operation pages use without a key (integrity checks,    */
/* cache keys, subresource hashes); the key-based ones stay absent so    */
/* a feature test reports them honestly instead of failing mid-call.    */
/* ------------------------------------------------------------------ */

static uint32_t sha_ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint64_t sha_ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

static uint32_t sha_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t sha_be64(const uint8_t* p) {
    return ((uint64_t)sha_be32(p) << 32) | (uint64_t)sha_be32(p + 4);
}

static void sha1_block(uint32_t h[5], const uint8_t* p) {
    uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for(int i = 0; i < 16; ++i) w[i] = sha_be32(p + 4 * i);
    for(int i = 16; i < 80; ++i) {
        uint32_t t = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16];
        w[i] = (t << 1) | (t >> 31);
    }
    for(int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if(i < 20)      { f = (b & c) | ((~b) & d);               k = 0x5A827999u; }
        else if(i < 40) { f = b ^ c ^ d;                          k = 0x6ED9EBA1u; }
        else if(i < 60) { f = (b & c) | (b & d) | (c & d);         k = 0x8F1BBCDCu; }
        else            { f = b ^ c ^ d;                          k = 0xCA62C1D6u; }
        uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
        e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static void sha1_hash(const uint8_t* data, uint32_t len, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    uint8_t tail[128];
    uint32_t i = 0;
    for(; len - i >= 64; i += 64) sha1_block(h, data + i);
    uint32_t rem = len - i;
    memset(tail, 0, sizeof(tail));
    if(rem != 0) memcpy(tail, data + i, rem);
    tail[rem] = 0x80;
    uint32_t tl = (rem < 56) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8u;
    for(int j = 0; j < 8; ++j) tail[tl - 1 - j] = (uint8_t)(bits >> (8 * j));
    for(uint32_t k = 0; k < tl; k += 64) sha1_block(h, tail + k);
    for(int j = 0; j < 5; ++j) {
        out[4*j]   = (uint8_t)(h[j] >> 24);
        out[4*j+1] = (uint8_t)(h[j] >> 16);
        out[4*j+2] = (uint8_t)(h[j] >> 8);
        out[4*j+3] = (uint8_t)(h[j]);
    }
}

static const uint32_t sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static void sha256_block(uint32_t h[8], const uint8_t* p) {
    uint32_t w[64];
    for(int i = 0; i < 16; ++i) w[i] = sha_be32(p + 4 * i);
    for(int i = 16; i < 64; ++i) {
        uint32_t s0 = sha_ror32(w[i-15], 7) ^ sha_ror32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = sha_ror32(w[i-2], 17) ^ sha_ror32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for(int i = 0; i < 64; ++i) {
        uint32_t S1 = sha_ror32(e, 6) ^ sha_ror32(e, 11) ^ sha_ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + sha256_k[i] + w[i];
        uint32_t S0 = sha_ror32(a, 2) ^ sha_ror32(a, 13) ^ sha_ror32(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha256_hash(const uint8_t* data, uint32_t len, uint8_t out[32]) {
    uint32_t h[8] = { 0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
                      0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u };
    uint8_t tail[128];
    uint32_t i = 0;
    for(; len - i >= 64; i += 64) sha256_block(h, data + i);
    uint32_t rem = len - i;
    memset(tail, 0, sizeof(tail));
    if(rem != 0) memcpy(tail, data + i, rem);
    tail[rem] = 0x80;
    uint32_t tl = (rem < 56) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8u;
    for(int j = 0; j < 8; ++j) tail[tl - 1 - j] = (uint8_t)(bits >> (8 * j));
    for(uint32_t k = 0; k < tl; k += 64) sha256_block(h, tail + k);
    for(int j = 0; j < 8; ++j) {
        out[4*j]   = (uint8_t)(h[j] >> 24);
        out[4*j+1] = (uint8_t)(h[j] >> 16);
        out[4*j+2] = (uint8_t)(h[j] >> 8);
        out[4*j+3] = (uint8_t)(h[j]);
    }
}

static const uint64_t sha512_k[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
    0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
};

static void sha512_block(uint64_t h[8], const uint8_t* p) {
    uint64_t w[80];
    for(int i = 0; i < 16; ++i) w[i] = sha_be64(p + 8 * i);
    for(int i = 16; i < 80; ++i) {
        uint64_t s0 = sha_ror64(w[i-15], 1) ^ sha_ror64(w[i-15], 8) ^ (w[i-15] >> 7);
        uint64_t s1 = sha_ror64(w[i-2], 19) ^ sha_ror64(w[i-2], 61) ^ (w[i-2] >> 6);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for(int i = 0; i < 80; ++i) {
        uint64_t S1 = sha_ror64(e, 14) ^ sha_ror64(e, 18) ^ sha_ror64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = hh + S1 + ch + sha512_k[i] + w[i];
        uint64_t S0 = sha_ror64(a, 28) ^ sha_ror64(a, 34) ^ sha_ror64(a, 39);
        uint64_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha512_hash(const uint8_t* data, uint32_t len, uint8_t out[64]) {
    uint64_t h[8] = { 0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,
                      0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,
                      0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,
                      0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL };
    uint8_t tail[256];
    uint32_t i = 0;
    for(; len - i >= 128; i += 128) sha512_block(h, data + i);
    uint32_t rem = len - i;
    memset(tail, 0, sizeof(tail));
    if(rem != 0) memcpy(tail, data + i, rem);
    tail[rem] = 0x80;
    uint32_t tl = (rem < 112) ? 128 : 256;
    uint64_t bits = (uint64_t)len * 8u;
    for(int j = 0; j < 8; ++j) tail[tl - 1 - j] = (uint8_t)(bits >> (8 * j));
    for(uint32_t k = 0; k < tl; k += 128) sha512_block(h, tail + k);
    for(int j = 0; j < 8; ++j)
        for(int b = 0; b < 8; ++b)
            out[8*j+b] = (uint8_t)(h[j] >> (56 - 8*b));
}

/* ASCII case-insensitive compare without pulling in <strings.h> (the bridge is
 * built for freestanding targets where it is not guaranteed to exist). */
static int sha_name_eq(const char* a, const char* b) {
    while(*a != 0 && *b != 0) {
        char ca = (*a >= 'a' && *a <= 'z') ? (char)(*a - 32) : *a;
        char cb = (*b >= 'a' && *b <= 'z') ? (char)(*b - 32) : *b;
        if(ca != cb) return 0;
        ++a; ++b;
    }
    return *a == 0 && *b == 0;
}

/* Borrow the bytes of a BufferSource (ArrayBuffer / TypedArray view) or of a
 * plain string. Returns a pointer that stays valid for the call; `owned` is
 * set when the caller has to mario_free() it (the TypedArray copy path). */
static const uint8_t* web_bytes(var_t* v, uint32_t* len, uint8_t** owned) {
    *len = 0; *owned = NULL;
    if(v == NULL) return NULL;
    if(var_is_arraybuffer(v)) {
        *len = (uint32_t)v->size;
        return (const uint8_t*)v->value;
    }
    if(var_is_typedarray(v)) {
        var_t* buf = var_find_own_member_var(v, "buffer");
        if(buf == NULL || buf->value == NULL) return NULL;
        int64_t off = var_get_int64(var_find_own_member_var(v, "byteOffset"));
        int64_t bl  = var_get_int64(var_find_own_member_var(v, "byteLength"));
        if(off < 0 || bl < 0 || (uint64_t)off + (uint64_t)bl > (uint64_t)buf->size) return NULL;
        uint8_t* p = (uint8_t*)mario_malloc((size_t)(bl ? bl : 1));
        if(p == NULL) return NULL;
        if(bl > 0) memcpy(p, (const uint8_t*)buf->value + off, (size_t)bl);
        *owned = p; *len = (uint32_t)bl;
        return p;
    }
    const char* s = var_get_str(v);
    if(s == NULL) return NULL;
    *len = (uint32_t)strlen(s);
    return (const uint8_t*)s;
}

/* Build an ArrayBuffer holding `len` bytes (the layout native_ArrayBuffer.c
 * uses: bytes in ->value, hidden @@exotic marker, unenumerable byteLength). */
static var_t* web_arraybuffer(vm_t* vm, const uint8_t* bytes, uint32_t len) {
    var_t* cls = var_find_own_member_var(vm->root, "ArrayBuffer");
    if(cls == NULL) return NULL;
    uint8_t* buf = (len != 0) ? (uint8_t*)mario_malloc(len) : NULL;
    if(len != 0 && buf == NULL) return NULL;
    if(len != 0) memcpy(buf, bytes, len);
    var_t* o = var_new_obj(vm, var_get_prototype(cls), buf, mario_free);
    if(o == NULL) { if(buf != NULL) mario_free(buf); return NULL; }
    o->size = len;
    node_t* mn = var_add(o, EXOTIC_MARKER, var_new_str(vm, EXOTIC_ARRAYBUFFER));
    if(mn != NULL) { mn->invisable = 1; mn->be_unenumerable = 1; }
    node_t* bn = var_add(o, "byteLength", var_new_int(vm, (int)len));
    if(bn != NULL) bn->be_unenumerable = 1;
    return o;
}

/* crypto.subtle.digest(algorithm, data) -> Promise<ArrayBuffer>. `algorithm`
 * is the usual {name:"SHA-256"} object or the bare name string. */
static var_t* native_crypto_subtle_digest(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* algo = js_arg(env, 0);
    var_t* name = (algo != NULL) ? var_find_member_var(algo, "name") : NULL;
    const char* s = (name != NULL) ? var_get_str(name) : var_get_str(algo);
    uint8_t out[64];
    uint32_t outlen = 0;
    if(s != NULL) {
        if(sha_name_eq(s, "SHA-1"))        outlen = 20;
        else if(sha_name_eq(s, "SHA-256")) outlen = 32;
        else if(sha_name_eq(s, "SHA-384")) outlen = 48;
        else if(sha_name_eq(s, "SHA-512")) outlen = 64;
    }
    if(outlen == 0) {
        var_t* reason = var_new_obj_no_proto(vm, NULL, NULL);
        vm->gc.gc_defer++;
        var_add(reason, "name",    var_new_str(vm, "NotSupportedError"));
        var_add(reason, "message", var_new_str(vm, "crypto.subtle.digest: unsupported algorithm"));
        vm->gc.gc_defer--;
        var_t* p = web_promise(vm, "reject", reason);
        return (p != NULL) ? p : var_new_null(vm);
    }
    uint32_t len = 0;
    uint8_t* owned = NULL;
    const uint8_t* bytes = web_bytes(js_arg(env, 1), &len, &owned);
    if(outlen == 20)      sha1_hash(bytes, len, out);
    else if(outlen == 32) sha256_hash(bytes, len, out);
    else if(outlen == 48) { uint8_t full[64]; sha512_hash(bytes, len, full); memcpy(out, full, 48); }
    else                  sha512_hash(bytes, len, out);
    if(owned != NULL) mario_free(owned);
    var_t* ab = web_arraybuffer(vm, out, outlen);
    var_t* p = web_promise(vm, "resolve", ab);
    return (p != NULL) ? p : ab;
}

static var_t* native_crypto_subtle_unsupported(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    /* The key-bearing operations need a real key store and a constant-time
     * backend; rejecting with a clear reason beats a silent hang. */
    var_t* reason = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_add(reason, "name",    var_new_str(vm, "NotSupportedError"));
    var_add(reason, "message", var_new_str(vm, "crypto.subtle: only digest() is implemented"));
    vm->gc.gc_defer--;
    var_t* p = web_promise(vm, "reject", reason);
    return (p != NULL) ? p : var_new_null(vm);
}

/* Shared reject for the partial WebCrypto surface: a NotSupportedError-shaped
 * reason delivered through a rejected promise, exactly like digest above. */
static var_t* web_subtle_reject(vm_t* vm, const char* msg) {
    if(getenv("EWEB_CRYPTDBG") != NULL)
        fprintf(stderr, "[cryptdbg] reject: %s\n", msg);
    var_t* reason = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_add(reason, "name",    var_new_str(vm, "NotSupportedError"));
    var_add(reason, "message", var_new_str(vm, msg));
    vm->gc.gc_defer--;
    var_t* p = web_promise(vm, "reject", reason);
    return (p != NULL) ? p : var_new_null(vm);
}

/* SHA family dispatch over the hash cores above (384 = truncated 512). */
static int web_sha_id(const char* s) {
    if(s == NULL) return 0;
    if(sha_name_eq(s, "SHA-1"))   return 1;
    if(sha_name_eq(s, "SHA-256")) return 256;
    if(sha_name_eq(s, "SHA-384")) return 384;
    if(sha_name_eq(s, "SHA-512")) return 512;
    return 0;
}
static uint32_t web_sha_outlen(int id) {
    return id == 1 ? 20 : id == 256 ? 32 : id == 384 ? 48 : 64;
}
static uint32_t web_sha_block(int id) { return id >= 384 ? 128 : 64; }
static void web_sha_hash(int id, const uint8_t* b, uint32_t l, uint8_t* out) {
    if(id == 1)         sha1_hash(b, l, out);
    else if(id == 256)  sha256_hash(b, l, out);
    else if(id == 384) { uint8_t full[64]; sha512_hash(b, l, full); memcpy(out, full, 48); }
    else                sha512_hash(b, l, out);
}

/* RFC 2104 HMAC over the SHA cores. Keys longer than the block size are
 * hashed first; short keys are zero-padded. out must hold web_sha_outlen(id). */
static void web_hmac(int id, const uint8_t* key, uint32_t keylen,
                     const uint8_t* data, uint32_t datalen, uint8_t* out) {
    uint32_t block = web_sha_block(id);
    uint32_t olen  = web_sha_outlen(id);
    uint8_t k[128];
    memset(k, 0, sizeof(k));
    if(keylen > block) {
        web_sha_hash(id, key, keylen, k);
    } else if(keylen > 0) {
        memcpy(k, key, keylen);
    }
    uint8_t* pad = (uint8_t*)mario_malloc(block + (datalen ? datalen : 1));
    if(pad == NULL) { memset(out, 0, olen); return; }
    for(uint32_t i = 0; i < block; ++i) pad[i] = k[i] ^ 0x36;
    if(datalen > 0) memcpy(pad + block, data, datalen);
    uint8_t inner[64];
    web_sha_hash(id, pad, block + datalen, inner);
    for(uint32_t i = 0; i < block; ++i) pad[i] = k[i] ^ 0x5c;
    memcpy(pad + block, inner, olen);
    web_sha_hash(id, pad, block + olen, out);
    mario_free(pad);
}

/* AES (FIPS-197) byte-oriented core for crypto.subtle AES-CBC. The amap
 * analytics sdk imports a raw AES key and encrypts/decrypts its report
 * payloads; without it the sdk init rejects ("[AES] init failed").
 * State is kept column-major flat: s[4*c + r] == input byte 4*c + r. */
static const uint8_t web_aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};
static uint8_t web_aes_isbox[256];
static int web_aes_isbox_ready = 0;
static void web_aes_isbox_init(void) {
    if(web_aes_isbox_ready) return;
    for(int i = 0; i < 256; ++i) web_aes_isbox[web_aes_sbox[i]] = (uint8_t)i;
    web_aes_isbox_ready = 1;
}
static uint8_t web_aes_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0x00));
}
static uint8_t web_aes_mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while(b) {
        if(b & 1) r ^= a;
        a = web_aes_xtime(a);
        b >>= 1;
    }
    return r;
}
typedef struct { uint8_t rk[240]; int nr; } web_aes_key;
static void web_aes_expand(web_aes_key* k, const uint8_t* key, int bits) {
    int nk = bits / 32;
    k->nr = nk + 6;
    memcpy(k->rk, key, (size_t)(bits / 8));
    uint8_t rcon = 1, tmp[4];
    int n = bits / 8, total = 16 * (k->nr + 1);
    while(n < total) {
        memcpy(tmp, k->rk + n - 4, 4);
        if(n % (4 * nk) == 0) {
            uint8_t t = tmp[0];
            tmp[0] = (uint8_t)(web_aes_sbox[tmp[1]] ^ rcon);
            tmp[1] = web_aes_sbox[tmp[2]];
            tmp[2] = web_aes_sbox[tmp[3]];
            tmp[3] = web_aes_sbox[t];
            rcon = web_aes_xtime(rcon);
        } else if(nk > 6 && n % (4 * nk) == 16) {
            for(int i = 0; i < 4; ++i) tmp[i] = web_aes_sbox[tmp[i]];
        }
        for(int i = 0; i < 4; ++i) { k->rk[n] = (uint8_t)(k->rk[n - 4 * nk] ^ tmp[i]); ++n; }
    }
}
static void web_aes_enc_block(const web_aes_key* k, const uint8_t* in, uint8_t* out) {
    uint8_t s[16], t[16];
    memcpy(s, in, 16);
    for(int i = 0; i < 16; ++i) s[i] ^= k->rk[i];
    for(int round = 1; round <= k->nr; ++round) {
        for(int i = 0; i < 16; ++i) s[i] = web_aes_sbox[s[i]];
        memcpy(t, s, 16);
        for(int c = 0; c < 4; ++c)
            for(int r = 0; r < 4; ++r)
                s[4 * c + r] = t[4 * ((c + r) & 3) + r];
        if(round != k->nr) {
            for(int c = 0; c < 4; ++c) {
                uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
                s[4*c]   = (uint8_t)(web_aes_xtime(a0) ^ (web_aes_xtime(a1) ^ a1) ^ a2 ^ a3);
                s[4*c+1] = (uint8_t)(a0 ^ web_aes_xtime(a1) ^ (web_aes_xtime(a2) ^ a2) ^ a3);
                s[4*c+2] = (uint8_t)(a0 ^ a1 ^ web_aes_xtime(a2) ^ (web_aes_xtime(a3) ^ a3));
                s[4*c+3] = (uint8_t)((web_aes_xtime(a0) ^ a0) ^ a1 ^ a2 ^ web_aes_xtime(a3));
            }
        }
        for(int i = 0; i < 16; ++i) s[i] ^= k->rk[16 * round + i];
    }
    memcpy(out, s, 16);
}
static void web_aes_dec_block(const web_aes_key* k, const uint8_t* in, uint8_t* out) {
    uint8_t s[16], t[16];
    memcpy(s, in, 16);
    for(int i = 0; i < 16; ++i) s[i] ^= k->rk[16 * k->nr + i];
    for(int round = k->nr - 1; round >= 0; --round) {
        memcpy(t, s, 16);
        for(int c = 0; c < 4; ++c)
            for(int r = 0; r < 4; ++r)
                s[4 * c + r] = t[4 * ((c - r) & 3) + r];
        for(int i = 0; i < 16; ++i) s[i] = web_aes_isbox[s[i]];
        for(int i = 0; i < 16; ++i) s[i] ^= k->rk[16 * round + i];
        if(round != 0) {
            for(int c = 0; c < 4; ++c) {
                uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
                s[4*c]   = (uint8_t)(web_aes_mul(a0,14) ^ web_aes_mul(a1,11) ^ web_aes_mul(a2,13) ^ web_aes_mul(a3,9));
                s[4*c+1] = (uint8_t)(web_aes_mul(a0,9)  ^ web_aes_mul(a1,14) ^ web_aes_mul(a2,11) ^ web_aes_mul(a3,13));
                s[4*c+2] = (uint8_t)(web_aes_mul(a0,13) ^ web_aes_mul(a1,9)  ^ web_aes_mul(a2,14) ^ web_aes_mul(a3,11));
                s[4*c+3] = (uint8_t)(web_aes_mul(a0,11) ^ web_aes_mul(a1,13) ^ web_aes_mul(a2,9)  ^ web_aes_mul(a3,14));
            }
        }
    }
    memcpy(out, s, 16);
}
/* CBC with PKCS#7. encrypt: out holds dlen rounded up to 16 (+1 full pad
 * block when aligned). decrypt: out holds dlen bytes; *outlen shrinks by the
 * pad. Returns 0 on success, -1 on bad input/padding. */
#define WEB_AES_MAX_DATA (1u << 20)
static int web_aes_cbc_encrypt(const web_aes_key* k, const uint8_t iv[16],
                               const uint8_t* d, uint32_t dl, uint8_t* out) {
    uint8_t chain[16], blk[16];
    memcpy(chain, iv, 16);
    uint32_t full = dl & ~15u;
    for(uint32_t off = 0; off < full; off += 16) {
        for(int i = 0; i < 16; ++i) blk[i] = (uint8_t)(d[off + i] ^ chain[i]);
        web_aes_enc_block(k, blk, out + off);
        memcpy(chain, out + off, 16);
    }
    uint8_t pad = (uint8_t)(16 - (dl & 15));
    memset(blk, 0, 16);
    if(dl & 15) memcpy(blk, d + full, dl & 15);
    for(int i = 0; i < 16; ++i) blk[i] ^= chain[i];
    /* pad bytes occupy the tail; xor with chain only touches the data part,
     * so fill the pad AFTER the xor pass */
    for(int i = (int)(dl & 15); i < 16; ++i) blk[i] = (uint8_t)(pad ^ chain[i]);
    web_aes_enc_block(k, blk, out + full);
    return 0;
}
static int web_aes_cbc_decrypt(const web_aes_key* k, const uint8_t iv[16],
                               const uint8_t* d, uint32_t dl, uint8_t* out, uint32_t* outlen) {
    if(dl == 0 || (dl & 15)) return -1;
    uint8_t chain[16], blk[16];
    memcpy(chain, iv, 16);
    for(uint32_t off = 0; off < dl; off += 16) {
        web_aes_dec_block(k, d + off, blk);
        for(int i = 0; i < 16; ++i) out[off + i] = (uint8_t)(blk[i] ^ chain[i]);
        memcpy(chain, d + off, 16);
    }
    uint8_t pad = out[dl - 1];
    if(pad == 0 || pad > 16) return -1;
    for(uint32_t i = dl - pad; i < dl; ++i)
        if(out[i] != pad) return -1;
    *outlen = dl - pad;
    return 0;
}

/* crypto.subtle.importKey("raw", bytes, {name:"HMAC", hash:"SHA-256"},
 * extractable, usages) -> Promise<CryptoKey>. The amap login sdk signs its
 * client-info blob with HMAC-SHA256; without importKey/sign the sdk init
 * rejects and the page lands on its error boundary. The key object keeps the
 * raw bytes in a hidden member and exposes the spec-shaped public surface
 * (type/extractable/algorithm/usages) so feature tests read sane values. */
static var_t* native_crypto_subtle_importKey(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* fmt  = js_arg(env, 0);
    var_t* algo = js_arg(env, 2);
    const char* fs = var_get_str(fmt);
    var_t* nm = (algo != NULL) ? var_find_member_var(algo, "name") : NULL;
    const char* an = (nm != NULL) ? var_get_str(nm) : var_get_str(algo);
    var_t* hv = (algo != NULL) ? var_find_member_var(algo, "hash") : NULL;
    var_t* hn = (hv != NULL) ? var_find_member_var(hv, "name") : NULL;
    const char* hs = (hn != NULL) ? var_get_str(hn) : var_get_str(hv);
    int hid = web_sha_id(hs);
    int is_hmac = (an != NULL && sha_name_eq(an, "HMAC") && hid != 0);
    int is_aescbc = (an != NULL && sha_name_eq(an, "AES-CBC"));
    if(getenv("EWEB_CRYPTDBG") != NULL)
        fprintf(stderr, "[cryptdbg] importKey fmt=%s algo=%s hash=%s hid=%d\n",
                fs ? fs : "-", an ? an : "-", hs ? hs : "-", hid);
    if(fs == NULL || !sha_name_eq(fs, "raw") || (!is_hmac && !is_aescbc))
        return web_subtle_reject(vm, "crypto.subtle.importKey: only raw HMAC/AES-CBC keys are supported");
    uint32_t klen = 0;
    uint8_t* owned = NULL;
    const uint8_t* kb = web_bytes(js_arg(env, 1), &klen, &owned);
    if(is_aescbc && klen != 16 && klen != 24 && klen != 32) {
        if(owned != NULL) mario_free(owned);
        return web_subtle_reject(vm, "crypto.subtle.importKey: AES key must be 128/192/256 bits");
    }
    var_t* raw = web_arraybuffer(vm, kb, klen);
    if(owned != NULL) mario_free(owned);
    if(raw == NULL)
        return web_subtle_reject(vm, "crypto.subtle.importKey: bad key data");
    var_t* key = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    node_t* rn = var_add(key, "@@ck_raw", raw);
    if(rn != NULL) { rn->invisable = 1; rn->be_unenumerable = 1; }
    node_t* hh = var_add(key, "@@ck_hash", var_new_int(vm, hid));
    if(hh != NULL) { hh->invisable = 1; hh->be_unenumerable = 1; }
    node_t* ag = var_add(key, "@@ck_alg", var_new_str(vm, is_aescbc ? "AES-CBC" : "HMAC"));
    if(ag != NULL) { ag->invisable = 1; ag->be_unenumerable = 1; }
    var_add(key, "type", var_new_str(vm, "secret"));
    var_add(key, "extractable", var_new_bool(vm, false));
    var_t* alg = var_new_obj_no_proto(vm, NULL, NULL);
    if(is_aescbc) {
        var_add(alg, "name", var_new_str(vm, "AES-CBC"));
        var_add(alg, "length", var_new_int(vm, (int)klen * 8));
    } else {
        var_add(alg, "name", var_new_str(vm, "HMAC"));
        var_t* hobj = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(hobj, "name", var_new_str(vm, hs));
        var_add(alg, "hash", hobj);
        var_add(alg, "length", var_new_int(vm, (int)klen * 8));
    }
    var_add(key, "algorithm", alg);
    var_t* us = var_new_array(vm);
    var_t* ua = js_arg(env, 4);
    if(ua != NULL && ua->is_array) {
        uint32_t n = var_array_size(ua);
        for(uint32_t i = 0; i < n; ++i) {
            node_t* nd = var_array_get(ua, (int32_t)i);
            if(nd != NULL) var_array_add(us, nd->var);
        }
    }
    var_add(key, "usages", us);
    vm->gc.gc_defer--;
    var_t* p = web_promise(vm, "resolve", key);
    return (p != NULL) ? p : key;
}

/* crypto.subtle.sign("HMAC", key, data) -> Promise<ArrayBuffer>. Only keys
 * produced by importKey above are accepted (hidden @@ck_raw marker). */
static var_t* native_crypto_subtle_sign(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* algo = js_arg(env, 0);
    var_t* key  = js_arg(env, 1);
    var_t* nm = (algo != NULL) ? var_find_member_var(algo, "name") : NULL;
    const char* an = (nm != NULL) ? var_get_str(nm) : var_get_str(algo);
    var_t* raw = (key != NULL) ? var_find_member_var(key, "@@ck_raw") : NULL;
    var_t* hidv = (key != NULL) ? var_find_member_var(key, "@@ck_hash") : NULL;
    if(an == NULL || !sha_name_eq(an, "HMAC") ||
       raw == NULL || !var_is_arraybuffer(raw) || hidv == NULL)
        return web_subtle_reject(vm, "crypto.subtle.sign: only HMAC with an imported key is supported");
    int hid = (int)var_get_int(hidv);
    if(hid != 1 && hid != 256 && hid != 384 && hid != 512)
        return web_subtle_reject(vm, "crypto.subtle.sign: unknown key hash");
    uint32_t dlen = 0;
    uint8_t* owned = NULL;
    const uint8_t* db = web_bytes(js_arg(env, 2), &dlen, &owned);
    uint8_t out[64];
    web_hmac(hid, (const uint8_t*)raw->value, (uint32_t)raw->size, db, dlen, out);
    if(owned != NULL) mario_free(owned);
    var_t* ab = web_arraybuffer(vm, out, web_sha_outlen(hid));
    var_t* p = web_promise(vm, "resolve", ab);
    return (p != NULL) ? p : ab;
}

/* crypto.subtle.encrypt/decrypt({name:"AES-CBC", iv}, key, data) ->
 * Promise<ArrayBuffer>. PKCS#7 padding, 16-byte iv, keys from importKey
 * above (@@ck_alg marker). Shared body; `dec` selects the direction. */
static var_t* web_subtle_aes_cbc(vm_t* vm, var_t* env, int dec) {
    var_t* algo = js_arg(env, 0);
    var_t* key  = js_arg(env, 1);
    var_t* nm = (algo != NULL) ? var_find_member_var(algo, "name") : NULL;
    const char* an = (nm != NULL) ? var_get_str(nm) : var_get_str(algo);
    var_t* raw = (key != NULL) ? var_find_member_var(key, "@@ck_raw") : NULL;
    var_t* algm = (key != NULL) ? var_find_member_var(key, "@@ck_alg") : NULL;
    const char* ks = (algm != NULL) ? var_get_str(algm) : NULL;
    if(an == NULL || !sha_name_eq(an, "AES-CBC") ||
       raw == NULL || !var_is_arraybuffer(raw) || ks == NULL || strcmp(ks, "AES-CBC") != 0)
        return web_subtle_reject(vm, dec ? "crypto.subtle.decrypt: only AES-CBC with an imported key is supported"
                                         : "crypto.subtle.encrypt: only AES-CBC with an imported key is supported");
    uint32_t klen = (uint32_t)raw->size;
    if(klen != 16 && klen != 24 && klen != 32)
        return web_subtle_reject(vm, "crypto.subtle: bad AES key length");
    uint32_t ivlen = 0;
    uint8_t* ivowned = NULL;
    var_t* ivv = (algo != NULL) ? var_find_member_var(algo, "iv") : NULL;
    const uint8_t* ivb = web_bytes(ivv, &ivlen, &ivowned);
    if(ivb == NULL || ivlen != 16) {
        if(ivowned != NULL) mario_free(ivowned);
        return web_subtle_reject(vm, "crypto.subtle: AES-CBC requires a 16-byte iv");
    }
    uint8_t iv[16];
    memcpy(iv, ivb, 16);
    if(ivowned != NULL) mario_free(ivowned);
    uint32_t dlen = 0;
    uint8_t* owned = NULL;
    const uint8_t* db = web_bytes(js_arg(env, 2), &dlen, &owned);
    if((db == NULL && dlen != 0) || dlen > WEB_AES_MAX_DATA || (dec && (dlen == 0 || (dlen & 15)))) {
        if(owned != NULL) mario_free(owned);
        return web_subtle_reject(vm, "crypto.subtle: bad AES-CBC data");
    }
    web_aes_key k;
    web_aes_expand(&k, (const uint8_t*)raw->value, (int)klen * 8);
    web_aes_isbox_init();
    uint32_t olen = dec ? dlen : ((dlen + 16) & ~15u);
    uint8_t* out = (uint8_t*)mario_malloc(olen ? olen : 16);
    if(out == NULL) {
        if(owned != NULL) mario_free(owned);
        return web_subtle_reject(vm, "crypto.subtle: out of memory");
    }
    int rc;
    if(dec) rc = web_aes_cbc_decrypt(&k, iv, db, dlen, out, &olen);
    else    rc = web_aes_cbc_encrypt(&k, iv, db, dlen, out);
    if(owned != NULL) mario_free(owned);
    if(rc != 0) {
        mario_free(out);
        return web_subtle_reject(vm, "crypto.subtle.decrypt: bad padding or ciphertext");
    }
    var_t* ab = web_arraybuffer(vm, out, olen);
    mario_free(out);
    if(ab == NULL) return web_subtle_reject(vm, "crypto.subtle: out of memory");
    if(getenv("EWEB_CRYPTDBG") != NULL)
        fprintf(stderr, "[cryptdbg] %s bits=%u in=%u out=%u\n",
                dec ? "decrypt" : "encrypt", (unsigned)klen * 8, (unsigned)dlen, (unsigned)olen);
    var_t* p = web_promise(vm, "resolve", ab);
    return (p != NULL) ? p : ab;
}
static var_t* native_crypto_subtle_encrypt(vm_t* vm, var_t* env, void* data) {
    (void)data;
    return web_subtle_aes_cbc(vm, env, 0);
}
static var_t* native_crypto_subtle_decrypt(vm_t* vm, var_t* env, void* data) {
    (void)data;
    return web_subtle_aes_cbc(vm, env, 1);
}

/* ------------------------------------------------------------------ */
/* Global <-> window mirroring                                        */
/* ------------------------------------------------------------------ */

/* Publish one singleton on BOTH the global scope and `window`. mario keeps
 * them separate (window is an ordinary member of vm->root), but a page writes
 * `location.href` and `window.location.href` interchangeably. */
static void web_publish(vm_t* vm, var_t* window, const char* name, var_t* v) {
    if(v == NULL) return;
    var_add(vm->root, name, v);
    if(window != NULL && window != vm->root) var_add(window, name, v);
}

/* Link an already-installed global onto `window` too. Functions and accessors
 * both survive the copy: do_get() checks var_is_accessor() on the node it
 * finds, so an accessor var mirrored onto window still computes through its
 * getter (with `this` == window, which every getter here ignores). */
static void web_link_global(vm_t* vm, var_t* window, const char* name) {
    if(window == NULL || name == NULL) return;
    if(var_find_own_member_var(window, name) != NULL) return;
    var_t* v = var_find_own_member_var(vm->root, name);
    if(v == NULL) {
        node_t* n = vm_find(vm, name);
        if(n != NULL) v = n->var;
    }
    if(v == NULL) return;   /* engine built without this builtin: skip */
    var_add(window, name, v);
}

/* Pin an Object.prototype.toString brand ([object Navigator] / [object History]
 * / [object Location] / ...) on a singleton instance. Same hidden own-member
 * trick js_dom.c uses for elements: without it these read as the
 * fingerprintable [object Object]. */
static void web_tag_brand(vm_t* vm, var_t* obj, const char* brand) {
    if(vm == NULL || obj == NULL || brand == NULL) return;
    vm->gc.gc_defer++;
    node_t* n = var_add(obj, SYMKEY_TOSTRINGTAG, var_new_str(vm, brand));
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    vm->gc.gc_defer--;
}

/* ------------------------------------------------------------------ */
/* DOMException                                                        */
/*                                                                     */
/* core-js's DOMException polyfill (taobao 603.js) opens with          */
/*   O = globalThis.DOMException || (probe IIFE)                       */
/* where the probe posts a WeakMap through a MessageChannel and expects */
/* a DataCloneError to come back. With no DOMException global the probe */
/* runs, our postMessage does not throw, the IIFE returns undefined,    */
/* and every later `new O(...)` throws "there is no class: 'O'" - the   */
/* module dies before React mounts, leaving #ice-container empty. A     */
/* spec-shaped DOMException short-circuits `i("DOMException")` so O is   */
/* a real constructor and the whole feature-test cascade passes.        */
/* ------------------------------------------------------------------ */

/* Legacy DOMException name -> code (Web IDL). Unknown names map to 0. */
static int domex_legacy_code(const char* name) {
    if(name == NULL) return 0;
    static const struct { const char* n; int c; } tbl[] = {
        {"IndexSizeError",1},{"HierarchyRequestError",3},{"WrongDocumentError",4},
        {"InvalidCharacterError",5},{"NoModificationAllowedError",7},{"NotFoundError",8},
        {"NotSupportedError",9},{"InUseAttributeError",10},{"InvalidStateError",11},
        {"SyntaxError",12},{"InvalidModificationError",13},{"NamespaceError",14},
        {"InvalidAccessError",15},{"TypeMismatchError",17},{"SecurityError",18},
        {"NetworkError",19},{"AbortError",20},{"URLMismatchError",21},
        {"QuotaExceededError",22},{"TimeoutError",23},{"InvalidNodeTypeError",24},
        {"DataCloneError",25}
    };
    for(size_t i = 0; i < sizeof(tbl)/sizeof(tbl[0]); ++i)
        if(strcmp(tbl[i].n, name) == 0) return tbl[i].c;
    return 0;
}

/* new DOMException(message, name): name defaults to "Error"; code is the
 * legacy mapping of name. */
static var_t* native_domex_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    mstr_t* a = mstr_new("");
    mstr_t* b = mstr_new("");
    var_t* m = js_arg(env, 0);
    var_t* n = js_arg(env, 1);
    const char* msg = "";
    if(m != NULL && m->type != V_UNDEF && m->type != V_NULL) msg = js_cstr(m, a);
    const char* nm = "Error";
    if(n != NULL && n->type != V_UNDEF && n->type != V_NULL) {
        const char* s = js_cstr(n, b);
        if(s != NULL && s[0] != '\0') nm = s;
    }
    web_set_str(vm, self, "message", msg);
    web_set_str(vm, self, "name", nm);
    web_set_int(vm, self, "code", domex_legacy_code(nm));
    mstr_free(a);
    mstr_free(b);
    return NULL;
}

/* "name: message" - matches Error.prototype.toString so core-js's
 * `"2: 1" !== String(new DOMException(1,2))` feature test passes. */
static var_t* native_domex_toString(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    mstr_t* out = mstr_new("");
    mstr_t* t = mstr_new("");
    if(self != NULL) {
        var_t* nm = get_obj(self, "name");
        var_t* ms = get_obj(self, "message");
        mstr_append(out, (nm != NULL) ? js_cstr(nm, t) : "Error");
        mstr_reset(t);
        mstr_append(out, ": ");
        if(ms != NULL) mstr_append(out, js_cstr(ms, t));
    }
    var_t* r = var_new_str(vm, out->cstr);
    mstr_free(out);
    mstr_free(t);
    return r;
}

/* Growable name list used to snapshot the global scope's own binding names
 * before mirroring them onto window (mutating a hash map while iterating it is
 * unsafe, so collect first, link second). */
typedef struct { char** v; size_t n; size_t cap; } web_name_list_t;
static void web_collect_root_name(const char* key, void* value, void* ud) {
    web_name_list_t* l = (web_name_list_t*)ud;
    node_t* node = (node_t*)value;
    if(key == NULL || node == NULL || node->invisable) return;
    if(l->n == l->cap) {
        size_t nc = (l->cap == 0) ? 256 : l->cap * 2;
        char** nv = (char**)realloc(l->v, nc * sizeof(char*));
        if(nv == NULL) return;
        l->v = nv; l->cap = nc;
    }
    l->v[l->n++] = strdup(key);
}

static void web_mirror_globals(vm_t* vm, var_t* window) {
    static const char* kNames[] = {
        /* dialogs + timers (alert/setTimeout come from the DOM bridge) */
        "alert", "confirm", "prompt",
        "setTimeout", "setInterval", "clearTimeout", "clearInterval",
        "requestAnimationFrame", "cancelAnimationFrame", "queueMicrotask",
        /* global functions this bridge installs */
        "parseInt", "parseFloat", "isNaN", "isFinite",
        "encodeURIComponent", "decodeURIComponent", "encodeURI", "decodeURI",
        "escape", "unescape", "atob", "btoa",
        "getComputedStyle", "matchMedia", "fetch",
        /* engine builtins, so `window.Object` and friends resolve */
        "console", "Object", "Array", "String", "Number", "Boolean",
        "Function", "Date", "Math", "JSON", "RegExp", "Error", "TypeError",
        "RangeError", "Promise", "Map", "Set", "Symbol", "Infinity", "NaN",
        /* classes, for `instanceof` checks against the globals */
        "Event", "CustomEvent", "MouseEvent", "KeyboardEvent",
        "Element", "Document", "Storage", "Location", "History",
        "Navigator", "Screen", "Performance", "XMLHttpRequest",
        "Response", "Headers", "URL", "URLSearchParams", "CSS",
        "Request", "Blob", "FormData", "DOMException", "MessageChannel",
        "MessagePort"
    };
    /* A/B knob (MARIO_NOQMT): withhold the native queueMicrotask so polyfills
     * (core-js) install their own - on rokid.com the engine-backed microtask
     * loses React-flight reactions, the MutationObserver-backed one does not. */
    bool no_qmt = (getenv("MARIO_NOQMT") != NULL);
    for(size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i) {
        if(no_qmt && strcmp(kNames[i], "queueMicrotask") == 0) continue;
        web_link_global(vm, window, kNames[i]);
    }

    /* window's own value properties live on the global scope as accessors; the
     * mirror above would miss them because they are not in kNames. */
    static const char* kWinProps[] = {
        "innerWidth", "innerHeight", "outerWidth", "outerHeight",
        "screenX", "screenY", "scrollX", "scrollY",
        "pageXOffset", "pageYOffset", "devicePixelRatio", "length"
    };
    for(size_t i = 0; i < sizeof(kWinProps) / sizeof(kWinProps[0]); ++i)
        web_link_global(vm, window, kWinProps[i]);

    /* Chrome's window IS the global object: every global binding (engine
     * builtins, DOM/WebIDL constructors, host functions) is simultaneously an
     * own window property. The fixed lists above can never keep up with the
     * full surface, and bot-detection VMPs (baxia et_f / fireye) probe it
     * directly - a sparse window reads as a non-browser and sends them down a
     * degraded path. Mirror every visible global-scope binding onto window so
     * `window.HTMLDivElement`, `window.WebSocket`, ... resolve exactly as in
     * Chrome. web_link_global skips names window already owns, so the
     * DOM-specific properties installed earlier keep precedence. */
    web_name_list_t rl = { NULL, 0, 0 };
    hash_map_iterate(&vm->root->children, web_collect_root_name, &rl);
    for(size_t i = 0; i < rl.n; ++i) {
        web_link_global(vm, window, rl.v[i]);
        free(rl.v[i]);
    }
    free(rl.v);
}

/* ------------------------------------------------------------------ */
/* Registration                                                       */
/* ------------------------------------------------------------------ */

void js_web_callbacks_init(js_web_callbacks_t* cb) {
    if(cb != NULL) memset(cb, 0, sizeof(*cb));
}

/* window.chrome: Chromium exposes this object; its absence is one of the
 * strongest "not a real Chrome" tells that bot detectors check first. The
 * methods return inert values - only their existence and shape matter. */
static var_t* chrome_null(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data; return var_new_null(vm);
}
static var_t* chrome_false(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data; return var_new_bool(vm, false);
}
static var_t* chrome_csi(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* o = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_add(o, "startE",  var_new_int(vm, 0));
    var_add(o, "onloadT", var_new_int(vm, 0));
    var_add(o, "pageT",   var_new_int(vm, 0));
    var_add(o, "tran",    var_new_int(vm, 15));
    vm->gc.gc_defer--;
    return o;
}
static var_t* chrome_loadTimes(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* o = var_new_obj_no_proto(vm, NULL, NULL);
    vm->gc.gc_defer++;
    var_add(o, "requestTime",    var_new_float(vm, 0.0f));
    var_add(o, "startLoadTime",  var_new_float(vm, 0.0f));
    var_add(o, "commitLoadTime", var_new_float(vm, 0.0f));
    var_add(o, "finishDocumentLoadTime", var_new_float(vm, 0.0f));
    var_add(o, "finishLoadTime", var_new_float(vm, 0.0f));
    var_add(o, "firstPaintTime", var_new_float(vm, 0.0f));
    var_add(o, "firstPaintAfterLoadTime", var_new_float(vm, 0.0f));
    var_add(o, "navigationType", var_new_str(vm, "Other"));
    var_add(o, "npnNegotiatedProtocol", var_new_str(vm, "http/1.1"));
    var_add(o, "wasNpnNegotiated", var_new_bool(vm, false));
    var_add(o, "wasAlternateProtocolAvailable", var_new_bool(vm, false));
    var_add(o, "wasFetchedViaSpdy", var_new_bool(vm, false));
    vm->gc.gc_defer--;
    return o;
}
static var_t* chrome_new(vm_t* vm) {
    var_t* c = var_new_obj_no_proto(vm, NULL, NULL);
    if(c == NULL) return NULL;
    vm->gc.gc_defer++;
    var_t* app = var_new_obj_no_proto(vm, NULL, NULL);
    var_add(app, "isInstalled", var_new_bool(vm, false));
    var_t* is = var_new_obj_no_proto(vm, NULL, NULL);
    var_add(is, "DISABLED",      var_new_str(vm, "disabled"));
    var_add(is, "INSTALLED",     var_new_str(vm, "installed"));
    var_add(is, "NOT_INSTALLED", var_new_str(vm, "not_installed"));
    var_add(app, "InstallState", is);
    var_t* rs = var_new_obj_no_proto(vm, NULL, NULL);
    var_add(rs, "CANNOT_RUN",   var_new_str(vm, "cannot_run"));
    var_add(rs, "READY_TO_RUN", var_new_str(vm, "ready_to_run"));
    var_add(rs, "RUNNING",      var_new_str(vm, "running"));
    var_add(app, "RunningState", rs);
    vm_reg_native_on(vm, app, "getDetails()",     chrome_null,  NULL);
    vm_reg_native_on(vm, app, "getIsInstalled()", chrome_false, NULL);
    vm_reg_native_on(vm, app, "installState(cb)", chrome_null,  NULL);
    vm_reg_native_on(vm, app, "runningState()",   chrome_null,  NULL);
    var_add(c, "app", app);
    var_t* rt = var_new_obj_no_proto(vm, NULL, NULL);
    vm_reg_native_on(vm, rt, "connect(i)",   chrome_null, NULL);
    vm_reg_native_on(vm, rt, "sendMessage(m, r, o)", chrome_null, NULL);
    var_add(c, "runtime", rt);
    vm_reg_native_on(vm, c, "csi()",       chrome_csi,       NULL);
    vm_reg_native_on(vm, c, "loadTimes()", chrome_loadTimes, NULL);
    vm->gc.gc_defer--;
    return c;
}

static var_t* storage_new(vm_t* vm) {
    var_t* s = new_obj(vm, CLS_STORAGE, 0);
    if(s == NULL) return NULL;
    /* The hidden entry array is created before it is rooted on the instance. */
    vm->gc.gc_defer++;
    var_t* items = var_new_array(vm);
    node_t* n = var_add(s, STORAGE_ITEMS, items);
    if(n != NULL) { n->invisable = 1; n->be_unenumerable = 1; }
    vm->gc.gc_defer--;
    return s;
}

/* ---- Bot-detection surface parity: WebSocket / FileReader / Worker /
 * visualViewport are standard Chrome globals this engine never registered.
 * baxia et_f and fireye resolve every decoded identifier with `name in window`
 * and a sparse window reads as a non-browser, dropping the VMP down a degraded
 * token path - so existence and spec shape matter even where the wire behaviour
 * (socket frames, file decoding, thread spawn) is not backed yet. The
 * constructors carry the spec members and constants; event hooks are present
 * and inert. */
static var_t* native_ws_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* u = js_arg(env, 0);
    var_add(self, "url", var_new_str(vm,
        (u != NULL && u->type == V_STRING) ? var_get_str(u) : ""));
    var_add(self, "readyState",     var_new_int(vm, 0));
    var_add(self, "bufferedAmount", var_new_int(vm, 0));
    var_add(self, "extensions",     var_new_str(vm, ""));
    var_add(self, "protocol",       var_new_str(vm, ""));
    var_add(self, "binaryType",     var_new_str(vm, "blob"));
    var_add(self, "onopen",    var_new_null(vm));
    var_add(self, "onmessage", var_new_null(vm));
    var_add(self, "onerror",   var_new_null(vm));
    var_add(self, "onclose",   var_new_null(vm));
    return NULL;
}

static var_t* native_ws_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data; return NULL;
}

static var_t* native_ws_close(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self != NULL) var_add(self, "readyState", var_new_int(vm, 3));
    return NULL;
}

static var_t* native_fr_ctor(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_add(self, "readyState", var_new_int(vm, 0));
    var_add(self, "result", var_new_null(vm));
    var_add(self, "error",  var_new_null(vm));
    var_add(self, "onloadstart", var_new_null(vm));
    var_add(self, "onprogress",  var_new_null(vm));
    var_add(self, "onload",      var_new_null(vm));
    var_add(self, "onabort",     var_new_null(vm));
    var_add(self, "onerror",     var_new_null(vm));
    var_add(self, "onloadend",   var_new_null(vm));
    return NULL;
}

/* readAs*: flip to DONE with an empty result and run the load hooks. The blob
 * payload is not decoded yet; the state machine and callback order are what the
 * feature probes observe. */
static var_t* native_fr_read(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_add(self, "readyState", var_new_int(vm, 2));
    var_add(self, "result", var_new_str(vm, ""));
    static const char* kHooks[] = { "onload", "onloadend" };
    for(size_t i = 0; i < sizeof(kHooks) / sizeof(kHooks[0]); ++i) {
        var_t* cb = var_find_own_member_var(self, kHooks[i]);
        if(cb == NULL || !cb->is_func) continue;
        var_t* args = var_new_array(vm);
        var_t* r = call_m_func(vm, self, cb, args);
        if(r != NULL) var_unref(r);
        var_unref(args);
    }
    return NULL;
}

static var_t* native_worker_ctor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    var_t* args = get_func_args(env);
    node_t* n0 = args ? var_array_get(args, 0) : NULL;
    var_t* a0 = (n0 != NULL) ? n0->var : NULL;
    const char* url = (a0 != NULL && a0->type == V_STRING) ? var_get_str(a0) : NULL;
    if(getenv("EWEB_WKDBG") != NULL)
        fprintf(stderr, "[wkdbg] new Worker(%s)\n", url ? url : "?");
    var_add(self, "url", var_new_str(vm, url ? url : ""));
    /* Recover the blob script text so postMessage can actually start the
     * worker; a classic (http) URL has no inline source - worker_boot fetches
     * it over the http_request hook on first postMessage (baidu mapgl's
     * vector-tile decoder is a classic-URL worker: /res/newui/worker_wasm_*.js;
     * leaving it inert stalled every tile request and the map stayed gray). */
    const char* src = bloburl_lookup(url);
    if(src != NULL) var_add(self, "@@wsrc", var_new_str(vm, src));
    var_add(self, "onmessage", var_new_null(vm));
    var_add(self, "onerror",   var_new_null(vm));
    return NULL;
}

/* ---- Same-thread Web Worker --------------------------------------
 * A real browser runs the worker script on its own thread; this engine has no
 * JS thread pool, so the blob script is executed on the main VM inside a
 * wrapper function whose parameters supply the worker globals (self,
 * postMessage, importScripts) and whose body declares a local `onmessage`, so
 * the script's bare `onmessage = fn` assignment is captured instead of landing
 * on the page global.  Messages are delivered by invoking the peer handler
 * with a {data} event, which runs the worker's REAL code - including its
 * XMLHttpRequests - rather than silently dropping them the way the old noop
 * postMessage did.  That drop was a hard stall: fingerprint/token SDKs hand the
 * request to a blob worker and await its onmessage reply forever.
 *
 * Handler registration comes in three shapes, all of which must land on the
 * instance: bare `onmessage = fn` (captured by the wrapper's return), the
 * worker-side `self.onmessage = fn` (amap's AMapWorker ctor), and
 * `addEventListener("message", fn)` on either side (amap's Actor reply path
 * listens on the main-thread Worker object). The old no-op addEventListener
 * plus a shim whose onmessage writes went nowhere dropped BOTH legs of amap's
 * flydata tile pipeline: loadFlyData never reached the worker and its replies
 * never reached the Actor, leaving every tile LOADING and the map blank. */

/* "message" listener registries, one per pipe direction, both hung off the
 * instance: "@@wlisteners" holds main-thread Worker.addEventListener hooks
 * (they receive the worker's REPLIES), "@@wslisteners" holds worker-side
 * self.addEventListener hooks (they receive main->worker REQUESTS). Same
 * {type, fn} record shape as the XHR registry. */
static var_t* worker_listeners(vm_t* vm, var_t* worker, const char* key, bool create) {
    var_t* arr = get_obj(worker, key);
    if(arr == NULL && create) {
        vm->gc.gc_defer++;
        arr = var_new_array(vm);
        var_add(worker, key, arr);
        vm->gc.gc_defer--;
    }
    return arr;
}

static void worker_add_listener(vm_t* vm, var_t* worker, const char* key,
                                var_t* type_v, var_t* fn) {
    mstr_t* ts = mstr_new("");
    const char* type = js_cstr(type_v, ts);
    if(type != NULL && type[0] != 0 && fn != NULL && fn->is_func) {
        var_t* arr = worker_listeners(vm, worker, key, true);
        if(arr != NULL) {
            vm->gc.gc_defer++;
            var_t* rec = var_new_obj(vm, NULL, NULL, NULL);
            var_add(rec, "type", var_new_str(vm, type));
            var_add(rec, "fn", fn);
            var_array_add(arr, rec);
            vm->gc.gc_defer--;
        }
    }
    mstr_free(ts);
}

static void worker_remove_listener(vm_t* vm, var_t* worker, const char* key,
                                   var_t* type_v, var_t* fn) {
    var_t* arr = worker_listeners(vm, worker, key, false);
    if(arr == NULL) return;
    mstr_t* ts = mstr_new("");
    const char* type = js_cstr(type_v, ts);
    int n = (int)var_array_size(arr);
    for(int i = 0; i < n; ++i) {
        node_t* nd = var_array_get(arr, i);
        if(nd == NULL || nd->var == NULL) continue;
        var_t* tv = get_obj(nd->var, "type");
        var_t* fv = get_obj(nd->var, "fn");
        const char* tstr = (tv != NULL) ? var_get_str(tv) : NULL;
        if(tstr != NULL && type != NULL && strcmp(tstr, type) == 0 && fv == fn)
            var_add(nd->var, "fn", var_new_null(vm));   /* neutralise in place */
    }
    mstr_free(ts);
}

/* Deliver one {data} event. to_worker=false targets the main-thread side
 * (page's worker.onmessage + Worker.addEventListener listeners) and is used
 * for the worker's replies; to_worker=true targets the worker body
 * (self.onmessage / boot-captured handler + self.addEventListener listeners)
 * and is used for main->worker requests. */
/* TEMP DIAG: one member of a worker reply, name + type + shape. */
typedef struct { const char* pre; } wk_shape_ctx;
static void wk_dump_shape(var_t* msg, const char* pre);
static void wk_reply_shape_each(const char* key, void* value, void* user_data) {
    wk_shape_ctx* sc = (wk_shape_ctx*)user_data;
    const char* pre = (sc != NULL && sc->pre != NULL) ? sc->pre : "";
    node_t* nd = (node_t*)value;
    if(nd == NULL || nd->var == NULL) return;
    var_t* v = nd->var;
    char extra[96];
    extra[0] = 0;
    if(v->is_array)
        snprintf(extra, sizeof(extra), " len=%u", (unsigned)var_array_size(v));
    else if(v->children.buckets != NULL)
        snprintf(extra, sizeof(extra), " members=%u", (unsigned)hash_map_size(&v->children));
    else if(v->type == V_STRING && var_get_str(v) != NULL)
        snprintf(extra, sizeof(extra), " str=%.40s", var_get_str(v));
    fprintf(stderr, "[wkdbg]   %s.%s type=%d%s\n", pre, key ? key : "?", (int)v->type, extra);
    /* TEMP: one level deeper into reply payloads so decoded tile geometry
     * (typed arrays / buckets) can be told from empty acks. */
    if(key != NULL && strcmp(key, "data") == 0 && v->children.buckets != NULL) {
        char sub[64];
        snprintf(sub, sizeof(sub), "%s.data", pre);
        wk_dump_shape(v, sub);
    }
}
static void wk_dump_shape(var_t* msg, const char* pre) {
    if(msg == NULL || msg->children.buckets == NULL) return;
    wk_shape_ctx sc;
    sc.pre = pre;
    hash_map_iterate(&msg->children, wk_reply_shape_each, &sc);
}

static void worker_dispatch(vm_t* vm, var_t* worker, var_t* msg, bool to_worker) {
    var_t* ev = var_new_obj_no_proto(vm, NULL, NULL);
    if(ev == NULL) return;
    vm->gc.gc_defer++;
    /* Engine-scheduled worker compute (amap's pbf tile decode: sortByZIndex /
     * handlerTileBuilding) runs synchronously here and freezes the GL work
     * sequence for seconds - the same signature as baidu's rAF busy-wait, but
     * legitimate work that must not be spin-cut. Mark the dispatch so the
     * embedder watchdog exempts it (see EWebJs.cc spin cut). */
    vm->worker_task_depth++;
    var_add(ev, "data", (msg != NULL) ? var_ref(msg) : var_new_null(vm));
    var_t* cargs = var_new_array(vm);
    var_array_add(cargs, ev);
    var_t* cb;
    if(to_worker) {
        cb = get_obj(worker, "@@wselfmsg");
        if(cb == NULL || !cb->is_func) cb = get_obj(worker, "@@whandler");
    } else {
        cb = var_find_own_member_var(worker, "onmessage");
    }
    if(cb != NULL && cb->is_func) {
        var_t* r = call_m_func(vm, worker, cb, cargs);
        if(r != NULL) var_unref(r);
        if(getenv("EWEB_WKDBG") != NULL && vm->propagating_err != NULL) {
            var_t* em = get_obj(vm->propagating_err, "message");
            var_t* ek = get_obj(vm->propagating_err, "stack");
            fprintf(stderr, "[wkdbg] dispatch threw msg=%.200s stack=%.500s\n",
                    (em != NULL && var_get_str(em)) ? var_get_str(em) : "?",
                    (ek != NULL && var_get_str(ek)) ? var_get_str(ek) : "?");
        }
    }
    var_t* arr = worker_listeners(vm, worker,
                                  to_worker ? "@@wslisteners" : "@@wlisteners", false);
    if(getenv("EWEB_WKDBG") != NULL)
        fprintf(stderr, "[wkdbg] dispatch to_worker=%d cb=%d listeners=%d\n",
                to_worker ? 1 : 0, (cb != NULL && cb->is_func) ? 1 : 0,
                arr ? (int)var_array_size(arr) : 0);
    /* Reply-content probe: baidu's worker wraps decode failures in try/catch
     * and posts {error:"parse_error"} instead of throwing, so a reply count
     * alone cannot tell real tile data from silently swallowed wasm traps. */
    if(getenv("EWEB_WKDBG") != NULL && !to_worker && msg != NULL) {
        var_t* er = get_obj(msg, "error");
        var_t* ac = get_obj(msg, "action");
        var_t* tk = get_obj(msg, "tileKey");
        var_t* rid = get_obj(msg, "id");
        fprintf(stderr, "[wkdbg] reply type=%d members=%u error=%.80s ert=%d erm=%u action=%.40s tileKey=%.60s id=%.40s\n",
                (int)msg->type,
                (msg->children.buckets != NULL)
                    ? (unsigned)hash_map_size(&msg->children) : 0u,
                (er != NULL && var_get_str(er)) ? var_get_str(er) : "-",
                (er != NULL) ? (int)er->type : -1,
                (er != NULL && er->children.buckets != NULL)
                    ? (unsigned)hash_map_size(&er->children) : 0u,
                (ac != NULL && var_get_str(ac)) ? var_get_str(ac) : "-",
                (tk != NULL && var_get_str(tk)) ? var_get_str(tk) : "-",
                (rid != NULL && var_get_str(rid)) ? var_get_str(rid) : "-");
        /* TEMP DIAG: member-name/shape dump of the first replies, to tell
         * real tile geometry from empty acks. Remove with the other probes. */
        static int s_wkshape = 0;
        if(s_wkshape < 200) {
            s_wkshape++;
            wk_dump_shape(msg, "rep");
            if(er != NULL && er->children.buckets != NULL) {
                wk_dump_shape(er, "rep.error");
                mstr_t* tmp = mstr_new("");
                fprintf(stderr, "[wkdbg] rep.error json=%.300s\n", js_cstr(er, tmp));
                mstr_free(tmp);
                var_t* em = get_obj(er, "message");
                var_t* en = get_obj(er, "name");
                fprintf(stderr, "[wkdbg] rep.error name=%.60s message=%.200s\n",
                        (en != NULL && var_get_str(en)) ? var_get_str(en) : "-",
                        (em != NULL && var_get_str(em)) ? var_get_str(em) : "-");
                {
                    const char* tl = mario_last_throw_loc();
                    if(tl != NULL && tl[0] != 0)
                        fprintf(stderr, "[wkdbg] rep.error lastthrow:\n%s", tl);
                }
            }
        }
    }
    if(getenv("EWEB_WKDBG") != NULL && to_worker && msg != NULL) {
        var_t* rt = get_obj(msg, "type");
        var_t* rid = get_obj(msg, "id");
        fprintf(stderr, "[wkdbg] req type=%.40s id=%.40s\n",
                (rt != NULL && var_get_str(rt)) ? var_get_str(rt) : "-",
                (rid != NULL && var_get_str(rid)) ? var_get_str(rid) : "-");
        static int s_wkreq = 0;
        if(s_wkreq < 10) {
            s_wkreq++;
            wk_dump_shape(msg, "req");
            var_t* rd = get_obj(msg, "data");
            if(rd != NULL && rd->children.buckets != NULL) {
                mstr_t* tmp = mstr_new("");
                fprintf(stderr, "[wkdbg] req.data json=%.300s\n", js_cstr(rd, tmp));
                mstr_free(tmp);
            }
        }
    }
    if(arr != NULL) {
        int n = (int)var_array_size(arr);
        for(int i = 0; i < n; ++i) {
            node_t* nd = var_array_get(arr, i);
            if(nd == NULL || nd->var == NULL) continue;
            var_t* tv = get_obj(nd->var, "type");
            var_t* fv = get_obj(nd->var, "fn");
            const char* tstr = (tv != NULL) ? var_get_str(tv) : NULL;
            if(tstr == NULL || strcmp(tstr, "message") != 0) continue;
            if(fv == NULL || !fv->is_func) continue;
            var_t* r = call_m_func(vm, worker, fv, cargs);
            if(r != NULL) var_unref(r);
            if(getenv("EWEB_WKDBG") != NULL && vm->propagating_err != NULL) {
                var_t* em = get_obj(vm->propagating_err, "message");
                var_t* ek = get_obj(vm->propagating_err, "stack");
                fprintf(stderr, "[wkdbg] listener threw msg=%.200s stack=%.500s\n",
                        (em != NULL && var_get_str(em)) ? var_get_str(em) : "?",
                        (ek != NULL && var_get_str(ek)) ? var_get_str(ek) : "?");
            }
        }
    }
    var_unref(cargs);
    vm->worker_task_depth--;
    vm->gc.gc_defer--;
}

static var_t* worker_self_post(vm_t* vm, var_t* env, void* data) {
    var_t* worker = (var_t*)data;
    if(worker == NULL) return NULL;
    worker_dispatch(vm, worker, js_arg(env, 0), false);
    return NULL;
}
static var_t* worker_noop(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data; return NULL;
}
/* self.addEventListener / self.removeEventListener inside the worker body. */
static var_t* worker_self_addEventListener(vm_t* vm, var_t* env, void* data) {
    var_t* worker = (var_t*)data;
    if(worker != NULL)
        worker_add_listener(vm, worker, "@@wslisteners", js_arg(env, 0), js_arg(env, 1));
    return NULL;
}
static var_t* worker_self_removeEventListener(vm_t* vm, var_t* env, void* data) {
    var_t* worker = (var_t*)data;
    if(worker != NULL)
        worker_remove_listener(vm, worker, "@@wslisteners", js_arg(env, 0), js_arg(env, 1));
    return NULL;
}
/* self.onmessage accessor: reads/writes a dedicated worker-side slot so the
 * worker body's `self.onmessage = fn` neither swallows nor clobbers the
 * page's main-thread worker.onmessage handler. */
static var_t* worker_self_onmessage_get(vm_t* vm, var_t* env, void* data) {
    (void)env;
    var_t* worker = (var_t*)data;
    var_t* h = (worker != NULL) ? get_obj(worker, "@@wselfmsg") : NULL;
    return (h != NULL) ? h : var_new_null(vm);
}
static var_t* worker_self_onmessage_set(vm_t* vm, var_t* env, void* data) {
    var_t* worker = (var_t*)data;
    if(worker == NULL) return NULL;
    var_t* v = js_arg(env, 0);
    vm->gc.gc_defer++;
    var_add(worker, "@@wselfmsg", (v != NULL) ? v : var_new_null(vm));
    vm->gc.gc_defer--;
    return NULL;
}
#define WORKER_EVAL_RET "__$mario_worker_fn$__"
/* During the synchronous boot `document` must behave like an UNBOUND
 * identifier whose read throws - amap's isWorkerEnv() is
 * `try{return document,!1}catch(t){return!0}`. Lifting the page's document
 * member out of the root is not enough on its own: the stringified chunk
 * factories are sloppy (the "use strict" directive lived on the outer UMD
 * wrapper that was NOT stringified), and this engine's deliberate sloppy
 * leniency turns an unbound READ into undefined instead of a ReferenceError,
 * so the probe would sail through with DW=false. Park a throwing accessor on
 * the root for the boot instead: every read resolves to the getter and
 * throws, sloppy or strict, exactly like a real worker global. */
static var_t* worker_doc_absent(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    if(getenv("EWEB_WKDBG") != NULL)
        fprintf(stderr, "[wkdbg] document getter fired\n");
    vm_throw_type_native(vm, "ReferenceError", "document is not defined");
    return NULL;
}
static void worker_boot(vm_t* vm, var_t* self) {
    var_t* srcv = get_obj(self, "@@wsrc");
    if(srcv == NULL || var_get_str(srcv) == NULL) {
        /* Classic-URL worker (no blob source): fetch the script text over the
         * blocking http_request hook, resolved against the page URL. baidu
         * mapgl decodes every vector tile inside new Worker("/res/newui/
         * worker_wasm_*.js"); without this fetch the worker never booted, no
         * tile data was ever requested and the map stayed at its clear color.
         * One synchronous RTT at first postMessage mirrors the browser's
         * worker-script load before the first message is handled. */
        var_t* urlv = get_obj(self, "url");
        const char* url = (urlv != NULL) ? var_get_str(urlv) : NULL;
        js_web_state* st = web_state(vm);
        if(url != NULL && url[0] != 0 && st != NULL && st->cb.http_request != NULL) {
            const char* base = "";
            if(st->location != NULL) {
                var_t* hv = get_obj(st->location, "href");
                if(hv != NULL && var_get_str(hv) != NULL) base = var_get_str(hv);
            }
            char* abs = url_resolve2(base, url);
            int status = 0; char* out_body = NULL; char* out_hdrs = NULL; int body_len = 0;
            bool ok = st->cb.http_request(web_ctx(vm), "GET", abs, NULL, NULL,
                                          &status, &out_body, &out_hdrs, &body_len);
            if(getenv("EWEB_WKDBG") != NULL)
                fprintf(stderr, "[wkdbg] fetch script %s ok=%d status=%d len=%d\n",
                        abs ? abs : "?", ok ? 1 : 0, status, body_len);
            if(ok && status == 200 && out_body != NULL) {
                vm->gc.gc_defer++;
                var_add(self, "@@wsrc", var_new_str(vm, out_body));
                vm->gc.gc_defer--;
                srcv = get_obj(self, "@@wsrc");
            }
            if(out_body != NULL) mario_free(out_body);
            if(out_hdrs != NULL) mario_free(out_hdrs);
            if(abs != NULL) mario_free(abs);
        }
        if(srcv == NULL || var_get_str(srcv) == NULL) return;
    }
    /* The blob shares the page VM, so browser globals leak into the "worker".
     * For the synchronous boot, lift the page's document/window members out of
     * the global root (restored after): document is replaced by a throwing
     * accessor (see worker_doc_absent above) so amap's isWorkerEnv() probe
     * sees a real ReferenceError even inside the sloppy chunk factories, and
     * window stays reachable as a bare stub - the bundle reads
     * window.movingDraw while assembling sharedChunk. */
    mstr_t* w = mstr_new("(function(self,postMessage,importScripts){\"use strict\";var onmessage;try{\n");
    /* In a real worker `document` is UNBOUND, so `typeof document` is the safe
     * "undefined" probe (isBrowser() relies on it). The throwing accessor above
     * makes document a bound accessor property, and typeof on an accessor
     * invokes the getter - which would throw and abort the boot. Rewrite the
     * typeof probe to a guaranteed-unbound name so it keeps its exact worker
     * semantics; bare `document` reads still hit the accessor and throw. */
    {
        mstr_t* body = mstr_new("");
        const char* s = var_get_str(srcv);
        const char* pat = "typeof document";
        const char* p;
        while((p = strstr(s, pat)) != NULL) {
            mstr_append_n(body, s, (uint32_t)(p - s));
            mstr_append(body, "typeof __$mario_worker_no_doc$__");
            s = p + strlen(pat);
        }
        mstr_append(body, s);
        mstr_append(w, body->cstr);
        mstr_free(body);
    }
    mstr_append(w, "\n}catch(e){self.__$mario_worker_err$__=e;}\n");
    mstr_append(w, "return (self.onmessage&&typeof self.onmessage==='function')?self.onmessage:((typeof onmessage!=='undefined')?onmessage:null);})");
    mstr_t* code = mstr_new(WORKER_EVAL_RET " = (");
    mstr_append(code, w->cstr);
    mstr_append(code, "\n);");
    mstr_free(w);
    extern void js_compile_set_quiet(bool quiet);
    js_compile_set_quiet(true);
    /* Register the body's pc range in the shared bc stream: the worker's
     * async decode continuations run outside worker_dispatch (promise-
     * polyfill MessageChannel flush), so the spin-cut watchdog identifies
     * worker compute by pc range as well (see EWebJs.cc). */
    uint32_t wbc_lo = vm->bc.cindex;
    bool ok = vm_load_run_native(vm, code->cstr);
    if(ok && vm->bc.cindex > wbc_lo && vm->worker_bc_num < 8) {
        vm->worker_bc_lo[vm->worker_bc_num] = wbc_lo;
        vm->worker_bc_hi[vm->worker_bc_num] = vm->bc.cindex;
        vm->worker_bc_num++;
        if(getenv("EWEB_WKDBG") != NULL)
            fprintf(stderr, "[wkdbg] worker bc range [%u,%u)\n",
                    (unsigned)wbc_lo, (unsigned)vm->bc.cindex);
    }
    js_compile_set_quiet(false);
    mstr_free(code);
    if(!ok) return;
    var_t* fn = var_find_own_member_var(vm->root, WORKER_EVAL_RET);
    if(fn == NULL || !fn->is_func) return;
    var_ref(fn);
    var_t* shim = var_new_obj_no_proto(vm, NULL, NULL);
    var_add(shim, "postMessage", var_new_native_func(vm, worker_self_post, (void*)var_ref(self)));
    var_add(shim, "close",       var_new_native_func(vm, worker_noop, NULL));
    var_add(shim, "addEventListener",
            var_new_native_func(vm, worker_self_addEventListener, (void*)var_ref(self)));
    var_add(shim, "removeEventListener",
            var_new_native_func(vm, worker_self_removeEventListener, (void*)var_ref(self)));
    /* self.onmessage must read/write the INSTANCE slot (see accessors above);
     * a plain member here would swallow `self.onmessage = fn`. */
    js_acc_on(vm, shim, "onmessage", worker_self_onmessage_get,
              worker_self_onmessage_set, (void*)var_ref(self));
    /* The bundle reaches worker globals through `self.` - the flydata combo
     * request path runs `new self.Request(...)` + self.fetch, and the polyfill
     * probes read self.Object / TextEncoder / TextDecoder / location.origin.
     * A real dedicated worker owns all of these; mirror the page VM's same
     * named globals onto the bare shim so those reads resolve. */
    {
        static const char* kMirror[] = {
            "fetch", "Request", "Response", "Headers", "AbortController",
            "TextEncoder", "TextDecoder", "Object", "location", "URL", "Blob",
            "createImageBitmap", "Promise",
            "setTimeout", "clearTimeout", "setInterval", "clearInterval",
            "requestAnimationFrame", "cancelAnimationFrame",
            "performance", "navigator"
        };
        for(size_t i = 0; i < sizeof(kMirror) / sizeof(kMirror[0]); ++i) {
            var_t* g = var_find_own_member_var(vm->root, kMirror[i]);
            if(g != NULL) var_add(shim, kMirror[i], var_ref(g));
        }
    }
    var_t* cargs = var_new_array(vm);
    var_array_add(cargs, shim);
    var_array_add(cargs, var_new_native_func(vm, worker_self_post, (void*)var_ref(self)));
    var_array_add(cargs, var_new_native_func(vm, worker_noop, NULL));
    var_array_reverse(cargs); /* call_m_func expects the last arg at index 0 */
    /* Lift the browser globals out of the root for the synchronous boot (see
     * the isWorkerEnv note above). take transfers the member's reference to
     * us; the restoring var_add hands it back to the new node. */
    var_t* saved_doc = var_take_own_member(vm->root, "document");
    js_acc_on(vm, vm->root, "document", worker_doc_absent, NULL, NULL);
    var_t* saved_win = var_take_own_member(vm->root, "window");
    var_t* win_stub = var_new_obj(vm, NULL, NULL, NULL);
    if(win_stub != NULL) {
        var_add(win_stub, "movingDraw", var_new_bool(vm, false));
        var_add(vm->root, "window", win_stub);
    }
    var_t* r = call_m_func(vm, shim, fn, cargs);
    if(saved_win != NULL) var_add(vm->root, "window", saved_win);
    else var_delete_own_member(vm->root, "window");
    var_delete_own_member(vm->root, "document"); /* drop the throwing accessor */
    if(saved_doc != NULL) var_add(vm->root, "document", saved_doc);
    var_add(self, "@@whandler", (r != NULL) ? r : var_new_null(vm));
    var_unref(cargs);
    var_unref(fn);
    if(getenv("EWEB_WKDBG") != NULL) {
        fprintf(stderr, "[wkdbg] booted handler=%d\n", (r != NULL && r->is_func) ? 1 : 0);
        var_t* wsl = get_obj(self, "@@wslisteners");
        var_t* wsm = get_obj(self, "@@wselfmsg");
        fprintf(stderr, "[wkdbg] post-boot selfmsg=%d wslisteners=%d\n",
                (wsm != NULL && wsm->is_func) ? 1 : 0,
                wsl ? (int)var_array_size(wsl) : 0);
        var_t* we = get_obj(shim, "__$mario_worker_err$__");
        if(we != NULL && we->type != V_UNDEF && we->type != V_NULL) {
            mstr_t* es = mstr_new("");
            var_to_str(we, es);
            fprintf(stderr, "[wkdbg] boot error: %.300s\n", es->cstr);
            mstr_free(es);
            var_t* wm = get_obj(we, "message");
            var_t* ws = get_obj(we, "stack");
            if(wm != NULL) fprintf(stderr, "[wkdbg] boot err msg: %.200s\n", var_get_str(wm));
            if(ws != NULL) fprintf(stderr, "[wkdbg] boot err stack: %.600s\n", var_get_str(ws));
        }
        var_t* wh = get_obj(shim, "Wh");
        fprintf(stderr, "[wkdbg] shim Wh=%d err=%d\n",
                (wh != NULL && wh->type != V_UNDEF && wh->type != V_NULL) ? 1 : 0,
                (we != NULL && we->type != V_UNDEF && we->type != V_NULL) ? 1 : 0);
    }
}
static var_t* native_worker_postMessage(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    if(get_obj(self, "@@wdead") != NULL) return NULL;
    if(get_obj(self, "@@whandler") == NULL) worker_boot(vm, self);
    var_t* h = get_obj(self, "@@whandler");
    var_t* sm = get_obj(self, "@@wselfmsg");
    /* A body that registers only via self.addEventListener has no bare
     * handler; the worker-side listener registry still carries its hooks. */
    bool have_fn = (h != NULL && h->is_func) || (sm != NULL && sm->is_func);
    if(getenv("EWEB_WKDBG") != NULL) {
        var_t* la = get_obj(self, "@@wslisteners");
        fprintf(stderr, "[wkdbg] ->worker fn=%d listeners=%d\n",
                have_fn ? 1 : 0, la ? (int)var_array_size(la) : 0);
    }
    if(!have_fn && get_obj(self, "@@wslisteners") == NULL) return NULL;
    worker_dispatch(vm, self, js_arg(env, 0), true);
    return NULL;
}
/* Main-thread Worker.addEventListener: amap's Actor listens for the worker's
 * replies this way (target.addEventListener("message", this.gI)), so the
 * registry must live on the instance worker_dispatch delivers to. */
static var_t* native_worker_addEventListener(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self != NULL)
        worker_add_listener(vm, self, "@@wlisteners", js_arg(env, 0), js_arg(env, 1));
    return NULL;
}
static var_t* native_worker_removeEventListener(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* self = js_this(env);
    if(self != NULL)
        worker_remove_listener(vm, self, "@@wlisteners", js_arg(env, 0), js_arg(env, 1));
    return NULL;
}
static var_t* native_worker_terminate(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data;
    var_t* self = js_this(env);
    if(self != NULL) var_add(self, "@@wdead", var_new_int(vm, 1));
    return NULL;
}

static var_t* native_vv_scale(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data; return var_new_float64(vm, 1.0);
}
static var_t* native_vv_zero(vm_t* vm, var_t* env, void* data) {
    (void)env; (void)data; return var_new_int(vm, 0);
}

/* ================================================================== */
/* Web Audio API: AudioContext / OfflineAudioContext                   */
/* ================================================================== */

static void audio_dbg(vm_t* vm, const char* event) {
    if(getenv("MARIO_AUDIODBG") == NULL) return;
    char* stack = mario_format_stack(vm, NULL);
    fprintf(stderr, "[audiodbg] %s\n%s\n", event, stack != NULL ? stack : "");
    mario_free(stack);
}

/* AudioParam: { value, defaultValue, minValue, maxValue, + scheduling noops }.
 * The VMP sets .value then reads it back; scheduling methods are accepted but
 * only setValueAtTime actually updates the stored value (sufficient for the
 * offline-render fingerprint which sets params before startRendering). */
static var_t* native_ap_get_value(vm_t* vm, var_t* env, void* data) {
    (void)data; var_t* t = js_this(env);
    var_t* v = t ? var_find_own_member_var(t, "@@apval") : NULL;
    if(v != NULL) { var_ref(v); return v; }
    return var_new_float64(vm, 0.0);
}
static var_t* native_ap_set_value(vm_t* vm, var_t* env, void* data) {
    (void)data; var_t* t = js_this(env);
    if(t == NULL) return NULL;
    var_t* v = js_arg(env, 0);
    double d = js_num(v);
    var_add(t, "@@apval", var_new_float64(vm, d));
    return NULL;
}
static var_t* native_ap_sched(vm_t* vm, var_t* env, void* data) {
    /* setValueAtTime / linearRamp / exponentialRamp / setTargetAtTime:
     * store the target value so the render pass sees it. */
    (void)data; var_t* t = js_this(env);
    if(t == NULL) return NULL;
    double d = js_num(js_arg(env, 0));
    var_add(t, "@@apval", var_new_float64(vm, d));
    return t; /* spec returns the AudioParam for chaining */
}
static var_t* native_ap_cancel(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data; var_t* t = js_this(env); return t;
}

static var_t* make_audio_param(vm_t* vm, double def, double mn, double mx) {
    var_t* p = var_new_obj_no_proto(vm, NULL, NULL);
    if(p == NULL) return NULL;
    var_add(p, "@@apval", var_new_float64(vm, def));
    var_add(p, "defaultValue", var_new_float64(vm, def));
    var_add(p, "minValue", var_new_float64(vm, mn));
    var_add(p, "maxValue", var_new_float64(vm, mx));
    js_acc_on(vm, p, "value", native_ap_get_value, native_ap_set_value, NULL);
    vm_reg_native_on(vm, p, "setValueAtTime(v, t)",              native_ap_sched,  NULL);
    vm_reg_native_on(vm, p, "linearRampToValueAtTime(v, t)",     native_ap_sched,  NULL);
    vm_reg_native_on(vm, p, "exponentialRampToValueAtTime(v, t)",native_ap_sched,  NULL);
    vm_reg_native_on(vm, p, "setTargetAtTime(v, t, c)",          native_ap_sched,  NULL);
    vm_reg_native_on(vm, p, "cancelScheduledValues(t)",          native_ap_cancel, NULL);
    vm_reg_native_on(vm, p, "cancelAndHoldAtTime(t)",            native_ap_cancel, NULL);
    return p;
}

/* AudioNode.connect(dest) returns dest (spec); disconnect is a noop. */
static var_t* native_an_connect(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data;
    var_t* dest = js_arg(env, 0);
    /* Track the connection on the context for the render pass: store the
     * destination node id on the source so startRendering can walk the graph.
     * For the common fingerprint pattern (osc→comp→dest) we just record
     * that a connection happened; the render uses the stored node refs. */
    var_t* src = js_this(env);
    if(src != NULL && dest != NULL) {
        var_t* arr = var_find_own_member_var(src, "@@conn");
        if(arr == NULL) { arr = var_new_array(vm); var_add(src, "@@conn", arr); }
        var_array_add(arr, dest);
    }
    if(dest != NULL) { var_ref(dest); return dest; }
    return NULL;
}
static var_t* native_an_disconnect(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)data; (void)env; return NULL;
}

/* Helper: read an AudioParam's current value from a node member. */
static double ap_read(var_t* node, const char* name, double fallback) {
    if(node == NULL) return fallback;
    var_t* p = var_find_own_member_var(node, name);
    if(p == NULL) return fallback;
    var_t* v = var_find_own_member_var(p, "@@apval");
    return v ? (double)var_get_float64(v) : fallback;
}

/* --- OscillatorNode --- */
static var_t* native_create_oscillator(vm_t* vm, var_t* env, void* data) {
    (void)data;
    audio_dbg(vm, "createOscillator");
    var_t* ctx = js_this(env);
    var_t* osc = var_new_obj_no_proto(vm, NULL, NULL);
    if(osc == NULL) return NULL;
    var_add(osc, "@@nodetype", var_new_str(vm, "osc"));
    var_add(osc, "type", var_new_str(vm, "sine"));
    var_add(osc, "frequency", make_audio_param(vm, 440.0, -22050.0, 22050.0));
    var_add(osc, "detune", make_audio_param(vm, 0.0, -153600.0, 153600.0));
    var_add(osc, "onended", var_new_null(vm));
    var_add(osc, "numberOfInputs", var_new_int(vm, 0));
    var_add(osc, "numberOfOutputs", var_new_int(vm, 1));
    var_add(osc, "channelCount", var_new_int(vm, 2));
    var_add(osc, "channelCountMode", var_new_str(vm, "max"));
    var_add(osc, "channelInterpretation", var_new_str(vm, "speakers"));
    if(ctx != NULL) var_add(osc, "context", ctx);
    vm_reg_native_on(vm, osc, "connect(d, o, i)",  native_an_connect,    NULL);
    vm_reg_native_on(vm, osc, "disconnect(o)",     native_an_disconnect, NULL);
    vm_reg_native_on(vm, osc, "start(t)",          native_ws_noop,       NULL);
    vm_reg_native_on(vm, osc, "stop(t)",           native_ws_noop,       NULL);
    vm_reg_native_on(vm, osc, "setPeriodicWave(w)",native_ws_noop,       NULL);
    vm_reg_native_on(vm, osc, "addEventListener(t, f)",    native_ws_noop, NULL);
    vm_reg_native_on(vm, osc, "removeEventListener(t, f)", native_ws_noop, NULL);
    /* Track on context for render */
    if(ctx != NULL) var_add(ctx, "@@osc", osc);
    return osc;
}

/* --- GainNode --- */
static var_t* native_create_gain(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* ctx = js_this(env);
    var_t* g = var_new_obj_no_proto(vm, NULL, NULL);
    if(g == NULL) return NULL;
    var_add(g, "@@nodetype", var_new_str(vm, "gain"));
    var_add(g, "gain", make_audio_param(vm, 1.0, 0.0, 1.0));
    var_add(g, "numberOfInputs", var_new_int(vm, 1));
    var_add(g, "numberOfOutputs", var_new_int(vm, 1));
    if(ctx != NULL) var_add(g, "context", ctx);
    vm_reg_native_on(vm, g, "connect(d, o, i)",  native_an_connect,    NULL);
    vm_reg_native_on(vm, g, "disconnect(o)",     native_an_disconnect, NULL);
    vm_reg_native_on(vm, g, "addEventListener(t, f)",    native_ws_noop, NULL);
    vm_reg_native_on(vm, g, "removeEventListener(t, f)", native_ws_noop, NULL);
    return g;
}

/* --- DynamicsCompressorNode --- */
static var_t* native_create_compressor(vm_t* vm, var_t* env, void* data) {
    (void)data;
    audio_dbg(vm, "createDynamicsCompressor");
    var_t* ctx = js_this(env);
    var_t* c = var_new_obj_no_proto(vm, NULL, NULL);
    if(c == NULL) return NULL;
    var_add(c, "@@nodetype", var_new_str(vm, "comp"));
    var_add(c, "threshold", make_audio_param(vm, -24.0, -100.0, 0.0));
    var_add(c, "knee",      make_audio_param(vm, 30.0, 0.0, 40.0));
    var_add(c, "ratio",     make_audio_param(vm, 12.0, 1.0, 20.0));
    var_add(c, "attack",    make_audio_param(vm, 0.003, 0.0, 1.0));
    var_add(c, "release",   make_audio_param(vm, 0.250, 0.0, 1.0));
    var_add(c, "reduction", var_new_float64(vm, 0.0));
    var_add(c, "numberOfInputs", var_new_int(vm, 1));
    var_add(c, "numberOfOutputs", var_new_int(vm, 1));
    if(ctx != NULL) var_add(c, "context", ctx);
    vm_reg_native_on(vm, c, "connect(d, o, i)",  native_an_connect,    NULL);
    vm_reg_native_on(vm, c, "disconnect(o)",     native_an_disconnect, NULL);
    vm_reg_native_on(vm, c, "addEventListener(t, f)",    native_ws_noop, NULL);
    vm_reg_native_on(vm, c, "removeEventListener(t, f)", native_ws_noop, NULL);
    if(ctx != NULL) var_add(ctx, "@@comp", c);
    return c;
}

/* --- AnalyserNode (minimal: getFloatFrequencyData fills with -100 dB) --- */
static var_t* native_analyser_getFloat(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* arr = js_arg(env, 0);
    if(arr == NULL || (!arr->is_array && !var_is_typedarray(arr))) return NULL;
    uint32_t n = var_array_size(arr);
    for(uint32_t i = 0; i < n; ++i)
        var_typedarray_set_at(vm, arr, (int64_t)i, var_new_float64(vm, -100.0));
    return NULL;
}
static var_t* native_analyser_getByte(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* arr = js_arg(env, 0);
    if(arr == NULL || (!arr->is_array && !var_is_typedarray(arr))) return NULL;
    uint32_t n = var_array_size(arr);
    for(uint32_t i = 0; i < n; ++i)
        var_typedarray_set_at(vm, arr, (int64_t)i, var_new_int(vm, 0));
    return NULL;
}
static var_t* native_create_analyser(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* ctx = js_this(env);
    var_t* a = var_new_obj_no_proto(vm, NULL, NULL);
    if(a == NULL) return NULL;
    var_add(a, "@@nodetype", var_new_str(vm, "analyser"));
    var_add(a, "fftSize", var_new_int(vm, 2048));
    var_add(a, "frequencyBinCount", var_new_int(vm, 1024));
    var_add(a, "minDecibels", var_new_float64(vm, -100.0));
    var_add(a, "maxDecibels", var_new_float64(vm, -30.0));
    var_add(a, "smoothingTimeConstant", var_new_float64(vm, 0.8));
    var_add(a, "numberOfInputs", var_new_int(vm, 1));
    var_add(a, "numberOfOutputs", var_new_int(vm, 1));
    if(ctx != NULL) var_add(a, "context", ctx);
    vm_reg_native_on(vm, a, "getFloatFrequencyData(arr)", native_analyser_getFloat, NULL);
    vm_reg_native_on(vm, a, "getByteFrequencyData(arr)",  native_analyser_getByte,  NULL);
    vm_reg_native_on(vm, a, "getFloatTimeDomainData(arr)",native_analyser_getFloat, NULL);
    vm_reg_native_on(vm, a, "getByteTimeDomainData(arr)", native_analyser_getByte,  NULL);
    vm_reg_native_on(vm, a, "connect(d, o, i)",  native_an_connect,    NULL);
    vm_reg_native_on(vm, a, "disconnect(o)",     native_an_disconnect, NULL);
    return a;
}

/* --- BiquadFilterNode (minimal) --- */
static var_t* native_create_biquad(vm_t* vm, var_t* env, void* data) {
    (void)data;
    var_t* ctx = js_this(env);
    var_t* f = var_new_obj_no_proto(vm, NULL, NULL);
    if(f == NULL) return NULL;
    var_add(f, "@@nodetype", var_new_str(vm, "biquad"));
    var_add(f, "type", var_new_str(vm, "lowpass"));
    var_add(f, "frequency", make_audio_param(vm, 350.0, 0.0, 22050.0));
    var_add(f, "detune", make_audio_param(vm, 0.0, -153600.0, 153600.0));
    var_add(f, "Q", make_audio_param(vm, 1.0, -3.4028235e38, 3.4028235e38));
    var_add(f, "gain", make_audio_param(vm, 0.0, -40.0, 40.0));
    var_add(f, "numberOfInputs", var_new_int(vm, 1));
    var_add(f, "numberOfOutputs", var_new_int(vm, 1));
    if(ctx != NULL) var_add(f, "context", ctx);
    vm_reg_native_on(vm, f, "connect(d, o, i)",  native_an_connect,    NULL);
    vm_reg_native_on(vm, f, "disconnect(o)",     native_an_disconnect, NULL);
    vm_reg_native_on(vm, f, "getFrequencyResponse(f, m, p)", native_ws_noop, NULL);
    return f;
}

/* --- AudioBuffer --- */
static var_t* audio_new_instance(vm_t* vm, const char* class_name) {
    var_t* cls = var_find_own_member_var(vm->root, class_name);
    return var_new_obj(vm, cls != NULL ? var_get_prototype(cls) : NULL,
                       NULL, NULL);
}

static var_t* audio_empty_float32(vm_t* vm) {
    return native_TypedArray_from_bytes(vm, TA_FLOAT32, NULL, 0);
}

static var_t* audio_buffer_channel(var_t* buf, int channel) {
    if(buf == NULL || channel < 0) return NULL;
    var_t* channels = var_find_own_member_var(buf, "@@channels");
    if(channels == NULL || channel >= (int)var_array_size(channels)) return NULL;
    node_t* n = var_array_get(channels, channel);
    return n != NULL ? n->var : NULL;
}

static var_t* native_ab_getChannelData(vm_t* vm, var_t* env, void* data) {
    (void)data;
    audio_dbg(vm, "getChannelData");
    var_t* samples = audio_buffer_channel(js_this(env), js_arg_int(env, 0));
    if(samples != NULL) { var_ref(samples); return samples; }
    return audio_empty_float32(vm);
}
static var_t* native_ab_copyFrom(vm_t* vm, var_t* env, void* data) {
    (void)vm; (void)env; (void)data; return NULL;
}

static var_t* make_audio_buffer(vm_t* vm, int channels, int length, double sr,
                                const float* samples) {
    var_t* buf = audio_new_instance(vm, "AudioBuffer");
    if(buf == NULL) return NULL;
    vm->gc.gc_defer++;
    var_add(buf, "length", var_new_int(vm, length));
    var_add(buf, "duration", var_new_float64(vm, (double)length / sr));
    var_add(buf, "sampleRate", var_new_float64(vm, sr));
    var_add(buf, "numberOfChannels", var_new_int(vm, channels));
    var_t* channel_list = var_new_array(vm);
    var_add(buf, "@@channels", channel_list);
    for(int c = 0; c < channels; ++c) {
        const uint8_t* bytes = (c == 0 && samples != NULL)
                             ? (const uint8_t*)samples : NULL;
        var_t* arr = native_TypedArray_from_bytes(
            vm, TA_FLOAT32, bytes, (int64_t)length * (int64_t)sizeof(float));
        if(arr != NULL) var_array_add(channel_list, arr);
    }
    vm->gc.gc_defer--;
    return buf;
}

/* --- createBuffer(ch, len, sr) --- */
static var_t* native_create_buffer(vm_t* vm, var_t* env, void* data) {
    (void)data;
    int ch = js_arg_int(env, 0); if(ch < 1) ch = 1;
    int len = js_arg_int(env, 1); if(len < 1) len = 1;
    double sr = js_num(js_arg(env, 2)); if(sr < 1) sr = 44100.0;
    return make_audio_buffer(vm, ch, len, sr, NULL);
}

/* --- DSP render for startRendering --- */
static void audio_render(float* out, int length, double sr,
                         var_t* osc, var_t* comp) {
    /* Oscillator parameters */
    double freq = ap_read(osc, "frequency", 440.0);
    double detune = ap_read(osc, "detune", 0.0);
    freq *= pow(2.0, detune / 1200.0);
    const char* type = "sine";
    if(osc != NULL) {
        var_t* tv = var_find_own_member_var(osc, "type");
        if(tv != NULL && tv->type == V_STRING && tv->value != NULL)
            type = (const char*)tv->value;
    }
    /* Compressor parameters */
    double threshold = ap_read(comp, "threshold", -24.0);
    double knee      = ap_read(comp, "knee", 30.0);
    double ratio     = ap_read(comp, "ratio", 12.0);
    double attack    = ap_read(comp, "attack", 0.003);
    double release   = ap_read(comp, "release", 0.25);
    double attCoef   = (attack > 0) ? exp(-1.0 / (attack * sr)) : 0.0;
    double relCoef   = (release > 0) ? exp(-1.0 / (release * sr)) : 0.0;

    double phase = 0.0;
    double phaseInc = 2.0 * M_PI * freq / sr;
    double envelope = 0.0;

    for(int i = 0; i < length; ++i) {
        /* Generate oscillator sample */
        double sample = 0.0;
        if(strcmp(type, "sine") == 0) {
            sample = sin(phase);
        } else if(strcmp(type, "triangle") == 0) {
            double p = phase / (2.0 * M_PI);
            p = p - floor(p);
            sample = (p < 0.25) ? (4.0 * p)
                   : (p < 0.75) ? (2.0 - 4.0 * p)
                   : (4.0 * p - 4.0);
        } else if(strcmp(type, "square") == 0) {
            double p = phase / (2.0 * M_PI);
            p = p - floor(p);
            sample = (p < 0.5) ? 1.0 : -1.0;
        } else { /* sawtooth */
            double p = phase / (2.0 * M_PI);
            p = p - floor(p);
            sample = 2.0 * p - 1.0;
        }
        phase += phaseInc;
        if(phase > 2.0 * M_PI) phase -= 2.0 * M_PI;

        /* Dynamics compressor (simplified feed-forward) */
        double absIn = fabs(sample);
        double inputDb = (absIn > 1e-10) ? (20.0 * log10(absIn)) : -100.0;
        double gainDb = 0.0;
        if(knee > 0 && inputDb > threshold - knee / 2.0) {
            if(inputDb < threshold + knee / 2.0) {
                double x = inputDb - threshold + knee / 2.0;
                gainDb = (1.0 / ratio - 1.0) * x * x / (2.0 * knee);
            } else {
                gainDb = (inputDb - threshold) * (1.0 / ratio - 1.0);
            }
        } else if(inputDb > threshold) {
            gainDb = (inputDb - threshold) * (1.0 / ratio - 1.0);
        }
        double targetEnv = pow(10.0, gainDb / 20.0);
        /* Envelope follower */
        if(targetEnv > envelope)
            envelope = attCoef * envelope + (1.0 - attCoef) * targetEnv;
        else
            envelope = relCoef * envelope + (1.0 - relCoef) * targetEnv;

        out[i] = (float)(sample * envelope);
    }
}

/* --- startRendering() → Promise<AudioBuffer> --- */
static var_t* native_start_rendering(vm_t* vm, var_t* env, void* data) {
    (void)data;
    audio_dbg(vm, "startRendering");
    var_t* ctx = js_this(env);
    if(ctx == NULL) return promise_new_resolved(vm, var_new_null(vm));

    int length = 44100;
    var_t* lv = var_find_own_member_var(ctx, "@@length");
    if(lv != NULL) length = var_get_int(lv);
    double sr = 44100.0;
    var_t* srv = var_find_own_member_var(ctx, "sampleRate");
    if(srv != NULL) sr = (double)var_get_float64(srv);
    if(length < 1) length = 1;
    if(length > 44100 * 10) length = 44100 * 10; /* cap at 10s */

    var_t* osc  = var_find_own_member_var(ctx, "@@osc");
    var_t* comp = var_find_own_member_var(ctx, "@@comp");

    float* samples = (float*)calloc((size_t)length, sizeof(float));
    if(samples != NULL && osc != NULL) {
        audio_render(samples, length, sr, osc, comp);
        /* Mark state as running then suspended (spec: state becomes "suspended"
         * after render completes for OfflineAudioContext) */
    }
    var_add(ctx, "state", var_new_str(vm, "suspended"));

    var_t* buf = make_audio_buffer(vm, 1, length, sr, samples);
    free(samples);
    /* Spec (OfflineAudioContext): when rendering finishes the context fires a
     * `complete` event (the oncomplete handler) carrying renderedBuffer, IN
     * ADDITION to resolving the startRendering() promise. Fingerprint SDKs
     * (JD rac / baxia audio fingerprint) park their continuation on
     * oncomplete, so resolving the promise alone strands them and their init
     * promise never settles -> the signed first-screen request is never
     * issued and the page keeps its grey skeleton. Fire oncomplete with an
     * event object exposing renderedBuffer/target. */
    {
        var_t* fn = get_obj(ctx, "oncomplete");
        if(fn != NULL && fn->is_func) {
            var_t* ev = var_new_obj_no_proto(vm, NULL, NULL);
            var_add(ev, "type", var_new_str(vm, "complete"));
            var_add(ev, "renderedBuffer", buf ? buf : var_new_null(vm));
            var_add(ev, "target", ctx);
            var_t* args = var_new_array(vm);
            var_array_add(args, ev);
            var_t* r = call_m_func(vm, ctx, fn, args);
            if(r != NULL) var_unref(r);
            var_unref(args);
        }
    }
    return promise_new_resolved(vm, buf ? buf : var_new_null(vm));
}

/* --- AudioContext / OfflineAudioContext constructors --- */
static var_t* native_audio_ctx_ctor(vm_t* vm, var_t* env, void* data) {
    int offline = (data != NULL);
    audio_dbg(vm, offline ? "OfflineAudioContext" : "AudioContext");
    var_t* self = js_this(env);
    if(self == NULL) return NULL;
    /* Parse arguments: OfflineAudioContext(ch, len, sr) or
     * OfflineAudioContext({numberOfChannels, length, sampleRate}) or
     * AudioContext() / AudioContext({latencyHint, sampleRate}) */
    int channels = 2;
    int length = 44100;
    double sr = 44100.0;
    int argc = js_arg_count(env);
    if(argc >= 3) {
        channels = js_arg_int(env, 0); if(channels < 1) channels = 1;
        length   = js_arg_int(env, 1); if(length < 1) length = 1;
        sr       = js_num(js_arg(env, 2)); if(sr < 3000) sr = 44100.0;
    } else if(argc == 1) {
        var_t* opts = js_arg(env, 0);
        if(opts != NULL && opts->type == V_OBJECT) {
            var_t* v;
            v = var_find_own_member_var(opts, "numberOfChannels");
            if(v) channels = var_get_int(v);
            v = var_find_own_member_var(opts, "length");
            if(v) length = var_get_int(v);
            v = var_find_own_member_var(opts, "sampleRate");
            if(v) sr = (double)var_get_float64(v);
        }
    }
    if(channels < 1) channels = 1;
    if(channels > 32) channels = 32;
    if(length < 1) length = 1;

    var_add(self, "@@length", var_new_int(vm, length));
    var_add(self, "sampleRate", var_new_float64(vm, sr));
    var_add(self, "currentTime", var_new_float64(vm, 0.0));
    var_add(self, "state", var_new_str(vm, "suspended"));
    var_add(self, "baseLatency", var_new_float64(vm, 0.0));
    var_add(self, "outputLatency", var_new_float64(vm, 0.0));

    /* destination node */
    var_t* dest = var_new_obj_no_proto(vm, NULL, NULL);
    if(dest != NULL) {
        var_add(dest, "@@nodetype", var_new_str(vm, "dest"));
        var_add(dest, "maxChannelCount", var_new_int(vm, channels));
        var_add(dest, "channelCount", var_new_int(vm, channels));
        var_add(dest, "numberOfInputs", var_new_int(vm, 1));
        var_add(dest, "numberOfOutputs", var_new_int(vm, 0));
        var_add(dest, "context", self);
        vm_reg_native_on(vm, dest, "connect(d, o, i)",  native_an_connect,    NULL);
        vm_reg_native_on(vm, dest, "disconnect(o)",     native_an_disconnect, NULL);
    }
    var_add(self, "destination", dest);
    var_add(self, "listener", var_new_obj_no_proto(vm, NULL, NULL));

    if(offline) {
        var_add(self, "length", var_new_int(vm, length));
        var_add(self, "oncomplete", var_new_null(vm));
    }
    return NULL;
}

static void web_register_audio(vm_t* vm, var_t* window, var_t* bridge) {
    (void)bridge;

    /* BaseAudioContext owns the common factory surface.  Keeping these methods
     * only on constructed instances makes both `method in AudioContext.prototype`
     * and normal WebIDL brand/inheritance probes disagree with a browser. */
    var_t* base = vm_new_class(vm, "BaseAudioContext");
    if(base != NULL) {
        vm_reg_native(vm, base, "createOscillator()",           native_create_oscillator, NULL);
        vm_reg_native(vm, base, "createGain()",                 native_create_gain,       NULL);
        vm_reg_native(vm, base, "createDynamicsCompressor()",   native_create_compressor, NULL);
        vm_reg_native(vm, base, "createAnalyser()",             native_create_analyser,   NULL);
        vm_reg_native(vm, base, "createBiquadFilter()",         native_create_biquad,     NULL);
        vm_reg_native(vm, base, "createBuffer(c, l, sr)",       native_create_buffer,     NULL);
        vm_reg_native(vm, base, "createBufferSource()",         native_create_gain,       NULL);
        vm_reg_native(vm, base, "createChannelMerger(n)",       native_create_gain,       NULL);
        vm_reg_native(vm, base, "createChannelSplitter(n)",     native_create_gain,       NULL);
        vm_reg_native(vm, base, "createConvolver()",            native_create_gain,       NULL);
        vm_reg_native(vm, base, "createDelay(t)",               native_create_gain,       NULL);
        vm_reg_native(vm, base, "createPanner()",               native_create_gain,       NULL);
        vm_reg_native(vm, base, "createStereoPanner()",         native_create_gain,       NULL);
        vm_reg_native(vm, base, "createWaveShaper()",           native_create_gain,       NULL);
        vm_reg_native(vm, base, "createPeriodicWave(r, i)",     native_ws_noop,           NULL);
        vm_reg_native(vm, base, "createScriptProcessor(b, i, o)", native_create_gain,     NULL);
        vm_reg_native(vm, base, "decodeAudioData(b, s, e)",     native_ws_noop,           NULL);
        vm_reg_native(vm, base, "addEventListener(t, f)",       native_ws_noop,           NULL);
        vm_reg_native(vm, base, "removeEventListener(t, f)",    native_ws_noop,           NULL);
        vm_reg_var(vm, base, SYMKEY_TOSTRINGTAG,
                   var_new_str(vm, "BaseAudioContext"), true);
    }

    var_t* audio = vm_new_class(vm, "AudioContext");
    if(audio != NULL) {
        if(base != NULL)
            var_set_prototype(var_get_prototype(audio), var_get_prototype(base));
        vm_reg_native(vm, audio, "constructor(o)", native_audio_ctx_ctor, NULL);
        vm_reg_native(vm, audio, "close()",   native_ws_noop, NULL);
        vm_reg_native(vm, audio, "suspend()", native_ws_noop, NULL);
        vm_reg_native(vm, audio, "resume()",  native_ws_noop, NULL);
        vm_reg_var(vm, audio, SYMKEY_TOSTRINGTAG,
                   var_new_str(vm, "AudioContext"), true);
    }
    var_t* webkit_audio = vm_new_class(vm, "webkitAudioContext");
    if(webkit_audio != NULL) {
        if(audio != NULL)
            var_set_prototype(var_get_prototype(webkit_audio), var_get_prototype(audio));
        vm_reg_native(vm, webkit_audio, "constructor(o)", native_audio_ctx_ctor, NULL);
    }

    var_t* offline = vm_new_class(vm, "OfflineAudioContext");
    if(offline != NULL) {
        if(base != NULL)
            var_set_prototype(var_get_prototype(offline), var_get_prototype(base));
        vm_reg_native(vm, offline, "constructor(c, l, sr)",
                      native_audio_ctx_ctor, (void*)1);
        vm_reg_native(vm, offline, "startRendering()", native_start_rendering, NULL);
        vm_reg_native(vm, offline, "suspend()",        native_ws_noop,         NULL);
        vm_reg_native(vm, offline, "resume()",         native_ws_noop,         NULL);
        vm_reg_var(vm, offline, SYMKEY_TOSTRINGTAG,
                   var_new_str(vm, "OfflineAudioContext"), true);
    }
    var_t* webkit_offline = vm_new_class(vm, "webkitOfflineAudioContext");
    if(webkit_offline != NULL) {
        if(offline != NULL)
            var_set_prototype(var_get_prototype(webkit_offline), var_get_prototype(offline));
        vm_reg_native(vm, webkit_offline, "constructor(c, l, sr)",
                      native_audio_ctx_ctor, (void*)1);
        vm_reg_native(vm, webkit_offline, "startRendering()", native_start_rendering, NULL);
    }

    /* Supporting interface globals (existence probes) */
    static const char* kAudioIdl[] = {
        "AudioNode", "AudioParam", "AudioBuffer", "AudioBufferSourceNode",
        "OscillatorNode", "GainNode", "DynamicsCompressorNode",
        "AnalyserNode", "BiquadFilterNode", "AudioDestinationNode",
        "AudioListener", "PeriodicWave", "ChannelMergerNode",
        "ChannelSplitterNode", "ConvolverNode", "DelayNode",
        "PannerNode", "StereoPannerNode", "WaveShaperNode",
        "ScriptProcessorNode", "MediaElementAudioSourceNode",
        "MediaStreamAudioSourceNode", "AudioWorklet", "AudioWorkletNode"
    };
    for(size_t i = 0; i < sizeof(kAudioIdl) / sizeof(kAudioIdl[0]); ++i) {
        if(var_find_own_member_var(vm->root, kAudioIdl[i]) != NULL) continue;
        vm_new_class(vm, kAudioIdl[i]);
    }
    var_t* buffer = var_find_own_member_var(vm->root, "AudioBuffer");
    if(buffer != NULL) {
        vm_reg_native(vm, buffer, "getChannelData(c)",       native_ab_getChannelData, NULL);
        vm_reg_native(vm, buffer, "copyFromChannel(d, c, s)",native_ab_copyFrom,      NULL);
        vm_reg_native(vm, buffer, "copyToChannel(s, c, o)",  native_ab_copyFrom,      NULL);
        vm_reg_var(vm, buffer, SYMKEY_TOSTRINGTAG,
                   var_new_str(vm, "AudioBuffer"), true);
    }
    (void)window;
}

bool js_register_web_natives(vm_t* vm, const js_web_callbacks_t* cb) {
    if(vm == NULL || vm->root == NULL) return false;
    /* The DOM bridge owns the embedder context, the window/document globals
     * and the Location class; without it there is nothing to attach to. */
    if(js_dom_callbacks(vm) == NULL) return false;

    js_web_state* st = (js_web_state*)mario_malloc(sizeof(js_web_state));
    if(st == NULL) return false;
    memset(st, 0, sizeof(*st));
    st->vm = vm;
    if(cb != NULL) st->cb = *cb;
    /* performance.timeOrigin is derived from this reading, so now() starts at
     * 0 for the first script the page runs. */
    st->t0_ms   = js_dom_monotonic_ms();
    st->window   = var_find_own_member_var(vm->root, "window");
    st->document = var_find_own_member_var(vm->root, "document");

    var_t* window = st->window;
    if(window != NULL) st->location = get_obj(window, "location");

    var_t* bridge = var_new_obj_no_proto(vm, st, web_state_free);
    if(bridge == NULL) {
        mario_free(st);
        return false;
    }
    var_add(vm->root, WEB_BRIDGE_KEY, bridge);
    /* Anchor the borrowed singletons so a GC pass can never free something the
     * state struct still points at. */
    vm->gc.gc_defer++;
    if(window != NULL)      var_add(bridge, "@@window",   window);
    if(st->document != NULL) var_add(bridge, "@@document", st->document);
    vm->gc.gc_defer--;

    var_t* cls = NULL;

    /* ---- global functions ----
     * Registered on vm->root exactly like the DOM bridge's alert(); the
     * mirror step below makes them reachable as window.<name> too. */
    vm_reg_static(vm, NULL, "parseInt(v, r)",           native_parseInt,           bridge);
    vm_reg_static(vm, NULL, "parseFloat(v)",            native_parseFloat,         bridge);
    vm_reg_static(vm, NULL, "isNaN(v)",                 native_isNaN,              bridge);
    vm_reg_static(vm, NULL, "isFinite(v)",              native_isFinite,           bridge);
    vm_reg_static(vm, NULL, "encodeURIComponent(v)",    native_encodeURIComponent, bridge);
    vm_reg_static(vm, NULL, "decodeURIComponent(v)",    native_decodeURIComponent, bridge);
    vm_reg_static(vm, NULL, "encodeURI(v)",             native_encodeURI,          bridge);
    vm_reg_static(vm, NULL, "decodeURI(v)",             native_decodeURI,          bridge);
    vm_reg_static(vm, NULL, "escape(v)",                native_escape,             bridge);
    vm_reg_static(vm, NULL, "unescape(v)",              native_unescape,           bridge);
    vm_reg_static(vm, NULL, "atob(v)",                  native_atob,               bridge);
    vm_reg_static(vm, NULL, "btoa(v)",                  native_btoa,               bridge);
    if(getenv("MARIO_NOQMT") == NULL)
        vm_reg_static(vm, NULL, "queueMicrotask(f)",        native_queueMicrotask,     bridge);
    vm_reg_static(vm, NULL, "__ewebCompute(ms)",        native_ewebCompute,        bridge);
    vm_reg_static(vm, NULL, "__ewebSDF(w,h,rgba,tu,au,radius,mu,out)", native_ewebSDF, bridge);
    vm_reg_static(vm, NULL, "__ewebInflate(src)",       native_ewebInflate,        bridge);
    vm_reg_static(vm, NULL, "__ewebEq(a,b)",            native_ewebEq,             bridge);
    vm_reg_static(vm, NULL, "__ewebEqOff(a,ao,b,bo,n)", native_ewebEqOff,          bridge);
    vm_reg_static(vm, NULL, "__ewebDiffOff(a,ao,b,bo,n)", native_ewebDiffOff,      bridge);
    vm_reg_static(vm, NULL, "__ewebEqIdx(a,ao,b,bo,n,d)", native_ewebEqIdx,        bridge);
    vm_reg_static(vm, NULL, "__ewebLB(bucket,path,x,cap,join)", native_ewebLB,     bridge);
    vm_reg_static(vm, NULL, "__ewebFillNx(bucket,coords,holes)", native_ewebFillNx, bridge);
    vm_reg_static(vm, NULL, "__ewebHTX(ctx,res,coords,out)", native_ewebHTX, bridge);
    vm_reg_static(vm, NULL, "setImmediate(fn)",         native_setImmediate,       bridge);
    vm_reg_static(vm, NULL, "clearImmediate(id)",       native_clearImmediate,     bridge);
    vm_reg_static(vm, NULL, "getComputedStyle(e, p)",   native_getComputedStyle,   bridge);
    vm_reg_static(vm, NULL, "matchMedia(q)",            native_matchMedia,         bridge);
    vm_reg_static(vm, NULL, "fetch(i, init)",           native_fetch,              bridge);
    vm_reg_static(vm, NULL, "confirm(v)",               native_win_confirm,        bridge);
    vm_reg_static(vm, NULL, "prompt(v, d)",             native_win_prompt,         bridge);

    /* CSS namespace. CSS.supports() must be callable even when the queried
     * feature is unavailable; throwing here aborts framework initialization. */
    cls = vm_new_class(vm, "CSS");
    if(cls != NULL) {
        vm_reg_static(vm, cls, "supports(a, b)", native_css_supports, bridge);
        vm_reg_static(vm, cls, "escape(s)",      native_css_escape,   bridge);
    }

    /* ---- window methods ---- */
    vm_reg_static(vm, NULL, "scrollTo(a, b)",    native_win_scrollTo, bridge);
    vm_reg_static(vm, NULL, "scroll(a, b)",      native_win_scrollTo, bridge);
    vm_reg_static(vm, NULL, "scrollBy(a, b)",    native_win_scrollBy, bridge);
    vm_reg_static(vm, NULL, "open(u, n, f)",     native_win_open,     bridge);
    /* A browser refuses every one of these for a window the script did not
     * open, so accepting them silently is the spec-correct behaviour. */
    vm_reg_static(vm, NULL, "moveTo(a, b)",      native_win_noop, bridge);
    vm_reg_static(vm, NULL, "moveBy(a, b)",      native_win_noop, bridge);
    vm_reg_static(vm, NULL, "resizeTo(a, b)",    native_win_noop, bridge);
    vm_reg_static(vm, NULL, "resizeBy(a, b)",    native_win_noop, bridge);
    vm_reg_static(vm, NULL, "close()",           native_win_noop, bridge);
    vm_reg_static(vm, NULL, "stop()",            native_win_noop, bridge);
    vm_reg_static(vm, NULL, "focus()",           native_win_noop, bridge);
    vm_reg_static(vm, NULL, "blur()",            native_win_noop, bridge);
    vm_reg_static(vm, NULL, "print()",           native_win_noop, bridge);
    vm_reg_static(vm, NULL, "postMessage(m)",    native_win_noop, bridge);

    /* ---- window value properties ---- */
    {
        static const char* kWinProps[] = {
            "innerWidth", "innerHeight", "outerWidth", "outerHeight",
            "screenX", "screenY", "scrollX", "scrollY",
            "pageXOffset", "pageYOffset", "devicePixelRatio", "length"
        };
        for(int i = 0; i < (int)(sizeof(kWinProps) / sizeof(kWinProps[0])); ++i)
            js_acc_on(vm, vm->root, kWinProps[i], win_metric_get, NULL,
                      (void*)(intptr_t)i);
    }

    /* ---- console extras ----
     * The engine's Console only has write()/log(); everything else goes on the
     * same prototype so the global `console` instance picks it up. */
    cls = var_find_own_member_var(vm->root, CLS_CONSOLE);
    if(getenv("EWEB_SCRIPTDBG") != NULL)
        fprintf(stderr, "[consoletrace] Console cls on root=%p\n", (void*)cls);
    if(cls != NULL) {
        /* The core Console class only carries write()/log() as STATIC methods
         * (native_Console.c); an instance lookup (`console.log(...)`) does not
         * reach them, so page probes calling the standard `console.log` raised
         * TypeError and every diagnostic print was silently swallowed. Register
         * log as an instance method like the other extras below. */
        vm_reg_native(vm, cls, "log(v)",           native_console_log,        bridge);
        vm_reg_native(vm, cls, "warn(v)",           native_console_warn,       bridge);
        vm_reg_native(vm, cls, "error(v)",          native_console_error,      bridge);
        vm_reg_native(vm, cls, "info(v)",           native_console_info,       bridge);
        vm_reg_native(vm, cls, "debug(v)",          native_console_debug,      bridge);
        vm_reg_native(vm, cls, "trace(v)",          native_console_trace,      bridge);
        vm_reg_native(vm, cls, "dir(v)",            native_console_dir,        bridge);
        vm_reg_native(vm, cls, "assert(c, v)",      native_console_assert,     bridge);
        vm_reg_native(vm, cls, "clear()",           native_console_clear,      bridge);
        vm_reg_native(vm, cls, "group(v)",          native_console_noop,       bridge);
        vm_reg_native(vm, cls, "groupCollapsed(v)", native_console_noop,       bridge);
        vm_reg_native(vm, cls, "groupEnd()",        native_console_noop,       bridge);
        vm_reg_native(vm, cls, "count(l)",          native_console_count,      bridge);
        vm_reg_native(vm, cls, "countReset(l)",     native_console_countReset, bridge);
        vm_reg_native(vm, cls, "time(l)",           native_console_time,       bridge);
        vm_reg_native(vm, cls, "timeLog(l)",        native_console_timeLog,    bridge);
        vm_reg_native(vm, cls, "timeEnd(l)",        native_console_timeEnd,    bridge);
        /* The label tables live on the bridge var, which is rooted, so they
         * survive GC without a C-side allocation. */
        st->console_counters = var_new_obj_no_proto(vm, NULL, NULL);
        st->console_timers   = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(bridge, "@@counters", st->console_counters);
        var_add(bridge, "@@timers",   st->console_timers);
    }

    /* ---- Web Storage ---- */
    cls = vm_new_class(vm, CLS_STORAGE);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "getItem(k)",     native_storage_getItem,     bridge);
        vm_reg_native(vm, cls, "setItem(k, v)",  native_storage_setItem,     bridge);
        vm_reg_native(vm, cls, "removeItem(k)",  native_storage_removeItem,  bridge);
        vm_reg_native(vm, cls, "clear()",        native_storage_clear,       bridge);
        vm_reg_native(vm, cls, "key(i)",         native_storage_key,         bridge);
        js_acc_cls(vm, cls, "length", native_storage_get_length, NULL, bridge);
    }
    st->storage_local   = storage_new(vm);
    st->storage_session = storage_new(vm);
    vm->gc.gc_defer++;
    if(st->storage_local   != NULL) var_add(bridge, "@@local",   st->storage_local);
    if(st->storage_session != NULL) var_add(bridge, "@@session", st->storage_session);
    vm->gc.gc_defer--;
    web_publish(vm, window, "localStorage",   st->storage_local);
    web_publish(vm, window, "sessionStorage", st->storage_session);
    /* Restore whatever the embedder persisted for this origin. */
    if(st->cb.storage_load != NULL) {
        char* blob = st->cb.storage_load(web_ctx(vm), false);
        if(blob != NULL) { js_web_storage_restore(vm, false, blob); mario_free(blob); }
        blob = st->cb.storage_load(web_ctx(vm), true);
        if(blob != NULL) { js_web_storage_restore(vm, true, blob); mario_free(blob); }
    }

    /* ---- location ----
     * js_dom.c created the class with a read-only href; the rest of the
     * surface (and href's setter) is filled in here. */
    cls = var_find_own_member_var(vm->root, CLS_LOCATION);
    if(cls != NULL) {
        static const char* kLocProps[] = {
            "href", "protocol", "host", "hostname", "port",
            "pathname", "search", "hash", "origin"
        };
        for(int i = 0; i < 9; ++i) {
            /* href/search/hash/pathname are writable (they navigate); the rest
             * are read-only, as in a browser. */
            native_func_t setter = NULL;
            if(i == 0) setter = loc_set_href;
            else if(i >= 5 && i <= 7) setter = loc_set_part;
            js_acc_cls(vm, cls, kLocProps[i], loc_get, setter, (void*)(intptr_t)i);
        }
        vm_reg_native(vm, cls, "assign(u)",   native_loc_assign,   bridge);
        vm_reg_native(vm, cls, "replace(u)",  native_loc_assign,   bridge);
        vm_reg_native(vm, cls, "reload()",    native_loc_reload,   bridge);
        vm_reg_native(vm, cls, "toString()",  native_loc_toString, bridge);
    }
    /* js_dom.c only linked location off `window`; a bare `location.href` in a
     * page script needs it on the global scope too. */
    web_tag_brand(vm, st->location, "Location");
    web_publish(vm, window, "location", st->location);

    /* ---- history ---- */
    cls = vm_new_class(vm, CLS_HISTORY);
    if(cls != NULL) {
        js_acc_cls(vm, cls, "length", native_history_get_length, NULL, bridge);
        js_acc_cls(vm, cls, "state",  native_history_get_state,  NULL, bridge);
        vm_reg_native(vm, cls, "back()",                    native_history_back,       bridge);
        vm_reg_native(vm, cls, "forward()",                 native_history_forward,    bridge);
        vm_reg_native(vm, cls, "go(n)",                     native_history_go,         bridge);
        vm_reg_native(vm, cls, "pushState(s, t, u)",        native_history_pushState,  bridge);
        vm_reg_native(vm, cls, "replaceState(s, t, u)",     native_history_pushState,  bridge);
    }
    var_t* history = new_obj(vm, CLS_HISTORY, 0);
    web_tag_brand(vm, history, "History");
    web_publish(vm, window, "history", history);
    if(history != NULL) var_add(bridge, "@@history", history);

    /* ---- navigator ---- */
    cls = vm_new_class(vm, CLS_NAVIGATOR);
    if(cls != NULL) {
        static const char* kNavProps[] = {
            "userAgent", "appVersion", "platform", "language", "vendor",
            "product", "appCodeName", "appName", "productSub", "doNotTrack"
        };
        for(int i = 0; i < (int)(sizeof(kNavProps) / sizeof(kNavProps[0])); ++i)
            js_acc_cls(vm, cls, kNavProps[i], nav_get, NULL, (void*)(intptr_t)i);
        js_acc_cls(vm, cls, "hardwareConcurrency", metric_get, NULL, (void*)(intptr_t)0);
        js_acc_cls(vm, cls, "maxTouchPoints",      metric_get, NULL, (void*)(intptr_t)1);
        js_acc_cls(vm, cls, "deviceMemory",        metric_get, NULL, (void*)(intptr_t)2);
        js_acc_cls(vm, cls, "languages",  nav_get_languages, NULL, bridge);
        js_acc_cls(vm, cls, "plugins",    nav_get_plugins,   NULL, bridge);
        js_acc_cls(vm, cls, "mimeTypes",  nav_get_mimeTypes, NULL, bridge);
        js_acc_cls(vm, cls, "connection", nav_get_connection, NULL, bridge);
        js_acc_cls(vm, cls, "userAgentData", nav_get_userAgentData, NULL, bridge);
        js_acc_cls(vm, cls, "onLine",        nav_get_bool, NULL, (void*)(intptr_t)0);
        js_acc_cls(vm, cls, "cookieEnabled", nav_get_bool, NULL, (void*)(intptr_t)1);
        /* Not const: pages do assign to these during feature detection and a
         * browser silently ignores the write rather than throwing. */
        vm_reg_var(vm, cls, "webdriver",       var_new_bool(vm, false), false);
        vm_reg_var(vm, cls, "pdfViewerEnabled", var_new_bool(vm, true), false);
        vm_reg_native(vm, cls, "javaEnabled()",      nav_javaEnabled, bridge);
        vm_reg_native(vm, cls, "sendBeacon(u, d)",   nav_sendBeacon,  bridge);
        vm_reg_native(vm, cls, "vibrate(n)",         nav_vibrate,     bridge);
    }
    var_t* navigator = new_obj(vm, CLS_NAVIGATOR, 0);
    web_tag_brand(vm, navigator, "Navigator");
    web_publish(vm, window, "navigator", navigator);
    if(navigator != NULL) var_add(bridge, "@@navigator", navigator);
    /* window.chrome: publish the Chromium marker object (bot-detection parity). */
    {
        var_t* chrome = chrome_new(vm);
        if(chrome != NULL) {
            web_publish(vm, window, "chrome", chrome);
            var_add(bridge, "@@chrome", chrome);
        }
    }
    /* navigator.credentials (CredentialsContainer): FedCM / Password Credential
     * Management API surface used by capability probes. get() resolves(null) and
     * the mutators resolve(undefined) - no credential store in this engine.
     * Enabled by default for browser parity. */
    {
        var_t* ccls = vm_new_class(vm, "CredentialsContainer");
        if(ccls != NULL) {
            vm_reg_native(vm, ccls, "get(o)",                nav_cred_get,    bridge);
            vm_reg_native(vm, ccls, "store(c)",              nav_cred_settle, bridge);
            vm_reg_native(vm, ccls, "create(o)",             nav_cred_settle, bridge);
            vm_reg_native(vm, ccls, "preventSilentAccess()", nav_cred_settle, bridge);
        }
        if(navigator != NULL) {
            var_t* cred = new_obj(vm, "CredentialsContainer", 0);
            if(cred != NULL) var_add(navigator, "credentials", cred);
        }
    }

    /* ---- screen ---- */
    cls = vm_new_class(vm, CLS_SCREEN);
    if(cls != NULL) {
        js_acc_cls(vm, cls, "width",       metric_get, NULL, (void*)(intptr_t)3);
        js_acc_cls(vm, cls, "height",      metric_get, NULL, (void*)(intptr_t)4);
        js_acc_cls(vm, cls, "availWidth",  metric_get, NULL, (void*)(intptr_t)5);
        js_acc_cls(vm, cls, "availHeight", metric_get, NULL, (void*)(intptr_t)6);
        js_acc_cls(vm, cls, "colorDepth",  metric_get, NULL, (void*)(intptr_t)7);
        js_acc_cls(vm, cls, "pixelDepth",  metric_get, NULL, (void*)(intptr_t)8);
        js_acc_cls(vm, cls, "orientation", screen_get_orientation, NULL, bridge);
    }
    var_t* screen = new_obj(vm, CLS_SCREEN, 0);
    web_publish(vm, window, "screen", screen);
    if(screen != NULL) var_add(bridge, "@@screen", screen);

    /* ---- performance ---- */
    cls = vm_new_class(vm, CLS_PERF);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "now()",           perf_now,            bridge);
        js_acc_cls(vm, cls, "timeOrigin", perf_timeOrigin_get, NULL, bridge);
        /* No performance timeline is kept; the methods exist so that
         * instrumentation code does not throw. */
        vm_reg_native(vm, cls, "mark(n)",           perf_noop, bridge);
        vm_reg_native(vm, cls, "measure(n, a, b)",  perf_noop, bridge);
        vm_reg_native(vm, cls, "clearMarks(n)",     perf_noop, bridge);
        vm_reg_native(vm, cls, "clearMeasures(n)",  perf_noop, bridge);
        vm_reg_native(vm, cls, "getEntries()",          perf_entries_empty, bridge);
        vm_reg_native(vm, cls, "getEntriesByType(t)",   perf_entries_empty, bridge);
        vm_reg_native(vm, cls, "getEntriesByName(n, t)", perf_entries_empty, bridge);
    }
    var_t* performance = new_obj(vm, CLS_PERF, 0);
    if(performance != NULL) {
        vm->gc.gc_defer++;
        var_t* nav = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(nav, "type",          var_new_int(vm, 0));   /* 0 = navigate */
        var_add(nav, "redirectCount", var_new_int(vm, 0));
        var_add(performance, "navigation", nav);
        var_t* mem = var_new_obj_no_proto(vm, NULL, NULL);
        var_add(mem, "jsHeapSizeLimit", var_new_int(vm, 0));
        var_add(mem, "totalJSHeapSize", var_new_int(vm, 0));
        var_add(mem, "usedJSHeapSize",  var_new_int(vm, 0));
        var_add(performance, "memory", mem);
        /* performance.timing (legacy PerformanceTiming, still present in every
         * real browser incl. Chrome): epoch-ms milestones. Fingerprint/anti-bot
         * scripts (baxia et_f) read navigationStart/responseEnd/etc.; with the
         * object absent entirely (`performance.timing === undefined`) their
         * timing-fingerprint step bails and the ET/bx-ua token collapses to a
         * 1-char stub. Mirror the timeOrigin derivation so the values line up
         * with Date.now()/now(). unload/redirect are 0 (no unload/redirect). */
        {
            int64_t mono = js_dom_monotonic_ms();
            int64_t t0   = (st != NULL) ? st->t0_ms : mono;
            int64_t navs = js_dom_wall_ms() - (mono - t0);   /* navigationStart */
            var_t* tm = var_new_obj_no_proto(vm, NULL, NULL);
            var_add(tm, "navigationStart",           var_new_int64(vm, navs));
            var_add(tm, "unloadEventStart",          var_new_int64(vm, 0));
            var_add(tm, "unloadEventEnd",            var_new_int64(vm, 0));
            var_add(tm, "redirectStart",             var_new_int64(vm, 0));
            var_add(tm, "redirectEnd",               var_new_int64(vm, 0));
            var_add(tm, "fetchStart",                var_new_int64(vm, navs + 1));
            var_add(tm, "domainLookupStart",         var_new_int64(vm, navs + 2));
            var_add(tm, "domainLookupEnd",           var_new_int64(vm, navs + 6));
            var_add(tm, "connectStart",              var_new_int64(vm, navs + 6));
            var_add(tm, "connectEnd",                var_new_int64(vm, navs + 40));
            var_add(tm, "secureConnectionStart",     var_new_int64(vm, navs + 12));
            var_add(tm, "requestStart",              var_new_int64(vm, navs + 41));
            var_add(tm, "responseStart",             var_new_int64(vm, navs + 120));
            var_add(tm, "responseEnd",               var_new_int64(vm, navs + 260));
            var_add(tm, "domLoading",                var_new_int64(vm, navs + 262));
            var_add(tm, "domInteractive",            var_new_int64(vm, navs + 700));
            var_add(tm, "domContentLoadedEventStart",var_new_int64(vm, navs + 720));
            var_add(tm, "domContentLoadedEventEnd",  var_new_int64(vm, navs + 725));
            var_add(tm, "domComplete",               var_new_int64(vm, navs + 1500));
            var_add(tm, "loadEventStart",            var_new_int64(vm, navs + 1502));
            var_add(tm, "loadEventEnd",              var_new_int64(vm, navs + 1510));
            var_add(performance, "timing", tm);
        }
        vm->gc.gc_defer--;
        var_add(bridge, "@@performance", performance);
    }
    web_publish(vm, window, "performance", performance);

    /* ---- PerformanceObserver: see perfobs_supported_types() for why the
     * global must exist even though no observation is ever performed. ---- */
    cls = vm_new_class(vm, "PerformanceObserver");
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(cb)", native_perfobs_ctor, bridge);
        vm_reg_native(vm, cls, "observe(o)",      native_perfobs_noop, bridge);
        vm_reg_native(vm, cls, "disconnect()",    native_perfobs_noop, bridge);
        vm_reg_native(vm, cls, "takeRecords()",   native_perfobs_takeRecords, bridge);
        vm_reg_static(vm, cls, "getSupportedEntryTypes()", native_perfobs_supported, bridge);
        vm->gc.gc_defer++;
        var_add(cls, "supportedEntryTypes", perfobs_supported_types(vm));
        vm->gc.gc_defer--;
    }

    /* ---- document extras ---- */
    cls = var_find_own_member_var(vm->root, CLS_DOCUMENT);
    if(cls != NULL) {
        js_acc_cls(vm, cls, "cookie", native_doc_get_cookie, native_doc_set_cookie, bridge);
        js_acc_cls(vm, cls, "hidden",          doc_info_get, NULL, (void*)(intptr_t)0);
        js_acc_cls(vm, cls, "visibilityState", doc_info_get, NULL, (void*)(intptr_t)1);
        js_acc_cls(vm, cls, "compatMode",      doc_info_get, NULL, (void*)(intptr_t)2);
        js_acc_cls(vm, cls, "contentType",     doc_info_get, NULL, (void*)(intptr_t)3);
        js_acc_cls(vm, cls, "lastModified",    doc_info_get, NULL, (void*)(intptr_t)4);
        js_acc_cls(vm, cls, "activeElement", native_doc_get_activeElement, NULL, bridge);
        vm_reg_native(vm, cls, "hasFocus()", native_doc_hasFocus, bridge);
        /* Live-ish collections. index: 0 form, 1 img, 2 script, 3 a[href],
         * 4 a[name], 5 object. */
        js_acc_cls(vm, cls, "forms",   doc_collection_get, NULL, (void*)(intptr_t)0);
        js_acc_cls(vm, cls, "images",  doc_collection_get, NULL, (void*)(intptr_t)1);
        js_acc_cls(vm, cls, "scripts", doc_collection_get, NULL, (void*)(intptr_t)2);
        js_acc_cls(vm, cls, "links",   doc_collection_get, NULL, (void*)(intptr_t)3);
        js_acc_cls(vm, cls, "anchors", doc_collection_get, NULL, (void*)(intptr_t)4);
        js_acc_cls(vm, cls, "embeds",  doc_collection_get, NULL, (void*)(intptr_t)5);
        js_acc_cls(vm, cls, "plugins", doc_collection_get, NULL, (void*)(intptr_t)5);
    }

    /* ---- XMLHttpRequest ---- */
    cls = vm_new_class(vm, CLS_XHR);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor()",             native_xhr_ctor,                  bridge);
        js_acc_cls(vm, cls, "readyState", native_xhr_get_readyState, NULL, bridge);
        vm_reg_native(vm, cls, "open(m, u, a)",             native_xhr_open,                  bridge);
        vm_reg_native(vm, cls, "send(b)",                   native_xhr_send,                  bridge);
        vm_reg_native(vm, cls, "abort()",                   native_xhr_abort,                 bridge);
        vm_reg_native(vm, cls, "setRequestHeader(k, v)",    native_xhr_setRequestHeader,      bridge);
        vm_reg_native(vm, cls, "getResponseHeader(k)",      native_xhr_getResponseHeader,     bridge);
        vm_reg_native(vm, cls, "getAllResponseHeaders()",   native_xhr_getAllResponseHeaders, bridge);
        vm_reg_native(vm, cls, "overrideMimeType(m)",       native_xhr_overrideMimeType,      bridge);
        /* Full standard WebIDL attribute surface (see the xhr_attr_t block):
         * prototype accessors so Object.getOwnPropertyNames reports the ~32-name
         * shape a real browser presents, which anti-bot XHR hooks require before
         * they will wrap the request and read response headers like x-rp-sdtoken. */
        js_acc_cls(vm, cls, "status",             native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_status);
        js_acc_cls(vm, cls, "statusText",         native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_statusText);
        js_acc_cls(vm, cls, "response",           native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_response);
        js_acc_cls(vm, cls, "responseText",       native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_responseText);
        js_acc_cls(vm, cls, "responseURL",        native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_responseURL);
        js_acc_cls(vm, cls, "responseType",       native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_responseType);
        js_acc_cls(vm, cls, "responseXML",        native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_responseXML);
        js_acc_cls(vm, cls, "timeout",            native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_timeout);
        js_acc_cls(vm, cls, "withCredentials",    native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_withCredentials);
        js_acc_cls(vm, cls, "upload",             native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_upload);
        js_acc_cls(vm, cls, "onreadystatechange", native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_onreadystatechange);
        js_acc_cls(vm, cls, "onloadstart",        native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_onloadstart);
        js_acc_cls(vm, cls, "onprogress",         native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_onprogress);
        js_acc_cls(vm, cls, "onabort",            native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_onabort);
        js_acc_cls(vm, cls, "onerror",            native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_onerror);
        js_acc_cls(vm, cls, "onload",             native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_onload);
        js_acc_cls(vm, cls, "ontimeout",          native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_ontimeout);
        js_acc_cls(vm, cls, "onloadend",          native_xhr_attr_get, native_xhr_attr_set, (void*)&kXA_onloadend);
        /* EventTarget methods (XMLHttpRequest is an EventTarget). */
        vm_reg_native(vm, cls, "addEventListener(t, f)",    native_xhr_addEventListener,    bridge);
        vm_reg_native(vm, cls, "removeEventListener(t, f)", native_xhr_removeEventListener, bridge);
        vm_reg_native(vm, cls, "dispatchEvent(e)",          native_xhr_dispatchEvent,       bridge);
        vm_reg_var(vm, cls, "UNSENT",           var_new_int(vm, 0), true);
        vm_reg_var(vm, cls, "OPENED",           var_new_int(vm, 1), true);
        vm_reg_var(vm, cls, "HEADERS_RECEIVED", var_new_int(vm, 2), true);
        vm_reg_var(vm, cls, "LOADING",          var_new_int(vm, 3), true);
        vm_reg_var(vm, cls, "DONE",             var_new_int(vm, 4), true);
    }

    /* ---- Response / Headers (fetch) ---- */
    /* ---- MessageChannel / MessagePort: React's scheduler and the mtop
     * bundle's promise polyfill flush microtasks through a port pair. ---- */
    cls = vm_new_class(vm, CLS_MSGPORT);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "postMessage(m)",            native_mc_postMessage,      bridge);
        vm_reg_native(vm, cls, "start()",                   native_mc_noop,             bridge);
        vm_reg_native(vm, cls, "close()",                   native_mc_close,            bridge);
        vm_reg_native(vm, cls, "addEventListener(t, f)",    native_mc_addEventListener, bridge);
        vm_reg_native(vm, cls, "removeEventListener(t, f)", native_mc_noop,             bridge);
    }
    cls = vm_new_class(vm, CLS_MSGCHAN);
    if(cls != NULL)
        vm_reg_native(vm, cls, "constructor()", native_mc_ctor, bridge);

    /* ---- BroadcastChannel: real messaging surface (see the bc_* block).
     * Registered before the inert WebIDL placeholder loop below so the
     * placeholder skip sees a live binding and leaves this class alone. ---- */
    cls = vm_new_class(vm, "BroadcastChannel");
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(n)",             native_bc_ctor,    bridge);
        vm_reg_native(vm, cls, "postMessage(m)",             native_bc_postMessage, bridge);
        vm_reg_native(vm, cls, "close()",                    native_bc_close,   bridge);
        vm_reg_native(vm, cls, "addEventListener(t, f)",     native_xhr_addEventListener,    bridge);
        vm_reg_native(vm, cls, "removeEventListener(t, f)",  native_xhr_removeEventListener, bridge);
        vm_reg_native(vm, cls, "dispatchEvent(e)",           native_xhr_dispatchEvent,       bridge);
    }

    /* ---- DOMException: core-js's polyfill feature-tests the global; a missing
     * DOMException makes its probe IIFE return undefined and every `new O()`
     * throw, aborting the taobao 603.js module (React never mounts). ---- */
    cls = vm_new_class(vm, CLS_DOMEXCEPTION);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(m, n)", native_domex_ctor,     bridge);
        vm_reg_native(vm, cls, "toString()",        native_domex_toString, bridge);
        /* Legacy code constants, readable as both DOMException.X and instance.X
         * (vm_reg_var installs them on the class's instance prototype). */
        static const struct { const char* n; int c; } kConst[] = {
            {"INDEX_SIZE_ERR",1},{"DOMSTRING_SIZE_ERR",2},{"HIERARCHY_REQUEST_ERR",3},
            {"WRONG_DOCUMENT_ERR",4},{"INVALID_CHARACTER_ERR",5},{"NO_DATA_ALLOWED_ERR",6},
            {"NO_MODIFICATION_ALLOWED_ERR",7},{"NOT_FOUND_ERR",8},{"NOT_SUPPORTED_ERR",9},
            {"INUSE_ATTRIBUTE_ERR",10},{"INVALID_STATE_ERR",11},{"SYNTAX_ERR",12},
            {"INVALID_MODIFICATION_ERR",13},{"NAMESPACE_ERR",14},{"INVALID_ACCESS_ERR",15},
            {"VALIDATION_ERR",16},{"TYPE_MISMATCH_ERR",17},{"SECURITY_ERR",18},
            {"NETWORK_ERR",19},{"ABORT_ERR",20},{"URL_MISMATCH_ERR",21},
            {"QUOTA_EXCEEDED_ERR",22},{"TIMEOUT_ERR",23},{"INVALID_NODE_TYPE_ERR",24},
            {"DATA_CLONE_ERR",25}
        };
        for(size_t i = 0; i < sizeof(kConst)/sizeof(kConst[0]); ++i)
            vm_reg_var(vm, cls, kConst[i].n, var_new_int(vm, kConst[i].c), true);
        /* `new DOMException() instanceof Error` must hold (core-js's D test):
         * chain the instance prototype under Error.prototype. var_set_father is
         * mario-static, so replicate it with the public prototype accessors. */
        var_t* err = vm->builtin_vars.var_Error;
        if(err != NULL) {
            var_t* dp = var_get_prototype(cls);
            var_t* ep = var_get_prototype(err);
            if(dp != NULL && ep != NULL && dp != ep)
                var_set_prototype(dp, ep);
        }
    }

    cls = vm_new_class(vm, CLS_RESPONSE);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "text()", native_resp_text, bridge);
        vm_reg_native(vm, cls, "json()", native_resp_json, bridge);
        vm_reg_native(vm, cls, "arrayBuffer()", native_resp_arrayBuffer, bridge);
        vm_reg_native(vm, cls, "blob()", native_resp_blob, bridge);
        vm_reg_native(vm, cls, "clone()", native_resp_clone, bridge);
        js_acc_cls(vm, cls, "headers", native_resp_get_headers, NULL, bridge);
        js_acc_cls(vm, cls, "bodyUsed", native_resp_bodyused, NULL, bridge);
    }
    cls = vm_new_class(vm, CLS_HEADERS);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "get(k)", native_headers_get, bridge);
        vm_reg_native(vm, cls, "has(k)", native_headers_has, bridge);
    }

    /* ---- Request / Blob / FormData (fetch request-construction side) ---- */
    cls = vm_new_class(vm, CLS_REQUEST);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(i, init)", native_request_ctor,  bridge);
        vm_reg_native(vm, cls, "clone()",              native_request_clone, bridge);
        vm_reg_native(vm, cls, "text()",               native_request_text,  bridge);
        vm_reg_native(vm, cls, "json()",               native_request_json,  bridge);
    }
    cls = vm_new_class(vm, CLS_BLOB);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(p, o)", native_blob_ctor,  bridge);
        vm_reg_native(vm, cls, "text()",            native_blob_text,  bridge);
        vm_reg_native(vm, cls, "slice(a, b)",       native_blob_slice, bridge);
    }
    /* ImageBitmap + createImageBitmap: registered before the kWebIdl loop so
     * the placeholder sweep keeps the real class. */
    cls = vm_new_class(vm, CLS_IMAGEBITMAP);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "close()", native_ib_close, bridge);
        /* Tag the instance prototype so the GL texImage2D / 2D drawImage source
         * resolvers recognise ImageBitmap (obj_class_name and
         * js_web_imagebitmap_surface both read __class_name off the prototype).
         * vm_new_class does not set it and tag_class is canvas-local; without
         * the tag every baidu text-atlas texSubImage2D(ImageBitmap) resolved to
         * class '' and the 4096 PNG8 glyph atlas stayed allocated-but-empty, so
         * no place/road labels ever rendered. */
        var_t* ibp = var_get_prototype(cls);
        if(ibp != NULL) var_add(ibp, "__class_name", var_new_str(vm, CLS_IMAGEBITMAP));
    }
    vm_reg_static(vm, NULL, "createImageBitmap(source, options)",
                  native_createImageBitmap, bridge);
    cls = vm_new_class(vm, CLS_FORMDATA);
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(f)",   native_fd_ctor,    bridge);
        vm_reg_native(vm, cls, "append(n, v)",     native_fd_append,  bridge);
        vm_reg_native(vm, cls, "set(n, v)",        native_fd_set,     bridge);
        vm_reg_native(vm, cls, "get(n)",           native_fd_get,     bridge);
        vm_reg_native(vm, cls, "getAll(n)",        native_fd_getall,  bridge);
        vm_reg_native(vm, cls, "has(n)",           native_fd_has,     bridge);
        vm_reg_native(vm, cls, "delete(n)",        native_fd_delete,  bridge);
        vm_reg_native(vm, cls, "forEach(cb, t)",   native_fd_foreach, bridge);
    }

    /* ---- URL / URLSearchParams ---- */
    web_register_url(vm, bridge);

    /* ---- crypto ---- */
    var_t* crypto = var_new_obj_no_proto(vm, NULL, NULL);
    if(crypto != NULL) {
        vm_reg_native_on(vm, crypto, "getRandomValues(a)", native_crypto_getRandomValues, bridge);
        vm_reg_native_on(vm, crypto, "randomUUID()",       native_crypto_randomUUID,      bridge);
        /* SubtleCrypto: digest() only (see the SHA block above). The object has
         * to exist for `window.crypto.subtle` feature tests; a page that calls
         * an unimplemented operation gets a rejected promise, not a TypeError. */
        var_t* subtle = var_new_obj_no_proto(vm, NULL, NULL);
        if(subtle != NULL) {
            vm_reg_native_on(vm, subtle, "digest(a, d)",         native_crypto_subtle_digest,      bridge);
            vm_reg_native_on(vm, subtle, "encrypt(a, k, d)",     native_crypto_subtle_encrypt,   bridge);
            vm_reg_native_on(vm, subtle, "decrypt(a, k, d)",     native_crypto_subtle_decrypt,   bridge);
            vm_reg_native_on(vm, subtle, "sign(a, k, d)",        native_crypto_subtle_sign,        bridge);
            vm_reg_native_on(vm, subtle, "verify(a, k, s, d)",   native_crypto_subtle_unsupported, bridge);
            vm_reg_native_on(vm, subtle, "generateKey(a, e, u)", native_crypto_subtle_unsupported, bridge);
            vm_reg_native_on(vm, subtle, "importKey(f, k, a, e, u)", native_crypto_subtle_importKey, bridge);
            vm_reg_native_on(vm, subtle, "exportKey(f, k)",      native_crypto_subtle_unsupported, bridge);
            vm_reg_native_on(vm, subtle, "deriveBits(a, k, l)",  native_crypto_subtle_unsupported, bridge);
            vm_reg_native_on(vm, subtle, "deriveKey(a, k, d, e, u)", native_crypto_subtle_unsupported, bridge);
            vm_reg_native_on(vm, subtle, "wrapKey(f, k, w, a)",  native_crypto_subtle_unsupported, bridge);
            vm_reg_native_on(vm, subtle, "unwrapKey(f, k, w, a, d, e, u)", native_crypto_subtle_unsupported, bridge);
            var_add(crypto, "subtle", subtle);
        }
        var_add(bridge, "@@crypto", crypto);
    }
    web_publish(vm, window, "crypto", crypto);

    /* ---- self references ----
     * There is one window and no frames, so every one of these aliases it.
     * globalThis points at window rather than at vm->root: they differ in
     * mario, and window is the one carrying the mirrored global surface. The
     * visible consequence is that `globalThis.x = 1` is not readable as a
     * bare `x`, which is documented in js_web.h's gap list. */
    if(window != NULL) {
        vm->gc.gc_defer++;
        var_add(window, "window",     window);
        var_add(window, "self",       window);
        var_add(window, "top",        window);
        var_add(window, "parent",     window);
        var_add(window, "frames",     window);
        var_add(window, "globalThis", window);
        vm->gc.gc_defer--;
    }
    web_publish(vm, window, "self",       window);
    web_publish(vm, window, "top",        window);
    web_publish(vm, window, "parent",     window);
    web_publish(vm, window, "frames",     window);
    web_publish(vm, window, "globalThis", window);
    /* window.status is writable and ignored; window.closed is always false. */
    if(window != NULL) {
        var_add(window, "status", var_new_str(vm, ""));
        var_add(window, "closed", var_new_bool(vm, false));
        var_add(window, "name",   var_new_str(vm, ""));
        var_add(window, "opener", var_new_null(vm));
        var_add(window, "frameElement", var_new_null(vm));
        /* isSecureContext is a live getter (see win_secure_get): https pages
         * must report true or the value contradicts location.protocol. */
        js_acc_on(vm, window, "isSecureContext", win_secure_get, NULL, NULL);
        js_acc_on(vm, vm->root, "isSecureContext", win_secure_get, NULL, NULL);
    }

    /* window.origin mirrors location.origin, so it is a live getter reading the
     * document URL rather than a snapshot taken at registration time. */
    js_acc_on(vm, vm->root, "origin", loc_get, NULL, (void*)(intptr_t)8);
    if(window != NULL)
        js_acc_on(vm, window, "origin", loc_get, NULL, (void*)(intptr_t)8);

    /* ---- WebSocket / FileReader / Worker: spec-shaped constructors (see the
     * native_*_ctor comments above). Constants are readable on both the class
     * and the instance, as in Chrome. ---- */
    cls = vm_new_class(vm, "WebSocket");
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(u, p)",       native_ws_ctor,  bridge);
        vm_reg_native(vm, cls, "send(d)",                 native_ws_noop,  bridge);
        vm_reg_native(vm, cls, "close(c, r)",             native_ws_close, bridge);
        vm_reg_native(vm, cls, "addEventListener(t, f)",    native_ws_noop, bridge);
        vm_reg_native(vm, cls, "removeEventListener(t, f)", native_ws_noop, bridge);
        static const struct { const char* n; int c; } kWs[] = {
            {"CONNECTING",0},{"OPEN",1},{"CLOSING",2},{"CLOSED",3} };
        for(size_t i = 0; i < sizeof(kWs) / sizeof(kWs[0]); ++i)
            vm_reg_var(vm, cls, kWs[i].n, var_new_int(vm, kWs[i].c), true);
    }
    cls = vm_new_class(vm, "FileReader");
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor()",        native_fr_ctor, bridge);
        vm_reg_native(vm, cls, "readAsText(b, e)",     native_fr_read, bridge);
        vm_reg_native(vm, cls, "readAsDataURL(b)",     native_fr_read, bridge);
        vm_reg_native(vm, cls, "readAsArrayBuffer(b)", native_fr_read, bridge);
        vm_reg_native(vm, cls, "readAsBinaryString(b)",native_fr_read, bridge);
        vm_reg_native(vm, cls, "abort()",              native_ws_noop, bridge);
        vm_reg_native(vm, cls, "addEventListener(t, f)",    native_ws_noop, bridge);
        vm_reg_native(vm, cls, "removeEventListener(t, f)", native_ws_noop, bridge);
        static const struct { const char* n; int c; } kFr[] = {
            {"EMPTY",0},{"LOADING",1},{"DONE",2} };
        for(size_t i = 0; i < sizeof(kFr) / sizeof(kFr[0]); ++i)
            vm_reg_var(vm, cls, kFr[i].n, var_new_int(vm, kFr[i].c), true);
    }
    cls = vm_new_class(vm, "Worker");
    if(cls != NULL) {
        vm_reg_native(vm, cls, "constructor(u, o)",     native_worker_ctor, bridge);
        vm_reg_native(vm, cls, "postMessage(m, t)",     native_worker_postMessage, bridge);
        vm_reg_native(vm, cls, "terminate()",           native_worker_terminate, bridge);
        vm_reg_native(vm, cls, "addEventListener(t, f)",    native_worker_addEventListener, bridge);
        vm_reg_native(vm, cls, "removeEventListener(t, f)", native_worker_removeEventListener, bridge);
    }

    /* ---- visualViewport: live width/height reuse the window inner metrics;
     * scale is 1 and the scroll/page offsets are 0 in this engine. ---- */
    {
        var_t* vv = var_new_obj_no_proto(vm, NULL, NULL);
        if(vv != NULL) {
            vm->gc.gc_defer++;
            js_acc_on(vm, vv, "width",  win_metric_get, NULL, (void*)(intptr_t)0);
            js_acc_on(vm, vv, "height", win_metric_get, NULL, (void*)(intptr_t)1);
            js_acc_on(vm, vv, "scale",  native_vv_scale, NULL, NULL);
            js_acc_on(vm, vv, "offsetLeft", native_vv_zero, NULL, NULL);
            js_acc_on(vm, vv, "offsetTop",  native_vv_zero, NULL, NULL);
            js_acc_on(vm, vv, "pageLeft",   native_vv_zero, NULL, NULL);
            js_acc_on(vm, vv, "pageTop",    native_vv_zero, NULL, NULL);
            var_add(vv, "onresize",   var_new_null(vm));
            var_add(vv, "onscroll",   var_new_null(vm));
            vm_reg_native_on(vm, vv, "addEventListener(t, f)",    native_ws_noop, bridge);
            vm_reg_native_on(vm, vv, "removeEventListener(t, f)", native_ws_noop, bridge);
            vm->gc.gc_defer--;
            web_publish(vm, window, "visualViewport", vv);
        }
    }

    /* ---- AudioContext / OfflineAudioContext: functional Web Audio API ----
     * Bot-detection VMPs (baxia et_f) use OfflineAudioContext to compute an
     * audio fingerprint: create oscillator + compressor, render offline, read
     * specific sample values.  An inert class (no methods) causes the VMP to
     * catch a TypeError and degrade the token.  This implementation provides
     * the full node-graph surface and a deterministic DSP render so the
     * fingerprint pipeline completes without throwing. ---- */
    web_register_audio(vm, window, bridge);

    /* ---- Inert WebIDL interface globals: constructors Chrome exposes that a
     * bot-detection VMP probes with `name in window`. Only the binding exists;
     * behaviour stays with the wrapped DOM objects as before. ---- */
    static const char* kWebIdl[] = {
        "Node", "NodeList", "HTMLCollection", "DOMTokenList", "NamedNodeMap",
        "CSSStyleDeclaration", "CSSStyleSheet", "StyleSheet", "MediaQueryList",
        "Text", "Comment", "Attr", "DocumentFragment", "CharacterData",
        "DOMRect", "DOMRectReadOnly", "DOMParser", "XMLSerializer",
        "EventSource", "BroadcastChannel", "Notification",
        "SpeechRecognition",
        "ServiceWorker", "ServiceWorkerRegistration", "IDBFactory",
        "ImageBitmap", "ImageData", "Path2D", "CanvasRenderingContext2D",
        "SVGElement", "SVGSVGElement",
        "HTMLAllCollection", "MimeTypeArray", "PluginArray", "Plugin",
        "BarProp", "PerformanceNavigation", "PerformanceTiming",
        "ScreenOrientation", "Cache", "CacheStorage", "Crypto", "SubtleCrypto"
    };
    for(size_t i = 0; i < sizeof(kWebIdl) / sizeof(kWebIdl[0]); ++i) {
        if(var_find_own_member_var(vm->root, kWebIdl[i]) != NULL) continue;
        vm_new_class(vm, kWebIdl[i]);
    }

    /* ---- mirror the globals onto window ---- */
    web_mirror_globals(vm, window);

    return true;
}
