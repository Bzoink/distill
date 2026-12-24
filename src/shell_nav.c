/* Engine runs and live page sessions; see shell_nav.h. */

#include "shell_nav.h"

#include "address.h"
#include "dclock.h"
#include "dfs.h"
#include "engine_request.h"
#include "form_submit.h"
#include "search.h"

#include <stdio.h>
#include <stdlib.h>

static char *write_private_body(const char *data, size_t length)
{
    char *path = d_fs_private_file(NULL, "distill-body");
    if (!path) return NULL;
    if (!d_fs_overwrite(path, data, length)) { d_fs_remove(path); free(path); return NULL; }
    return path;
}

bool d_nav_start(DShellNav *nav, const DNavOptions *options, const char *url,
                 const char *method, const char *body, bool https_guessed, DNavKind kind,
                 char **error)
{
    *error = NULL;
    if (nav->active) d_nav_cancel(nav);
    char *template_path = d_fs_private_file(NULL, "distill-template");
    if (!template_path) { *error = d_strdup("Unable to create a temporary file"); return false; }
    char *browse_template_path = d_fs_private_file(NULL, "distill-browse");
    if (!browse_template_path) {
        d_fs_remove(template_path);
        free(template_path);
        *error = d_strdup("Unable to create a temporary file");
        return false;
    }
    char *browse_thumbnail_template_path = NULL;
    if (options->thumbnail_size && *options->thumbnail_size) {
        browse_thumbnail_template_path = d_fs_private_file(NULL, "distill-browse-thumb");
        if (!browse_thumbnail_template_path) {
            d_fs_remove(template_path); free(template_path);
            d_fs_remove(browse_template_path); free(browse_template_path);
            *error = d_strdup("Unable to create a temporary file");
            return false;
        }
    }
    char *body_path = NULL;
    size_t body_length = options->request_body_length;
    if (body && body_length == 0 && *body) body_length = strlen(body);
    if (body && body_length > 0) {
        body_path = write_private_body(body, body_length);
        if (!body_path) {
            d_fs_remove(template_path);
            free(template_path);
            d_fs_remove(browse_template_path);
            free(browse_template_path);
            if (browse_thumbnail_template_path) {
                d_fs_remove(browse_thumbnail_template_path);
                free(browse_thumbnail_template_path);
            }
            *error = d_strdup("Unable to stage the request body");
            return false;
        }
    }
    char number[16];
    DRequestFile request;
    d_request_file_init(&request);
    char *search_url = NULL;
    const char *fetch_url = url;
    if (d_address_is_search(url)) {
        const char *id_start = url + strlen("distill-search://");
        const char *id_end = strchr(id_start, '/');
        const char *query_start = strstr(url, "?q=");
        if (!id_end || !query_start) {
            *error = d_strdup("Invalid search request");
            d_fs_remove(template_path); free(template_path);
            d_fs_remove(browse_template_path); free(browse_template_path);
            if (browse_thumbnail_template_path) {
                d_fs_remove(browse_thumbnail_template_path); free(browse_thumbnail_template_path);
            }
            if (body_path) { d_fs_remove(body_path); free(body_path); }
            return false;
        }
        char *id = d_strndup(id_start, (size_t)(id_end - id_start));
        DSearchProviders providers = d_search_providers_load();
        const DSearchProvider *provider = d_search_provider_find(&providers, id);
        if (!provider || !provider->configured) {
            char message[512];
            snprintf(message, sizeof(message), "Add credentials to %s, then select this search engine",
                     provider && provider->config_path ? provider->config_path : "its .ini file");
            *error = d_strdup(message);
            free(id); d_search_providers_free(&providers);
            d_fs_remove(template_path); free(template_path);
            d_fs_remove(browse_template_path); free(browse_template_path);
            if (browse_thumbnail_template_path) {
                d_fs_remove(browse_thumbnail_template_path); free(browse_thumbnail_template_path);
            }
            if (body_path) { d_fs_remove(body_path); free(body_path); }
            return false;
        }
        char *encoded = d_strdup(query_start + 3);
        for (char *at = encoded; *at; ++at) if (*at == '+') *at = ' ';
        char *query = d_uri_unescape(encoded);
        free(encoded);
        if (!query) query = d_strdup("");
        char *query_value = d_form_encode(query);
        char *join = strchr(provider->endpoint, '?') ? "&" : "?";
        char *param = d_cat3(join, provider->query_parameter ? provider->query_parameter : "q", "=");
        char *prefix = d_cat2(provider->endpoint, param);
        search_url = d_cat2(prefix, query_value);
        fetch_url = search_url;
        if (d_eq(provider->type, "json")) d_request_file_add(&request, "search-json", NULL);
        if (provider->auth_header) d_request_file_add(&request, "search-auth-header", provider->auth_header);
        if (provider->credential) d_request_file_add(&request, "search-credential", provider->credential);
        if (provider->results_path) d_request_file_add(&request, "search-results-path", provider->results_path);
        if (provider->title_field) d_request_file_add(&request, "search-title-field", provider->title_field);
        if (provider->url_field) d_request_file_add(&request, "search-url-field", provider->url_field);
        if (provider->snippet_field) d_request_file_add(&request, "search-snippet-field", provider->snippet_field);
        free(prefix); free(param); free(query_value); free(query); free(id);
        d_search_providers_free(&providers);
    }
    d_request_file_add(&request, "url", fetch_url);
    free(search_url);
    d_request_file_add(&request, "template", template_path);
    d_request_file_add(&request, "browse-template", browse_template_path);
    if (browse_thumbnail_template_path) {
        d_request_file_add(&request, "browse-thumbnail-template", browse_thumbnail_template_path);
        d_request_file_add(&request, "thumbnail-size", options->thumbnail_size);
    }
    d_request_file_add(&request, "theme", options->theme);
    snprintf(number, sizeof(number), "%d", options->zoom);
    d_request_file_add(&request, "zoom", number);
    if (options->reading_width > 0) {
        snprintf(number, sizeof(number), "%d", options->reading_width);
        d_request_file_add(&request, "reading-width", number);
    }
    if (options->width > 0) {
        snprintf(number, sizeof(number), "%d", options->width);
        d_request_file_add(&request, "width", number);
    }
    if (options->native_forms) d_request_file_add(&request, "native-forms", NULL);
    d_request_file_add(&request, "progress", NULL);
    if (options->persistent) d_request_file_add(&request, "persistent", NULL);
    if (https_guessed) d_request_file_add(&request, "https-optional", NULL);
    if (method && *method) d_request_file_add(&request, "request-method", method);
    if (body_path) d_request_file_add(&request, "request-data-file", body_path);
    if (options->request_content_type)
        d_request_file_add(&request, "request-content-type", options->request_content_type);
    if (options->auth_user) d_request_file_add(&request, "auth-user", options->auth_user);
    if (options->auth_password) d_request_file_add(&request, "auth-password", options->auth_password);
    if (options->session_file) d_request_file_add(&request, "session-file", options->session_file);
    if (options->storage_file) d_request_file_add(&request, "storage-file", options->storage_file);
    d_request_file_add(&request, "script-cap-ms", "5000");
    char *request_path = d_request_file_write(&request);
    const char *argv[] = {options->engine, "--request", request_path, NULL};
    char *spawn_error = NULL;
    DProc *engine = request_path ? d_proc_spawn_io(argv, options->persistent, D_PROC_PIPE,
                                                   D_PROC_PIPE, &spawn_error) : NULL;
    if (!engine) {
        char message[512];
        snprintf(message, sizeof(message), "Unable to start the engine %s",
                 spawn_error ? spawn_error : request_path ? options->engine : "(no request file)");
        *error = d_strdup(message);
        free(spawn_error);
        d_fs_remove(template_path); free(template_path);
        d_fs_remove(browse_template_path); free(browse_template_path);
        if (browse_thumbnail_template_path) {
            d_fs_remove(browse_thumbnail_template_path); free(browse_thumbnail_template_path);
        }
        if (body_path) { d_fs_remove(body_path); free(body_path); }
        if (request_path) { d_fs_remove(request_path); free(request_path); }
        return false;
    }
    *nav = (DShellNav){.active = true, .persistent = options->persistent,
                       .engine = engine, .url = d_strdup(url),
                       .template_path = template_path,
                       .browse_template_path = browse_template_path,
                       .browse_thumbnail_template_path = browse_thumbnail_template_path,
                       .body_path = body_path, .request_path = request_path, .kind = kind};
    dbuf_init(&nav->pending);
    dbuf_init(&nav->diagnostics);
    snprintf(nav->phase, sizeof(nav->phase), "fetch");
    return true;
}

