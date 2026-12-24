/* The shell side of a live page session: one engine stays alive across
   actions, a refreshed template is read back, a stale target is rejected and
   an exited session leaves the page as a snapshot. */

#define _POSIX_C_SOURCE 200809L

#include "shell_nav.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *read_all(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    assert(fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length >= 0);
    rewind(file);
    char *text = malloc((size_t)length + 1);
    assert(text != NULL);
    size_t got = fread(text, 1, (size_t)length, file);
    assert(got == (size_t)length);
    text[got] = '\0';
    fclose(file);
    return text;
}

static int count_text(const char *text, const char *needle)
{
    int count = 0;
    for (const char *at = text; (at = strstr(at, needle)) != NULL; at += strlen(needle))
        ++count;
    return count;
}

static long node_for_button(const char *html, const char *label)
{
    char close[128];
    snprintf(close, sizeof close, ">%s</button>", label);
    for (const char *at = html; (at = strstr(at, "<button")) != NULL; at += 7) {
        const char *tag_end = strchr(at, '>');
        const char *end = strstr(at, close);
        if (!tag_end || !end) continue;
        if (end == tag_end) {
            const char *node = strstr(at, "data-distill-node=\"");
            if (!node || node > tag_end) continue;
            node += strlen("data-distill-node=\"");
            return strtol(node, NULL, 10);
        }
    }
    return -1;
}

static DNavOutcome wait_outcome(DShellNav *nav)
{
    for (int i = 0; i < 1000; ++i) {
        int handles[2];
        size_t count = d_nav_handles(nav, handles, 2);
        DPollItem items[2];
        for (size_t h = 0; h < count; ++h) items[h] = (DPollItem){handles[h], false};
        d_poll(items, count, 50);
        DNavOutcome outcome = d_nav_service(nav);
        if (outcome != D_NAV_RUNNING) return outcome;
    }
    return D_NAV_RUNNING;
}

/* A navigation requested by the page may arrive in the same service pass as
   the initial load or in the next one, depending on when the engine's lines
   are read. Wait through the load to the navigation outcome. */
static DNavOutcome wait_navigation(DShellNav *nav)
{
    for (int i = 0; i < 10; ++i) {
        DNavOutcome outcome = wait_outcome(nav);
        if (outcome != D_NAV_LOADED) return outcome;
    }
    return D_NAV_LOADED;
}

static char engine_wrapper[512];

