#ifndef DISTILL_ENGINE_H
#define DISTILL_ENGINE_H

/* The engine as a library: one navigation in, one artifact out.

   `build/distill` is a thin command around d_engine_run, and the shells run
   that command once per navigation, which keeps crash isolation and gives
   all memory back when it exits. The same entry point also runs inside
   another process, on a thread of its own (engine_host.h), for a platform
   that cannot start processes and for testing the engine without spawning.

   One engine runs at a time in a process: the engine keeps a little state
   of its own (run statistics, a stylesheet cache) between the calls inside a
   run, and each run starts it afresh. */

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *url;

    /* What to produce. At most one of the artifacts, as the command line
       allows; see engine_args.h for the combinations. */
    bool dump_dom;                  /* the settled DOM, to `output` */
    bool extract;                   /* the extraction JSON, to `output` */
    const char *template_path;      /* the reader page */
    const char *browse_template_path; /* with template_path: write Browse mode too */
    const char *browse_thumbnail_template_path; /* with template_path: Browse with image thumbnails */
    const char *thumbnail_size;     /* small, medium or large; default medium */
    bool browse;                    /* render template, render, markdown or cells in Browse mode */
    const char *render_path;        /* a PNG of the reader page */
    const char *viewer_path;        /* a PNG of the media viewer */
    const char *markdown_path;      /* the reader page as Markdown */
    const char *cells_path;         /* the reader page laid out in cells */
    const char *fetch_media_path;   /* one file, no scripts */
    const char *fetch_kind;         /* "image", "audio" or "any" */
    const char *save_media_path;    /* with viewer_path: the original bytes */
    int media_index;

    /* How the reader page looks. reading_width is the text column in design
       pixels at 100% zoom; zoom scales it like every other reader length. */
    const char *theme;
    int zoom;
    int reading_width;
    bool native_forms;
    int render_width, render_height;
    int cell_columns, cell_rows;
    const char *font_dir;

    /* The request itself. `request_data` may hold a password. */
    const char *request_method;
    const char *request_data;
    size_t request_data_length;
    const char *request_content_type;
    const char *auth_user;
    const char *auth_password;
    const char *window_open_policy; /* same-window (default), external or block */
    const char *session_file;
    const char *storage_file;       /* persistent localStorage, JSON; NULL in memory only */
    const char *action_kind;        /* one-shot action replay: click, input, ... */
    long action_node;               /* node id assigned before the action */
    /* A search request is generated from a provider config in the shell and
       carried here so keys never enter argv or the visible page URL. */
    const char *search_auth_header;
    const char *search_credential;
    const char *search_results_path;
    const char *search_title_field;
    const char *search_url_field;
    const char *search_snippet_field;
    bool search_json;
    bool https_optional;
    bool progress;                  /* report progress and location */
    bool persistent;                /* keep the runtime alive for session commands */

    /* Limits. Every one is explicit, and exceeding one is a refusal that
       names it. */
    uint64_t cap_ms;                /* settle budget */
    uint64_t memory_mb;             /* JavaScript heap */
    uint64_t max_scripts;
    uint64_t max_fetches;           /* transfers at once; 0 is no limit */
    size_t js_stack_bytes;          /* 0: from the stack this runs on */
} DEngineRequest;

/* Everything the engine says, other than the files it writes. Any callback
   may be NULL. Each is called on the thread that called d_engine_run. */
typedef struct {
    void *opaque;
    void (*progress)(void *opaque, int percent, const char *phase);
    void (*location)(void *opaque, const char *url);
    /* The --dump-dom or --extract result, whole. */
    void (*output)(void *opaque, const char *text);
    /* One line of diagnosis, without its newline. */
    void (*diagnostic)(void *opaque, const char *line);
} DEngineCallbacks;

/* The engine's exit statuses, which the command passes on unchanged. */
enum {
    D_ENGINE_OK = 0,
    D_ENGINE_FAILED = 2,
    D_ENGINE_RENDER_FAILED = 3,
    D_ENGINE_CHALLENGE = 4,        /* a recognised bot challenge */
    D_ENGINE_UNTRUSTED_TIME = 5,   /* TLS refused: the system clock is not trusted */
    D_ENGINE_AUTH_REQUIRED = 6,    /* the page asked for HTTP authentication */
};

/* Reader zoom, as a percentage of the design size. */
#define D_ENGINE_ZOOM_MIN 50
#define D_ENGINE_ZOOM_MAX 300
/* Reader text-column width in design pixels at 100% zoom. */
#define D_ENGINE_READING_WIDTH_DEFAULT 612
#define D_ENGINE_READING_WIDTH_MIN 360
#define D_ENGINE_READING_WIDTH_MAX 1400

/* The defaults the command line starts from. */
void d_engine_request_init(DEngineRequest *request);

int d_engine_run(const DEngineRequest *request, const DEngineCallbacks *callbacks);

/* Converting a reader page already on disk: no fetch, no scripts. */
int d_engine_markdown_from(const char *template_path, const char *url,
                           const char *markdown_path, const DEngineCallbacks *callbacks);
int d_engine_cells_from(const char *template_path, int columns, int rows,
                        const char *cells_path, const DEngineCallbacks *callbacks);

#endif