size_t d_nav_handles(const DShellNav *nav, int *handles, size_t capacity)
{
    size_t count = 0;
    if (!nav->active) return 0;
    int out = d_proc_output(nav->engine), err = d_proc_errors(nav->engine);
    if (out >= 0 && count < capacity) handles[count++] = out;
    if (err >= 0 && count < capacity) handles[count++] = err;
    return count;
}

static char *json_field_string(const char *line, const char *key)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
    const char *at = strstr(line, pattern);
    if (!at) return NULL;
    at += strlen(pattern);
    DBuffer out;
    dbuf_init(&out);
    for (; *at && *at != '"'; ++at) {
        if (*at == '\\' && at[1]) {
            ++at;
            switch (*at) {
            case 'n': dbuf_puts(&out, "\n"); break;
            case 'r': dbuf_puts(&out, "\r"); break;
            case 't': dbuf_puts(&out, "\t"); break;
            default: dbuf_append(&out, at, 1); break;
            }
        } else dbuf_append(&out, at, 1);
    }
    if (!out.data) dbuf_puts(&out, "");
    return dbuf_take(&out);
}

static long json_field_long(const char *line, const char *key, long fallback)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\":", key);
    const char *at = strstr(line, pattern);
    if (!at) return fallback;
    char *end = NULL;
    long value = strtol(at + strlen(pattern), &end, 10);
    return end == at + strlen(pattern) ? fallback : value;
}