static const char *session_engine(const char *engine)
{
    const char *emulator = getenv("DISTILL_TEST_ENGINE_EMULATOR");
    if (!emulator || !*emulator) return engine;
    snprintf(engine_wrapper, sizeof engine_wrapper, "/tmp/distill-session-engine-XXXXXX");
    int descriptor = mkstemp(engine_wrapper);
    assert(descriptor >= 0);
    FILE *file = fdopen(descriptor, "w");
    assert(file != NULL);
    fprintf(file, "#!/bin/sh\nexec %s '%s' \"$@\"\n", emulator, engine);
    assert(fclose(file) == 0);
    assert(chmod(engine_wrapper, 0700) == 0);
    return engine_wrapper;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *engine = session_engine(argv[1]);
    char url[1024];
    snprintf(url, sizeof url, "file://%s", DISTILL_SESSION_FIXTURE);
    DNavOptions options = {
        .engine = engine,
        .theme = "warm",
        .zoom = 100,
        .width = 0,
        .native_forms = true,
        .persistent = true,
    };
    DShellNav nav = {0};
    char *error = NULL;
    assert(d_nav_start(&nav, &options, url, NULL, NULL, false, D_NAV_NEW, &error));
    assert(error == NULL);
    assert(wait_outcome(&nav) == D_NAV_LOADED);
    assert(d_nav_is_live(&nav));
    assert(d_nav_generation(&nav) == 0);

    char *reader = d_nav_take_template(&nav);
    char *browse = d_nav_take_browse_template(&nav);
    assert(reader && browse);
    char *html = read_all(reader);
    assert(html != NULL);
    assert(count_text(html, "Product B") == 0);
    long more = node_for_button(html, "More items");
    long disabled = node_for_button(html, "Disabled action");
    assert(more > 0 && disabled > 0);
    free(html);

    assert(d_nav_action(&nav, "click", more, NULL, &error));
    assert(error == NULL);
    /* A second activation before the reply is refused rather than queued. */
    assert(!d_nav_action(&nav, "click", more, NULL, &error));
    assert(error != NULL && strstr(error, "already running") != NULL);
    free(error);
    error = NULL;
    assert(wait_outcome(&nav) == D_NAV_UPDATED);
    assert(d_nav_generation(&nav) == 1);
    html = read_all(reader);
    assert(html && count_text(html, "Product B") == 1);
    free(html);

    /* A second activation does not add the product twice, and the shell keeps
       using the same live runtime rather than starting a new one. */
    assert(d_nav_action(&nav, "CLICK", more, NULL, &error));
    assert(wait_outcome(&nav) == D_NAV_UPDATED);
    assert(d_nav_generation(&nav) == 2);
    html = read_all(reader);
    assert(html && count_text(html, "Product B") == 1);
    free(html);

    /* An input value reaches the live DOM and its refreshed template. */
    assert(d_nav_action(&nav, "input", 1, "changed", &error));
    assert(wait_outcome(&nav) == D_NAV_UPDATED);
    assert(d_nav_generation(&nav) == 3);
    html = read_all(reader);
    assert(html && strstr(html, "Product changed") != NULL);
    assert(count_text(html, "Product B") == 1);
    free(html);

    /* A disabled control is refused without changing the page or generation. */
    assert(d_nav_action(&nav, "click", disabled, NULL, &error));
    assert(wait_outcome(&nav) == D_NAV_ACTION_REJECTED);
    assert(strcmp(d_nav_action_error(&nav), "disabled target") == 0);
    assert(d_nav_generation(&nav) == 3);

    /* A target that never existed in the live DOM is stale. */
    assert(d_nav_action(&nav, "click", 999999, NULL, &error));
    assert(wait_outcome(&nav) == D_NAV_ACTION_REJECTED);
    assert(strcmp(d_nav_action_error(&nav), "stale target") == 0);
    assert(d_nav_generation(&nav) == 3);
    html = read_all(reader);
    assert(html && count_text(html, "Product B") == 1);
    free(html);

    /* The engine exiting leaves the rendered page in place as a snapshot. */
    assert(d_proc_write(nav.engine, "CLOSE\n", 6));
    assert(wait_outcome(&nav) == D_NAV_SESSION_ENDED);
    d_nav_cleanup(&nav);
    assert(!d_nav_action(&nav, "click", more, NULL, &error));
    assert(error != NULL && strstr(error, "snapshot") != NULL);
    free(error);

    /* Templates transferred to history belong to the shell, not the session. */
    assert(remove(reader) == 0);
    assert(remove(browse) == 0);
    free(reader);
    free(browse);

    /* A viewport resize reaches the live page, runs its resize handlers and
       refreshes the template with the new responsive state. */
    snprintf(url, sizeof url, "file://%s", DISTILL_SESSION_RESIZE_FIXTURE);
    DShellNav resized = {0};
    assert(d_nav_start(&resized, &options, url, NULL, NULL, false, D_NAV_NEW, &error));
    assert(wait_outcome(&resized) == D_NAV_LOADED);
    reader = d_nav_take_template(&resized);
    browse = d_nav_take_browse_template(&resized);
    assert(reader && browse);
    html = read_all(reader);
    assert(html && strstr(html, "VIEWPORT-LARGE") != NULL);
    free(html);
    assert(d_nav_resize(&resized, 600, 500, &error));
    assert(wait_outcome(&resized) == D_NAV_UPDATED);
    assert(d_nav_generation(&resized) == 1);
    html = read_all(reader);
    assert(html && strstr(html, "VIEWPORT-SMALL") != NULL);
    free(html);
    assert(d_nav_resize(&resized, 900, 500, &error));
    assert(wait_outcome(&resized) == D_NAV_UPDATED);
    assert(d_nav_generation(&resized) == 2);
    html = read_all(reader);
    assert(html && strstr(html, "VIEWPORT-LARGE") != NULL);
    free(html);
    assert(d_proc_write(resized.engine, "CLOSE\n", 6));
    assert(wait_outcome(&resized) == D_NAV_SESSION_ENDED);
    d_nav_cleanup(&resized);
    assert(remove(reader) == 0);
    assert(remove(browse) == 0);
    free(reader);
    free(browse);

    /* A page that calls location.reload() asks the shell to navigate; the
       engine reports the request and the kind rather than reloading itself. */
    snprintf(url, sizeof url, "file://%s", DISTILL_SESSION_RELOAD_FIXTURE);
    DShellNav reloading = {0};
    assert(d_nav_start(&reloading, &options, url, NULL, NULL, false, D_NAV_NEW, &error));
    assert(error == NULL);
    assert(wait_navigation(&reloading) == D_NAV_NAVIGATE);
    assert(d_nav_navigation_kind(&reloading) == D_NAV_RELOAD);
    assert(strstr(d_nav_navigation_url(&reloading), "69-nav-reload.html") != NULL);
    d_nav_cleanup(&reloading);

    /* window.open follows the configured policy: block and external report
       the request to the shell without replacing the current page. */
    snprintf(url, sizeof url, "file://%s", DISTILL_SESSION_OPEN_FIXTURE);
    assert(d_proc_set_environment("DISTILL_WINDOW_OPEN_POLICY", "block"));
    DShellNav blocked = {0};
    assert(d_nav_start(&blocked, &options, url, NULL, NULL, false, D_NAV_NEW, &error));
    assert(error == NULL);
    assert(wait_navigation(&blocked) == D_NAV_NAVIGATE);
    assert(d_nav_navigation_policy(&blocked) == D_NAV_POLICY_BLOCK);
    assert(strstr(d_nav_navigation_url(&blocked), "09-article.html") != NULL);
    d_nav_cleanup(&blocked);

    assert(d_proc_set_environment("DISTILL_WINDOW_OPEN_POLICY", "external"));
    DShellNav external = {0};
    assert(d_nav_start(&external, &options, url, NULL, NULL, false, D_NAV_NEW, &error));
    assert(error == NULL);
    assert(wait_navigation(&external) == D_NAV_NAVIGATE);
    assert(d_nav_navigation_policy(&external) == D_NAV_POLICY_EXTERNAL);
    assert(strstr(d_nav_navigation_url(&external), "09-article.html") != NULL);
    d_nav_cleanup(&external);
    d_proc_set_environment("DISTILL_WINDOW_OPEN_POLICY", "");

    /* history.back() past this document's in-page entries asks the shell to
       move in its document history. */
    snprintf(url, sizeof url, "file://%s", DISTILL_SESSION_HISTORY_FIXTURE);
    DShellNav going_back = {0};
    assert(d_nav_start(&going_back, &options, url, NULL, NULL, false, D_NAV_NEW, &error));
    assert(error == NULL);
    assert(wait_navigation(&going_back) == D_NAV_HISTORY);
    assert(d_nav_history_steps(&going_back) == -1);
    d_nav_cleanup(&going_back);

    /* Repeated persistent actions report their peak RSS, and the shell gates
       an action that exceeds the configured memory limit. */
    assert(d_proc_set_environment("DISTILL_ACTION_RSS_LIMIT_KIB", "1"));
    snprintf(url, sizeof url, "file://%s", DISTILL_SESSION_FIXTURE);
    DShellNav gated = {0};
    assert(d_nav_start(&gated, &options, url, NULL, NULL, false, D_NAV_NEW, &error));
    assert(wait_outcome(&gated) == D_NAV_LOADED);
    assert(d_nav_peak_rss_kib(&gated) > 0);
    reader = d_nav_take_template(&gated);
    browse = d_nav_take_browse_template(&gated);
    assert(reader && browse);
    html = read_all(reader);
    more = node_for_button(html, "More items");
    assert(more > 0);
    free(html);
    assert(d_nav_action(&gated, "click", more, NULL, &error));
    assert(wait_outcome(&gated) == D_NAV_RESOURCE_LIMIT);
    assert(strstr(d_nav_action_error(&gated), "memory") != NULL);
    d_nav_cleanup(&gated);
    assert(remove(reader) == 0);
    assert(remove(browse) == 0);
    free(reader);
    free(browse);
    d_proc_set_environment("DISTILL_ACTION_RSS_LIMIT_KIB", "");
    if (engine_wrapper[0]) assert(remove(engine_wrapper) == 0);
    return 0;
}
