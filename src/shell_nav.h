#ifndef DISTILL_SHELL_NAV_H
#define DISTILL_SHELL_NAV_H

/* The engine as a child: one navigation, then optionally a live session.

   What every shell without a toolkit does around that is the same -- write
   the request to a private file rather than argv, start the engine, read its
   progress lines as they come, keep what it says on standard error for the
   message a failure shows, and tell a page from a challenge from a failure
   once it exits -- so the terminal and framebuffer shells share this, and
   wait on its handles in their own loops. A persistent navigation keeps the
   engine alive after the page loads, accepts actions by generation and node
   id over its standard input, and leaves the last template as a snapshot
   when the session ends. */

#include "cutil.h"
#include "dproc.h"

typedef enum { D_NAV_NEW, D_NAV_RELOAD } DNavKind;
typedef enum { D_NAV_POLICY_SAME, D_NAV_POLICY_EXTERNAL, D_NAV_POLICY_BLOCK } DNavNavigationPolicy;

typedef struct {
    const char *engine;        /* the engine binary */
    const char *theme;
    int zoom;
    int reading_width;         /* reader text column in design pixels; 0 for default */
    const char *thumbnail_size; /* small/medium/large; NULL for no thumbnail template */
    const char *session_file;  /* NULL for none */
    const char *storage_file;  /* persistent localStorage, NULL for memory only */
    const char *request_content_type; /* POST Content-Type, NULL for default */
    size_t request_body_length; /* 0 uses strlen(request body) for text */
    const char *auth_user;     /* HTTP authentication credentials, if any */
    const char *auth_password;
    int width;                 /* 0 to leave the engine's default */
    bool native_forms;         /* the shell draws form controls itself */
    bool persistent;           /* keep the engine alive for live actions */
} DNavOptions;

typedef struct {
    bool active;
    bool persistent;
    bool loaded;
    bool session_ended;
    bool ready;
    bool challenge;
    bool action_pending;
    bool action_updated;
    bool action_rejected;
    bool resource_limit_hit;
    uint64_t action_started;
    long rss_peak_kib;
    int generation;
    long focus;
    char *default_action;
    char action_error[256];
    DProc *engine;
    DBuffer pending;           /* progress not yet read as whole lines */
    DBuffer diagnostics;       /* standard error, bounded */
    char *url;
    char *template_path;
    char *browse_template_path;
    char *browse_thumbnail_template_path;
    char *body_path;
    char *request_path;
    char *location;            /* where the engine says the page came from */
    char *navigation_url;      /* page-requested navigation, if any */
    DNavKind navigation_kind;
    DNavNavigationPolicy navigation_policy;
    bool navigation_pending;
    char *auth_host;
    char *auth_challenge;
    bool auth_pending;
    int history_steps;
    bool history_pending;
    int percent;
    char phase[16];
    DNavKind kind;
} DShellNav;

typedef enum {
    D_NAV_RUNNING,
    D_NAV_LOADED,              /* a reader page, at d_nav_final_url */
    D_NAV_CHALLENGE,           /* the page is a recognised bot challenge, shown as sent */
    D_NAV_FAILED,              /* d_nav_failure says why */
    D_NAV_UPDATED,             /* a live action succeeded; templates were rewritten */
    D_NAV_ACTION_REJECTED,     /* a live action was refused; the page is unchanged */
    D_NAV_SESSION_ENDED,       /* the live engine exited; the page is a snapshot */
    D_NAV_TIMED_OUT,           /* an action exceeded the shell's wait; the page is a snapshot */
    D_NAV_NAVIGATE,            /* the page asked the shell to navigate */
    D_NAV_AUTH_REQUIRED,       /* the page asked for HTTP authentication */
    D_NAV_RESOURCE_LIMIT,      /* an action exceeded the shell's memory limit */
    D_NAV_HISTORY,             /* the page asked for cross-document history */
} DNavOutcome;

/* Start the engine on `url`. A request body (which may hold a password) goes
   to the engine in a private file. False with `*error` set (caller frees). */
bool d_nav_start(DShellNav *nav, const DNavOptions *options, const char *url,
                 const char *method, const char *body, bool https_guessed, DNavKind kind,
                 char **error);

/* The handles to wait on while it runs, up to `capacity`. */
size_t d_nav_handles(const DShellNav *nav, int *handles, size_t capacity);

/* Read what the engine has said. RUNNING until it has exited; then the
   outcome, and the caller takes the page or the reason before cleaning up. */
DNavOutcome d_nav_service(DShellNav *nav);

/* The page's own address once loaded: the engine's final location when it
   is one a page may have, else the address asked for. */
const char *d_nav_final_url(const DShellNav *nav);
const char *d_nav_navigation_url(const DShellNav *nav);
DNavKind d_nav_navigation_kind(const DShellNav *nav);
DNavNavigationPolicy d_nav_navigation_policy(const DShellNav *nav);
const char *d_nav_auth_host(const DShellNav *nav);
const char *d_nav_auth_challenge(const DShellNav *nav);
long d_nav_peak_rss_kib(const DShellNav *nav);
int d_nav_history_steps(const DShellNav *nav);

/* The written reader page's path, now the caller's to remove. */
char *d_nav_take_template(DShellNav *nav);

/* The written Browse mode page's path, now the caller's to remove. */
char *d_nav_take_browse_template(DShellNav *nav);

/* The written Browse-with-thumbnails page's path, now the caller's to remove. */
char *d_nav_take_browse_thumbnail_template(DShellNav *nav);

/* Why it failed, in the engine's last words. Caller frees. */
char *d_nav_failure(const DShellNav *nav);

/* True while the active page still has a live engine session. */
bool d_nav_is_live(const DShellNav *nav);

/* True while the engine is still loading the page. */
bool d_nav_is_loading(const DShellNav *nav);

/* Send one action to the live session. The reply arrives later from
   d_nav_service as D_NAV_UPDATED or D_NAV_ACTION_REJECTED. False with
   `*error` set when the page is a snapshot or an action is already in
   flight. */
bool d_nav_action(DShellNav *nav, const char *kind, long node, const char *value,
                  char **error);

/* Tell the live page its viewport changed. The reply arrives later as
   D_NAV_UPDATED (or D_NAV_ACTION_REJECTED). */
bool d_nav_resize(DShellNav *nav, int width, int height, char **error);

/* The generation after the last accepted action, and why the last action was
   rejected. */
int d_nav_generation(const DShellNav *nav);
const char *d_nav_action_error(const DShellNav *nav);

/* Stop a running navigation and remove what it wrote. */
void d_nav_cancel(DShellNav *nav);

/* Release everything once the outcome has been read. */
void d_nav_cleanup(DShellNav *nav);

#endif