#define DISTILL_ACTION_RSS_LIMIT_KIB (256L * 1024L)

static long action_rss_limit_kib(void)
{
    const char *setting = getenv("DISTILL_ACTION_RSS_LIMIT_KIB");
    if (setting && *setting) {
        long value = strtol(setting, NULL, 10);
        if (value > 0) return value;
    }
    return DISTILL_ACTION_RSS_LIMIT_KIB;
}

static void consume_reply(DShellNav *nav, const char *line)
{
    long rss = json_field_long(line, "rss_peak_kib", nav->rss_peak_kib);
    if (rss > nav->rss_peak_kib) nav->rss_peak_kib = rss;
    if (nav->loaded && nav->action_pending && nav->rss_peak_kib > action_rss_limit_kib()) {
        nav->action_pending = false;
        nav->action_started = 0;
        nav->resource_limit_hit = true;
        snprintf(nav->action_error, sizeof(nav->action_error), "action exceeded memory limit");
        return;
    }
    bool ok = strstr(line, "\"ok\":true") != NULL;
    if (!nav->loaded) {
        if (!ok) {
            char *message = json_field_string(line, "error");
            if (message && *message) {
                dbuf_puts(&nav->diagnostics, message);
                dbuf_puts(&nav->diagnostics, "\n");
            }
            free(message);
            return;
        }
        nav->loaded = true;
        nav->ready = true;
        nav->generation = (int)json_field_long(line, "generation", 0);
        nav->focus = json_field_long(line, "focus", -1);
        nav->challenge = strstr(line, "\"challenge\":true") != NULL;
        return;
    }
    if (!nav->action_pending) return;
    nav->action_pending = false;
    nav->action_started = 0;
    if (ok) {
        nav->generation = (int)json_field_long(line, "generation", nav->generation);
        nav->focus = json_field_long(line, "focus", nav->focus);
        free(nav->default_action);
        nav->default_action = json_field_string(line, "default_action");
        nav->action_updated = true;
    } else {
        char *message = json_field_string(line, "error");
        snprintf(nav->action_error, sizeof(nav->action_error), "%s",
                 message && *message ? message : "action failed");
        free(message);
        nav->action_rejected = true;
    }
}

/* One record per line: "progress PERCENT PHASE" while the page loads,
   "location URL" once the engine knows where the page really came from, and
   JSON replies from a live session. */
