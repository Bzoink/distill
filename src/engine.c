#include "browser_api_js.h"
#include "webcrypto_js.h"
#include "cookie.h"
#include "cutil.h"
#include "datadir.h"
#include "dclock.h"
#include "dfs.h"
#include "distill_version.h"
#include "dproc.h"
#include "embedded_js.h"
#include "engine.h"
#include "measure.h"
#include "reader_cells.h"
#include "reader_walk.h"
#include "theme.h"

#include <quickjs.h>
#include <curl/curl.h>

#include <errno.h>
#include <limits.h>
#include <time.h>


/* What we tell servers we are. The HTTP header and navigator.userAgent must
   carry the same string: a page that compares what the server saw against what
   the DOM reports is checking exactly this pair, and two literals drifting
   apart is not a difference anyone would notice until a site did.

   Claiming Chrome is a content-fidelity decision, not a disguise -- it
   materially changes what HTML servers send. The forced HTTP/2 below belongs
   to the same decision. */
#define DISTILL_USER_AGENT \
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/152.0.0.0 Safari/537.36"

/* Reader zoom, as a percentage of the design size. The bounds are part of the
   command line, so they are defined outside the renderer's build. */
#define READER_ZOOM_MIN D_ENGINE_ZOOM_MIN
#define READER_ZOOM_MAX D_ENGINE_ZOOM_MAX

typedef struct Engine Engine;

typedef enum {
    REQUEST_FETCH,
    REQUEST_ASYNC_SCRIPT
} RequestKind;

typedef enum {
    REDIRECT_FOLLOW,
    REDIRECT_MANUAL,
    REDIRECT_ERROR
} RedirectMode;

typedef struct {
    uint64_t id;
    uint64_t due;
    int interval;
    JSValue callback;
    JSValue argument;
    bool cancelled;
    bool recurring;
} Timer;

typedef struct {
    bool window;
    char *type;
    JSValue callback;
} Listener;

typedef struct {
    char *name;
    char *value;
} Header;

typedef struct {
    Header *items;
    size_t length;
    size_t capacity;
} HeaderVec;

static void header_vec_free(HeaderVec *headers)
{
    for (size_t i = 0; i < headers->length; ++i) {
        free(headers->items[i].name);
        free(headers->items[i].value);
    }
    free(headers->items);
    *headers = (HeaderVec){0};
}

static void header_vec_clear(HeaderVec *headers)
{
    header_vec_free(headers);
}

static void header_vec_push(HeaderVec *headers, const char *name, const char *value)
{
    d_vec_reserve((void **)&headers->items, &headers->capacity, headers->length,
                  sizeof(*headers->items), headers->length + 1);
    headers->items[headers->length++] = (Header){d_strdup(name), d_strdup(value)};
}

typedef struct Request {
    RequestKind kind;
    bool module_script;
    bool async_evaluated;
    size_t async_order;
    Engine *engine;
    CURL *easy;
    char *url;
    char *method;
    char *request_data;
    size_t request_data_length;
    struct curl_slist *headers;
    bool credentials_omit;
    bool credentials_same_origin;
    bool omit_referrer;
    bool sent_auth;
    bool cookies_manual;
    bool store_cookies;
    RedirectMode redirect_mode;
    JSValue signal;
    DBuffer body;
    long status;
    JSValue resolve;
    JSValue reject;
    bool completed;
    /* Waiting for a transfer slot: see Engine.max_fetches. */
    bool queued;
    unsigned attempts;
    char *effective_url;
    char *status_text;
    struct curl_slist *wire_headers;
    HeaderVec response_headers;
} Request;

typedef struct {
    Request **items;
    size_t length;
    size_t capacity;
} RequestVec;

/* Content recovered from an eligible JSON response. Only fields named by a
   matching adapter are stored: the raw body and unknown fields never enter
   diagnostics or output. */
typedef struct {
    char *identity;      /* full final URL, for deduplication only */
    char *url;           /* query and fragment stripped for diagnostics */
    char *adapter;
    char *version;
    char *title;
    char *byline;
    char **paragraphs;
    size_t paragraph_count;
    long status;
    char *content_type;
    size_t bytes;
} ResponseRecord;

typedef struct {
    Timer *items;
    size_t length;
    size_t capacity;
} TimerVec;

typedef struct {
    Listener *items;
    size_t length;
    size_t capacity;
} ListenerVec;

typedef struct {
    JSValue *items;
    size_t length;
    size_t capacity;
} ValueVec;

typedef struct {
    char *origin;
    char *user;
    char *password;
} AuthCredential;

typedef struct {
    char *url;
    int size;
    char *uri;
} ThumbnailCacheEntry;

struct Engine {
    JSRuntime *runtime;
    JSContext *context;
    JSValue global;
    JSValue window;
    JSValue document;
    CURLM *multi;
    CURLSH *share;
    char *source_url;
    char *base_url;
    /* Cookies live in memory, in the share; a session file, where there is
       one, is read into it at the start and written from it at the end. */
    char *session_path;
    const char *storage_file;
    char *script_cookies;
    DCookieMetadata cookie_meta;
    char *navigation_url;
    char *navigation_kind;
    int navigation_history_steps;
    const char *auth_user;
    const char *auth_password;
    const char *window_open_policy;
    size_t request_data_length;
    char *www_authenticate;
    AuthCredential *auth_credentials;
    size_t auth_credential_count, auth_credential_capacity;
    char *auth_challenge_host;
    char *auth_challenge_value;
    bool auth_challenge_pending;
    uint64_t started;
    uint64_t cap_ms;
    uint64_t memory_limit;
    uint64_t max_scripts;
    /* Transfers attached at once; more wait their turn. A platform states
       what its network can carry -- Muroxi's is not yet safe for many
       parallel transfers -- and pages ask for far more than they need at
       once: M0 measured a median of 1, a 90th percentile of 6 and a maximum
       of 46. 0 is no limit. */
    uint64_t max_fetches;
    /* Slots held for a blocking fetch waiting its turn, so queued requests
       do not take them first. */
    uint64_t fetch_slots_reserved;
    uint64_t scripts_run;
    uint64_t script_errors;
    size_t async_sequence;
    size_t async_next_order;
    uint64_t next_timer;
    int async_pending;
    bool load_sent;
    bool cap_hit;
    /* Scripts are loading or settling: every fetch spends the settle budget. */
    bool in_script_phase;
    /* Progress reporting, off unless the caller asked for it. */
    bool progress;
    int progress_percent;
    const char *progress_phase;
    const char *challenge;
    char *external_search;
    TimerVec timers;
    ListenerVec listeners;
    RequestVec requests;
    ResponseRecord *responses;
    size_t response_count;
    size_t response_capacity;
    size_t response_json_seen;
    ThumbnailCacheEntry *thumbnail_cache;
    size_t thumbnail_count, thumbnail_capacity;
};

static uint64_t clock_ms(void)
{
    return d_clock_ms();
}

/* What one run cost, for the Muroxi budgets (muroxi_compat.md, M0). Always
   collected, since it is a handful of counters; written out only when
   DISTILL_STATS asks. fetch, runtime, scripts, extract and output partition
   the run; the two load times are the parts of runtime and extract spent
   reading linkedom's and Readability's bytecode. */
static struct {
    DJsHeap js_heap;
    uint64_t fetches;
    uint64_t fetches_at_once;
    uint64_t started;
    uint64_t fetch_ms;
    uint64_t runtime_ms;
    uint64_t linkedom_load_ms;
    uint64_t scripts_ms;
    uint64_t extract_ms;
    uint64_t readability_load_ms;
    unsigned readability_loads;
    uint64_t output_ms;
    /* The peak RSS as each phase ended, so the phase that raised it shows. */
    long rss_fetch_kib, rss_runtime_kib, rss_scripts_kib, rss_extract_kib;
    uint64_t scripts_run;
    bool cap_hit;
} run_stats;

/* The callbacks of the run in progress. One engine runs at a time. */
static const DEngineCallbacks *engine_callbacks;

/* Diagnosis, one line at a time, to the caller's callback -- or to stderr
   where there is none, which is what the command does anyway. */
static void note(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int length = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (length < 0) return;
    char *text = d_xmalloc((size_t)length + 1);
    va_start(args, format);
    vsnprintf(text, (size_t)length + 1, format, args);
    va_end(args);
    for (char *line = text; *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = '\0';
        if (engine_callbacks && engine_callbacks->diagnostic)
            engine_callbacks->diagnostic(engine_callbacks->opaque, line);
        else
            note("%s\n", line);
        if (!end) break;
        line = end + 1;
    }
    free(text);
}

/* How deep JavaScript may recurse, in bytes of native stack. QuickJS checks
   its own depth against this and throws a catchable RangeError; the check is
   only worth having if it fires before the real stack runs out. The limit
   used to be a flat 8 MiB -- the whole of Linux's default stack -- so a page
   recursing about 4,600 calls deep killed the engine with SIGSEGV instead.

   The margin is for the C frames QuickJS does not count: those above the
   point it measures from, and our own host functions. M0 measured the
   engine's deepest stack on real pages at 345 KiB (YouTube), so 1 MiB is
   about three times that. */
#define JS_STACK_CEILING (8u * 1024u * 1024u)
#define JS_STACK_MARGIN (1024u * 1024u)

static size_t js_stack_limit(void)
{
    size_t available = d_proc_stack_limit();
    if (!available) return JS_STACK_CEILING;
    size_t margin = available / 2 < JS_STACK_MARGIN ? available / 2 : JS_STACK_MARGIN;
    size_t limit = available - margin;
    return limit < JS_STACK_CEILING ? limit : JS_STACK_CEILING;
}

static const JSMallocFunctions js_heap_functions = {
    d_js_heap_calloc,
    d_js_heap_malloc,
    d_js_heap_free,
    d_js_heap_realloc,
    d_js_heap_usable_size,
};

static void note_fetch_started(uint64_t in_flight)
{
    ++run_stats.fetches;
    if (in_flight > run_stats.fetches_at_once) run_stats.fetches_at_once = in_flight;
}

static uint64_t requests_attached(const Engine *engine);
static void process_network(Engine *engine);
static bool same_origin_url(const char *a, const char *b);
static bool same_site_url(const char *a, const char *b);
static void merge_same_origin_iframes(Engine *engine);

/* One line per step on stdout: "progress PERCENT PHASE". The caller wanted to
   know the run is alive and roughly how far along it is, and a one-shot child
   process cannot say so any other way.

   The percentage is the pipeline's shape, not a measurement: each phase owns
   a band and moves inside it. What it honestly reports is which phase the run
   is in and that the phases happen in this order -- the fetch band tracks the
   bytes when the server declares a length, and the script band tracks the
   settle budget, which is a real upper bound the run usually beats. */
#define PROGRESS_FETCH_START 2
#define PROGRESS_FETCH_END 35
#define PROGRESS_SCRIPTS_END 75
#define PROGRESS_EXTRACT_END 85

static void report_progress(Engine *engine, int percent, const char *phase)
{
    if (!engine || !engine->progress) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    /* Never walk backwards: a redirect restarts the transfer and the reader
       should not watch the page load twice. */
    if (percent < engine->progress_percent) percent = engine->progress_percent;
    if (percent == engine->progress_percent && d_eq(phase, engine->progress_phase)) return;
    engine->progress_percent = percent;
    engine->progress_phase = phase;
    if (engine_callbacks && engine_callbacks->progress)
        engine_callbacks->progress(engine_callbacks->opaque, percent, phase);
}

/* Where the page actually came from. A redirect -- or a scheme this run had
   to correct -- leaves the reader somewhere other than the address that was
   asked for, and the shell needs the real one: reloading the address that
   merely pointed here is not the same request. */
static void report_location(Engine *engine)
{
    if (!engine || !engine->progress || !engine->source_url) return;
    if (strchr(engine->source_url, '\n')) return;
    if (engine_callbacks && engine_callbacks->location)
        engine_callbacks->location(engine_callbacks->opaque, engine->source_url);
}

static char *js_string(JSContext *ctx, JSValueConst value)
{
    size_t length = 0;
    const char *text = JS_ToCStringLen(ctx, &length, value);
    if (!text) return d_strdup("");
    char *out = d_strndup(text, length);
    JS_FreeCString(ctx, text);
    return out;
}

static char *js_bytes(JSContext *ctx, JSValueConst value, size_t *length)
{
    size_t size = 0;
    const char *text = JS_ToCStringLen(ctx, &size, value);
    if (!text) return NULL;
    char *out = d_xmalloc(size + 1);
    if (size) memcpy(out, text, size);
    out[size] = '\0';
    JS_FreeCString(ctx, text);
    *length = size;
    return out;
}

static JSValue js_str(JSContext *ctx, const char *value)
{
    return JS_NewString(ctx, value ? value : "");
}

static JSValue js_strn(JSContext *ctx, const char *value, size_t length)
{
    return JS_NewStringLen(ctx, value ? value : "", length);
}

static int64_t json_array_length_for_context(JSContext *ctx, JSValueConst array)
{
    int64_t length = 0;
    if (JS_GetLength(ctx, array, &length) < 0 || length < 0) return 0;
    return length;
}

static bool is_http_url(const char *url)
{
    return d_starts(url, "http://") || d_starts(url, "https://");
}

static char *url_origin(const char *url);

static char *url_cookie_domain(const char *url)
{
    char *origin = url_origin(url);
    const char *scheme = strstr(origin, "://");
    const char *start = scheme ? scheme + 3 : origin;
    char *authority = d_strdup(start);
    char *at = strrchr(authority, '@');
    if (at) memmove(authority, at + 1, strlen(at + 1) + 1);
    if (authority[0] == '[') {
        char *end = strchr(authority, ']');
        if (end) end[1] = 0;
    } else {
        char *port = strrchr(authority, ':');
        if (port) *port = 0;
    }
    free(origin);
    return authority;
}

static char *url_host_for_cookie(const char *url)
{
    return url_cookie_domain(url);
}

static char *url_origin(const char *url)
{
    const char *scheme = strstr(url, "://");
    if (!scheme) return d_strdup("");
    const char *end = strpbrk(scheme + 3, "/?#");
    return d_strndup(url, end ? (size_t)(end - url) : strlen(url));
}

static void auth_credentials_add(Engine *engine, const char *origin, const char *user,
                                 const char *password)
{
    if (!engine || !origin || !*origin || !user || !password) return;
    for (size_t i = 0; i < engine->auth_credential_count; ++i) {
        AuthCredential *entry = &engine->auth_credentials[i];
        if (!d_ieq(entry->origin, origin)) continue;
        if (entry->password) memset(entry->password, 0, strlen(entry->password));
        free(entry->user);
        free(entry->password);
        entry->user = d_strdup(user);
        entry->password = d_strdup(password);
        return;
    }
    d_vec_reserve((void **)&engine->auth_credentials, &engine->auth_credential_capacity,
                  engine->auth_credential_count, sizeof(*engine->auth_credentials),
                  engine->auth_credential_count + 1);
    AuthCredential *entry = &engine->auth_credentials[engine->auth_credential_count++];
    entry->origin = d_strdup(origin);
    entry->user = d_strdup(user);
    entry->password = d_strdup(password);
}

static const AuthCredential *auth_credential_for(const Engine *engine, const char *url)
{
    if (!engine || !url || !is_http_url(url)) return NULL;
    char *origin = url_origin(url);
    const AuthCredential *found = NULL;
    for (size_t i = 0; i < engine->auth_credential_count; ++i)
        if (d_ieq(engine->auth_credentials[i].origin, origin)) {
            found = &engine->auth_credentials[i];
            break;
        }
    free(origin);
    return found;
}

static void note_auth_challenge(Engine *engine, const char *url, const char *challenge)
{
    if (!engine || !challenge || !*challenge || engine->auth_challenge_pending) return;
    if (!url || !is_http_url(url) || !engine->source_url ||
        !same_origin_url(url, engine->source_url) || d_eq(url, engine->source_url))
        return;
    char *host = url_cookie_domain(url);
    free(engine->auth_challenge_host);
    free(engine->auth_challenge_value);
    engine->auth_challenge_host = host;
    engine->auth_challenge_value = d_trim(d_strdup(challenge));
    engine->auth_challenge_pending = true;
}

static void print_auth_challenge(const char *host, const char *challenge)
{
    DBuffer line;
    dbuf_init(&line);
    dbuf_printf(&line, "auth %s ", host ? host : "");
    for (const char *p = challenge ? challenge : ""; *p && line.length < 1024; ++p) {
        if (*p == '\r' || *p == '\n' || *p == '\t') dbuf_puts(&line, " ");
        else dbuf_append(&line, p, 1);
    }
    printf("%s\n", line.data ? line.data : "auth");
    fflush(stdout);
    dbuf_free(&line);
}

static char *url_path(const char *url)
{
    const char *scheme = strstr(url, "://");
    const char *start = scheme ? strchr(scheme + 3, '/') : url;
    if (!start) return d_strdup("/");
    const char *end = strpbrk(start, "?#");
    return d_strndup(start, end ? (size_t)(end - start) : strlen(start));
}

static bool google_country_code(const char *code)
{
    return strlen(code) == 2 && code[0] >= 'a' && code[0] <= 'z' &&
           code[1] >= 'a' && code[1] <= 'z';
}

static bool google_web_url(const char *url)
{
    if (!is_http_url(url)) return false;
    char *host = url_cookie_domain(url);
    char *lower = d_lower(host);
    const char *name = d_starts(lower, "www.") ? lower + 4 : lower;
    bool google = false;
    if (d_starts(name, "google.")) {
        const char *suffix = name + 7;
        google = d_eq(suffix, "com") || google_country_code(suffix) ||
                 (d_starts(suffix, "co.") && google_country_code(suffix + 3)) ||
                 (d_starts(suffix, "com.") && google_country_code(suffix + 4));
    }
    free(lower);
    free(host);
    return google;
}

static bool google_page_url(const char *url, const char *page)
{
    if (!google_web_url(url)) return false;
    char *path = url_path(url);
    bool match = d_eq(path, page);
    free(path);
    return match;
}

static char *normalize_path(const char *path)
{
    DBuffer out;
    dbuf_init(&out);
    dbuf_puts(&out, "/");
    size_t count = 0;
    char **parts = NULL;
    size_t parts_cap = 0;
    const char *cursor = path;
    while (*cursor) {
        while (*cursor == '/') ++cursor;
        const char *end = strchr(cursor, '/');
        size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
        if (length && !(length == 1 && cursor[0] == '.')) {
            if (length == 2 && cursor[0] == '.' && cursor[1] == '.') {
                if (count) free(parts[--count]);
            } else {
                d_vec_reserve((void **)&parts, &parts_cap, count, sizeof(*parts), count + 1);
                parts[count++] = d_strndup(cursor, length);
            }
        }
        if (!end) break;
        cursor = end + 1;
    }
    for (size_t i = 0; i < count; ++i) {
        if (i) dbuf_puts(&out, "/");
        dbuf_puts(&out, parts[i]);
        free(parts[i]);
    }
    free(parts);
    if (strlen(path) > 1 && path[strlen(path) - 1] == '/') dbuf_puts(&out, "/");
    return dbuf_take(&out);
}

static char *resolve_url(const char *base, const char *candidate)
{
    if (!candidate || !*candidate) return d_strdup(base);
    const char *colon = strchr(candidate, ':');
    bool scheme = colon && colon != candidate;
    if (scheme) {
        for (const char *p = candidate; p < colon; ++p) {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '+' || *p == '-' || *p == '.')) {
                scheme = false;
                break;
            }
        }
    }
    if (scheme) return d_strdup(candidate);
    if (d_starts(candidate, "//")) {
        const char *base_colon = strchr(base, ':');
        char *prefix = base_colon ? d_strndup(base, (size_t)(base_colon - base + 1)) : d_strdup("http:");
        char *out = d_cat2(prefix, candidate);
        free(prefix);
        return out;
    }
    char *origin = url_origin(base);
    if (*origin) {
        const char *suffix = strpbrk(candidate, "?#");
        size_t path_len = suffix ? (size_t)(suffix - candidate) : strlen(candidate);
        char *path = d_strndup(candidate, path_len);
        char *tail = suffix ? d_strdup(suffix) : d_strdup("");
        char *out = NULL;
        if (candidate[0] == '#') {
            const char *base_suffix = strpbrk(base, "?#");
            char *head = d_strndup(base, base_suffix ? (size_t)(base_suffix - base) : strlen(base));
            out = d_cat3(head, candidate, "");
            free(head);
        } else if (candidate[0] == '?') {
            const char *base_suffix = strpbrk(base, "?#");
            char *head = d_strndup(base, base_suffix ? (size_t)(base_suffix - base) : strlen(base));
            out = d_cat3(head, candidate, "");
            free(head);
        } else if (path[0] == '/') {
            char *clean = normalize_path(path);
            out = d_cat4(origin, clean, tail, "");
            free(clean);
        } else {
            char *base_path = url_path(base);
            char *slash = strrchr(base_path, '/');
            char *prefix = slash ? d_strndup(base_path, (size_t)(slash - base_path + 1)) : d_strdup("/");
            char *joined = d_cat2(prefix, path);
            char *clean = normalize_path(joined);
            out = d_cat4(origin, clean, tail, "");
            free(base_path); free(prefix); free(joined); free(clean);
        }
        free(origin); free(path); free(tail);
        return out;
    }
    free(origin);
    if (candidate[0] == '#') {
        const char *suffix = strpbrk(base, "?#");
        char *head = d_strndup(base, suffix ? (size_t)(suffix - base) : strlen(base));
        char *out = d_cat2(head, candidate);
        free(head);
        return out;
    }
    char *cwd = d_fs_current_directory();
    if (!cwd) return d_strdup(candidate);
    const char *slash = strrchr(base, '/');
    char *prefix = slash ? d_strndup(base, (size_t)(slash - base + 1)) : d_cat2(cwd, "/");
    free(cwd);
    char *joined = d_cat2(prefix, candidate);
    free(prefix);
    return joined;
}

static size_t percent_decode(char *out, const char *input)
{
    size_t used = 0;
    for (size_t i = 0; input[i]; ++i) {
        if (input[i] == '%' && input[i + 1] && input[i + 2]) {
            char hex[3] = {input[i + 1], input[i + 2], 0};
            char *end = NULL;
            long value = strtol(hex, &end, 16);
            if (end && *end == 0) { out[used++] = (char)value; i += 2; continue; }
        }
        out[used++] = input[i];
    }
    out[used] = 0;
    return used;
}

static char *file_from_url(const char *url)
{
    if (!d_starts(url, "file://")) return d_strdup(url);
    char *out = d_xmalloc(strlen(url) + 1);
    percent_decode(out, url + 7);
#ifdef DISTILL_WINDOWS
    /* file:///C:/... is a URI path, whereas the Windows CRT needs C:/... */
    if (out[0] == '/' && isalpha((unsigned char)out[1]) && out[2] == ':')
        memmove(out, out + 1, strlen(out));
#endif
    return out;
}

static char *absolute_input(const char *input)
{
    if (is_http_url(input) || d_starts(input, "file://")) return d_strdup(input);
    char *resolved = d_fs_absolute(input);
    if (resolved) return resolved;
    char *cwd = d_fs_current_directory();
    if (!cwd) return d_strdup(input);
    char *joined = d_cat3(cwd, "/", input);
    free(cwd);
    return joined;
}

static size_t curl_write(void *ptr, size_t size, size_t count, void *opaque)
{
    DBuffer *body = opaque;
    size_t length = size * count;
    dbuf_append(body, ptr, length);
    return length;
}

typedef struct {
    DBuffer *body;
    size_t limit;
    bool exceeded;
} LimitedBody;

static size_t curl_write_limited(void *ptr, size_t size, size_t count, void *opaque)
{
    LimitedBody *limited = opaque;
    size_t length = size * count;
    if (limited->body->length + length > limited->limit) {
        limited->exceeded = true;
        return 0;
    }
    dbuf_append(limited->body, ptr, length);
    return length;
}

static long connection_timeout_ms(const Engine *engine)
{
    uint64_t timeout = engine->cap_ms < 5000 ? engine->cap_ms : 5000;
    return (long)(timeout ? timeout : 1);
}

static bool header_list_has(const struct curl_slist *headers, const char *name)
{
    for (const struct curl_slist *item = headers; item; item = item->next) {
        const char *colon = strchr(item->data, ':');
        size_t length = colon ? (size_t)(colon - item->data) : strlen(item->data);
        char *candidate = d_strndup(item->data, length);
        bool match = d_ieq(candidate, name);
        free(candidate);
        if (match) return true;
    }
    return false;
}

static void curl_header_append(struct curl_slist **headers, const char *name,
                               const char *value)
{
    DBuffer line;
    dbuf_init(&line);
    dbuf_printf(&line, "%s: %s", name, value ? value : "");
    struct curl_slist *updated = curl_slist_append(*headers, line.data);
    dbuf_free(&line);
    if (updated) *headers = updated;
}

static struct curl_slist *default_request_headers(const char *referer,
                                                   const struct curl_slist *custom,
                                                   bool document_request)
{
    struct curl_slist *headers = NULL;
    if (!header_list_has(custom, "Accept")) {
        curl_header_append(&headers, "Accept",
                           document_request
                               ? "text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,image/apng,*/*;q=0.8"
                               : "*/*");
    }
    if (!header_list_has(custom, "Accept-Language")) {
        curl_header_append(&headers, "Accept-Language", "en-US,en;q=0.9");
    }
    if (referer && *referer && !header_list_has(custom, "Referer")) {
        curl_header_append(&headers, "Referer", referer);
    }
    for (const struct curl_slist *item = custom; item; item = item->next) {
        struct curl_slist *updated = curl_slist_append(headers, item->data);
        if (updated) headers = updated;
    }
    return headers;
}

static void configure_curl_common(Engine *engine, CURL *easy, const char *referer)
{
    curl_easy_setopt(easy, CURLOPT_SHARE, engine->share);
#if defined(DISTILL_WINDOWS) && defined(CURLSSLOPT_NATIVE_CA)
    const char *ca_bundle = getenv("CURL_CA_BUNDLE");
    curl_easy_setopt(easy, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NATIVE_CA);
    curl_easy_setopt(easy, CURLOPT_CAINFO, ca_bundle && *ca_bundle ? ca_bundle : NULL);
#endif
    /* An empty COOKIEFILE enables libcurl's in-memory cookie engine. The
       share handle makes it common to the main request and all subresources.
       No file is named: a session file is read and written by the engine
       itself (load_session, save_session), so libcurl never touches disk. */
    curl_easy_setopt(easy, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(easy, CURLOPT_USERAGENT, DISTILL_USER_AGENT);
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
    /* A client presenting a Chrome user agent should negotiate the protocol
       version Chrome negotiates. HTTP/1.1-only traffic from a self-declared
       Chrome is an inconsistency some origins reject on its own.

       Only where this libcurl speaks HTTP/2. Built without it -- Muroxi's
       is -- curl refuses the option, and HTTP/1.1 is then the answer by
       accident rather than by decision. */
    static int http2 = -1;
    if (http2 < 0) http2 = (curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2) != 0;
    if (http2) curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
    /* FOLLOWLOCATION without a bound follows a redirect loop until the
       request timeout expires, spending the whole settle budget. */
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 20L);
    curl_easy_setopt(easy, CURLOPT_AUTOREFERER, 1L);
    (void)referer;
}

static char *cookie_string_from_list(const struct curl_slist *list, const char *url)
{
    char *host = url_host_for_cookie(url);
    char *path = url_path(url);
    bool secure_url = d_starts(url, "https://");
    char *cookies = d_cookie_visible_string(list, host, path, secure_url, time(NULL));
    free(host);
    free(path);
    return cookies;
}

static char *cookie_string_for_url(Engine *engine, const char *url)
{
    if (!is_http_url(url) || !engine->share) return d_strdup(engine->script_cookies);
    CURL *probe = curl_easy_init();
    if (!probe) return d_strdup(engine->script_cookies);
    configure_curl_common(engine, probe, NULL);
    struct curl_slist *list = NULL;
    CURLcode result = curl_easy_getinfo(probe, CURLINFO_COOKIELIST, &list);
    char *cookies = result == CURLE_OK ? cookie_string_from_list(list, url) : d_strdup("");
    curl_slist_free_all(list);
    curl_easy_cleanup(probe);
    return cookies;
}

static char *cookie_request_string_for_url(Engine *engine, const char *url, bool same_site)
{
    if (!is_http_url(url) || !engine->share) return d_strdup("");
    CURL *probe = curl_easy_init();
    if (!probe) return d_strdup("");
    configure_curl_common(engine, probe, NULL);
    struct curl_slist *list = NULL;
    CURLcode result = curl_easy_getinfo(probe, CURLINFO_COOKIELIST, &list);
    char *host = url_cookie_domain(url);
    char *path = url_path(url);
    bool secure_url = d_starts(url, "https://");
    char *cookies = result == CURLE_OK
        ? d_cookie_request_string(list, host, path, secure_url, time(NULL), same_site,
                                  &engine->cookie_meta)
        : d_strdup("");
    curl_slist_free_all(list);
    curl_easy_cleanup(probe);
    free(host);
    free(path);
    return cookies;
}

static char *cookie_pair(const char *value)
{
    const char *end = strchr(value ? value : "", ';');
    char *raw = d_strndup(value ? value : "", end ? (size_t)(end - value) : strlen(value ? value : ""));
    char *pair = d_trim(raw);
    free(raw);
    const char *equals = strchr(pair, '=');
    if (!equals || equals == pair) {
        free(pair);
        return d_strdup("");
    }
    return pair;
}

static void remember_script_cookie(Engine *engine, const char *pair)
{
    const char *equals = strchr(pair, '=');
    if (!equals || equals == pair) return;
    size_t name_length = (size_t)(equals - pair);
    DBuffer out;
    dbuf_init(&out);
    const char *cursor = engine->script_cookies ? engine->script_cookies : "";
    bool replaced = false;
    while (*cursor) {
        const char *end = strchr(cursor, ';');
        size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
        char *old = d_trim(d_strndup(cursor, length));
        const char *old_equals = strchr(old, '=');
        bool same = old_equals && (size_t)(old_equals - old) == name_length &&
                    strncmp(old, pair, name_length) == 0;
        if (!same && *old) {
            if (out.length) dbuf_puts(&out, "; ");
            dbuf_puts(&out, old);
        } else if (same) {
            replaced = true;
        }
        free(old);
        cursor = end ? end + 1 : cursor + length;
        if (!end) break;
    }
    if (!replaced && out.length) dbuf_puts(&out, "; ");
    dbuf_puts(&out, pair);
    free(engine->script_cookies);
    engine->script_cookies = dbuf_take(&out);
}

static void import_cookie_line(Engine *engine, const char *line)
{
    if (!engine->share || !line) return;
    CURL *easy = curl_easy_init();
    if (!easy) return;
    curl_easy_setopt(easy, CURLOPT_SHARE, engine->share);
    curl_easy_setopt(easy, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(easy, CURLOPT_COOKIELIST, line);
    curl_easy_cleanup(easy);
}

static void import_script_cookie(Engine *engine, const char *assignment)
{
    if (!engine->share || !is_http_url(engine->source_url)) return;
    char *host = url_cookie_domain(engine->source_url);
    char *path = url_path(engine->source_url);
    bool secure_context = d_starts(engine->source_url, "https://");
    DCookieSameSite samesite = D_COOKIE_SAMESITE_LAX;
    char *line = d_cookie_script_line(assignment, host, path, secure_context, time(NULL),
                                      &samesite);
    if (line) {
        import_cookie_line(engine, line);
        d_cookie_metadata_record_line(&engine->cookie_meta, line, samesite);
        free(line);
    }
    free(host);
    free(path);
}

static JSValue navigate_callback(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val;
    Engine *engine = JS_GetContextOpaque(ctx);
    if (!argc) return JS_UNDEFINED;
    char *kind = js_string(ctx, argv[0]);
    char *url = argc > 1 ? js_string(ctx, argv[1]) : d_strdup(engine->source_url);
    if ((!d_eq(kind, "assign") && !d_eq(kind, "replace") &&
         !d_eq(kind, "reload") && !d_eq(kind, "open")) || !*url) {
        free(kind);
        free(url);
        return JS_UNDEFINED;
    }
    if (d_eq(kind, "open")) {
        if (engine->window_open_policy && d_ieq(engine->window_open_policy, "external")) {
            free(kind);
            kind = d_strdup("external");
        } else if (engine->window_open_policy && d_ieq(engine->window_open_policy, "block")) {
            free(kind);
            kind = d_strdup("block");
        }
    }
    free(engine->navigation_url);
    free(engine->navigation_kind);
    engine->navigation_url = url;
    engine->navigation_kind = kind;
    return JS_UNDEFINED;
}

static JSValue history_navigate_callback(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)this_val;
    Engine *engine = JS_GetContextOpaque(ctx);
    if (!argc) return JS_UNDEFINED;
    int32_t steps = 0;
    JS_ToInt32(ctx, &steps, argv[0]);
    if (steps) engine->navigation_history_steps = steps;
    return JS_UNDEFINED;
}

static JSValue cookie_get_callback(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    Engine *engine = JS_GetContextOpaque(ctx);
    char *cookies = cookie_string_for_url(engine, engine->source_url);
    JSValue result = js_str(ctx, cookies);
    free(cookies);
    return result;
}

static JSValue cookie_set_callback(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val;
    if (!argc) return JS_UNDEFINED;
    Engine *engine = JS_GetContextOpaque(ctx);
    char *value = js_string(ctx, argv[0]);
    if (is_http_url(engine->source_url) && engine->share) {
        import_script_cookie(engine, value);
    } else {
        /* Non-network documents keep the in-memory pair list; there is no
           origin-scoped HTTP jar to put them in. */
        char *pair = cookie_pair(value);
        if (*pair) remember_script_cookie(engine, pair);
        free(pair);
    }
    free(value);
    return JS_UNDEFINED;
}

static JSValue storage_read_callback(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    Engine *engine = JS_GetContextOpaque(ctx);
    char *text = NULL;
    if (engine->storage_file && *engine->storage_file)
        text = d_read_file(engine->storage_file, NULL);
    JSValue result = js_str(ctx, text ? text : "");
    free(text);
    return result;
}

static JSValue storage_write_callback(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    (void)this_val;
    if (!argc) return JS_UNDEFINED;
    Engine *engine = JS_GetContextOpaque(ctx);
    if (!engine->storage_file || !*engine->storage_file) return JS_UNDEFINED;
    char *text = js_string(ctx, argv[0]);
    if (!d_fs_replace(engine->storage_file, text, strlen(text)))
        note("unable to save local storage %s\n", engine->storage_file);
    free(text);
    return JS_UNDEFINED;
}

typedef struct {
    char *www_authenticate;
    HeaderVec set_cookies;
} SyncHeaders;

static void record_cookie_header_value(Engine *engine, const char *value,
                                       const char *url, bool manual)
{
    if (!engine || !value || !*value || !url || !is_http_url(url)) return;
    char *host = url_cookie_domain(url);
    char *path = url_path(url);
    bool secure = d_starts(url, "https://");
    DCookieSameSite samesite = D_COOKIE_SAMESITE_LAX;
    char *line = d_cookie_server_line(value, host, path, secure, time(NULL), &samesite);
    if (line) {
        if (manual) import_cookie_line(engine, line);
        d_cookie_metadata_record_line(&engine->cookie_meta, line, samesite);
        free(line);
    }
    free(host);
    free(path);
}

static void record_cookie_headers(Engine *engine, const HeaderVec *headers,
                                  const char *url, bool manual)
{
    if (!engine || !headers || !url) return;
    for (size_t i = 0; i < headers->length; ++i)
        if (d_ieq(headers->items[i].name, "set-cookie"))
            record_cookie_header_value(engine, headers->items[i].value, url, manual);
}

static size_t sync_header_callback(void *ptr, size_t size, size_t count, void *opaque)
{
    SyncHeaders *headers = opaque;
    size_t length = size * count;
    const char *line = ptr;
    if (length >= 5 && strncmp(line, "HTTP/", 5) == 0) {
        free(headers->www_authenticate);
        headers->www_authenticate = NULL;
        header_vec_clear(&headers->set_cookies);
        return length;
    }
    if (length >= 11 && d_ncasecmp(line, "set-cookie:", 11) == 0) {
        char *value = d_trim(d_strndup(line + 11, length - 11));
        if (*value) header_vec_push(&headers->set_cookies, "set-cookie", value);
        free(value);
        return length;
    }
    if (length >= 17 && d_ncasecmp(line, "www-authenticate:", 17) == 0) {
        char *value = d_trim(d_strndup(line + 17, length - 17));
        if (*value) {
            if (headers->www_authenticate) {
                char *joined = d_cat3(headers->www_authenticate, "; ", value);
                free(headers->www_authenticate);
                headers->www_authenticate = joined;
            } else {
                headers->www_authenticate = d_strdup(value);
            }
        }
        free(value);
    }
    return length;
}

static size_t response_header_callback(void *ptr, size_t size, size_t count,
                                       void *opaque)
{
    Request *request = opaque;
    size_t length = size * count;
    const char *line = ptr;
    if (length >= 5 && strncmp(line, "HTTP/", 5) == 0) {
        header_vec_clear(&request->response_headers);
        free(request->status_text);
        request->status_text = NULL;
        const char *end = line + length;
        const char *space = memchr(line, ' ', length);
        if (space) {
            const char *p = space + 1;
            while (p < end && *p != ' ' && *p != '\r' && *p != '\n') ++p;
            if (p < end && *p == ' ') {
                const char *start = p + 1;
                const char *reason_end = start;
                while (reason_end < end && *reason_end != '\r' && *reason_end != '\n') ++reason_end;
                if (reason_end > start)
                    request->status_text = d_strndup(start, (size_t)(reason_end - start));
            }
        }
        return length;
    }
    if (!length || line[0] == '\r' || line[0] == '\n') return length;
    const char *colon = memchr(line, ':', length);
    if (!colon || colon == line) return length;
    char *name = d_trim(d_strndup(line, (size_t)(colon - line)));
    char *value = d_trim(d_strndup(colon + 1, length - (size_t)(colon - line) - 1));
    if (*name) {
        char *normalized = d_lower(name);
        header_vec_push(&request->response_headers, normalized, value);
        free(normalized);
    }
    free(name);
    free(value);
    return length;
}

static int curl_transfer_progress(void *opaque, curl_off_t download_total,
                                  curl_off_t download_now, curl_off_t upload_total,
                                  curl_off_t upload_now)
{
    (void)upload_total; (void)upload_now;
    Engine *engine = opaque;
    /* A server that declares no length gives nothing to divide by; the phase
       still says what is happening, which is the part that always holds. */
    if (download_total > 0 && download_now >= 0) {
        int span = PROGRESS_FETCH_END - PROGRESS_FETCH_START;
        int percent = PROGRESS_FETCH_START +
                      (int)((double)span * (double)download_now / (double)download_total);
        report_progress(engine, percent, "fetch");
    }
    return 0;
}

/* A connection that was never established. The server said nothing about the
   page because it never spoke at all, which is a different failure from one
   it answered with. */
static bool transport_never_opened(CURLcode result)
{
    switch (result) {
    case CURLE_COULDNT_CONNECT:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_GOT_NOTHING:
        return true;
    default:
        return false;
    }
}

/* A failure TLS itself reported: a handshake or a certificate refused. */
static bool transport_tls_refused(CURLcode result)
{
    switch (result) {
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
    case CURLE_SSL_INVALIDCERTSTATUS:
        return true;
    default:
        return false;
    }
}

static bool fetch_sync_request(Engine *engine, const char *url, DBuffer *body,
                               long *status, char **effective_url,
                               const char *request_method, const char *request_data,
                               const char *request_content_type,
                               CURLcode *transport, const char *extra_header,
                               const char *extra_value, size_t max_body,
                               long timeout_limit_ms)
{
    dbuf_init(body);
    char *path = file_from_url(url);
    if (!is_http_url(url)) {
        if (request_method && d_ieq(request_method, "post")) {
            free(path);
            if (status) *status = 400;
            return false;
        }
        size_t length = 0;
        char *data = d_read_file(path, &length);
        free(path);
        if (!data) { if (status) *status = 404; return false; }
        if (max_body && length > max_body) {
            free(data);
            if (status) *status = 413;
            return false;
        }
        dbuf_append(body, data, length);
        free(data);
        if (status) *status = 200;
        if (effective_url) *effective_url = d_strdup(url);
        return true;
    }
    free(path);
    /* A script or module fetched while scripts load is part of
       the settle budget, which is a hard cap. Each used to get the whole cap
       as its own timeout and was fetched even after the cap had passed, so a
       page with a long chain of blocking scripts ran far past it: X settled
       in 13 s against a 5 s cap. Give each what is left, and nothing once it
       is spent. */
    long timeout_ms = timeout_limit_ms > 0 ? timeout_limit_ms : (long)engine->cap_ms;
    if (engine->in_script_phase && engine->cap_ms) {
        uint64_t elapsed = clock_ms() - engine->started;
        if (elapsed >= engine->cap_ms) {
            engine->cap_hit = true;
            return false;
        }
        timeout_ms = (long)(engine->cap_ms - elapsed);
    }
    /* A blocking fetch is a transfer like any other, so it waits for a slot
       under the fetch limit too, keeping the network moving meanwhile. Only
       in the script phase: before it nothing else is in flight. */
    if (engine->in_script_phase && engine->max_fetches && engine->multi &&
        requests_attached(engine) >= engine->max_fetches) {
        ++engine->fetch_slots_reserved;
        while (requests_attached(engine) >= engine->max_fetches) {
            uint64_t elapsed = clock_ms() - engine->started;
            if (engine->cap_ms && elapsed >= engine->cap_ms) {
                --engine->fetch_slots_reserved;
                engine->cap_hit = true;
                return false;
            }
            curl_multi_poll(engine->multi, NULL, 0, 10, NULL);
            process_network(engine);
        }
        --engine->fetch_slots_reserved;
        if (engine->cap_ms) timeout_ms = (long)(engine->cap_ms - (clock_ms() - engine->started));
        if (timeout_ms < 1) timeout_ms = 1;
    }
    CURL *easy = curl_easy_init();
    if (!easy) return false;
    SyncHeaders sync_headers = {0};
    bool cross_site = engine->source_url && !same_site_url(url, engine->source_url);
    bool manual_cookies = cross_site;
    curl_easy_setopt(easy, CURLOPT_URL, url);
    /* A provider key is sent as a custom header. Do not forward it through a
       redirect to a different endpoint or host. */
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION,
                     extra_header && *extra_header ? 0L : 1L);
    LimitedBody limited = {body, max_body, false};
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION,
                     max_body ? curl_write_limited : curl_write);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, max_body ? (void *)&limited : (void *)body);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, sync_header_callback);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &sync_headers);
    configure_curl_common(engine, easy, engine->source_url == url ? NULL : engine->source_url);
    if (manual_cookies) {
        curl_easy_setopt(easy, CURLOPT_SHARE, NULL);
        curl_easy_setopt(easy, CURLOPT_COOKIEFILE, NULL);
    }
    const AuthCredential *credential = auth_credential_for(engine, url);
    bool sent_auth = false;
    if (credential) {
        curl_easy_setopt(easy, CURLOPT_HTTPAUTH,
                         (long)(CURLAUTH_BASIC | CURLAUTH_DIGEST));
        curl_easy_setopt(easy, CURLOPT_USERNAME, credential->user);
        curl_easy_setopt(easy, CURLOPT_PASSWORD, credential->password);
        sent_auth = true;
    }
    bool document_request = d_eq(engine->source_url, url) &&
                            (!request_method || d_ieq(request_method, "GET"));
    /* Only the page itself reports bytes. A sub-resource fetched later is
       part of the script phase and has its own band. */
    if (document_request && engine->progress) {
        curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, curl_transfer_progress);
        curl_easy_setopt(easy, CURLOPT_XFERINFODATA, engine);
    }
    struct curl_slist *provider_headers = NULL;
    if (extra_header && *extra_header && extra_value && *extra_value) {
        provider_headers = curl_slist_append(provider_headers, "Accept: application/json");
        char *header_line = d_cat3(extra_header, ": ", extra_value);
        provider_headers = curl_slist_append(provider_headers, header_line);
        free(header_line);
    }
    struct curl_slist *content_headers = NULL;
    if (request_content_type && *request_content_type &&
        !strpbrk(request_content_type, "\r\n"))
        curl_header_append(&content_headers, "Content-Type", request_content_type);
    if (manual_cookies) {
        char *allowed = cookie_request_string_for_url(engine, url, false);
        if (allowed && *allowed) {
            char *line = d_cat2("Cookie: ", allowed);
            struct curl_slist *updated = curl_slist_append(content_headers, line);
            if (updated) content_headers = updated;
            free(line);
        }
        free(allowed);
    }
    struct curl_slist *headers = default_request_headers(
        document_request ? NULL : engine->source_url, provider_headers, document_request);
    for (const struct curl_slist *item = content_headers; item; item = item->next) {
        struct curl_slist *updated = curl_slist_append(headers, item->data);
        if (updated) headers = updated;
    }
    curl_slist_free_all(content_headers);
    curl_slist_free_all(provider_headers);
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, connection_timeout_ms(engine));
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, timeout_ms);
    if (request_method && d_ieq(request_method, "post")) {
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, request_data ? request_data : "");
        if (request_data)
            curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                             (curl_off_t)(engine->request_data_length
                                              ? engine->request_data_length
                                              : strlen(request_data)));
    }
    note_fetch_started(requests_attached(engine) + 1);
    CURLcode result = curl_easy_perform(easy);
    if (limited.exceeded) result = CURLE_WRITE_ERROR;
    long code = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
    if (effective_url) {
        char *final_url = NULL;
        curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &final_url);
        *effective_url = final_url ? d_strdup(final_url) : d_strdup(url);
    }
    const char *cookie_url = effective_url && *effective_url ? *effective_url : url;
    record_cookie_headers(engine, &sync_headers.set_cookies, cookie_url, manual_cookies);
    if (code == 401 && sync_headers.www_authenticate && !sent_auth)
        note_auth_challenge(engine, url, sync_headers.www_authenticate);
    header_vec_free(&sync_headers.set_cookies);
    curl_slist_free_all(headers);
    curl_easy_cleanup(easy);
    free(engine->www_authenticate);
    engine->www_authenticate = sync_headers.www_authenticate;
    if (status) *status = code;
    if (transport) *transport = result;
    return result == CURLE_OK;
}

static bool fetch_sync(Engine *engine, const char *url, DBuffer *body,
                       long *status, char **effective_url)
{
    return fetch_sync_request(engine, url, body, status, effective_url, NULL, NULL, NULL, NULL, NULL, NULL, 0, 0);
}

static void search_html_escape(DBuffer *out, const char *text, bool attribute)
{
    for (const char *p = text ? text : ""; *p; ++p) {
        if (*p == '&') dbuf_puts(out, "&amp;");
        else if (*p == '<') dbuf_puts(out, "&lt;");
        else if (*p == '>') dbuf_puts(out, "&gt;");
        else if (*p == '"' && attribute) dbuf_puts(out, "&quot;");
        else if (*p == '\'' && attribute) dbuf_puts(out, "&#39;");
        else dbuf_append(out, p, 1);
    }
}

static char *search_plain_text(const char *text)
{
    DBuffer out;
    dbuf_init(&out);
    bool in_tag = false;
    bool pending_space = false;
    for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; ++p) {
        if (*p == '<') { in_tag = true; continue; }
        if (in_tag) { if (*p == '>') in_tag = false; continue; }
        if (*p == 0xc2 && p[1] == 0xa0) { ++p; pending_space = out.length > 0; continue; }
        if (*p <= ' ') { pending_space = out.length > 0; continue; }
        if (pending_space && out.length) dbuf_puts(&out, " ");
        pending_space = false;
        dbuf_append(&out, (const char *)p, 1);
    }
    char *result = dbuf_take(&out);
    char *trimmed = d_trim(result);
    free(result);
    return trimmed;
}

static JSValue search_json_path(JSContext *ctx, JSValueConst root, const char *path)
{
    JSValue current = JS_DupValue(ctx, root);
    char *copy = d_strdup(path ? path : "");
    char *part = copy;
    while (part && *part) {
        char *dot = strchr(part, '.');
        if (dot) *dot = '\0';
        JSValue next = JS_GetPropertyStr(ctx, current, part);
        JS_FreeValue(ctx, current);
        current = next;
        part = dot ? dot + 1 : NULL;
    }
    free(copy);
    return current;
}

static char *search_json_field(JSContext *ctx, JSValueConst object, const char *key)
{
    JSValue value = JS_GetPropertyStr(ctx, object, key ? key : "");
    const char *text = JS_IsUndefined(value) || JS_IsNull(value) ? NULL : JS_ToCString(ctx, value);
    char *copy = text ? d_strdup(text) : d_strdup("");
    if (text) JS_FreeCString(ctx, text);
    JS_FreeValue(ctx, value);
    return copy;
}

static bool search_json_to_html(const char *json, size_t length, const DEngineRequest *request,
                                DBuffer *html)
{
    JSRuntime *runtime = JS_NewRuntime();
    if (!runtime) return false;
    JSContext *ctx = JS_NewContext(runtime);
    if (!ctx) { JS_FreeRuntime(runtime); return false; }
    JSValue root = JS_ParseJSON(ctx, json, length, "<search-response>");
    bool ok = !JS_IsException(root);
    JSValue results = ok ? search_json_path(ctx, root, request->search_results_path) : JS_UNDEFINED;
    if (ok && !JS_IsArray(results)) ok = false;
    dbuf_puts(html, "<!doctype html><html><body><main><h1>Search results</h1>");
    for (uint32_t i = 0; ok && i < 100; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, results, i);
        if (JS_IsUndefined(item)) { JS_FreeValue(ctx, item); break; }
        char *title = search_json_field(ctx, item, request->search_title_field);
        char *url = search_json_field(ctx, item, request->search_url_field);
        char *raw_snippet = search_json_field(ctx, item, request->search_snippet_field);
        char *snippet = search_plain_text(raw_snippet);
        if ((d_starts(url, "https://") || d_starts(url, "http://")) && *title) {
            dbuf_puts(html, "<article class=\"result\"><h2><a href=\"");
            search_html_escape(html, url, true);
            dbuf_puts(html, "\">"); search_html_escape(html, title, false);
            dbuf_puts(html, "</a></h2><p>"); search_html_escape(html, snippet, false);
            dbuf_puts(html, "</p></article>");
        }
        free(title); free(url); free(raw_snippet); free(snippet); JS_FreeValue(ctx, item);
    }
    dbuf_puts(html, "</main></body></html>");
    JS_FreeValue(ctx, results);
    JS_FreeValue(ctx, root);
    JS_FreeContext(ctx);
    JS_FreeRuntime(runtime);
    return ok;
}

static char *search_json_error_code(const char *json, size_t length, char **detail_out)
{
    if (detail_out) *detail_out = NULL;
    JSRuntime *runtime = JS_NewRuntime();
    if (!runtime) return NULL;
    JSContext *ctx = JS_NewContext(runtime);
    if (!ctx) { JS_FreeRuntime(runtime); return NULL; }
    JSValue root = JS_ParseJSON(ctx, json, length, "<search-error>");
    char *code = NULL;
    if (!JS_IsException(root)) {
        JSValue error = JS_GetPropertyStr(ctx, root, "error");
        char *value = search_json_field(ctx, error, "code");
        if (*value) code = value;
        else free(value);
        value = search_json_field(ctx, error, "detail");
        if (*value && detail_out) *detail_out = value;
        else free(value);
        JS_FreeValue(ctx, error);
        JS_FreeValue(ctx, root);
    } else JS_FreeValue(ctx, root);
    JS_FreeContext(ctx);
    JS_FreeRuntime(runtime);
    return code;
}

static void request_vec_push(RequestVec *vec, Request *request)
{
    d_vec_reserve((void **)&vec->items, &vec->capacity, vec->length,
                  sizeof(*vec->items), vec->length + 1);
    vec->items[vec->length++] = request;
}

static void timer_vec_push(TimerVec *vec, Timer timer)
{
    d_vec_reserve((void **)&vec->items, &vec->capacity, vec->length,
                  sizeof(*vec->items), vec->length + 1);
    vec->items[vec->length++] = timer;
}

static void listener_vec_push(ListenerVec *vec, Listener listener)
{
    d_vec_reserve((void **)&vec->items, &vec->capacity, vec->length,
                  sizeof(*vec->items), vec->length + 1);
    vec->items[vec->length++] = listener;
}

static void value_vec_push(ValueVec *vec, JSValue value)
{
    d_vec_reserve((void **)&vec->items, &vec->capacity, vec->length,
                  sizeof(*vec->items), vec->length + 1);
    vec->items[vec->length++] = value;
}

static void note_exception(Engine *engine, const char *where)
{
    if (!JS_HasException(engine->context)) return;
    ++engine->script_errors;
    JSValue exception = JS_GetException(engine->context);
    char *message = js_string(engine->context, exception);
    note("script error [%s]: %s\n", where, message);
    JSValue stack_value = JS_GetPropertyStr(engine->context, exception, "stack");
    char *stack = js_string(engine->context, stack_value);
    if (*stack && !d_eq(stack, message)) note("script stack [%s]: %s\n", where, stack);
    free(stack);
    JS_FreeValue(engine->context, stack_value);
    free(message);
    JS_FreeValue(engine->context, exception);
}

static void execute_jobs(Engine *engine)
{
    JSContext *job_context = NULL;
    while (JS_IsJobPending(engine->runtime)) {
        if (JS_ExecutePendingJob(engine->runtime, &job_context) < 0) note_exception(engine, "promise");
        if (clock_ms() - engine->started >= engine->cap_ms) break;
    }
}

static int interrupt_handler(JSContext *ctx, void *opaque)
{
    (void)ctx;
    Engine *engine = opaque;
    if (clock_ms() - engine->started >= engine->cap_ms) {
        engine->cap_hit = true;
        return 1;
    }
    return 0;
}

static JSValue make_promise(Engine *engine, JSValue *resolve, JSValue *reject)
{
    JSValue functions[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(engine->context, functions);
    *resolve = functions[0];
    *reject = functions[1];
    return promise;
}

static void free_request(Engine *engine, Request *request)
{
    if (request->easy) {
        curl_multi_remove_handle(engine->multi, request->easy);
        curl_easy_cleanup(request->easy);
    }
    curl_slist_free_all(request->headers);
    curl_slist_free_all(request->wire_headers);
    header_vec_free(&request->response_headers);
    free(request->url);
    free(request->method);
    if (request->request_data) {
        if (request->request_data_length)
            memset(request->request_data, 0, request->request_data_length);
        free(request->request_data);
    }
    free(request->effective_url);
    free(request->status_text);
    dbuf_free(&request->body);
    if (!JS_IsUndefined(request->resolve)) JS_FreeValue(engine->context, request->resolve);
    if (!JS_IsUndefined(request->reject)) JS_FreeValue(engine->context, request->reject);
    if (!JS_IsUndefined(request->signal)) JS_FreeValue(engine->context, request->signal);
    free(request);
}

static bool attach_request_handle(Engine *engine, Request *request)
{
    /* Counted before this request has a handle, on every path here: new,
       retried or dequeued. A new request is not in the list yet, so counting
       after attaching would miss it. */
    uint64_t attached = requests_attached(engine);
    if (engine->max_fetches && attached + engine->fetch_slots_reserved >= engine->max_fetches) {
        request->queued = true;
        return true;
    }
    request->queued = false;
    request->easy = curl_easy_init();
    if (!request->easy) return false;
    header_vec_clear(&request->response_headers);
    free(request->effective_url);
    request->effective_url = NULL;
    curl_easy_setopt(request->easy, CURLOPT_URL, request->url);
    curl_easy_setopt(request->easy, CURLOPT_FOLLOWLOCATION,
                     request->redirect_mode == REDIRECT_FOLLOW ? 1L : 0L);
    curl_easy_setopt(request->easy, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(request->easy, CURLOPT_WRITEDATA, &request->body);
    curl_easy_setopt(request->easy, CURLOPT_PRIVATE, request);
    const char *referer = request->omit_referrer ? NULL : engine->source_url;
    configure_curl_common(engine, request->easy, referer);
    if (request->omit_referrer) curl_easy_setopt(request->easy, CURLOPT_AUTOREFERER, 0L);
    const AuthCredential *credential = request->credentials_omit ? NULL
                                           : auth_credential_for(engine, request->url);
    request->sent_auth = credential != NULL;
    if (credential) {
        curl_easy_setopt(request->easy, CURLOPT_HTTPAUTH,
                         (long)(CURLAUTH_BASIC | CURLAUTH_DIGEST));
        curl_easy_setopt(request->easy, CURLOPT_USERNAME, credential->user);
        curl_easy_setopt(request->easy, CURLOPT_PASSWORD, credential->password);
    }
    bool suppress_cookies = request->credentials_omit ||
        (request->credentials_same_origin &&
         !same_origin_url(request->url, engine->source_url));
    bool cross_site = engine->source_url && !same_site_url(request->url, engine->source_url);
    bool manual_cookies = cross_site && !suppress_cookies;
    request->cookies_manual = manual_cookies;
    request->store_cookies = !suppress_cookies;
    if (suppress_cookies || manual_cookies) {
        curl_easy_setopt(request->easy, CURLOPT_SHARE, NULL);
        curl_easy_setopt(request->easy, CURLOPT_COOKIEFILE, NULL);
    }
    curl_easy_setopt(request->easy, CURLOPT_HEADERFUNCTION, response_header_callback);
    curl_easy_setopt(request->easy, CURLOPT_HEADERDATA, request);
    curl_slist_free_all(request->wire_headers);
    request->wire_headers = default_request_headers(referer, request->headers, false);
    if (manual_cookies) {
        char *allowed = cookie_request_string_for_url(engine, request->url, false);
        if (allowed && *allowed) {
            char *line = d_cat2("Cookie: ", allowed);
            struct curl_slist *updated = curl_slist_append(request->wire_headers, line);
            if (updated) request->wire_headers = updated;
            free(line);
        }
        free(allowed);
    }
    curl_easy_setopt(request->easy, CURLOPT_HTTPHEADER, request->wire_headers);
    curl_easy_setopt(request->easy, CURLOPT_CONNECTTIMEOUT_MS, connection_timeout_ms(engine));
    if (request->method && !d_ieq(request->method, "GET")) {
        if (d_ieq(request->method, "POST")) {
            curl_easy_setopt(request->easy, CURLOPT_POST, 1L);
            curl_easy_setopt(request->easy, CURLOPT_POSTFIELDS,
                             request->request_data ? request->request_data : "");
            if (request->request_data)
                curl_easy_setopt(request->easy, CURLOPT_POSTFIELDSIZE_LARGE,
                                 (curl_off_t)request->request_data_length);
        } else {
            curl_easy_setopt(request->easy, CURLOPT_CUSTOMREQUEST, request->method);
            if (request->request_data) {
                curl_easy_setopt(request->easy, CURLOPT_POSTFIELDS, request->request_data);
                curl_easy_setopt(request->easy, CURLOPT_POSTFIELDSIZE_LARGE,
                                 (curl_off_t)request->request_data_length);
            }
        }
    }
    if (curl_multi_add_handle(engine->multi, request->easy) != CURLM_OK) {
        curl_easy_cleanup(request->easy);
        request->easy = NULL;
        return false;
    }
    note_fetch_started(attached + 1);
    return true;
}

/* Transfers the multi handle holds right now. A request's easy handle exists
   exactly while its transfer is attached. */
static uint64_t requests_attached(const Engine *engine)
{
    uint64_t attached = 0;
    for (size_t i = 0; i < engine->requests.length; ++i)
        if (engine->requests.items[i]->easy) ++attached;
    return attached;
}

static Request *start_request(Engine *engine, RequestKind kind, const char *url,
                              const char *method, const char *request_data,
                              size_t request_data_length, struct curl_slist *headers,
                              bool credentials_omit, bool credentials_same_origin,
                              bool omit_referrer, RedirectMode redirect_mode, JSValue signal)
{
    Request *request = d_xcalloc(1, sizeof(*request));
    request->kind = kind;
    request->engine = engine;
    request->url = d_strdup(url);
    request->method = d_strdup(method && *method ? method : "GET");
    if (request_data) {
        request->request_data = d_xmalloc(request_data_length + 1);
        if (request_data_length) memcpy(request->request_data, request_data, request_data_length);
        request->request_data[request_data_length] = '\0';
        request->request_data_length = request_data_length;
    }
    request->headers = headers;
    request->resolve = JS_UNDEFINED;
    request->reject = JS_UNDEFINED;
    request->signal = signal;
    request->credentials_omit = credentials_omit;
    request->credentials_same_origin = credentials_same_origin;
    request->omit_referrer = omit_referrer;
    request->store_cookies = true;
    request->redirect_mode = redirect_mode;
    dbuf_init(&request->body);
    if (!attach_request_handle(engine, request)) { free_request(engine, request); return NULL; }
    request_vec_push(&engine->requests, request);
    return request;
}

static JSValue response_text(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    Engine *engine = JS_GetContextOpaque(ctx);
    JSValue body = JS_GetPropertyStr(ctx, self, "_body");
    char *text = js_string(ctx, body);
    JS_FreeValue(ctx, body);
    JSValue resolve = JS_UNDEFINED, reject = JS_UNDEFINED;
    JSValue promise = make_promise(engine, &resolve, &reject);
    JS_FreeValue(ctx, reject);
    JSValue value = js_str(ctx, text);
    JSValue result = JS_Call(ctx, resolve, JS_UNDEFINED, 1, &value);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, resolve);
    free(text);
    return promise;
}

static JSValue response_json(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    Engine *engine = JS_GetContextOpaque(ctx);
    JSValue body = JS_GetPropertyStr(ctx, self, "_body");
    char *text = js_string(ctx, body);
    JS_FreeValue(ctx, body);
    JSValue parsed = JS_ParseJSON(ctx, text, strlen(text), "distill-response.json");
    free(text);
    if (JS_IsException(parsed)) return parsed;
    JSValue resolve = JS_UNDEFINED, reject = JS_UNDEFINED;
    JSValue promise = make_promise(engine, &resolve, &reject);
    JS_FreeValue(ctx, reject);
    JSValue result = JS_Call(ctx, resolve, JS_UNDEFINED, 1, &parsed);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, parsed);
    JS_FreeValue(ctx, resolve);
    return promise;
}

static JSValue response_header_get(JSContext *ctx, JSValueConst this_val, int argc,
                                    JSValueConst *argv)
{
    if (argc < 1) return JS_NULL;
    char *needle = js_string(ctx, argv[0]);
    JSValue items = JS_GetPropertyStr(ctx, this_val, "_items");
    int64_t length = json_array_length_for_context(ctx, items);
    DBuffer value;
    dbuf_init(&value);
    bool found = false;
    for (int64_t i = 0; i < length; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, items, (uint32_t)i);
        JSValue name_value = JS_GetPropertyStr(ctx, item, "name");
        JSValue item_value = JS_GetPropertyStr(ctx, item, "value");
        char *name = js_string(ctx, name_value);
        if (d_ieq(name, needle)) {
            char *text = js_string(ctx, item_value);
            if (found) dbuf_puts(&value, ", ");
            dbuf_puts(&value, text);
            found = true;
            free(text);
        }
        free(name);
        JS_FreeValue(ctx, name_value);
        JS_FreeValue(ctx, item_value);
        JS_FreeValue(ctx, item);
    }
    JS_FreeValue(ctx, items);
    free(needle);
    if (!found) {
        dbuf_free(&value);
        return JS_NULL;
    }
    char *text = dbuf_take(&value);
    JSValue result = js_str(ctx, text);
    free(text);
    return result;
}

static JSValue response_header_has(JSContext *ctx, JSValueConst this_val, int argc,
                                   JSValueConst *argv)
{
    if (argc < 1) return JS_FALSE;
    char *needle = js_string(ctx, argv[0]);
    JSValue items = JS_GetPropertyStr(ctx, this_val, "_items");
    int64_t length = json_array_length_for_context(ctx, items);
    bool found = false;
    for (int64_t i = 0; i < length && !found; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, items, (uint32_t)i);
        JSValue name_value = JS_GetPropertyStr(ctx, item, "name");
        char *name = js_string(ctx, name_value);
        found = d_ieq(name, needle);
        free(name);
        JS_FreeValue(ctx, name_value);
        JS_FreeValue(ctx, item);
    }
    JS_FreeValue(ctx, items);
    free(needle);
    return JS_NewBool(ctx, found);
}

static JSValue response_header_for_each(JSContext *ctx, JSValueConst this_val, int argc,
                                        JSValueConst *argv)
{
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    JSValue items = JS_GetPropertyStr(ctx, this_val, "_items");
    int64_t length = json_array_length_for_context(ctx, items);
    for (int64_t i = 0; i < length; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, items, (uint32_t)i);
        JSValue name_value = JS_GetPropertyStr(ctx, item, "name");
        JSValue item_value = JS_GetPropertyStr(ctx, item, "value");
        JSValue args[3] = {
            JS_DupValue(ctx, item_value),
            JS_DupValue(ctx, name_value),
            JS_DupValue(ctx, this_val)
        };
        JSValue result = JS_Call(ctx, argv[0], argc > 1 ? argv[1] : JS_UNDEFINED, 3, args);
        for (size_t j = 0; j < 3; ++j) JS_FreeValue(ctx, args[j]);
        JS_FreeValue(ctx, name_value);
        JS_FreeValue(ctx, item_value);
        JS_FreeValue(ctx, item);
        if (JS_IsException(result)) {
            JS_FreeValue(ctx, items);
            return result;
        }
        JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, items);
    return JS_UNDEFINED;
}

static JSValue response_header_entries(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    JSValue items = JS_GetPropertyStr(ctx, this_val, "_items");
    int64_t length = json_array_length_for_context(ctx, items);
    JSValue result = JS_NewArray(ctx);
    for (int64_t i = 0; i < length; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, items, (uint32_t)i);
        JSValue name = JS_GetPropertyStr(ctx, item, "name");
        JSValue value = JS_GetPropertyStr(ctx, item, "value");
        JSValue pair = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, pair, 0, name);
        JS_SetPropertyUint32(ctx, pair, 1, value);
        JS_SetPropertyUint32(ctx, result, (uint32_t)i, pair);
        JS_FreeValue(ctx, item);
    }
    JS_FreeValue(ctx, items);
    return result;
}

static JSValue response_header_keys(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    JSValue items = JS_GetPropertyStr(ctx, this_val, "_items");
    int64_t length = json_array_length_for_context(ctx, items);
    JSValue result = JS_NewArray(ctx);
    for (int64_t i = 0; i < length; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, items, (uint32_t)i);
        JSValue name = JS_GetPropertyStr(ctx, item, "name");
        JS_SetPropertyUint32(ctx, result, (uint32_t)i, name);
        JS_FreeValue(ctx, item);
    }
    JS_FreeValue(ctx, items);
    return result;
}

static JSValue response_header_values(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    JSValue items = JS_GetPropertyStr(ctx, this_val, "_items");
    int64_t length = json_array_length_for_context(ctx, items);
    JSValue result = JS_NewArray(ctx);
    for (int64_t i = 0; i < length; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, items, (uint32_t)i);
        JSValue value = JS_GetPropertyStr(ctx, item, "value");
        JS_SetPropertyUint32(ctx, result, (uint32_t)i, value);
        JS_FreeValue(ctx, item);
    }
    JS_FreeValue(ctx, items);
    return result;
}

static bool forbidden_request_header(const char *name)
{
    char *lower = d_lower(name);
    const char *forbidden[] = {
        "connection", "content-length", "cookie", "host", "origin",
        "referer", "user-agent", "accept-encoding", "access-control-request-headers",
        "access-control-request-method", "proxy-", "sec-"
    };
    for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); ++i) {
        if (forbidden[i][strlen(forbidden[i]) - 1] == '-') {
            if (d_starts(lower, forbidden[i])) { free(lower); return true; }
        } else if (d_ieq(lower, forbidden[i])) {
            free(lower);
            return true;
        }
    }
    free(lower);
    return false;
}

static void append_page_header(struct curl_slist **headers, const char *name,
                               const char *value)
{
    if (!name || !*name || !value || forbidden_request_header(name) ||
        strpbrk(name, "\r\n") || strpbrk(value, "\r\n")) return;
    DBuffer line;
    dbuf_init(&line);
    dbuf_printf(&line, "%s: %s", name, value);
    struct curl_slist *updated = curl_slist_append(*headers, line.data);
    dbuf_free(&line);
    if (updated) *headers = updated;
}

static struct curl_slist *page_headers_from_js(JSContext *ctx, JSValueConst value)
{
    const char *source =
        "(function(h){if(h==null)return [];"
        "if(Array.isArray(h))return h.map(p=>[p[0],p[1]]);"
        "if(typeof h.forEach==='function'){var a=[];h.forEach((v,k)=>a.push([k,v]));return a;}"
        "return Object.keys(h).map(k=>[k,h[k]]);})";
    JSValue converter = JS_Eval(ctx, source, strlen(source), "distill-fetch-headers.js",
                                JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(converter)) {
        JS_FreeValue(ctx, converter);
        return NULL;
    }
    JSValue pairs = JS_Call(ctx, converter, JS_UNDEFINED, 1, &value);
    JS_FreeValue(ctx, converter);
    if (JS_IsException(pairs)) {
        JS_FreeValue(ctx, pairs);
        return NULL;
    }
    int64_t length = 0;
    JS_GetLength(ctx, pairs, &length);
    struct curl_slist *headers = NULL;
    for (int64_t i = 0; i < length; ++i) {
        JSValue pair = JS_GetPropertyUint32(ctx, pairs, (uint32_t)i);
        JSValue name_value = JS_GetPropertyUint32(ctx, pair, 0);
        JSValue header_value = JS_GetPropertyUint32(ctx, pair, 1);
        char *name = js_string(ctx, name_value);
        char *text = js_string(ctx, header_value);
        append_page_header(&headers, name, text);
        free(name); free(text);
        JS_FreeValue(ctx, name_value);
        JS_FreeValue(ctx, header_value);
        JS_FreeValue(ctx, pair);
    }
    JS_FreeValue(ctx, pairs);
    return headers;
}

static JSValue make_response(Engine *engine, Request *request)
{
    JSContext *ctx = engine->context;
    JSValue response = JS_NewObject(ctx);
    const char *response_url = request->effective_url && *request->effective_url
                                   ? request->effective_url : request->url;
    JS_SetPropertyStr(ctx, response, "ok", JS_NewBool(ctx, request->status >= 200 && request->status < 300));
    JS_SetPropertyStr(ctx, response, "status", JS_NewInt32(ctx, (int32_t)request->status));
    JS_SetPropertyStr(ctx, response, "url", js_str(ctx, response_url));
    JS_SetPropertyStr(ctx, response, "statusText",
                      js_str(ctx, request->status_text ? request->status_text : ""));
    JS_SetPropertyStr(ctx, response, "_body", js_strn(ctx, request->body.data, request->body.length));
    JS_SetPropertyStr(ctx, response, "_bodyBytes",
                      JS_NewArrayBufferCopy(ctx,
                          (const uint8_t *)(request->body.data ? request->body.data : ""),
                          request->body.length));
    JS_SetPropertyStr(ctx, response, "text", JS_NewCFunction(ctx, response_text, "text", 0));
    JS_SetPropertyStr(ctx, response, "json", JS_NewCFunction(ctx, response_json, "json", 0));
    JS_SetPropertyStr(ctx, response, "redirected", JS_NewBool(ctx, !d_eq(response_url, request->url)));
    JS_SetPropertyStr(ctx, response, "type", js_str(ctx, "basic"));
    JSValue headers = JS_NewObject(ctx);
    JSValue items = JS_NewArray(ctx);
    for (size_t i = 0; i < request->response_headers.length; ++i) {
        JSValue item = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, item, "name", js_str(ctx, request->response_headers.items[i].name));
        JS_SetPropertyStr(ctx, item, "value", js_str(ctx, request->response_headers.items[i].value));
        JS_SetPropertyUint32(ctx, items, (uint32_t)i, item);
    }
    JS_SetPropertyStr(ctx, headers, "_items", items);
    JS_SetPropertyStr(ctx, headers, "get", JS_NewCFunction(ctx, response_header_get, "get", 1));
    JS_SetPropertyStr(ctx, headers, "has", JS_NewCFunction(ctx, response_header_has, "has", 1));
    JS_SetPropertyStr(ctx, headers, "forEach", JS_NewCFunction(ctx, response_header_for_each, "forEach", 1));
    JS_SetPropertyStr(ctx, headers, "entries", JS_NewCFunction(ctx, response_header_entries, "entries", 0));
    JS_SetPropertyStr(ctx, headers, "keys", JS_NewCFunction(ctx, response_header_keys, "keys", 0));
    JS_SetPropertyStr(ctx, headers, "values", JS_NewCFunction(ctx, response_header_values, "values", 0));
    JS_SetPropertyStr(ctx, response, "headers", headers);
    return response;
}

static char *fetch_body_bytes(JSContext *ctx, JSValueConst value, size_t *length)
{
    int64_t count = 0;
    if (JS_GetLength(ctx, value, &count) < 0 || count < 0 ||
        count > 64 * 1024 * 1024)
        return NULL;
    char *data = d_xmalloc((size_t)count + 1);
    for (int64_t i = 0; i < count; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, value, (uint32_t)i);
        int32_t byte = 0;
        JS_ToInt32(ctx, &byte, item);
        JS_FreeValue(ctx, item);
        data[i] = (char)(byte & 0xff);
    }
    data[count] = '\0';
    *length = (size_t)count;
    return data;
}

static void reject_fetch(Engine *engine, Request *request, const char *message)
{
    if (JS_IsUndefined(request->reject)) return;
    JSValue error = JS_NewError(engine->context);
    JS_SetPropertyStr(engine->context, error, "message",
                      js_str(engine->context, message ? message : "Failed to fetch"));
    JSValue result = JS_Call(engine->context, request->reject, JS_UNDEFINED, 1, &error);
    if (JS_IsException(result)) note_exception(engine, "fetch reject");
    JS_FreeValue(engine->context, result);
    JS_FreeValue(engine->context, error);
    JS_FreeValue(engine->context, request->reject);
    JS_FreeValue(engine->context, request->resolve);
    request->reject = JS_UNDEFINED;
    request->resolve = JS_UNDEFINED;
}

static JSValue fetch_callback(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)this_val;
    Engine *engine = JS_GetContextOpaque(ctx);
    char *relative = argc ? js_string(ctx, argv[0]) : d_strdup(engine->source_url);
    char *url = resolve_url(engine->base_url, relative);
    free(relative);
    JSValue functions[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, functions);
    char *method = d_strdup("GET");
    char *request_data = NULL;
    size_t request_data_length = 0;
    struct curl_slist *headers = NULL;
    char *credentials = d_strdup("same-origin");
    char *redirect = d_strdup("follow");
    bool omit_referrer = false;
    JSValue signal = JS_UNDEFINED;
    if (argc > 1 && JS_IsObject(argv[1])) {
        JSValue options = argv[1];
        JSValue method_value = JS_GetPropertyStr(ctx, options, "method");
        if (!JS_IsUndefined(method_value) && !JS_IsNull(method_value)) {
            free(method);
            method = js_string(ctx, method_value);
        }
        if (!*method) { free(method); method = d_strdup("GET"); }
        JS_FreeValue(ctx, method_value);

        JSValue headers_value = JS_GetPropertyStr(ctx, options, "headers");
        if (!JS_IsUndefined(headers_value) && !JS_IsNull(headers_value))
            headers = page_headers_from_js(ctx, headers_value);
        JS_FreeValue(ctx, headers_value);

        JSValue credentials_value = JS_GetPropertyStr(ctx, options, "credentials");
        if (!JS_IsUndefined(credentials_value) && !JS_IsNull(credentials_value)) {
            char *value = js_string(ctx, credentials_value);
            if (*value) { free(credentials); credentials = value; }
            else free(value);
        }
        JS_FreeValue(ctx, credentials_value);

        JSValue redirect_value = JS_GetPropertyStr(ctx, options, "redirect");
        if (!JS_IsUndefined(redirect_value) && !JS_IsNull(redirect_value)) {
            char *value = js_string(ctx, redirect_value);
            if (*value) { free(redirect); redirect = value; }
            else free(value);
        }
        JS_FreeValue(ctx, redirect_value);

        JSValue signal_value = JS_GetPropertyStr(ctx, options, "signal");
        if (!JS_IsUndefined(signal_value) && !JS_IsNull(signal_value))
            signal = JS_DupValue(ctx, signal_value);
        JS_FreeValue(ctx, signal_value);

        JSValue omit_value = JS_GetPropertyStr(ctx, options, "omitReferrer");
        if (!JS_IsUndefined(omit_value) && !JS_IsNull(omit_value))
            omit_referrer = JS_ToBool(ctx, omit_value) > 0;
        JS_FreeValue(ctx, omit_value);

        JSValue has_body_value = JS_GetPropertyStr(ctx, options, "__hasBody");
        bool has_body = JS_ToBool(ctx, has_body_value) > 0;
        JS_FreeValue(ctx, has_body_value);
        if (has_body) {
            JSValue text_value = JS_GetPropertyStr(ctx, options, "__bodyText");
            if (!JS_IsUndefined(text_value) && !JS_IsNull(text_value)) {
                request_data = js_bytes(ctx, text_value, &request_data_length);
            }
            JS_FreeValue(ctx, text_value);
            if (!request_data) {
                JSValue bytes_value = JS_GetPropertyStr(ctx, options, "__bodyBytes");
                if (!JS_IsUndefined(bytes_value) && !JS_IsNull(bytes_value))
                    request_data = fetch_body_bytes(ctx, bytes_value, &request_data_length);
                JS_FreeValue(ctx, bytes_value);
            }
            if (!request_data) {
                request_data = d_xmalloc(1);
                request_data[0] = '\0';
                request_data_length = 0;
            }
        }
    }

    bool omit = d_eq(credentials, "omit");
    bool same_origin = !omit && !d_eq(credentials, "include");
    RedirectMode redirect_mode = REDIRECT_FOLLOW;
    if (d_eq(redirect, "manual")) redirect_mode = REDIRECT_MANUAL;
    else if (d_eq(redirect, "error")) redirect_mode = REDIRECT_ERROR;

    bool pre_aborted = false;
    if (!JS_IsUndefined(signal)) {
        JSValue aborted = JS_GetPropertyStr(ctx, signal, "aborted");
        pre_aborted = JS_ToBool(ctx, aborted) > 0;
        JS_FreeValue(ctx, aborted);
    }
    if (pre_aborted) {
        JSValue reason = JS_GetPropertyStr(ctx, signal, "reason");
        if (JS_IsUndefined(reason) || JS_IsNull(reason)) {
            JS_FreeValue(ctx, reason);
            reason = JS_NewError(ctx);
            JS_SetPropertyStr(ctx, reason, "message",
                              js_str(ctx, "The operation was aborted"));
        }
        JSValue result = JS_Call(ctx, functions[1], JS_UNDEFINED, 1, &reason);
        if (JS_IsException(result)) note_exception(engine, "fetch reject");
        JS_FreeValue(ctx, result);
        JS_FreeValue(ctx, reason);
        JS_FreeValue(ctx, functions[0]);
        JS_FreeValue(ctx, functions[1]);
        JS_FreeValue(ctx, signal);
        curl_slist_free_all(headers);
        free(method); free(request_data); free(credentials); free(redirect); free(url);
        return promise;
    }

    Request *request = start_request(engine, REQUEST_FETCH, url, method, request_data,
                                     request_data_length, headers, omit, same_origin,
                                     omit_referrer, redirect_mode, signal);
    free(method);
    free(request_data);
    free(credentials);
    free(redirect);
    free(url);
    if (!request) {
        JSValue error = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, error, "message", js_str(ctx, "Failed to start fetch"));
        JSValue result = JS_Call(ctx, functions[1], JS_UNDEFINED, 1, &error);
        JS_FreeValue(ctx, result);
        JS_FreeValue(ctx, error);
        JS_FreeValue(ctx, functions[0]);
        JS_FreeValue(ctx, functions[1]);
        return promise;
    }
    request->resolve = functions[0];
    request->reject = functions[1];
    return promise;
}

static JSValue timer_callback(JSContext *ctx, JSValueConst this_val, int argc,
                              JSValueConst *argv, int magic)
{
    (void)this_val;
    Engine *engine = JS_GetContextOpaque(ctx);
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
    int32_t delay = 0;
    if (argc > 1) JS_ToInt32(ctx, &delay, argv[1]);
    if (delay < 0) delay = 0;
    Timer timer = {
        .id = engine->next_timer++,
        .due = clock_ms() + (uint64_t)delay,
        .interval = magic ? (delay > 0 ? delay : 1) : 0,
        .callback = JS_DupValue(ctx, argv[0]),
        .argument = argc > 2 ? JS_DupValue(ctx, argv[2]) : JS_UNDEFINED,
        .cancelled = false,
        .recurring = false
    };
    timer_vec_push(&engine->timers, timer);
    return JS_NewInt64(ctx, (int64_t)timer.id);
}

static JSValue clear_timer_callback(JSContext *ctx, JSValueConst this_val, int argc,
                                     JSValueConst *argv, int magic)
{
    (void)this_val; (void)magic;
    Engine *engine = JS_GetContextOpaque(ctx);
    if (argc) {
        int64_t id = 0;
        JS_ToInt64(ctx, &id, argv[0]);
        for (size_t i = 0; i < engine->timers.length; ++i) {
            if (engine->timers.items[i].id == (uint64_t)id) engine->timers.items[i].cancelled = true;
        }
    }
    return JS_UNDEFINED;
}

static JSValue request_animation_frame(JSContext *ctx, JSValueConst this_val, int argc,
                                        JSValueConst *argv)
{
    (void)this_val;
    Engine *engine = JS_GetContextOpaque(ctx);
    if (!argc || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
    Timer timer = {
        .id = engine->next_timer++,
        .due = clock_ms() + 16,
        .interval = 0,
        .callback = JS_DupValue(ctx, argv[0]),
        .argument = JS_NewFloat64(ctx, (double)(clock_ms() - engine->started)),
        .cancelled = false,
        .recurring = false
    };
    timer_vec_push(&engine->timers, timer);
    return JS_NewInt64(ctx, (int64_t)timer.id);
}

static JSValue console_callback(JSContext *ctx, JSValueConst this_val, int argc,
                                JSValueConst *argv, int magic)
{
    (void)this_val; (void)magic;
    fputs("distill console", stderr);
    for (int i = 0; i < argc; ++i) {
        char *arg = js_string(ctx, argv[i]);
        note(" %s", arg);
        if (JS_IsObject(argv[i])) {
            JSValue stack_value = JS_GetPropertyStr(ctx, argv[i], "stack");
            char *stack = js_string(ctx, stack_value);
            if (*stack) note("\n  stack: %s", stack);
            free(stack);
            JS_FreeValue(ctx, stack_value);
        }
        free(arg);
    }
    fputc('\n', stderr);
    return JS_UNDEFINED;
}

static void run_timers(Engine *engine)
{
    uint64_t now = clock_ms();
    size_t initial_length = engine->timers.length;
    for (size_t i = 0; i < initial_length; ++i) {
        Timer *timer = &engine->timers.items[i];
        if (timer->cancelled || timer->due > now) continue;
        JSValue argument = JS_DupValue(engine->context, timer->argument);
        JSValue result = JS_Call(engine->context, timer->callback, JS_UNDEFINED, 1, &argument);
        if (JS_IsException(result)) note_exception(engine, "timer");
        JS_FreeValue(engine->context, result);
        JS_FreeValue(engine->context, argument);
        if (timer->interval && !timer->cancelled) timer->due = now + (uint64_t)timer->interval;
        else timer->cancelled = true;
    }
    for (size_t i = initial_length; i < engine->timers.length; ++i) {
        for (size_t j = 0; j < initial_length; ++j) {
            if (!engine->timers.items[j].cancelled &&
                JS_IsStrictEqual(engine->context, engine->timers.items[i].callback,
                                 engine->timers.items[j].callback)) {
                engine->timers.items[i].recurring = true;
                break;
            }
        }
    }
    size_t write = 0;
    for (size_t i = 0; i < engine->timers.length; ++i) {
        Timer *timer = &engine->timers.items[i];
        if (timer->cancelled) {
            JS_FreeValue(engine->context, timer->callback);
            JS_FreeValue(engine->context, timer->argument);
        } else {
            engine->timers.items[write++] = *timer;
        }
    }
    engine->timers.length = write;
}

#define DISTILL_RESPONSE_JSON_BYTES (256u * 1024u)
#define DISTILL_RESPONSE_MAX 32u
#define DISTILL_RESPONSE_PARAGRAPHS_MAX 256u
#define DISTILL_RESPONSE_TEXT_MAX 16384u

static const char *response_header_value(const Request *request, const char *name)
{
    for (size_t i = 0; i < request->response_headers.length; ++i)
        if (d_ieq(request->response_headers.items[i].name, name))
            return request->response_headers.items[i].value;
    return NULL;
}

static char *redact_url_for_diagnostics(const char *url)
{
    if (!url) return d_strdup("");
    const char *cut = strpbrk(url, "?#");
    size_t length = cut ? (size_t)(cut - url) : strlen(url);
    char *out = d_strndup(url, length);
    char *scheme = strstr(out, "://");
    if (scheme) {
        char *authority = scheme + 3;
        char *at = strchr(authority, '@');
        char *slash = strchr(authority, '/');
        if (at && (!slash || at < slash)) memmove(authority, at + 1, strlen(at + 1) + 1);
    }
    return out;
}

static bool same_origin_url(const char *a, const char *b)
{
    if (!a || !b) return false;
    const char *as = strstr(a, "://"), *bs = strstr(b, "://");
    if (!as || !bs) return false;
    size_t al = (size_t)(as - a), bl = (size_t)(bs - b);
    if (al != bl || d_ncasecmp(a, b, al) != 0) return false;
    const char *ah = as + 3, *bh = bs + 3;
    size_t ahl = strcspn(ah, "/?#"), bhl = strcspn(bh, "/?#");
    return ahl == bhl && d_ncasecmp(ah, bh, ahl) == 0;
}

static char *site_host_of(const char *url)
{
    char *host = url_cookie_domain(url);
    char *lower = d_lower(host);
    free(host);
    bool numeric = strchr(lower, ':') != NULL;
    if (!numeric) {
        numeric = strchr(lower, '.') != NULL;
        for (const char *p = lower; *p; ++p)
            if (!((*p >= '0' && *p <= '9') || *p == '.')) { numeric = false; break; }
    }
    if (numeric) return lower;
    const char *last = strrchr(lower, '.');
    if (!last) return lower;
    const char *previous = last;
    while (previous > lower && previous[-1] != '.') --previous;
    char *site = d_strdup(previous);
    free(lower);
    return site;
}

static bool same_site_url(const char *a, const char *b)
{
    if (!a || !b) return false;
    const char *as = strstr(a, "://"), *bs = strstr(b, "://");
    if (!as || !bs) return false;
    size_t al = (size_t)(as - a), bl = (size_t)(bs - b);
    if (al != bl || d_ncasecmp(a, b, al) != 0) return false;
    char *ah = site_host_of(a), *bh = site_host_of(b);
    bool same = d_eq(ah, bh);
    free(ah);
    free(bh);
    return same;
}

static void free_response_record(ResponseRecord *record)
{
    if (!record) return;
    free(record->identity);
    free(record->url);
    free(record->adapter);
    free(record->version);
    free(record->title);
    free(record->byline);
    for (size_t i = 0; i < record->paragraph_count; ++i) free(record->paragraphs[i]);
    free(record->paragraphs);
    free(record->content_type);
    *record = (ResponseRecord){0};
}

static char *response_json_string(Engine *engine, JSValueConst object, const char *name,
                                  bool required)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    if (JS_IsUndefined(value) || JS_IsNull(value)) {
        JS_FreeValue(engine->context, value);
        return required ? NULL : d_strdup("");
    }
    if (!JS_IsString(value)) {
        JS_FreeValue(engine->context, value);
        return required ? NULL : d_strdup("");
    }
    char *raw = js_string(engine->context, value);
    JS_FreeValue(engine->context, value);
    char *text = d_trim(raw);
    free(raw);
    if ((required && !*text) || strlen(text) > DISTILL_RESPONSE_TEXT_MAX) {
        free(text);
        return NULL;
    }
    return text;
}

/* The first response adapter: an article record with a title and an array of
   paragraph strings. Unknown fields are ignored; a partial or differently
   typed record is left to the application. */
static bool response_article_adapter(Engine *engine, JSValueConst parsed,
                                     ResponseRecord *record)
{
    if (!JS_IsObject(parsed) || JS_IsArray(parsed)) return false;
    char *title = response_json_string(engine, parsed, "title", true);
    if (!title) return false;
    char *byline = response_json_string(engine, parsed, "byline", false);
    if (!byline) { free(title); return false; }
    JSValue paragraphs = JS_GetPropertyStr(engine->context, parsed, "paragraphs");
    if (!JS_IsArray(paragraphs)) {
        JS_FreeValue(engine->context, paragraphs);
        free(title); free(byline);
        return false;
    }
    int64_t count = json_array_length_for_context(engine->context, paragraphs);
    if (count <= 0 || count > (int64_t)DISTILL_RESPONSE_PARAGRAPHS_MAX) {
        JS_FreeValue(engine->context, paragraphs);
        free(title); free(byline);
        return false;
    }
    char **items = d_xcalloc((size_t)count, sizeof(*items));
    bool ok = true;
    for (int64_t i = 0; i < count && ok; ++i) {
        JSValue value = JS_GetPropertyUint32(engine->context, paragraphs, (uint32_t)i);
        if (!JS_IsString(value)) {
            ok = false;
            JS_FreeValue(engine->context, value);
            break;
        }
        char *raw = js_string(engine->context, value);
        JS_FreeValue(engine->context, value);
        char *text = d_trim(raw);
        free(raw);
        if (!*text || strlen(text) > DISTILL_RESPONSE_TEXT_MAX) {
            free(text);
            ok = false;
            break;
        }
        items[i] = text;
    }
    JS_FreeValue(engine->context, paragraphs);
    if (!ok) {
        for (int64_t i = 0; i < count; ++i) free(items[i]);
        free(items);
        free(title); free(byline);
        return false;
    }
    record->adapter = d_strdup("article-json");
    record->version = d_strdup("1");
    record->title = title;
    record->byline = byline;
    record->paragraphs = items;
    record->paragraph_count = (size_t)count;
    return true;
}

/* Inspect a completed fetch response before its promise resolves. The body is
   read as-is; nothing is consumed, rewritten or logged. */
static void observe_json_response(Engine *engine, Request *request)
{
    if (!engine || !request || request->kind != REQUEST_FETCH) return;
    if (request->status < 200 || request->status >= 300) return;
    if (!request->body.data || !request->body.length ||
        request->body.length > DISTILL_RESPONSE_JSON_BYTES) return;
    const char *content_type = response_header_value(request, "content-type");
    if (!content_type) return;
    char *lower_type = d_lower(content_type);
    bool json = d_contains(lower_type, "application/json") ||
                d_contains(lower_type, "+json") ||
                d_contains(lower_type, "text/json");
    free(lower_type);
    if (!json) return;
    const char *effective = request->effective_url && *request->effective_url
                                ? request->effective_url : request->url;
    if (!same_origin_url(effective, engine->source_url)) return;
    for (size_t i = 0; i < engine->response_count; ++i)
        if (d_eq(engine->responses[i].identity, effective)) return;
    ++engine->response_json_seen;
    if (engine->response_count >= DISTILL_RESPONSE_MAX) return;
    JSValue parsed = JS_ParseJSON(engine->context, request->body.data,
                                  request->body.length, "distill-response-observe.json");
    if (JS_IsException(parsed)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        return;
    }
    ResponseRecord record = {0};
    if (!response_article_adapter(engine, parsed, &record)) {
        JS_FreeValue(engine->context, parsed);
        return;
    }
    JS_FreeValue(engine->context, parsed);
    record.identity = d_strdup(effective);
    record.url = redact_url_for_diagnostics(effective);
    record.status = request->status;
    record.content_type = d_trim(content_type);
    record.bytes = request->body.length;
    d_vec_reserve((void **)&engine->responses, &engine->response_capacity,
                  engine->response_count, sizeof(*engine->responses),
                  engine->response_count + 1);
    engine->responses[engine->response_count++] = record;
}

static void finish_request(Engine *engine, Request *request)
{
    if (request->status == 401 && !request->sent_auth && !request->credentials_omit) {
        const char *challenge = response_header_value(request, "www-authenticate");
        if (challenge) note_auth_challenge(engine, request->url, challenge);
    }
    if (request->kind == REQUEST_ASYNC_SCRIPT) {
        if (engine->async_pending > 0) --engine->async_pending;
    } else {
        if (request->store_cookies) {
            const char *cookie_url = request->effective_url && *request->effective_url
                                         ? request->effective_url : request->url;
            record_cookie_headers(engine, &request->response_headers, cookie_url,
                                  request->cookies_manual);
        }
        observe_json_response(engine, request);
        if (request->redirect_mode == REDIRECT_ERROR &&
            request->status >= 300 && request->status < 400) {
            reject_fetch(engine, request, "Failed to fetch: redirect not allowed");
        } else if (!JS_IsUndefined(request->resolve)) {
            JSValue response = make_response(engine, request);
            JSValue result = JS_Call(engine->context, request->resolve, JS_UNDEFINED, 1, &response);
            if (JS_IsException(result)) note_exception(engine, "fetch resolve");
            JS_FreeValue(engine->context, result);
            JS_FreeValue(engine->context, response);
            JS_FreeValue(engine->context, request->resolve);
            JS_FreeValue(engine->context, request->reject);
            request->resolve = JS_UNDEFINED;
            request->reject = JS_UNDEFINED;
        }
    }
    if (request->easy) {
        curl_easy_cleanup(request->easy);
        request->easy = NULL;
    }
}

static void process_network(Engine *engine)
{
    if (!engine->multi) return;
    for (size_t i = 0; i < engine->requests.length; ++i) {
        Request *request = engine->requests.items[i];
        if (request->completed || JS_IsUndefined(request->signal)) continue;
        JSValue aborted = JS_GetPropertyStr(engine->context, request->signal, "aborted");
        bool is_aborted = JS_ToBool(engine->context, aborted) > 0;
        JS_FreeValue(engine->context, aborted);
        if (!is_aborted) continue;
        if (request->easy) {
            curl_multi_remove_handle(engine->multi, request->easy);
            curl_easy_cleanup(request->easy);
            request->easy = NULL;
        }
        request->queued = false;
        request->completed = true;
        reject_fetch(engine, request, "The operation was aborted");
    }
    int running = 0;
    curl_multi_perform(engine->multi, &running);
    int messages = 0;
    CURLMsg *message = NULL;
    while ((message = curl_multi_info_read(engine->multi, &messages)) != NULL) {
        if (message->msg != CURLMSG_DONE) continue;
        Request *request = NULL;
        curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &request);
        if (!request) continue;
        curl_easy_getinfo(message->easy_handle, CURLINFO_RESPONSE_CODE, &request->status);
        char *effective_url = NULL;
        curl_easy_getinfo(message->easy_handle, CURLINFO_EFFECTIVE_URL, &effective_url);
        free(request->effective_url);
        request->effective_url = effective_url ? d_strdup(effective_url) : d_strdup(request->url);
        curl_multi_remove_handle(engine->multi, message->easy_handle);
        CURLcode result = message->data.result;
        curl_easy_cleanup(request->easy);
        request->easy = NULL;
        if ((result != CURLE_OK || request->status == 0) && request->attempts < 2) {
            ++request->attempts;
            dbuf_free(&request->body);
            dbuf_init(&request->body);
            request->status = 0;
            if (attach_request_handle(engine, request)) continue;
        }
        request->completed = true;
        finish_request(engine, request);
    }
    /* Slots freed above go to waiting requests, in the order they were made. */
    for (size_t i = 0; i < engine->requests.length; ++i) {
        Request *request = engine->requests.items[i];
        if (!request->queued || request->completed) continue;
        if (engine->max_fetches &&
            requests_attached(engine) + engine->fetch_slots_reserved >= engine->max_fetches) break;
        if (!attach_request_handle(engine, request)) {
            request->queued = false;
            request->completed = true;
            finish_request(engine, request);
        }
    }
}

/* A module specifier resolves against the URL of the module that imported
   it, not against the page. A bundle at /assets/app.js importing
   './chunk.js' must reach /assets/chunk.js; resolving against the page URL
   instead sends the request to the site's HTML fallback, which then fails to
   compile with a bare syntax error at the first '<'. The base name is only
   usable when it is a real URL: top-level inline modules are evaluated under
   a placeholder name and still resolve against the document base. */
static char *module_normalize(JSContext *ctx, const char *base_name,
                              const char *name, void *opaque)
{
    Engine *engine = opaque;
    const char *base = (base_name && is_http_url(base_name)) ? base_name
                                                             : engine->base_url;
    char *url = resolve_url(base, name);
    char *out = js_malloc(ctx, strlen(url) + 1);
    if (out) strcpy(out, url);
    free(url);
    return out;
}

/* Servers answer an unknown path with an HTML error page or a single-page
   application fallback. Compiling that as JavaScript reports only
   "unexpected token '<'", which hides the real cause, so the condition is
   detected and reported by name instead. */
static bool looks_like_html(const char *data, size_t length)
{
    static const char *marks[] = {"<!doctype", "<html", "<?xml", "<head", "<body"};
    size_t i = 0;
    while (i < length && (unsigned char)data[i] <= ' ') ++i;
    if (i >= length || data[i] != '<') return false;
    for (size_t m = 0; m < sizeof(marks) / sizeof(*marks); ++m) {
        size_t n = strlen(marks[m]);
        if (length - i < n) continue;
        size_t k = 0;
        while (k < n) {
            char c = data[i + k];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != marks[m][k]) break;
            ++k;
        }
        if (k == n) return true;
    }
    return false;
}

static JSModuleDef *module_loader(JSContext *ctx, const char *name, void *opaque)
{
    Engine *engine = opaque;
    DBuffer body;
    long status = 0;
    if (!fetch_sync(engine, name, &body, &status, NULL)) {
        dbuf_free(&body);
        JS_ThrowReferenceError(ctx, "module not found: %s", name);
        return NULL;
    }
    if (status >= 400) {
        dbuf_free(&body);
        JS_ThrowReferenceError(ctx, "module request failed with HTTP %d: %s",
                               (int)status, name);
        return NULL;
    }
    if (looks_like_html(body.data, body.length)) {
        dbuf_free(&body);
        JS_ThrowReferenceError(ctx, "module request returned HTML, not JavaScript: %s",
                               name);
        return NULL;
    }
    JSValue value = JS_Eval(ctx, body.data, body.length, name,
                            JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    dbuf_free(&body);
    if (JS_IsException(value)) return NULL;
    JSModuleDef *module = JS_VALUE_GET_PTR(value);
    JS_FreeValue(ctx, value);
    return module;
}

static void dispatch_host_event(Engine *engine, const char *kind, const char *type)
{
    JSValue dispatch = JS_GetPropertyStr(engine->context, engine->global, "__dispatch");
    JSValue args[2] = {js_str(engine->context, kind), js_str(engine->context, type)};
    JSValue result = JS_Call(engine->context, dispatch, JS_UNDEFINED, 2, args);
    if (JS_IsException(result)) note_exception(engine, "event dispatch");
    JS_FreeValue(engine->context, result);
    JS_FreeValue(engine->context, args[0]);
    JS_FreeValue(engine->context, args[1]);
    JS_FreeValue(engine->context, dispatch);
}

/* LinkeDOM's CSS parser constructs an Intl.NumberFormat when it loads. */
static const char INTL_JS[] =
    "globalThis.Intl = { getCanonicalLocales(locales) { if (locales == null) return []; return (Array.isArray(locales) ? locales : [locales]).map(String); }, "
    "Locale: class { constructor(locale) { this.baseName=String(locale || 'en-US'); this.language=this.baseName.split('-')[0]; } toString() { return this.baseName; } maximize() { return this; } }, "
    "NumberFormat: class { constructor(locales, options) { this.locales=locales; this.options=options || {}; } format(value) { return String(value); } formatToParts(value) { return [{type:'integer', value:String(value)}]; } resolvedOptions() { return {locale:'en-US', numberingSystem:'latn'}; } }, "
    "DateTimeFormat: class { constructor(locales, options) { this.locales=locales; this.options=options || {}; } format(value) { return new Date(value == null ? Date.now() : value).toISOString(); } formatToParts(value) { return [{type:'literal', value:this.format(value)}]; } resolvedOptions() { return {locale:'en-US', calendar:'gregory', numberingSystem:'latn', timeZone:'UTC'}; } }, "
    "PluralRules: class { select(value) { return Number(value) === 1 ? 'one' : 'other'; } resolvedOptions() { return {locale:'en-US', type:'cardinal', pluralCategories:['one','other']}; } }, "
    "RelativeTimeFormat: class { format(value, unit) { return String(value) + ' ' + String(unit); } resolvedOptions() { return {locale:'en-US', numeric:'always', style:'long'}; } }, "
    "ListFormat: class { format(values) { return Array.from(values || []).join(', '); } }, "
    "Collator: class { compare(a, b) { return String(a).localeCompare(String(b)); } }, "
    "Segmenter: class { segment(value) { return Array.from(String(value), segment => ({segment})); } }, "
    "DisplayNames: class { of(value) { return String(value); } } };";

/* The whole shim exceeds ISO C's guaranteed string literal length. The host
   joins these strings before evaluating the script. */
static const char *const HOST_JS[] = {
"globalThis.__listeners = {window: Object.create(null), document: Object.create(null)};",
"globalThis.__add = function(kind, type, callback, options) {",
"  if (typeof callback !== 'function' && !(callback && typeof callback.handleEvent === 'function')) return;",
"  const list = (globalThis.__listeners[kind][type] ||= []);",
"  const capture = typeof options === 'boolean' ? options : !!(options && options.capture);",
"  if (list.some(item => item.callback === callback && item.capture === capture)) return;",
"  list.push({callback, once: !!(options && options.once), capture});",
"};",
"globalThis.__remove = function(kind, type, callback, options) {",
"  const list = globalThis.__listeners[kind][type];",
"  if (!list) return;",
"  const capture = typeof options === 'boolean' ? options : !!(options && options.capture);",
"  globalThis.__listeners[kind][type] = list.filter(item => item.callback !== callback || item.capture !== capture);",
"};",
"globalThis.__makeEvent = function(type, init) {",
"  const event = {type: String(type), bubbles: false, cancelable: false, defaultPrevented: false, target: null, currentTarget: null, timeStamp: (typeof performance !== 'undefined' ? performance.now() : Date.now()), __immediateStopped: false};",
"  if (init && typeof init === 'object') { for (const key of Object.keys(init)) { if (key !== 'type') event[key] = init[key]; } }",
"  event.preventDefault = function() { if (this.cancelable) this.defaultPrevented = true; };",
"  event.stopPropagation = function() { this.__stopped = true; };",
"  event.stopImmediatePropagation = function() { this.__stopped = true; this.__immediateStopped = true; };",
"  return event;",
"};",
"globalThis.__dispatchEvent = function(kind, event, phase) {",
"  if (typeof event === 'string') event = __makeEvent(event);",
"  if (!event || !event.type) return true;",
"  const current = kind === 'window' ? window : document;",
"  if (!event.target) event.target = current;",
"  event.currentTarget = current;",
"  if (typeof event.preventDefault !== 'function') event.preventDefault = function() { event.defaultPrevented = true; };",
"  if (typeof event.stopPropagation !== 'function') event.stopPropagation = function() {};",
"  if (typeof event.stopImmediatePropagation !== 'function') event.stopImmediatePropagation = function() {};",
"  const list = (globalThis.__listeners[kind][event.type] || []).slice();",
"  for (const item of list) {",
"    if (phase === 'capture' && !item.capture) continue;",
"    if (phase === 'bubble' && item.capture) continue;",
"    if (item.once) __remove(kind, event.type, item.callback, item.capture);",
"    try {",
"      if (typeof item.callback === 'function') item.callback.call(event.target, event);",
"      else item.callback.handleEvent(event);",
"    } catch (error) { setTimeout(() => { throw error; }, 0); }",
"    if (event.__immediateStopped) break;",
"  }",
"  return !event.defaultPrevented;",
"};",
"globalThis.__dispatch = function(kind, type, init) { return __dispatchEvent(kind, __makeEvent(type, init)); };",
"globalThis.__setWindow = function(name, value) { Object.defineProperty(window, name, {value, writable:true, configurable:true}); };",
"globalThis.Element = window.Element; globalThis.Node = window.Node; globalThis.Event = window.Event; globalThis.HTMLAnchorElement = window.HTMLAnchorElement; globalThis.HTMLImageElement = window.HTMLImageElement; globalThis.HTMLFormElement = window.HTMLFormElement;",
"__setWindow('addEventListener', (type, callback, options) => __add('window', type, callback, options));",
"__setWindow('removeEventListener', (type, callback, options) => __remove('window', type, callback, options));",
"__setWindow('dispatchEvent', event => __dispatchEvent('window', event));",
"__setWindow('window', window); __setWindow('document', document);",
"__setWindow('self', window); globalThis.self = window;",
"globalThis.__distillViewport = {width: 1280, height: 1024};",
"globalThis.__distillMediaQueries = [];",
"globalThis.__distillMediaMatch = function(query) {",
"  const raw = String(query == null ? '' : query).trim().toLowerCase();",
"  if (!raw) return true;",
"  const parts = raw.split(',').map(part => part.trim()).filter(Boolean);",
"  if (!parts.length) return true;",
"  const vw = __distillViewport.width, vh = __distillViewport.height;",
"  const number = function(text) {",
"    const match = /^(-?\\d+(?:\\.\\d+)?)(px|em|rem)?$/.exec(String(text == null ? '' : text).trim());",
"    if (!match) return NaN;",
"    const value = Number(match[1]);",
"    return (match[2] === 'em' || match[2] === 'rem') ? value * 16 : value;",
"  };",
"  const resolution = function(text) {",
"    const match = /^(-?\\d+(?:\\.\\d+)?)(dppx|x|dpi)?$/.exec(String(text == null ? '' : text).trim());",
"    if (!match) return NaN;",
"    const value = Number(match[1]);",
"    return match[2] === 'dpi' ? value / 96 : value;",
"  };",
"  const evaluate = function(part) {",
"    let text = part.trim();",
"    let negate = false;",
"    if (text.indexOf('not ') === 0) { negate = true; text = text.slice(4).trim(); }",
"    if (text.indexOf('only ') === 0) text = text.slice(5).trim();",
"    if (text === 'all' || text === 'screen') return !negate;",
"    if (text === 'print') return negate;",
"    let ok = true;",
"    for (let feature of text.split(/\\s+and\\s+/)) {",
"      feature = feature.trim();",
"      if (!feature || feature === 'all' || feature === 'screen') continue;",
"      if (feature === 'print') { ok = false; continue; }",
"      const match = /^\\(\\s*([a-z-]+)\\s*(?::\\s*([^)]+))?\\s*\\)$/.exec(feature);",
"      if (!match) { ok = false; continue; }",
"      const name = match[1], value = match[2] == null ? null : match[2].trim();",
"      if (name === 'min-width' || name === 'min-device-width') ok = ok && vw >= number(value);",
"      else if (name === 'max-width' || name === 'max-device-width') ok = ok && vw <= number(value);",
"      else if (name === 'width' || name === 'device-width') ok = ok && vw === number(value);",
"      else if (name === 'min-height' || name === 'min-device-height') ok = ok && vh >= number(value);",
"      else if (name === 'max-height' || name === 'max-device-height') ok = ok && vh <= number(value);",
"      else if (name === 'height' || name === 'device-height') ok = ok && vh === number(value);",
"      else if (name === 'orientation') ok = ok && (value === 'portrait' ? vh >= vw : value === 'landscape' ? vw > vh : false);",
"      else if (name === 'prefers-color-scheme') ok = ok && (value === 'dark' ? false : value === 'light' ? true : false);",
"      else if (name === 'prefers-reduced-motion') ok = ok && (value === 'reduce' ? false : value === 'no-preference' ? true : false);",
"      else if (name === 'prefers-contrast') ok = ok && (value === 'no-preference' || value === 'more' || value === 'less');",
"      else if (name === 'hover') ok = ok && value === 'hover';",
"      else if (name === 'pointer') ok = ok && value === 'fine';",
"      else if (name === 'color' || name === 'monochrome' || name === 'grid') ok = ok && true;",
"      else if (name === 'min-resolution') ok = ok && 1 >= resolution(value);",
"      else if (name === 'max-resolution') ok = ok && 1 <= resolution(value);",
"      else if (name === 'resolution') ok = ok && 1 === resolution(value);",
"      else if (name === 'aspect-ratio' || name === 'min-aspect-ratio' || name === 'max-aspect-ratio') {",
"        const pair = String(value || '1/1').split('/');",
"        const target = Number(pair[0]) / Number(pair[1] || 1);",
"        const actual = vh > 0 ? vw / vh : 0;",
"        if (name === 'aspect-ratio') ok = ok && Math.abs(actual - target) < 0.01;",
"        else if (name === 'min-aspect-ratio') ok = ok && actual >= target - 0.0001;",
"        else ok = ok && actual <= target + 0.0001;",
"      } else ok = false;",
"    }",
"    return negate ? !ok : ok;",
"  };",
"  return parts.some(evaluate);",
"};",
"globalThis.__distillUpdateMedia = function() {",
"  for (const mql of __distillMediaQueries.slice()) {",
"    const matches = __distillMediaMatch(mql.media);",
"    if (matches === mql.matches) continue;",
"    mql.matches = matches;",
"    const event = {type: 'change', media: mql.media, matches, target: mql, currentTarget: mql};",
"    if (typeof mql.onchange === 'function') { try { mql.onchange.call(mql, event); } catch (error) {} }",
"    mql.__notify(event);",
"  }",
"};",
"globalThis.__distillSetViewport = function(width, height) {",
"  width = Math.max(0, Number(width) || 0);",
"  height = Math.max(0, Number(height) || 0);",
"  if (width === __distillViewport.width && height === __distillViewport.height) return;",
"  __distillViewport.width = width;",
"  __distillViewport.height = height;",
"  if (globalThis.screen) { screen.width = width; screen.height = height; }",
"  if (globalThis.visualViewport) { visualViewport.width = width; visualViewport.height = height; }",
"  if (globalThis.__distillComputedCache) __distillComputedCache.clear();",
"  __distillUpdateMedia();",
"  __dispatchEvent('window', __makeEvent('resize'));",
"  if (globalThis.__distillUpdateIntersections) __distillUpdateIntersections();",
"  if (globalThis.__distillUpdateResizeObservers) __distillUpdateResizeObservers();",
"};",
"Object.defineProperty(window, 'innerWidth', {get() { return __distillViewport.width; }, configurable: true});",
"Object.defineProperty(window, 'innerHeight', {get() { return __distillViewport.height; }, configurable: true});",
"Object.defineProperty(window, 'outerWidth', {get() { return __distillViewport.width; }, configurable: true});",
"Object.defineProperty(window, 'outerHeight', {get() { return __distillViewport.height; }, configurable: true});",
"__setWindow('resizeTo', (width, height) => __distillSetViewport(Number(width), Number(height)));",
"__setWindow('resizeBy', (dx, dy) => __distillSetViewport(__distillViewport.width + (Number(dx) || 0), __distillViewport.height + (Number(dy) || 0)));",
"__setWindow('setTimeout', setTimeout); __setWindow('clearTimeout', clearTimeout); __setWindow('setInterval', setInterval); __setWindow('clearInterval', clearInterval);",
"globalThis.requestIdleCallback = callback => setTimeout(() => callback({didTimeout:false, timeRemaining:() => 50}), 1); globalThis.cancelIdleCallback = id => clearTimeout(id); __setWindow('requestIdleCallback', requestIdleCallback); __setWindow('cancelIdleCallback', cancelIdleCallback);",
"__setWindow('requestAnimationFrame', requestAnimationFrame); __setWindow('console', console);",
"if (typeof requestAnimationFrame !== 'function') globalThis.requestAnimationFrame = callback => setTimeout(callback, 16); __setWindow('requestAnimationFrame', requestAnimationFrame);",
"globalThis.__distillScroll = {x:0, y:0};",
"globalThis.__distillScrollUpdate = function(x, y) {",
"  x = Math.max(0, Number(x) || 0);",
"  y = Math.max(0, Number(y) || 0);",
"  if (x === __distillScroll.x && y === __distillScroll.y) return;",
"  __distillScroll.x = x;",
"  __distillScroll.y = y;",
"  __dispatch('window', 'scroll');",
"  if (globalThis.__distillUpdateIntersections) __distillUpdateIntersections();",
"};",
"globalThis.__distillScrollBy = function(x, y) { __distillScrollUpdate(__distillScroll.x + (Number(x)||0), __distillScroll.y + (Number(y)||0)); };",
"__setWindow('scrollTo', (x, y) => { if (typeof x === 'object' && x) __distillScrollUpdate(x.left ?? __distillScroll.x, x.top ?? __distillScroll.y); else __distillScrollUpdate(x, y); });",
"__setWindow('scroll', window.scrollTo);",
"__setWindow('scrollBy', (x, y) => { if (typeof x === 'object' && x) __distillScrollBy(x.left||0, x.top||0); else __distillScrollBy(x, y); });",
"Object.defineProperty(window, 'scrollX', {get(){ return __distillScroll.x; }, configurable:true});",
"Object.defineProperty(window, 'scrollY', {get(){ return __distillScroll.y; }, configurable:true});",
"Object.defineProperty(window, 'pageXOffset', {get(){ return __distillScroll.x; }, configurable:true});",
"Object.defineProperty(window, 'pageYOffset', {get(){ return __distillScroll.y; }, configurable:true});",
"globalThis.__distillElementScroll = new Map();",
"globalThis.__distillElementScrollX = new Map();",
"if (typeof Element !== 'undefined') {",
"  try {",
"    Object.defineProperty(Element.prototype, 'scrollTop', {",
"      get() { return (this === document.documentElement || this === document.body) ? __distillScroll.y : (__distillElementScroll.get(this) || 0); },",
"      set(value) {",
"        if (this === document.documentElement || this === document.body) { __distillScrollUpdate(__distillScroll.x, value); return; }",
"        const next = Math.max(0, Number(value) || 0);",
"        if ((__distillElementScroll.get(this) || 0) === next) return;",
"        __distillElementScroll.set(this, next);",
"        try { this.dispatchEvent(__makeEvent('scroll', {bubbles: false})); } catch (error) {}",
"        if (globalThis.__distillUpdateIntersections) __distillUpdateIntersections();",
"      },",
"      configurable: true",
"    });",
"    Object.defineProperty(Element.prototype, 'scrollLeft', {",
"      get() { return (this === document.documentElement || this === document.body) ? __distillScroll.x : (__distillElementScrollX.get(this) || 0); },",
"      set(value) {",
"        if (this === document.documentElement || this === document.body) { __distillScrollUpdate(value, __distillScroll.y); return; }",
"        const next = Math.max(0, Number(value) || 0);",
"        if ((__distillElementScrollX.get(this) || 0) === next) return;",
"        __distillElementScrollX.set(this, next);",
"        try { this.dispatchEvent(__makeEvent('scroll', {bubbles: false})); } catch (error) {}",
"        if (globalThis.__distillUpdateIntersections) __distillUpdateIntersections();",
"      },",
"      configurable: true",
"    });",
"  } catch (error) {}",
"}",
"if (typeof Element !== 'undefined') {",
"  try {",
"    Element.prototype.scrollIntoView = function(options) {",
"      const box = __distillBox(this);",
"      const height = __distillViewport.height;",
"      let target = __distillScroll.y;",
"      if (box.top < target) target = box.top;",
"      else if (box.bottom > target + height) target = box.bottom - height;",
"      __distillScrollUpdate(__distillScroll.x, Math.max(0, target));",
"    };",
"  } catch (error) {}",
"}",
"Object.defineProperty(document, 'addEventListener', {value: (type, callback, options) => __add('document', type, callback, options), configurable: true});",
"Object.defineProperty(document, 'removeEventListener', {value: (type, callback, options) => __remove('document', type, callback, options), configurable: true});",
"Object.defineProperty(document, 'dispatchEvent', {value: event => __dispatchEvent('document', event), configurable: true});",
"if (typeof Element !== 'undefined' && typeof Element.prototype.dispatchEvent === 'function') {",
"  const __distillElementDispatch = Element.prototype.dispatchEvent;",
"  try {",
"    Object.defineProperty(Element.prototype, 'dispatchEvent', {",
"      value: function(event) {",
"        if (event && event.bubbles !== false) {",
"          __dispatchEvent('window', event, 'capture');",
"          if (!event.__stopped && !event.__immediateStopped) __dispatchEvent('document', event, 'capture');",
"        }",
"        let result = true;",
"        if (!event || (!event.__stopped && !event.__immediateStopped))",
"          result = __distillElementDispatch.call(this, event);",
"        if (event && event.bubbles !== false && !event.__stopped && !event.__immediateStopped) {",
"          __dispatchEvent('document', event, 'bubble');",
"          if (!event.__stopped && !event.__immediateStopped) __dispatchEvent('window', event, 'bubble');",
"        }",
"        return result && !(event && event.defaultPrevented);",
"      },",
"      writable: true,",
"      configurable: true",
"    });",
"  } catch (error) {}",
"}",
"document.readyState = 'loading';",
"document.visibilityState = 'visible';",
"document.currentScript = null;",
"{ let written = ''; document.write = (...parts) => {"
"    if (document.currentScript) written += parts.map(String).join('');"
"  }; document.writeln = (...parts) => document.write(...parts, '\\n');"
"  globalThis.__distillFlushWrite = () => {"
"    const script = document.currentScript; document.currentScript = null;"
"    const html = written; written = '';"
"    if (html && script && script.parentNode) script.insertAdjacentHTML('afterend', html);"
"  }; }",
"globalThis.__distillContentPending = () => {"
"  const root = document.querySelector('main, [role=main]') || document;"
"  const pending = '[aria-busy=true], [data-ready=false], [role=progressbar]';"
"  const hidden = '[hidden], [aria-hidden=true], nav, footer, aside';"
"  if (root.matches?.(pending)) return !root.closest(hidden);"
"  const placeholders = /^(?:loading(?: content| products)?|please wait|waiting for content)[.\\s…]*$/i;"
"  if (Array.from(root.querySelectorAll(pending)).some(node => !node.closest(hidden))) return true;"
"  return Array.from(root.querySelectorAll('p, div, span, [role=status]')).some(node =>"
"    !node.firstElementChild && placeholders.test(node.textContent.trim()) && !node.closest(hidden));"
"};",
"Object.defineProperty(document, 'cookie', {get() { return __distillCookieGet(); }, set(value) { __distillCookieSet(String(value)); }, configurable:true});",
"globalThis.__distillStorageOrigin = (function() {",
"  const href = String(location.href || '');",
"  const at = href.indexOf('://');",
"  if (at < 0) return String(location.protocol || '') + String(location.host || '');",
"  const rest = href.slice(at + 3);",
"  const end = rest.search(/[/?#]/);",
"  return href.slice(0, at + 3) + (end < 0 ? rest : rest.slice(0, end));",
"})();",
"globalThis.__distillStorageOrigins = Object.create(null);",
"globalThis.__distillStorageData = Object.create(null);",
"if (typeof __distillStorageRead === 'function') {",
"  try {",
"    const initial = __distillStorageRead();",
"    if (initial) {",
"      const parsed = JSON.parse(initial);",
"      if (parsed && parsed.version === 1 && parsed.origins && typeof parsed.origins === 'object') {",
"        for (const origin of Object.keys(parsed.origins)) {",
"          if (parsed.origins[origin] && typeof parsed.origins[origin] === 'object') {",
"            const map = Object.create(null);",
"            for (const key of Object.keys(parsed.origins[origin])) map[key] = String(parsed.origins[origin][key]);",
"            __distillStorageOrigins[origin] = map;",
"          }",
"        }",
"      } else if (parsed && typeof parsed === 'object') {",
"        const map = Object.create(null);",
"        for (const key of Object.keys(parsed)) map[key] = String(parsed[key]);",
"        __distillStorageOrigins[__distillStorageOrigin] = map;",
"      }",
"    }",
"  } catch (error) {}",
"}",
"if (!__distillStorageOrigins[__distillStorageOrigin])",
"  __distillStorageOrigins[__distillStorageOrigin] = Object.create(null);",
"__distillStorageData = __distillStorageOrigins[__distillStorageOrigin];",
"globalThis.__distillStorageSerialize = function() { return JSON.stringify({version: 1, origins: __distillStorageOrigins}); };",
"globalThis.__distillMakeStorage = function(kind) {",
"  const data = kind === 'local' ? __distillStorageData : Object.create(null);",
"  const save = function() {",
"    if (kind === 'local' && typeof __distillStorageWrite === 'function') {",
"      try { __distillStorageWrite(__distillStorageSerialize()); } catch (error) {}",
"    }",
"  };",
"  const target = {",
"    getItem(key) { key = String(key); return Object.prototype.hasOwnProperty.call(data, key) ? data[key] : null; },",
"    setItem(key, value) { data[String(key)] = String(value); save(); },",
"    removeItem(key) { delete data[String(key)]; save(); },",
"    clear() { for (const key of Object.keys(data)) delete data[key]; save(); },",
"    key(index) { const keys = Object.keys(data); const at = Number(index); return at >= 0 && at < keys.length ? keys[at] : null; }",
"  };",
"  Object.defineProperty(target, 'length', {get() { return Object.keys(data).length; }});",
"  return new Proxy(target, {",
"    get(object, property, receiver) {",
"      if (property in object) return Reflect.get(object, property, receiver);",
"      if (typeof property === 'string' && Object.prototype.hasOwnProperty.call(data, property)) return data[property];",
"      return undefined;",
"    },",
"    set(object, property, value) {",
"      if (property in object) { object[property] = value; return true; }",
"      if (typeof property === 'string') { data[property] = String(value); save(); return true; }",
"      return true;",
"    },",
"    has(object, property) { return property in object || (typeof property === 'string' && Object.prototype.hasOwnProperty.call(data, property)); },",
"    deleteProperty(object, property) { if (typeof property === 'string') { delete data[property]; save(); } return true; },",
"    ownKeys(object) { return Object.keys(data); },",
"    getOwnPropertyDescriptor(object, property) {",
"      if (typeof property === 'string' && Object.prototype.hasOwnProperty.call(data, property)) {",
"        return {value: data[property], writable: true, enumerable: true, configurable: true};",
"      }",
"      return Reflect.getOwnPropertyDescriptor(object, property);",
"    }",
"  });",
"};",
"globalThis.localStorage = __distillMakeStorage('local');",
"globalThis.sessionStorage = __distillMakeStorage('session');",
"__setWindow('localStorage', localStorage);",
"__setWindow('sessionStorage', sessionStorage);",
"globalThis.navigator = window.navigator || {userAgent: '" DISTILL_USER_AGENT "', language: 'en-US', platform: 'Linux'};",
"Object.defineProperty(navigator, 'userAgent', {value:'" DISTILL_USER_AGENT "', configurable:true}); if (!navigator.language) navigator.language = 'en-US'; __setWindow('navigator', navigator);",
"globalThis.screen = {width: __distillViewport.width, height: __distillViewport.height}; __setWindow('screen', screen);",
"globalThis.visualViewport = {width: __distillViewport.width, height: __distillViewport.height, offsetLeft: 0, offsetTop: 0, pageLeft: 0, pageTop: 0, scale: 1, addEventListener() {}, removeEventListener() {}}; __setWindow('visualViewport', visualViewport);",
"globalThis.crypto = {getRandomValues(a) { for (let i=0;i<a.length;i++) a[i] = (i * 73 + 41) & 255; return a; }}; __setWindow('crypto', crypto);",
"globalThis.CSS = {escape(value) { return String(value).replace(/[^a-zA-Z0-9_-]/g, ch => '\\\\' + ch); }, supports() { return false; }}; __setWindow('CSS', CSS);",
"globalThis.AbortSignal = class { constructor() { this.aborted=false; this.reason=undefined; this.__listeners=[]; } addEventListener(type, callback) { if (type === 'abort' && typeof callback === 'function') this.__listeners.push(callback); } removeEventListener(type, callback) { if (type === 'abort') this.__listeners=this.__listeners.filter(item => item !== callback); } dispatchEvent(event) { for (const callback of this.__listeners.slice()) callback.call(this, event); return true; } throwIfAborted() { if (this.aborted) throw this.reason || new Error('The operation was aborted'); } };",
"globalThis.AbortController = class { constructor() { this.signal=new AbortSignal(); } abort(reason) { if (this.signal.aborted) return; this.signal.aborted=true; this.signal.reason=reason || new Error('The operation was aborted'); this.signal.dispatchEvent({type:'abort', target:this.signal}); } }; __setWindow('AbortSignal', AbortSignal); __setWindow('AbortController', AbortController);",
"globalThis.CustomEvent = class extends Event { constructor(type, init={}) { super(type, init); this.detail=init.detail; } }; __setWindow('CustomEvent', CustomEvent);",
"__setWindow('Intl', Intl);",
"globalThis.matchMedia = function(query) {",
"  const media = String(query == null ? '' : query);",
"  const mql = {",
"    media,",
"    matches: __distillMediaMatch(media),",
"    onchange: null,",
"    __listeners: [],",
"    addListener(callback) { this.addEventListener('change', callback); },",
"    removeListener(callback) { this.removeEventListener('change', callback); },",
"    addEventListener(type, callback, options) {",
"      if (type !== 'change' || typeof callback !== 'function') return;",
"      if (!this.__listeners.some(item => item.callback === callback))",
"        this.__listeners.push({callback, once: !!(options && options.once)});",
"    },",
"    removeEventListener(type, callback) {",
"      if (type === 'change') this.__listeners = this.__listeners.filter(item => item.callback !== callback);",
"    },",
"    dispatchEvent(event) {",
"      for (const item of this.__listeners.slice()) {",
"        if (item.once) this.removeEventListener('change', item.callback);",
"        try { item.callback.call(this, event); } catch (error) {}",
"      }",
"      return true;",
"    },",
"    __notify(event) { this.dispatchEvent(event); }",
"  };",
"  __distillMediaQueries.push(mql);",
"  return mql;",
"};",
"__setWindow('matchMedia', matchMedia);",
"globalThis.performance = {now: () => Date.now(), mark() {}, measure() {}, getEntries() { return []; }, getEntriesByName() { return []; }, getEntriesByType() { return []; }, clearMarks() {}, clearMeasures() {}}; __setWindow('performance', performance);",
"globalThis.PerformanceObserver = class { constructor(callback) { this.callback=callback; } observe() {} disconnect() {} takeRecords() { return []; } }; PerformanceObserver.supportedEntryTypes=[]; __setWindow('PerformanceObserver', PerformanceObserver);",
"globalThis.NodeFilter = {SHOW_ALL:4294967295, SHOW_ELEMENT:1, SHOW_TEXT:4, SHOW_COMMENT:128, FILTER_ACCEPT:1, FILTER_REJECT:2, FILTER_SKIP:3}; __setWindow('NodeFilter', NodeFilter);",
"globalThis.__distillLocationHref = String(location.href || '');",
"globalThis.__distillSetLocation = function(href) {",
"  const absolute = __resolveURL(String(href), location.href);",
"  const parsed = new URL(absolute);",
"  __distillLocationHref = parsed.href;",
"  location.protocol = parsed.protocol;",
"  location.host = parsed.host;",
"  location.hostname = parsed.hostname;",
"  location.port = parsed.port;",
"  location.pathname = parsed.pathname;",
"  location.search = parsed.search;",
"  location.hash = parsed.hash;",
"  try { location.origin = parsed.origin; } catch (error) {}",
"  return parsed.href;",
"};",
"globalThis.__distillHistoryEntries = [];",
"globalThis.__distillHistoryIndex = 0;",
"globalThis.history = {",
"  state: null,",
"  scrollRestoration: 'auto',",
"  get length() { return __distillHistoryEntries.length; },",
"  pushState(state, title, url) {",
"    const target = (url == null || String(url) === '') ? location.href : __resolveURL(String(url), location.href);",
"    const parsed = new URL(target);",
"    const currentOrigin = (function() { try { return new URL(location.href).origin; } catch (error) { return ''; } })();",
"    if (currentOrigin && parsed.origin && currentOrigin !== parsed.origin) throw new Error('SecurityError: cross-origin history state');",
"    const currentEntry = __distillHistoryEntries[__distillHistoryIndex];",
"    if (currentEntry) currentEntry.scroll = {x: __distillScroll.x, y: __distillScroll.y};",
"    __distillHistoryEntries = __distillHistoryEntries.slice(0, __distillHistoryIndex + 1);",
"    const value = state === undefined ? null : state;",
"    __distillHistoryEntries.push({state: value, title: title == null ? '' : String(title), url: parsed.href, scroll: {x: __distillScroll.x, y: __distillScroll.y}});",
"    __distillHistoryIndex = __distillHistoryEntries.length - 1;",
"    this.state = value;",
"    __distillSetLocation(parsed.href);",
"  },",
"  replaceState(state, title, url) {",
"    if (!__distillHistoryEntries.length) __distillHistoryEntries.push({state: null, title: '', url: location.href});",
"    const entry = __distillHistoryEntries[__distillHistoryIndex];",
"    const value = state === undefined ? null : state;",
"    entry.state = value;",
"    entry.title = title == null ? '' : String(title);",
"    entry.scroll = {x: __distillScroll.x, y: __distillScroll.y};",
"    this.state = value;",
"    if (url != null && String(url) !== '') {",
"      const target = __resolveURL(String(url), location.href);",
"      const parsed = new URL(target);",
"      const currentOrigin = (function() { try { return new URL(location.href).origin; } catch (error) { return ''; } })();",
"      if (currentOrigin && parsed.origin && currentOrigin !== parsed.origin) throw new Error('SecurityError: cross-origin history state');",
"      entry.url = parsed.href;",
"      __distillSetLocation(parsed.href);",
"    }",
"  },",
"  back() { this.go(-1); },",
"  forward() { this.go(1); },",
"  go(delta) {",
"    delta = Number(delta) || 0;",
"    if (!delta) return;",
"    const next = __distillHistoryIndex + delta;",
"    if (next < 0 || next >= __distillHistoryEntries.length) {",
"      const steps = next < 0 ? next : next - (__distillHistoryEntries.length - 1);",
"      if (steps) __distillHistory(steps);",
"      return;",
"    }",
"    const oldHash = location.hash;",
"    const previousEntry = __distillHistoryEntries[__distillHistoryIndex];",
"    if (previousEntry) previousEntry.scroll = {x: __distillScroll.x, y: __distillScroll.y};",
"    __distillHistoryIndex = next;",
"    const entry = __distillHistoryEntries[next];",
"    this.state = entry.state;",
"    __distillSetLocation(entry.url);",
"    if (this.scrollRestoration !== 'manual' && entry.scroll)",
"      __distillScrollUpdate(entry.scroll.x || 0, entry.scroll.y || 0);",
"    __dispatchEvent('window', __makeEvent('popstate', {state: entry.state}));",
"    if (oldHash !== location.hash) __dispatchEvent('window', __makeEvent('hashchange', {oldURL: location.href, newURL: entry.url}));",
"  }",
"};",
"__setWindow('history', history);",
"__distillHistoryEntries.push({state: null, title: document.title || '', url: location.href, scroll: {x: __distillScroll.x, y: __distillScroll.y}});",
"try {",
"  Object.defineProperty(location, 'href', {",
"    get() { return __distillLocationHref; },",
"    set(value) {",
"      const target = __resolveURL(String(value), location.href);",
"      __distillSetLocation(target);",
"      __distillNavigate('assign', target);",
"    },",
"    configurable: true",
"  });",
"  location.assign = function(url) { const target = __resolveURL(String(url), location.href); __distillSetLocation(target); __distillNavigate('assign', target); };",
"  location.replace = function(url) { const target = __resolveURL(String(url), location.href); __distillSetLocation(target); __distillNavigate('replace', target); };",
"  location.reload = function() { __distillNavigate('reload', location.href); };",
"} catch (error) {}",
"globalThis.open = function(url, target, features) { if (url == null || String(url) === '') return null; const resolved = __resolveURL(String(url), location.href); __distillNavigate('open', resolved); return null; }; __setWindow('open', globalThis.open);",
"globalThis.__resolveURL = function(value, baseValue) { const raw = String(value || ''); const fallback = (document.querySelector('base') && document.querySelector('base').getAttribute('href')) || location.href; const base = String(baseValue || fallback); const schemeAt = base.indexOf('://'); const baseOrigin = schemeAt < 0 ? '' : base.slice(0, schemeAt + 3) + base.slice(schemeAt + 3).split(/[/?#]/)[0]; if (/^[a-z]+:/i.test(raw)) return raw; if (raw.startsWith('//')) return (location.protocol || 'https:') + raw; if (raw.startsWith('/')) return baseOrigin + raw; const basePathEnd = base.search(/[?#]/); const basePath = basePathEnd < 0 ? base : base.slice(0, basePathEnd); const prefix = basePath.endsWith('/') ? basePath : basePath.slice(0, basePath.lastIndexOf('/') + 1); const relativePrefix = baseOrigin && prefix.startsWith(baseOrigin) ? prefix.slice(baseOrigin.length) : prefix; const pieces = (relativePrefix + raw).split('/'); const clean = []; for (const piece of pieces) { if (!piece || piece === '.') continue; if (piece === '..') clean.pop(); else clean.push(piece); } return baseOrigin + '/' + clean.join('/'); };",
"globalThis.URLSearchParams = class { constructor(value='') { this.__pairs=[]; const source=String(value).replace(/^\\?/, ''); for (const part of source ? source.split('&') : []) { const at=part.indexOf('='); const key=decodeURIComponent((at < 0 ? part : part.slice(0, at)).replace(/\\+/g, ' ')); const val=decodeURIComponent((at < 0 ? '' : part.slice(at + 1)).replace(/\\+/g, ' ')); this.__pairs.push([key, val]); } } append(key, value) { this.__pairs.push([String(key), String(value)]); } set(key, value) { this.delete(key); this.append(key, value); } get(key) { const item=this.__pairs.find(pair => pair[0] === String(key)); return item ? item[1] : null; } getAll(key) { return this.__pairs.filter(pair => pair[0] === String(key)).map(pair => pair[1]); } has(key) { return this.__pairs.some(pair => pair[0] === String(key)); } delete(key) { this.__pairs=this.__pairs.filter(pair => pair[0] !== String(key)); } forEach(callback, thisArg) { this.__pairs.forEach(pair => callback.call(thisArg, pair[1], pair[0], this)); } entries() { return this.__pairs[Symbol.iterator](); } keys() { return this.__pairs.map(pair => pair[0])[Symbol.iterator](); } values() { return this.__pairs.map(pair => pair[1])[Symbol.iterator](); } toString() { return this.__pairs.map(pair => encodeURIComponent(pair[0]).replace(/%20/g, '+') + '=' + encodeURIComponent(pair[1]).replace(/%20/g, '+')).join('&'); } [Symbol.iterator]() { return this.entries(); } };",
"globalThis.Headers = class { constructor(init) { this.__items=Object.create(null); if (init) { if (typeof init.forEach === 'function') init.forEach((v,k) => this.append(k,v)); else if (Array.isArray(init)) init.forEach(pair => this.append(pair[0], pair[1])); else Object.keys(init).forEach(k => this.append(k, init[k])); } } append(name,value) { const key=String(name).toLowerCase(); this.__items[key]=this.__items[key] ? this.__items[key]+', '+String(value) : String(value); } set(name,value) { this.__items[String(name).toLowerCase()]=String(value); } get(name) { const value=this.__items[String(name).toLowerCase()]; return value === undefined ? null : value; } has(name) { return Object.prototype.hasOwnProperty.call(this.__items, String(name).toLowerCase()); } delete(name) { delete this.__items[String(name).toLowerCase()]; } forEach(callback,thisArg) { Object.keys(this.__items).forEach(k => callback.call(thisArg,this.__items[k],k,this)); } entries() { return Object.keys(this.__items).map(k => [k,this.__items[k]]); } keys() { return Object.keys(this.__items); } values() { return Object.keys(this.__items).map(k => this.__items[k]); } [Symbol.iterator]() { return this.entries()[Symbol.iterator](); } }; __setWindow('Headers', Headers);",
"globalThis.URL = class { constructor(value, base) { const href=__resolveURL(value, base); const scheme=href.indexOf('://'); const authorityStart=scheme < 0 ? 0 : scheme + 3; const tail=href.slice(authorityStart); const authorityEnd=tail.search(/[/?#]/); const authority=authorityEnd < 0 ? tail : tail.slice(0, authorityEnd); const rest=authorityEnd < 0 ? '' : tail.slice(authorityEnd); const pathEnd=rest.search(/[?#]/); this.protocol=scheme < 0 ? '' : href.slice(0, scheme + 1); this.origin=scheme < 0 ? '' : href.slice(0, authorityStart) + authority; this.host=authority; this.hostname=authority.replace(/^.*@/, '').replace(/:\\d+$/, ''); this.port=(this.hostname === authority ? '' : authority.slice(authority.lastIndexOf(':') + 1)); this.pathname=pathEnd < 0 ? (rest || '/') : (rest.slice(0, pathEnd) || '/'); const query=rest.indexOf('?'); const hash=rest.indexOf('#'); this.search=query < 0 ? '' : rest.slice(query, hash < 0 ? rest.length : hash); this.hash=hash < 0 ? '' : rest.slice(hash); this.username=''; this.password=''; this.href=this.origin + this.pathname + this.search + this.hash; this.searchParams=new URLSearchParams(this.search); } toString() { return this.href; } toJSON() { return this.href; } static canParse(value, base) { try { new URL(value, base); return true; } catch (e) { return false; } } }; globalThis.URL.createObjectURL = () => 'blob:distill'; globalThis.URL.revokeObjectURL = () => {}; __setWindow('URL', URL); __setWindow('URLSearchParams', URLSearchParams);",
"globalThis.__anchorPart = function(node, part) { const href = __resolveURL(node.getAttribute('href') || ''); const scheme = href.indexOf('://'); if (scheme < 0) return part === 'href' ? href : ''; const authority = scheme + 3; const tail = href.slice(authority); const end = tail.search(/[/?#]/); const host = end < 0 ? tail : tail.slice(0, end); const rest = end < 0 ? '' : tail.slice(end); const pathEnd = rest.search(/[?#]/); const pathname = pathEnd < 0 ? (rest || '/') : (rest.slice(0, pathEnd) || '/'); const query = rest.indexOf('?'); const hash = rest.indexOf('#'); const search = query < 0 ? '' : rest.slice(query, hash < 0 ? rest.length : hash); const fragment = hash < 0 ? '' : rest.slice(hash); const portAt = host.lastIndexOf(':'); const hasPort = portAt > -1 && host.indexOf(']') < portAt; const hostname = hasPort ? host.slice(0, portAt) : host; const port = hasPort ? host.slice(portAt + 1) : ''; if (part === 'href') return href; if (part === 'protocol') return href.slice(0, scheme + 1); if (part === 'host') return host; if (part === 'hostname') return hostname; if (part === 'port') return port; if (part === 'pathname') return pathname; if (part === 'search') return search; if (part === 'hash') return fragment; return ''; };",
"try { Object.defineProperty(HTMLAnchorElement.prototype, 'href', {get() { return __anchorPart(this, 'href'); }, set(value) { this.setAttribute('href', value); }, configurable:true}); Object.defineProperty(HTMLAnchorElement.prototype, 'protocol', {get() { return __anchorPart(this, 'protocol'); }, configurable:true}); Object.defineProperty(HTMLAnchorElement.prototype, 'host', {get() { return __anchorPart(this, 'host'); }, configurable:true}); Object.defineProperty(HTMLAnchorElement.prototype, 'hostname', {get() { return __anchorPart(this, 'hostname'); }, configurable:true}); Object.defineProperty(HTMLAnchorElement.prototype, 'port', {get() { return __anchorPart(this, 'port'); }, configurable:true}); Object.defineProperty(HTMLAnchorElement.prototype, 'pathname', {get() { return __anchorPart(this, 'pathname'); }, configurable:true}); Object.defineProperty(HTMLAnchorElement.prototype, 'search', {get() { return __anchorPart(this, 'search'); }, configurable:true}); Object.defineProperty(HTMLAnchorElement.prototype, 'hash', {get() { return __anchorPart(this, 'hash'); }, configurable:true}); } catch (e) {}",
"try { Object.defineProperty(HTMLImageElement.prototype, 'src', {get() { return __resolveURL(this.getAttribute('src')); }, configurable:true}); } catch (e) {}",
"try { Object.defineProperty(HTMLFormElement.prototype, 'action', {get() { return __resolveURL(this.getAttribute('action')); }, configurable:true}); } catch (e) {}",
"for (const node of document.querySelectorAll('a')) try { Object.defineProperty(node, 'href', {get() { return __resolveURL(this.getAttribute('href')); }, configurable:true}); } catch (e) {}",
"for (const node of document.querySelectorAll('img')) try { Object.defineProperty(node, 'src', {get() { return __resolveURL(this.getAttribute('src')); }, configurable:true}); } catch (e) {}",
"for (const node of document.querySelectorAll('form')) try { Object.defineProperty(node, 'action', {get() { return __resolveURL(this.getAttribute('action')); }, configurable:true}); } catch (e) {}",
"globalThis.__distillStyleCache = {doc: null, signature: '', rules: []};",
"globalThis.__distillStyleRules = function() {",
"  if (!document || !document.querySelectorAll) return [];",
"  const styles = Array.from(document.querySelectorAll('style'));",
"  let signature = __distillViewport.width + 'x' + __distillViewport.height + '|';",
"  for (const style of styles) signature += String(style.textContent || '').length + ':';",
"  if (__distillStyleCache.doc === document && __distillStyleCache.signature === signature)",
"    return __distillStyleCache.rules;",
"  const rules = [];",
"  const specificity = function(selector) {",
"    const text = String(selector || '');",
"    const ids = (text.match(/#[A-Za-z0-9_-]+/g) || []).length;",
"    const classes = (text.match(/\\.[A-Za-z0-9_-]+|\\[[^\\]]+\\]|:(?!:)[A-Za-z-]+/g) || []).length;",
"    const cleaned = text.replace(/#[A-Za-z0-9_-]+|\\.[A-Za-z0-9_-]+|\\[[^\\]]+\\]|::?[A-Za-z-]+(\\([^)]*\\))?/g, ' ');",
"    const tags = (cleaned.match(/[A-Za-z][A-Za-z0-9_-]*/g) || []).length;",
"    return ids * 10000 + classes * 100 + tags;",
"  };",
"  const addDeclarations = function(selectorText, declarations) {",
"    const selectors = String(selectorText || '').split(',').map(part => part.trim()).filter(Boolean);",
"    if (!selectors.length) return;",
"    const props = Object.create(null);",
"    const important = Object.create(null);",
"    for (const part of String(declarations || '').split(';')) {",
"      const at = part.indexOf(':');",
"      if (at < 0) continue;",
"      const name = part.slice(0, at).trim().toLowerCase();",
"      let value = part.slice(at + 1).trim();",
"      const isImportant = /\\s*!important\\s*$/i.test(value);",
"      value = value.replace(/\\s*!important\\s*$/i, '');",
"      if (name && value) { props[name] = value; if (isImportant) important[name] = true; }",
"    }",
"    for (const selector of selectors) rules.push({selector, props, important, specificity: specificity(selector), order: rules.length});",
"  };",
"  const parse = function(css) {",
"    css = String(css || '').replace(/\\/\\*[\\s\\S]*?\\*\\//g, '');",
"    let at = 0;",
"    while (at < css.length) {",
"      while (at < css.length && /\\s/.test(css[at])) at++;",
"      if (at >= css.length) break;",
"      if (css[at] === '@') {",
"        const start = at;",
"        while (at < css.length && css[at] !== '{' && css[at] !== ';') at++;",
"        if (at >= css.length) break;",
"        if (css[at] === ';') { at++; continue; }",
"        const prelude = css.slice(start, at).trim();",
"        let depth = 1;",
"        at++;",
"        const bodyStart = at;",
"        while (at < css.length && depth > 0) {",
"          if (css[at] === '{') depth++;",
"          else if (css[at] === '}') depth--;",
"          at++;",
"        }",
"        const body = css.slice(bodyStart, at - 1);",
"        const media = /^@media\\s+(.+)$/i.exec(prelude);",
"        if (media && __distillMediaMatch(media[1])) parse(body);",
"        continue;",
"      }",
"      const open = css.indexOf('{', at);",
"      if (open < 0) break;",
"      const selectorText = css.slice(at, open).trim();",
"      let depth = 1;",
"      let close = open + 1;",
"      while (close < css.length && depth > 0) {",
"        if (css[close] === '{') depth++;",
"        else if (css[close] === '}') depth--;",
"        close++;",
"      }",
"      if (depth !== 0) break;",
"      addDeclarations(selectorText, css.slice(open + 1, close - 1));",
"      at = close;",
"    }",
"  };",
"  for (const style of styles) parse(style.textContent || '');",
"  __distillStyleCache.doc = document;",
"  __distillStyleCache.signature = signature;",
"  rules.sort((left, right) => left.specificity - right.specificity || left.order - right.order);",
"  __distillStyleCache.rules = rules;",
"  return rules;",
"};",
"globalThis.__distillInlineStyle = function(node) {",
"  const props = Object.create(null);",
"  const important = Object.create(null);",
"  if (!node || !node.getAttribute) return {props, important};",
"  const text = node.getAttribute('style') || '';",
"  for (const part of text.split(';')) {",
"    const at = part.indexOf(':');",
"    if (at < 0) continue;",
"    const name = part.slice(0, at).trim().toLowerCase();",
"    let value = part.slice(at + 1).trim();",
"    const isImportant = /\\s*!important\\s*$/i.test(value);",
"    value = value.replace(/\\s*!important\\s*$/i, '');",
"    if (name && value) { props[name] = value; if (isImportant) important[name] = true; }",
"  }",
"  return {props, important};",
"};",
"globalThis.__distillMatchesSelector = function(node, selector) {",
"  try { return !!(node && node.matches && node.matches(selector)); } catch (error) { return false; }",
"};",
"globalThis.__distillDefaultDisplay = function(node) {",
"  const tag = String((node && node.tagName) || '').toLowerCase();",
"  if (/^(script|style|meta|link|title|head|base|template|noscript)$/.test(tag)) return 'none';",
"  if (/^(span|a|strong|em|b|i|small|label|abbr|cite|code|time|sub|sup|mark|u|s|font)$/.test(tag)) return 'inline';",
"  if (/^(img|input|button|select|textarea|br)$/.test(tag)) return 'inline-block';",
"  return 'block';",
"};",
"globalThis.__distillComputedCache = new Map();",
"globalThis.__distillComputed = function(node) {",
"  if (!node || node.nodeType !== 1) {",
"    const empty = Object.create(null);",
"    empty.display = __distillDefaultDisplay(node);",
"    empty.visibility = 'visible';",
"    return empty;",
"  }",
"  if (__distillComputedCache.has(node)) return __distillComputedCache.get(node);",
"  const normal = Object.create(null);",
"  const important = Object.create(null);",
"  for (const rule of __distillStyleRules()) {",
"    if (!__distillMatchesSelector(node, rule.selector)) continue;",
"    for (const name of Object.keys(rule.props)) {",
"      if (rule.important && rule.important[name]) important[name] = rule.props[name];",
"      else normal[name] = rule.props[name];",
"    }",
"  }",
"  const inline = __distillInlineStyle(node);",
"  for (const name of Object.keys(inline.props)) {",
"    if (inline.important && inline.important[name]) important[name] = inline.props[name];",
"    else normal[name] = inline.props[name];",
"  }",
"  const props = Object.assign(Object.create(null), normal, important);",
"  const inherited = ['color', 'font-family', 'font-size', 'font-weight', 'line-height', 'letter-spacing', 'word-spacing', 'text-align', 'visibility', 'white-space'];",
"  if (node.parentNode && node.parentNode.nodeType === 1) {",
"    const parent = __distillComputed(node.parentNode);",
"    for (const name of inherited) if (props[name] === undefined && parent[name] !== undefined) props[name] = parent[name];",
"  }",
"  if (props.display === undefined) props.display = __distillDefaultDisplay(node);",
"  if (props.visibility === undefined) props.visibility = 'visible';",
"  if (node.hasAttribute && node.hasAttribute('hidden')) props.display = 'none';",
"  const tag = String(node.tagName || '').toLowerCase();",
"  if (!props['font-size']) {",
"    if (tag === 'h1') props['font-size'] = '32px';",
"    else if (tag === 'h2') props['font-size'] = '26px';",
"    else if (tag === 'h3') props['font-size'] = '22px';",
"    else if (/^(h4|h5|h6)$/.test(tag)) props['font-size'] = '18px';",
"    else props['font-size'] = '16px';",
"  }",
"  __distillComputedCache.set(node, props);",
"  return props;",
"};",
"globalThis.getComputedStyle = function(node) {",
"  if (!node) node = document.documentElement;",
"  const props = __distillComputed(node);",
"  const result = Object.assign({}, props);",
"  const aliases = {'font-size': 'fontSize', 'margin-left': 'marginLeft', 'margin-right': 'marginRight', 'margin-top': 'marginTop', 'margin-bottom': 'marginBottom', 'padding-left': 'paddingLeft', 'padding-right': 'paddingRight', 'padding-top': 'paddingTop', 'padding-bottom': 'paddingBottom', 'line-height': 'lineHeight', 'min-height': 'minHeight', 'min-width': 'minWidth', 'max-height': 'maxHeight', 'max-width': 'maxWidth', 'background-color': 'backgroundColor', 'border-radius': 'borderRadius', 'overflow-wrap': 'overflowWrap', 'white-space': 'whiteSpace'};",
"  for (const key of Object.keys(aliases)) if (props[key] !== undefined) result[aliases[key]] = props[key];",
"  if (result.marginLeft === undefined) result.marginLeft = '0px';",
"  if (result.marginRight === undefined) result.marginRight = '0px';",
"  result.getPropertyValue = function(name) { return props[String(name || '').toLowerCase()] || ''; };",
"  return result;",
"};",
"__setWindow('getComputedStyle', getComputedStyle);",
"globalThis.__distillPx = function(value, base) {",
"  if (value == null) return null;",
"  const match = /^(-?\\d+(?:\\.\\d+)?)(px|%|em|rem)?$/.exec(String(value).trim().toLowerCase());",
"  if (!match) return null;",
"  const number = Number(match[1]);",
"  if (match[2] === '%') return (base || 0) * number / 100;",
"  if (match[2] === 'em' || match[2] === 'rem') return number * 16;",
"  return number;",
"};",
"globalThis.__distillTextLength = function(node) {",
"  if (!node) return 0;",
"  if (node.nodeType === 3) return String(node.textContent || '').length;",
"  return String(node.textContent || '').replace(/\\s+/g, ' ').trim().length;",
"};",
"globalThis.__distillLineHeight = function(style) {",
"  const size = __distillPx(style['font-size'], 16) || 16;",
"  return Math.max(14, Math.round(size * 1.35));",
"};",
"globalThis.__distillElementSize = function(node, parentWidth) {",
"  const tag = String(node.tagName || '').toLowerCase();",
"  const style = __distillComputed(node);",
"  if (style.display === 'none') return {width: 0, height: 0, display: 'none', visibility: style.visibility};",
"  const vw = __distillViewport.width;",
"  const baseWidth = parentWidth && parentWidth > 0 ? parentWidth : Math.max(0, vw - 16);",
"  let width = __distillPx(style.width, baseWidth);",
"  if (width == null) {",
"    if (tag === 'img') {",
"      const attr = node.getAttribute && node.getAttribute('width');",
"      width = __distillPx(attr, baseWidth) || (node.naturalWidth || 300);",
"    } else if (/^(input|button|select|textarea)$/.test(tag)) {",
"      if (tag === 'textarea') width = Math.min(baseWidth, 320);",
"      else if (tag === 'select') width = Math.min(baseWidth, 160);",
"      else width = Math.min(baseWidth, Math.max(80, __distillTextLength(node) * 8 + 24));",
"    } else if (style.display === 'inline' || style.display === 'inline-block') {",
"      width = Math.min(baseWidth, Math.max(1, __distillTextLength(node) * 8));",
"    } else {",
"      width = baseWidth;",
"    }",
"  }",
"  let height = __distillPx(style.height, 0);",
"  if (height == null) {",
"    if (tag === 'img') {",
"      const attr = node.getAttribute && node.getAttribute('height');",
"      height = __distillPx(attr, 0) || Math.max(40, Math.round(width * 0.6));",
"    } else if (tag === 'input' || tag === 'select') height = 28;",
"    else if (tag === 'button') height = 30;",
"    else if (tag === 'textarea') height = 80;",
"    else if (tag === 'hr') height = 1;",
"    else if (tag === 'br') height = 0;",
"    else {",
"      const lineHeight = __distillLineHeight(style);",
"      const chars = Math.max(1, Math.floor(Math.max(1, width) / 8));",
"      const textLength = __distillTextLength(node);",
"      const lines = Math.max(1, Math.ceil(textLength / chars));",
"      height = lines * lineHeight;",
"      if (/^(h1|h2|h3|h4|h5|h6)$/.test(tag)) height += 12;",
"      else if (/^(p|ul|ol|table|form|section|article|main|div|header|footer|nav|aside|blockquote|pre|figure)$/.test(tag)) height += 8;",
"    }",
"  }",
"  const minHeight = __distillPx(style['min-height'], 0);",
"  if (minHeight != null && height < minHeight) height = minHeight;",
"  const minWidth = __distillPx(style['min-width'], baseWidth);",
"  if (minWidth != null && width < minWidth) width = minWidth;",
"  return {width: Math.max(0, width), height: Math.max(0, height), display: style.display, visibility: style.visibility || 'visible'};",
"};",
"globalThis.__distillDomVersion = 0;",
"globalThis.__distillLayoutCache = {doc: null, version: -1, boxes: null};",
"globalThis.__distillLayout = function() {",
"  if (__distillLayoutCache.doc === document && __distillLayoutCache.version === __distillDomVersion && __distillLayoutCache.boxes)",
"    return __distillLayoutCache.boxes;",
"  const boxes = new Map();",
"  const viewport = __distillViewport;",
"  const isBlock = function(tag, display) {",
"    return display !== 'inline' && display !== 'inline-block' && display !== 'none';",
"  };",
"  const layoutChildren = function(parent, x, y, width) {",
"    let cursorY = y;",
"    let lineX = x;",
"    let lineY = y;",
"    let lineHeight = 0;",
"    const flushLine = function() {",
"      if (lineHeight) { cursorY += lineHeight; lineX = x; lineHeight = 0; }",
"    };",
"    const children = parent && parent.childNodes ? Array.from(parent.childNodes) : [];",
"    for (const child of children) {",
"      if (child.nodeType === 3) {",
"        const text = String(child.textContent || '');",
"        if (!text.trim()) continue;",
"        const words = text.trim().split(/\\s+/);",
"        let textWidth = 0;",
"        for (const word of words) textWidth += word.length * 8 + 4;",
"        const line = 20;",
"        if (lineX + textWidth > x + width && lineHeight) flushLine();",
"        const w = Math.min(width, Math.max(1, textWidth));",
"        boxes.set(child, {left: lineX, top: lineY, width: w, height: line, right: lineX + w, bottom: lineY + line});",
"        lineX += w + 4;",
"        if (lineHeight < line) lineHeight = line;",
"        continue;",
"      }",
"      if (child.nodeType !== 1) continue;",
"      const style = __distillComputed(child);",
"      if (style.display === 'none') {",
"        boxes.set(child, {left: 0, top: 0, width: 0, height: 0, right: 0, bottom: 0, hidden: true});",
"        continue;",
"      }",
"      const tag = String(child.tagName || '').toLowerCase();",
"      if (isBlock(tag, style.display)) {",
"        flushLine();",
"        const size = __distillElementSize(child, width);",
"        const startY = cursorY;",
"        const innerWidth = Math.max(1, size.width);",
"        const endY = layoutChildren(child, x, startY, innerWidth);",
"        const contentHeight = endY - startY;",
"        let height = size.height;",
"        if (style.height == null && !/^(img|input|button|select|textarea|hr|br)$/.test(tag)) {",
"          if (contentHeight > 0) height = contentHeight;",
"        }",
"        boxes.set(child, {left: x, top: cursorY, width: size.width, height, right: x + size.width, bottom: cursorY + height});",
"        cursorY += height;",
"      } else {",
"        const size = __distillElementSize(child, width);",
"        if (lineX + size.width > x + width && lineHeight) flushLine();",
"        boxes.set(child, {left: lineX, top: lineY, width: size.width, height: size.height, right: lineX + size.width, bottom: lineY + size.height});",
"        lineX += size.width;",
"        if (lineHeight < size.height) lineHeight = size.height;",
"      }",
"    }",
"    flushLine();",
"    return cursorY;",
"  };",
"  const root = document;",
"  const height = layoutChildren(root, 0, 0, Math.max(1, viewport.width));",
"  if (document.body && !boxes.has(document.body)) boxes.set(document.body, {left: 0, top: 0, width: viewport.width, height: Math.max(height, viewport.height), right: viewport.width, bottom: Math.max(height, viewport.height)});",
"  if (document.documentElement && !boxes.has(document.documentElement)) boxes.set(document.documentElement, {left: 0, top: 0, width: viewport.width, height: Math.max(height, viewport.height), right: viewport.width, bottom: Math.max(height, viewport.height)});",
"  __distillLayoutCache.doc = document;",
"  __distillLayoutCache.version = __distillDomVersion;",
"  __distillLayoutCache.boxes = boxes;",
"  return boxes;",
"};",
"globalThis.__distillBox = function(node) {",
"  const viewport = __distillViewport;",
"  if (!node) return {x: 0, y: 0, left: 0, top: 0, width: 0, height: 0, right: 0, bottom: 0};",
"  if (node === document || node === window) return {x: 0, y: 0, left: 0, top: 0, width: viewport.width, height: viewport.height, right: viewport.width, bottom: viewport.height};",
"  for (let current = node; current && current.nodeType === 1; current = current.parentNode) {",
"    if (current === document.documentElement) break;",
"    if (__distillComputed(current).display === 'none') return {x: 0, y: 0, left: 0, top: 0, width: 0, height: 0, right: 0, bottom: 0};",
"  }",
"  const boxes = __distillLayout();",
"  let box = boxes.get(node);",
"  if (!box) {",
"    if (node.nodeType === 1) {",
"      const size = __distillElementSize(node, Math.max(0, viewport.width - 16));",
"      box = {left: 0, top: 0, width: size.width, height: size.height, right: size.width, bottom: size.height};",
"    } else {",
"      box = {left: 0, top: 0, width: 0, height: 0, right: 0, bottom: 0};",
"    }",
"  }",
"  const x = box.left || 0, y = box.top || 0;",
"  const width = box.width || 0, height = box.height || 0;",
"  return {x, y, left: x, top: y, width, height, right: x + width, bottom: y + height};",
"};",
"if (typeof Element !== 'undefined') {",
"  try {",
"    Element.prototype.getBoundingClientRect = function() {",
"      const box = __distillBox(this);",
"      return {x: box.x, y: box.y, left: box.left, top: box.top, width: box.width, height: box.height, right: box.right, bottom: box.bottom};",
"    };",
"    Element.prototype.getClientRects = function() {",
"      const box = __distillBox(this);",
"      return box.width > 0 && box.height > 0 ? [box] : [];",
"    };",
"    Object.defineProperty(Element.prototype, 'offsetWidth', {get() { return Math.round(__distillBox(this).width); }, configurable: true});",
"    Object.defineProperty(Element.prototype, 'offsetHeight', {get() { return Math.round(__distillBox(this).height); }, configurable: true});",
"    Object.defineProperty(Element.prototype, 'offsetLeft', {get() { return Math.round(__distillBox(this).left); }, configurable: true});",
"    Object.defineProperty(Element.prototype, 'offsetTop', {get() { return Math.round(__distillBox(this).top); }, configurable: true});",
"    Object.defineProperty(Element.prototype, 'clientWidth', {get() { return (this === document.documentElement || this === document.body) ? __distillViewport.width : Math.round(__distillBox(this).width); }, configurable: true});",
"    Object.defineProperty(Element.prototype, 'clientHeight', {get() { return (this === document.documentElement || this === document.body) ? __distillViewport.height : Math.round(__distillBox(this).height); }, configurable: true});",
"    Object.defineProperty(Element.prototype, 'scrollWidth', {get() { return Math.round(__distillBox(this).width); }, configurable: true});",
"    Object.defineProperty(Element.prototype, 'scrollHeight', {get() { return Math.round(__distillBox(this).height); }, configurable: true});",
"  } catch (error) {}",
"}",
"if (document.createRange) {",
"  const originalRange = document.createRange.bind(document);",
"  document.createRange = function() {",
"    const range = originalRange();",
"    range.getBoundingClientRect = function() {",
"      const rect = {x: 0, y: 0, top: 0, left: 0, width: 800, height: 20, right: 800, bottom: 20};",
"      if (range.startContainer && range.startContainer.getBoundingClientRect) {",
"        const base = range.startContainer.getBoundingClientRect ? range.startContainer.getBoundingClientRect() : rect;",
"        return {x: base.x, y: base.y, top: base.top, left: base.left, width: Math.max(1, Math.min(base.width, 800)), height: base.height || 20, right: base.left + Math.max(1, Math.min(base.width, 800)), bottom: base.top + (base.height || 20)};",
"      }",
"      return rect;",
"    };",
"    range.getClientRects = function() { return [range.getBoundingClientRect()]; };",
"    return range;",
"  };",
"}",
"globalThis.__distillObservers = [];",
"globalThis.__distillSuppressMutation = false;",
"globalThis.__distillTouch = function() {",
"  __distillDomVersion++;",
"  if (globalThis.__distillComputedCache) __distillComputedCache.clear();",
"  if (globalThis.__distillLayoutCache) {",
"    __distillLayoutCache.version = -1;",
"    __distillLayoutCache.boxes = null;",
"  }",
"};",
"globalThis.__distillMutationMatches = function(observer, target) {",
"  for (const entry of observer.__targets) {",
"    if (entry.target === target) return entry;",
"    if (entry.options.subtree) {",
"      for (let node = target; node; node = node.parentNode) {",
"        if (node === entry.target) return entry;",
"      }",
"    }",
"  }",
"  return null;",
"};",
"globalThis.__distillRecordMutation = function(record) {",
"  if (__distillSuppressMutation) return;",
"  __distillTouch();",
"  for (const observer of __distillObservers.slice()) {",
"    const entry = __distillMutationMatches(observer, record.target);",
"    if (!entry) continue;",
"    if (record.type === 'childList' && !entry.options.childList) continue;",
"    if (record.type === 'attributes' && !entry.options.attributes) continue;",
"    if (record.type === 'characterData' && !entry.options.characterData) continue;",
"    if (record.type === 'attributes' && entry.options.attributeFilter && !entry.options.attributeFilter.includes(record.attributeName)) continue;",
"    const copy = Object.assign({}, record);",
"    if (record.type === 'attributes' && !entry.options.attributeOldValue) delete copy.oldValue;",
"    if (record.type === 'characterData' && !entry.options.characterDataOldValue) delete copy.oldValue;",
"    observer.__records.push(copy);",
"    observer.__schedule();",
"  }",
"};",
"globalThis.MutationObserver = class {",
"  constructor(callback) {",
"    this.callback = callback;",
"    this.__targets = [];",
"    this.__records = [];",
"    this.__scheduled = false;",
"    this.__disconnected = false;",
"  }",
"  observe(target, options) {",
"    if (!target) return;",
"    this.__disconnected = false;",
"    const next = {target, options: Object.assign({}, options || {})};",
"    const existing = this.__targets.findIndex(entry => entry.target === target);",
"    if (existing >= 0) this.__targets[existing] = next;",
"    else this.__targets.push(next);",
"    if (!__distillObservers.includes(this)) __distillObservers.push(this);",
"  }",
"  disconnect() {",
"    this.__targets = [];",
"    this.__records = [];",
"    this.__disconnected = true;",
"    const at = __distillObservers.indexOf(this);",
"    if (at >= 0) __distillObservers.splice(at, 1);",
"  }",
"  takeRecords() { const records = this.__records; this.__records = []; return records; }",
"  __schedule() {",
"    if (this.__scheduled) return;",
"    this.__scheduled = true;",
"    setTimeout(() => {",
"      this.__scheduled = false;",
"      if (this.__disconnected) return;",
"      const records = this.__records;",
"      this.__records = [];",
"      if (records.length) {",
"        try { this.callback(records, this); } catch (error) {}",
"      }",
"    }, 0);",
"  }",
"};",
"globalThis.__distillWithSuppressed = function(callback) {",
"  const previous = __distillSuppressMutation;",
"  __distillSuppressMutation = true;",
"  try { return callback(); } finally { __distillSuppressMutation = previous; }",
"};",
"globalThis.__distillPatchMethod = function(proto, name, wrapper) {",
"  if (!proto || typeof proto[name] !== 'function') return;",
"  const original = proto[name];",
"  try {",
"    Object.defineProperty(proto, name, {",
"      value: function(...args) { return wrapper.call(this, original, args); },",
"      writable: true,",
"      configurable: true",
"    });",
"  } catch (error) {}",
"};",
"globalThis.__distillPatchSetter = function(proto, name, wrapper) {",
"  if (!proto) return;",
"  const descriptor = Object.getOwnPropertyDescriptor(proto, name);",
"  if (!descriptor || typeof descriptor.set !== 'function') return;",
"  try {",
"    Object.defineProperty(proto, name, {",
"      get: descriptor.get,",
"      set: function(value) { wrapper.call(this, descriptor.set, value); },",
"      configurable: true,",
"      enumerable: descriptor.enumerable",
"    });",
"  } catch (error) {}",
"};",
"if (typeof Node !== 'undefined') {",
"  __distillPatchMethod(Node.prototype, 'appendChild', function(original, args) {",
"    const node = args[0];",
"    if (!node) return original.apply(this, args);",
"    const added = node.nodeType === 11 ? Array.from(node.childNodes) : [node];",
"    const previous = this.lastChild || null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: [], previousSibling: previous, nextSibling: null});",
"    return result;",
"  });",
"  __distillPatchMethod(Node.prototype, 'insertBefore', function(original, args) {",
"    const node = args[0], reference = args[1] || null;",
"    if (!node) return original.apply(this, args);",
"    const added = node.nodeType === 11 ? Array.from(node.childNodes) : [node];",
"    const previous = reference ? reference.previousSibling : (this.lastChild || null);",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: [], previousSibling: previous, nextSibling: reference});",
"    return result;",
"  });",
"  __distillPatchMethod(Node.prototype, 'removeChild', function(original, args) {",
"    const node = args[0];",
"    if (!node) return original.apply(this, args);",
"    const previous = node.previousSibling || null;",
"    const next = node.nextSibling || null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: [], removedNodes: [node], previousSibling: previous, nextSibling: next});",
"    return result;",
"  });",
"  __distillPatchMethod(Node.prototype, 'replaceChild', function(original, args) {",
"    const node = args[0], old = args[1];",
"    if (!node || !old) return original.apply(this, args);",
"    const added = node.nodeType === 11 ? Array.from(node.childNodes) : [node];",
"    const previous = old.previousSibling || null;",
"    const next = old.nextSibling || null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: [old], previousSibling: previous, nextSibling: next});",
"    return result;",
"  });",
"  __distillPatchSetter(Node.prototype, 'textContent', function(original, value) {",
"    if (this.nodeType === 3) {",
"      const oldValue = this.data;",
"      __distillWithSuppressed(() => original.call(this, value));",
"      __distillRecordMutation({type: 'characterData', target: this, oldValue});",
"      return;",
"    }",
"    const oldChildren = Array.from(this.childNodes || []);",
"    __distillWithSuppressed(() => original.call(this, value));",
"    const added = Array.from(this.childNodes || []);",
"    if (oldChildren.length || added.length)",
"      __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: oldChildren, previousSibling: null, nextSibling: null});",
"  });",
"}",
"if (typeof Element !== 'undefined') {",
"  __distillPatchMethod(Element.prototype, 'appendChild', function(original, args) {",
"    const node = args[0];",
"    if (!node) return original.apply(this, args);",
"    const added = node.nodeType === 11 ? Array.from(node.childNodes) : [node];",
"    const previous = this.lastChild || null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: [], previousSibling: previous, nextSibling: null});",
"    return result;",
"  });",
"  __distillPatchMethod(Element.prototype, 'insertBefore', function(original, args) {",
"    const node = args[0], reference = args[1] || null;",
"    if (!node) return original.apply(this, args);",
"    const added = node.nodeType === 11 ? Array.from(node.childNodes) : [node];",
"    const previous = reference ? reference.previousSibling : (this.lastChild || null);",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: [], previousSibling: previous, nextSibling: reference});",
"    return result;",
"  });",
"  __distillPatchMethod(Element.prototype, 'removeChild', function(original, args) {",
"    const node = args[0];",
"    if (!node) return original.apply(this, args);",
"    const previous = node.previousSibling || null;",
"    const next = node.nextSibling || null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: [], removedNodes: [node], previousSibling: previous, nextSibling: next});",
"    return result;",
"  });",
"  __distillPatchMethod(Element.prototype, 'replaceChild', function(original, args) {",
"    const node = args[0], old = args[1];",
"    if (!node || !old) return original.apply(this, args);",
"    const added = node.nodeType === 11 ? Array.from(node.childNodes) : [node];",
"    const previous = old.previousSibling || null;",
"    const next = old.nextSibling || null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: [old], previousSibling: previous, nextSibling: next});",
"    return result;",
"  });",
"  __distillPatchSetter(Element.prototype, 'textContent', function(original, value) {",
"    const oldChildren = Array.from(this.childNodes || []);",
"    __distillWithSuppressed(() => original.call(this, value));",
"    const added = Array.from(this.childNodes || []);",
"    if (oldChildren.length || added.length)",
"      __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: oldChildren, previousSibling: null, nextSibling: null});",
"  });",
"  __distillPatchMethod(Element.prototype, 'setAttribute', function(original, args) {",
"    const name = String(args[0] == null ? '' : args[0]).toLowerCase();",
"    const oldValue = this.hasAttribute && this.hasAttribute(name) ? this.getAttribute(name) : null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    __distillRecordMutation({type: 'attributes', target: this, attributeName: name, attributeNamespace: null, oldValue});",
"    return result;",
"  });",
"  __distillPatchMethod(Element.prototype, 'removeAttribute', function(original, args) {",
"    const name = String(args[0] == null ? '' : args[0]).toLowerCase();",
"    const oldValue = this.hasAttribute && this.hasAttribute(name) ? this.getAttribute(name) : null;",
"    const result = __distillWithSuppressed(() => original.apply(this, args));",
"    if (oldValue !== null)",
"      __distillRecordMutation({type: 'attributes', target: this, attributeName: name, attributeNamespace: null, oldValue});",
"    return result;",
"  });",
"  __distillPatchSetter(Element.prototype, 'innerHTML', function(original, value) {",
"    const oldChildren = Array.from(this.childNodes || []);",
"    __distillWithSuppressed(() => original.call(this, value));",
"    const added = Array.from(this.childNodes || []);",
"    if (oldChildren.length || added.length)",
"      __distillRecordMutation({type: 'childList', target: this, addedNodes: added, removedNodes: oldChildren, previousSibling: null, nextSibling: null});",
"  });",
"}",
"globalThis.__distillPatchClassList = function() {",
"  if (typeof Element === 'undefined' || !document.createElement) return;",
"  let sample = null;",
"  try { sample = document.createElement('div'); } catch (error) {}",
"  if (!sample || !sample.classList) return;",
"  const proto = Object.getPrototypeOf(sample.classList);",
"  if (!proto || proto.__distillPatched) return;",
"  const ownerOf = function(list) {",
"    for (const symbol of Object.getOwnPropertySymbols(list)) {",
"      const value = list[symbol];",
"      if (value && value.nodeType === 1) return value;",
"    }",
"    return null;",
"  };",
"  const classValue = function(owner) {",
"    if (!owner || !owner.getAttributeNode) return null;",
"    const attribute = owner.getAttributeNode('class');",
"    return attribute ? attribute.value : null;",
"  };",
"  const wrap = function(name) {",
"    if (typeof proto[name] !== 'function') return;",
"    const original = proto[name];",
"    try {",
"      Object.defineProperty(proto, name, {",
"        value: function(...args) {",
"          const owner = ownerOf(this);",
"          const before = classValue(owner);",
"          const result = original.apply(this, args);",
"          const after = classValue(owner);",
"          if (owner && before !== after) {",
"            __distillTouch();",
"            __distillRecordMutation({type: 'attributes', target: owner, attributeName: 'class', attributeNamespace: null, oldValue: before});",
"          }",
"          return result;",
"        },",
"        writable: true,",
"        configurable: true",
"      });",
"    } catch (error) {}",
"  };",
"  for (const name of ['add', 'remove', 'toggle', 'replace', 'clear', 'delete']) wrap(name);",
"  proto.__distillPatched = true;",
"};",
"__distillPatchClassList();",
"globalThis.__distillStyles = new WeakMap();",
"globalThis.__distillStyleFor = function(element) {",
"  if (__distillStyles.has(element)) return __distillStyles.get(element);",
"  const normalize = function(name) {",
"    name = String(name || '').trim();",
"    if (name.startsWith('--')) return name;",
"    if (name === 'cssFloat') return 'float';",
"    return name.replace(/[A-Z]/g, match => '-' + match.toLowerCase()).toLowerCase();",
"  };",
"  const parse = function(text) {",
"    const map = Object.create(null);",
"    for (const part of String(text || '').split(';')) {",
"      const at = part.indexOf(':');",
"      if (at < 0) continue;",
"      const name = normalize(part.slice(0, at));",
"      const value = part.slice(at + 1).trim();",
"      if (name && value) map[name] = value;",
"    }",
"    return map;",
"  };",
"  const serialize = function(map) {",
"    return Object.keys(map).map(name => name + ': ' + map[name]).join('; ');",
"  };",
"  let text = element.getAttribute('style') || '';",
"  let map = parse(text);",
"  const sync = function() {",
"    const current = element.getAttribute('style') || '';",
"    if (current !== text) { text = current; map = parse(current); }",
"  };",
"  const write = function() {",
"    const next = serialize(map);",
"    if (next === text) return;",
"    text = next;",
"    if (next) element.setAttribute('style', next);",
"    else if (element.hasAttribute && element.hasAttribute('style')) element.removeAttribute('style');",
"  };",
"  const api = new Proxy({}, {",
"    get(target, property) {",
"      sync();",
"      if (property === 'cssText') return serialize(map);",
"      if (property === 'length') return Object.keys(map).length;",
"      if (property === 'item') return function(index) { const keys = Object.keys(map); return keys[Number(index)] || ''; };",
"      if (property === 'getPropertyValue') return function(name) { sync(); return map[normalize(name)] || ''; };",
"      if (property === 'getPropertyPriority') return function(name) { sync(); return /!important\\s*$/i.test(map[normalize(name)] || '') ? 'important' : ''; };",
"      if (property === 'setProperty') return function(name, value, priority) {",
"        sync();",
"        const key = normalize(name);",
"        if (value == null || value === '') { delete map[key]; }",
"        else map[key] = String(value) + (priority === 'important' ? ' !important' : '');",
"        write();",
"      };",
"      if (property === 'removeProperty') return function(name) {",
"        sync();",
"        const key = normalize(name);",
"        const previous = map[key] || '';",
"        delete map[key];",
"        write();",
"        return previous;",
"      };",
"      if (property === 'toString') return function() { sync(); return serialize(map); };",
"      if (typeof property === 'string') return map[normalize(property)] || '';",
"      return undefined;",
"    },",
"    set(target, property, value) {",
"      sync();",
"      if (property === 'cssText') {",
"        map = parse(String(value || ''));",
"        write();",
"        return true;",
"      }",
"      if (typeof property === 'string') {",
"        const key = normalize(property);",
"        if (value == null || value === '') delete map[key];",
"        else map[key] = String(value);",
"        write();",
"        return true;",
"      }",
"      return true;",
"    },",
"    deleteProperty(target, property) {",
"      sync();",
"      if (typeof property === 'string') { delete map[normalize(property)]; write(); }",
"      return true;",
"    },",
"    ownKeys() { sync(); return Object.keys(map); },",
"    getOwnPropertyDescriptor(target, property) {",
"      sync();",
"      if (typeof property === 'string' && Object.prototype.hasOwnProperty.call(map, normalize(property))) {",
"        return {value: map[normalize(property)], writable: true, enumerable: true, configurable: true};",
"      }",
"      return undefined;",
"    }",
"  });",
"  __distillStyles.set(element, api);",
"  return api;",
"};",
"if (typeof Element !== 'undefined') {",
"  try {",
"    Object.defineProperty(Element.prototype, 'style', {",
"      get() { return __distillStyleFor(this); },",
"      configurable: true",
"    });",
"  } catch (error) {}",
"}",
"globalThis.__distillIntersectionObservers = [];",
"globalThis.__distillIntersectionScheduled = false;",
"globalThis.__distillViewportRect = function(rootElement) {",
"  if (rootElement && rootElement.nodeType === 1 && rootElement.getBoundingClientRect) {",
"    const box = __distillBox(rootElement);",
"    const scrollTop = __distillElementScroll.get(rootElement) || 0;",
"    const scrollLeft = __distillElementScrollX.get(rootElement) || 0;",
"    const left = box.left + scrollLeft;",
"    const top = box.top + scrollTop;",
"    return {x: left, y: top, left, top, width: box.width, height: box.height, right: left + box.width, bottom: top + box.height};",
"  }",
"  const viewport = __distillViewport;",
"  const left = __distillScroll.x || 0;",
"  const top = __distillScroll.y || 0;",
"  return {x: left, y: top, left, top, width: viewport.width, height: viewport.height, right: left + viewport.width, bottom: top + viewport.height};",
"};",
"globalThis.__distillIntersection = function(target, options) {",
"  const box = __distillBox(target);",
"  const viewport = __distillViewportRect(options && options.root);",
"  const rawMargin = String((options && options.rootMargin) || '0px').trim().split(/\\s+/);",
"  const margin = rawMargin.map((value, index) => __distillPx(value, (index === 0 || index === 2) ? viewport.height : viewport.width) || 0);",
"  const topMargin = margin[0] || 0;",
"  const rightMargin = margin.length > 1 ? margin[1] : topMargin;",
"  const bottomMargin = margin.length > 2 ? margin[2] : topMargin;",
"  const leftMargin = margin.length > 3 ? margin[3] : rightMargin;",
"  const root = {x: viewport.left - leftMargin, y: viewport.top - topMargin, left: viewport.left - leftMargin, top: viewport.top - topMargin, width: viewport.width + leftMargin + rightMargin, height: viewport.height + topMargin + bottomMargin, right: viewport.right + rightMargin, bottom: viewport.bottom + bottomMargin};",
"  const left = Math.max(box.left, root.left);",
"  const top = Math.max(box.top, root.top);",
"  const right = Math.min(box.right, root.right);",
"  const bottom = Math.min(box.bottom, root.bottom);",
"  const width = Math.max(0, right - left);",
"  const height = Math.max(0, bottom - top);",
"  const area = Math.max(0, box.width * box.height);",
"  const ratio = area > 0 ? Math.min(1, (width * height) / area) : 0;",
"  const style = __distillComputed(target);",
"  const visible = style.display !== 'none' && style.visibility !== 'hidden' && width > 0 && height > 0;",
"  return {target, boundingClientRect: box, intersectionRect: {x: left, y: top, left, top, width, height, right, bottom}, rootBounds: root, intersectionRatio: visible ? ratio : 0, isIntersecting: visible, time: (typeof performance !== 'undefined' ? performance.now() : 0)};",
"};",
"globalThis.__distillUpdateIntersections = function() {",
"  for (const observer of __distillIntersectionObservers.slice()) {",
"    if (!observer.__disconnected) observer.__update();",
"  }",
"};",
"globalThis.IntersectionObserver = class {",
"  constructor(callback, options) {",
"    this.callback = callback;",
"    this.options = options || {};",
"    this.root = this.options.root || null;",
"    const rawThreshold = this.options.threshold;",
"    const thresholds = (Array.isArray(rawThreshold) ? rawThreshold : [rawThreshold == null ? 0 : rawThreshold])",
"      .map(Number).filter(value => !isNaN(value) && value >= 0 && value <= 1).sort((left, right) => left - right);",
"    this.__thresholds = thresholds.length ? thresholds : [0];",
"    this.__targets = [];",
"    this.__last = new Map();",
"    this.__disconnected = false;",
"    if (!__distillIntersectionObservers.includes(this)) __distillIntersectionObservers.push(this);",
"  }",
"  observe(target) {",
"    if (!target || this.__targets.includes(target)) return;",
"    this.__targets.push(target);",
"    const entry = __distillIntersection(target, this.options);",
"    entry.isIntersecting = true;",
"    entry.intersectionRatio = 1;",
"    this.__last.set(target, {intersecting: true, threshold: this.__thresholds.length - 1});",
"    try { this.callback([entry], this); } catch (error) {}",
"  }",
"  unobserve(target) {",
"    this.__targets = this.__targets.filter(item => item !== target);",
"    this.__last.delete(target);",
"  }",
"  disconnect() {",
"    this.__targets = [];",
"    this.__last.clear();",
"    this.__disconnected = true;",
"    const at = __distillIntersectionObservers.indexOf(this);",
"    if (at >= 0) __distillIntersectionObservers.splice(at, 1);",
"  }",
"  takeRecords() { return []; }",
"  __update() {",
"    const entries = [];",
"    for (const target of this.__targets) {",
"      const entry = __distillIntersection(target, this.options);",
"      const ratio = entry.isIntersecting ? entry.intersectionRatio : 0;",
"      let threshold = 0;",
"      for (let i = 0; i < this.__thresholds.length; ++i) if (ratio >= this.__thresholds[i]) threshold = i;",
"      const now = {intersecting: !!entry.isIntersecting, threshold};",
"      const previous = this.__last.get(target);",
"      if (!previous || previous.intersecting !== now.intersecting || previous.threshold !== now.threshold) {",
"        this.__last.set(target, now);",
"        entries.push(entry);",
"      }",
"    }",
"    if (entries.length) {",
"      try { this.callback(entries, this); } catch (error) {}",
"    }",
"  }",
"};",
"__setWindow('IntersectionObserver', IntersectionObserver);",
"globalThis.__distillResizeObservers = [];",
"globalThis.ResizeObserver = class {",
"  constructor(callback) {",
"    this.callback = callback;",
"    this.__targets = [];",
"    this.__last = new Map();",
"    if (!__distillResizeObservers.includes(this)) __distillResizeObservers.push(this);",
"  }",
"  observe(target) {",
"    if (!target || this.__targets.includes(target)) return;",
"    this.__targets.push(target);",
"    const entry = this.__entry(target);",
"    this.__last.set(target, {width: entry.contentRect.width, height: entry.contentRect.height});",
"    try { this.callback([entry], this); } catch (error) {}",
"  }",
"  unobserve(target) { this.__targets = this.__targets.filter(item => item !== target); this.__last.delete(target); }",
"  disconnect() {",
"    this.__targets = [];",
"    this.__last.clear();",
"    const at = __distillResizeObservers.indexOf(this);",
"    if (at >= 0) __distillResizeObservers.splice(at, 1);",
"  }",
"  __entry(target) {",
"    const box = __distillBox(target);",
"    return {target, contentRect: {x: box.x, y: box.y, top: box.top, left: box.left, width: box.width, height: box.height, right: box.right, bottom: box.bottom}, borderBoxSize: [{inlineSize: box.width, blockSize: box.height}], contentBoxSize: [{inlineSize: box.width, blockSize: box.height}]};",
"  }",
"  __update() {",
"    const entries = [];",
"    for (const target of this.__targets) {",
"      const entry = this.__entry(target);",
"      const previous = this.__last.get(target);",
"      if (!previous || Math.abs(previous.width - entry.contentRect.width) > 0.5 || Math.abs(previous.height - entry.contentRect.height) > 0.5) {",
"        this.__last.set(target, {width: entry.contentRect.width, height: entry.contentRect.height});",
"        entries.push(entry);",
"      }",
"    }",
"    if (entries.length) {",
"      try { this.callback(entries, this); } catch (error) {}",
"    }",
"  }",
"};",
"globalThis.__distillUpdateResizeObservers = function() {",
"  for (const observer of __distillResizeObservers.slice()) observer.__update();",
"};",
"__setWindow('ResizeObserver', ResizeObserver);",
"__setWindow('MutationObserver', MutationObserver);",
"globalThis.XMLHttpRequest = class { constructor() { this.readyState=0; this.status=0; this.responseText=''; this.responseURL=''; this.onreadystatechange=null; this.onload=null; this.onerror=null; this._headers=Object.create(null); this._responseHeaders=Object.create(null); } open(method,url,async=true) { this._method=method || 'GET'; this._url=url; this._async=async; this.readyState=1; } setRequestHeader(name,value) { const key=String(name).toLowerCase(); this._headers[key]=this._headers[key] ? this._headers[key]+', '+String(value) : String(value); } getResponseHeader(name) { return this._responseHeaders[String(name).toLowerCase()] || null; } getAllResponseHeaders() { return Object.keys(this._responseHeaders).map(k=>k+': '+this._responseHeaders[k]).join('\\r\\n'); } send(body) { fetch(this._url,{method:this._method,body,headers:this._headers}).then(r => { this.status=r.status; this.responseURL=r.url || this._url; r.headers.forEach((v,k)=>{this._responseHeaders[k.toLowerCase()]=v;}); return r.text(); }).then(t => { this.responseText=t; this.readyState=4; if (this.onreadystatechange) this.onreadystatechange(); if (this.onload) this.onload(); }).catch(error => { if (this.onerror) this.onerror(error); }); } };",
"__setWindow('XMLHttpRequest', XMLHttpRequest); __setWindow('IntersectionObserver', IntersectionObserver); __setWindow('MutationObserver', MutationObserver);",
/* Audio is a no-op that remembers what it was handed. A page whose player is
   built in script would otherwise throw mid-settle and take the rest of the
   page down with it, so this is content fidelity first; the recorded URLs are
   reported as diagnostics, and never become media references -- the reader
   plays declarative sources only. See src/documents/MEDIA_PLAYBACK_PLAN.md. */
"globalThis.__distillScriptAudio = [];",
"globalThis.Audio = class { constructor(src) { this.src = src == null ? '' : String(src); if (this.src) __distillScriptAudio.push(this.src); this.currentTime=0; this.duration=NaN; this.paused=true; this.ended=false; this.volume=1; this.muted=false; this.loop=false; this.autoplay=false; this.preload='none'; this.readyState=0; this.networkState=0; this.crossOrigin=null; this.error=null; this.__listeners=Object.create(null); } play() { this.paused=false; return Promise.resolve(); } pause() { this.paused=true; } load() {} canPlayType() { return ''; } addEventListener(type, callback) { if (typeof callback !== 'function') return; (this.__listeners[type] = this.__listeners[type] || []).push(callback); } removeEventListener(type, callback) { const list=this.__listeners[type]; if (list) this.__listeners[type]=list.filter(item => item !== callback); } dispatchEvent(event) { const list=this.__listeners[event && event.type]; if (list) for (const callback of list.slice()) callback.call(this, event); return true; } }; __setWindow('Audio', Audio);",
/* The same courtesy for declarative media elements: linkedom parses <audio>
   and <video> but gives them no playback methods, and a script calling play()
   on one is ordinary. Patch the prototypes where they exist, the nodes the
   document already has, and anything created later. */
"globalThis.__distillMediaMethods = function(node) { if (!node || typeof node.play === 'function') return node; node.play = function() { return Promise.resolve(); }; node.pause = function() {}; node.load = function() {}; node.canPlayType = function() { return ''; }; return node; };",
"for (const name of ['HTMLMediaElement','HTMLAudioElement','HTMLVideoElement']) try { const type=globalThis[name]; if (type && type.prototype) __distillMediaMethods(type.prototype); } catch (e) {}",
"try { for (const node of document.querySelectorAll('audio,video')) __distillMediaMethods(node); } catch (e) {}",
"if (document.createElement) { const __createElement=document.createElement.bind(document); document.createElement=function(name, options) { const node=__createElement(name, options); const tag=String(name || '').toLowerCase(); if (tag === 'audio' || tag === 'video') __distillMediaMethods(node); return node; }; }",
"__setWindow('Node', globalThis.Node || {ELEMENT_NODE:1,TEXT_NODE:3,DOCUMENT_NODE:9,DOCUMENT_FRAGMENT_NODE:11});",
};

static bool evaluate(Engine *engine, const char *source, size_t length,
                     const char *filename, int flags, JSValueConst parser_script)
{
    if (++engine->scripts_run > engine->max_scripts) return false;
    JSContext *ctx = engine->context;
    if (!JS_IsUndefined(parser_script))
        JS_SetPropertyStr(ctx, engine->document, "currentScript", JS_DupValue(ctx, parser_script));
    JSValue result = JS_Eval(ctx, source, length, filename, flags);
    bool ok = !JS_IsException(result);
    if (!ok) note_exception(engine, filename);
    JS_FreeValue(ctx, result);
    if (!JS_IsUndefined(parser_script)) {
        JSValue flush = JS_GetPropertyStr(ctx, engine->global, "__distillFlushWrite");
        result = JS_Call(ctx, flush, JS_UNDEFINED, 0, NULL);
        if (JS_IsException(result)) note_exception(engine, "document.write");
        JS_FreeValue(ctx, result);
        JS_FreeValue(ctx, flush);
    }
    execute_jobs(engine);
    return ok;
}

static void process_async_scripts(Engine *engine)
{
    for (;;) {
        Request *next = NULL;
        for (size_t i = 0; i < engine->requests.length; ++i) {
            Request *request = engine->requests.items[i];
            if (request->kind == REQUEST_ASYNC_SCRIPT && !request->async_evaluated &&
                request->async_order == engine->async_next_order) {
                next = request;
                break;
            }
        }
        if (!next || !next->completed) return;
        next->async_evaluated = true;
        ++engine->async_next_order;
        if (next->body.length && next->body.data) {
            int flags = next->module_script ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
            evaluate(engine, next->body.data, next->body.length, next->url, flags, JS_UNDEFINED);
        }
    }
}

static bool load_linkedom(Engine *engine, const DBuffer *html)
{
    /* Bootstrap the DOM without spending a page-script slot. */
    JSValue intl = JS_Eval(engine->context, INTL_JS, sizeof(INTL_JS) - 1,
                          "distill-intl.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(intl)) {
        note_exception(engine, "distill-intl.js");
        return false;
    }
    JS_FreeValue(engine->context, intl);

    /* Compiled at build time (embedded_js.h); read, not parsed. */
    uint64_t load_started = clock_ms();
    JSValue module_value = JS_ReadObject(engine->context, distill_js_linkedom,
                                         distill_js_linkedom_size, JS_READ_OBJ_BYTECODE);
    run_stats.linkedom_load_ms += clock_ms() - load_started;
    if (JS_IsException(module_value)) { note_exception(engine, "linkedom load"); return false; }
    if (JS_ResolveModule(engine->context, module_value) < 0) {
        note_exception(engine, "linkedom resolve");
        JS_FreeValue(engine->context, module_value);
        return false;
    }
    JSModuleDef *module = JS_VALUE_GET_PTR(module_value);
    JSValue evaluated = JS_EvalFunction(engine->context, JS_DupValue(engine->context, module_value));
    if (JS_IsException(evaluated)) note_exception(engine, "linkedom evaluate");
    JS_FreeValue(engine->context, evaluated);
    execute_jobs(engine);
    JSValue namespace_value = JS_GetModuleNamespace(engine->context, module);
    JSValue parse = JS_GetPropertyStr(engine->context, namespace_value, "parseHTML");
    JSValue html_value = js_strn(engine->context, html->data, html->length);
    JSValue dom_window = JS_Call(engine->context, parse, JS_UNDEFINED, 1, &html_value);
    JS_FreeValue(engine->context, html_value);
    JS_FreeValue(engine->context, parse);
    JS_FreeValue(engine->context, namespace_value);
    JS_FreeValue(engine->context, module_value);
    if (JS_IsException(dom_window)) { note_exception(engine, "linkedom parseHTML"); return false; }
    engine->document = JS_GetPropertyStr(engine->context, dom_window, "document");
    /* In a browser Window is also the JavaScript global object. Keeping a
       separate object makes globals installed by bundles invisible through
       window/self, which breaks common application bootstraps. */
    engine->window = JS_DupValue(engine->context, engine->global);
    const char *constructors[] = {
        "Element", "Node", "Event", "HTMLElement", "HTMLDocument",
        "HTMLAnchorElement", "HTMLImageElement", "HTMLFormElement", "HTMLIFrameElement"
    };
    for (size_t i = 0; i < sizeof(constructors) / sizeof(constructors[0]); ++i) {
        JSValue value = JS_GetPropertyStr(engine->context, dom_window, constructors[i]);
        if (!JS_IsUndefined(value)) JS_SetPropertyStr(engine->context, engine->window, constructors[i], value);
        else JS_FreeValue(engine->context, value);
    }
    JS_FreeValue(engine->context, dom_window);
    JS_SetPropertyStr(engine->context, engine->global, "window",
                      JS_DupValue(engine->context, engine->window));
    JS_SetPropertyStr(engine->context, engine->global, "document",
                      JS_DupValue(engine->context, engine->document));
    return true;
}

static JSValue make_location(Engine *engine)
{
    JSContext *ctx = engine->context;
    const char *url = engine->source_url;
    char *origin = url_origin(url);
    char *path = url_path(url);
    const char *query_start = strchr(url, '?');
    const char *hash_start = strchr(url, '#');
    const char *query_end = hash_start && query_start && hash_start > query_start ? hash_start : NULL;
    char *search = query_start ? d_strndup(query_start, query_end ? (size_t)(query_end - query_start) : strlen(query_start)) : d_strdup("");
    char *hash = hash_start ? d_strdup(hash_start) : d_strdup("");
    const char *colon = strchr(url, ':');
    char *protocol = colon ? d_strndup(url, (size_t)(colon - url + 1)) : d_strdup("");
    char *host = d_starts(origin, protocol) ? d_strdup(origin + strlen(protocol)) : d_strdup(origin);
    char *hostname = d_strdup(host);
    char *port = d_strdup("");
    if (hostname[0] == '[') {
        char *end = strchr(hostname, ']');
        if (end && end[1] == ':') {
            free(port);
            port = d_strdup(end + 2);
            end[1] = '\0';
        }
    } else {
        char *colon_port = strrchr(hostname, ':');
        if (colon_port) {
            free(port);
            port = d_strdup(colon_port + 1);
            *colon_port = '\0';
        }
    }
    JSValue location = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, location, "href", js_str(ctx, url));
    JS_SetPropertyStr(ctx, location, "protocol", js_str(ctx, protocol));
    JS_SetPropertyStr(ctx, location, "host", js_str(ctx, host));
    JS_SetPropertyStr(ctx, location, "hostname", js_str(ctx, hostname));
    JS_SetPropertyStr(ctx, location, "port", js_str(ctx, port));
    JS_SetPropertyStr(ctx, location, "pathname", js_str(ctx, path));
    JS_SetPropertyStr(ctx, location, "search", js_str(ctx, search));
    JS_SetPropertyStr(ctx, location, "hash", js_str(ctx, hash));
    free(origin); free(path); free(search); free(hash); free(protocol);
    free(host); free(hostname); free(port);
    return location;
}

static bool install_host(Engine *engine)
{
    JSContext *ctx = engine->context;
    JS_SetPropertyStr(ctx, engine->global, "location", make_location(engine));
    JS_SetPropertyStr(ctx, engine->window, "location", JS_GetPropertyStr(ctx, engine->global, "location"));
    JS_SetPropertyStr(ctx, engine->document, "location", JS_GetPropertyStr(ctx, engine->global, "location"));
    JS_SetPropertyStr(ctx, engine->global, "__distillFetch",
                      JS_NewCFunction(ctx, fetch_callback, "__distillFetch", 2));
    JS_SetPropertyStr(ctx, engine->global, "__distillNavigate",
                      JS_NewCFunction(ctx, navigate_callback, "__distillNavigate", 2));
    JS_SetPropertyStr(ctx, engine->global, "__distillHistory",
                      JS_NewCFunction(ctx, history_navigate_callback, "__distillHistory", 1));
    JS_SetPropertyStr(ctx, engine->global, "__distillCookieGet",
                      JS_NewCFunction(ctx, cookie_get_callback, "__distillCookieGet", 0));
    JS_SetPropertyStr(ctx, engine->global, "__distillCookieSet",
                      JS_NewCFunction(ctx, cookie_set_callback, "__distillCookieSet", 1));
    JS_SetPropertyStr(ctx, engine->global, "__distillStorageRead",
                      JS_NewCFunction(ctx, storage_read_callback, "__distillStorageRead", 0));
    JS_SetPropertyStr(ctx, engine->global, "__distillStorageWrite",
                      JS_NewCFunction(ctx, storage_write_callback, "__distillStorageWrite", 1));
    JS_SetPropertyStr(ctx, engine->global, "setTimeout", JS_NewCFunctionMagic(ctx, timer_callback, "setTimeout", 2, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, engine->global, "setInterval", JS_NewCFunctionMagic(ctx, timer_callback, "setInterval", 2, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, engine->global, "clearTimeout", JS_NewCFunctionMagic(ctx, clear_timer_callback, "clearTimeout", 1, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, engine->global, "clearInterval", JS_NewCFunctionMagic(ctx, clear_timer_callback, "clearInterval", 1, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, engine->global, "requestAnimationFrame", JS_NewCFunction(ctx, request_animation_frame, "requestAnimationFrame", 1));
    JSValue console = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, console, "log", JS_NewCFunctionMagic(ctx, console_callback, "log", 0, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, console, "error", JS_NewCFunctionMagic(ctx, console_callback, "error", 0, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, engine->global, "console", console);
    DBuffer script;
    dbuf_init(&script);
    for (size_t i = 0; i < sizeof(HOST_JS) / sizeof(HOST_JS[0]); ++i) dbuf_puts(&script, HOST_JS[i]);
    bool ok = evaluate(engine, script.data, script.length, "distill-host.js", JS_EVAL_TYPE_GLOBAL,
                       JS_UNDEFINED);
    dbuf_free(&script);
    if (!ok) return false;
    dbuf_init(&script);
    for (size_t i = 0; i < sizeof(BROWSER_API_JS) / sizeof(BROWSER_API_JS[0]); ++i)
        dbuf_puts(&script, BROWSER_API_JS[i]);
    for (size_t i = 0; i < sizeof(WEBCRYPTO_JS) / sizeof(WEBCRYPTO_JS[0]); ++i)
        dbuf_puts(&script, WEBCRYPTO_JS[i]);
    ok = evaluate(engine, script.data, script.length, "distill-browser-api.js",
                  JS_EVAL_TYPE_GLOBAL, JS_UNDEFINED);
    dbuf_free(&script);
    return ok;
}

static bool discover_scripts(Engine *engine)
{
    const char *source =
        "Array.from(document.querySelectorAll('script')).map(s => ({node:s, src:s.getAttribute('src') || '', async:s.hasAttribute('async'), defer:s.hasAttribute('defer'), nomodule:s.hasAttribute('nomodule'), text:s.textContent || '', type:s.getAttribute('type') || ''}))";
    JSValue scripts = JS_Eval(engine->context, source, strlen(source), "distill-scripts.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(scripts)) { note_exception(engine, "script discovery"); return false; }
    JSValue deferred = JS_NewArray(engine->context);
    uint32_t deferred_count = 0;
    int64_t length = 0;
    JS_GetLength(engine->context, scripts, &length);
    for (int64_t i = 0; i < length; ++i) {
        JSValue spec = JS_GetPropertyUint32(engine->context, scripts, (uint32_t)i);
        JSValue node = JS_GetPropertyStr(engine->context, spec, "node");
        JS_SetPropertyStr(engine->context, node, "__distillProcessed", JS_NewBool(engine->context, true));
        JSValue src_value = JS_GetPropertyStr(engine->context, spec, "src");
        JSValue async_value = JS_GetPropertyStr(engine->context, spec, "async");
        JSValue defer_value = JS_GetPropertyStr(engine->context, spec, "defer");
        JSValue text_value = JS_GetPropertyStr(engine->context, spec, "text");
        JSValue type_value = JS_GetPropertyStr(engine->context, spec, "type");
        JSValue nomodule_value = JS_GetPropertyStr(engine->context, spec, "nomodule");
        char *src = js_string(engine->context, src_value);
        char *code = js_string(engine->context, text_value);
        char *type = js_string(engine->context, type_value);
        bool is_async = JS_ToBool(engine->context, async_value);
        bool is_defer = JS_ToBool(engine->context, defer_value);
        bool is_nomodule = JS_ToBool(engine->context, nomodule_value);
        JS_FreeValue(engine->context, src_value); JS_FreeValue(engine->context, async_value);
        JS_FreeValue(engine->context, defer_value); JS_FreeValue(engine->context, text_value);
        JS_FreeValue(engine->context, type_value); JS_FreeValue(engine->context, nomodule_value);
        JS_FreeValue(engine->context, spec);
        /* A page that ships a module bundle and a nomodule fallback expects a
           module-capable client to run exactly one of them. Running both
           initialises the same framework twice. */
        if (d_contains(type, "json") || is_nomodule) {
            JS_FreeValue(engine->context, node);
            free(src); free(code); free(type); continue;
        }
        bool module_script = d_eq(type, "module") || d_eq(type, "text/javascript;module");
        char *url = src[0] ? resolve_url(engine->base_url, src) : NULL;
        if (is_async && url) {
            ++engine->async_pending;
            Request *request = start_request(engine, REQUEST_ASYNC_SCRIPT, url, "GET", NULL, 0,
                                             NULL, false, false, false, REDIRECT_FOLLOW,
                                             JS_UNDEFINED);
            if (!request) {
                --engine->async_pending;
            } else {
                request->module_script = module_script;
                request->async_order = engine->async_sequence++;
            }
        } else if (is_defer) {
            if (url) {
                DBuffer body; long status = 0;
                if (fetch_sync(engine, url, &body, &status, NULL)) {
                    free(code); code = d_strndup(body.data, body.length); dbuf_free(&body);
                }
            }
            JS_SetPropertyUint32(engine->context, deferred, deferred_count++, js_str(engine->context, code));
        } else {
            if (url) {
                DBuffer body; long status = 0;
                if (fetch_sync(engine, url, &body, &status, NULL)) {
                    free(code); code = d_strndup(body.data, body.length); dbuf_free(&body);
                }
            }
            if (*code) evaluate(engine, code, strlen(code), url ? url : "distill-inline.js",
                                module_script ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL,
                                module_script || is_async ? JS_UNDEFINED : node);
        }
        JS_FreeValue(engine->context, node);
        free(src); free(code); free(type); free(url);
    }
    for (uint32_t i = 0; i < deferred_count; ++i) {
        JSValue code_value = JS_GetPropertyUint32(engine->context, deferred, i);
        char *code = js_string(engine->context, code_value);
        evaluate(engine, code, strlen(code), "distill-defer.js", JS_EVAL_TYPE_GLOBAL, JS_UNDEFINED);
        free(code); JS_FreeValue(engine->context, code_value);
    }
    JS_FreeValue(engine->context, deferred);
    JS_FreeValue(engine->context, scripts);

    for (size_t pass = 0; pass < 64; ++pass) {
        const char *dynamic_source =
            "Array.from(document.querySelectorAll('script')).filter(s => !s.__distillProcessed).map(s => ({node:s, src:s.getAttribute('src') || '', text:s.textContent || '', type:s.getAttribute('type') || ''}))";
        JSValue dynamic = JS_Eval(engine->context, dynamic_source, strlen(dynamic_source),
                                  "distill-dynamic-scripts.js", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(dynamic)) {
            note_exception(engine, "dynamic script discovery");
            JS_FreeValue(engine->context, dynamic);
            return false;
        }
        int64_t dynamic_length = 0;
        JS_GetLength(engine->context, dynamic, &dynamic_length);
        if (!dynamic_length) {
            JS_FreeValue(engine->context, dynamic);
            break;
        }
        for (int64_t i = 0; i < dynamic_length; ++i) {
            JSValue spec = JS_GetPropertyUint32(engine->context, dynamic, (uint32_t)i);
            JSValue node = JS_GetPropertyStr(engine->context, spec, "node");
            JS_SetPropertyStr(engine->context, node, "__distillProcessed", JS_NewBool(engine->context, true));
            JSValue src_value = JS_GetPropertyStr(engine->context, spec, "src");
            JSValue text_value = JS_GetPropertyStr(engine->context, spec, "text");
            JSValue type_value = JS_GetPropertyStr(engine->context, spec, "type");
            char *src = js_string(engine->context, src_value);
            char *code = js_string(engine->context, text_value);
            char *type = js_string(engine->context, type_value);
            JS_FreeValue(engine->context, src_value);
            JS_FreeValue(engine->context, text_value); JS_FreeValue(engine->context, type_value);
            JS_FreeValue(engine->context, spec);
            char *url = src[0] ? resolve_url(engine->base_url, src) : NULL;
            if (url) {
                DBuffer body; long status = 0;
                if (fetch_sync(engine, url, &body, &status, NULL)) {
                    free(code); code = d_strndup(body.data, body.length); dbuf_free(&body);
                }
            }
            bool ok = true;
            if (!d_contains(type, "json") && *code) {
                int flags = d_eq(type, "module") || d_eq(type, "text/javascript;module")
                    ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
                ok = evaluate(engine, code, strlen(code), url ? url : "distill-dynamic.js", flags,
                              JS_UNDEFINED);
            }
            JSValue onload = JS_GetPropertyStr(engine->context, node, "onload");
            if (ok && JS_IsFunction(engine->context, onload)) {
                JSValue result = JS_Call(engine->context, onload, node, 0, NULL);
                if (JS_IsException(result)) note_exception(engine, url ? url : "dynamic script load");
                JS_FreeValue(engine->context, result);
            }
            JS_FreeValue(engine->context, onload);
            JS_FreeValue(engine->context, node);
            free(src); free(code); free(type); free(url);
        }
        JS_FreeValue(engine->context, dynamic);
    }
    JS_SetPropertyStr(engine->context, engine->document, "readyState", js_str(engine->context, "interactive"));
    dispatch_host_event(engine, "document", "readystatechange");
    dispatch_host_event(engine, "document", "DOMContentLoaded");
    execute_jobs(engine);
    return true;
}

static bool request_in_flight(const Engine *engine)
{
    for (size_t i = 0; i < engine->requests.length; ++i)
        if (!engine->requests.items[i]->completed) return true;
    return false;
}

static bool timer_due_by(const Engine *engine, uint64_t limit, bool one_shot)
{
    for (size_t i = 0; i < engine->timers.length; ++i) {
        const Timer *timer = &engine->timers.items[i];
        if (!timer->cancelled && !timer->recurring && (!one_shot || !timer->interval) &&
            timer->due <= limit) return true;
    }
    return false;
}

static bool page_content_pending(Engine *engine)
{
    JSContext *ctx = engine->context;
    JSValue probe = JS_GetPropertyStr(ctx, engine->global, "__distillContentPending");
    JSValue value = JS_Call(ctx, probe, JS_UNDEFINED, 0, NULL);
    bool pending = JS_IsBool(value) && JS_ToBool(ctx, value);
    if (JS_IsException(value)) JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, probe);
    return pending;
}

static void dispatch_load_if_ready(Engine *engine)
{
    if (engine->load_sent || engine->async_pending != 0) return;
    engine->load_sent = true;
    JS_SetPropertyStr(engine->context, engine->document, "readyState", js_str(engine->context, "complete"));
    dispatch_host_event(engine, "document", "readystatechange");
    dispatch_host_event(engine, "window", "load");
    execute_jobs(engine);
}

/* Recognising a bot challenge is not solving one. A challenge shell runs its
   own scripts, which otherwise consume the whole settle budget before the run
   can report that no content was ever available.

   Every marker here was checked against pages that do serve content, because
   the cost of a false positive is high: it would skip the scripts of a
   working page. Vendor script names are deliberately NOT used. Airbnb names
   DataDome and Product Hunt loads Cloudflare's challenge-platform precursor
   while both serve full pages; only strings unique to an interstitial
   qualify. The size guard is the second line of defence -- a challenge shell
   served challenge shell is a small document, so a large one is never
   classified from its markup alone however its scripts are named.

   The limit differs by caller. Before scripts run, the decision is
   destructive -- it skips the page's scripts -- so the served document must
   also be small. After settling, the decision only labels the exit status, and
   a challenge that renders itself from script has by then grown well past the
   served size, so the larger limit applies. */
#define DISTILL_CHALLENGE_SERVED_BYTES 131072
#define DISTILL_CHALLENGE_SETTLED_BYTES 1048576

static const char *google_search_challenge(const char *url, const char *original,
                                           const char *html, size_t length)
{
    if (!google_web_url(url)) return NULL;
    char *path = url_path(url);
    bool captcha = d_starts(path, "/sorry/") && google_page_url(original, "/search");
    bool search = d_eq(path, "/search");
    free(path);
    if (captcha) return "google-unusual-traffic";

    if (!search || !html || length > DISTILL_CHALLENGE_SETTLED_BYTES) return NULL;
    const char *noscript = strstr(html, "<noscript");
    if (!noscript) return NULL;
    const char *end = strstr(noscript, "</noscript>");
    const char *retry = strstr(noscript, "/httpservice/retry/enablejs?");
    return end && retry && retry < end ? "google-search-interstitial" : NULL;
}

static char *duckduckgo_challenge_url(const char *url, const char *html, size_t length)
{
    if (!is_http_url(url) || !html || length > DISTILL_CHALLENGE_SERVED_BYTES ||
        !strstr(html, "id=\"challenge-form\"") || !strstr(html, "/anomaly.js?") ||
        !strstr(html, "anomaly-modal"))
        return NULL;

    char *host = url_cookie_domain(url);
    bool duckduckgo = d_ieq(host, "html.duckduckgo.com") || d_ieq(host, "lite.duckduckgo.com") ||
                     d_ieq(host, "duckduckgo.com") || d_ieq(host, "www.duckduckgo.com");
    free(host);
    if (!duckduckgo) return NULL;

    const char *query = strpbrk(url, "?#");
    if (!query || *query != '?') return d_strdup("https://duckduckgo.com/");
    return d_cat2("https://duckduckgo.com/", query);
}

static const char *challenge_kind(const char *data, size_t length, size_t limit)
{
    static const struct { const char *mark; const char *name; } marks[] = {
        {"cf-browser-verification", "cloudflare"},
        {"cf_chl_opt", "cloudflare"},
        {"just a moment...", "cloudflare"},
        {"checking your browser before accessing", "cloudflare"},
        {"prove your humanity", "humanity-check"},
        {"pardon the interruption", "bot-mitigation"},
        {"px-captcha", "perimeterx"},
        {"_px_captcha", "perimeterx"},
        {"vercel security checkpoint", "vercel-security-checkpoint"},
        {"enable javascript to continue", "vercel-security-checkpoint"},
        {"captcha-delivery.com", "datadome"},
        {"awswafcookiedomainlist", "aws-waf"},
        {"window.gokuprops", "aws-waf"},
    };
    if (!data || !length || length > limit) return NULL;
    char *lower = d_strndup(data, length);
    for (char *p = lower; *p; ++p) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    const char *found = NULL;
    for (size_t i = 0; i < sizeof(marks) / sizeof(*marks) && !found; ++i) {
        if (strstr(lower, marks[i].mark)) found = marks[i].name;
    }
    free(lower);
    return found;
}

static void settle(Engine *engine)
{
    uint64_t loading_deadline = 0;
    for (;;) {
        process_network(engine);
        process_async_scripts(engine);
        execute_jobs(engine);
        run_timers(engine);
        execute_jobs(engine);
        dispatch_load_if_ready(engine);
        if (engine->progress && engine->cap_ms) {
            /* The settle budget is the one bound this phase cannot exceed, so
               it is what the band is measured against. Settling early -- which
               is the common case -- simply ends the phase ahead of the bar. */
            uint64_t elapsed = clock_ms() - engine->started;
            if (elapsed > engine->cap_ms) elapsed = engine->cap_ms;
            uint64_t span = PROGRESS_SCRIPTS_END - PROGRESS_FETCH_END;
            report_progress(engine, PROGRESS_FETCH_END + (int)(span * elapsed / engine->cap_ms),
                            "scripts");
        }
        if (clock_ms() - engine->started >= engine->cap_ms) {
            engine->cap_hit = true;
            break;
        }
        uint64_t now = clock_ms();
        if (!request_in_flight(engine) && !JS_IsJobPending(engine->runtime) &&
            !timer_due_by(engine, now + 500, false)) {
            /* Give a loading shell one bounded grace period for delayed work. */
            uint64_t limit = now + 1500;
            uint64_t cap = engine->started + engine->cap_ms;
            if (limit > cap) limit = cap;
            if (!loading_deadline && timer_due_by(engine, limit, true) && page_content_pending(engine))
                loading_deadline = limit;
            if (now >= loading_deadline || !timer_due_by(engine, loading_deadline, true)) break;
        }
        d_clock_sleep_ms(10);
    }
}

static char *serialize_document(Engine *engine)
{
    JSValue value = JS_Eval(engine->context, "document.toString()", strlen("document.toString()"),
                            "distill-serialize.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(value)) { note_exception(engine, "serialize"); return d_strdup(""); }
    char *out = js_string(engine->context, value);
    JS_FreeValue(engine->context, value);
    return out;
}

#ifndef DISTILL_NO_EXTRACT
#include "extraction.inc"
#else
static char *run_extraction(Engine *engine, const char *serialized, bool include_readability)
{
    (void)engine; (void)serialized; (void)include_readability;
    return d_strdup("{\"schema\":1,\"readability\":null}");
}
#endif

/* A page can be useful before its scripts run and empty after a framework
   crashes. Keep the two extraction results separate until there is enough
   evidence to choose one. These scores are deliberately content-oriented:
   navigation links and a document title help, but do not outweigh readable
   blocks. */
typedef struct {
    long score;
    size_t blocks;
    size_t characters;
    size_t links;
    size_t media;
    bool useful;
    bool error_like;
    bool has_body;
} ExtractionCandidate;

static int64_t candidate_array_length(Engine *engine, JSValueConst value)
{
    return json_array_length_for_context(engine->context, value);
}

static char *candidate_string(Engine *engine, JSValueConst object, const char *name)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    char *result = JS_IsUndefined(value) || JS_IsNull(value)
                       ? d_strdup("") : js_string(engine->context, value);
    JS_FreeValue(engine->context, value);
    return result;
}

static bool candidate_error_text(const char *text)
{
    char *lower = d_lower(text);
    bool result = d_contains(lower, "application error") ||
                  d_contains(lower, "something went wrong") ||
                  d_contains(lower, "internal server error") ||
                  d_contains(lower, "checking your browser") ||
                  d_contains(lower, "enable javascript") ||
                  d_contains(lower, "javascript is required") ||
                  d_contains(lower, "page could not be loaded");
    free(lower);
    return result;
}

static ExtractionCandidate score_extraction(Engine *engine, const char *json)
{
    ExtractionCandidate score = {0};
    JSValue parsed = JS_ParseJSON(engine->context, json ? json : "", json ? strlen(json) : 0,
                                  "distill-candidate.json");
    if (JS_IsException(parsed)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        return score;
    }
    JSValue blocks = JS_GetPropertyStr(engine->context, parsed, "blocks");
    int64_t block_count = candidate_array_length(engine, blocks);
    bool any_error = false;
    unsigned linked_headings = 0;
    for (int64_t i = 0; i < block_count; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)i);
        char *text = candidate_string(engine, block, "text");
        if (*text) {
            ++score.blocks;
            size_t length = strlen(text);
            if (candidate_error_text(text)) any_error = true;
            else {
                score.characters += length;
                score.score += (long)length + 32;
                if (!score.has_body) {
                    char *type = candidate_string(engine, block, "type");
                    char *href = candidate_string(engine, block, "href");
                    score.has_body = d_eq(type, "blockquote") || d_eq(type, "pre") ||
                        (!*href && length >= 24 && (d_eq(type, "p") || d_eq(type, "li") ||
                                                   d_eq(type, "dd")));
                    if (*href && length >= 12 && (d_eq(type, "h2") || d_eq(type, "h3")))
                        score.has_body = ++linked_headings >= 3;
                    free(type); free(href);
                }
            }
        }
        free(text);
        JS_FreeValue(engine->context, block);
    }
    JSValue links = JS_GetPropertyStr(engine->context, parsed, "links");
    JSValue media = JS_GetPropertyStr(engine->context, parsed, "media");
    score.links = (size_t)candidate_array_length(engine, links);
    score.media = (size_t)candidate_array_length(engine, media);
    score.score += (long)score.links * 8L + (long)score.media * 16L;
    const char *body_arrays[] = {"tables", "search_results", "forms", "videos", "audio"};
    for (size_t i = 0; i < sizeof(body_arrays) / sizeof(body_arrays[0]) && !score.has_body; ++i) {
        JSValue array = JS_GetPropertyStr(engine->context, parsed, body_arrays[i]);
        score.has_body = candidate_array_length(engine, array) > 0;
        JS_FreeValue(engine->context, array);
    }
    for (size_t i = 0; i < score.media && !score.has_body; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, media, (uint32_t)i);
        char *kind = candidate_string(engine, item, "kind");
        score.has_body = d_eq(kind, "content");
        free(kind);
        JS_FreeValue(engine->context, item);
    }

    JSValue main_content = JS_GetPropertyStr(engine->context, parsed, "main_content");
    JSValue main_blocks = JS_GetPropertyStr(engine->context, main_content, "blocks");
    int64_t main_count = candidate_array_length(engine, main_blocks);
    for (int64_t i = 0; i < main_count; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, main_blocks, (uint32_t)i);
        char *text = candidate_string(engine, block, "text");
        if (*text && !candidate_error_text(text)) score.score += 24;
        free(text);
        JS_FreeValue(engine->context, block);
    }

    JSValue readability = JS_GetPropertyStr(engine->context, parsed, "readability");
    if (!JS_IsNull(readability) && !JS_IsUndefined(readability)) {
        char *text = candidate_string(engine, readability, "textContent");
        if (*text && !candidate_error_text(text)) {
            score.characters += strlen(text);
            score.score += (long)strlen(text) / 2L;
            if (strlen(text) >= 120) score.has_body = true;
        } else if (*text) {
            any_error = true;
        }
        free(text);
    }
    score.error_like = any_error && score.characters < 240;
    score.useful = score.characters >= 24 || score.blocks >= 2 ||
                   score.links >= 2 || score.media >= 1;
    JS_FreeValue(engine->context, readability);
    JS_FreeValue(engine->context, main_blocks);
    JS_FreeValue(engine->context, main_content);
    JS_FreeValue(engine->context, media);
    JS_FreeValue(engine->context, links);
    JS_FreeValue(engine->context, blocks);
    JS_FreeValue(engine->context, parsed);
    return score;
}

static char *annotate_extraction(Engine *engine, const char *json, const char *source,
                                 const char *reason, const char *content_problem,
                                 const ExtractionCandidate *initial,
                                 const ExtractionCandidate *settled)
{
    JSValue parsed = JS_ParseJSON(engine->context, json ? json : "", json ? strlen(json) : 0,
                                  "distill-selected-extraction.json");
    if (JS_IsException(parsed)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        return d_strdup(json ? json : "");
    }
    JSValue diagnostics = JS_NewObject(engine->context);
    JS_SetPropertyStr(engine->context, diagnostics, "selected_source", js_str(engine->context, source));
    JS_SetPropertyStr(engine->context, diagnostics, "fallback", JS_NewBool(engine->context, d_eq(source, "initial-html")));
    JS_SetPropertyStr(engine->context, diagnostics, "reason", js_str(engine->context, reason));
    JS_SetPropertyStr(engine->context, diagnostics, "content_status",
                      js_str(engine->context, engine->challenge ? "challenge" :
                             content_problem ? "incomplete" : "content-found"));
    if (content_problem)
        JS_SetPropertyStr(engine->context, diagnostics, "content_reason",
                          js_str(engine->context, content_problem));
    JS_SetPropertyStr(engine->context, diagnostics, "initial_score", JS_NewInt64(engine->context, initial->score));
    JS_SetPropertyStr(engine->context, diagnostics, "settled_score", JS_NewInt64(engine->context, settled->score));
    JS_SetPropertyStr(engine->context, diagnostics, "script_errors", JS_NewInt64(engine->context, (int64_t)engine->script_errors));
    JS_SetPropertyStr(engine->context, diagnostics, "cap_hit", JS_NewBool(engine->context, engine->cap_hit));
    /* How much audio the page built in script rather than in markup. Not a
       media reference -- a count, so the decision to chase JS players stays a
       measurement rather than a guess. */
    JSValue script_audio = JS_GetPropertyStr(engine->context, engine->global, "__distillScriptAudio");
    int64_t script_audio_count = JS_IsArray(script_audio) ? json_array_length_for_context(engine->context, script_audio) : 0;
    JS_FreeValue(engine->context, script_audio);
    JS_SetPropertyStr(engine->context, diagnostics, "script_audio", JS_NewInt64(engine->context, script_audio_count));
    JS_SetPropertyStr(engine->context, parsed, "diagnostics", diagnostics);
    JSValue serialized = JS_JSONStringify(engine->context, parsed, JS_UNDEFINED, JS_UNDEFINED);
    char *result = JS_IsException(serialized) ? d_strdup(json ? json : "") : js_string(engine->context, serialized);
    if (JS_IsException(serialized)) JS_FreeValue(engine->context, JS_GetException(engine->context));
    JS_FreeValue(engine->context, serialized);
    JS_FreeValue(engine->context, parsed);
    return result;
}

static char *select_extraction(Engine *engine, const char *initial_json,
                               const char *settled_json, bool scripts_failed)
{
    ExtractionCandidate initial = score_extraction(engine, initial_json);
    ExtractionCandidate settled = score_extraction(engine, settled_json);
    bool choose_initial = scripts_failed || (initial.useful &&
                          (!settled.useful || settled.error_like ||
                           initial.score > settled.score + settled.score / 4L));
    const char *source = choose_initial ? "initial-html" : "settled-dom";
    const char *reason = choose_initial
        ? (scripts_failed ? "script discovery failed; initial HTML preserved"
                          : !settled.useful ? "settled DOM has no useful content"
                           : settled.error_like ? "settled DOM is an error or placeholder"
                                                 : "initial HTML has substantially more content")
        : (!initial_json ? "settled DOM accepted without fallback extraction"
                         : initial.useful ? "settled DOM is coherent or improves the page"
                                          : "initial HTML has no useful content");
    const char *selected = choose_initial ? initial_json : settled_json;
    const ExtractionCandidate *candidate = choose_initial ? &initial : &settled;
    const char *content_problem = NULL;
    if (!engine->challenge) {
        if (!choose_initial && page_content_pending(engine))
            content_problem = "the page still reports that content is loading";
        else if (!candidate->has_body)
            content_problem = "no recognizable main content was found";
    }
    if (content_problem) note("incomplete extraction: %s\n", content_problem);
    return annotate_extraction(engine, selected, source, reason, content_problem, &initial, &settled);
}

#ifdef DISTILL_RENDER
#include "page.h"
#endif

#ifdef DISTILL_READER
#include "image.h"
#endif

/* The reader page: the template every front end renders, the cards in it and
   the JSON helpers they read through. None of it lays anything out, so it
   belongs to every build that extracts, not only to the one that paints. */
#ifdef DISTILL_READER
static char *json_property_string(Engine *engine, JSValueConst object, const char *name)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    if (JS_IsUndefined(value) || JS_IsNull(value)) {
        JS_FreeValue(engine->context, value);
        return d_strdup("");
    }
    char *text = js_string(engine->context, value);
    JS_FreeValue(engine->context, value);
    return text;
}

static bool json_property_bool(Engine *engine, JSValueConst object, const char *name)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    bool result = JS_ToBool(engine->context, value);
    JS_FreeValue(engine->context, value);
    return result;
}

static double json_property_number(Engine *engine, JSValueConst object, const char *name)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    double result = 0;
    if (JS_ToFloat64(engine->context, &result, value) < 0) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        result = 0;
    }
    JS_FreeValue(engine->context, value);
    return result;
}

static void append_html_escaped(DBuffer *output, const char *text)
{
    for (const char *cursor = text ? text : ""; *cursor; ++cursor) {
        switch (*cursor) {
        case '&': dbuf_puts(output, "&amp;"); break;
        case '<': dbuf_puts(output, "&lt;"); break;
        case '>': dbuf_puts(output, "&gt;"); break;
        case '"': dbuf_puts(output, "&quot;"); break;
        case '\'': dbuf_puts(output, "&#39;"); break;
        default: dbuf_append(output, cursor, 1); break;
        }
    }
}

static int64_t json_array_length(Engine *engine, JSValueConst array)
{
    int64_t length = 0;
    if (JS_GetLength(engine->context, array, &length) < 0 || length < 0) return 0;
    return length;
}

static char *json_value_string(Engine *engine, JSValueConst value)
{
    if (JS_IsUndefined(value) || JS_IsNull(value)) return d_strdup("");
    return js_string(engine->context, value);
}

static void append_json_attr(DBuffer *output, const char *name, const char *value)
{
    dbuf_puts(output, " ");
    dbuf_puts(output, name);
    dbuf_puts(output, "=\"");
    append_html_escaped(output, value);
    dbuf_puts(output, "\"");
}

static bool json_block_is_main(Engine *engine, JSValueConst block)
{
    JSValue flag = JS_GetPropertyStr(engine->context, block, "main");
    bool promoted = JS_ToBool(engine->context, flag);
    JS_FreeValue(engine->context, flag);
    return promoted;
}

/* skip_main leaves out the blocks the reader has already shown at the top of
   the page. The extraction list stays complete on purpose, so the decision not
   to repeat them belongs here rather than in the engine. */
static void append_section_marker(DBuffer *output, const char *id);

static void append_image_figure(DBuffer *output, const char *url, const char *alt,
                                 const char *caption, bool browse_marker,
                                 const char *thumbnail_uri)
{
    const char *label = *alt ? alt : *caption ? caption : "Open image";
    char *description = *alt && *caption && !d_eq(alt, caption)
                           ? d_cat3(alt, " — ", caption)
                           : d_strdup(*alt ? alt : caption);
    dbuf_puts(output, "<figure class=\"media-item\">");
    bool openable = is_http_url(url);
    if (browse_marker && thumbnail_uri && *thumbnail_uri) {
        if (openable) {
            dbuf_puts(output, "<a class=\"media-thumbnail\" href=\"distill-media:");
            append_html_escaped(output, url);
            dbuf_puts(output, "\" title=\"");
            append_html_escaped(output, description);
            dbuf_puts(output, "\">");
        }
        dbuf_puts(output, "<img class=\"media-thumbnail-image\" src=\"");
        append_html_escaped(output, thumbnail_uri);
        dbuf_puts(output, "\" alt=\"");
        append_html_escaped(output, label);
        dbuf_puts(output, "\">");
        if (openable) dbuf_puts(output, "</a>");
    }
    if (browse_marker) {
        dbuf_puts(output, "<p class=\"media-marker\"><span class=\"media-kind\">Image</span> | ");
    } else {
        dbuf_puts(output, "<p>");
    }
    if (openable) {
        dbuf_puts(output, "<a class=\"media-open\" href=\"distill-media:");
        append_html_escaped(output, url);
        dbuf_puts(output, "\" title=\"");
        append_html_escaped(output, description);
        dbuf_puts(output, "\">");
    }
    append_html_escaped(output, label);
    if (openable) dbuf_puts(output, "</a>");
    dbuf_puts(output, "</p>");
    if (*caption && !d_eq(caption, label)) {
        dbuf_puts(output, "<figcaption>");
        append_html_escaped(output, caption);
        dbuf_puts(output, "</figcaption>");
    }
    dbuf_puts(output, "</figure>");
    free(description);
}

/* Inline links, strong and emphasis in the text around them. A block with
   parts keeps each link clickable without making the whole paragraph a link
   to the first one, and keeps bold/italic spans where the page marked them. */
static void append_json_inline_parts(Engine *engine, JSValueConst parts, DBuffer *output)
{
    int64_t count = json_array_length(engine, parts);
    for (int64_t i = 0; i < count; ++i) {
        JSValue part = JS_GetPropertyUint32(engine->context, parts, (uint32_t)i);
        char *part_text = json_property_string(engine, part, "text");
        char *part_url = json_property_string(engine, part, "url");
        static const struct { const char *name; const char *tag; } styles[] = {
            {"strong", "strong"}, {"em", "em"}, {"code", "code"},
            {"underline", "u"}, {"strike", "s"}, {"sub", "sub"}, {"sup", "sup"},
        };
        bool open[sizeof(styles) / sizeof(styles[0])];
        for (size_t s = 0; s < sizeof(styles) / sizeof(styles[0]); ++s) {
            open[s] = json_property_bool(engine, part, styles[s].name);
            if (open[s]) {
                dbuf_puts(output, "<");
                dbuf_puts(output, styles[s].tag);
                dbuf_puts(output, ">");
            }
        }
        if (*part_url) {
            dbuf_puts(output, "<a");
            append_json_attr(output, "href", part_url);
            dbuf_puts(output, ">");
            append_html_escaped(output, part_text);
            dbuf_puts(output, "</a>");
        } else {
            append_html_escaped(output, part_text);
        }
        for (size_t s = sizeof(styles) / sizeof(styles[0]); s-- > 0;) {
            if (open[s]) {
                dbuf_puts(output, "</");
                dbuf_puts(output, styles[s].tag);
                dbuf_puts(output, ">");
            }
        }
        free(part_text);
        free(part_url);
        JS_FreeValue(engine->context, part);
    }
}

static void append_json_block_content(Engine *engine, JSValueConst block,
                                      const char *text, const char *href,
                                      DBuffer *output)
{
    JSValue parts = JS_GetPropertyStr(engine->context, block, "parts");
    int64_t count = json_array_length(engine, parts);
    if (count > 0) {
        append_json_inline_parts(engine, parts, output);
        JS_FreeValue(engine->context, parts);
        return;
    }
    JS_FreeValue(engine->context, parts);
    if (*href) {
        dbuf_puts(output, "<a");
        append_json_attr(output, "href", href);
        dbuf_puts(output, ">");
    }
    append_html_escaped(output, text);
    if (*href) dbuf_puts(output, "</a>");
}

static void append_json_block(Engine *engine, JSValueConst block, DBuffer *output,
                              bool *have_images)
{
    char *type = json_property_string(engine, block, "type");
    char *text = json_property_string(engine, block, "text");
    char *href = json_property_string(engine, block, "href");
    if (d_eq(type, "image")) {
        if (!*have_images) {
            append_section_marker(output, "images");
            *have_images = true;
        }
        char *alt = json_property_string(engine, block, "alt");
        char *caption = json_property_string(engine, block, "caption");
        append_image_figure(output, href, alt, caption, false, NULL);
        free(alt); free(caption);
    } else if (d_eq(type, "h1")) {
        /* The reader title is already displayed above the block stream. */
    } else if (d_eq(type, "button")) {
        const char *prefix = "distill-action:";
        if (d_starts(href, prefix)) {
            dbuf_puts(output, "<button class=\"form-submit\" type=\"button\" "
                              "data-distill-type=\"button\" data-distill-node=\"");
            append_html_escaped(output, href + strlen(prefix));
            dbuf_puts(output, "\" data-distill-action=\"click\">");
            append_html_escaped(output, text);
            dbuf_puts(output, "</button>");
        }
    } else if (d_eq(type, "h2") || d_eq(type, "h3")) {
        dbuf_printf(output, "<%s>", type);
        /* A headline that was a link stays one. On a front page this is
           the whole of the information: the words say what happened, the
           link is the only way to go and read it. */
        append_json_block_content(engine, block, text, href, output);
        dbuf_printf(output, "</%s>", type);
    } else if (d_eq(type, "pre")) {
        dbuf_puts(output, "<pre><code>");
        append_html_escaped(output, text);
        dbuf_puts(output, "</code></pre>");
    } else if (d_eq(type, "li")) {
        char *list = json_property_string(engine, block, "list");
        int level = (int)json_property_number(engine, block, "level");
        int number = (int)json_property_number(engine, block, "number");
        if (level < 1) level = 1;
        if (level > 6) level = 6;
        dbuf_printf(output, "<p class=\"reader-list-item reader-list-level-%d\">", level);
        if (d_eq(list, "ordered")) {
            dbuf_printf(output, "%d. ", number > 0 ? number : 1);
        } else {
            static const char *const marks[] = {"•", "–", "·"};
            dbuf_puts(output, marks[(level - 1) % 3]);
            dbuf_puts(output, " ");
        }
        append_json_block_content(engine, block, text, href, output);
        dbuf_puts(output, "</p>");
        free(list);
    } else if (*text) {
        dbuf_puts(output, "<p>");
        append_json_block_content(engine, block, text, href, output);
        dbuf_puts(output, "</p>");
    }
    free(type);
    free(text);
    free(href);
}

static bool append_json_blocks(Engine *engine, JSValueConst blocks, DBuffer *output,
                               bool skip_main)
{
    int64_t length = json_array_length(engine, blocks);
    bool have_images = false;
    for (int64_t i = 0; i < length; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)i);
        if (skip_main && json_block_is_main(engine, block)) {
            JS_FreeValue(engine->context, block);
            continue;
        }
        append_json_block(engine, block, output, &have_images);
        JS_FreeValue(engine->context, block);
    }
    return have_images;
}

/* A front page is a block stream whose links are the content. Treating its
   h2/h3 elements like article subheads makes every item pay article-sized
   margins, so identify the dense linked-heading shape before writing the
   template. */
/* A front page whose cards are links in the structured block stream.
   Readability can keep the card images and lose the article links around
   them; when main content was not found, the block stream is the better
   reading order if it is link-rich. */
static bool json_blocks_have_article_links(Engine *engine, JSValueConst blocks)
{
    int64_t block_count = json_array_length(engine, blocks);
    int64_t total = 0, linked = 0;
    for (int64_t i = 0; i < block_count; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)i);
        char *type = json_property_string(engine, block, "type");
        char *href = json_property_string(engine, block, "href");
        /* A list of links inside an article is not a front page of linked
           cards; list items are navigation or an index, not the article
           link stream this decision is about. */
        if (!d_eq(type, "button") && !d_eq(type, "li")) {
            ++total;
            if (*href && !d_starts(href, "distill-action:")) ++linked;
        }
        free(type);
        free(href);
        JS_FreeValue(engine->context, block);
    }
    return linked >= 8 && linked * 4 >= total;
}

static bool json_is_dense_link_index(Engine *engine, JSValueConst blocks)
{
    int64_t block_count = json_array_length(engine, blocks);
    int64_t linked_count = 0;
    int64_t heading_count = 0;
    int64_t linked_heading_count = 0;
    for (int64_t i = 0; i < block_count; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)i);
        char *type = json_property_string(engine, block, "type");
        char *href = json_property_string(engine, block, "href");
        bool heading = d_eq(type, "h2") || d_eq(type, "h3");
        if (*href) ++linked_count;
        if (heading) {
            ++heading_count;
            if (*href) ++linked_heading_count;
        }
        free(type);
        free(href);
        JS_FreeValue(engine->context, block);
    }
    return heading_count >= 3 && linked_heading_count * 2 >= heading_count &&
           linked_count * 2 >= block_count;
}

/* How much of the page is left once the promoted item is taken out. Nothing
   left means no divider: a heading announcing an empty remainder is worse than
   no heading at all. */
static int64_t json_blocks_outside_main(Engine *engine, JSValueConst blocks)
{
    int64_t length = json_array_length(engine, blocks);
    int64_t outside = 0;
    for (int64_t i = 0; i < length; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)i);
        if (!json_block_is_main(engine, block)) ++outside;
        JS_FreeValue(engine->context, block);
    }
    return outside;
}

/* The promoted item's own headline. It is preferred to the record's headline
   because a publisher writes the section into that -- "DN Direkt - Sheeran:
   ..." - while the item's <h1> is the words a reader came for. */
static char *json_main_heading(Engine *engine, JSValueConst blocks)
{
    int64_t length = json_array_length(engine, blocks);
    for (int64_t i = 0; i < length; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)i);
        char *type = json_property_string(engine, block, "type");
        bool heading = d_eq(type, "h1");
        free(type);
        if (heading) {
            char *text = json_property_string(engine, block, "text");
            JS_FreeValue(engine->context, block);
            if (*text) return text;
            free(text);
            continue;
        }
        JS_FreeValue(engine->context, block);
    }
    return d_strdup("");
}

static int count_literal(const char *text, const char *literal)
{
    if (!text || !literal || !*literal) return 0;
    int count = 0;
    size_t length = strlen(literal);
    for (const char *cursor = text; (cursor = strstr(cursor, literal)); cursor += length)
        ++count;
    return count;
}

static bool html_is_dense_link_index(const char *html)
{
    int headings = count_literal(html, "<h2") + count_literal(html, "<h3");
    int linked_headings = count_literal(html, "<h2><a") + count_literal(html, "<h3><a");
    int links = count_literal(html, "<a ") + count_literal(html, "<a>");
    return headings >= 3 && linked_headings * 2 >= headings && links * 2 >= headings;
}

/* The GTK shell reads these tiny internal links from the laid-out link boxes
   to jump to the same document position the reader paints. They carry no text
   and are only one pixel high, so they do not add another visible control to
   the page. */
static void append_section_marker(DBuffer *output, const char *id)
{
    dbuf_puts(output, "<a class=\"section-anchor\" aria-hidden=\"true\" href=\"distill-section:");
    append_html_escaped(output, id);
    dbuf_puts(output, "\"></a>");
}

static void append_json_table_item(Engine *engine, JSValueConst table, DBuffer *output,
                                   bool first_table)
{
    char *caption = json_property_string(engine, table, "caption");
    JSValue rows = JS_GetPropertyStr(engine->context, table, "rows");
    int64_t row_count = json_array_length(engine, rows);
    if (first_table) append_section_marker(output, "tables");
    dbuf_puts(output, first_table
                     ? "<section id=\"tables\" class=\"table-card\">"
                     : "<section class=\"table-card\">");
    if (*caption) {
        dbuf_puts(output, "<h2>");
        append_html_escaped(output, caption);
        dbuf_puts(output, "</h2>");
    }
    dbuf_puts(output, "<table><tbody>");
    for (int64_t row_index = 0; row_index < row_count; ++row_index) {
        JSValue row = JS_GetPropertyUint32(engine->context, rows, (uint32_t)row_index);
        int64_t cell_count = json_array_length(engine, row);
        dbuf_puts(output, "<tr>");
        for (int64_t cell_index = 0; cell_index < cell_count; ++cell_index) {
            JSValue cell = JS_GetPropertyUint32(engine->context, row, (uint32_t)cell_index);
            char *text;
            int colspan = 1, rowspan = 1;
            JSValue parts = JS_UNDEFINED;
            if (JS_IsObject(cell)) {
                text = json_property_string(engine, cell, "text");
                int cs = (int)json_property_number(engine, cell, "colspan");
                int rs = (int)json_property_number(engine, cell, "rowspan");
                if (cs > 1) colspan = cs;
                if (rs > 1) rowspan = rs;
                parts = JS_GetPropertyStr(engine->context, cell, "parts");
            } else {
                text = json_value_string(engine, cell);
            }
            dbuf_puts(output, row_index == 0 ? "<th" : "<td");
            char span[32];
            if (colspan > 1) {
                snprintf(span, sizeof(span), "%d", colspan);
                append_json_attr(output, "colspan", span);
            }
            if (rowspan > 1) {
                snprintf(span, sizeof(span), "%d", rowspan);
                append_json_attr(output, "rowspan", span);
            }
            dbuf_puts(output, ">");
            int64_t part_count = json_array_length(engine, parts);
            if (part_count > 0) {
                append_json_inline_parts(engine, parts, output);
            } else {
                append_html_escaped(output, text);
            }
            if (!JS_IsUndefined(parts)) JS_FreeValue(engine->context, parts);
            dbuf_puts(output, row_index == 0 ? "</th>" : "</td>");
            free(text);
            JS_FreeValue(engine->context, cell);
        }
        dbuf_puts(output, "</tr>");
        JS_FreeValue(engine->context, row);
    }
    dbuf_puts(output, "</tbody></table></section>");
    free(caption);
    JS_FreeValue(engine->context, rows);
}

static void append_json_table(Engine *engine, JSValueConst tables, DBuffer *output)
{
    int64_t table_count = json_array_length(engine, tables);
    for (int64_t table_index = 0; table_index < table_count; ++table_index) {
        JSValue table = JS_GetPropertyUint32(engine->context, tables, (uint32_t)table_index);
        append_json_table_item(engine, table, output, table_index == 0);
        JS_FreeValue(engine->context, table);
    }
}

static void append_json_results(Engine *engine, JSValueConst results, DBuffer *output)
{
    int64_t count = json_array_length(engine, results);
    if (!count) return;
    append_section_marker(output, "results");
    dbuf_puts(output, "<section id=\"results\" class=\"result-list\"><h2>Results</h2>");
    for (int64_t i = 0; i < count; ++i) {
        JSValue result = JS_GetPropertyUint32(engine->context, results, (uint32_t)i);
        char *title = json_property_string(engine, result, "title");
        char *url = json_property_string(engine, result, "url");
        char *snippet = json_property_string(engine, result, "snippet");
        dbuf_puts(output, "<article class=\"result-card\"><h3><a");
        if (*url) append_json_attr(output, "href", url);
        dbuf_puts(output, ">");
        append_html_escaped(output, *title ? title : url);
        dbuf_puts(output, "</a></h3>");
        if (*snippet) {
            const char *display_snippet = snippet;
            if (*title && d_starts(snippet, title)) {
                display_snippet = snippet + strlen(title);
                while (*display_snippet == ' ' || *display_snippet == '\t') ++display_snippet;
            }
            dbuf_puts(output, "<p>");
            append_html_escaped(output, display_snippet);
            dbuf_puts(output, "</p>");
        }
        dbuf_puts(output, "</article>");
        free(title); free(url); free(snippet);
        JS_FreeValue(engine->context, result);
    }
    dbuf_puts(output, "</section>");
}

static void append_form_metadata(DBuffer *output, bool checked, bool disabled, bool required)
{
    if (checked) append_json_attr(output, "data-distill-checked", "1");
    if (disabled) append_json_attr(output, "data-distill-disabled", "1");
    if (required) append_json_attr(output, "data-distill-required", "1");
}

static void append_json_select_options(Engine *engine, JSValueConst options, DBuffer *output)
{
    int64_t count = json_array_length(engine, options);
    for (int64_t i = 0; i < count; ++i) {
        JSValue option = JS_GetPropertyUint32(engine->context, options, (uint32_t)i);
        char *value = json_property_string(engine, option, "value");
        char *label = json_property_string(engine, option, "label");
        bool selected = json_property_bool(engine, option, "selected");
        bool disabled = json_property_bool(engine, option, "disabled");
        dbuf_puts(output, "<option");
        append_json_attr(output, "value", value);
        if (selected) append_json_attr(output, "data-distill-selected", "1");
        if (disabled) append_json_attr(output, "data-distill-disabled", "1");
        dbuf_puts(output, ">");
        append_html_escaped(output, label);
        dbuf_puts(output, "</option>");
        free(value);
        free(label);
        JS_FreeValue(engine->context, option);
    }
}

static void append_json_form_item(Engine *engine, JSValueConst form, int64_t form_index,
                                  DBuffer *output, bool first_form)
{
        char *action = json_property_string(engine, form, "action");
        char *method = json_property_string(engine, form, "method");
        char *enctype = json_property_string(engine, form, "enctype");
        JSValue fields = JS_GetPropertyStr(engine->context, form, "fields");
        if (first_form) append_section_marker(output, "forms");
        dbuf_puts(output, first_form
                         ? "<section id=\"forms\" class=\"form-card\"><h2>Form</h2><form"
                         : "<section class=\"form-card\"><h2>Form</h2><form");
        append_json_attr(output, "method", *method ? method : "get");
        append_json_attr(output, "action", action);
        if (*enctype) append_json_attr(output, "enctype", enctype);
        dbuf_puts(output, ">");
        int64_t field_count = json_array_length(engine, fields);
        for (int64_t field_index = 0; field_index < field_count; ++field_index) {
            JSValue field = JS_GetPropertyUint32(engine->context, fields, (uint32_t)field_index);
            char *label = json_property_string(engine, field, "label");
            char *name = json_property_string(engine, field, "name");
            char *type = json_property_string(engine, field, "type");
            char *value = json_property_string(engine, field, "value");
            char *caption = json_property_string(engine, field, "caption");
            char *placeholder = json_property_string(engine, field, "placeholder");
            char *formaction = json_property_string(engine, field, "formaction");
            char *formmethod = json_property_string(engine, field, "formmethod");
            char *formenctype = json_property_string(engine, field, "formenctype");
            bool checked = json_property_bool(engine, field, "checked");
            bool disabled = json_property_bool(engine, field, "disabled");
            bool required = json_property_bool(engine, field, "required");
            JSValue options = JS_GetPropertyStr(engine->context, field, "options");
            char control_id[64];
            snprintf(control_id, sizeof(control_id), "distill-form-%lld-%lld",
                     (long long)form_index, (long long)field_index);
            if (d_eq(type, "hidden")) {
                dbuf_puts(output, "<input type=\"hidden\"");
                append_json_attr(output, "name", name);
                append_json_attr(output, "value", value);
                dbuf_puts(output, ">");
            } else if (d_eq(type, "submit") || d_eq(type, "reset") || d_eq(type, "button")) {
                dbuf_puts(output, "<button");
                append_json_attr(output, "class", d_eq(type, "submit") ? "form-submit" : "form-button");
                append_json_attr(output, "type", d_eq(type, "submit") ? "submit" : "button");
                append_json_attr(output, "data-distill-type", type);
                append_json_attr(output, "name", name);
                append_json_attr(output, "value", value);
                if (*formaction) append_json_attr(output, "formaction", formaction);
                if (*formmethod) append_json_attr(output, "formmethod", formmethod);
                if (*formenctype) append_json_attr(output, "formenctype", formenctype);
                append_form_metadata(output, checked, disabled, required);
                dbuf_puts(output, ">");
                append_html_escaped(output, *caption ? caption : (*value ? value : "Submit"));
                dbuf_puts(output, "</button>");
            } else if (d_eq(type, "checkbox") || d_eq(type, "radio")) {
                dbuf_puts(output, "<label class=\"form-choice\"><input class=\"form-choice-input\"");
                append_json_attr(output, "id", control_id);
                append_json_attr(output, "type", type);
                append_json_attr(output, "name", name);
                append_json_attr(output, "value", value);
                append_form_metadata(output, checked, disabled, required);
                dbuf_puts(output, "><span>");
                append_html_escaped(output, *label ? label : name);
                dbuf_puts(output, "</span></label>");
            } else if (d_eq(type, "textarea")) {
                dbuf_puts(output, "<label class=\"form-field-label\"");
                append_json_attr(output, "for", control_id);
                dbuf_puts(output, ">");
                append_html_escaped(output, *label ? label : name);
                dbuf_puts(output, "</label><textarea class=\"form-field-textarea\"");
                append_json_attr(output, "id", control_id);
                append_json_attr(output, "data-distill-type", "textarea");
                append_json_attr(output, "name", name);
                append_json_attr(output, "placeholder", placeholder);
                append_form_metadata(output, checked, disabled, required);
                dbuf_puts(output, ">");
                append_html_escaped(output, value);
                dbuf_puts(output, "</textarea>");
            } else if (d_eq(type, "select")) {
                dbuf_puts(output, "<label class=\"form-field-label\"");
                append_json_attr(output, "for", control_id);
                dbuf_puts(output, ">");
                append_html_escaped(output, *label ? label : name);
                dbuf_puts(output, "</label><select class=\"form-field-select\"");
                append_json_attr(output, "id", control_id);
                append_json_attr(output, "data-distill-type", "select");
                append_json_attr(output, "name", name);
                append_form_metadata(output, checked, disabled, required);
                dbuf_puts(output, ">");
                append_json_select_options(engine, options, output);
                dbuf_puts(output, "</select>");
            } else {
                dbuf_puts(output, "<label class=\"form-field-label\"");
                append_json_attr(output, "for", control_id);
                dbuf_puts(output, ">");
                append_html_escaped(output, *label ? label : name);
                dbuf_puts(output, "</label><input class=\"form-field-input\"");
                append_json_attr(output, "id", control_id);
                append_json_attr(output, "type", *type ? type : "text");
                append_json_attr(output, "name", name);
                append_json_attr(output, "value", value);
                append_json_attr(output, "placeholder", placeholder);
                append_form_metadata(output, checked, disabled, required);
                dbuf_puts(output, ">");
            }
            free(label); free(name); free(type); free(value); free(caption); free(placeholder);
            free(formaction); free(formmethod); free(formenctype);
            JS_FreeValue(engine->context, options);
            JS_FreeValue(engine->context, field);
        }
        dbuf_puts(output, "</form></section>");
        free(action); free(method); free(enctype);
        JS_FreeValue(engine->context, fields);
}

static void append_json_forms(Engine *engine, JSValueConst forms, DBuffer *output)
{
    int64_t form_count = json_array_length(engine, forms);
    for (int64_t form_index = 0; form_index < form_count; ++form_index) {
        JSValue form = JS_GetPropertyUint32(engine->context, forms, (uint32_t)form_index);
        append_json_form_item(engine, form, form_index, output, form_index == 0);
        JS_FreeValue(engine->context, form);
    }
}

/* A URL as something to read rather than something to parse. The reader
   implements neither overflow-wrap nor word-break, so a CDN URL is one
   unbreakable token that simply runs off the right edge of the column and
   keeps going. Shortening it is not only a layout fix: the host and the file
   name are the part that says where an image came from, and forty characters
   of cache key in the middle say nothing. The whole URL stays in the link. */
#define DISTILL_DISPLAY_URL_BUDGET 58

static void append_display_url(DBuffer *output, const char *url)
{
    const char *text = url ? url : "";
    if (!strncmp(text, "https://", 8)) text += 8;
    else if (!strncmp(text, "http://", 7)) text += 7;
    size_t length = strlen(text);
    while (length && text[length - 1] == '/') --length;
    if (length <= DISTILL_DISPLAY_URL_BUDGET) {
        char *shown = d_strndup(text, length);
        append_html_escaped(output, shown);
        free(shown);
        return;
    }
    /* Keep the host, and as much of the tail as the budget allows: the file
       name is what identifies one image among a page of them. */
    size_t host = strcspn(text, "/");
    if (host > DISTILL_DISPLAY_URL_BUDGET / 2) host = DISTILL_DISPLAY_URL_BUDGET / 2;
    size_t tail = DISTILL_DISPLAY_URL_BUDGET - host - 1;
    if (tail > length) tail = length;
    char *head = d_strndup(text, host);
    append_html_escaped(output, head);
    free(head);
    dbuf_puts(output, "\u2026");
    append_html_escaped(output, text + length - tail);
}

/* Elapsed/total in the form a reader expects to see, not in seconds. */
static void append_duration(DBuffer *output, double seconds)
{
    if (!(seconds > 0)) return;
    long total = (long)(seconds + 0.5);
    long hours = total / 3600, minutes = (total % 3600) / 60, rest = total % 60;
    char text[32];
    if (hours) snprintf(text, sizeof text, "%ld:%02ld:%02ld", hours, minutes, rest);
    else snprintf(text, sizeof text, "%ld:%02ld", minutes, rest);
    dbuf_puts(output, text);
}

static void append_media_action(DBuffer *output, const char *scheme, const char *url,
                                const char *label, bool primary)
{
    dbuf_printf(output, "<a class=\"button%s\" href=\"", primary ? "" : " button-secondary");
    dbuf_puts(output, scheme);
    append_html_escaped(output, url);
    dbuf_puts(output, "\">");
    dbuf_puts(output, label);
    dbuf_puts(output, "</a>");
}

/* Audio is the one medium the reader plays itself, and it says plainly when it
   cannot: an Opus or AAC file is a download, not a Play button that fails. */
/* A page offering files for download can name dozens of them, and a full card
   each would bury the prose that explains what they are. A reference found as
   a link carries no duration or declared type to show anyway, so it gets one
   row: what it is called, and what can be done with it. */
static void append_json_audio_list(Engine *engine, JSValueConst audio, DBuffer *output,
                                   int64_t count)
{
    bool opened = false;
    for (int64_t i = 0; i < count; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, audio, (uint32_t)i);
        char *source = json_property_string(engine, item, "source");
        char *url = json_property_string(engine, item, "url");
        char *title = json_property_string(engine, item, "title");
        bool playable = json_property_bool(engine, item, "playable");
        if (d_eq(source, "link") && *url) {
            if (!opened) {
                append_section_marker(output, "audio");
                dbuf_puts(output, "<section id=\"audio\" class=\"audio-card\">"
                                  "<p class=\"eyebrow\">Audio</p><h2>Audio files on this page</h2>");
                opened = true;
            }
            dbuf_puts(output, "<p class=\"audio-row\"><span class=\"audio-name\">");
            append_html_escaped(output, *title ? title : "Audio");
            dbuf_puts(output, "</span>");
            if (playable) append_media_action(output, "distill-play:", url, "Play", true);
            append_media_action(output, "distill-download:", url, "Download", false);
            dbuf_puts(output, "</p>");
        }
        free(source); free(url); free(title);
        JS_FreeValue(engine->context, item);
    }
    if (opened) dbuf_puts(output, "</section>");
}

static void append_json_audio(Engine *engine, JSValueConst audio, DBuffer *output)
{
    int64_t count = json_array_length(engine, audio);
    append_json_audio_list(engine, audio, output, count);
    for (int64_t i = 0; i < count; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, audio, (uint32_t)i);
        char *found_by = json_property_string(engine, item, "source");
        bool from_link = d_eq(found_by, "link");
        free(found_by);
        if (from_link) { JS_FreeValue(engine->context, item); continue; }
        char *title = json_property_string(engine, item, "title");
        char *url = json_property_string(engine, item, "url");
        char *mime = json_property_string(engine, item, "mime");
        double duration = json_property_number(engine, item, "duration");
        bool playable = json_property_bool(engine, item, "playable");
        if (*url) {
            dbuf_puts(output, "<section class=\"audio-card\"><p class=\"eyebrow\">Audio</p><h2>");
            append_html_escaped(output, *title ? title : "Audio");
            dbuf_puts(output, "</h2>");
            if (duration > 0 || *mime) {
                dbuf_puts(output, "<p class=\"media-meta\">");
                append_duration(output, duration);
                if (duration > 0 && *mime) dbuf_puts(output, " \xc2\xb7 ");
                if (*mime) append_html_escaped(output, mime);
                dbuf_puts(output, "</p>");
            }
            if (playable) {
                append_media_action(output, "distill-play:", url, "Play", true);
                append_media_action(output, "distill-download:", url, "Download", false);
            } else {
                dbuf_puts(output, "<p>This reader decodes MP3, WAV and FLAC. This file is something else, so it is offered as a download.</p>");
                append_media_action(output, "distill-download:", url, "Download", true);
                append_media_action(output, "distill-open:", url, "Open externally", false);
            }
            dbuf_puts(output, "<p class=\"media-url\">");
            append_display_url(output, url);
            dbuf_puts(output, "</p></section>");
        }
        free(title); free(url); free(mime);
        JS_FreeValue(engine->context, item);
    }
}

/* The action follows what the reference is. A direct file can be downloaded
   and never played here; an embed is somebody else's player, so there is
   nothing to download and the hand-off is the only honest offer. */
static void append_json_videos(Engine *engine, JSValueConst videos, DBuffer *output)
{
    int64_t count = json_array_length(engine, videos);
    for (int64_t i = 0; i < count; ++i) {
        JSValue video = JS_GetPropertyUint32(engine->context, videos, (uint32_t)i);
        char *title = json_property_string(engine, video, "title");
        char *url = json_property_string(engine, video, "url");
        char *poster = json_property_string(engine, video, "poster");
        char *mime = json_property_string(engine, video, "mime");
        double duration = json_property_number(engine, video, "duration");
        bool direct = json_property_bool(engine, video, "direct");
        if (i == 0) append_section_marker(output, "videos");
        dbuf_puts(output, i == 0
                         ? "<section id=\"videos\" class=\"video-card\"><p class=\"eyebrow\">Video reference</p><h2>"
                         : "<section class=\"video-card\"><p class=\"eyebrow\">Video reference</p><h2>");
        append_html_escaped(output, *title ? title : "External video");
        dbuf_puts(output, "</h2>");
        if (duration > 0 || (*mime && direct)) {
            dbuf_puts(output, "<p class=\"media-meta\">");
            append_duration(output, duration);
            if (duration > 0 && *mime && direct) dbuf_puts(output, " \xc2\xb7 ");
            if (*mime && direct) append_html_escaped(output, mime);
            dbuf_puts(output, "</p>");
        }
        if (!*url) {
            dbuf_puts(output, "<p>The page names a video here but gives no address for it.</p>");
        } else if (direct) {
            dbuf_puts(output, "<p>This reader keeps playback outside the page. The file can be saved and played later.</p>");
            append_media_action(output, "distill-download:", url, "Download", true);
            append_media_action(output, "distill-open:", url, "Open externally", false);
        } else {
            dbuf_puts(output, "<p>This is an embedded player, not a file, so there is nothing here to download.</p>");
            append_media_action(output, "distill-open:", url, "Open externally", true);
        }
        if (*url) {
            dbuf_puts(output, "<p class=\"media-url\">");
            append_display_url(output, url);
            dbuf_puts(output, "</p>");
        }
        if (*poster) {
            dbuf_puts(output, "<p class=\"media-url\">");
            append_display_url(output, poster);
            dbuf_puts(output, "</p>");
        }
        dbuf_puts(output, "</section>");
        free(title); free(url); free(poster); free(mime);
        JS_FreeValue(engine->context, video);
    }
}

static void append_json_media(Engine *engine, JSValueConst media, DBuffer *output,
                              bool mark_section)
{
    int64_t count = json_array_length(engine, media);
    bool opened = false;
    for (int64_t i = 0; i < count; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, media, (uint32_t)i);
        char *kind = json_property_string(engine, item, "kind");
        if (!d_eq(kind, "decorative") && !json_property_bool(engine, item, "inline")) {
            if (!opened) {
                if (mark_section) append_section_marker(output, "images");
                dbuf_puts(output, "<section id=\"images\" class=\"media-gallery\"><h2>Images</h2>");
                opened = true;
            }
            char *url = json_property_string(engine, item, "url");
            char *alt = json_property_string(engine, item, "alt");
            char *caption = json_property_string(engine, item, "caption");
            append_image_figure(output, url, alt, caption, false, NULL);
            free(url); free(alt); free(caption);
        }
        free(kind);
        JS_FreeValue(engine->context, item);
    }
    if (opened) dbuf_puts(output, "</section>");
}

static bool append_json_media_item(Engine *engine, JSValueConst media, int64_t index,
                                   DBuffer *output, bool mark_section,
                                   const char *thumbnail_uri)
{
    JSValue item = JS_GetPropertyUint32(engine->context, media, (uint32_t)index);
    char *kind = json_property_string(engine, item, "kind");
    bool rendered = false;
    if (!d_eq(kind, "decorative")) {
        if (mark_section) append_section_marker(output, "images");
        char *url = json_property_string(engine, item, "url");
        char *alt = json_property_string(engine, item, "alt");
        char *caption = json_property_string(engine, item, "caption");
        append_image_figure(output, url, alt, caption, true, thumbnail_uri);
        free(url); free(alt); free(caption);
        rendered = true;
    }
    free(kind);
    JS_FreeValue(engine->context, item);
    return rendered;
}

static void remove_readable_image(lxb_dom_node_t *image, lxb_dom_node_t *position)
{
    lxb_dom_node_remove(image);
    if (position == image) return;
    char *text = compact_text(position);
    NodeVec remaining = find_selector(position, "img");
    if (!*text && !remaining.length) lxb_dom_node_remove(position);
    free(text); free(remaining.items);
}

static lxb_dom_node_t *readable_link(lxb_html_document_t *document, const char *href,
                                     const char *classes)
{
    lxb_dom_element_t *link =
        lxb_dom_document_create_element(&document->dom_document, (const lxb_char_t *)"a", 1, NULL);
    if (!link) return NULL;
    lxb_dom_element_set_attribute(link, (const lxb_char_t *)"href", 4,
                                  (const lxb_char_t *)href, strlen(href));
    lxb_dom_element_set_attribute(link, (const lxb_char_t *)"class", 5,
                                  (const lxb_char_t *)classes, strlen(classes));
    return lxb_dom_interface_node(link);
}

/* Readability can keep figures in its cleaned article. Convert the known
   image URLs to viewer links while leaving the article's markup around them. */
static bool content_has_tag(const char *content, const char *tag)
{
    size_t length = strlen(tag);
    for (const char *p = content ? strchr(content, '<') : NULL; p; p = strchr(p + 1, '<')) {
        if (d_ncasecmp(p + 1, tag, length) == 0 &&
            (p[1 + length] == '>' || d_isspace(p[1 + length]) || p[1 + length] == '/'))
            return true;
    }
    return false;
}

static void mark_layout_tables(lxb_dom_node_t *body)
{
    NodeVec tables = find_selector(body, "table");
    for (size_t i = 0; i < tables.length; ++i) {
        lxb_dom_node_t *table = tables.items[i];
        if (!table_is_layout(table)) continue;
        lxb_dom_element_t *element = lxb_dom_interface_element(table);
        if (class_has(element, "layout-table")) continue;
        char *existing = attr_value(element, "class");
        char *joined = *existing ? d_cat2(existing, " layout-table") : d_strdup("layout-table");
        lxb_dom_element_set_attribute(element, (const lxb_char_t *)"class", 5,
                                      (const lxb_char_t *)joined, strlen(joined));
        free(joined);
        free(existing);
    }
    free(tables.items);
}

static void append_readable_content(Engine *engine, const char *content, JSValueConst media,
                                    DBuffer *output)
{
    int64_t count = json_array_length(engine, media);
    bool has_images = content_has_tag(content, "img");
    bool has_tables = content_has_tag(content, "table");
    if ((!count || !has_images) && !has_tables) {
        dbuf_puts(output, content);
        return;
    }
    lxb_html_document_t *document = lxb_html_document_create();
    if (!document || lxb_html_document_parse(document, (const lxb_char_t *)content,
                                             strlen(content)) != LXB_STATUS_OK) {
        if (document) lxb_html_document_destroy(document);
        dbuf_puts(output, content);
        return;
    }
    lxb_dom_node_t *body = lxb_dom_interface_node(lxb_html_document_body_element(document));
    if (!body) {
        lxb_html_document_destroy(document);
        dbuf_puts(output, content);
        return;
    }
    JSContext *ctx = engine->context;
    JSValue by_url = JS_NewObject(ctx);
    for (int64_t i = 0; i < count; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, media, (uint32_t)i);
        char *url = json_property_string(engine, item, "url");
        JS_SetPropertyStr(ctx, by_url, url, item);
        free(url);
    }
    NodeVec nodes = find_selector(body, "img");
    StringVec seen = {0};
    for (size_t i = 0; i < nodes.length; ++i) {
        lxb_dom_node_t *image = nodes.items[i];
        char *url = attr_value(lxb_dom_interface_element(image), "src");
        JSValue item = JS_GetPropertyStr(ctx, by_url, url);
        if (is_http_url(url) && JS_IsObject(item)) {
            lxb_dom_node_t *position = image;
            for (lxb_dom_node_t *up = image->parent; up && up != body; up = up->parent)
                if (up->local_name == LXB_TAG_A) { position = up; break; }
            char *kind = json_property_string(engine, item, "kind");
            if (d_eq(kind, "decorative") || embedded_has_key(&seen, url)) {
                remove_readable_image(image, position);
            } else {
                char *target = d_cat3("distill-media:", url, "");
                lxb_dom_node_t *link = readable_link(document, target, "media-open");
                free(target);
                if (link) {
                    char *alt = json_property_string(engine, item, "alt");
                    char *caption = json_property_string(engine, item, "caption");
                    const char *label = *alt ? alt : *caption ? caption : "Open image";
                    lxb_dom_node_text_content_set(link, (const lxb_char_t *)label, strlen(label));
                    if (!seen.length) {
                        lxb_dom_node_t *marker = readable_link(document, "distill-section:images",
                                                                "section-anchor");
                        if (marker) lxb_dom_node_insert_before(position, marker);
                    }
                    lxb_dom_node_t *rendered = link;
                    if (position->parent && position->parent->local_name == LXB_TAG_FIGURE) {
                        lxb_dom_element_t *paragraph = lxb_dom_document_create_element(
                            &document->dom_document, (const lxb_char_t *)"p", 1, NULL);
                        if (paragraph) {
                            rendered = lxb_dom_interface_node(paragraph);
                            lxb_dom_node_insert_child(rendered, link);
                        }
                    }
                    lxb_dom_node_insert_before(position, rendered);
                    remove_readable_image(image, position);
                    string_vec_push(&seen, d_strdup(url));
                    free(alt); free(caption);
                }
            }
            free(kind);
        }
        JS_FreeValue(ctx, item);
        free(url);
    }
    free(nodes.items);
    string_vec_free(&seen);
    JS_FreeValue(ctx, by_url);
    mark_layout_tables(body);
    lexbor_str_t rendered = {0};
    lxb_status_t status = lxb_html_serialize_deep_str(body, &rendered);
    dbuf_puts(output, status == LXB_STATUS_OK && rendered.data ?
                     (const char *)rendered.data : content);
    lxb_html_document_destroy(document);
}

static void append_json_links(Engine *engine, JSValueConst links, DBuffer *output)
{
    int64_t count = json_array_length(engine, links);
    if (!count) return;
    append_section_marker(output, "links");
    dbuf_puts(output, "<section id=\"links\" class=\"link-list\"><h2>Links</h2>");
    for (int64_t i = 0; i < count; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, links, (uint32_t)i);
        char *text = json_property_string(engine, item, "text");
        char *url = json_property_string(engine, item, "url");
        if (*text || *url) {
            dbuf_puts(output, "<p><a");
            if (*url) append_json_attr(output, "href", url);
            dbuf_puts(output, ">");
            append_html_escaped(output, *text ? text : url);
            dbuf_puts(output, "</a></p>");
        }
        free(text); free(url);
        JS_FreeValue(engine->context, item);
    }
    dbuf_puts(output, "</section>");
}

static void append_json_link_item(Engine *engine, JSValueConst links, int64_t index,
                                  DBuffer *output)
{
    JSValue item = JS_GetPropertyUint32(engine->context, links, (uint32_t)index);
    char *text = json_property_string(engine, item, "text");
    char *url = json_property_string(engine, item, "url");
    if (*text || *url) {
        dbuf_puts(output, "<p class=\"reader-link\"><a");
        if (*url) append_json_attr(output, "href", url);
        dbuf_puts(output, ">");
        append_html_escaped(output, *text ? text : url);
        dbuf_puts(output, "</a></p>");
    }
    free(text); free(url);
    JS_FreeValue(engine->context, item);
}

static void append_json_navigation(Engine *engine, JSValueConst navigation,
                                   DBuffer *output)
{
    int64_t count = json_array_length(engine, navigation);
    if (!count) return;
    append_section_marker(output, "navigation");
    dbuf_puts(output, "<section id=\"navigation\" class=\"link-list\"><h2>Navigation</h2>");
    for (int64_t i = 0; i < count; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, navigation, (uint32_t)i);
        char *text = json_property_string(engine, item, "text");
        char *url = json_property_string(engine, item, "url");
        if (*text && *url) {
            dbuf_puts(output, "<p><a");
            append_json_attr(output, "href", url);
            dbuf_puts(output, ">");
            append_html_escaped(output, text);
            dbuf_puts(output, "</a></p>");
        }
        free(text); free(url);
        JS_FreeValue(engine->context, item);
    }
    dbuf_puts(output, "</section>");
}

/* Browse mode renders the extraction's ordered sequence: text blocks,
   structured units and images in the order the page held them, with the
   compatibility arrays as the reference tables for each entry. */
static void append_browse_sequence(Engine *engine, JSValueConst parsed, DBuffer *output,
                                   const char *const *thumbnails, size_t thumbnail_count)
{
    JSValue sequence = JS_GetPropertyStr(engine->context, parsed, "sequence");
    JSValue blocks = JS_GetPropertyStr(engine->context, parsed, "blocks");
    JSValue tables = JS_GetPropertyStr(engine->context, parsed, "tables");
    JSValue forms = JS_GetPropertyStr(engine->context, parsed, "forms");
    JSValue media = JS_GetPropertyStr(engine->context, parsed, "media");
    JSValue links = JS_GetPropertyStr(engine->context, parsed, "links");
    int64_t count = json_array_length(engine, sequence);
    bool have_images = false, first_table = true, first_form = true;
    bool first_media = true, first_link = true, main_marker = false;
    for (int64_t i = 0; i < count; ++i) {
        JSValue entry = JS_GetPropertyUint32(engine->context, sequence, (uint32_t)i);
        char *kind = json_property_string(engine, entry, "kind");
        int64_t index = (int64_t)json_property_number(engine, entry, "index");
        bool main_entry = json_property_bool(engine, entry, "main");
        if (main_entry && !main_marker) {
            append_section_marker(output, "main");
            main_marker = true;
        }
        if (index >= 0) {
            if (d_eq(kind, "block")) {
                JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)index);
                append_json_block(engine, block, output, &have_images);
                JS_FreeValue(engine->context, block);
            } else if (d_eq(kind, "table")) {
                JSValue table = JS_GetPropertyUint32(engine->context, tables, (uint32_t)index);
                append_json_table_item(engine, table, output, first_table);
                first_table = false;
                JS_FreeValue(engine->context, table);
            } else if (d_eq(kind, "form")) {
                JSValue form = JS_GetPropertyUint32(engine->context, forms, (uint32_t)index);
                append_json_form_item(engine, form, index, output, first_form);
                first_form = false;
                JS_FreeValue(engine->context, form);
            } else if (d_eq(kind, "media")) {
                const char *thumbnail = thumbnails && (size_t)index < thumbnail_count
                                            ? thumbnails[index] : NULL;
                if (append_json_media_item(engine, media, index, output, first_media, thumbnail))
                    first_media = false;
            } else if (d_eq(kind, "link")) {
                if (first_link) {
                    append_section_marker(output, "links");
                    first_link = false;
                }
                append_json_link_item(engine, links, index, output);
            }
        }
        free(kind);
        JS_FreeValue(engine->context, entry);
    }
    if (!main_marker) append_section_marker(output, "main");
    JS_FreeValue(engine->context, sequence);
    JS_FreeValue(engine->context, blocks);
    JS_FreeValue(engine->context, tables);
    JS_FreeValue(engine->context, forms);
    JS_FreeValue(engine->context, media);
    JS_FreeValue(engine->context, links);
}

/* The template is laid out at whatever width the surface happens to be -- the
   desktop shell re-lays it out as its window changes -- so nothing here is
   computed for one width. The column is a maximum and the side padding the
   gutter beside it; a surface too narrow for both narrows the column and
   keeps the gutter, and a wider one centres the pair. Zoom scales them along
   with the type and the fields; every other length in the template is
   already relative to the body size. */
typedef struct {
    int font_size;
    int column;
    int side_padding;
    int top_padding;
    int bottom_padding;
    int field_height;
    int textarea_height;
    int choice_size;
} ReaderMetrics;

static int scale_px(int base, int zoom)
{
    long value = ((long)base * zoom + 50) / 100;
    if (value < 1) value = 1;
    return (int)value;
}

static ReaderMetrics reader_metrics(int zoom, int reading_width)
{
    if (zoom < READER_ZOOM_MIN) zoom = READER_ZOOM_MIN;
    if (zoom > READER_ZOOM_MAX) zoom = READER_ZOOM_MAX;
    if (reading_width < D_ENGINE_READING_WIDTH_MIN) reading_width = D_ENGINE_READING_WIDTH_MIN;
    if (reading_width > D_ENGINE_READING_WIDTH_MAX) reading_width = D_ENGINE_READING_WIDTH_MAX;
    return (ReaderMetrics){
        .font_size = scale_px(18, zoom),
        .column = scale_px(reading_width, zoom),
        .side_padding = scale_px(28, zoom),
        .top_padding = scale_px(68, zoom),
        .bottom_padding = scale_px(96, zoom),
        .field_height = scale_px(28, zoom),
        .textarea_height = scale_px(104, zoom),
        .choice_size = scale_px(18, zoom)
    };
}

#define DISTILL_THUMBNAIL_MAX_IMAGES 16
#define DISTILL_THUMBNAIL_MAX_BYTES (4u * 1024u * 1024u)
#define DISTILL_THUMBNAIL_BUDGET_MS 6000u
#define DISTILL_THUMBNAIL_FETCH_MS 2000L

static int thumbnail_size_index(const char *size)
{
    if (size && d_ieq(size, "small")) return 0;
    if (size && d_ieq(size, "large")) return 2;
    return 1;
}

static void thumbnail_dimensions(int size, int *width, int *height)
{
    if (size == 0) { *width = 160; *height = 120; }
    else if (size == 2) { *width = 480; *height = 360; }
    else { *width = 320; *height = 240; }
}

static const char *thumbnail_cache_find(const Engine *engine, const char *url, int size)
{
    for (size_t i = 0; i < engine->thumbnail_count; ++i)
        if (engine->thumbnail_cache[i].size == size &&
            d_eq(engine->thumbnail_cache[i].url, url))
            return engine->thumbnail_cache[i].uri;
    return NULL;
}

static void thumbnail_cache_store(Engine *engine, const char *url, int size, const char *uri)
{
    for (size_t i = 0; i < engine->thumbnail_count; ++i) {
        ThumbnailCacheEntry *entry = &engine->thumbnail_cache[i];
        if (entry->size == size && d_eq(entry->url, url)) {
            free(entry->uri);
            entry->uri = d_strdup(uri);
            return;
        }
    }
    d_vec_reserve((void **)&engine->thumbnail_cache, &engine->thumbnail_capacity,
                  engine->thumbnail_count, sizeof(*engine->thumbnail_cache),
                  engine->thumbnail_count + 1);
    engine->thumbnail_cache[engine->thumbnail_count++] =
        (ThumbnailCacheEntry){d_strdup(url), size, d_strdup(uri)};
}

/* Fetch and downscale content images for Browse with thumbnail. Failures are
   left empty so the template still shows its marker. The fetch is bounded in
   count, bytes, per-image time and total time; the bytes decide the format,
   and the decoder's own dimension and pixel limits guard the allocation. */
static void build_thumbnail_uris(Engine *engine, const char *json, const char *size_name,
                                 char ***uris_out, size_t *count_out)
{
    *uris_out = NULL;
    *count_out = 0;
    JSValue parsed = JS_ParseJSON(engine->context, json, strlen(json),
                                  "distill-extraction.json");
    if (JS_IsException(parsed)) {
        note_exception(engine, "thumbnail JSON");
        return;
    }
    JSValue media = JS_GetPropertyStr(engine->context, parsed, "media");
    int64_t count = json_array_length(engine, media);
    if (count <= 0) {
        JS_FreeValue(engine->context, media);
        JS_FreeValue(engine->context, parsed);
        return;
    }
    int size = thumbnail_size_index(size_name);
    int max_width = 0, max_height = 0;
    thumbnail_dimensions(size, &max_width, &max_height);
    char **uris = calloc((size_t)count, sizeof(*uris));
    if (!uris) {
        JS_FreeValue(engine->context, media);
        JS_FreeValue(engine->context, parsed);
        return;
    }
    int fetched = 0;
    uint64_t deadline = clock_ms() + DISTILL_THUMBNAIL_BUDGET_MS;
    for (int64_t i = 0; i < count && fetched < DISTILL_THUMBNAIL_MAX_IMAGES; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, media, (uint32_t)i);
        char *kind = json_property_string(engine, item, "kind");
        char *url = json_property_string(engine, item, "url");
        if (!d_eq(kind, "decorative") && (is_http_url(url) || d_starts(url, "file://"))) {
            const char *cached = thumbnail_cache_find(engine, url, size);
            if (cached) {
                uris[i] = d_strdup(cached);
                ++fetched;
            } else {
                uint64_t now = clock_ms();
                if (now < deadline) {
                    uint64_t remaining = deadline - now;
                    long timeout = remaining < (uint64_t)DISTILL_THUMBNAIL_FETCH_MS
                                       ? (long)remaining : DISTILL_THUMBNAIL_FETCH_MS;
                    DBuffer body;
                    long status = 0;
                    char *effective = NULL;
                    bool ok = fetch_sync_request(engine, url, &body, &status, &effective,
                                                 NULL, NULL, NULL, NULL, NULL, NULL,
                                                 DISTILL_THUMBNAIL_MAX_BYTES, timeout);
                    free(effective);
                    if (ok && status >= 200 && status < 400 && body.length) {
                        DImage decoded;
                        if (d_image_decode((const unsigned char *)body.data, body.length,
                                           &decoded)) {
                            DImage resized;
                            if (d_image_resize(&decoded, max_width, max_height, &resized)) {
                                char *uri = d_image_png_data_uri(&resized);
                                d_image_free(&resized);
                                if (uri) {
                                    thumbnail_cache_store(engine, url, size, uri);
                                    uris[i] = d_strdup(uri);
                                    free(uri);
                                    ++fetched;
                                }
                            }
                            d_image_free(&decoded);
                        }
                    }
                    dbuf_free(&body);
                }
            }
        }
        free(kind);
        free(url);
        JS_FreeValue(engine->context, item);
    }
    JS_FreeValue(engine->context, media);
    JS_FreeValue(engine->context, parsed);
    *uris_out = uris;
    *count_out = (size_t)count;
}

static char *reader_template(Engine *engine, const char *json, const char *theme,
                             bool native_forms, int zoom, int reading_width, bool browse,
                             const char *const *thumbnails, size_t thumbnail_count)
{
    ReaderMetrics metrics = reader_metrics(zoom, reading_width);

    JSValue parsed = JS_ParseJSON(engine->context, json, strlen(json), "distill-extraction.json");
    if (JS_IsException(parsed)) {
        note_exception(engine, "reader template JSON");
        return d_strdup("");
    }
    JSValue readability = JS_GetPropertyStr(engine->context, parsed, "readability");
    JSValue shape = JS_GetPropertyStr(engine->context, parsed, "shape");
    JSValue blocks = JS_GetPropertyStr(engine->context, parsed, "blocks");
    JSValue tables = JS_GetPropertyStr(engine->context, parsed, "tables");
    JSValue results = JS_GetPropertyStr(engine->context, parsed, "search_results");
    JSValue forms = JS_GetPropertyStr(engine->context, parsed, "forms");
    JSValue videos = JS_GetPropertyStr(engine->context, parsed, "videos");
    JSValue audio = JS_GetPropertyStr(engine->context, parsed, "audio");
    JSValue media = JS_GetPropertyStr(engine->context, parsed, "media");
    JSValue links = JS_GetPropertyStr(engine->context, parsed, "links");
    JSValue embedded_data = JS_GetPropertyStr(engine->context, parsed, "embedded_data");
    JSValue embedded_blocks = JS_GetPropertyStr(engine->context, embedded_data, "blocks");
    JSValue embedded_navigation = JS_GetPropertyStr(engine->context, embedded_data, "navigation");
    JSValue main_content = JS_GetPropertyStr(engine->context, parsed, "main_content");
    JSValue main_blocks = JS_GetPropertyStr(engine->context, main_content, "blocks");
    JSValue response_data = JS_GetPropertyStr(engine->context, parsed, "response_data");
    JSValue response_blocks = JS_GetPropertyStr(engine->context, response_data, "blocks");
    bool response_matched = false;
    if (JS_IsObject(response_data)) {
        JSValue matched = JS_GetPropertyStr(engine->context, response_data, "matched");
        response_matched = JS_ToBool(engine->context, matched);
        JS_FreeValue(engine->context, matched);
    }
    char *shape_kind = json_property_string(engine, shape, "kind");
    char *title = json_property_string(engine, parsed, "title");
    char *content = d_strdup("");
    char *text_dir = d_strdup("");
    char *text_lang = d_strdup("");
    if (!JS_IsNull(readability) && !JS_IsUndefined(readability)) {
        char *readable_title = json_property_string(engine, readability, "title");
        if (*readable_title) { free(title); title = readable_title; }
        else free(readable_title);
        content = json_property_string(engine, readability, "content");
        free(text_dir); text_dir = json_property_string(engine, readability, "dir");
        free(text_lang); text_lang = json_property_string(engine, readability, "lang");
    }
    /* The reader renders its own template, so the source document's
       directionality has to be carried across deliberately or a
       right-to-left article is laid out flush left. */
    bool rtl = d_ieq(text_dir, "rtl");
    /* The page located the item the URL asked for, so that item leads and the
       stream it came from follows. This wins over Readability, which scores the
       densest container and on a liveblog permalink returns the whole stream
       with the requested post somewhere inside it. */
    bool main_found = false;
    bool article_only = false;
    bool embedded_mapped = false;
    if (JS_IsObject(embedded_data)) {
        JSValue matched = JS_GetPropertyStr(engine->context, embedded_data, "matched");
        embedded_mapped = JS_ToBool(engine->context, matched);
        JS_FreeValue(engine->context, matched);
    }
    if (JS_IsObject(main_content)) {
        JSValue found = JS_GetPropertyStr(engine->context, main_content, "found");
        main_found = JS_ToBool(engine->context, found);
        JS_FreeValue(engine->context, found);
        JSValue scope = JS_GetPropertyStr(engine->context, main_content, "article_only");
        article_only = JS_IsBool(scope) && JS_ToBool(engine->context, scope);
        JS_FreeValue(engine->context, scope);
    }
    char *main_heading = d_strdup("");
    if (main_found) {
        free(main_heading);
        main_heading = json_main_heading(engine, main_blocks);
        if (!*main_heading) { free(main_heading); main_heading = json_property_string(engine, main_content, "title"); }
    }
    bool link_index = json_is_dense_link_index(engine, blocks) ||
                      html_is_dense_link_index(content);

    const DTheme *palette = d_theme_get(theme && *theme ? theme : "warm");

    DBuffer output;
    dbuf_init(&output);
    dbuf_puts(&output, "<!doctype html><html");
    if (*text_lang) {
        dbuf_puts(&output, " lang=\"");
        append_html_escaped(&output, text_lang);
        dbuf_puts(&output, "\"");
    }
    if (*text_dir) {
        dbuf_puts(&output, " dir=\"");
        append_html_escaped(&output, text_dir);
        dbuf_puts(&output, "\"");
    }
    dbuf_puts(&output,
        "><head><meta charset=\"utf-8\"><title>");
    append_html_escaped(&output, title);
    dbuf_puts(&output,
        "</title><style>"
        ":root{--page-background:");
    dbuf_puts(&output, palette->page_background);
    dbuf_puts(&output, ";--page-text:");
    dbuf_puts(&output, palette->page_text);
    dbuf_puts(&output, ";--main-background:");
    dbuf_puts(&output, palette->main_background);
    dbuf_puts(&output, ";--heading-text:");
    dbuf_puts(&output, palette->heading_text);
    dbuf_puts(&output, ";--card-background:");
    dbuf_puts(&output, palette->card_background);
    dbuf_puts(&output, ";--border:");
    dbuf_puts(&output, palette->border);
    dbuf_puts(&output, ";--link:");
    dbuf_puts(&output, palette->link);
    dbuf_puts(&output, ";--pre-background:");
    dbuf_puts(&output, palette->pre_background);
    dbuf_puts(&output, ";--muted:");
    dbuf_puts(&output, palette->muted);
    dbuf_puts(&output,
        "}html,body{margin:0;padding:0;background:var(--page-background);color:var(--page-text);}");
    /* The measure lives on <body>, which is the one box guaranteed to be a
       block here: the reader stylesheet has no rule for <main>, which
       lays out as an inline box, and giving that box the measure instead
       changes how the margins inside the page collapse. So body is capped at
       the measure plus its gutters and centred in whatever the surface is,
       and everything inside it lays out exactly as it did at a fixed width.
       <html> carries the same background, so the surface stays one colour
       either side of it. */
    dbuf_printf(&output,
        "body{font-family:\"Source Serif 4\",serif;font-size:%dpx;line-height:1.58;"
        "max-width:%dpx;margin:0 auto;"
        "padding-top:%dpx;padding-right:%dpx;padding-bottom:%dpx;padding-left:%dpx;}"
        "main{max-width:%dpx;margin:0 auto;background:var(--main-background);}",
        metrics.font_size, metrics.column,
        metrics.top_padding, metrics.side_padding,
        metrics.bottom_padding, metrics.side_padding, metrics.column);
    dbuf_puts(&output,
        "h1,h2,h3,h4,h5,h6,.eyebrow,button,input,.button,th{font-family:\"Source Sans 3\",sans-serif;}"
        "h1{font-size:2.5em;line-height:1.1;letter-spacing:-.025em;margin:0 0 .75em;color:var(--heading-text);}"
        "h2{font-size:1.45em;line-height:1.2;margin:1.6em 0 .45em;color:var(--heading-text);}"
        "h3{font-size:1.2em;line-height:1.25;margin:1.4em 0 .4em;color:var(--heading-text);}"
        "h4{font-size:1.05em;line-height:1.3;margin:1.3em 0 .35em;color:var(--heading-text);}"
        "h5{font-size:.95em;line-height:1.35;margin:1.2em 0 .3em;color:var(--heading-text);}"
        "h6{font-size:.85em;line-height:1.4;margin:1.15em 0 .3em;color:var(--heading-text);}"
        ".link-index h2,.link-index h3{font-size:1em;line-height:1.35;margin:0 0 .55em;font-weight:600;}"
        ".link-index p,.link-index ul,.link-index ol{line-height:1.35;margin:0 0 .55em;}"
        "p,ul,ol,pre,blockquote{margin:0 0 1.05em;}"
        "a{color:var(--link);}pre,code{font-family:\"Source Code Pro\",monospace;}pre{padding:1em;overflow:hidden;white-space:pre-wrap;overflow-wrap:anywhere;background:var(--pre-background);border-radius:4px;font-size:.86em;line-height:1.45;}"
        "blockquote{margin-left:1.2em;padding-left:1em;border-left:3px solid var(--border);color:var(--muted);}"
        "img,video,iframe{max-width:100%;height:auto;}"
        "table{width:100%;border-collapse:collapse;margin:0 0 1.5em;}th,td{text-align:left;padding:.55em .6em;border-bottom:1px solid var(--border);}"
        "table.layout-table{display:block;width:auto;border-collapse:separate;border-spacing:0;margin:0;}"
        "table.layout-table tbody,table.layout-table thead,table.layout-table tfoot,table.layout-table tr,table.layout-table td,table.layout-table th{display:block;width:auto;border:0;padding:0;margin:0;background:transparent;font-weight:inherit;}"
        ".table-card,.form-card,.video-card,.audio-card,.media-gallery,.result-list{margin:2em 0;padding:1.2em;background:var(--card-background);border:1px solid var(--border);border-radius:5px;}"
        ".result-card{padding:.7em 0;border-bottom:1px solid var(--border);}.result-card h3{margin:0 0 .3em;}"
        ".form-card form{margin:0;background:transparent;text-align:left;}"
        ".form-field-label{display:block;margin:.7em 0 0;color:var(--page-text);text-align:left;}");
    /* A native control is placed on the geometry reader_layout reports for the
       field it replaces, so a field that does not grow with the type leaves
       the reader with page-sized text in thumbnail-sized boxes. */
    dbuf_printf(&output,
        ".form-field-input{display:block;width:100%%;height:%dpx;box-sizing:border-box;margin:3px 0 0;padding:.55em;border:1px solid var(--border);border-radius:3px;background:var(--main-background);color:var(--page-text);text-align:left;}"
        ".form-field-textarea{display:block;width:100%%;height:%dpx;box-sizing:border-box;margin:3px 0 0;padding:.55em;border:1px solid var(--border);border-radius:3px;background:var(--main-background);color:var(--page-text);font:inherit;text-align:left;resize:none;}"
        ".form-field-select{display:block;width:100%%;height:%dpx;box-sizing:border-box;margin:3px 0 0;padding:0 .35em;border:1px solid var(--border);border-radius:3px;background:var(--main-background);color:var(--page-text);font:inherit;text-align:left;}"
        ".form-choice{display:block;margin:.55em 0 0;color:var(--page-text);text-align:left;}"
        ".form-choice-input{display:inline-block;width:%dpx;height:%dpx;box-sizing:border-box;margin:0 .45em 0 0;padding:0;vertical-align:middle;}",
        metrics.field_height, metrics.textarea_height, metrics.field_height,
        metrics.choice_size, metrics.choice_size);
    dbuf_puts(&output,
        ".form-choice span{vertical-align:middle;}"
        ".form-card form>button{margin:.7em .45em 0 0;text-align:left;}"
        "button,.button{display:inline-block;padding:.55em .85em;border:0;border-radius:3px;background:var(--link);color:white;text-decoration:none;font:inherit;}"
        ".video-card h2,.audio-card h2,.table-card h2,.form-card h2,.media-gallery h2,.result-list h2{margin-top:0;}"
        ".media-meta{color:var(--muted);margin:0 0 0.8em 0;}"
        ".audio-row{margin:0 0 .5em 0;}"
        ".audio-name{display:inline-block;min-width:17em;}"
        ".button-secondary{background:var(--card-background);border:1px solid var(--border);color:var(--page-text);}"
        ".video-card .button,.audio-card .button{margin:0 .5em .5em 0;}"
        ".eyebrow,.media-url{font-size:.78em;color:var(--muted);}"
        ".section-anchor{display:block;width:1px;height:1px;overflow:hidden;}"
        ".media-item{margin:0 0 .75em;}"
        ".media-marker{margin:0 0 .35em;}"
        ".media-kind{font-family:\"Source Sans 3\",sans-serif;font-size:.78em;font-weight:bold;color:var(--muted);}"
        ".media-thumbnail{display:inline-block;margin:0 0 .5em;}"
        ".media-thumbnail img{display:block;border:1px solid var(--border);border-radius:3px;}"
        ".reader-list-item{padding-left:1em;}"
        ".reader-list-level-2{padding-left:2em;}"
        ".reader-list-level-3{padding-left:3em;}"
        ".reader-list-level-4{padding-left:4em;}"
        ".reader-list-level-5{padding-left:5em;}"
        ".reader-list-level-6{padding-left:6em;}"
        /* The promoted item keeps article spacing even when the page around it
           is a dense index, because it is being read, not scanned. */
        ".main-content{margin:0 0 1em;}"
        ".link-index .main-content p{line-height:1.62;margin:0 0 1.05em;}"
        ".link-index .main-content h2{font-size:1.45em;line-height:1.2;margin:1.7em 0 .55em;font-weight:bold;}"
        ".link-index .main-content h3{font-size:1.15em;line-height:1.25;margin:1.35em 0 .45em;font-weight:bold;}"
        ".main-rest{border-top:1px solid var(--border);padding-top:1.1em;margin-top:2.4em;margin-bottom:1.4em;}");
    if (native_forms)
        dbuf_puts(&output,
                  ".form-card form input,.form-card form textarea,"
                  ".form-card form select,.form-card form button{color:var(--card-background);"
                  "background:var(--card-background);background-image:none;"
                  "border-color:var(--card-background);text-shadow:none;}");
    /* reader_layout exposes a form control's content box. Native GTK controls are
       positioned from that geometry, so remove the source control's padding
       and border only while it is hidden behind its GTK replacement. Its
       reported origin is then the outer edge that GTK must occupy. Explicit
       border-box dimensions still reserve the following field's space. */
    if (native_forms)
        dbuf_puts(&output,
                  ".form-card form input,.form-card form textarea,.form-card form select{padding:0;border-width:0;}");
    /* Mirrored rules rather than logical properties: reader_layout lays out the
       reader template, and physical sides are what it reliably supports. */
    if (rtl) {
        dbuf_puts(&output,
            "body{text-align:right;}"
            "th,td{text-align:right;}"
            "blockquote{margin-left:0;margin-right:1.2em;padding-left:0;padding-right:1em;"
            "border-left:0;border-right:3px solid var(--border);}"
            ".reader-list-item{padding-left:0;padding-right:1em;}"
            "pre{text-align:left;}");
    }
    dbuf_puts(&output,
        "</style></head><body><main id=\"top\"");
    if (link_index) dbuf_puts(&output, " class=\"link-index\"");
    dbuf_puts(&output, "><h1>");
    const char *heading = *main_heading ? main_heading : (*title ? title : "Untitled page");
    bool duckduckgo_challenge = d_eq(engine->challenge, "duckduckgo");
    if (engine->external_search) heading = duckduckgo_challenge ? "DuckDuckGo" : "Google Search";
    append_html_escaped(&output, heading);
    dbuf_puts(&output, "</h1>");
    JSValue diagnostics = JS_GetPropertyStr(engine->context, parsed, "diagnostics");
    char *content_status = candidate_string(engine, diagnostics, "content_status");
    if (d_eq(content_status, "incomplete"))
        dbuf_puts(&output, "<p class=\"eyebrow\" role=\"status\">Main content may be incomplete.</p>");
    free(content_status);
    JS_FreeValue(engine->context, diagnostics);
    bool prefer_link_blocks = !main_found && json_blocks_have_article_links(engine, blocks);
    bool browse_rendered = false;
    if (browse && !engine->external_search) {
        JSValue sequence = JS_GetPropertyStr(engine->context, parsed, "sequence");
        int64_t sequence_count = json_array_length(engine, sequence);
        JS_FreeValue(engine->context, sequence);
        if (sequence_count > 0) {
            dbuf_puts(&output, "<p class=\"eyebrow browse-jump\"><a href=\"distill-section:main\">"
                               "Jump to main content</a></p>");
            append_browse_sequence(engine, parsed, &output, thumbnails, thumbnail_count);
            if (embedded_mapped && json_array_length(engine, embedded_blocks) > 0) {
                dbuf_puts(&output, "<section class=\"embedded-content\">");
                append_json_blocks(engine, embedded_blocks, &output, false);
                dbuf_puts(&output, "</section>");
            }
            append_json_videos(engine, videos, &output);
            browse_rendered = true;
        }
    }
    bool blocks_rendered = false;
    if (browse_rendered) {
        /* The ordered sequence above is the complete Browse view. */
        blocks_rendered = true;
    } else if (engine->external_search) {
        dbuf_puts(&output, duckduckgo_challenge
            ? "<p>DuckDuckGo requested verification before showing search results.</p><p>"
            : "<p>Google requires a full browser to show results for this search.</p><p>");
        const char *label = duckduckgo_challenge ? "Open DuckDuckGo in browser" : "Open Google Search in browser";
        append_media_action(&output, "distill-open:", engine->external_search, label, true);
        dbuf_puts(&output, "</p>");
    } else if (d_eq(shape_kind, "search-results") && google_page_url(engine->source_url, "/search")) {
        append_json_results(engine, results, &output);
        append_json_forms(engine, forms, &output);
    } else if (main_found) {
        dbuf_puts(&output, "<section class=\"main-content\">");
        bool inline_images = append_json_blocks(engine, main_blocks, &output, false);
        dbuf_puts(&output, "</section>");
        if (!article_only && json_blocks_outside_main(engine, blocks) > 0) {
            dbuf_puts(&output, "<p class=\"eyebrow main-rest\">Rest of the page</p>");
            append_json_blocks(engine, blocks, &output, true);
            blocks_rendered = true;
        }
        /* None of these is a text block, and all of them are ordinarily
           inside main rather than outside it. Leaving them to the "rest of
           the page" branch meant a page whose <main> held the whole document
           -- which is most pages that mark one up at all -- reached the
           reader with its table, its results, its gallery and its video
           actions silently dropped. A table page rendered as a heading and
           nothing else. */
        append_json_table(engine, tables, &output);
        append_json_results(engine, results, &output);
        append_json_videos(engine, videos, &output);
        append_json_media(engine, media, &output, !inline_images);
        /* Forms are separate interactive content, not text blocks. Keep them
           available even when the reader selected the whole page as main. */
        append_json_forms(engine, forms, &output);
    } else if (d_eq(shape_kind, "article") && *content && !prefer_link_blocks) {
        append_readable_content(engine, content, media, &output);
        if (embedded_mapped && json_array_length(engine, embedded_blocks) > 0) {
            dbuf_puts(&output, "<section class=\"embedded-content\">");
            append_json_blocks(engine, embedded_blocks, &output, false);
            dbuf_puts(&output, "</section>");
        }
        append_json_forms(engine, forms, &output);
    } else if (d_eq(shape_kind, "docs")) {
        append_json_blocks(engine, blocks, &output, main_found);
        blocks_rendered = true;
        append_json_forms(engine, forms, &output);
    } else if (d_eq(shape_kind, "table")) {
        append_json_table(engine, tables, &output);
        append_json_forms(engine, forms, &output);
    } else if (d_eq(shape_kind, "search-results")) {
        append_json_results(engine, results, &output);
        append_json_forms(engine, forms, &output);
    } else if (d_eq(shape_kind, "form")) {
        append_json_forms(engine, forms, &output);
    } else if (d_eq(shape_kind, "video")) {
        append_json_blocks(engine, blocks, &output, main_found);
        blocks_rendered = true;
        append_json_videos(engine, videos, &output);
        append_json_links(engine, links, &output);
        append_json_forms(engine, forms, &output);
    } else if (d_eq(shape_kind, "image-heavy")) {
        append_json_media(engine, media, &output, true);
        append_json_links(engine, links, &output);
        append_json_forms(engine, forms, &output);
    } else {
        append_json_blocks(engine, blocks, &output, main_found);
        blocks_rendered = true;
        append_json_table(engine, tables, &output);
        append_json_results(engine, results, &output);
        append_json_forms(engine, forms, &output);
        append_json_videos(engine, videos, &output);
        if (!prefer_link_blocks) append_json_media(engine, media, &output, true);
    }
    if (!browse_rendered && response_matched && !blocks_rendered &&
        json_array_length(engine, response_blocks) > 0) {
        dbuf_puts(&output, "<section class=\"response-content\">");
        append_json_blocks(engine, response_blocks, &output, false);
        dbuf_puts(&output, "</section>");
    }
    /* Audio is the one medium the reader plays itself, and no shape decision
       should be able to swallow it: a podcast page is an article, a station
       page is a link index, and the player is the point of both. Rendered once
       here rather than per branch, after whatever the shape chose. */
    append_json_audio(engine, audio, &output);
    if (embedded_mapped) append_json_navigation(engine, embedded_navigation, &output);
    dbuf_puts(&output, "</main></body></html>");
    free(shape_kind);
    free(title);
    free(main_heading);
    free(content);
    free(text_dir);
    free(text_lang);
    JS_FreeValue(engine->context, shape);
    JS_FreeValue(engine->context, blocks);
    JS_FreeValue(engine->context, tables);
    JS_FreeValue(engine->context, results);
    JS_FreeValue(engine->context, forms);
    JS_FreeValue(engine->context, videos);
    JS_FreeValue(engine->context, audio);
    JS_FreeValue(engine->context, media);
    JS_FreeValue(engine->context, links);
    JS_FreeValue(engine->context, response_blocks);
    JS_FreeValue(engine->context, response_data);
    JS_FreeValue(engine->context, embedded_blocks);
    JS_FreeValue(engine->context, embedded_navigation);
    JS_FreeValue(engine->context, embedded_data);
    JS_FreeValue(engine->context, main_blocks);
    JS_FreeValue(engine->context, main_content);
    JS_FreeValue(engine->context, readability);
    JS_FreeValue(engine->context, parsed);
    return dbuf_take(&output);
}

#endif /* DISTILL_READER */

#ifdef DISTILL_RENDER
/* local_path is a file the engine has already downloaded, or empty. When it
   is there the viewer shows the image; when it is not it shows what it knows
   about the image instead, which is the honest state before a fetch has
   happened or after one has failed. */
static char *viewer_template(Engine *engine, const char *json, int media_index,
                             const char *local_path)
{
    JSValue parsed = JS_ParseJSON(engine->context, json, strlen(json), "distill-extraction.json");
    if (JS_IsException(parsed)) {
        note_exception(engine, "media viewer JSON");
        return d_strdup("");
    }
    JSValue media = JS_GetPropertyStr(engine->context, parsed, "media");
    int64_t count = json_array_length(engine, media);
    if (media_index < 0 || media_index >= count) {
        JS_FreeValue(engine->context, media);
        JS_FreeValue(engine->context, parsed);
        return d_strdup("");
    }
    JSValue item = JS_GetPropertyUint32(engine->context, media, (uint32_t)media_index);
    char *kind = json_property_string(engine, item, "kind");
    char *url = json_property_string(engine, item, "url");
    char *alt = json_property_string(engine, item, "alt");
    char *caption = json_property_string(engine, item, "caption");
    const char *label = *alt ? alt : *caption ? caption : "Image reference";
    DBuffer output;
    dbuf_init(&output);
    dbuf_puts(&output,
        "<!doctype html><html><head><meta charset=\"utf-8\"><title>Media viewer</title><style>"
        /* Deliberately plain block layout. An earlier version centred the
           image with flexbox inside a calc() height, and the reference drew a
           fraction of it.

           The stage is full bleed and everything else is inset with margins,
           for a reason worth writing down: the renderer fits an image to the
           surface width, so a stage inset by N would lose N pixels off the
           right of every wide image. Horizontal padding is avoided because in
           the reference build a padding rule shifted sibling blocks as well
           as its own, which moved the stage and clipped the image again. */
        "html,body{margin:0;background:#17191b;color:#f5f1e8;}"
        "body{font-family:sans-serif;padding:26px 0;}"
        ".top{font-size:.82em;color:#aaa79f;margin:0 30px 20px;}"
        ".stage{background:#24272a;margin:0 0 18px;}"
        ".stage img{display:block;}"
        ".placeholder{padding:60px 20px;text-align:center;background:#3a3f42;color:#d4d0c7;font-size:1.2em;}"
        ".caption{margin:0 30px;}.caption strong{font-size:1.2em;}"
        ".url{color:#aaa79f;font-size:.8em;margin:4px 30px 16px;}"
        ".nav{color:#78b9cf;margin:0 30px;}a{color:#78b9cf;text-decoration:none;}.nav a{margin-right:16px;}"
        "</style></head><body><div class=\"top\">Distill media viewer · ");
    dbuf_printf(&output, "%d of %lld · %s", media_index + 1, (long long)count,
                d_eq(kind, "decorative") ? "decorative reference" : "content reference");
    dbuf_puts(&output, "</p><div class=\"stage\">");
    DImage decoded = {0};
    bool shown = local_path && *local_path && d_image_load_file(local_path, &decoded);
    if (shown) {
        /* No width or height: the renderer fits the image to the surface and
           an explicit size would stop it being drawn at all. */
        d_image_free(&decoded);
        dbuf_puts(&output, "<img src=\"");
        append_html_escaped(&output, local_path);
        dbuf_puts(&output, "\" alt=\"");
        append_html_escaped(&output, alt);
        dbuf_puts(&output, "\">");
    } else {
        dbuf_puts(&output, "<div class=\"placeholder\">");
        if (local_path && *local_path) append_html_escaped(&output, d_image_last_error());
        else append_html_escaped(&output, label);
        dbuf_puts(&output, "</div>");
    }
    dbuf_puts(&output, "</div><div class=\"caption\"><strong>");
    append_html_escaped(&output, label);
    dbuf_puts(&output, "</strong>");
    if (*caption && !d_eq(caption, label)) {
        dbuf_puts(&output, "<p>");
        append_html_escaped(&output, caption);
        dbuf_puts(&output, "</p>");
    }
    dbuf_puts(&output, "<div class=\"url\">");
    append_display_url(&output, url);
    dbuf_puts(&output, "</div><div class=\"nav\">");
    if (media_index > 0) dbuf_puts(&output, "<a href=\"#previous\">Previous</a> · ");
    else dbuf_puts(&output, "Previous · ");
    if (media_index + 1 < count) dbuf_puts(&output, "<a href=\"#next\">Next</a>");
    else dbuf_puts(&output, "Next");
    dbuf_puts(&output, "</div></body></html>");
    free(kind); free(url); free(alt); free(caption);
    JS_FreeValue(engine->context, item);
    JS_FreeValue(engine->context, media);
    JS_FreeValue(engine->context, parsed);
    return dbuf_take(&output);
}

static bool save_media_file(Engine *engine, const char *json, int media_index,
                             const char *path)
{
    JSValue parsed = JS_ParseJSON(engine->context, json, strlen(json), "distill-extraction.json");
    if (JS_IsException(parsed)) return false;
    JSValue media = JS_GetPropertyStr(engine->context, parsed, "media");
    int64_t count = json_array_length(engine, media);
    if (media_index < 0 || media_index >= count) {
        JS_FreeValue(engine->context, media);
        JS_FreeValue(engine->context, parsed);
        return false;
    }
    JSValue item = JS_GetPropertyUint32(engine->context, media, (uint32_t)media_index);
    char *url = json_property_string(engine, item, "url");
    bool ok = is_http_url(url);
    DBuffer body;
    dbuf_init(&body);
    long status = 0;
    if (ok) ok = fetch_sync(engine, url, &body, &status, NULL);
    if (ok) {
        FILE *file = d_fopen(path, "wb");
        if (!file) ok = false;
        else {
            ok = fwrite(body.data, 1, body.length, file) == body.length;
            if (fclose(file) != 0) ok = false;
        }
    }
    dbuf_free(&body);
    if (!ok) note("unable to save media %s (status %ld)\n", url, status);
    free(url);
    JS_FreeValue(engine->context, item);
    JS_FreeValue(engine->context, media);
    JS_FreeValue(engine->context, parsed);
    return ok;
}
#endif

static bool write_file_bytes(const char *path, const char *data, size_t length);

#ifdef DISTILL_READER
/* The reader page laid out in character cells, as the terminal would show
   it, written as plain text. Rows 0 means the whole page. */
static bool write_cells(const char *template, int columns, int rows, const char *path)
{
    ReaderLayout *layout = reader_layout(template, &(ReaderLayoutOptions){.columns = columns});
    if (!layout) return false;
    char *text = reader_layout_dump(layout, 0, rows);
    bool ok = write_file_bytes(path, text, strlen(text));
    free(text);
    reader_layout_free(layout);
    return ok;
}
#endif

static bool write_file_bytes(const char *path, const char *data, size_t length)
{
    if (!path || !data) return false;
    FILE *file = d_fopen(path, "wb");
    if (!file) return false;
    bool ok = fwrite(data, 1, length, file) == length;
    if (fclose(file) != 0) ok = false;
    return ok;
}

#ifdef DISTILL_READER
/* Write the Browse variants: the plain ordered page and, when requested, the
   one whose image entries carry thumbnails. The thumbnails are fetched here
   because the engine owns the network, session cookies and image decoder. */
static bool write_browse_templates(Engine *engine, const char *json, const char *theme,
                                   bool native_forms, int zoom, int reading_width,
                                   const char *browse_path, const char *thumb_path,
                                   const char *thumbnail_size)
{
    if (browse_path) {
        char *html = reader_template(engine, json, theme, native_forms, zoom, reading_width,
                                     true, NULL, 0);
        bool ok = html && *html && write_file_bytes(browse_path, html, strlen(html));
        free(html);
        if (!ok) return false;
    }
    if (thumb_path) {
        char **uris = NULL;
        size_t count = 0;
        build_thumbnail_uris(engine, json, thumbnail_size, &uris, &count);
        char *html = reader_template(engine, json, theme, native_forms, zoom, reading_width,
                                     true, (const char *const *)uris, count);
        bool ok = html && *html && write_file_bytes(thumb_path, html, strlen(html));
        free(html);
        for (size_t i = 0; i < count; ++i) free(uris ? uris[i] : NULL);
        free(uris);
        if (!ok) return false;
    }
    return true;
}
#endif

static void save_session(Engine *engine);

static void engine_cleanup(Engine *engine)
{
    if (!engine) return;
    for (size_t i = 0; i < engine->timers.length; ++i) {
        JS_FreeValue(engine->context, engine->timers.items[i].callback);
        JS_FreeValue(engine->context, engine->timers.items[i].argument);
    }
    free(engine->timers.items);
    for (size_t i = 0; i < engine->listeners.length; ++i) {
        free(engine->listeners.items[i].type);
        JS_FreeValue(engine->context, engine->listeners.items[i].callback);
    }
    free(engine->listeners.items);
    for (size_t i = 0; i < engine->requests.length; ++i) free_request(engine, engine->requests.items[i]);
    free(engine->requests.items);
    for (size_t i = 0; i < engine->response_count; ++i)
        free_response_record(&engine->responses[i]);
    free(engine->responses);
    if (engine->context) {
        JS_FreeValue(engine->context, engine->document);
        JS_FreeValue(engine->context, engine->window);
        JS_FreeValue(engine->context, engine->global);
        JS_FreeContext(engine->context);
    }
    if (engine->runtime) JS_FreeRuntime(engine->runtime);
    /* Written while the share still holds the cookies, or a login is lost. */
    save_session(engine);
    if (engine->multi) curl_multi_cleanup(engine->multi);
    if (engine->share) curl_share_cleanup(engine->share);
    free(engine->session_path);
    free(engine->script_cookies);
    d_cookie_metadata_free(&engine->cookie_meta);
    free(engine->navigation_url);
    free(engine->navigation_kind);
    free(engine->www_authenticate);
    for (size_t i = 0; i < engine->auth_credential_count; ++i) {
        free(engine->auth_credentials[i].origin);
        free(engine->auth_credentials[i].user);
        if (engine->auth_credentials[i].password) {
            memset(engine->auth_credentials[i].password, 0,
                   strlen(engine->auth_credentials[i].password));
            free(engine->auth_credentials[i].password);
        }
    }
    free(engine->auth_credentials);
    free(engine->auth_challenge_host);
    free(engine->auth_challenge_value);
    for (size_t i = 0; i < engine->thumbnail_count; ++i) {
        free(engine->thumbnail_cache[i].url);
        free(engine->thumbnail_cache[i].uri);
    }
    free(engine->thumbnail_cache);
    free(engine->external_search);
    free(engine->source_url); free(engine->base_url);
    *engine = (Engine){0};
}

/* A session file holds live credentials: anything able to read it can act as
   the user on every site in it. It is created private and refused if it is
   not, rather than silently writing cookies into a file others can read. */
static bool prepare_session_file(Engine *engine, const char *path)
{
    unsigned mode = 0;
    switch (d_fs_ensure_private(path, &mode)) {
    case D_FS_PRIVATE_OK:
    case D_FS_PRIVATE_CREATED:
        break;
    case D_FS_PRIVATE_NOT_A_FILE:
        note("session file %s is not a regular file\n", path);
        return false;
    case D_FS_PRIVATE_SHARED:
#ifdef DISTILL_WINDOWS
        note("refusing session file %s: Windows permissions allow access by other users\n", path);
#else
        note("refusing session file %s: mode %04o is accessible to other users; "
                "run chmod 600 on it\n",
                path, mode);
#endif
        return false;
    case D_FS_PRIVATE_FAILED:
        note("unable to create session file %s: %s\n", path, strerror(errno));
        return false;
    }
    engine->session_path = d_strdup(path);
    return true;
}

/* The session file is a Netscape cookie file, the format libcurl reads and
   writes. Each line goes to the cookie engine as it is; comments do not,
   except the "#HttpOnly_" prefix, which is part of a cookie line. */
static void load_session(Engine *engine)
{
    size_t length = 0;
    char *text = d_read_file(engine->session_path, &length);
    if (!text) return;
    CURL *easy = curl_easy_init();
    if (easy) {
        curl_easy_setopt(easy, CURLOPT_SHARE, engine->share);
        curl_easy_setopt(easy, CURLOPT_COOKIEFILE, "");
        for (char *line = text; line && *line;) {
            char *end = strchr(line, '\n');
            if (end) *end = '\0';
            size_t size = strlen(line);
            if (size && line[size - 1] == '\r') line[--size] = '\0';
            if (d_starts(line, "#Distill-SameSite\t")) {
                char *fields[5] = {0};
                size_t count = 0;
                char *cursor = line;
                while (count < 5) {
                    fields[count++] = cursor;
                    char *tab = strchr(cursor, '\t');
                    if (!tab) break;
                    *tab = '\0';
                    cursor = tab + 1;
                }
                if (count == 5) {
                    DCookieSameSite samesite = D_COOKIE_SAMESITE_LAX;
                    if (d_ieq(fields[4], "strict")) samesite = D_COOKIE_SAMESITE_STRICT;
                    else if (d_ieq(fields[4], "none")) samesite = D_COOKIE_SAMESITE_NONE;
                    d_cookie_metadata_set(&engine->cookie_meta, fields[1], fields[2],
                                          fields[3], samesite);
                }
            } else if (size && (line[0] != '#' || d_starts(line, "#HttpOnly_"))) {
                curl_easy_setopt(easy, CURLOPT_COOKIELIST, line);
            }
            line = end ? end + 1 : NULL;
        }
        curl_easy_cleanup(easy);
    }
    memset(text, 0, length);
    free(text);
}

/* Everything the jar holds, the loaded cookies included, so a run that set
   none leaves the file as it found it. Replaced whole: a crash mid-write
   leaves the old session, not half of the new one. */
static void save_session(Engine *engine)
{
    if (!engine->session_path || !engine->share) return;
    CURL *easy = curl_easy_init();
    if (!easy) return;
    curl_easy_setopt(easy, CURLOPT_SHARE, engine->share);
    curl_easy_setopt(easy, CURLOPT_COOKIEFILE, "");
    struct curl_slist *list = NULL;
    if (curl_easy_getinfo(easy, CURLINFO_COOKIELIST, &list) == CURLE_OK) {
        DBuffer out;
        dbuf_init(&out);
        dbuf_puts(&out, "# Netscape HTTP Cookie File\n# Written by distill; holds live credentials.\n\n");
        for (struct curl_slist *item = list; item; item = item->next) {
            dbuf_puts(&out, item->data);
            dbuf_puts(&out, "\n");
        }
        for (size_t i = 0; i < engine->cookie_meta.count; ++i) {
            const DCookieMeta *meta = &engine->cookie_meta.items[i];
            const char *samesite = meta->samesite == D_COOKIE_SAMESITE_STRICT ? "strict" :
                                   meta->samesite == D_COOKIE_SAMESITE_NONE ? "none" : "lax";
            dbuf_printf(&out, "#Distill-SameSite\t%s\t%s\t%s\t%s\n",
                        meta->domain, meta->path, meta->name, samesite);
        }
        if (d_fs_exists(engine->session_path) &&
            !d_fs_replace(engine->session_path, out.data, out.length))
            note("unable to save session file %s", engine->session_path);
        memset(out.data, 0, out.length);
        dbuf_free(&out);
    }
    curl_slist_free_all(list);
    curl_easy_cleanup(easy);
}

static bool init_network(Engine *engine, const char *session_file)
{
    if (session_file && *session_file && !prepare_session_file(engine, session_file)) return false;
    engine->share = curl_share_init();
    if (!engine->share ||
        curl_share_setopt(engine->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE) != CURLSHE_OK) {
        if (engine->share) curl_share_cleanup(engine->share);
        engine->share = NULL;
        free(engine->session_path);
        engine->session_path = NULL;
        return false;
    }
    engine->multi = curl_multi_init();
    if (!engine->multi) {
        curl_share_cleanup(engine->share);
        engine->share = NULL;
        free(engine->session_path);
        engine->session_path = NULL;
        return false;
    }
    if (engine->session_path) load_session(engine);
    return true;
}

static bool set_document_base(Engine *engine)
{
    const char *source =
        "(function(){var b=document.querySelector('base');if(b)return b.getAttribute('href') || '';"
        "if(location.protocol === 'file:'){var c=document.querySelector('link[rel=canonical]');"
        "return c ? (c.getAttribute('href') || '') : '';}return '';})()";
    JSValue value = JS_Eval(engine->context, source, strlen(source), "distill-base.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(value)) { note_exception(engine, "base href"); return false; }
    char *href = js_string(engine->context, value);
    JS_FreeValue(engine->context, value);
    if (*href) {
        char *resolved = resolve_url(engine->source_url, href);
        free(engine->base_url); engine->base_url = resolved;
    }
    free(href);
    return true;
}

/* The formats the audio core actually decodes, recognised from the bytes
   rather than from a served content type the page controls. Keeping this in
   step with media_is_playable in the extractor is the point: a card offers
   Play only for these, and the fetch refuses anything else. */
#define DISTILL_CSS_IMPORT_DEPTH 4
#define DISTILL_CSS_IMPORT_BYTES (512u * 1024u)
#define DISTILL_CSS_IMPORT_TOTAL (1024u * 1024u)

typedef struct {
    char **visited;
    size_t count;
    size_t total_bytes;
} CssImportState;

static bool css_import_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static bool css_import_visited(const CssImportState *state, const char *url)
{
    for (size_t i = 0; i < state->count; ++i)
        if (d_eq(state->visited[i], url)) return true;
    return false;
}

static void css_import_mark(CssImportState *state, const char *url)
{
    state->visited = d_xrealloc(state->visited, (state->count + 1) * sizeof(*state->visited));
    state->visited[state->count++] = d_strdup(url);
}

static char *css_import_parse_href(const char *css, size_t begin, size_t end, size_t *after)
{
    size_t at = begin;
    while (at < end && css_import_space(css[at])) ++at;
    char quote = 0;
    size_t start = at, finish = at;
    if (at + 4 <= end && d_ncasecmp(css + at, "url(", 4) == 0) {
        at += 4;
        while (at < end && css_import_space(css[at])) ++at;
        if (at < end && (css[at] == '"' || css[at] == '\'')) {
            quote = css[at++];
            start = at;
            while (at < end && css[at] != quote) {
                if (css[at] == '\\' && at + 1 < end) ++at;
                ++at;
            }
            finish = at;
            if (at < end) ++at;
        } else {
            start = at;
            while (at < end && css[at] != ')' && !css_import_space(css[at])) ++at;
            finish = at;
        }
        while (at < end && css_import_space(css[at])) ++at;
        if (at < end && css[at] == ')') ++at;
    } else if (at < end && (css[at] == '"' || css[at] == '\'')) {
        quote = css[at++];
        start = at;
        while (at < end && css[at] != quote) {
            if (css[at] == '\\' && at + 1 < end) ++at;
            ++at;
        }
        finish = at;
        if (at < end) ++at;
    } else {
        return NULL;
    }
    (void)quote;
    if (after) *after = at;
    return d_strndup(css + start, finish - start);
}

static void css_expand_text(Engine *engine, const char *css, size_t length,
                            const char *base_url, int depth, CssImportState *state,
                            DBuffer *out);

static void css_expand_import(Engine *engine, const char *css, size_t begin, size_t end,
                              const char *base_url, int depth, CssImportState *state,
                              DBuffer *out)
{
    size_t after = begin;
    char *href = css_import_parse_href(css, begin, end, &after);
    if (!href || !*href) { free(href); return; }
    char *url = resolve_url(base_url, href);
    free(href);
    if (!url) return;
    if (depth >= DISTILL_CSS_IMPORT_DEPTH || !is_http_url(url) && !d_starts(url, "file://") ||
        css_import_visited(state, url)) {
        free(url);
        return;
    }
    css_import_mark(state, url);
    DBuffer imported;
    long status = 0;
    char *effective = NULL;
    bool ok = fetch_sync(engine, url, &imported, &status, &effective);
    free(effective);
    if (!ok || status < 200 || status >= 300 || !imported.length) {
        dbuf_free(&imported);
        free(url);
        return;
    }
    size_t limit = imported.length > DISTILL_CSS_IMPORT_BYTES
                       ? DISTILL_CSS_IMPORT_BYTES : imported.length;
    if (state->total_bytes + limit > DISTILL_CSS_IMPORT_TOTAL) {
        dbuf_free(&imported);
        free(url);
        return;
    }
    state->total_bytes += limit;
    size_t media_begin = after;
    while (media_begin < end && css_import_space(css[media_begin])) ++media_begin;
    char *media = d_trim(d_strndup(css + media_begin, end - media_begin));
    if (*media) {
        dbuf_puts(out, "@media ");
        dbuf_puts(out, media);
        dbuf_puts(out, "{");
    }
    css_expand_text(engine, imported.data ? imported.data : "", limit, url, depth + 1,
                    state, out);
    if (*media) dbuf_puts(out, "}");
    free(media);
    dbuf_free(&imported);
    free(url);
}

static void css_expand_text(Engine *engine, const char *css, size_t length,
                            const char *base_url, int depth, CssImportState *state,
                            DBuffer *out)
{
    size_t at = 0;
    while (at < length) {
        if (css[at] == '/' && at + 1 < length && css[at + 1] == '*') {
            const char *end = strstr(css + at + 2, "*/");
            size_t finish = end ? (size_t)(end - css) + 2 : length;
            if (finish > length) finish = length;
            dbuf_append(out, css + at, finish - at);
            at = finish;
            continue;
        }
        if (css[at] != '@') {
            size_t next = at + 1;
            while (next < length && css[next] != '@') ++next;
            dbuf_append(out, css + at, next - at);
            at = next;
            continue;
        }
        if (at + 7 <= length && d_ncasecmp(css + at, "@import", 7) == 0 &&
            (at + 7 == length || css_import_space(css[at + 7]) ||
             css[at + 7] == '"' || css[at + 7] == '\'' || css[at + 7] == '/')) {
            size_t scan = at + 7;
            char quote = 0;
            int parens = 0;
            while (scan < length) {
                char c = css[scan];
                if (quote) {
                    if (c == '\\' && scan + 1 < length) { scan += 2; continue; }
                    if (c == quote) quote = 0;
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == '(') {
                    ++parens;
                } else if (c == ')') {
                    if (parens > 0) --parens;
                } else if (c == ';' && parens == 0) {
                    break;
                }
                ++scan;
            }
            if (scan >= length) {
                dbuf_append(out, css + at, length - at);
                break;
            }
            css_expand_import(engine, css, at + 7, scan, base_url, depth, state, out);
            at = scan + 1;
            continue;
        }
        dbuf_append(out, css + at, 1);
        ++at;
    }
}

static bool css_contains_import(const char *css)
{
    for (const char *p = css; p && *p; ++p)
        if (*p == '@' && p[1] && d_ncasecmp(p, "@import", 7) == 0) return true;
    return false;
}

static void load_inline_style_imports(Engine *engine, CssImportState *state)
{
    const char *collect =
        "(function(){return Array.from(document.querySelectorAll('style')).filter(function(s){"
        "return !(s.hasAttribute && s.hasAttribute('data-distill-external'));});})()";
    JSValue styles = JS_Eval(engine->context, collect, strlen(collect),
                             "distill-inline-styles.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(styles)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        return;
    }
    int64_t count = json_array_length_for_context(engine->context, styles);
    const char *base = engine->base_url && *engine->base_url ? engine->base_url : engine->source_url;
    for (int64_t i = 0; i < count; ++i) {
        JSValue node = JS_GetPropertyUint32(engine->context, styles, (uint32_t)i);
        JSValue text_value = JS_GetPropertyStr(engine->context, node, "textContent");
        char *text = js_string(engine->context, text_value);
        JS_FreeValue(engine->context, text_value);
        if (text && css_contains_import(text)) {
            DBuffer expanded;
            dbuf_init(&expanded);
            /* An inline style block is itself the top-level sheet: its first
               import occupies depth zero, matching a linked stylesheet. */
            css_expand_text(engine, text, strlen(text), base, -1, state, &expanded);
            const char *result = expanded.data ? expanded.data : "";
            if (expanded.length != strlen(text) || memcmp(result, text, expanded.length) != 0)
                JS_SetPropertyStr(engine->context, node, "textContent",
                                  js_strn(engine->context, result, expanded.length));
            dbuf_free(&expanded);
        }
        free(text);
        JS_FreeValue(engine->context, node);
    }
    JS_FreeValue(engine->context, styles);
}

static bool load_external_stylesheets(Engine *engine)
{
    const char *source =
        "(function(){var out=[];var links=document.querySelectorAll('link');"
        "for(var i=0;i<links.length;i++){var link=links[i];"
        "var rel=String(link.getAttribute('rel')||'').toLowerCase();"
        "if(!/(^|\\s)stylesheet(\\s|$)/.test(rel))continue;"
        "if(link.hasAttribute('disabled'))continue;"
        "var href=link.getAttribute('href')||'';if(!href)continue;"
        "var media=link.getAttribute('media')||'';"
        "out.push(String(href).replace(/[\\x1e\\x1f]/g,'')+'\\x1f'+String(media).replace(/[\\x1e\\x1f]/g,''));}"
        "return out.join('\\x1e');})()";
    JSValue value = JS_Eval(engine->context, source, strlen(source),
                            "distill-stylesheets.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(value)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        return false;
    }
    char *list = js_string(engine->context, value);
    JS_FreeValue(engine->context, value);
    int loaded = 0;
    CssImportState import_state = {0};
    load_inline_style_imports(engine, &import_state);
    for (char *cursor = list; cursor && *cursor && loaded < 16; ) {
        char *record = strchr(cursor, '\x1e');
        if (record) *record = '\0';
        char *separator = strchr(cursor, '\x1f');
        char *href = separator ? d_strndup(cursor, (size_t)(separator - cursor)) : d_strdup(cursor);
        char *media = separator ? d_strdup(separator + 1) : d_strdup("");
        cursor = record ? record + 1 : NULL;
        const char *base = engine->base_url && *engine->base_url ? engine->base_url : engine->source_url;
        char *url = resolve_url(base, href);
        free(href);
        if (!url || (!is_http_url(url) && !d_starts(url, "file://"))) {
            free(url);
            free(media);
            continue;
        }
        DBuffer css;
        long status = 0;
        char *effective = NULL;
        bool ok = fetch_sync(engine, url, &css, &status, &effective);
        free(effective);
        if (!ok || status < 200 || status >= 300 || !css.length) {
            dbuf_free(&css);
            free(url);
            free(media);
            continue;
        }
        if (css.length > 512 * 1024) css.length = 512 * 1024;
        css_import_mark(&import_state, url);
        DBuffer expanded;
        dbuf_init(&expanded);
        css_expand_text(engine, css.data ? css.data : "", css.length, url, 0,
                        &import_state, &expanded);
        free(url);
        DBuffer wrapped;
        dbuf_init(&wrapped);
        if (media && *media && !d_ieq(media, "all")) {
            dbuf_puts(&wrapped, "@media ");
            dbuf_puts(&wrapped, media);
            dbuf_puts(&wrapped, "{");
            dbuf_append(&wrapped, expanded.data ? expanded.data : "", expanded.length);
            dbuf_puts(&wrapped, "}");
        } else {
            dbuf_append(&wrapped, expanded.data ? expanded.data : "", expanded.length);
        }
        dbuf_free(&expanded);
        dbuf_free(&css);
        free(media);
        JS_SetPropertyStr(engine->context, engine->global, "__distillLoadedCss",
                          js_strn(engine->context, wrapped.data ? wrapped.data : "", wrapped.length));
        dbuf_free(&wrapped);
        const char *inject =
            "(function(){var css=globalThis.__distillLoadedCss||'';if(!css)return;"
            "var style=document.createElement('style');style.setAttribute('data-distill-external','');"
            "style.textContent=css;var head=document.head||document.documentElement||document;"
            "if(head)head.appendChild(style);})()";
        JSValue injected = JS_Eval(engine->context, inject, strlen(inject),
                                   "distill-external-css.js", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(injected))
            JS_FreeValue(engine->context, JS_GetException(engine->context));
        else
            JS_FreeValue(engine->context, injected);
        JS_SetPropertyStr(engine->context, engine->global, "__distillLoadedCss", JS_UNDEFINED);
        ++loaded;
    }
    for (size_t i = 0; i < import_state.count; ++i) free(import_state.visited[i]);
    free(import_state.visited);
    free(list);
    return true;
}

static const char *audio_format_name(const unsigned char *data, size_t length)
{
    if (!data || length < 12) return "";
    if (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WAVE", 4) == 0) return "WAV";
    if (memcmp(data, "fLaC", 4) == 0) return "FLAC";
    if (memcmp(data, "ID3", 3) == 0) return "MP3";
    /* A bare MPEG audio frame: sync bits set, and neither a reserved layer
       nor a reserved bitrate index. */
    if (data[0] == 0xff && (data[1] & 0xe0) == 0xe0 &&
        (data[1] & 0x06) != 0x00 && (data[2] & 0xf0) != 0xf0) return "MP3";
    return "";
}

/* Not every URL is a document. A link to an .mp3 is an ordinary link on an
   ordinary page, and following it handed 600 KB of audio to the HTML parser,
   which produced an empty document and a reader page with no title and
   nothing on it.
 *
 * The bytes decide, as everywhere else here: a served content type is page
 * controlled. What comes back is a small document describing the resource,
 * so the rest of the pipeline treats it as any other page and the reader
 * renders the same audio or video card it would render for an embedded one.
 */
typedef struct { const char *kind; const char *mime; } MediaResource;

static MediaResource media_resource_kind(const unsigned char *data, size_t length)
{
    if (!data || length < 12) return (MediaResource){NULL, NULL};
    const char *audio = audio_format_name(data, length);
    if (*audio) {
        if (d_eq(audio, "WAV")) return (MediaResource){"audio", "audio/wav"};
        if (d_eq(audio, "FLAC")) return (MediaResource){"audio", "audio/flac"};
        return (MediaResource){"audio", "audio/mpeg"};
    }
    /* Ogg carries either, and the codec name is inside the first page; the
       reader offers a download for both, so the distinction can wait. */
    if (memcmp(data, "OggS", 4) == 0) return (MediaResource){"audio", "audio/ogg"};
    if (memcmp(data + 4, "ftyp", 4) == 0) {
        const unsigned char *brand = data + 8;
        if (memcmp(brand, "M4A", 3) == 0) return (MediaResource){"audio", "audio/mp4"};
        return (MediaResource){"video", "video/mp4"};
    }
    if (memcmp(data, "\x1a\x45\xdf\xa3", 4) == 0) return (MediaResource){"video", "video/webm"};
    if (memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) return (MediaResource){"image", "image/png"};
    if (memcmp(data, "\xff\xd8\xff", 3) == 0) return (MediaResource){"image", "image/jpeg"};
    if (memcmp(data, "GIF8", 4) == 0) return (MediaResource){"image", "image/gif"};
    if (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0)
        return (MediaResource){"image", "image/webp"};
    if (memcmp(data, "%PDF-", 5) == 0) return (MediaResource){"document", "application/pdf"};
    return (MediaResource){NULL, NULL};
}

/* The reader's own escaper lives in the render-only half of this file, and
   this document has to be built in every build. */
static void media_escaped(DBuffer *out, const char *text)
{
    for (const char *at = text ? text : ""; *at; ++at) {
        switch (*at) {
            case '&': dbuf_puts(out, "&amp;"); break;
            case '<': dbuf_puts(out, "&lt;"); break;
            case '>': dbuf_puts(out, "&gt;"); break;
            case '"': dbuf_puts(out, "&quot;"); break;
            default: dbuf_printf(out, "%c", *at); break;
        }
    }
}

/* The last path segment, which is the only name a bare file has. */
static char *media_resource_name(const char *url)
{
    const char *tail = url ? strrchr(url, '/') : NULL;
    char *name = d_strdup(tail && tail[1] ? tail + 1 : (url ? url : "file"));
    char *cut = strpbrk(name, "?#");
    if (cut) *cut = '\0';
    if (!*name) { free(name); name = d_strdup("file"); }
    return name;
}

/* A document standing in for the resource. Deliberately built from the same
   markup a page would use, so extraction, shape classification and the reader
   template all take their ordinary paths and there is no second way for a
   media card to be produced. */
static char *media_resource_document(const MediaResource *resource, const char *url,
                                     size_t bytes)
{
    char *name = media_resource_name(url);
    DBuffer out; dbuf_init(&out);
    dbuf_puts(&out, "<!doctype html><html><head><meta charset=\"utf-8\"><title>");
    media_escaped(&out, name);
    dbuf_puts(&out, "</title></head><body><main><h1>");
    media_escaped(&out, name);
    dbuf_puts(&out, "</h1>");
    if (d_eq(resource->kind, "audio") || d_eq(resource->kind, "video")) {
        bool audio = d_eq(resource->kind, "audio");
        dbuf_puts(&out, audio ? "<audio title=\"" : "<video title=\"");
        media_escaped(&out, name);
        dbuf_puts(&out, "\"><source src=\"");
        media_escaped(&out, url ? url : "");
        dbuf_puts(&out, "\" type=\"");
        media_escaped(&out, resource->mime ? resource->mime : "");
        dbuf_puts(&out, "\"></");
        dbuf_puts(&out, audio ? "audio>" : "video>");
    } else if (d_eq(resource->kind, "image")) {
        dbuf_puts(&out, "<img src=\"");
        media_escaped(&out, url ? url : "");
        dbuf_puts(&out, "\" alt=\"");
        media_escaped(&out, name);
        dbuf_puts(&out, "\">");
    } else {
        /* Nothing this reader renders, but still something it can hand over
           rather than pretend to have opened. */
        dbuf_puts(&out, "<p>This is a ");
        media_escaped(&out, resource->mime ? resource->mime : "binary");
        dbuf_printf(&out, " file of %zu bytes. The reader does not display it, "
                          "but it can be saved.</p><p><a href=\"", bytes);
        media_escaped(&out, url ? url : "");
        dbuf_puts(&out, "\">");
        media_escaped(&out, name);
        dbuf_puts(&out, "</a></p>");
    }
    dbuf_puts(&out, "</main></body></html>");
    free(name);
    return dbuf_take(&out);
}

#ifdef DISTILL_READER
static char *persistent_quote(const char *text)
{
    DBuffer out;
    dbuf_init(&out);
    dbuf_puts(&out, "\"");
    for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; ++p) {
        switch (*p) {
        case '"': dbuf_puts(&out, "\\\""); break;
        case '\\': dbuf_puts(&out, "\\\\"); break;
        case '\n': dbuf_puts(&out, "\\n"); break;
        case '\r': dbuf_puts(&out, "\\r"); break;
        case '\t': dbuf_puts(&out, "\\t"); break;
        default:
            if (*p < 0x20) dbuf_printf(&out, "\\u%04x", *p);
            else dbuf_append(&out, (const char *)p, 1);
            break;
        }
    }
    dbuf_puts(&out, "\"");
    return dbuf_take(&out);
}

static void persistent_reply_ok(int generation, const char *actions, long focus,
                                const char *default_action)
{
    char *quoted_action = default_action ? persistent_quote(default_action) : NULL;
    printf("{\"ok\":true,\"generation\":%d,\"focus\":%ld,\"actions\":%s,\"default_action\":%s,"
           "\"rss_peak_kib\":%ld}\n",
           generation, focus, actions ? actions : "[]",
           quoted_action ? quoted_action : "null", d_measure_peak_rss_kib());
    fflush(stdout);
    free(quoted_action);
}

static void persistent_reply_ready(int generation, const char *actions, bool challenge)
{
    printf("{\"ok\":true,\"generation\":%d,\"focus\":-1,\"actions\":%s,"
           "\"default_action\":null,\"challenge\":%s,\"rss_peak_kib\":%ld}\n",
           generation, actions ? actions : "[]", challenge ? "true" : "false",
           d_measure_peak_rss_kib());
    fflush(stdout);
}

static void persistent_emit_navigation(Engine *engine)
{
    if (!engine) return;
    if (engine->auth_challenge_pending) {
        print_auth_challenge(engine->auth_challenge_host, engine->auth_challenge_value);
        free(engine->auth_challenge_host);
        free(engine->auth_challenge_value);
        engine->auth_challenge_host = NULL;
        engine->auth_challenge_value = NULL;
        engine->auth_challenge_pending = false;
    }
    if (engine->navigation_url) {
        printf("navigate %s %s\n",
               engine->navigation_kind && *engine->navigation_kind ? engine->navigation_kind : "assign",
               engine->navigation_url);
        fflush(stdout);
    } else if (engine->navigation_history_steps) {
        printf("history %d\n", engine->navigation_history_steps);
        fflush(stdout);
    }
    free(engine->navigation_url);
    free(engine->navigation_kind);
    engine->navigation_url = NULL;
    engine->navigation_kind = NULL;
    engine->navigation_history_steps = 0;
}

static void persistent_reply_error(const char *message)
{
    char *quoted = persistent_quote(message ? message : "action failed");
    printf("{\"ok\":false,\"error\":%s,\"rss_peak_kib\":%ld}\n",
           quoted, d_measure_peak_rss_kib());
    fflush(stdout);
    free(quoted);
}

static long persistent_focus_id(Engine *engine)
{
    const char *source =
        "(function(){var id=globalThis.__distillFocusId;"
        "if(!id)return -1;"
        "return document.querySelector('[data-distill-node=\"'+id+'\"]')?Number(id):-1;})()";
    JSValue value = JS_Eval(engine->context, source, strlen(source),
                            "distill-session-focus.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(value)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        return -1;
    }
    int32_t focus = -1;
    JS_ToInt32(engine->context, &focus, value);
    JS_FreeValue(engine->context, value);
    return focus;
}

static char *persistent_assign_actions(Engine *engine)
{
    const char *source =
        "(function(){"
        "if(!globalThis.__distillNextNodeId)globalThis.__distillNextNodeId=1;"
        "var nodes=document.querySelectorAll('a[href],button,input,select,textarea,[role=button],[onclick]');"
        "var out=[];"
        "for(var i=0;i<nodes.length;i++){var n=nodes[i];"
        "if(n.hasAttribute('hidden')||n.getAttribute('aria-hidden')==='true')continue;"
        "var id=n.getAttribute('data-distill-node');"
        "if(!id){id=String(globalThis.__distillNextNodeId++);n.setAttribute('data-distill-node',id);}"
        "var tag=(n.tagName||'').toLowerCase();"
        "var text=(n.textContent||n.getAttribute('aria-label')||n.getAttribute('name')||'').trim().replace(/\\s+/g,' ');"
        "if(text.length>120)text=text.slice(0,120);"
        "out.push({id:Number(id),tag:tag,type:n.getAttribute('type')||'',text:text});"
        "}"
        "return JSON.stringify(out);"
        "})()";
    JSValue value = JS_Eval(engine->context, source, strlen(source),
                            "distill-session-actions.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(value)) {
        note_exception(engine, "session actions");
        return d_strdup("[]");
    }
    char *out = js_string(engine->context, value);
    JS_FreeValue(engine->context, value);
    return out;
}

static bool persistent_dispatch(Engine *engine, const char *kind, long id,
                                const char *value, char **error, char **default_action)
{
    *error = NULL;
    *default_action = NULL;
    DBuffer source;
    dbuf_init(&source);
    if (d_eq(kind, "CLICK") || d_eq(kind, "EXPAND")) {
        dbuf_printf(&source,
            "(function(){var n=document.querySelector('[data-distill-node=\"%ld\"]');"
            "if(!n)return 'missing';"
            "if(n.disabled||n.getAttribute('aria-disabled')==='true')return 'disabled';"
            "globalThis.__distillFocusId=%ld;"
            "var ev=new Event('click',{bubbles:true,cancelable:true});"
            "var allowed=n.dispatchEvent(ev);"
            "if(!allowed)return 'prevented';"
            "var tag=(n.tagName||'').toLowerCase();"
            "var type=(n.getAttribute('type')||'').toLowerCase();"
            "var form=n.form||(n.closest?n.closest('form'):null);"
            "if(form&&((tag==='button'&&(type==='submit'||type===''))||"
            "(tag==='input'&&type==='submit')))return 'submit';"
            "return 'ok';})()", id, id);
    } else if (d_eq(kind, "INPUT") || d_eq(kind, "CHANGE")) {
        char *quoted = persistent_quote(value ? value : "");
        dbuf_printf(&source,
            "(function(){var n=document.querySelector('[data-distill-node=\"%ld\"]');"
            "if(!n)return 'missing';"
            "if(n.disabled||n.getAttribute('aria-disabled')==='true')return 'disabled';"
            "globalThis.__distillFocusId=%ld;"
            "n.value=%s;n.setAttribute('value',%s);"
            "if(typeof n.dispatchEvent==='function'){"
            "n.dispatchEvent(new Event('input',{bubbles:true}));"
            "n.dispatchEvent(new Event('change',{bubbles:true}));}"
            "return 'ok';})()", id, id, quoted, quoted);
        free(quoted);
    } else if (d_eq(kind, "SUBMIT")) {
        dbuf_printf(&source,
            "(function(){var n=document.querySelector('[data-distill-node=\"%ld\"]');"
            "if(!n)return 'missing';"
            "if(n.disabled||n.getAttribute('aria-disabled')==='true')return 'disabled';"
            "globalThis.__distillFocusId=%ld;"
            "var tag=(n.tagName||'').toLowerCase();"
            "var form=tag==='form'?n:(n.form||(n.closest?n.closest('form'):null));"
            "if(!form)return 'missing';"
            "var ev=new Event('submit',{bubbles:true,cancelable:true});"
            "return form.dispatchEvent(ev)?'submit':'prevented';})()", id, id);
    } else if (d_eq(kind, "SCROLL")) {
        dbuf_puts(&source,
            "(function(){window.dispatchEvent(new Event('scroll',{bubbles:false}));return 'ok';})()");
    } else {
        *error = d_strdup("unsupported action");
        return false;
    }
    char *script = dbuf_take(&source);
    JSValue result = JS_Eval(engine->context, script, strlen(script),
                             "distill-session-action.js", JS_EVAL_TYPE_GLOBAL);
    free(script);
    if (JS_IsException(result)) {
        note_exception(engine, "session action");
        *error = d_strdup("action failed");
        return false;
    }
    char *out = js_string(engine->context, result);
    JS_FreeValue(engine->context, result);
    bool ok = d_eq(out, "ok") || d_eq(out, "prevented") || d_eq(out, "submit");
    if (ok && d_eq(out, "submit")) *default_action = d_strdup("submit");
    if (!ok) {
        if (d_eq(out, "missing")) *error = d_strdup("stale target");
        else if (d_eq(out, "disabled")) *error = d_strdup("disabled target");
        else *error = d_strdup("action failed");
    }
    free(out);
    return ok;
}

#define DISTILL_IFRAME_MAX 8
#define DISTILL_IFRAME_DEPTH 2
#define DISTILL_IFRAME_BYTES (512u * 1024u)
#define DISTILL_IFRAME_TOTAL_BYTES (1024u * 1024u)

static char *iframe_body_fragment(const char *html, size_t length, size_t *out_length)
{
    char *text = d_strndup(html ? html : "", length);
    char *lower = d_lower(text);
    size_t begin = 0, finish = length;
    const char *body = strstr(lower, "<body");
    if (body) {
        const char *gt = strchr(body, '>');
        if (gt) begin = (size_t)(gt - lower) + 1;
    }
    const char *end = strstr(lower + begin, "</body");
    if (end) finish = (size_t)(end - lower);
    if (finish < begin) finish = begin;
    char *fragment = d_strndup(text + begin, finish - begin);
    *out_length = finish - begin;
    free(lower);
    free(text);
    return fragment;
}

static void iframe_helpers(Engine *engine)
{
    static const char source[] =
        "globalThis.__distillIframeDiscover = function() {"
        "  const out = []; let next = 1;"
        "  const nodes = Array.from(document.querySelectorAll('iframe'));"
        "  for (const node of nodes) {"
        "    if (node.getAttribute && (node.getAttribute('data-distill-iframe-done') ||"
        "        node.getAttribute('data-distill-iframe-id'))) continue;"
        "    const src = node.getAttribute ? (node.getAttribute('src') || '') : '';"
        "    if (!src) { try { node.setAttribute('data-distill-iframe-done', '1'); } catch (e) {} continue; }"
        "    let url;"
        "    try { url = __resolveURL(src, location.href); } catch (e) { continue; }"
        "    const id = 'd' + (next++);"
        "    try { node.setAttribute('data-distill-iframe-id', id); } catch (e) {}"
        "    out.push({id: id, url: String(url),"
        "      sandbox: !!(node.hasAttribute && node.hasAttribute('sandbox')),"
        "      title: String((node.getAttribute && node.getAttribute('title')) || '')});"
        "  }"
        "  return out;"
        "};"
        "globalThis.__distillIframeInject = function(id, html) {"
        "  const node = document.querySelector('iframe[data-distill-iframe-id=\"' + id + '\"]');"
        "  if (!node) return false;"
        "  try {"
        "    const box = document.createElement('div');"
        "    box.className = 'distill-iframe-content';"
        "    box.setAttribute('data-distill-iframe-src', '');"
        "    box.innerHTML = html;"
        "    if (node.parentNode) node.parentNode.insertBefore(box, node.nextSibling);"
        "    else if (document.body) document.body.appendChild(box);"
        "    node.setAttribute('data-distill-iframe-done', '1');"
        "    return true;"
        "  } catch (e) { return false; }"
        "};"
        "globalThis.__distillIframeExternal = function(id, url, title) {"
        "  const node = document.querySelector('iframe[data-distill-iframe-id=\"' + id + '\"]');"
        "  if (!node) return false;"
        "  try {"
        "    const box = document.createElement('div');"
        "    box.className = 'distill-iframe-external';"
        "    box.setAttribute('data-distill-iframe-external', String(url));"
        "    const link = document.createElement('a');"
        "    link.setAttribute('href', String(url));"
        "    link.textContent = 'External frame: ' + (title ? String(title) + ' - ' : '') + String(url);"
        "    box.appendChild(link);"
        "    if (node.parentNode) node.parentNode.insertBefore(box, node.nextSibling);"
        "    else if (document.body) document.body.appendChild(box);"
        "    node.setAttribute('data-distill-iframe-done', '1');"
        "    return true;"
        "  } catch (e) { return false; }"
        "};"
        "globalThis.__distillIframeDone = function(id) {"
        "  const node = document.querySelector('iframe[data-distill-iframe-id=\"' + id + '\"]');"
        "  if (node) { try { node.setAttribute('data-distill-iframe-done', '1'); } catch (e) {} }"
        "};";
    JSValue result = JS_Eval(engine->context, source, sizeof(source) - 1,
                             "distill-iframes.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) note_exception(engine, "distill-iframes.js");
    JS_FreeValue(engine->context, result);
}

static void iframe_call(Engine *engine, const char *name, const char *id, const char *html)
{
    JSValue fn = JS_GetPropertyStr(engine->context, engine->global, name);
    if (!JS_IsFunction(engine->context, fn)) { JS_FreeValue(engine->context, fn); return; }
    JSValue args[2] = {js_str(engine->context, id),
                       html ? js_strn(engine->context, html, strlen(html)) : JS_UNDEFINED};
    int argc = html ? 2 : 1;
    JSValue result = JS_Call(engine->context, fn, JS_UNDEFINED, argc, args);
    if (JS_IsException(result)) note_exception(engine, name);
    JS_FreeValue(engine->context, result);
    for (int i = 0; i < argc; ++i) JS_FreeValue(engine->context, args[i]);
    JS_FreeValue(engine->context, fn);
}

static void iframe_call_external(Engine *engine, const char *id, const char *url,
                                 const char *title)
{
    JSValue fn = JS_GetPropertyStr(engine->context, engine->global, "__distillIframeExternal");
    if (!JS_IsFunction(engine->context, fn)) { JS_FreeValue(engine->context, fn); return; }
    JSValue args[3] = {js_str(engine->context, id), js_str(engine->context, url),
                       js_str(engine->context, title ? title : "")};
    JSValue result = JS_Call(engine->context, fn, JS_UNDEFINED, 3, args);
    if (JS_IsException(result)) note_exception(engine, "__distillIframeExternal");
    JS_FreeValue(engine->context, result);
    for (int i = 0; i < 3; ++i) JS_FreeValue(engine->context, args[i]);
    JS_FreeValue(engine->context, fn);
}

static void merge_same_origin_iframes(Engine *engine)
{
    if (!engine || !engine->context || !engine->source_url) return;
    iframe_helpers(engine);
    size_t total = 0;
    int fetched = 0;
    for (int depth = 0; depth < DISTILL_IFRAME_DEPTH && fetched < DISTILL_IFRAME_MAX; ++depth) {
        JSValue found = JS_Eval(engine->context,
                                "globalThis.__distillIframeDiscover ? __distillIframeDiscover() : []",
                                strlen("globalThis.__distillIframeDiscover ? __distillIframeDiscover() : []"),
                                "distill-iframes-discover.js", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(found)) {
            note_exception(engine, "iframe discovery");
            JS_FreeValue(engine->context, found);
            break;
        }
        int64_t count = 0;
        JS_GetLength(engine->context, found, &count);
        bool any = false;
        for (int64_t i = 0; i < count && fetched < DISTILL_IFRAME_MAX; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, found, (uint32_t)i);
            JSValue id_value = JS_GetPropertyStr(engine->context, item, "id");
            JSValue url_value = JS_GetPropertyStr(engine->context, item, "url");
            JSValue title_value = JS_GetPropertyStr(engine->context, item, "title");
            JSValue sandbox_value = JS_GetPropertyStr(engine->context, item, "sandbox");
            char *id = js_string(engine->context, id_value);
            char *url = js_string(engine->context, url_value);
            char *title = js_string(engine->context, title_value);
            bool sandbox = JS_ToBool(engine->context, sandbox_value) > 0;
            JS_FreeValue(engine->context, id_value);
            JS_FreeValue(engine->context, url_value);
            JS_FreeValue(engine->context, title_value);
            JS_FreeValue(engine->context, sandbox_value);
            JS_FreeValue(engine->context, item);
            if (!*id || !*url) {
                if (*id) iframe_call(engine, "__distillIframeDone", id, NULL);
                free(id); free(url); free(title);
                continue;
            }
            bool same_origin = same_origin_url(url, engine->source_url);
            if (sandbox || !same_origin) {
                if (is_http_url(url)) iframe_call_external(engine, id, url, title);
                else iframe_call(engine, "__distillIframeDone", id, NULL);
                free(id); free(url); free(title);
                continue;
            }
            DBuffer body;
            dbuf_init(&body);
            long status = 0;
            char *effective = NULL;
            bool ok = fetch_sync_request(engine, url, &body, &status, &effective,
                                         NULL, NULL, NULL, NULL, NULL, NULL, 0, 0);
            bool same = !effective || !*effective || same_origin_url(effective, engine->source_url);
            char *external_url = !same && effective && *effective ? d_strdup(effective) : NULL;
            free(effective);
            if (!same) {
                if (external_url && is_http_url(external_url))
                    iframe_call_external(engine, id, external_url, title);
                else
                    iframe_call(engine, "__distillIframeDone", id, NULL);
                free(external_url);
                dbuf_free(&body);
                free(id); free(url); free(title);
                continue;
            }
            if (ok && status >= 200 && status < 400 &&
                body.length <= DISTILL_IFRAME_BYTES &&
                total + body.length <= DISTILL_IFRAME_TOTAL_BYTES) {
                size_t fragment_length = 0;
                char *fragment = iframe_body_fragment(body.data ? body.data : "", body.length,
                                                      &fragment_length);
                JSValue fn = JS_GetPropertyStr(engine->context, engine->global,
                                               "__distillIframeInject");
                bool injected = false;
                if (JS_IsFunction(engine->context, fn)) {
                    JSValue args[2] = {js_str(engine->context, id),
                                       js_strn(engine->context, fragment, fragment_length)};
                    JSValue result = JS_Call(engine->context, fn, JS_UNDEFINED, 2, args);
                    if (JS_IsException(result)) note_exception(engine, "iframe inject");
                    else injected = JS_ToBool(engine->context, result) > 0;
                    JS_FreeValue(engine->context, result);
                    JS_FreeValue(engine->context, args[0]);
                    JS_FreeValue(engine->context, args[1]);
                }
                JS_FreeValue(engine->context, fn);
                if (injected) {
                    total += body.length;
                    ++fetched;
                    any = true;
                } else {
                    iframe_call(engine, "__distillIframeDone", id, NULL);
                }
                free(fragment);
            } else {
                iframe_call(engine, "__distillIframeDone", id, NULL);
            }
            dbuf_free(&body);
            free(id);
            free(url);
            free(title);
        }
        JS_FreeValue(engine->context, found);
        if (!any) break;
    }
}

static void persistent_settle(Engine *engine)
{
    engine->started = clock_ms();
    engine->cap_hit = false;
    JS_SetInterruptHandler(engine->runtime, interrupt_handler, engine);
    engine->in_script_phase = true;
    settle(engine);
    JS_SetInterruptHandler(engine->runtime, NULL, NULL);
    merge_same_origin_iframes(engine);
    engine->in_script_phase = false;
    execute_jobs(engine);
}

static char *persistent_extract(Engine *engine, const char *initial_html)
{
    char *serialized = serialize_document(engine);
    char *settled_json = run_extraction(engine, serialized, !engine->external_search);
    char *initial_json = NULL;
    ExtractionCandidate candidate = score_extraction(engine, settled_json);
    if (!engine->external_search && (!candidate.useful || candidate.error_like))
        initial_json = run_extraction(engine, initial_html, true);
    char *selected = select_extraction(engine, initial_json, settled_json, false);
    free(settled_json);
    free(initial_json);
    free(serialized);
    return selected;
}

static bool persistent_write_templates(Engine *engine, const char *json,
                                       const char *template_path,
                                       const char *browse_template_path,
                                       const char *browse_thumbnail_template_path,
                                       const char *theme, bool native_forms,
                                       int zoom, int reading_width, bool browse,
                                       const char *thumbnail_size)
{
    char *template = reader_template(engine, json, theme, native_forms, zoom, reading_width,
                                     browse, NULL, 0);
    bool ok = template && *template && write_file_bytes(template_path, template, strlen(template));
    free(template);
    if (ok && (browse_template_path || browse_thumbnail_template_path))
        ok = write_browse_templates(engine, json, theme, native_forms, zoom, reading_width,
                                    browse_template_path, browse_thumbnail_template_path,
                                    thumbnail_size);
    return ok;
}

static bool persistent_refresh(Engine *engine, const char *initial_html,
                               const char *template_path, const char *browse_template_path,
                               const char *browse_thumbnail_template_path,
                               const char *theme, bool native_forms, int zoom,
                               int reading_width, bool browse, const char *thumbnail_size,
                               int generation, const char *default_action)
{
    char *json = persistent_extract(engine, initial_html);
    bool ok = json && *json && persistent_write_templates(engine, json, template_path,
                                                          browse_template_path,
                                                          browse_thumbnail_template_path,
                                                          theme, native_forms, zoom,
                                                          reading_width, browse,
                                                          thumbnail_size);
    free(json);
    if (!ok) {
        persistent_reply_error("unable to refresh page");
        return false;
    }
    char *actions = persistent_assign_actions(engine);
    persistent_reply_ok(generation, actions, persistent_focus_id(engine), default_action);
    free(actions);
    persistent_emit_navigation(engine);
    return true;
}

static bool persistent_resize(Engine *engine, int width, int height)
{
    char source[160];
    snprintf(source, sizeof(source),
             "(function(){if(typeof __distillSetViewport==='function')__distillSetViewport(%d,%d);return 'ok';})()",
             width, height);
    JSValue result = JS_Eval(engine->context, source, strlen(source),
                             "distill-session-resize.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) {
        note_exception(engine, "session resize");
        return false;
    }
    JS_FreeValue(engine->context, result);
    return true;
}

static void persistent_session(Engine *engine, const char *initial_html,
                               const char *template_path, const char *browse_template_path,
                               const char *browse_thumbnail_template_path,
                               const char *theme, bool native_forms, int zoom,
                               int reading_width, bool browse,
                               const char *thumbnail_size, bool challenge)
{
    int generation = 0;
    char *actions = persistent_assign_actions(engine);
    persistent_reply_ready(generation, actions, challenge);
    free(actions);
    persistent_emit_navigation(engine);
    char line[4096];
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *save = NULL;
        char *command = strtok_r(line, " \t", &save);
        if (!command) continue;
        if (d_eq(command, "CLOSE")) {
            printf("{\"ok\":true,\"event\":\"closed\",\"rss_peak_kib\":%ld}\n",
                   d_measure_peak_rss_kib());
            fflush(stdout);
            break;
        }
        if (d_eq(command, "SNAPSHOT")) {
            persistent_refresh(engine, initial_html, template_path, browse_template_path,
                               browse_thumbnail_template_path, theme, native_forms, zoom,
                               reading_width, browse, thumbnail_size, generation, NULL);
            continue;
        }
        if (d_eq(command, "RESIZE")) {
            char *generation_text = strtok_r(NULL, " \t", &save);
            char *width_text = strtok_r(NULL, " \t", &save);
            char *height_text = strtok_r(NULL, " \t", &save);
            if (!generation_text || !width_text || !height_text) {
                persistent_reply_error("missing size");
                continue;
            }
            long expected_generation = strtol(generation_text, NULL, 10);
            long width = strtol(width_text, NULL, 10);
            long height = strtol(height_text, NULL, 10);
            if (expected_generation != generation) {
                persistent_reply_error("stale generation");
                continue;
            }
            if (width <= 0 || height <= 0 || width > 100000 || height > 100000) {
                persistent_reply_error("invalid size");
                continue;
            }
            if (!persistent_resize(engine, (int)width, (int)height)) {
                persistent_reply_error("resize failed");
                continue;
            }
            persistent_settle(engine);
            ++generation;
            persistent_refresh(engine, initial_html, template_path, browse_template_path,
                               browse_thumbnail_template_path, theme, native_forms, zoom,
                               reading_width, browse, thumbnail_size, generation, NULL);
            continue;
        }
        if (d_eq(command, "SCROLL")) {
            char *error = NULL, *default_action = NULL;
            if (!persistent_dispatch(engine, command, 0, "", &error, &default_action)) {
                persistent_reply_error(error ? error : "action failed");
                free(error);
                continue;
            }
            persistent_settle(engine);
            ++generation;
            persistent_refresh(engine, initial_html, template_path, browse_template_path,
                               browse_thumbnail_template_path, theme, native_forms, zoom,
                               reading_width, browse, thumbnail_size, generation, default_action);
            free(default_action);
            continue;
        }
        if (!d_eq(command, "CLICK") && !d_eq(command, "INPUT") &&
            !d_eq(command, "CHANGE") && !d_eq(command, "EXPAND") && !d_eq(command, "SUBMIT")) {
            persistent_reply_error("unsupported command");
            continue;
        }
        char *generation_text = strtok_r(NULL, " \t", &save);
        char *id_text = strtok_r(NULL, " \t", &save);
        if (!generation_text || !id_text) {
            persistent_reply_error("missing target");
            continue;
        }
        long expected_generation = strtol(generation_text, NULL, 10);
        long target = strtol(id_text, NULL, 10);
        if (expected_generation != generation) {
            persistent_reply_error("stale generation");
            continue;
        }
        const char *value = save ? save : "";
        while (*value == ' ' || *value == '\t') ++value;
        char *error = NULL, *default_action = NULL;
        if (!persistent_dispatch(engine, command, target, value, &error, &default_action)) {
            persistent_reply_error(error ? error : "action failed");
            free(error);
            continue;
        }
        persistent_settle(engine);
        ++generation;
        persistent_refresh(engine, initial_html, template_path, browse_template_path,
                           browse_thumbnail_template_path, theme, native_forms, zoom,
                           reading_width, browse, thumbnail_size, generation, default_action);
        free(default_action);
    }
}
#endif

static int run_page(const DEngineRequest *request)
{
    const char *input = request->url;
    uint64_t cap_ms = request->cap_ms, memory_mb = request->memory_mb;
    uint64_t max_scripts = request->max_scripts, max_fetches = request->max_fetches;
    bool dump_dom = request->dump_dom, extract = request->extract;
    const char *render_path = request->render_path, *viewer_path = request->viewer_path;
    int media_index = request->media_index;
    const char *save_media_path = request->save_media_path;
    const char *fetch_media_path = request->fetch_media_path;
    const char *fetch_kind = request->fetch_kind ? request->fetch_kind : "image";
    int render_width = request->render_width, render_height = request->render_height;
    const char *font_dir = request->font_dir, *template_path = request->template_path;
    const char *browse_template_path = request->browse_template_path;
    const char *browse_thumbnail_template_path = request->browse_thumbnail_template_path;
    const char *thumbnail_size = request->thumbnail_size ? request->thumbnail_size : "medium";
    bool browse = request->browse;
    const char *markdown_path = request->markdown_path, *cells_path = request->cells_path;
    int cell_columns = request->cell_columns, cell_rows = request->cell_rows;
    const char *theme = request->theme ? request->theme : "warm";
    bool native_forms = request->native_forms;
    int zoom = request->zoom;
    int reading_width = request->reading_width > 0 ? request->reading_width
                                                   : D_ENGINE_READING_WIDTH_DEFAULT;
    const char *request_method = request->request_method;
    const char *request_data = request->request_data, *session_file = request->session_file;
    const char *request_content_type = request->request_content_type;
    bool progress = request->progress, https_optional = request->https_optional;
    Engine engine = {0};
#ifdef DISTILL_RENDER
    char *owned_font_dir = NULL;
    /* The bundled faces, unless the caller named a collection. */
    const char *font_env = getenv("DISTILL_FONT_DIR");
    if ((render_path || viewer_path) && !font_dir && !(font_env && *font_env)) {
        owned_font_dir = d_data_path("fonts", NULL);
        if (owned_font_dir) font_dir = owned_font_dir;
    }
#endif
    engine.cap_ms = cap_ms;
    engine.storage_file = request->storage_file;
    engine.auth_user = request->auth_user;
    engine.auth_password = request->auth_password;
    engine.window_open_policy = request->window_open_policy;
    engine.request_data_length = request->request_data_length;
    engine.progress = progress;
    engine.memory_limit = memory_mb * 1024u * 1024u;
    engine.max_scripts = max_scripts;
    engine.max_fetches = max_fetches;
    engine.source_url = absolute_input(input);
    engine.base_url = d_strdup(engine.source_url);
    if (engine.auth_user && *engine.auth_user && engine.auth_password) {
        char *origin = url_origin(engine.source_url);
        auth_credentials_add(&engine, origin, engine.auth_user, engine.auth_password);
        free(origin);
    }
    engine.started = clock_ms();
    if (!init_network(&engine, session_file)) {
        note("unable to initialize network state\n");
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        free(engine.source_url); free(engine.base_url);
        return 2;
    }

    DBuffer html;
    long status = 0;
    char *effective_url = NULL;
    CURLcode transport = CURLE_OK;
    report_progress(&engine, PROGRESS_FETCH_START, "fetch");
    bool loaded = fetch_sync_request(&engine, engine.source_url, &html, &status,
                                     &effective_url, request_method, request_data,
                                     request_content_type, &transport,
                                     request->search_auth_header,
                                     request->search_credential, 0, 0);
    /* The shell guesses https:// for a bare hostname typed in the address bar,
       the way a browser does, and says so by passing --https-optional. A host
       with no TLS service at all never opens the connection, so there is no
       response to read and no redirect to follow: the only thing wrong is the
       scheme nobody chose deliberately. Try the other one, once.

       Only when the connection never opened. A certificate this run distrusts
       means a server that does have TLS, and stepping down to plaintext there
       would be taking an attacker's advice. */
    /* TLS that refused while the clock is not to be trusted is the clock's
       fault, and the user can fix it: say so, with its own status, rather
       than report a network failure -- and rather than step a guessed
       https:// down to plaintext to get round it. */
    if (!loaded && d_starts(engine.source_url, "https://") && transport_tls_refused(transport) &&
        !d_clock_wall_trusted()) {
        note("the system clock is not trusted, so secure connections are refused; "
             "set the date and time, then try %s again", engine.source_url);
        dbuf_free(&html);
        engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        free(effective_url);
        return D_ENGINE_UNTRUSTED_TIME;
    }
    if (!loaded && https_optional && transport_never_opened(transport) &&
        d_starts(engine.source_url, "https://")) {
        char *plain = d_cat2("http://", engine.source_url + strlen("https://"));
        dbuf_free(&html);
        free(effective_url);
        effective_url = NULL;
        free(engine.source_url);
        engine.source_url = plain;
        free(engine.base_url);
        engine.base_url = d_strdup(engine.source_url);
        loaded = fetch_sync_request(&engine, engine.source_url, &html, &status,
                                    &effective_url, request_method, request_data,
                                    request_content_type, NULL,
                                    request->search_auth_header, request->search_credential,
                                    0, 0);
    }
    if (!loaded) {
        note("unable to load %s (status %ld)\n", engine.source_url, status);
        dbuf_free(&html);
        engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        free(effective_url);
        return 2;
    }
    if (status == 401 && engine.www_authenticate && *engine.www_authenticate) {
        char *host = url_cookie_domain(engine.source_url);
        print_auth_challenge(host, engine.www_authenticate);
        free(host);
        dbuf_free(&html);
        free(effective_url);
        engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        return D_ENGINE_AUTH_REQUIRED;
    }
    if (request->search_json) {
        DBuffer normalized;
        dbuf_init(&normalized);
        if (status >= 400) {
            char *provider_detail = NULL;
            char *provider_code = search_json_error_code(html.data ? html.data : "", html.length,
                                                         &provider_detail);
            if (status == 401 || status == 403)
                note("search provider rejected its credentials (HTTP %ld); check the configured key\n", status);
            else if (status == 429)
                note("search provider rate limit or quota reached (HTTP 429)\n");
            else if (status >= 500)
                note("search provider is unavailable (HTTP %ld); try again later\n", status);
            else if (provider_code)
                note("search provider returned HTTP %ld (%s)%s%s\n", status, provider_code,
                     provider_detail ? ": " : "; check the provider configuration",
                     provider_detail ? provider_detail : "");
            else note("search provider returned HTTP %ld; check its endpoint configuration\n", status);
            if (status == 422 && d_eq(provider_code, "VALIDATION"))
                note("search request auth settings: header=%s, credential=%s\n",
                     request->search_auth_header && *request->search_auth_header ? "present" : "missing",
                     request->search_credential && *request->search_credential ? "present" : "missing");
            free(provider_code);
            free(provider_detail);
            dbuf_free(&html); dbuf_free(&normalized); free(effective_url);
            engine_cleanup(&engine);
#ifdef DISTILL_RENDER
            free(owned_font_dir);
#endif
            return 2;
        }
        if (!search_json_to_html(html.data ? html.data : "", html.length, request, &normalized)) {
            note("search provider returned invalid JSON or did not match its configured results fields\n");
            dbuf_free(&html); dbuf_free(&normalized); free(effective_url);
            engine_cleanup(&engine);
#ifdef DISTILL_RENDER
            free(owned_font_dir);
#endif
            return 2;
        }
        dbuf_free(&html);
        html = normalized;
    }
    /* Keep the served representation alive for the whole run. Page scripts
       are allowed to replace the body or leave an error shell behind, and a
       settled DOM is not a reversible snapshot of what the server sent. */
    char *initial_html = d_strndup(html.data, html.length);
    if (effective_url && *effective_url) { free(engine.source_url); engine.source_url = effective_url; }
    else free(effective_url);
    free(engine.base_url); engine.base_url = d_strdup(engine.source_url);
    report_location(&engine);
#ifdef DISTILL_READER
    /* One request and nothing else: no runtime, no scripts, no extraction.
       The shell has no network of its own -- only the engine links libcurl --
       so this is how an image a reader activated reaches the viewer, and
       re-running a whole page to fetch one file it already named would cost
       seconds for no new information.

       The bytes decide whether this is an image. A served content type is
       page controlled, and a file that says image/png while holding something
       else must not reach a decoder as if it were a PNG. */
    if (fetch_media_path) {
        /* What the bytes are allowed to be depends on what the caller will do
           with them. The viewer decodes an image, so it keeps the strict check
           that has always been here. The audio core decodes a sound file, so
           it gets the same treatment against audio magic. A download decodes
           nothing at all -- it is a copy of the source file, unmodified -- so
           it takes whatever the server sent. */
        const char *format = d_eq(fetch_kind, "audio")
                             ? audio_format_name((const unsigned char *)html.data, html.length)
                             : d_eq(fetch_kind, "any")
                             ? "file"
                             : d_image_format_name((const unsigned char *)html.data, html.length);
        /* An error page is not the file that was asked for, whatever its
           bytes happen to be: a download of a 404 must fail, not save the
           server's apology under the name of a song. */
        if (status >= 400) {
            note("the server answered %ld for %s\n", status, engine.source_url);
            dbuf_free(&html);
            free(initial_html);
            engine_cleanup(&engine);
#ifdef DISTILL_RENDER
            free(owned_font_dir);
#endif
            return 2;
        }
        bool ok = *format && write_file_bytes(fetch_media_path, html.data, html.length);
        if (!ok && !*format)
            note("not %s: %s\n",
                    d_eq(fetch_kind, "audio") ? "audio this reader can decode" : "an image",
                    engine.source_url);
        else if (!ok)
            note("unable to write %s\n", fetch_media_path);
        else
            note("fetched %s, %zu bytes\n", format, html.length);
        dbuf_free(&html);
        free(initial_html);
        engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        return ok ? 0 : 2;
    }
#endif
    /* A resource that is not a document must not be parsed as one. Stand a
       small document in for it before anything else looks at the bytes, so
       extraction, shape classification and the reader template all run their
       ordinary course and produce the same card an embedded reference gets. */
    MediaResource resource = media_resource_kind((const unsigned char *)html.data, html.length);
    if (resource.kind) {
        note("%s resource (%s), %zu bytes: presenting it rather than parsing it\n",
                resource.kind, resource.mime, html.length);
        char *document = media_resource_document(&resource, engine.source_url, html.length);
        dbuf_free(&html);
        dbuf_init(&html);
        dbuf_puts(&html, document);
        free(initial_html);
        initial_html = d_strdup(document);
        free(document);
    }
    engine.challenge = google_search_challenge(engine.source_url, input, html.data, html.length);
    if (engine.challenge) {
        engine.external_search = d_strdup(google_page_url(input, "/search") ? input : engine.source_url);
    } else {
        engine.external_search = duckduckgo_challenge_url(engine.source_url, html.data, html.length);
        engine.challenge = engine.external_search ? "duckduckgo" :
            challenge_kind(html.data, html.length, DISTILL_CHALLENGE_SERVED_BYTES);
    }
    if (engine.challenge) {
        note("challenge page detected (%s) for %s; skipping script execution\n",
                engine.challenge, engine.source_url);
    }

    run_stats.fetch_ms = clock_ms() - engine.started;
    if (d_measure_enabled()) run_stats.rss_fetch_kib = d_measure_peak_rss_kib();
    uint64_t phase_started = clock_ms();
    engine.runtime = JS_NewRuntime2(&js_heap_functions, &run_stats.js_heap);
    if (!engine.runtime) {
        dbuf_free(&html); free(initial_html); engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        return 2;
    }
    JS_SetRuntimeOpaque(engine.runtime, &engine);
    JS_SetMemoryLimit(engine.runtime, engine.memory_limit);
    /* A caller that knows the stack this runs on -- an in-process host that
       made the thread -- says so; otherwise it is the process's own. */
    JS_SetMaxStackSize(engine.runtime,
                       request->js_stack_bytes ? request->js_stack_bytes : js_stack_limit());
    JS_SetInterruptHandler(engine.runtime, interrupt_handler, &engine);
    engine.context = JS_NewContext(engine.runtime);
    if (!engine.context) {
        dbuf_free(&html); free(initial_html); engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        return 2;
    }
    JS_SetContextOpaque(engine.context, &engine);
    JS_SetModuleLoaderFunc(engine.runtime, module_normalize, module_loader, &engine);
    engine.global = JS_GetGlobalObject(engine.context);
    if (!engine.multi || !load_linkedom(&engine, &html) || !install_host(&engine)) {
        dbuf_free(&html); free(initial_html); engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        return 2;
    }
    dbuf_free(&html);
    run_stats.runtime_ms = clock_ms() - phase_started;
    if (d_measure_enabled()) run_stats.rss_runtime_kib = d_measure_peak_rss_kib();
    phase_started = clock_ms();
    set_document_base(&engine);
    if (!engine.challenge) {
        engine.in_script_phase = true;
        load_external_stylesheets(&engine);
        engine.in_script_phase = false;
    }
    bool needs_extraction = viewer_path || render_path || template_path || markdown_path ||
                            cells_path || extract;
    char *initial_json = NULL;
    report_progress(&engine, PROGRESS_FETCH_END, "scripts");
    bool scripts_failed = false;
    engine.in_script_phase = true;
    if (!engine.challenge) {
        if (!discover_scripts(&engine)) {
            /* Script discovery can be interrupted by a page whose DOM or
               inline data is too costly for the compatibility layer to walk.
               The fetched response and its extraction are still valid; keep
               them and continue with the untouched document instead of
               turning a script failure into a transport failure. */
            note("script discovery failed; continuing with initial document\n");
            scripts_failed = true;
        } else {
            settle(&engine);
        }
    }
    /* The settle cap stops page activity; it must not interrupt our own
       final DOM snapshot or extraction pass. */
    JS_SetInterruptHandler(engine.runtime, NULL, NULL);
#ifdef DISTILL_READER
    if (!engine.challenge) merge_same_origin_iframes(&engine);
#endif
    engine.in_script_phase = false;
    run_stats.scripts_ms = clock_ms() - phase_started;
    if (d_measure_enabled()) run_stats.rss_scripts_kib = d_measure_peak_rss_kib();
    run_stats.scripts_run = engine.scripts_run;
    run_stats.cap_hit = engine.cap_hit;
    if (engine.auth_challenge_pending) {
        print_auth_challenge(engine.auth_challenge_host, engine.auth_challenge_value);
        free(initial_html);
        engine_cleanup(&engine);
#ifdef DISTILL_RENDER
        free(owned_font_dir);
#endif
        return D_ENGINE_AUTH_REQUIRED;
    }
    phase_started = clock_ms();
    report_progress(&engine, PROGRESS_SCRIPTS_END, "extract");
#ifdef DISTILL_READER
    if (!engine.challenge &&
        (template_path || request->persistent || extract || render_path ||
         markdown_path || cells_path)) {
        char *actions = persistent_assign_actions(&engine);
        free(actions);
    }
    if (!engine.challenge && request->action_node > 0 &&
        request->action_kind && *request->action_kind) {
        char *error = NULL, *default_action = NULL;
        if (!persistent_dispatch(&engine, request->action_kind, request->action_node, "",
                                 &error, &default_action))
            note("action rejected: %s\n", error ? error : "action failed");
        free(error);
        free(default_action);
        persistent_settle(&engine);
    }
#endif
    char *serialized = serialize_document(&engine);
    /* Some challenges write their message from script, so the served HTML
       carries no marker and only the settled DOM does. Detecting it here is
       too late to save the settle budget, but the run is still classified
       correctly rather than reported as an empty extraction. */
    if (!engine.challenge) {
        engine.challenge = challenge_kind(serialized, strlen(serialized),
                                          DISTILL_CHALLENGE_SETTLED_BYTES);
        if (engine.challenge) {
            note("challenge page detected (%s) for %s after script execution\n",
                    engine.challenge, engine.source_url);
        }
    }
    int result = 0;
    char *selected_json = NULL;
    if (needs_extraction) {
        char *settled_json = NULL;
        if (scripts_failed || engine.cap_hit) {
            initial_json = run_extraction(&engine, initial_html, false);
            ExtractionCandidate initial_candidate = score_extraction(&engine, initial_json);
            if (scripts_failed || initial_candidate.useful)
                settled_json = d_strdup("");
            else
                settled_json = run_extraction(&engine, serialized, true);
        } else {
            settled_json = run_extraction(&engine, serialized, !engine.external_search);
            ExtractionCandidate settled_candidate = score_extraction(&engine, settled_json);
            if (!engine.external_search && (!settled_candidate.useful || settled_candidate.error_like))
                initial_json = run_extraction(&engine, initial_html, true);
        }
        selected_json = select_extraction(&engine, initial_json, settled_json, scripts_failed);
        free(settled_json);
        free(initial_json);
        initial_json = NULL;
    }
    run_stats.extract_ms = clock_ms() - phase_started;
    if (d_measure_enabled()) run_stats.rss_extract_kib = d_measure_peak_rss_kib();
    phase_started = clock_ms();
    report_progress(&engine, PROGRESS_EXTRACT_END, "render");
    if (viewer_path) {
#ifdef DISTILL_RENDER
        char *json = selected_json;
        selected_json = NULL;
        bool saved = !save_media_path || save_media_file(&engine, json, media_index, save_media_path);
        char *template = viewer_template(&engine, json, media_index,
                                         saved ? save_media_path : NULL);
        if (!saved || !*template || !d_page_render_png(template, viewer_path,
                                                               render_width, render_height, font_dir)) {
            note("unable to render media viewer %s\n", viewer_path);
            result = 3;
        } else {
            note("rendered media viewer %s (%dx%d)\n",
                    viewer_path, render_width, render_height);
        }
        free(template);
        free(json);
#else
        (void)render_width; (void)render_height; (void)font_dir;
        note("this build has no pixel renderer\n");
        result = 2;
#endif
    } else if (render_path) {
#ifdef DISTILL_RENDER
        char *json = selected_json;
        selected_json = NULL;
        char *template = reader_template(&engine, json, theme, native_forms, zoom,
                                         reading_width, browse, NULL, 0);
        bool template_ok = !template_path || write_file_bytes(template_path, template, strlen(template));
        if (template_ok && browse_template_path)
            template_ok = write_browse_templates(&engine, json, theme, native_forms, zoom,
                                                 reading_width, browse_template_path, NULL,
                                                 thumbnail_size);
        /* Height 0 means "as tall as the content". Measure here rather than
           inside the renderer so the caller is told what it actually got: the
           desktop shell sizes its scroll area from this. */
        int used_height = render_height;
        if (used_height <= 0 && *template) {
            used_height = d_page_measure_height(template, render_width, font_dir);
            if (used_height < 1) used_height = 1;
            if (used_height > DISTILL_MAX_RENDER_HEIGHT) used_height = DISTILL_MAX_RENDER_HEIGHT;
        }
        if (!template_ok || !*template || !d_page_render_png(template, render_path,
                                                                     render_width, used_height, font_dir)) {
            note("unable to render %s\n", render_path);
            result = 3;
        } else {
            note("rendered %s (%dx%d)\n", render_path, render_width, used_height);
        }
        free(template);
        free(json);
#else
        (void)render_width; (void)render_height; (void)font_dir;
        note("this build has no pixel renderer\n");
        result = 2;
#endif
    } else if (markdown_path) {
#ifdef DISTILL_READER
        /* The export is a conversion of the reader page, not a second
           rendering of the extraction: what it writes is what the reader
           shows, and a change to the template carries into it untold. */
        char *json = selected_json;
        selected_json = NULL;
        char *template = reader_template(&engine, json, theme, native_forms, zoom,
                                         reading_width, browse, NULL, 0);
        char *markdown = *template ? reader_markdown(template, engine.source_url)
                                   : d_strdup("");
        if (!*markdown || !write_file_bytes(markdown_path, markdown, strlen(markdown))) {
            note("unable to write markdown %s\n", markdown_path);
            result = 3;
        }
        free(markdown);
        free(template);
        free(json);
#else
        (void)theme; (void)zoom;
        note("this build has no reader page\n");
        result = 2;
#endif
    } else if (cells_path) {
#ifdef DISTILL_READER
        char *json = selected_json;
        selected_json = NULL;
        char *template = reader_template(&engine, json, theme, native_forms, zoom,
                                         reading_width, browse, NULL, 0);
        if (!*template || !write_cells(template, cell_columns, cell_rows, cells_path)) {
            note("unable to write cells %s\n", cells_path);
            result = 3;
        }
        free(template);
        free(json);
#else
        (void)cell_columns; (void)cell_rows;
        note("this build has no reader page\n");
        result = 2;
#endif
    } else if (template_path) {
#ifdef DISTILL_READER
        char *json = selected_json;
        selected_json = NULL;
        char *template = reader_template(&engine, json, theme, native_forms, zoom,
                                         reading_width, browse, NULL, 0);
        bool template_ok = *template && write_file_bytes(template_path, template, strlen(template));
        if (!template_ok) {
            note("unable to write reader template %s\n", template_path);
            result = 3;
        }
        if (template_ok && (browse_template_path || browse_thumbnail_template_path)) {
            bool browse_ok = write_browse_templates(&engine, json, theme, native_forms, zoom,
                                                    reading_width, browse_template_path,
                                                    browse_thumbnail_template_path,
                                                    thumbnail_size);
            if (!browse_ok) {
                note("unable to write browse template %s\n",
                     browse_template_path ? browse_template_path : browse_thumbnail_template_path);
                result = 3;
            }
        }
        free(template);
        free(json);
#else
        (void)theme; (void)zoom;
        note("this build has no reader page\n");
        result = 2;
#endif
    } else if (extract) {
        char *json = selected_json;
        selected_json = NULL;
        if (engine_callbacks && engine_callbacks->output)
            engine_callbacks->output(engine_callbacks->opaque, json);
        free(json);
    } else if (dump_dom) {
        if (engine_callbacks && engine_callbacks->output)
            engine_callbacks->output(engine_callbacks->opaque, serialized);
    }
    run_stats.output_ms = clock_ms() - phase_started;
    /* The output above is still produced so the challenge shell can be
       inspected; the status distinguishes it from a content run. */
    if (result == 0 && engine.challenge) result = 4;
    report_progress(&engine, 100, "done");
    note("%s scripts=%llu cap_hit=%s\n", viewer_path ? "phase2-viewer" : (render_path ? "phase2" : (extract ? "phase1" : "phase0")),
            (unsigned long long)engine.scripts_run, engine.cap_hit ? "true" : "false");
#ifdef DISTILL_READER
    if (request->persistent && (result == 0 || result == 4)) {
        free(selected_json); selected_json = NULL;
        free(initial_json); initial_json = NULL;
        free(serialized); serialized = NULL;
        persistent_session(&engine, initial_html, template_path, browse_template_path,
                           browse_thumbnail_template_path, theme, native_forms, zoom,
                           reading_width, browse, thumbnail_size, engine.challenge != NULL);
    }
#endif
    free(selected_json);
    free(initial_json);
    free(initial_html);
    free(serialized);
    engine_cleanup(&engine);
#ifdef DISTILL_RENDER
    free(owned_font_dir);
#endif
    return result;
}

static void json_string_append(DBuffer *out, const char *text)
{
    dbuf_puts(out, "\"");
    for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; ++p) {
        if (*p == '"' || *p == '\\') dbuf_printf(out, "\\%c", *p);
        else if (*p < 0x20) dbuf_printf(out, "\\u%04x", *p);
        else dbuf_append(out, (const char *)p, 1);
    }
    dbuf_puts(out, "\"");
}

/* One line for M0's table. js_heap_final is read after the runtime is freed,
   so anything but 0 is memory QuickJS still held at teardown. */
static void write_run_stats(const char *url, int status)
{
    if (!d_measure_enabled()) return;
    DBuffer fields; dbuf_init(&fields);
    dbuf_puts(&fields, "\"url\":");
    json_string_append(&fields, url);
    dbuf_printf(&fields,
                ",\"exit\":%d,\"js_heap_peak\":%zu,\"js_heap_final\":%zu,"
                "\"fetches\":%llu,\"fetches_at_once\":%llu,\"scripts_run\":%llu,"
                "\"cap_hit\":%s,\"readability_loads\":%u,"
                "\"ms\":{\"total\":%llu,\"fetch\":%llu,\"runtime\":%llu,"
                "\"linkedom_load\":%llu,\"scripts\":%llu,\"extract\":%llu,"
                "\"readability_load\":%llu,\"output\":%llu},"
                "\"rss_after_kib\":{\"fetch\":%ld,\"runtime\":%ld,\"scripts\":%ld,"
                "\"extract\":%ld}",
                status, run_stats.js_heap.peak, run_stats.js_heap.current,
                (unsigned long long)run_stats.fetches,
                (unsigned long long)run_stats.fetches_at_once,
                (unsigned long long)run_stats.scripts_run,
                run_stats.cap_hit ? "true" : "false", run_stats.readability_loads,
                (unsigned long long)(clock_ms() - run_stats.started),
                (unsigned long long)run_stats.fetch_ms,
                (unsigned long long)run_stats.runtime_ms,
                (unsigned long long)run_stats.linkedom_load_ms,
                (unsigned long long)run_stats.scripts_ms,
                (unsigned long long)run_stats.extract_ms,
                (unsigned long long)run_stats.readability_load_ms,
                (unsigned long long)run_stats.output_ms,
                run_stats.rss_fetch_kib, run_stats.rss_runtime_kib,
                run_stats.rss_scripts_kib, run_stats.rss_extract_kib);
    dbuf_append(&fields, "", 1);
    d_measure_finish("engine", fields.data);
    dbuf_free(&fields);
}


void d_engine_request_init(DEngineRequest *request)
{
    *request = (DEngineRequest){
        .fetch_kind = "image",
        .theme = "warm",
        .zoom = 100,
        .reading_width = D_ENGINE_READING_WIDTH_DEFAULT,
        .render_width = 760,
        .render_height = 1100,
        .cell_columns = 80,
        .cap_ms = 5000,
        .memory_mb = 128,
        .max_scripts = 1000,
        .max_fetches = 8,
    };
}

int d_engine_run(const DEngineRequest *request, const DEngineCallbacks *callbacks)
{
    static bool curl_ready = false;
    if (!curl_ready) {
        /* Once per process, and never torn down: an in-process host runs
           many navigations, and curl_global_init is not safe to repeat
           around them. */
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return D_ENGINE_FAILED;
        curl_ready = true;
    }
    engine_callbacks = callbacks;
    run_stats = (typeof(run_stats)){0};
    run_stats.started = clock_ms();
    int result = request && request->url && *request->url ? run_page(request) : D_ENGINE_FAILED;
    write_run_stats(request ? request->url : "", result);
    engine_callbacks = NULL;
    return result;
}

#ifdef DISTILL_READER
int d_engine_markdown_from(const char *template_path, const char *url,
                           const char *markdown_path, const DEngineCallbacks *callbacks)
{
    engine_callbacks = callbacks;
    int result = D_ENGINE_OK;
    size_t length = 0;
    char *template = d_read_file(template_path, &length);
    if (!template) {
        note("unable to read reader page %s", template_path);
        result = D_ENGINE_FAILED;
    } else {
        char *markdown = reader_markdown(template, url);
        if (!*markdown || !write_file_bytes(markdown_path, markdown, strlen(markdown))) {
            note("unable to write markdown %s", markdown_path);
            result = D_ENGINE_RENDER_FAILED;
        }
        free(markdown);
        free(template);
    }
    engine_callbacks = NULL;
    return result;
}

int d_engine_cells_from(const char *template_path, int columns, int rows,
                        const char *cells_path, const DEngineCallbacks *callbacks)
{
    engine_callbacks = callbacks;
    int result = D_ENGINE_OK;
    size_t length = 0;
    char *template = d_read_file(template_path, &length);
    if (!template) {
        note("unable to read reader page %s", template_path);
        result = D_ENGINE_FAILED;
    } else {
        if (!write_cells(template, columns, rows, cells_path)) {
            note("unable to write cells %s", cells_path);
            result = D_ENGINE_RENDER_FAILED;
        }
        free(template);
    }
    engine_callbacks = NULL;
    return result;
}
#else
int d_engine_markdown_from(const char *template_path, const char *url,
                           const char *markdown_path, const DEngineCallbacks *callbacks)
{
    (void)template_path; (void)url; (void)markdown_path;
    engine_callbacks = callbacks;
    note("this build has no reader page");
    engine_callbacks = NULL;
    return D_ENGINE_FAILED;
}

int d_engine_cells_from(const char *template_path, int columns, int rows,
                        const char *cells_path, const DEngineCallbacks *callbacks)
{
    (void)template_path; (void)columns; (void)rows; (void)cells_path;
    engine_callbacks = callbacks;
    note("this build has no reader page");
    engine_callbacks = NULL;
    return D_ENGINE_FAILED;
}
#endif