static void consume_lines(DShellNav *nav)
{
    char *start = nav->pending.data;
    if (!start) return;
    char *newline;
    while ((newline = memchr(start, '\n', (size_t)(nav->pending.data + nav->pending.length - start)))) {
        *newline = '\0';
        if (newline > start && newline[-1] == '\r') newline[-1] = '\0';
        int percent = 0;
        char phase[16] = "";
        if (sscanf(start, "progress %d %15s", &percent, phase) == 2) {
            nav->percent = percent;
            snprintf(nav->phase, sizeof(nav->phase), "%s", phase);
        } else if (!strncmp(start, "location ", 9) && start[9]) {
            free(nav->location);
            nav->location = d_strdup(start + 9);
        } else if (!strncmp(start, "navigate ", 9) && start[9]) {
            char *kind = start + 9;
            char *space = strchr(kind, ' ');
            if (space) {
                *space = '\0';
                nav->navigation_kind = (d_eq(kind, "replace") || d_eq(kind, "reload"))
                                           ? D_NAV_RELOAD : D_NAV_NEW;
                nav->navigation_policy = d_eq(kind, "external") ? D_NAV_POLICY_EXTERNAL :
                                         d_eq(kind, "block") ? D_NAV_POLICY_BLOCK :
                                         D_NAV_POLICY_SAME;
                free(nav->navigation_url);
                nav->navigation_url = d_strdup(space + 1);
                nav->navigation_pending = true;
            }
        } else if (!strncmp(start, "history ", 8) && start[8]) {
            int steps = (int)strtol(start + 8, NULL, 10);
            if (steps) {
                nav->history_steps = steps;
                nav->history_pending = true;
            }
        } else if (!strncmp(start, "auth ", 5) && start[5]) {
            char *host = start + 5;
            char *space = strchr(host, ' ');
            if (space) {
                *space = '\0';
                free(nav->auth_host);
                nav->auth_host = d_strdup(host);
                free(nav->auth_challenge);
                nav->auth_challenge = d_strdup(space + 1);
                nav->auth_pending = true;
            }
        } else if (nav->persistent && start[0] == '{') {
            consume_reply(nav, start);
        }
        start = newline + 1;
    }
    size_t rest = (size_t)(nav->pending.data + nav->pending.length - start);
    memmove(nav->pending.data, start, rest);
    nav->pending.length = rest;
}

/* Read what one of the engine's streams has said. False once it has ended,
   and the stream is then closed. */
static bool drain(DShellNav *nav, bool errors, DBuffer *into)
{
    int handle = errors ? d_proc_errors(nav->engine) : d_proc_output(nav->engine);
    char buffer[4096];
    for (;;) {
        long got = d_handle_read(handle, buffer, sizeof(buffer));
        if (got > 0) {
            if (into->length < 256 * 1024) dbuf_append(into, buffer, (size_t)got);
            continue;
        }
        if (got == D_READ_EMPTY) return true;
        if (errors) d_proc_close_errors(nav->engine);
        else d_proc_close_output(nav->engine);
        return false;
    }
}

DNavOutcome d_nav_service(DShellNav *nav)
{
    if (!nav->active) return D_NAV_FAILED;
    if (d_proc_output(nav->engine) >= 0) {
        drain(nav, false, &nav->pending);
        consume_lines(nav);
    }
    if (d_proc_errors(nav->engine) >= 0) drain(nav, true, &nav->diagnostics);
    if (nav->resource_limit_hit) {
        nav->resource_limit_hit = false;
        return D_NAV_RESOURCE_LIMIT;
    }
    if (nav->history_pending) {
        nav->history_pending = false;
        return D_NAV_HISTORY;
    }
    if (nav->auth_pending) {
        nav->auth_pending = false;
        nav->session_ended = true;
        return D_NAV_AUTH_REQUIRED;
    }
    if (nav->navigation_pending) {
        nav->navigation_pending = false;
        return D_NAV_NAVIGATE;
    }
    bool pipes_open = d_proc_output(nav->engine) >= 0 || d_proc_errors(nav->engine) >= 0;
    if (!nav->persistent) {
        if (pipes_open) return D_NAV_RUNNING;
        DProcStatus status = d_proc_wait(nav->engine);
        int code = status.exited ? status.code : -1;
        if (code == 0) return D_NAV_LOADED;
        if (code == 4) return D_NAV_CHALLENGE;
        if (nav->template_path) d_fs_remove(nav->template_path);
        if (nav->browse_template_path) d_fs_remove(nav->browse_template_path);
        if (nav->browse_thumbnail_template_path) d_fs_remove(nav->browse_thumbnail_template_path);
        return D_NAV_FAILED;
    }
    if (!nav->loaded) {
        if (pipes_open && !d_proc_poll_exit(nav->engine, NULL)) return D_NAV_RUNNING;
        nav->session_ended = true;
        if (nav->template_path) d_fs_remove(nav->template_path);
        if (nav->browse_template_path) d_fs_remove(nav->browse_template_path);
        if (nav->browse_thumbnail_template_path) d_fs_remove(nav->browse_thumbnail_template_path);
        return D_NAV_FAILED;
    }
    if (nav->ready) {
        nav->ready = false;
        return nav->challenge ? D_NAV_CHALLENGE : D_NAV_LOADED;
    }
    if (nav->action_updated) {
        nav->action_updated = false;
        return D_NAV_UPDATED;
    }
    if (nav->action_rejected) {
        nav->action_rejected = false;
        return D_NAV_ACTION_REJECTED;
    }
    if (nav->action_pending && nav->action_started &&
        d_clock_ms() - nav->action_started > 15000) {
        nav->action_pending = false;
        nav->action_started = 0;
        snprintf(nav->action_error, sizeof(nav->action_error), "action timed out");
        return D_NAV_TIMED_OUT;
    }
    if (pipes_open && !d_proc_poll_exit(nav->engine, NULL)) return D_NAV_RUNNING;
    if (nav->action_pending) {
        nav->action_pending = false;
        snprintf(nav->action_error, sizeof(nav->action_error), "page session ended");
    }
    nav->session_ended = true;
    return D_NAV_SESSION_ENDED;
}

const char *d_nav_final_url(const DShellNav *nav)
{
    if (d_address_is_search(nav->url)) return nav->url;
    return nav->location && d_page_uri_allowed(nav->location) ? nav->location : nav->url;
}

const char *d_nav_navigation_url(const DShellNav *nav)
{
    return nav ? nav->navigation_url : NULL;
}

DNavKind d_nav_navigation_kind(const DShellNav *nav)
{
    return nav ? nav->navigation_kind : D_NAV_NEW;
}

DNavNavigationPolicy d_nav_navigation_policy(const DShellNav *nav)
{
    return nav ? nav->navigation_policy : D_NAV_POLICY_SAME;
}

const char *d_nav_auth_host(const DShellNav *nav)
{
    return nav ? nav->auth_host : NULL;
}

const char *d_nav_auth_challenge(const DShellNav *nav)
{
    return nav ? nav->auth_challenge : NULL;
}

long d_nav_peak_rss_kib(const DShellNav *nav)
{
    return nav ? nav->rss_peak_kib : 0;
}

int d_nav_history_steps(const DShellNav *nav)
{
    return nav ? nav->history_steps : 0;
}

char *d_nav_take_template(DShellNav *nav)
{
    char *path = nav->template_path;
    nav->template_path = NULL;
    return path;
}

char *d_nav_take_browse_template(DShellNav *nav)
{
    char *path = nav->browse_template_path;
    nav->browse_template_path = NULL;
    return path;
}

char *d_nav_take_browse_thumbnail_template(DShellNav *nav)
{
    char *path = nav->browse_thumbnail_template_path;
    nav->browse_thumbnail_template_path = NULL;
    return path;
}

char *d_nav_failure(const DShellNav *nav)
{
    const DBuffer *text = &nav->diagnostics;
    if (!text->length) return d_strdup("the engine failed");
    size_t end = text->length;
    while (end && (text->data[end - 1] == '\n' || text->data[end - 1] == '\r')) --end;
    size_t start = end;
    while (start && text->data[start - 1] != '\n') --start;
    /* The run's summary line says nothing to a reader. */
    while (start && (!strncmp(text->data + start, "phase", 5) || end == start)) {
        end = start ? start - 1 : 0;
        while (end && (text->data[end - 1] == '\n')) --end;
        start = end;
        while (start && text->data[start - 1] != '\n') --start;
    }
    return end > start ? d_strndup(text->data + start, end - start) : d_strdup("the engine failed");
}

bool d_nav_is_live(const DShellNav *nav)
{
    return nav && nav->active && nav->persistent && nav->loaded;
}

bool d_nav_is_loading(const DShellNav *nav)
{
    return nav && nav->active && !nav->loaded;
}

int d_nav_generation(const DShellNav *nav)
{
    return nav ? nav->generation : -1;
}

const char *d_nav_action_error(const DShellNav *nav)
{
    return nav && nav->action_error[0] ? nav->action_error : "action failed";
}

bool d_nav_action(DShellNav *nav, const char *kind, long node, const char *value,
                  char **error)
{
    *error = NULL;
    if (!d_nav_is_live(nav)) {
        *error = d_strdup("This page is a snapshot; reload to interact");
        return false;
    }
    if (nav->action_pending) {
        *error = d_strdup("An action is already running");
        return false;
    }
    const char *command = NULL;
    if (kind && d_ieq(kind, "click")) command = "CLICK";
    else if (kind && d_ieq(kind, "input")) command = "INPUT";
    else if (kind && d_ieq(kind, "change")) command = "CHANGE";
    else if (kind && d_ieq(kind, "expand")) command = "EXPAND";
    else if (kind && d_ieq(kind, "submit")) command = "SUBMIT";
    else if (kind && d_ieq(kind, "scroll")) command = "SCROLL";
    if (!command) {
        *error = d_strdup("Unsupported action");
        return false;
    }
    if (d_eq(command, "SCROLL")) {
        if (!d_proc_write(nav->engine, "SCROLL\n", 7)) {
            *error = d_strdup("The page session has ended");
            return false;
        }
    } else {
        if (node <= 0) {
            *error = d_strdup("Invalid action target");
            return false;
        }
        DBuffer line;
        dbuf_init(&line);
        dbuf_printf(&line, "%s %d %ld", command, nav->generation, node);
        if (value && *value) {
            dbuf_puts(&line, " ");
            for (const char *at = value; *at; ++at)
                dbuf_append(&line, (*at == '\n' || *at == '\r') ? " " : at, 1);
        }
        dbuf_puts(&line, "\n");
        bool written = d_proc_write(nav->engine, line.data, line.length);
        dbuf_free(&line);
        if (!written) {
            *error = d_strdup("The page session has ended");
            return false;
        }
    }
    nav->action_pending = true;
    nav->action_started = d_clock_ms();
    nav->action_updated = false;
    nav->action_rejected = false;
    nav->action_error[0] = '\0';
    return true;
}

bool d_nav_resize(DShellNav *nav, int width, int height, char **error)
{
    *error = NULL;
    if (!d_nav_is_live(nav)) {
        *error = d_strdup("This page is a snapshot; reload to interact");
        return false;
    }
    if (nav->action_pending) {
        *error = d_strdup("An action is already running");
        return false;
    }
    if (width <= 0 || height <= 0) {
        *error = d_strdup("Invalid viewport size");
        return false;
    }
    char line[128];
    int length = snprintf(line, sizeof(line), "RESIZE %d %d %d\n",
                          nav->generation, width, height);
    if (length <= 0 || (size_t)length >= sizeof(line) ||
        !d_proc_write(nav->engine, line, (size_t)length)) {
        *error = d_strdup("The page session has ended");
        return false;
    }
    nav->action_pending = true;
    nav->action_started = d_clock_ms();
    nav->action_updated = false;
    nav->action_rejected = false;
    nav->action_error[0] = '\0';
    return true;
}

/* Ask a live engine to close so it runs its normal cleanup and saves the
   cookie jar, then fall back to terminating it if it does not finish. */
static void close_engine(DProc *engine, bool persistent)
{
    if (!engine) return;
    if (persistent && !d_proc_poll_exit(engine, NULL) &&
        d_proc_write(engine, "CLOSE\n", 6)) {
        d_proc_close_input(engine);
        for (int i = 0; i < 50; ++i) {
            if (d_proc_poll_exit(engine, NULL)) break;
            d_poll(NULL, 0, 20);
        }
    }
    if (!d_proc_poll_exit(engine, NULL)) d_proc_terminate(engine);
}

void d_nav_cleanup(DShellNav *nav)
{
    close_engine(nav->engine, nav->persistent && !nav->session_ended);
    d_proc_free(nav->engine);
    free(nav->default_action);
    if (nav->template_path) d_fs_remove(nav->template_path);
    if (nav->browse_template_path) d_fs_remove(nav->browse_template_path);
    if (nav->browse_thumbnail_template_path) d_fs_remove(nav->browse_thumbnail_template_path);
    if (nav->body_path) { d_fs_remove(nav->body_path); free(nav->body_path); }
    if (nav->request_path) { d_fs_remove(nav->request_path); free(nav->request_path); }
    dbuf_free(&nav->pending);
    dbuf_free(&nav->diagnostics);
    free(nav->url);
    free(nav->template_path);
    free(nav->browse_template_path);
    free(nav->browse_thumbnail_template_path);
    free(nav->location);
    free(nav->navigation_url);
    free(nav->auth_host);
    free(nav->auth_challenge);
    *nav = (DShellNav){0};
}

void d_nav_cancel(DShellNav *nav)
{
    if (!nav->active) return;
    if (nav->template_path) d_fs_remove(nav->template_path);
    if (nav->browse_template_path) d_fs_remove(nav->browse_template_path);
    if (nav->browse_thumbnail_template_path) d_fs_remove(nav->browse_thumbnail_template_path);
    d_nav_cleanup(nav);
}
