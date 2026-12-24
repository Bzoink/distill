#define _POSIX_C_SOURCE 200809L

#include "app_state.h"
#include "address.h"
#include "form_submit.h"
#include "media_transfer.h"
#include "media_audio.h"
#include "app_icon.h"
#include "dproc.h"
#include "shell_nav.h"
#include <glib/gstdio.h>
#include <glib-unix.h>
#include <signal.h>
#include "image.h"

/* For the self-test's PNG writer only; zlib arrives transitively through the
   toolkit otherwise, which is not something to depend on. */
#include <zlib.h>
#include "cutil.h"
#include "datadir.h"
#include "distill_version.h"
#include "page.h"
#include "search.h"
#include "settings.h"
#include "theme.h"

#include <cairo.h>
#include <gtk/gtk.h>

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


/* The faces the reader is drawn in: a collection the user names, or the
   bundled ones from the data directory. Looked up once. */
static const char *shell_font_dir(void)
{
    static char *bundled = NULL;
    static bool looked = false;
    const char *configured = getenv("DISTILL_FONT_DIR");
    if (configured && *configured) return configured;
    if (!looked) { bundled = d_data_path("fonts", NULL); looked = true; }
    return bundled;
}

/* The engine still uses a distinct process status for a recognised access
   challenge. The desktop shell can display the resulting checkpoint template
   even though GLib would otherwise turn that intentional status into a
   generic "child process exited" error. */
#define DISTILL_ENGINE_CHALLENGE_EXIT 4

/* What the shell opens when it is given nothing else. "welcome" is the page
   that ships with the browser, "blank" is an empty reader, and anything else
   is a URL the reader chose. */
#define START_PAGE_WELCOME "welcome"
#define START_PAGE_BLANK "blank"

enum {
    /* The page follows the window between these two, in design pixels that
       zoom then scales. The upper end is the chosen reading width: the
       measure is capped for readability, so a wider window buys margin and
       nothing else. The lower end is where a measure stops being one -- a
       narrower window scrolls the page rather than squeezing it further. */
    PAGE_WIDTH_FLOOR = 480,
    PAGE_HEIGHT = 1400,
    /* A resize drag delivers a width per frame and laying the page out again
       is the expensive half of a navigation, so let the drag settle first. */
    RELAYOUT_SETTLE_MS = 120,
    /* Often enough that the count moves smoothly, rarely enough that a status
       line is not redrawn for its own sake. */
    PROGRESS_POLL_MS = 100,
    RENDER_OVERSCAN = 200,
    MAX_FORM_BOXES = 512,
    MAX_LINK_BOXES = 2048,
    /* A press that moves less than this is a click, not a drag. Without it a
       link could not be activated without selecting a character of it. */
    DRAG_THRESHOLD_PX = 3,
    /* Long enough to keep a host and a file name, short enough to fit the
       column: the reader layout breaks neither on overflow-wrap nor on word-break, so
       a URL that does not fit simply runs off the edge of the page. */
    DISPLAY_URL_BUDGET = 58
};

/* The zoom levels the menu offers. Steps a reader would choose, not a
   continuous scale: each one is a visible change from its neighbour, and the
   ends are where the fixed-width column stops being worth reading. */
static const int zoom_levels[] = {75, 90, 100, 110, 125, 150, 175, 200};
enum { ZOOM_LEVEL_COUNT = (int)(sizeof(zoom_levels) / sizeof(zoom_levels[0])) };
#define ZOOM_DEFAULT 100

static int zoom_level_index(int zoom)
{
    for (int i = 0; i < ZOOM_LEVEL_COUNT; ++i) {
        if (zoom_levels[i] == zoom) return i;
    }
    return -1;
}

static bool valid_zoom(int zoom)
{
    return zoom_level_index(zoom) >= 0;
}

/* Zoom moves both ends of the span with the design it scales: at 175% the
   page wants 175% of the room before more of it stops helping. */
static int clamp_page_width(int available, int zoom, DReaderWidth width)
{
    int maximum = (d_reader_width_page_px(width) * zoom + 50) / 100;
    int minimum = (PAGE_WIDTH_FLOOR * zoom + 50) / 100;
    if (minimum > maximum) minimum = maximum;
    if (available < minimum) return minimum;
    if (available > maximum) return maximum;
    return available;
}

static int zoom_step_level(int zoom, int direction)
{
    int index = zoom_level_index(zoom);
    if (index < 0) index = zoom_level_index(ZOOM_DEFAULT);
    int next = index + direction;
    if (next < 0) next = 0;
    if (next >= ZOOM_LEVEL_COUNT) next = ZOOM_LEVEL_COUNT - 1;
    return zoom_levels[next];
}

enum {
    PAGE_SECTION_TOP,
    PAGE_SECTION_IMAGES,
    PAGE_SECTION_TABLES,
    PAGE_SECTION_FORMS,
    PAGE_SECTION_VIDEOS,
    PAGE_SECTION_RESULTS,
    PAGE_SECTION_LINKS,
    PAGE_SECTION_COUNT
};

typedef struct {
    const char *id;
    const char *label;
    const char *shortcut;
    guint keyval;
} PageSection;

static const PageSection page_sections[PAGE_SECTION_COUNT] = {
    [PAGE_SECTION_TOP] = {"top", "Top", "Alt+0", GDK_KEY_0},
    [PAGE_SECTION_IMAGES] = {"images", "Images", "Alt+1", GDK_KEY_1},
    [PAGE_SECTION_TABLES] = {"tables", "Tables", "Alt+2", GDK_KEY_2},
    [PAGE_SECTION_FORMS] = {"forms", "Forms", "Alt+3", GDK_KEY_3},
    [PAGE_SECTION_VIDEOS] = {"videos", "Videos", "Alt+4", GDK_KEY_4},
    [PAGE_SECTION_RESULTS] = {"results", "Results", "Alt+5", GDK_KEY_5},
    [PAGE_SECTION_LINKS] = {"links", "Links", "Alt+6", GDK_KEY_6}
};

/* Internal destinations. They are not URLs to fetch, they are things for
   the shell to do, so they never reach the navigation path. */
#define MEDIA_SCHEME "distill-media:"
/* The media actions. The reader template writes these; the shell resolves
   them. They are things to do, not pages to fetch, so they never reach the
   navigation path -- and an http(s) media URL must not either, or clicking
   "Open externally" would navigate to an mp4 instead of handing it over. */
#define MEDIA_PLAY_SCHEME "distill-play:"
#define MEDIA_DOWNLOAD_SCHEME "distill-download:"
#define MEDIA_OPEN_SCHEME "distill-open:"
#define CLOSE_URI "distill-close:"
#define SECTION_SCHEME "distill-section:"

typedef struct App App;

typedef struct {
    DFormBox box;
    GtkWidget *widget;
} FormControl;

/* What the engine has said so far about the run in flight. The load happens
   on a worker thread and the status line belongs to the main one, so the two
   meet here instead of reaching into each other: the worker writes what the
   engine reports, a timer on the main thread reads it, and the box outlives
   whichever of them finishes first. */
typedef struct {
    GMutex lock;
    int percent;
    char phase[16];
    gint references;
} LoadProgress;

typedef struct {
    char *url;
    char *method;
    char *data;
    size_t data_length;
    char *content_type;
    char *auth_user;
    char *auth_password;
    char *theme;
    int zoom;
    DReaderWidth reading_width;
    DViewMode view_mode;
    DThumbnailSize thumbnail_size;
    int width;
    LoadProgress *progress;
    guint serial;
    bool replace_current;
    /* The https:// in this URL is the address bar's guess, not the reader's
       instruction, and the engine may correct it. See resolve_entry_input. */
    bool https_guessed;
} LoadRequest;

typedef struct {
    char *url;
    char *template_path;
    char *browse_template_path;
    char *browse_thumbnail_template_path;
    char *theme;
    int zoom;
    DReaderWidth reading_width;
    DViewMode view_mode;
    DThumbnailSize thumbnail_size;
    char *error;
    char *navigate_url;
    bool navigate_replace;
    DNavNavigationPolicy navigate_policy;
    char *auth_url;
    char *auth_host;
    char *auth_challenge;
    bool auth_replace;
    int history_steps;
    bool ok;
    bool challenge;
    guint serial;
    bool replace_current;
    DShellNav *session;
} LoadResult;

struct App {
    GApplication *application;
    GtkWidget *window;
    GtkWidget *url_entry;
    GtkWidget *back_button;
    GtkWidget *forward_button;
    GtkWidget *section_button;
    GtkWidget *section_items[PAGE_SECTION_COUNT];
    GtkWidget *settings_button;
    GtkWidget *theme_items[D_THEME_COUNT];
    GtkWidget *zoom_items[ZOOM_LEVEL_COUNT];
    GtkWidget *width_items[D_READER_WIDTH_COUNT];
    GtkWidget *view_mode_items[3];
    GtkWidget *thumbnail_size_items[3];
    GtkWidget *thumbnail_size_item;
    GtkCssProvider *form_css_provider;
    GtkWidget *status;
    GtkWidget *spinner;
    LoadProgress *progress;
    guint progress_source;
    GtkWidget *drawing_area;
    GtkWidget *event_box;
    GtkWidget *form_layer;
    GtkAdjustment *vertical_adjustment;
    GtkAdjustment *horizontal_adjustment;
    int page_width;
    int page_height;
    guint relayout_source;
    cairo_surface_t *surface;
    DPage *document;
    int surface_top;
    DFormBox *form_boxes;
    size_t form_count;
    FormControl *controls;
    size_t control_count;
    DLinkBox *link_boxes;
    size_t link_count;
    const DTextBox *text_boxes;
    size_t text_count;
    bool text_collected;
    DTextPoint selection_anchor;
    DTextPoint selection_focus;
    bool has_selection;
    DTextMatch *find_matches;
    size_t find_count, find_current;
    GtkWidget *find_bar;
    GtkWidget *find_entry;
    GtkWidget *find_status;
    bool selecting;
    bool dragged;
    double press_x;
    double press_y;
    DAppHistory history;
    /* The images this page offers, in document order, captured while the page
       document exists -- viewer mode replaces that document, so the list has
       to outlive it for Previous and Next to mean anything. */
    GPtrArray *page_media;
    GPtrArray *page_media_descriptions;
    bool viewer_active;
    bool entering_viewer;
    int viewer_index;
    char *viewer_file;
    /* What the open image is, kept so the viewer can be laid out again when
       the window changes width. */
    char *viewer_url;
    char *viewer_failure;
    double reader_scroll_y;
    guint restore_scroll_source;
    guint engine_resize_source;
    int viewport_width, viewport_height;
    int viewport_sent_width, viewport_sent_height;
    guint load_serial;
    /* Media. The transport is an adapter over the audio core; the transfer is
       the one download mechanism both media actions share. */
    DMediaTransfer *transfer;
    guint transfer_watch;
    bool transfer_play;
    GtkWidget *transfer_row;
    GtkWidget *transfer_label;
    GtkWidget *transport_row;
    GtkWidget *transport_play;
    GtkWidget *transport_stop;
    GtkWidget *transport_scale;
    GtkWidget *transport_time;
    bool transport_seeking;
    guint transport_tick_id;
    char *audio_file;
    unsigned int references;
    bool closing;
    bool loading;
    bool updating_theme;
    bool updating_zoom;
    bool updating_width;
    bool updating_view_mode;
    bool updating_thumbnail_size;
    bool pending_view_mode_set;
    DViewMode pending_view_mode;
    DShellNav *session;
    guint session_source;
    bool restore_action_view;
    bool restore_action_focus;
    char restore_action_node[32];
    char restore_action_kind[16];
};

static void app_ref(App *app)
{
    if (app) ++app->references;
}

static void app_unref(App *app)
{
    if (!app || app->references == 0) return;
    if (--app->references == 0) g_free(app);
}

static void page_dispose(DAppPage *page)
{
    if (!page) return;
    if (page->template_path && *page->template_path) unlink(page->template_path);
    if (page->browse_template_path && *page->browse_template_path)
        unlink(page->browse_template_path);
    if (page->browse_thumbnail_template_path && *page->browse_thumbnail_template_path)
        unlink(page->browse_thumbnail_template_path);
}

static void set_status(App *app, const char *message)
{
    gtk_label_set_text(GTK_LABEL(app->status), message ? message : "");
}

static LoadProgress *load_progress_new(void)
{
    LoadProgress *progress = g_new0(LoadProgress, 1);
    g_mutex_init(&progress->lock);
    progress->references = 1;
    return progress;
}

static LoadProgress *load_progress_ref(LoadProgress *progress)
{
    if (progress) g_atomic_int_inc(&progress->references);
    return progress;
}

static void load_progress_unref(LoadProgress *progress)
{
    if (!progress || !g_atomic_int_dec_and_test(&progress->references)) return;
    g_mutex_clear(&progress->lock);
    g_free(progress);
}

static void load_progress_set(LoadProgress *progress, int percent, const char *phase)
{
    if (!progress) return;
    g_mutex_lock(&progress->lock);
    progress->percent = percent;
    g_strlcpy(progress->phase, phase ? phase : "", sizeof progress->phase);
    g_mutex_unlock(&progress->lock);
}

static void load_progress_get(LoadProgress *progress, int *percent, char *phase, size_t size)
{
    *percent = 0;
    if (size) *phase = '\0';
    if (!progress) return;
    g_mutex_lock(&progress->lock);
    *percent = progress->percent;
    g_strlcpy(phase, progress->phase, size);
    g_mutex_unlock(&progress->lock);
}

/* What the reader is told while it waits. The phase is the part the engine
   actually measures, so it leads; the percentage follows it. */
static char *loading_message(int percent, const char *phase)
{
    const char *doing = "Loading";
    if (d_eq(phase, "fetch")) doing = "Fetching the page";
    else if (d_eq(phase, "scripts")) doing = "Running the page's scripts";
    else if (d_eq(phase, "extract")) doing = "Reading the page";
    else if (d_eq(phase, "render")) doing = "Laying out the page";
    else if (d_eq(phase, "done")) doing = "Finishing";
    if (percent <= 0) return g_strdup_printf("%s\xe2\x80\xa6", doing);
    return g_strdup_printf("%s\xe2\x80\xa6 %d%%", doing, percent);
}

static gboolean poll_load_progress(gpointer opaque)
{
    App *app = opaque;
    if (app->closing || !app->loading || !app->progress) {
        app->progress_source = 0;
        return G_SOURCE_REMOVE;
    }
    int percent = 0;
    char phase[16];
    load_progress_get(app->progress, &percent, phase, sizeof phase);
    char *message = loading_message(percent, phase);
    set_status(app, message);
    g_free(message);
    return G_SOURCE_CONTINUE;
}

/* The spinner says the run is alive even while the percentage is standing
   still, which it does whenever a phase cannot measure itself -- a server
   that declares no length, a page whose scripts are simply thinking. */
static void start_load_feedback(App *app)
{
    if (app->spinner) {
        gtk_widget_show(app->spinner);
        gtk_spinner_start(GTK_SPINNER(app->spinner));
    }
    if (!app->progress_source)
        app->progress_source = g_timeout_add(PROGRESS_POLL_MS, poll_load_progress, app);
}

static void stop_load_feedback(App *app)
{
    if (app->progress_source) {
        g_source_remove(app->progress_source);
        app->progress_source = 0;
    }
    if (app->spinner) {
        gtk_spinner_stop(GTK_SPINNER(app->spinner));
        gtk_widget_hide(app->spinner);
    }
    load_progress_unref(app->progress);
    app->progress = NULL;
}

static const char *active_theme_id(const App *app)
{
    if (!app) return d_theme_default()->id;
    for (size_t i = 0; i < sizeof(app->theme_items) / sizeof(app->theme_items[0]); ++i) {
        if (app->theme_items[i] &&
            gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(app->theme_items[i]))) {
            const char *theme = g_object_get_data(G_OBJECT(app->theme_items[i]),
                                                  "distill-theme-id");
            if (theme && *theme) return theme;
        }
    }
    return d_theme_default()->id;
}

static void select_theme_id(App *app, const char *theme)
{
    if (!app) return;
    app->updating_theme = true;
    for (size_t i = 0; i < sizeof(app->theme_items) / sizeof(app->theme_items[0]); ++i) {
        const char *item_theme = app->theme_items[i]
                                     ? g_object_get_data(G_OBJECT(app->theme_items[i]),
                                                         "distill-theme-id")
                                     : NULL;
        if (item_theme && strcmp(item_theme, theme ? theme : d_theme_default()->id) == 0)
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->theme_items[i]), TRUE);
    }
    app->updating_theme = false;
}

static int active_zoom(const App *app)
{
    if (!app) return ZOOM_DEFAULT;
    for (int i = 0; i < ZOOM_LEVEL_COUNT; ++i) {
        if (app->zoom_items[i] &&
            gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(app->zoom_items[i])))
            return zoom_levels[i];
    }
    return ZOOM_DEFAULT;
}

static void select_zoom(App *app, int zoom)
{
    if (!app) return;
    int index = zoom_level_index(zoom);
    if (index < 0) index = zoom_level_index(ZOOM_DEFAULT);
    if (index < 0 || !app->zoom_items[index]) return;
    app->updating_zoom = true;
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->zoom_items[index]), TRUE);
    app->updating_zoom = false;
}

static DReaderWidth active_reader_width(const App *app)
{
    if (!app) return D_READER_WIDTH_STANDARD;
    for (int i = 0; i < D_READER_WIDTH_COUNT; ++i) {
        if (app->width_items[i] &&
            gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(app->width_items[i])))
            return (DReaderWidth)GPOINTER_TO_INT(g_object_get_data(
                G_OBJECT(app->width_items[i]), "distill-reader-width"));
    }
    return D_READER_WIDTH_STANDARD;
}

static void select_reader_width(App *app, DReaderWidth width)
{
    if (!app) return;
    if (width < D_READER_WIDTH_STANDARD || width >= D_READER_WIDTH_COUNT)
        width = D_READER_WIDTH_STANDARD;
    app->updating_width = true;
    for (int i = 0; i < D_READER_WIDTH_COUNT; ++i) {
        if (!app->width_items[i]) continue;
        int item_width = GPOINTER_TO_INT(g_object_get_data(
            G_OBJECT(app->width_items[i]), "distill-reader-width"));
        if (item_width == (int)width)
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->width_items[i]), TRUE);
    }
    app->updating_width = false;
}

static DViewMode active_view_mode(const App *app)
{
    if (!app) return D_VIEW_READER;
    for (int i = 0; i < 3; ++i)
        if (app->view_mode_items[i] &&
            gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(app->view_mode_items[i])))
            return (DViewMode)GPOINTER_TO_INT(g_object_get_data(
                G_OBJECT(app->view_mode_items[i]), "distill-view-mode"));
    return D_VIEW_READER;
}

static void select_view_mode(App *app, DViewMode mode)
{
    if (!app) return;
    app->updating_view_mode = true;
    for (int i = 0; i < 3; ++i) {
        if (!app->view_mode_items[i]) continue;
        int item_mode = GPOINTER_TO_INT(g_object_get_data(
            G_OBJECT(app->view_mode_items[i]), "distill-view-mode"));
        if (item_mode == (int)mode)
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->view_mode_items[i]), TRUE);
    }
    app->updating_view_mode = false;
    if (app->thumbnail_size_item)
        gtk_widget_set_sensitive(app->thumbnail_size_item, mode == D_VIEW_BROWSE_THUMBNAILS);
}

static DThumbnailSize active_thumbnail_size(const App *app)
{
    if (!app) return D_THUMBNAIL_MEDIUM;
    for (int i = 0; i < 3; ++i)
        if (app->thumbnail_size_items[i] &&
            gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(app->thumbnail_size_items[i])))
            return (DThumbnailSize)GPOINTER_TO_INT(g_object_get_data(
                G_OBJECT(app->thumbnail_size_items[i]), "distill-thumbnail-size"));
    return D_THUMBNAIL_MEDIUM;
}

static void select_thumbnail_size(App *app, DThumbnailSize size)
{
    if (!app) return;
    app->updating_thumbnail_size = true;
    for (int i = 0; i < 3; ++i) {
        if (!app->thumbnail_size_items[i]) continue;
        int item_size = GPOINTER_TO_INT(g_object_get_data(
            G_OBJECT(app->thumbnail_size_items[i]), "distill-thumbnail-size"));
        if (item_size == (int)size)
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->thumbnail_size_items[i]), TRUE);
    }
    app->updating_thumbnail_size = false;
}

/* The width to draw at now: what the window offers, held inside the span. */
static int reader_page_width(const App *app)
{
    DReaderWidth width = active_reader_width(app);
    if (!app) return d_reader_width_page_px(width);
    int available = d_reader_width_page_px(width);
    if (app->horizontal_adjustment) {
        double size = gtk_adjustment_get_page_size(app->horizontal_adjustment);
        if (size > 1.0) available = (int)size;
    }
    return clamp_page_width(available, active_zoom(app), width);
}

static void set_surface_size(App *app, int width, int height)
{
    if (!app) return;
    if (app->drawing_area) gtk_widget_set_size_request(app->drawing_area, width, height);
    if (app->event_box) gtk_widget_set_size_request(app->event_box, width, height);
    if (app->form_layer) gtk_widget_set_size_request(app->form_layer, width, height);
    app->page_width = width;
    app->page_height = height;
}

static bool valid_theme_id(const char *theme)
{
    return d_theme_valid(theme);
}

/* Native controls are the one part of the reader GTK draws, so the zoom the
   template was laid out at has to be told to them separately or a zoomed page
   shows large type inside default-sized fields. */
static void update_form_style(App *app, const char *theme, int zoom)
{
    if (!app || !app->window) return;
    if (!app->form_css_provider) {
        app->form_css_provider = gtk_css_provider_new();
        GdkScreen *screen = gtk_widget_get_screen(app->window);
        if (screen)
            gtk_style_context_add_provider_for_screen(
                screen, GTK_STYLE_PROVIDER(app->form_css_provider),
                GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }

    const DTheme *palette = d_theme_get(theme);
    const char *entry_text = palette->entry_text;
    const char *entry_background = palette->entry_background;
    const char *border = palette->field_border;
    const char *focus_border = palette->focus_border;
    const char *button_text = palette->button_text;
    const char *button_background = palette->button_background;
    const char *button_border = palette->button_border;
    const char *button_hover = palette->button_hover;

    if (!valid_zoom(zoom)) zoom = ZOOM_DEFAULT;

    /* A percentage rather than a pixel size: the control's text is scaled
       from whatever the desktop's font is, so zoom moves it without
       overriding a font size the user chose outside this window. */
    char *css = g_strdup_printf(
        /* The page no longer fills the window, so the space either side of it
           is the scrolled window's own background rather than something the
           reader surface painted. It is the desk the page lies on and stays
           the same dark whatever the reader theme, as it was when the surface
           drew it. */
        ".distill-desk,.distill-desk viewport{background-color:#1a1c1f;}"
        ".distill-form-entry,.distill-form-textarea,.distill-form-select,"
        ".distill-form-choice,.distill-form-button{font-size:%d%%;}"
        ".distill-form-entry{color:%s;background-color:%s;background-image:none;"
        "min-height:0;border:1px solid %s;border-radius:3px;padding:2px 6px;}"
        ".distill-form-entry:focus{border-color:%s;}"
        ".distill-form-textarea,.distill-form-select{color:%s;background-color:%s;"
        "background-image:none;border:1px solid %s;border-radius:3px;}"
        ".distill-form-textarea text{color:%s;background-color:%s;}"
        /* Checkbox and radio boxes are placed using the layout's exact inline
           rectangle. Remove GTK's theme padding so their indicator starts at
           that rectangle rather than being inset from the label's left edge. */
        ".distill-form-choice{color:%s;padding:0;margin:0;min-width:0;min-height:0;}"
        ".distill-form-choice check{margin:0;padding:0;min-width:0;min-height:0;}"
        ".distill-form-button{color:%s;background-color:%s;background-image:none;"
        "border:1px solid %s;border-radius:3px;padding:6px 12px;}"
        ".distill-form-button:hover{background-color:%s;}",
        zoom,
        entry_text, entry_background, border, focus_border,
        entry_text, entry_background, border, entry_text, entry_background, entry_text,
        button_text, button_background, button_border, button_hover);
    GError *error = NULL;
    gtk_css_provider_load_from_data(app->form_css_provider, css, -1, &error);
    if (error) {
        g_warning("forms: unable to apply theme: %s", error->message);
        g_error_free(error);
    }
    g_free(css);
}

/* Where the welcome page is: an override for a reader who wants their own,
   the data directory's copy otherwise (datadir.h). */
static char *welcome_page_path(void)
{
    const char *configured = getenv("DISTILL_WELCOME_PAGE");
    if (configured && *configured && access(configured, R_OK) == 0)
        return g_strdup(configured);
    char *installed = d_data_path("welcome.html", NULL);
    char *path = installed ? g_strdup(installed) : NULL;
    free(installed);
    return path;
}

static char *browser_settings_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "distill", "settings.ini", NULL);
}

/* One file holds every browser preference, so writing one of them loads what
   is there, changes the one key and writes the file back whole. Building a
   fresh key file per setting would silently drop the others. */
static GKeyFile *load_browser_settings(void)
{
    char *path = browser_settings_path();
    GKeyFile *settings = g_key_file_new();
    GError *error = NULL;
    if (!g_key_file_load_from_file(settings, path, G_KEY_FILE_NONE, &error) && error)
        g_error_free(error);
    g_free(path);
    return settings;
}

static void save_browser_settings(GKeyFile *settings)
{
    char *directory = g_build_filename(g_get_user_config_dir(), "distill", NULL);
    if (g_mkdir_with_parents(directory, 0700) != 0) {
        g_warning("settings: unable to create %s: %s", directory, g_strerror(errno));
        g_free(directory);
        return;
    }
    char *path = g_build_filename(directory, "settings.ini", NULL);
    GError *error = NULL;
    gsize length = 0;
    gchar *data = g_key_file_to_data(settings, &length, &error);
    if (!data || !g_file_set_contents(path, data, (gssize)length, &error))
        g_warning("settings: unable to save %s: %s", path,
                  error ? error->message : "unknown error");
    if (error) g_error_free(error);
    g_free(data);
    g_free(path);
    g_free(directory);
}

static char *load_saved_theme(void)
{
    GKeyFile *settings = load_browser_settings();
    char *theme = g_key_file_get_string(settings, "browser", "theme", NULL);
    if (!valid_theme_id(theme)) {
        g_free(theme);
        theme = g_strdup(d_theme_default()->id);
    }
    g_key_file_free(settings);
    return theme;
}

static int load_saved_zoom(void)
{
    GKeyFile *settings = load_browser_settings();
    GError *error = NULL;
    int zoom = (int)g_key_file_get_integer(settings, "browser", "zoom", &error);
    if (error) {
        g_error_free(error);
        zoom = ZOOM_DEFAULT;
    }
    if (!valid_zoom(zoom)) zoom = ZOOM_DEFAULT;
    g_key_file_free(settings);
    return zoom;
}

static DViewMode load_saved_view_mode(void)
{
    GKeyFile *settings = load_browser_settings();
    char *value = g_key_file_get_string(settings, "browser", "view-mode", NULL);
    DViewMode mode = d_view_mode_parse(value, D_VIEW_READER);
    g_free(value);
    g_key_file_free(settings);
    return mode;
}

static DThumbnailSize load_saved_thumbnail_size(void)
{
    GKeyFile *settings = load_browser_settings();
    char *value = g_key_file_get_string(settings, "browser", "thumbnail-size", NULL);
    DThumbnailSize size = d_thumbnail_size_parse(value, D_THUMBNAIL_MEDIUM);
    g_free(value);
    g_key_file_free(settings);
    return size;
}

static DReaderWidth load_saved_reader_width(void)
{
    GKeyFile *settings = load_browser_settings();
    char *value = g_key_file_get_string(settings, "browser", "width", NULL);
    DReaderWidth width = d_reader_width_parse(value, D_READER_WIDTH_STANDARD);
    g_free(value);
    g_key_file_free(settings);
    return width;
}

static void save_view_mode(DViewMode mode)
{
    GKeyFile *settings = load_browser_settings();
    g_key_file_set_string(settings, "browser", "view-mode", d_view_mode_name(mode));
    save_browser_settings(settings);
    g_key_file_free(settings);
}

static void save_thumbnail_size(DThumbnailSize size)
{
    GKeyFile *settings = load_browser_settings();
    g_key_file_set_string(settings, "browser", "thumbnail-size", d_thumbnail_size_name(size));
    save_browser_settings(settings);
    g_key_file_free(settings);
}

static void save_reader_width(DReaderWidth width)
{
    GKeyFile *settings = load_browser_settings();
    g_key_file_set_string(settings, "browser", "width", d_reader_width_name(width));
    save_browser_settings(settings);
    g_key_file_free(settings);
}

static bool load_private_session_setting(void)
{
    GKeyFile *settings = load_browser_settings();
    char *value = g_key_file_get_string(settings, "browser", "private-session", NULL);
    g_key_file_free(settings);
    bool enabled = value && (g_ascii_strcasecmp(value, "true") == 0 ||
                             g_ascii_strcasecmp(value, "yes") == 0 ||
                             g_ascii_strcasecmp(value, "on") == 0 || strcmp(value, "1") == 0);
    g_free(value);
    return enabled;
}

static void save_private_session_setting(bool enabled)
{
    GKeyFile *settings = load_browser_settings();
    g_key_file_set_string(settings, "browser", "private-session", enabled ? "true" : "false");
    save_browser_settings(settings);
    g_key_file_free(settings);
}

static void save_theme(const char *theme)
{
    if (!valid_theme_id(theme)) return;
    GKeyFile *settings = load_browser_settings();
    g_key_file_set_string(settings, "browser", "theme", theme);
    save_browser_settings(settings);
    g_key_file_free(settings);
}

static char *load_saved_start_page(void)
{
    GKeyFile *settings = load_browser_settings();
    char *value = g_key_file_get_string(settings, "browser", "start-page", NULL);
    g_key_file_free(settings);
    if (!value || !*value) {
        g_free(value);
        return g_strdup(START_PAGE_WELCOME);
    }
    return value;
}

static void save_start_page(const char *value)
{
    if (!value || !*value) return;
    GKeyFile *settings = load_browser_settings();
    g_key_file_set_string(settings, "browser", "start-page", value);
    save_browser_settings(settings);
    g_key_file_free(settings);
}

/* The address a setting stands for, or NULL for an empty reader. The welcome
   page is a file like any other: it goes through the same fetch, extraction
   and reader template as anything else, which is both less code and a fair
   demonstration of what the browser does. Anything that is neither of the two
   names is an address the reader chose, and a welcome page that is not on disk
   leaves an empty reader rather than a failed load. */
static char *start_page_for_setting(const char *value, const char *welcome_path)
{
    if (!value || !*value || strcmp(value, START_PAGE_BLANK) == 0) return NULL;
    if (strcmp(value, START_PAGE_WELCOME) == 0)
        return welcome_path && *welcome_path ? g_strconcat("file://", welcome_path, NULL)
                                             : NULL;
    return g_strdup(value);
}

static char *start_page_url(void)
{
    char *value = load_saved_start_page();
    char *path = welcome_page_path();
    char *url = start_page_for_setting(value, path);
    g_free(path);
    g_free(value);
    return url;
}

static void save_zoom(int zoom)
{
    if (!valid_zoom(zoom)) return;
    GKeyFile *settings = load_browser_settings();
    g_key_file_set_integer(settings, "browser", "zoom", zoom);
    save_browser_settings(settings);
    g_key_file_free(settings);
}

/* Rebuilding the reader document resets the adjustment while GTK lays out
   the new child. Restore the reader position from an idle callback, after the
   child has its real height, so the adjustment can accept the old offset. */
static gboolean restore_reader_scroll(gpointer opaque)
{
    App *app = opaque;
    app->restore_scroll_source = 0;
    if (!app->closing && !app->viewer_active && app->vertical_adjustment)
        gtk_adjustment_set_value(app->vertical_adjustment, app->reader_scroll_y);
    return G_SOURCE_REMOVE;
}

static void scroll_value_changed(GtkAdjustment *adjustment, gpointer opaque);

/* Give the page the keys without letting it move under the reader.
   The event box covers the whole document, so a scrolled window asked to
   bring the newly focused child into view scrolls to its top edge, which
   threw the reader back to the start of the page. It happened on the first
   click only -- after that the box already holds the focus and the grab is
   skipped -- and so looked like nothing at all on a page short enough to
   have no scroll offset to lose.

   GTK does that scrolling synchronously inside grab_focus, so the offset can
   simply be put back. The repaint is held off across the whole operation
   rather than undone afterwards: the view never actually changes, and
   rendering the top of the document in between only produces a flicker. */
static void grab_page_focus(App *app)
{
    if (!app || !app->event_box) return;
    if (!app->vertical_adjustment || app->viewer_active) {
        gtk_widget_grab_focus(app->event_box);
        return;
    }
    double offset = gtk_adjustment_get_value(app->vertical_adjustment);
    double across = app->horizontal_adjustment
                    ? gtk_adjustment_get_value(app->horizontal_adjustment) : 0;
    g_signal_handlers_block_by_func(app->vertical_adjustment, scroll_value_changed, app);
    gtk_widget_grab_focus(app->event_box);
    if (gtk_adjustment_get_value(app->vertical_adjustment) != offset)
        gtk_adjustment_set_value(app->vertical_adjustment, offset);
    if (app->horizontal_adjustment &&
        gtk_adjustment_get_value(app->horizontal_adjustment) != across)
        gtk_adjustment_set_value(app->horizontal_adjustment, across);
    g_signal_handlers_unblock_by_func(app->vertical_adjustment, scroll_value_changed, app);
}

static void cancel_reader_scroll_restore(App *app)
{
    if (!app->restore_scroll_source) return;
    g_source_remove(app->restore_scroll_source);
    app->restore_scroll_source = 0;
}

static void schedule_reader_scroll_restore(App *app)
{
    cancel_reader_scroll_restore(app);
    app->restore_scroll_source = g_idle_add(restore_reader_scroll, app);
}

static bool has_scheme(const char *uri, const char *scheme)
{
    size_t length = strlen(scheme);
    return strncasecmp(uri ? uri : "", scheme, length) == 0 && uri[length] == ':';
}

static bool page_uri_allowed(const char *uri)
{
    return d_page_uri_allowed(uri);
}

/* The search engine and its reasoning live in address.h. */

static bool external_uri_allowed(const char *uri)
{
    return d_external_uri_allowed(uri);
}

/* DuckDuckGo hands out result links as /l/?uddg=<target>, and that redirect
   does not resolve here -- it answers 400 without its token and yields nothing
   with it. The destination is in the link already, so read it rather than
   following the wrapper, otherwise every search result is a dead end. */
static char *unwrap_redirect(const char *uri)
{
    return d_address_unwrap_redirect(uri);
}

static char *engine_path(void)
{
    const char *configured = getenv("DISTILL_ENGINE");
    if (configured && *configured && access(configured, X_OK) == 0) return g_strdup(configured);
    /* Beside this program: the build tree and an install both put it there. */

    char *executable = d_proc_executable_directory();
    if (executable) {
        char *candidate = g_build_filename(executable, "distill", NULL);
        g_free(executable);
        if (access(candidate, X_OK) == 0) return candidate;
        g_free(candidate);
    }
    return g_strdup("distill");
}

static char *temporary_path(const char *prefix)
{
    GError *error = NULL;
    char *path = NULL;
    int descriptor = g_file_open_tmp(prefix, &path, &error);
    if (descriptor >= 0) {
        close(descriptor);
        unlink(path);
        return path;
    }
    if (error) {
        g_warning("temporary file: %s", error->message);
        g_error_free(error);
    }
    return NULL;
}

static void free_load_request(LoadRequest *request)
{
    if (!request) return;
    g_free(request->url);
    g_free(request->method);
    if (request->data) {
        if (request->data_length) memset(request->data, 0, request->data_length);
        g_free(request->data);
    }
    g_free(request->content_type);
    g_free(request->auth_user);
    if (request->auth_password) {
        memset(request->auth_password, 0, strlen(request->auth_password));
        g_free(request->auth_password);
    }
    g_free(request->theme);
    load_progress_unref(request->progress);
    g_free(request);
}

static void free_load_result(LoadResult *result)
{
    if (!result) return;
    if (result->template_path) unlink(result->template_path);
    if (result->browse_template_path) unlink(result->browse_template_path);
    if (result->browse_thumbnail_template_path) unlink(result->browse_thumbnail_template_path);
    g_free(result->url);
    g_free(result->template_path);
    g_free(result->browse_template_path);
    g_free(result->browse_thumbnail_template_path);
    g_free(result->theme);
    g_free(result->error);
    g_free(result->navigate_url);
    g_free(result->auth_url);
    g_free(result->auth_host);
    g_free(result->auth_challenge);
    if (result->session) {
        d_nav_cancel(result->session);
        g_free(result->session);
    }
    g_free(result);
}

static void add_arg(GPtrArray *arguments, const char *value)
{
    g_ptr_array_add(arguments, g_strdup(value ? value : ""));
}

/* One cookie jar for the life of the window, shared by the live page engines,
   so a user who signs in is not signed out again by their next click. */
static char *session_file = NULL;
static char *storage_file = NULL;
static bool private_session = false;
static char *private_cookies_path = NULL;
static char *private_storage_path = NULL;

static char *private_temp_path(const char *template)
{
    GError *error = NULL;
    char *path = NULL;
    int descriptor = g_file_open_tmp(template, &path, &error);
    if (descriptor < 0) {
        if (error) g_error_free(error);
        g_free(path);
        return NULL;
    }
    close(descriptor);
    return path;
}

static void private_paths_release(void)
{
    if (private_cookies_path) {
        unlink(private_cookies_path);
        g_free(private_cookies_path);
        private_cookies_path = NULL;
    }
    if (private_storage_path) {
        unlink(private_storage_path);
        g_free(private_storage_path);
        private_storage_path = NULL;
    }
}

static void private_paths_init(void)
{
    if (!private_session) return;
    if (!private_cookies_path) private_cookies_path = private_temp_path("distill-gtk-cookies-XXXXXX");
    if (!private_storage_path) private_storage_path = private_temp_path("distill-gtk-storage-XXXXXX");
}

static const char *storage_file_path(void)
{
    if (private_session) { private_paths_init(); return private_storage_path; }
    if (!storage_file) storage_file = d_settings_storage_path();
    return storage_file;
}

static const char *session_file_path(void)
{
    if (private_session) { private_paths_init(); return private_cookies_path; }
    if (session_file) return session_file;
    session_file = d_settings_cookies_path();
    return session_file;
}

static void session_file_release(void)
{
    g_free(session_file);
    session_file = NULL;
}

static void refresh_profile_paths(void)
{
    session_file_release();
    g_free(storage_file);
    storage_file = NULL;
    private_paths_release();
    if (private_session) private_paths_init();
}

/* A submitted form may carry a password. Writing it to a private file keeps
   it out of the argument vector, which is readable from the process table and
   is the one place a credential must never appear. */
static char *write_private_body(const char *data)
{
    GError *error = NULL;
    char *path = NULL;
    int descriptor = g_file_open_tmp("distill-body-XXXXXX", &path, &error);
    if (descriptor < 0) {
        if (error) {
            g_warning("request body file: %s", error->message);
            g_error_free(error);
        }
        return NULL;
    }
    size_t length = strlen(data);
    bool ok = fchmod(descriptor, S_IRUSR | S_IWUSR) == 0;
    while (ok && length) {
        ssize_t written = write(descriptor, data, length);
        if (written <= 0) { ok = false; break; }
        data += written;
        length -= (size_t)written;
    }
    close(descriptor);
    if (!ok) {
        unlink(path);
        g_free(path);
        return NULL;
    }
    return path;
}

/* One record per line: "progress PERCENT PHASE" while the page is loading, and
   "location URL" once the engine knows where the page really came from.
   Anything else the engine puts on this pipe is ignored rather than guessed
   at. */
static void consume_progress(GString *pending, const char *bytes, size_t length,
                             LoadProgress *progress, char **location)
{
    g_string_append_len(pending, bytes, (gssize)length);
    char *start = pending->str;
    char *newline;
    while ((newline = strchr(start, '\n'))) {
        *newline = '\0';
        int percent = 0;
        char phase[16] = "";
        if (sscanf(start, "progress %d %15s", &percent, phase) == 2)
            load_progress_set(progress, percent, phase);
        else if (location && strncmp(start, "location ", 9) == 0 && start[9]) {
            g_free(*location);
            *location = g_strdup(start + 9);
        }
        start = newline + 1;
    }
    g_string_erase(pending, 0, (gssize)(start - pending->str));
}

static void app_end_session(App *app)
{
    if (!app) return;
    if (app->session_source) {
        g_source_remove(app->session_source);
        app->session_source = 0;
    }
    if (app->session) {
        DShellNav *session = app->session;
        app->session = NULL;
        d_nav_cancel(session);
        g_free(session);
    }
}

static void load_worker(GTask *task, gpointer source_object, gpointer task_data,
                        GCancellable *cancellable)
{
    (void)source_object;
    LoadRequest *request = task_data;
    LoadResult *result = g_new0(LoadResult, 1);
    result->url = g_strdup(request->url);
    result->theme = g_strdup(request->theme);
    result->zoom = request->zoom;
    result->reading_width = request->reading_width;
    result->view_mode = request->view_mode;
    result->thumbnail_size = request->thumbnail_size;
    result->serial = request->serial;
    result->replace_current = request->replace_current;
    char *engine = engine_path();
    DShellNav *nav = g_new0(DShellNav, 1);
    DNavOptions options = {
        .engine = engine ? engine : "distill",
        .theme = request->theme,
        .zoom = request->zoom,
        .reading_width = d_reader_width_column_px(request->reading_width),
        .thumbnail_size = request->view_mode == D_VIEW_BROWSE_THUMBNAILS
                              ? d_thumbnail_size_name(request->thumbnail_size) : NULL,
        .session_file = session_file_path(),
        .storage_file = storage_file_path(),
        .request_content_type = request->content_type && *request->content_type
                                    ? request->content_type : NULL,
        .request_body_length = request->data_length,
        .auth_user = request->auth_user && *request->auth_user ? request->auth_user : NULL,
        .auth_password = request->auth_password && *request->auth_password
                             ? request->auth_password : NULL,
        .width = request->width,
        .native_forms = true,
        .persistent = true,
    };
    char *error = NULL;
    const char *body = request->data && (request->data_length || *request->data)
                           ? request->data : NULL;
    bool started = d_nav_start(nav, &options,
                               request->url,
                               request->method && *request->method ? request->method : NULL,
                               body,
                               request->https_guessed,
                               request->replace_current ? D_NAV_RELOAD : D_NAV_NEW,
                               &error);
    if (!started) {
        result->error = error ? g_strdup(error) : g_strdup("unable to start the engine");
        free(error);
        g_free(nav);
    } else {
        DNavOutcome outcome = D_NAV_RUNNING;
        while (!g_cancellable_is_cancelled(cancellable)) {
            int handles[2];
            size_t count = d_nav_handles(nav, handles, 2);
            DPollItem items[2];
            for (size_t i = 0; i < count; ++i)
                items[i] = (DPollItem){handles[i], false};
            d_poll(items, count, 100);
            outcome = d_nav_service(nav);
            load_progress_set(request->progress, nav->percent, nav->phase);
            if (outcome == D_NAV_NAVIGATE &&
                d_nav_navigation_policy(nav) != D_NAV_POLICY_SAME) {
                g_free(result->navigate_url);
                result->navigate_url = g_strdup(d_nav_navigation_url(nav));
                result->navigate_replace = d_nav_navigation_kind(nav) == D_NAV_RELOAD;
                result->navigate_policy = d_nav_navigation_policy(nav);
                outcome = D_NAV_RUNNING;
            }
            if (outcome != D_NAV_RUNNING) break;
        }
        if (g_cancellable_is_cancelled(cancellable)) {
            d_nav_cancel(nav);
            result->error = g_strdup("cancelled");
            g_free(nav);
        } else if (outcome == D_NAV_NAVIGATE) {
            result->ok = true;
            result->navigate_url = g_strdup(d_nav_navigation_url(nav));
            result->navigate_replace = d_nav_navigation_kind(nav) == D_NAV_RELOAD;
            result->navigate_policy = d_nav_navigation_policy(nav);
            d_nav_cancel(nav);
            g_free(nav);
        } else if (outcome == D_NAV_HISTORY) {
            result->ok = true;
            result->history_steps = d_nav_history_steps(nav);
            d_nav_cancel(nav);
            g_free(nav);
        } else if (outcome == D_NAV_AUTH_REQUIRED) {
            result->ok = true;
            result->auth_url = g_strdup(d_nav_final_url(nav));
            result->auth_host = g_strdup(d_nav_auth_host(nav) ? d_nav_auth_host(nav) : "");
            result->auth_challenge = g_strdup(d_nav_auth_challenge(nav)
                                                  ? d_nav_auth_challenge(nav) : "");
            result->auth_replace = request->replace_current;
            d_nav_cleanup(nav);
            g_free(nav);
        } else if (outcome == D_NAV_LOADED || outcome == D_NAV_CHALLENGE) {
            result->ok = true;
            result->challenge = outcome == D_NAV_CHALLENGE;
            const char *final_url = d_nav_final_url(nav);
            if (final_url && *final_url && page_uri_allowed(final_url)) {
                g_free(result->url);
                result->url = g_strdup(final_url);
            }
            result->template_path = d_nav_take_template(nav);
            result->browse_template_path = d_nav_take_browse_template(nav);
            result->browse_thumbnail_template_path =
                d_nav_take_browse_thumbnail_template(nav);
            if (outcome == D_NAV_CHALLENGE) {
                d_nav_cancel(nav);
                g_free(nav);
            } else {
                result->session = nav;
            }
        } else {
            char *why = d_nav_failure(nav);
            result->error = why ? g_strdup(why) : g_strdup("engine failed");
            free(why);
            d_nav_cleanup(nav);
            g_free(nav);
        }
    }
    g_free(engine);
    g_task_return_pointer(task, result, (GDestroyNotify)free_load_result);
}

static void clear_controls(App *app)
{
    if (app->form_layer) {
        GList *children = gtk_container_get_children(GTK_CONTAINER(app->form_layer));
        for (GList *item = children; item; item = item->next)
            gtk_widget_destroy(GTK_WIDGET(item->data));
        g_list_free(children);
    }
    g_free(app->form_boxes);
    app->form_boxes = NULL;
    app->form_count = 0;
    g_free(app->controls);
    app->controls = NULL;
    app->control_count = 0;
    g_free(app->link_boxes);
    app->link_boxes = NULL;
    app->link_count = 0;
}

static int section_y_for_id(const App *app, const char *id)
{
    if (!app || !app->document || !id) return -1;
    size_t prefix_length = strlen(SECTION_SCHEME);
    for (size_t i = 0; i < app->link_count; ++i) {
        const char *href = app->link_boxes[i].href;
        if (strncmp(href, SECTION_SCHEME, prefix_length) == 0 &&
            strcmp(href + prefix_length, id) == 0)
            return app->link_boxes[i].y;
    }
    return -1;
}

static int section_y(const App *app, size_t index)
{
    if (!app || index >= PAGE_SECTION_COUNT || !app->document) return -1;
    if (index == PAGE_SECTION_TOP) return 0;
    return section_y_for_id(app, page_sections[index].id);
}

static void update_section_menu(App *app)
{
    if (!app) return;
    for (size_t i = 0; i < PAGE_SECTION_COUNT; ++i) {
        if (app->section_items[i]) {
            bool available = !app->viewer_active && section_y(app, i) >= 0;
            gtk_widget_set_sensitive(app->section_items[i], available);
        }
    }
    if (app->section_button)
        gtk_widget_set_tooltip_text(app->section_button, "Page sections · Alt+0–6");
}

static void jump_to_section(App *app, size_t index)
{
    if (!app || index >= PAGE_SECTION_COUNT || app->viewer_active || app->loading) return;
    int y = section_y(app, index);
    if (y < 0) {
        set_status(app, "That section is not available on this page");
        return;
    }
    if (app->vertical_adjustment)
        gtk_adjustment_set_value(app->vertical_adjustment, y);
    set_status(app, page_sections[index].label);
}

static void section_item_activate(GtkMenuItem *item, gpointer opaque)
{
    App *app = opaque;
    int index = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "distill-section-index"));
    if (index >= 0 && index < PAGE_SECTION_COUNT)
        jump_to_section(app, (size_t)index);
}

static int section_index_for_key(guint keyval)
{
    for (size_t i = 0; i < PAGE_SECTION_COUNT; ++i)
        if (page_sections[i].keyval == keyval) return (int)i;
    return -1;
}

static int section_index_for_id(const char *id)
{
    if (!id) return -1;
    for (size_t i = 0; i < PAGE_SECTION_COUNT; ++i)
        if (strcmp(page_sections[i].id, id) == 0) return (int)i;
    return -1;
}

/* Collected when the reader first reaches for text, not when the page is
   built: scrolling through a page nobody selects should not pay for a pass
   over every line of it. */
static void ensure_text_boxes(App *app)
{
    if (app->text_collected || !app->document) return;
    app->text_collected = true;
    app->text_count = d_page_text_runs(app->document, &app->text_boxes);
}

static void find_update(App *app, bool first)
{
    g_free(app->find_matches);
    app->find_matches = NULL;
    app->find_count = app->find_current = 0;
    ensure_text_boxes(app);
    const char *query = gtk_entry_get_text(GTK_ENTRY(app->find_entry));
    app->find_count = d_text_find_matches(app->text_boxes, app->text_count, query, NULL, 0);
    if (app->find_count) {
        app->find_matches = g_new(DTextMatch, app->find_count);
        d_text_find_matches(app->text_boxes, app->text_count, query,
                            app->find_matches, app->find_count);
        if (!first && app->find_current < app->find_count) {
            /* Preserve the current result while live typing only when possible. */
        } else app->find_current = 0;
        const DTextMatch *match = &app->find_matches[app->find_current];
        if (app->vertical_adjustment && match->run < app->text_count)
            gtk_adjustment_set_value(app->vertical_adjustment,
                                     app->text_boxes[match->run].y > 32
                                         ? app->text_boxes[match->run].y - 32 : 0);
        char status[48];
        snprintf(status, sizeof(status), "%zu of %zu", app->find_current + 1, app->find_count);
        gtk_label_set_text(GTK_LABEL(app->find_status), status);
    } else {
        app->find_current = 0;
        gtk_label_set_text(GTK_LABEL(app->find_status), *query ? "No matches" : "");
    }
    if (app->drawing_area) gtk_widget_queue_draw(app->drawing_area);
}

static void find_step(App *app, int direction)
{
    if (!app->find_count) { find_update(app, true); return; }
    if (direction < 0)
        app->find_current = app->find_current ? app->find_current - 1 : app->find_count - 1;
    else app->find_current = (app->find_current + 1) % app->find_count;
    const DTextMatch *match = &app->find_matches[app->find_current];
    if (app->vertical_adjustment && match->run < app->text_count)
        gtk_adjustment_set_value(app->vertical_adjustment,
                                 app->text_boxes[match->run].y > 32
                                     ? app->text_boxes[match->run].y - 32 : 0);
    char status[48];
    snprintf(status, sizeof(status), "%zu of %zu", app->find_current + 1, app->find_count);
    gtk_label_set_text(GTK_LABEL(app->find_status), status);
    gtk_widget_queue_draw(app->drawing_area);
}

static void find_entry_changed(GtkEditable *editable, gpointer opaque)
{
    (void)editable;
    find_update(opaque, true);
}

static void find_entry_activate(GtkEntry *entry, gpointer opaque)
{
    (void)entry;
    find_step(opaque, 1);
}

static void find_previous_clicked(GtkButton *button, gpointer opaque)
{
    (void)button;
    find_step(opaque, -1);
}

static void find_next_clicked(GtkButton *button, gpointer opaque)
{
    (void)button;
    find_step(opaque, 1);
}

static void find_close(App *app)
{
    gtk_widget_hide(app->find_bar);
    gtk_widget_grab_focus(app->event_box);
    g_clear_pointer(&app->find_matches, g_free);
    app->find_count = app->find_current = 0;
    gtk_widget_queue_draw(app->drawing_area);
}

static void find_open(App *app)
{
    gtk_widget_show(app->find_bar);
    gtk_widget_grab_focus(app->find_entry);
    gtk_editable_select_region(GTK_EDITABLE(app->find_entry), 0, -1);
    find_update(app, true);
}

static void clear_selection(App *app)
{
    if (!app->has_selection) return;
    app->has_selection = false;
    if (app->drawing_area) gtk_widget_queue_draw(app->drawing_area);
}

static void selection_range(const App *app, DTextPoint *start, DTextPoint *end)
{
    if (d_text_point_compare(app->selection_anchor, app->selection_focus) <= 0) {
        *start = app->selection_anchor;
        *end = app->selection_focus;
    } else {
        *start = app->selection_focus;
        *end = app->selection_anchor;
    }
}

static bool text_point_at(App *app, double x, double y, DTextPoint *point)
{
    ensure_text_boxes(app);
    if (!app->text_count) return false;
    size_t best = d_text_nearest_run(app->text_boxes, app->text_count, x, y);
    point->run = best;
    point->offset = d_page_text_offset_at(
        app->document, best, (int)(x - app->text_boxes[best].x));
    return true;
}

static size_t run_text_length(const App *app, size_t run)
{
    return run < app->text_count ? strlen(app->text_boxes[run].text) : 0;
}

static void select_word_at(App *app, DTextPoint point)
{
    d_text_word_range(app->text_boxes, point, &app->selection_anchor, &app->selection_focus);
    app->has_selection = true;
}

static void select_block_at(App *app, DTextPoint point)
{
    d_text_block_range(app->text_boxes, app->text_count, point, &app->selection_anchor, &app->selection_focus);
    app->has_selection = true;
}

static void select_all_text(App *app)
{
    ensure_text_boxes(app);
    if (!app->text_count) return;
    app->selection_anchor = (DTextPoint){0, 0};
    app->selection_focus = (DTextPoint){app->text_count - 1,
                                       run_text_length(app, app->text_count - 1)};
    app->has_selection = true;
    gtk_widget_queue_draw(app->drawing_area);
}

static char *selection_text(const App *app)
{
    if (!app->has_selection) return d_strdup("");
    return d_text_selection_copy(app->text_boxes, app->text_count, app->selection_anchor, app->selection_focus);
}

static void copy_selection(App *app, bool primary)
{
    char *text = selection_text(app);
    if (!text || !*text) {
        free(text);
        return;
    }
    GdkAtom target = primary ? GDK_SELECTION_PRIMARY : GDK_SELECTION_CLIPBOARD;
    gtk_clipboard_set_text(gtk_clipboard_get(target), text, -1);
    if (!primary) {
        long characters = g_utf8_strlen(text, -1);
        char *message = g_strdup_printf("Copied %ld characters", characters);
        set_status(app, message);
        g_free(message);
    }
    free(text);
}

/* The highlight is painted over the finished surface rather than into it: the
   text is already drawn, so a wash is what there is room for, and a drag costs
   a repaint of the band instead of a re-render of the page. The tint follows
   the theme, because the same wash cannot stay readable on a cream page and on
   a dark one. */
static void draw_selection(App *app, cairo_t *cairo)
{
    if (!app->has_selection || !app->text_count || !app->document) return;
    DTextPoint start, end;
    selection_range(app, &start, &end);
    if (d_text_point_compare(start, end) == 0) return;
    const DTheme *theme = d_theme_get(active_theme_id(app));
    cairo_set_source_rgba(cairo, theme->selection_red, theme->selection_green,
                          theme->selection_blue, theme->selection_alpha);
    for (size_t i = start.run; i <= end.run && i < app->text_count; ++i) {
        const DTextBox *box = &app->text_boxes[i];
        int from = 0;
        int to = box->width;
        if (i == start.run)
            from = d_page_text_x_at(app->document, i, start.offset);
        if (i == end.run)
            to = d_page_text_x_at(app->document, i, end.offset);
        if (to <= from) continue;
        cairo_rectangle(cairo, box->x + from, box->y, to - from, box->height);
    }
    cairo_fill(cairo);
}

static void draw_find_matches(App *app, cairo_t *cairo)
{
    if (!app->find_matches || !app->document || !app->text_boxes) return;
    for (size_t i = 0; i < app->find_count; ++i) {
        const DTextMatch *match = &app->find_matches[i];
        if (match->run >= app->text_count) continue;
        const DTextBox *box = &app->text_boxes[match->run];
        int from = d_page_text_x_at(app->document, match->run, match->start);
        int to = d_page_text_x_at(app->document, match->run, match->end);
        if (to <= from) continue;
        if (i == app->find_current) cairo_set_source_rgba(cairo, 1.0, 0.52, 0.12, 0.72);
        else cairo_set_source_rgba(cairo, 1.0, 0.82, 0.20, 0.48);
        cairo_rectangle(cairo, box->x + from, box->y, to - from, box->height);
        cairo_fill(cairo);
    }
}

static gboolean draw_page(GtkWidget *widget, cairo_t *cairo, gpointer opaque)
{
    App *app = opaque;
    GtkAllocation allocation;
    gtk_widget_get_allocation(widget, &allocation);
    cairo_set_source_rgb(cairo, 0.10, 0.11, 0.12);
    cairo_paint(cairo);
    if (app->surface && cairo_surface_status(app->surface) == CAIRO_STATUS_SUCCESS) {
        cairo_set_source_surface(cairo, app->surface, 0, app->surface_top);
        cairo_paint(cairo);
        draw_selection(app, cairo);
        draw_find_matches(app, cairo);
    } else {
        cairo_set_source_rgb(cairo, 0.82, 0.79, 0.73);
        cairo_select_font_face(cairo, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cairo, 20);
        cairo_move_to(cairo, 36, 54);
        cairo_show_text(cairo, "Type a URL above to start reading");
    }
    (void)allocation;
    return FALSE;
}

static int visible_scroll_y(const App *app)
{
    if (!app || !app->vertical_adjustment) return 0;
    double value = gtk_adjustment_get_value(app->vertical_adjustment);
    return value > 0.0 ? (int)value : 0;
}

/* The engine paints into its own pixels (render.h); GTK draws with Cairo, so
   the shell wraps those pixels in a Cairo surface of its own. The pixels are
   the document's: the wrapper is released before the document goes. */
static void remember_action_view(App *app)
{
    app->restore_action_view = true;
    app->reader_scroll_y = visible_scroll_y(app);
    app->restore_action_focus = false;
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(app->window));
    for (size_t i = 0; focus && i < app->control_count; ++i) {
        if (app->controls[i].widget == focus && app->controls[i].box.node[0]) {
            g_strlcpy(app->restore_action_node, app->controls[i].box.node,
                      sizeof app->restore_action_node);
            g_strlcpy(app->restore_action_kind, app->controls[i].box.action_kind,
                      sizeof app->restore_action_kind);
            app->restore_action_focus = true;
            break;
        }
    }
}

static void cancel_engine_resize(App *app)
{
    if (!app || !app->engine_resize_source) return;
    g_source_remove(app->engine_resize_source);
    app->engine_resize_source = 0;
}

static gboolean engine_resize_timeout(gpointer opaque)
{
    App *app = opaque;
    if (!app || app->closing || !app->session || !d_nav_is_live(app->session)) {
        app->engine_resize_source = 0;
        return G_SOURCE_REMOVE;
    }
    if (app->session->action_pending) return G_SOURCE_CONTINUE;
    app->engine_resize_source = 0;
    if (app->viewport_width <= 0 || app->viewport_height <= 0 ||
        (app->viewport_width == app->viewport_sent_width &&
         app->viewport_height == app->viewport_sent_height)) return G_SOURCE_REMOVE;
    remember_action_view(app);
    char *error = NULL;
    if (d_nav_resize(app->session, app->viewport_width, app->viewport_height, &error)) {
        app->viewport_sent_width = app->viewport_width;
        app->viewport_sent_height = app->viewport_height;
    } else {
        app->restore_action_view = false;
    }
    free(error);
    return G_SOURCE_REMOVE;
}

static gboolean window_size_allocate(GtkWidget *widget, GdkRectangle *allocation, gpointer opaque)
{
    (void)widget;
    App *app = opaque;
    if (allocation->width == app->viewport_width && allocation->height == app->viewport_height)
        return FALSE;
    app->viewport_width = allocation->width;
    app->viewport_height = allocation->height;
    if (!app->closing && app->session && d_nav_is_live(app->session)) {
        cancel_engine_resize(app);
        app->engine_resize_source = g_timeout_add(RELAYOUT_SETTLE_MS, engine_resize_timeout, app);
    }
    return FALSE;
}

static void release_surface(App *app)
{
    if (app->surface) cairo_surface_destroy(app->surface);
    app->surface = NULL;
}

static void wrap_document_pixels(App *app)
{
    release_surface(app);
    DRenderPixels pixels;
    if (!app->document || !d_page_pixels(app->document, &pixels)) return;
    if (pixels.stride != cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, pixels.width)) return;
    app->surface = cairo_image_surface_create_for_data((unsigned char *)pixels.data,
                                                       CAIRO_FORMAT_ARGB32, pixels.width,
                                                       pixels.height, pixels.stride);
}

static void render_visible_band(App *app)
{
    if (!app || !app->document) return;
    int scroll_y = visible_scroll_y(app);
    int top = scroll_y - RENDER_OVERSCAN;
    if (top < 0) top = 0;
    if (!d_page_paint(app->document, top)) return;
    app->surface_top = top;
    if (!app->surface) wrap_document_pixels(app);
    if (app->surface) cairo_surface_mark_dirty(app->surface);
    gtk_widget_queue_draw(app->drawing_area);
}

static void scroll_value_changed(GtkAdjustment *adjustment, gpointer opaque)
{
    (void)adjustment;
    render_visible_band(opaque);
}

static bool point_in_box(double x, double y, int box_x, int box_y, int width, int height)
{
    return x >= box_x && y >= box_y && x <= box_x + width && y <= box_y + height;
}

static void build_document(App *app, const char *template);
static void collect_page_media(App *app);
static void app_navigate(App *app, const char *uri, const char *method,
                         const char *data, const char *content_type,
                         bool replace_current, bool https_guessed);
static void app_navigate_body(App *app, const char *uri, const char *method,
                              const char *data, size_t data_length,
                              const char *content_type,
                              bool replace_current, bool https_guessed);
static void app_navigate_auth(App *app, const char *uri, const char *method,
                              const char *data, const char *content_type,
                              const char *auth_user, const char *auth_password,
                              bool replace_current, bool https_guessed);
static void gtk_auth_prompt(App *app, const char *url, const char *host,
                            const char *challenge, bool replace_current);
static void show_history_page(App *app);
/* One download mechanism serves both media actions. Audio fetches to a private
   temporary file and hands it to the decoder; a download fetches to the
   destination the reader chose. They differ in where the bytes land and what
   happens afterwards, so they share everything up to that point.

   Asynchronous, because the blocking fetch that serves a thumbnail is not
   usable for an episode: this one reports progress, can be cancelled, and
   renames into place only once the transfer has finished. */
/* The transfer itself is the shared one (media_transfer.h): the engine run
   with --fetch-media, heard through a descriptor. What is the desktop's own
   is what happens once it ends -- a status line, a player -- so that is all
   that is here. */
static void transport_sync(App *app);

static void media_transfer_cancel(App *app)
{
    if (!app->transfer) return;
    if (app->transfer_watch) g_source_remove(app->transfer_watch);
    app->transfer_watch = 0;
    d_media_transfer_cancel(app->transfer);
    app->transfer = NULL;
    gtk_widget_hide(app->transfer_row);
    set_status(app, "Transfer cancelled");
}

static gboolean media_transfer_ready(gint fd, GIOCondition condition, gpointer data)
{
    (void)fd; (void)condition;
    App *app = data;
    DMediaTransfer *transfer = app->transfer;
    if (!transfer) { app->transfer_watch = 0; return G_SOURCE_REMOVE; }
    DTransferState state = d_media_transfer_poll(transfer);
    if (state == D_TRANSFER_RUNNING) return G_SOURCE_CONTINUE;
    app->transfer = NULL;
    app->transfer_watch = 0;
    gtk_widget_hide(app->transfer_row);
    if (state == D_TRANSFER_FAILED) {
        char *message = g_strdup_printf("Could not fetch the media: %s",
                                        d_media_transfer_error(transfer));
        set_status(app, message);
        g_free(message);
    } else if (!app->transfer_play) {
        char *message = g_strdup_printf("Saved to %s", d_media_transfer_path(transfer));
        set_status(app, message);
        g_free(message);
    } else {
        if (app->audio_file) unlink(app->audio_file);
        g_free(app->audio_file);
        app->audio_file = g_strdup(d_media_transfer_path(transfer));
        if (!media_audio_open(app->audio_file, d_media_transfer_url(transfer))) {
            MediaAudioState audio;
            media_audio_snapshot(&audio);
            char *message = g_strdup_printf("Cannot play this file: %s",
                                            audio.error_message[0] ? audio.error_message
                                                                   : "no decoder accepted it");
            set_status(app, message);
            g_free(message);
        } else if (media_audio_play()) {
            gtk_widget_show(app->transport_row);
            set_status(app, "Playing");
        }
        transport_sync(app);
    }
    d_media_transfer_free(transfer);
    return G_SOURCE_REMOVE;
}

/* Fetch through the engine, which owns URL validation and the network. The
   shell never opens a socket of its own. */
static bool media_transfer_start(App *app, const char *url, const char *destination,
                                 bool play_when_done)
{
    if (app->transfer) media_transfer_cancel(app);
    char *engine = engine_path();
    char *error = NULL;
    /* Audio is going to a decoder, so the engine checks the bytes really are
       something this reader can decode. A download is going to disk as a copy
       of the source file, so it is not the engine's business what it holds. */
    DMediaTransfer *transfer = d_media_transfer_start(engine ? engine : "distill", url, destination,
                                                      play_when_done ? "audio" : "any", &error);
    g_free(engine);
    if (!transfer) {
        char *message = g_strdup_printf("Could not start the fetch: %s", error ? error : "unknown error");
        set_status(app, message);
        g_free(message);
        free(error);
        return false;
    }
    app->transfer = transfer;
    app->transfer_play = play_when_done;
    app->transfer_watch = g_unix_fd_add(d_media_transfer_fd(transfer),
                                        G_IO_IN | G_IO_HUP | G_IO_ERR,
                                        media_transfer_ready, app);
    gtk_label_set_text(GTK_LABEL(app->transfer_label),
                       play_when_done ? "Fetching audio\xe2\x80\xa6" : "Downloading\xe2\x80\xa6");
    gtk_widget_show(app->transfer_row);
    set_status(app, play_when_done ? "Fetching audio" : "Downloading");
    return true;
}

/* A safe initial name: what the URL's last path segment says, with anything
   that could steer a path stripped out. The reader picks the destination. */
static char *suggested_filename(const char *url)
{
    const char *tail = url ? strrchr(url, '/') : NULL;
    char *name = g_strdup(tail && tail[1] ? tail + 1 : "download");
    char *cut = strpbrk(name, "?#");
    if (cut) *cut = '\0';
    for (char *at = name; *at; ++at)
        if (*at == '/' || *at == '\\' || *at == ':') *at = '-';
    if (!*name || g_str_has_prefix(name, ".")) {
        char *safe = g_strdup_printf("download%s", name);
        g_free(name);
        name = safe;
    }
    return name;
}

static void media_download(App *app, const char *url)
{
    if (!external_uri_allowed(url)) {
        set_status(app, "Download blocked: unsupported URI scheme");
        return;
    }
    GtkWidget *chooser = gtk_file_chooser_dialog_new("Save media", GTK_WINDOW(app->window),
                                                     GTK_FILE_CHOOSER_ACTION_SAVE,
                                                     "Cancel", GTK_RESPONSE_CANCEL,
                                                     "Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(chooser), TRUE);
    char *name = suggested_filename(url);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(chooser), name);
    g_free(name);
    if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_ACCEPT) {
        char *destination = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        if (destination) media_transfer_start(app, url, destination, false);
        g_free(destination);
    }
    gtk_widget_destroy(chooser);
}

static void media_play(App *app, const char *url)
{
    if (!external_uri_allowed(url)) {
        set_status(app, "Playback blocked: unsupported URI scheme");
        return;
    }
    MediaAudioState state;
    media_audio_snapshot(&state);
    /* Asking for what is already loaded is a transport command, not a refetch. */
    if (state.phase != MEDIA_AUDIO_STOPPED && state.phase != MEDIA_AUDIO_ERROR &&
        strcmp(state.item, url) == 0) {
        if (state.phase == MEDIA_AUDIO_PLAYING) media_audio_pause();
        else media_audio_play();
        transport_sync(app);
        return;
    }
    media_audio_close();
    media_transfer_start(app, url, NULL, true);
}

/* The GTK transport is an adapter over the audio core, never its owner: it
   reads a snapshot on its own tick and sends commands back. The framebuffer
   and TUI shells will draw their own controls over the same API. */
static void append_clock(GString *out, double seconds)
{
    if (seconds < 0 || !(seconds == seconds)) seconds = 0;
    long total = (long)(seconds + 0.5);
    long hours = total / 3600, minutes = (total % 3600) / 60, rest = total % 60;
    if (hours) g_string_append_printf(out, "%ld:%02ld:%02ld", hours, minutes, rest);
    else g_string_append_printf(out, "%ld:%02ld", minutes, rest);
}

static void transport_sync(App *app)
{
    if (!app || !app->transport_row) return;
    MediaAudioState state;
    media_audio_snapshot(&state);
    bool live = state.phase != MEDIA_AUDIO_STOPPED || state.item[0] != '\0';
    if (!live) { gtk_widget_hide(app->transport_row); return; }
    gtk_button_set_label(GTK_BUTTON(app->transport_play),
                         state.phase == MEDIA_AUDIO_PLAYING ? "Pause" : "Play");
    GString *text = g_string_new(NULL);
    append_clock(text, state.position_seconds);
    if (state.duration_seconds > 0) {
        g_string_append(text, " / ");
        append_clock(text, state.duration_seconds);
    }
    if (state.phase == MEDIA_AUDIO_ERROR && state.error_message[0])
        g_string_append_printf(text, " \xe2\x80\x94 %s", state.error_message);
    gtk_label_set_text(GTK_LABEL(app->transport_time), text->str);
    g_string_free(text, TRUE);
    /* A drag owns the handle until it is released: writing the decoder's
       position back under the pointer is how a seek fights itself. */
    if (!app->transport_seeking) {
        double fraction = state.duration_seconds > 0
                          ? state.position_seconds / state.duration_seconds : 0;
        gtk_range_set_value(GTK_RANGE(app->transport_scale), fraction * 1000.0);
    }
    gtk_widget_set_sensitive(app->transport_scale, state.seekable);
    gtk_widget_show(app->transport_row);
}

static gboolean transport_tick(gpointer data)
{
    App *app = data;
    if (app->closing) return G_SOURCE_CONTINUE;
    transport_sync(app);
    return G_SOURCE_CONTINUE;
}

static void transport_play_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    MediaAudioState state;
    media_audio_snapshot(&state);
    if (state.phase == MEDIA_AUDIO_PLAYING) media_audio_pause();
    else media_audio_play();
    transport_sync(app);
}

static void transport_stop_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    media_audio_stop();
    transport_sync(app);
}

static gboolean transport_scale_press(GtkWidget *widget, GdkEventButton *event, gpointer data)
{
    (void)widget; (void)event;
    ((App *)data)->transport_seeking = true;
    return FALSE;
}

static gboolean transport_scale_release(GtkWidget *widget, GdkEventButton *event, gpointer data)
{
    (void)event;
    App *app = data;
    MediaAudioState state;
    media_audio_snapshot(&state);
    if (state.duration_seconds > 0) {
        double fraction = gtk_range_get_value(GTK_RANGE(widget)) / 1000.0;
        media_audio_seek(fraction * state.duration_seconds);
    }
    app->transport_seeking = false;
    transport_sync(app);
    return FALSE;
}

static void transport_volume_changed(GtkRange *range, gpointer data)
{
    (void)data;
    media_audio_set_volume((float)(gtk_range_get_value(range) / 100.0));
}

static void transport_cancel_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    media_transfer_cancel((App *)data);
}

static void set_clickable_cursor(GtkWidget *widget);

/* Built once and hidden until there is something to play. */
static GtkWidget *build_transport_row(App *app)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(row, 10);
    gtk_widget_set_margin_end(row, 10);
    app->transport_play = gtk_button_new_with_label("Play");
    set_clickable_cursor(app->transport_play);
    g_signal_connect(app->transport_play, "clicked", G_CALLBACK(transport_play_clicked), app);
    gtk_box_pack_start(GTK_BOX(row), app->transport_play, FALSE, FALSE, 0);
    app->transport_stop = gtk_button_new_with_label("Stop");
    set_clickable_cursor(app->transport_stop);
    g_signal_connect(app->transport_stop, "clicked", G_CALLBACK(transport_stop_clicked), app);
    gtk_box_pack_start(GTK_BOX(row), app->transport_stop, FALSE, FALSE, 0);
    app->transport_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1000, 1);
    gtk_scale_set_draw_value(GTK_SCALE(app->transport_scale), FALSE);
    gtk_widget_add_events(app->transport_scale, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK);
    g_signal_connect(app->transport_scale, "button-press-event",
                     G_CALLBACK(transport_scale_press), app);
    g_signal_connect(app->transport_scale, "button-release-event",
                     G_CALLBACK(transport_scale_release), app);
    gtk_box_pack_start(GTK_BOX(row), app->transport_scale, TRUE, TRUE, 0);
    app->transport_time = gtk_label_new("0:00");
    gtk_box_pack_start(GTK_BOX(row), app->transport_time, FALSE, FALSE, 0);
    GtkWidget *volume = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(volume), FALSE);
    gtk_range_set_value(GTK_RANGE(volume), 100);
    gtk_widget_set_size_request(volume, 90, -1);
    g_signal_connect(volume, "value-changed", G_CALLBACK(transport_volume_changed), app);
    gtk_box_pack_start(GTK_BOX(row), volume, FALSE, FALSE, 0);
    /* Show the children first: gtk_widget_show_all respects no-show-all, so
       setting that flag before this call leaves every child hidden and a
       later show() reveals an empty bar. */
    gtk_widget_show_all(row);
    gtk_widget_set_no_show_all(row, TRUE);
    gtk_widget_hide(row);
    return row;
}

static GtkWidget *build_transfer_row(App *app)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(row, 10);
    gtk_widget_set_margin_end(row, 10);
    app->transfer_label = gtk_label_new("Downloading\xe2\x80\xa6");
    gtk_widget_set_halign(app->transfer_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(row), app->transfer_label, TRUE, TRUE, 0);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    set_clickable_cursor(cancel);
    g_signal_connect(cancel, "clicked", G_CALLBACK(transport_cancel_clicked), app);
    gtk_box_pack_start(GTK_BOX(row), cancel, FALSE, FALSE, 0);
    /* Show the children first: gtk_widget_show_all respects no-show-all, so
       setting that flag before this call leaves every child hidden and a
       later show() reveals an empty bar. */
    gtk_widget_show_all(row);
    gtk_widget_set_no_show_all(row, TRUE);
    gtk_widget_hide(row);
    return row;
}

/* Playback belongs to the page it came from. Leaving that page releases the
   device and takes the fetched file with it -- an episode that keeps playing
   over the next article is a surprise, and a temporary file nobody will ask
   for again is litter. */
static void media_release(App *app)
{
    if (app->transfer) media_transfer_cancel(app);
    media_audio_close();
    if (app->audio_file) { unlink(app->audio_file); g_free(app->audio_file); app->audio_file = NULL; }
    if (app->transport_row) gtk_widget_hide(app->transport_row);
}

static void open_link(App *app, const char *uri);

/* Ask the laid-out document, not the collected boxes. Only block-level
   anchors have a placement, so a box list finds headlines that happen to fill
   their line and misses every link inside a sentence; the page layout knows
   and knows what is under the point either way. The boxes remain for keyboard
   navigation, which needs an ordered list rather than a point. */
static bool link_href_at(const App *app, double x, double y, char *href, size_t capacity)
{
    if (!app || !app->document) return false;
    return d_page_link_at(app->document, (int)x, (int)y,
                                             href, capacity) != 0;
}

static bool link_present_at(const App *app, double x, double y)
{
    char href[sizeof(((DLinkBox *)0)->href)];
    return link_href_at(app, x, y, href, sizeof(href));
}

/* An event arrives in the coordinate space of the widget it was delivered to.
   The scrolled child is allocated the whole document, so its events are
   already document coordinates; a widget allocated only the viewport is not.
   Deciding from the allocation rather than assuming removes a guess that was
   silently wrong for every click below the fold -- and right at the top of the
   page, where the scroll offset is zero and both readings agree. */
static double document_y_from(int content_height, int allocation_height,
                              int scroll, double y)
{
    if (content_height > 0 && allocation_height >= content_height) return y;
    return y + scroll;
}

static double document_y(const App *app, GtkWidget *widget, double y)
{
    if (!app || !widget) return y;
    int content = app->document
                      ? d_page_height(app->document) : 0;
    GtkAllocation allocation;
    gtk_widget_get_allocation(widget, &allocation);
    return document_y_from(content, allocation.height, visible_scroll_y(app), y);
}

static gboolean activate_link_at(App *app, double x, double y)
{
    char href[sizeof(((DLinkBox *)0)->href)];
    if (!link_href_at(app, x, y, href, sizeof(href))) return FALSE;
    open_link(app, href);
    return TRUE;
}

static void set_cursor_shape(GtkWidget *widget, GdkCursorType shape)
{
    GdkWindow *window = gtk_widget_get_window(widget);
    if (!window) return;
    GdkCursor *cursor = gdk_cursor_new_for_display(gdk_window_get_display(window), shape);
    if (!cursor) return;
    gdk_window_set_cursor(window, cursor);
    g_object_unref(cursor);
}

static void realize_cursor(GtkWidget *widget, gpointer opaque)
{
    set_cursor_shape(widget, (GdkCursorType)GPOINTER_TO_INT(opaque));
}

/* Clickable controls get a hand cursor even when they sit on the reader
   surface: the surface's own I-beam over text otherwise follows the pointer
   onto a native button or choice. */
static void set_clickable_cursor(GtkWidget *widget)
{
    if (!widget) return;
    g_signal_connect(widget, "realize", G_CALLBACK(realize_cursor),
                     GINT_TO_POINTER(GDK_HAND2));
    set_cursor_shape(widget, GDK_HAND2);
}

static bool text_present_at(App *app, double x, double y)
{
    ensure_text_boxes(app);
    for (size_t i = 0; i < app->text_count; ++i) {
        const DTextBox *box = &app->text_boxes[i];
        if (x >= box->x && x <= box->x + box->width &&
            y >= box->y && y <= box->y + box->height) return true;
    }
    return false;
}

/* The pointer says what the surface will do with it: a hand over a link, a
   beam over text that can be selected, an arrow over the rest. */
static void set_reader_cursor(App *app, GtkWidget *widget, double x, double y)
{
    if (link_present_at(app, x, y)) set_cursor_shape(widget, GDK_HAND2);
    else if (text_present_at(app, x, y)) set_cursor_shape(widget, GDK_XTERM);
    else set_cursor_shape(widget, GDK_LEFT_PTR);
}

/* Activating a media link is the only thing that fetches an image, so the
   first one a reader opens costs a request. The shell has no network of its
   own -- libcurl is linked into the engine and nowhere else -- so the request
   is one short-lived engine run that does nothing but fetch and validate. */
static char *fetch_media_file(const char *url, char **error_message)
{
    char *path = temporary_path("distill-media-XXXXXX");
    if (!path) {
        if (error_message) *error_message = g_strdup("unable to create a temporary file");
        return NULL;
    }
    char *engine = engine_path();
    GPtrArray *arguments = g_ptr_array_new_with_free_func(g_free);
    add_arg(arguments, engine ? engine : "distill");
    add_arg(arguments, "--url");
    add_arg(arguments, url);
    add_arg(arguments, "--fetch-media");
    add_arg(arguments, path);
    g_ptr_array_add(arguments, NULL);
    char *stderr_text = NULL;
    GError *error = NULL;
    gint wait_status = 0;
    gboolean spawned = g_spawn_sync(NULL, (char **)arguments->pdata, NULL,
                                    G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
                                    &stderr_text, &wait_status, &error);
    bool ok = spawned && g_spawn_check_wait_status(wait_status, &error);
    g_ptr_array_free(arguments, TRUE);
    g_free(engine);
    if (!ok) {
        if (error_message) {
            /* The engine's own last line says whether this was a bad status,
               a refused scheme, or something that simply was not an image. */
            char *detail = stderr_text ? g_strstrip(g_strdup(stderr_text)) : NULL;
            char *last = detail ? strrchr(detail, '\n') : NULL;
            *error_message = g_strdup(last ? last + 1 : (detail && *detail ? detail : "the image could not be fetched"));
            g_free(detail);
        }
        if (error) g_error_free(error);
        g_free(stderr_text);
        unlink(path);
        g_free(path);
        return NULL;
    }
    if (error) g_error_free(error);
    g_free(stderr_text);
    return path;
}

/* A URL as something to read. The same reason as in the reader template:
   the page layout has no overflow-wrap, so a long URL runs off the edge. */
static char *display_url(const char *url)
{
    const char *text = url ? url : "";
    if (g_str_has_prefix(text, "https://")) text += 8;
    else if (g_str_has_prefix(text, "http://")) text += 7;
    size_t length = strlen(text);
    if (length <= DISPLAY_URL_BUDGET) return g_strdup(text);
    size_t host = strcspn(text, "/");
    if (host > DISPLAY_URL_BUDGET / 2) host = DISPLAY_URL_BUDGET / 2;
    size_t tail = DISPLAY_URL_BUDGET - host - 1;
    return g_strdup_printf("%.*s\xe2\x80\xa6%s", (int)host, text, text + length - tail);
}

static char *escape_markup(const char *text)
{
    return g_markup_escape_text(text ? text : "", -1);
}

/* Viewer mode's page. The image is sized here rather than left to a
   max-width rule, because the shell has already decoded the file and knows
   the shape of it: fit to the column, never enlarge past natural size. */
static char *viewer_html(App *app, const char *url, const char *file,
                         const char *failure)
{
    int count = app->page_media ? (int)app->page_media->len : 0;
    /* A negative index means this image is not one the page offered, so there
       is no "next" to speak of -- only a way back out. */
    bool placed = app->viewer_index >= 0 && app->viewer_index < count;
    const char *description = placed && app->page_media_descriptions &&
                                      (guint)app->viewer_index < app->page_media_descriptions->len
                                  ? g_ptr_array_index(app->page_media_descriptions, app->viewer_index)
                                  : "";
    GString *out = g_string_new(
        "<!doctype html><html><head><meta charset=\"utf-8\"><style>"
        "html,body{margin:0;padding:0;background:#17191b;color:#f5f1e8;}"
        "body{font-family:sans-serif;font-size:16px;}"
        "body{padding:26px 0;}"
        /* Full-bleed stage, margins for everything else: the renderer fits an
           image to the surface width, so an inset stage would clip that much
           off the right of a wide one, and a horizontal padding rule shifts
           sibling blocks in this viewer layout. */
        ".top{font-size:.82em;color:#aaa79f;margin:0 30px 18px;}"
        ".stage{background:#24272a;margin:0 0 16px;}"
        ".stage img{display:block;}"
        ".description{margin:0 30px 16px;color:#e2ded5;line-height:1.45;}"
        ".failed{padding:48px 20px;text-align:center;color:#e6b8ab;}"
        ".url{color:#aaa79f;font-size:.82em;margin:0 30px 18px;}"
        "a{color:#78b9cf;text-decoration:none;}"
        ".nav{margin:0 30px;}.nav a{margin-right:18px;}"
        ".spent{color:#6b6862;margin-right:18px;}"
        /* <main> is not a block element in the reference stylesheet, so
           the viewer puts its content straight in the body rather than
           wrapping it in one and laying out around an inline box. */
        "</style></head><body>");

    if (placed)
        g_string_append_printf(out, "<p class=\"top\">Image %d of %d</p>",
                               app->viewer_index + 1, count);
    else
        g_string_append(out, "<p class=\"top\">Image</p>");

    g_string_append(out, "<div class=\"stage\">");
    DImage image = {0};
    if (file && d_image_load_file(file, &image)) {
        /* Decoded here only to find out whether it can be decoded at all, so
           that a failure is reported with its reason instead of as an empty
           frame. The size is left to the renderer, which fits an image to the
           surface; an explicit CSS size on an <img> reserves the box but is
           not painted by this viewer layout. */
        d_image_free(&image);
        char *escaped = escape_markup(file);
        g_string_append_printf(out, "<img src=\"%s\">", escaped);
        g_free(escaped);
    } else {
        /* Saying why beats an empty frame: "no decoder for svg images" and
           "404" are different problems and a reader can act on the difference. */
        const char *reason = failure && *failure ? failure
                                                 : (file ? d_image_last_error() : "the image could not be fetched");
        char *escaped = escape_markup(*reason ? reason : "the image could not be shown");
        g_string_append_printf(out, "<div class=\"failed\">%s</div>", escaped);
        g_free(escaped);
    }
    g_string_append(out, "</div>");

    if (*description) {
        char *escaped_description = escape_markup(description);
        g_string_append_printf(out, "<p class=\"description\">%s</p>", escaped_description);
        g_free(escaped_description);
    }

    char *shown = display_url(url);
    char *escaped_url = escape_markup(shown);
    g_string_append_printf(out, "<p class=\"url\">%s</p>", escaped_url);
    g_free(shown);
    g_free(escaped_url);

    g_string_append(out, "<p class=\"nav\">");
    /* Both labels are always present, and the ends of the list are shown as
       plain text rather than by removing the link. A control that moves when
       it becomes available is a control you click by accident: with Previous
       appearing only from the second image on, Next shifted sideways after
       the first step and the next click landed somewhere else. */
    if (placed && app->viewer_index > 0) {
        char *previous = escape_markup(g_ptr_array_index(app->page_media, app->viewer_index - 1));
        g_string_append_printf(out, "<a href=\"%s%s\">Previous</a>", MEDIA_SCHEME, previous);
        g_free(previous);
    } else {
        g_string_append(out, "<span class=\"spent\">Previous</span>");
    }
    if (placed && app->viewer_index + 1 < count) {
        char *next = escape_markup(g_ptr_array_index(app->page_media, app->viewer_index + 1));
        g_string_append_printf(out, "<a href=\"%s%s\">Next</a>", MEDIA_SCHEME, next);
        g_free(next);
    } else {
        g_string_append(out, "<span class=\"spent\">Next</span>");
    }
    g_string_append_printf(out, "<a href=\"%s\">Close</a>", CLOSE_URI);
    g_string_append(out, "</p><p class=\"top\">Escape closes, arrow keys move.</p>"
                         "</body></html>");
    return g_string_free(out, FALSE);
}

static void forget_viewer_image(App *app)
{
    if (app->viewer_file) { unlink(app->viewer_file); g_free(app->viewer_file); app->viewer_file = NULL; }
    g_free(app->viewer_url);
    app->viewer_url = NULL;
    g_free(app->viewer_failure);
    app->viewer_failure = NULL;
}

static void leave_viewer(App *app)
{
    if (!app->viewer_active) return;
    app->viewer_active = false;
    forget_viewer_image(app);
    const DAppPage *page = d_app_history_current(&app->history);
    if (!page) return;
    char *template = d_read_file(d_app_page_template_path(page), NULL);
    build_document(app, template ? template : "");
    free(template);
    collect_page_media(app);
    schedule_reader_scroll_restore(app);
    set_status(app, "Closed the image");
}

/* Draw the page again at the width the window now offers. This is a layout,
   not a navigation: the template is already on disk and the image already
   fetched, so nothing is refetched and no script runs again. */
static void relayout_page(App *app)
{
    if (!app || app->closing || app->loading) return;
    if (reader_page_width(app) == app->page_width) return;
    if (app->viewer_active) {
        if (!app->viewer_url) return;
        char *html = viewer_html(app, app->viewer_url, app->viewer_file, app->viewer_failure);
        build_document(app, html);
        g_free(html);
        return;
    }
    const DAppPage *page = d_app_history_current(&app->history);
    if (!page) {
        set_surface_size(app, reader_page_width(app), PAGE_HEIGHT);
        return;
    }
    /* The text reflows, so the same offset is a different place. Carry the
       position as a fraction of the page and the reader stays where it was
       rather than jumping forward as the measure narrows. */
    double fraction = 0.0;
    if (app->vertical_adjustment && app->page_height > 0)
        fraction = gtk_adjustment_get_value(app->vertical_adjustment) / app->page_height;
    char *template = d_read_file(d_app_page_template_path(page), NULL);
    build_document(app, template ? template : "");
    free(template);
    collect_page_media(app);
    app->reader_scroll_y = fraction * app->page_height;
    schedule_reader_scroll_restore(app);
}

static gboolean relayout_timeout(gpointer opaque)
{
    App *app = opaque;
    app->relayout_source = 0;
    relayout_page(app);
    return G_SOURCE_REMOVE;
}

static void cancel_relayout(App *app)
{
    if (!app || !app->relayout_source) return;
    g_source_remove(app->relayout_source);
    app->relayout_source = 0;
}

static void viewport_width_changed(GtkAdjustment *adjustment, gpointer opaque)
{
    (void)adjustment;
    App *app = opaque;
    if (app->closing || app->loading) return;
    /* Laying the page out changes what the page requests, which brings us
       back here; comparing against the width in hand is what ends that. */
    if (reader_page_width(app) == app->page_width) return;
    cancel_relayout(app);
    app->relayout_source = g_timeout_add(RELAYOUT_SETTLE_MS, relayout_timeout, app);
}

/* Where this image sits among the page's images. -1 when the page does not
   offer it, which is not the same as "the first one": answering 0 for an
   unknown URL is what made Next walk to the second image and stop, because
   every step after the first resolved back to the start. */
static int media_index_of(const App *app, const char *url)
{
    if (!app->page_media || !url) return -1;
    for (guint i = 0; i < app->page_media->len; ++i)
        if (strcmp(g_ptr_array_index(app->page_media, i), url) == 0) return (int)i;
    return -1;
}

static void enter_viewer(App *app, const char *url)
{
    if (!url || !*url) return;
    /* Re-entrant already: entering the viewer replaces the document that the
       click being handled came from. */
    if (app->entering_viewer) return;
    app->entering_viewer = true;
    if (!app->viewer_active && app->vertical_adjustment)
        app->reader_scroll_y = gtk_adjustment_get_value(app->vertical_adjustment);
    int index = media_index_of(app, url);
    set_status(app, "Fetching the image\xe2\x80\xa6");

    char *failure = NULL;
    char *file = fetch_media_file(url, &failure);
    if (app->viewer_file) { unlink(app->viewer_file); g_free(app->viewer_file); }
    app->viewer_file = file;
    app->viewer_index = index;
    app->viewer_active = true;
    g_free(app->viewer_url);
    app->viewer_url = g_strdup(url);
    g_free(app->viewer_failure);
    app->viewer_failure = failure ? g_strdup(failure) : NULL;
    char *html = viewer_html(app, url, file, failure);
    build_document(app, html);
    g_free(html);
    gtk_entry_set_text(GTK_ENTRY(app->url_entry), url);
    if (file) set_status(app, "Escape closes the image");
    else set_status(app, failure ? failure : "The image could not be shown");
    g_free(failure);
    /* The keys belong to the viewer now, not to the address bar. */
    gtk_widget_grab_focus(app->event_box);
    app->entering_viewer = false;
}

/* Viewer mode must be usable by keyboard alone: that is a requirement of
   every target, and on the framebuffer and TUI ones there is no pointer at
   all. Escape leaves, the arrows step through the page's images. */
static void step_viewer(App *app, int delta)
{
    if (!app->viewer_active || !app->page_media || !app->page_media->len) return;
    if (app->viewer_index < 0) return;
    int next = app->viewer_index + delta;
    if (next < 0 || next >= (int)app->page_media->len) return;
    /* enter_viewer replaces page_media's owner only when the page changes, so
       the entry stays valid for the call -- but copy it anyway rather than
       depending on that from a distance. */
    char *target = g_strdup(g_ptr_array_index(app->page_media, next));
    enter_viewer(app, target);
    g_free(target);
}

static void apply_zoom(App *app, int zoom);
static void step_zoom(App *app, int direction);
static void toggle_browse_mode(App *app);

static gboolean window_key_press(GtkWidget *widget, GdkEventKey *event, gpointer opaque)
{
    (void)widget;
    App *app = opaque;
    GdkModifierType control = event->state & gtk_accelerator_get_default_mod_mask();
    bool find_visible = app->find_bar && gtk_widget_get_visible(app->find_bar);
    if (control == GDK_CONTROL_MASK && !app->viewer_active &&
        (event->keyval == GDK_KEY_f || event->keyval == GDK_KEY_F)) {
        find_open(app);
        return TRUE;
    }
    if (find_visible) {
        if (event->keyval == GDK_KEY_Escape) { find_close(app); return TRUE; }
        if ((event->state & GDK_CONTROL_MASK) &&
            (event->keyval == GDK_KEY_g || event->keyval == GDK_KEY_G)) {
            find_step(app, (event->state & GDK_SHIFT_MASK) ? -1 : 1);
            return TRUE;
        }
        if (event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter) {
            find_step(app, (event->state & GDK_SHIFT_MASK) ? -1 : 1);
            return TRUE;
        }
    }
    /* Zoom works in viewer mode too: it is a reader setting, and leaving the
       image to change it and coming back is not a way to read. */
    /* A focused entry keeps its own copy and select-all: the reader's are for
       the page, not for whatever the caret happens to be in. */
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(app->window));
    bool editing = focus && (GTK_IS_ENTRY(focus) || GTK_IS_TEXT_VIEW(focus));
    if (control == GDK_CONTROL_MASK && !editing && !app->viewer_active) {
        switch (event->keyval) {
            case GDK_KEY_c:
            case GDK_KEY_C:
                if (!app->has_selection) return FALSE;
                copy_selection(app, false);
                return TRUE;
            case GDK_KEY_a:
            case GDK_KEY_A:
                select_all_text(app);
                return TRUE;
            default:
                break;
        }
    }
    if (control == GDK_CONTROL_MASK) {
        switch (event->keyval) {
            case GDK_KEY_m:
            case GDK_KEY_M:
                if (!app->viewer_active) toggle_browse_mode(app);
                return TRUE;
            case GDK_KEY_plus:
            case GDK_KEY_equal:
            case GDK_KEY_KP_Add:
                step_zoom(app, 1);
                return TRUE;
            case GDK_KEY_minus:
            case GDK_KEY_underscore:
            case GDK_KEY_KP_Subtract:
                step_zoom(app, -1);
                return TRUE;
            case GDK_KEY_0:
            case GDK_KEY_KP_0:
                apply_zoom(app, ZOOM_DEFAULT);
                return TRUE;
            default:
                break;
        }
    }
    if (!app->viewer_active) {
        if (event->keyval == GDK_KEY_Escape && app->has_selection && !editing) {
            clear_selection(app);
            return TRUE;
        }
        GdkModifierType modifiers = event->state & gtk_accelerator_get_default_mod_mask();
        if (modifiers == GDK_MOD1_MASK) {
            int index = section_index_for_key(event->keyval);
            if (index >= 0) {
                jump_to_section(app, (size_t)index);
                return TRUE;
            }
        }
        return FALSE;
    }
    /* Escape closes wherever the focus is. The address bar keeps the keys it
       needs -- typing, and the arrows that move the caret -- but Escape means
       nothing to a text field here, and "the cursor happens to be in the URL
       bar" is not a reason for the way out of an image to stop working. */
    if (event->keyval == GDK_KEY_Escape) {
        leave_viewer(app);
        return TRUE;
    }
    if (gtk_widget_has_focus(app->url_entry)) return FALSE;
    switch (event->keyval) {
        case GDK_KEY_BackSpace:
            leave_viewer(app);
            return TRUE;
        case GDK_KEY_Left:
        case GDK_KEY_p:
            step_viewer(app, -1);
            return TRUE;
        case GDK_KEY_Right:
        case GDK_KEY_n:
            step_viewer(app, 1);
            return TRUE;
        default:
            return FALSE;
    }
}

static void open_external(App *app, const char *uri)
{
    if (!external_uri_allowed(uri)) {
        set_status(app, "External link blocked: unsupported URI scheme");
        return;
    }
#ifdef __APPLE__
    gchar *argv[] = {(gchar *)"open", (gchar *)uri, NULL};
#else
    gchar *argv[] = {(gchar *)"xdg-open", (gchar *)uri, NULL};
#endif
    GError *error = NULL;
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error)) {
        char *message = g_strdup_printf("External hand-off failed: %s", error ? error->message : "unknown error");
        set_status(app, message);
        g_free(message);
        if (error) g_error_free(error);
    } else {
        set_status(app, "Opened the link with the system handler");
    }
}

static void open_link(App *app, const char *uri)
{
    if (!uri || !*uri) return;
    if (strncmp(uri, MEDIA_SCHEME, strlen(MEDIA_SCHEME)) == 0) {
        enter_viewer(app, uri + strlen(MEDIA_SCHEME));
        return;
    }
    if (strncmp(uri, MEDIA_PLAY_SCHEME, strlen(MEDIA_PLAY_SCHEME)) == 0) {
        media_play(app, uri + strlen(MEDIA_PLAY_SCHEME));
        return;
    }
    if (strncmp(uri, MEDIA_DOWNLOAD_SCHEME, strlen(MEDIA_DOWNLOAD_SCHEME)) == 0) {
        media_download(app, uri + strlen(MEDIA_DOWNLOAD_SCHEME));
        return;
    }
    if (strncmp(uri, MEDIA_OPEN_SCHEME, strlen(MEDIA_OPEN_SCHEME)) == 0) {
        open_external(app, uri + strlen(MEDIA_OPEN_SCHEME));
        return;
    }
    if (strcmp(uri, CLOSE_URI) == 0) { leave_viewer(app); return; }
    if (strncmp(uri, SECTION_SCHEME, strlen(SECTION_SCHEME)) == 0) {
        const char *id = uri + strlen(SECTION_SCHEME);
        int index = section_index_for_id(id);
        if (index >= 0) jump_to_section(app, (size_t)index);
        else {
            int y = section_y_for_id(app, id);
            if (y >= 0 && app->vertical_adjustment)
                gtk_adjustment_set_value(app->vertical_adjustment, y);
        }
        return;
    }
    if (has_scheme(uri, "mailto") || has_scheme(uri, "tel")) {
        open_external(app, uri);
    } else if (page_uri_allowed(uri)) {
        app_navigate(app, uri, NULL, NULL, NULL, false, false);
    } else {
        open_external(app, uri);
    }
}

static bool activate_choice_at(App *app, int x, int y);

/* A press no longer activates anything: it may be the start of a drag across
   the text. What it was is known on release, which is also where a browser
   decides -- press, move, release without moving is a click. */
static gboolean reader_button_press(App *app, GtkWidget *widget, GdkEventButton *event)
{
    if (event->button != 1) return FALSE;
    int y = document_y(app, widget, event->y);
    if (event->type == GDK_2BUTTON_PRESS || event->type == GDK_3BUTTON_PRESS) {
        DTextPoint point;
        if (!text_point_at(app, event->x, y, &point)) return FALSE;
        if (event->type == GDK_2BUTTON_PRESS) select_word_at(app, point);
        else select_block_at(app, point);
        app->selecting = false;
        copy_selection(app, true);
        gtk_widget_queue_draw(app->drawing_area);
        return TRUE;
    }
    if (event->type != GDK_BUTTON_PRESS) return FALSE;
    /* Clicking the page gives the page the keys. Without this the
       address bar keeps them after a click on the text, and Ctrl+C
       copies whatever is in the entry rather than what is selected. A
       form control is its own widget and takes focus for itself. */
    if (app->event_box && !gtk_widget_has_focus(app->event_box))
        grab_page_focus(app);
    clear_selection(app);
    app->press_x = event->x;
    app->press_y = y;
    app->dragged = false;
    app->selecting = true;
    DTextPoint point;
    if (text_point_at(app, event->x, y, &point)) {
        app->selection_anchor = point;
        app->selection_focus = point;
    }
    return FALSE;
}

static gboolean reader_button_release(App *app, GtkWidget *widget, GdkEventButton *event)
{
    if (event->button != 1) return FALSE;
    bool dragged = app->dragged;
    app->selecting = false;
    app->dragged = false;
    if (dragged) {
        /* The X11 convention: a finished selection is available to a middle
           click without anyone having asked for a copy. */
        copy_selection(app, true);
        return TRUE;
    }
    int y = document_y(app, widget, event->y);
    return activate_choice_at(app, event->x, y) || activate_link_at(app, event->x, y);
}

static gboolean reader_motion(App *app, GtkWidget *widget, GdkEventMotion *event)
{
    int y = document_y(app, widget, event->y);
    if (app->selecting && (event->state & GDK_BUTTON1_MASK)) {
        if (!app->dragged &&
            (ABS(event->x - app->press_x) > DRAG_THRESHOLD_PX ||
             ABS(y - app->press_y) > DRAG_THRESHOLD_PX))
            app->dragged = true;
        if (app->dragged) {
            DTextPoint point;
            if (text_point_at(app, event->x, y, &point)) {
                app->selection_focus = point;
                app->has_selection = true;
                gtk_widget_queue_draw(app->drawing_area);
            }
            return TRUE;
        }
    }
    set_reader_cursor(app, widget, event->x, y);
    return TRUE;
}

static gboolean page_button_press(GtkWidget *widget, GdkEventButton *event, gpointer opaque)
{
    return reader_button_press(opaque, widget, event);
}

static gboolean page_button_release(GtkWidget *widget, GdkEventButton *event, gpointer opaque)
{
    return reader_button_release(opaque, widget, event);
}

static gboolean page_motion_notify(GtkWidget *widget, GdkEventMotion *event,
                                   gpointer opaque)
{
    return reader_motion(opaque, widget, event);
}

static gboolean overlay_button_press(GtkWidget *widget, GdkEventButton *event,
                                     gpointer opaque)
{
    return reader_button_press(opaque, widget, event);
}

static gboolean overlay_button_release(GtkWidget *widget, GdkEventButton *event,
                                       gpointer opaque)
{
    return reader_button_release(opaque, widget, event);
}

static gboolean overlay_motion_notify(GtkWidget *widget, GdkEventMotion *event,
                                      gpointer opaque)
{
    return reader_motion(opaque, widget, event);
}

static bool is_hidden(const DFormBox *box)
{
    /* Reader inputs have an explicit 28px layout height, and
       add_native_controls retains the same fallback for any control that
       still reports a zero-height replaced-element box. Only discard controls
       that are explicitly hidden or have no horizontal placement at all. */
    return strcasecmp(box->type, "hidden") == 0 || box->width <= 0;
}

static void form_submit(App *app, const FormControl *submit_control);

static gboolean form_control_button_press(GtkWidget *widget, GdkEventButton *event,
                                          gpointer opaque)
{
    (void)opaque;
    if (event->type == GDK_BUTTON_PRESS && event->button == 1)
        gtk_widget_grab_focus(widget);
    return FALSE;
}

static void submit_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    FormControl *control = opaque;
    App *app = g_object_get_data(G_OBJECT(control->widget), "distill-app");
    if (app) form_submit(app, control);
}

static bool form_type_is(const DFormBox *box, const char *type)
{
    return box && type && strcasecmp(box->type, type) == 0;
}

static bool form_control_is_submit(const FormControl *control)
{
    return control && form_type_is(&control->box, "submit");
}

static bool form_control_is_choice(const FormControl *control)
{
    return control && (form_type_is(&control->box, "checkbox") ||
                       form_type_is(&control->box, "radio"));
}

static bool activate_choice_at(App *app, int x, int y)
{
    char id[64];
    if (!app || !app->document ||
        !d_page_choice_id_at(app->document, x, y, id, sizeof(id))) return false;
    for (size_t i = 0; i < app->control_count; ++i) {
        FormControl *control = &app->controls[i];
        if (!form_control_is_choice(control) || control->box.disabled ||
            strcmp(control->box.id, id) != 0 || !GTK_IS_TOGGLE_BUTTON(control->widget)) continue;
        if (form_type_is(&control->box, "radio"))
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(control->widget), TRUE);
        else
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(control->widget),
                                         !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(control->widget)));
        gtk_widget_grab_focus(control->widget);
        return true;
    }
    return false;
}

static GtkRadioButton *radio_anchor(const App *app, size_t before,
                                    const FormControl *control)
{
    if (!app || !control || !form_type_is(&control->box, "radio")) return NULL;
    for (size_t i = 0; i < before; ++i) {
        const FormControl *candidate = &app->controls[i];
        if (candidate->box.form_index != control->box.form_index ||
            !form_type_is(&candidate->box, "radio") ||
            strcmp(candidate->box.name, control->box.name) != 0 ||
            !GTK_IS_RADIO_BUTTON(candidate->widget)) continue;
        return GTK_RADIO_BUTTON(candidate->widget);
    }
    return NULL;
}

static void select_initial_option(GtkComboBoxText *combo, const char *options,
                                  const char *initial_value)
{
    int active = -1;
    int index = 0;
    for (const char *cursor = options ? options : ""; *cursor;) {
        const char *end = strchr(cursor, '\x1e');
        size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
        char *record = g_strndup(cursor, length);
        gchar **parts = g_strsplit(record, "\x1f", 3);
        if (parts[0] && parts[1]) {
            gtk_combo_box_text_append(combo, parts[0], parts[1]);
            if (parts[2] && strcmp(parts[2], "1") == 0) active = index;
            else if (active < 0 && initial_value && *initial_value &&
                     strcmp(parts[0], initial_value) == 0) active = index;
            ++index;
        }
        g_strfreev(parts);
        g_free(record);
        if (!end) break;
        cursor = end + 1;
    }
    if (active >= 0) gtk_combo_box_set_active(GTK_COMBO_BOX(combo), active);
    else if (index > 0) gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
}

static void reset_select_option(GtkComboBox *combo, const char *initial_value)
{
    if (!combo) return;
    if (!initial_value || !*initial_value ||
        !gtk_combo_box_set_active_id(combo, initial_value))
        gtk_combo_box_set_active(combo, 0);
}

static void reset_control(FormControl *control)
{
    if (!control || !control->widget || control->box.disabled) return;
    if (GTK_IS_ENTRY(control->widget)) {
        gtk_entry_set_text(GTK_ENTRY(control->widget), control->box.value);
    } else if (GTK_IS_TEXT_VIEW(control->widget)) {
        GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(control->widget));
        gtk_text_buffer_set_text(buffer, control->box.value, -1);
    } else if (GTK_IS_COMBO_BOX(control->widget)) {
        reset_select_option(GTK_COMBO_BOX(control->widget), control->box.value);
    } else if (GTK_IS_FILE_CHOOSER(control->widget)) {
        gtk_file_chooser_unselect_all(GTK_FILE_CHOOSER(control->widget));
    } else if (GTK_IS_TOGGLE_BUTTON(control->widget)) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(control->widget), control->box.checked);
    }
}

static void reset_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    FormControl *reset = opaque;
    App *app = reset && reset->widget
        ? g_object_get_data(G_OBJECT(reset->widget), "distill-app") : NULL;
    if (!app || !reset) return;
    for (size_t i = 0; i < app->control_count; ++i)
        if (app->controls[i].box.form_index == reset->box.form_index)
            reset_control(&app->controls[i]);
}

static void update_snapshot_controls(App *app, bool snapshot)
{
    for (size_t i = 0; i < app->control_count; ++i) {
        FormControl *control = &app->controls[i];
        if (control->box.in_form || !*control->box.action_kind || !*control->box.node ||
            !control->widget)
            continue;
        gtk_widget_set_sensitive(control->widget, !snapshot && !control->box.disabled);
        gtk_widget_set_opacity(control->widget, snapshot ? 0.45 : 1.0);
    }
}

static void add_native_controls(App *app)
{
    for (size_t i = 0; i < app->form_count; ++i) {
        FormControl *control = &app->controls[i];
        const DFormBox *box = &control->box;
        if (is_hidden(box)) continue;
        if (form_type_is(box, "submit") || form_type_is(box, "reset") ||
            form_type_is(box, "button")) {
            control->widget = gtk_button_new_with_label(box->caption[0] ? box->caption :
                                                         (box->value[0] ? box->value : "Submit"));
            gtk_style_context_add_class(gtk_widget_get_style_context(control->widget),
                                         "distill-form-button");
            if (form_type_is(box, "submit") ||
                (form_type_is(box, "button") && !box->in_form &&
                 *box->action_kind && *box->node))
                g_signal_connect(control->widget, "clicked", G_CALLBACK(submit_clicked), control);
            else if (form_type_is(box, "reset"))
                g_signal_connect(control->widget, "clicked", G_CALLBACK(reset_clicked), control);
        } else if (form_type_is(box, "checkbox")) {
            control->widget = gtk_check_button_new();
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(control->widget), box->checked);
            gtk_style_context_add_class(gtk_widget_get_style_context(control->widget),
                                         "distill-form-choice");
        } else if (form_type_is(box, "radio")) {
            GtkRadioButton *anchor = radio_anchor(app, i, control);
            control->widget = anchor ? gtk_radio_button_new_from_widget(anchor)
                                     : gtk_radio_button_new(NULL);
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(control->widget), box->checked);
            gtk_style_context_add_class(gtk_widget_get_style_context(control->widget),
                                         "distill-form-choice");
        } else if (form_type_is(box, "select")) {
            control->widget = gtk_combo_box_text_new();
            select_initial_option(GTK_COMBO_BOX_TEXT(control->widget), box->options, box->value);
            gtk_style_context_add_class(gtk_widget_get_style_context(control->widget),
                                         "distill-form-select");
        } else if (form_type_is(box, "textarea")) {
            control->widget = gtk_text_view_new();
            GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(control->widget));
            gtk_text_buffer_set_text(buffer, box->value, -1);
            gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(control->widget), GTK_WRAP_WORD_CHAR);
            gtk_style_context_add_class(gtk_widget_get_style_context(control->widget),
                                         "distill-form-textarea");
        } else if (form_type_is(box, "file")) {
            control->widget = gtk_file_chooser_button_new("Choose file",
                                                          GTK_FILE_CHOOSER_ACTION_OPEN);
            gtk_style_context_add_class(gtk_widget_get_style_context(control->widget),
                                         "distill-form-entry");
        } else {
            control->widget = gtk_entry_new();
            gtk_entry_set_text(GTK_ENTRY(control->widget), box->value);
            gtk_entry_set_placeholder_text(GTK_ENTRY(control->widget),
                                           box->placeholder[0] ? box->placeholder : box->name);
            gtk_entry_set_alignment(GTK_ENTRY(control->widget), 0.0);
            if (form_type_is(box, "password"))
                gtk_entry_set_visibility(GTK_ENTRY(control->widget), FALSE);
            gtk_style_context_add_class(gtk_widget_get_style_context(control->widget),
                                         "distill-form-entry");
            g_signal_connect(control->widget, "activate", G_CALLBACK(submit_clicked), control);
        }
        if (form_type_is(box, "submit") || form_type_is(box, "reset") ||
            form_type_is(box, "button") || form_control_is_choice(control) ||
            form_type_is(box, "select") || form_type_is(box, "file"))
            set_clickable_cursor(control->widget);
        gtk_widget_set_can_focus(control->widget, TRUE);
        gtk_widget_set_focus_on_click(control->widget, TRUE);
        g_signal_connect(control->widget, "button-press-event",
                         G_CALLBACK(form_control_button_press), NULL);
        g_object_set_data(G_OBJECT(control->widget), "distill-app", app);
        gtk_widget_set_sensitive(control->widget, !box->disabled);
        /* Entries need a usable fallback when CSS supplied no size. A choice
           already has an exact 18px inline rectangle; enlarging it to the
           entry fallback moves the GTK indicator away from the painted label. */
        int control_width = form_control_is_choice(control)
            ? (box->width > 0 ? box->width : 18)
            : (box->width > 20 ? box->width : 120);
        int control_height = form_control_is_choice(control)
            ? (box->height > 0 ? box->height : 18)
            : (box->height > 20 ? box->height : 28);
        gtk_widget_set_size_request(control->widget, control_width, control_height);
        /* GTK's check/radio glyph is visually inset from its allocation. Lift
           the overlay slightly to meet the baseline of the painted label. */
        int control_y = box->y - (form_control_is_choice(control) ? 4 : 0);
        gtk_fixed_put(GTK_FIXED(app->form_layer), control->widget, box->x, control_y);
        gtk_widget_show(control->widget);
    }
}

static const char *control_value(const FormControl *control, char **owned)
{
    *owned = NULL;
    if (!control->widget) return control->box.value;
    if (GTK_IS_ENTRY(control->widget)) return gtk_entry_get_text(GTK_ENTRY(control->widget));
    if (GTK_IS_TEXT_VIEW(control->widget)) {
        GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(control->widget));
        GtkTextIter start, end;
        gtk_text_buffer_get_bounds(buffer, &start, &end);
        *owned = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
        return *owned;
    }
    if (GTK_IS_COMBO_BOX(control->widget)) {
        const char *value = gtk_combo_box_get_active_id(GTK_COMBO_BOX(control->widget));
        return value ? value : "";
    }
    if (GTK_IS_FILE_CHOOSER(control->widget)) {
        *owned = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(control->widget));
        return *owned ? *owned : "";
    }
    if (GTK_IS_TOGGLE_BUTTON(control->widget))
        return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(control->widget))
            ? control->box.value : "";
    return control->box.value;
}

static void form_submit(App *app, const FormControl *submit_control)
{
    if (!submit_control) return;
    if (!submit_control->box.in_form &&
        *submit_control->box.action_kind && *submit_control->box.node) {
        if (!app->session || !d_nav_is_live(app->session)) {
            set_status(app, "This page is a snapshot; reload to interact");
            return;
        }
        long node = strtol(submit_control->box.node, NULL, 10);
        if (node <= 0) { set_status(app, "Invalid action target"); return; }
        remember_action_view(app);
        char *error = NULL;
        if (!d_nav_action(app->session, submit_control->box.action_kind, node, NULL, &error)) {
            app->restore_action_view = false;
            set_status(app, error ? error : "The action could not be sent");
            free(error);
            return;
        }
        set_status(app, "Working\xe2\x80\xa6");
        return;
    }
    if (!submit_control->box.in_form) {
        set_status(app, "This control belongs to no form");
        return;
    }
    /* What each control holds now, handed to the rules every front end
       submits by: the terminal sends exactly what this sends. */
    DFormField *fields = app->control_count ? g_new0(DFormField, app->control_count) : NULL;
    char **owned = app->control_count ? g_new0(char *, app->control_count) : NULL;
    size_t submitter = app->control_count;
    for (size_t i = 0; i < app->control_count; ++i) {
        const FormControl *control = &app->controls[i];
        bool choice = form_control_is_choice(control);
        const char *value = choice ? control->box.value : control_value(control, &owned[i]);
        fields[i] = (DFormField){
            .form_index = control->box.form_index,
            .tag = control->box.tag,
            .type = control->box.type,
            .name = control->box.name,
            .value = value,
            .file_path = form_type_is(&control->box, "file") ? value : NULL,
            .checked = choice && control->widget &&
                       gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(control->widget)),
            .disabled = control->box.disabled,
            .required = control->box.required,
        };
        if (control == submit_control) submitter = i;
    }
    DFormRequest request;
    DFormStatus status = d_form_build(fields, app->control_count, submitter,
                                      submit_control->box.action,
                                      submit_control->box.method[0] ? submit_control->box.method : "get",
                                      submit_control->box.enctype,
                                      &request);
    for (size_t i = 0; i < app->control_count; ++i) g_free(owned[i]);
    g_free(owned);
    g_free(fields);
    if (status == D_FORM_MISSING_REQUIRED) {
        char *message = g_strdup_printf("Complete required field: %s", request.missing);
        set_status(app, message);
        g_free(message);
    } else if (status == D_FORM_BLOCKED) {
        set_status(app, "Form blocked: unsupported action URI scheme");
    } else if (status == D_FORM_UNSUPPORTED_ENCODING) {
        char *message = g_strdup_printf("Form not sent: %s",
                                        request.unsupported ? request.unsupported : "unsupported encoding");
        set_status(app, message);
        g_free(message);
    } else if (status == D_FORM_OK) {
        bool post = strcmp(request.method, "POST") == 0;
        app_navigate_body(app, request.target, post ? "POST" : NULL,
                          post ? request.body : NULL,
                          post ? request.body_length : 0,
                          post ? request.content_type : NULL, false, false);
    }
    d_form_request_free(&request);
}

/* Lay out one document and take everything the shell needs from it. Both a
   reader page and viewer mode go through here: viewer mode is a state this
   surface enters, not a second window, which is what lets it work the same
   way on a framebuffer with no window manager to open one in. */
static void build_document(App *app, const char *template)
{
    release_surface(app);
    if (app->document) d_page_destroy(app->document);
    app->document = NULL;
    app->surface_top = 0;
    clear_controls(app);
    /* The runs belong to the document that is being replaced, and so does
       anything selected in them. */
    app->text_boxes = NULL;
    app->text_count = 0;
    app->text_collected = false;
    g_clear_pointer(&app->find_matches, g_free);
    app->find_count = app->find_current = 0;
    if (app->find_status) gtk_label_set_text(GTK_LABEL(app->find_status), "");
    app->has_selection = false;
    app->selecting = false;
    int page_height = PAGE_HEIGHT;
    int page_width = reader_page_width(app);

    {
        const char *font_dir = shell_font_dir();
        int viewport = PAGE_HEIGHT;
        if (app->vertical_adjustment) {
            double size = gtk_adjustment_get_page_size(app->vertical_adjustment);
            if (size > 1.0) viewport = (int)size;
        }
        int band_height = viewport + RENDER_OVERSCAN * 2;
        if (band_height < PAGE_HEIGHT) band_height = PAGE_HEIGHT;
        app->document = d_page_create(template, page_width,
                                                         band_height, font_dir);
        if (app->document) {
            page_height = d_page_height(app->document);
            if (page_height < 1) page_height = 1;
            wrap_document_pixels(app);
            size_t form_count = d_page_form_boxes(app->document, NULL, 0);
            size_t link_count = d_page_link_boxes(app->document, NULL, 0);
            if (form_count > MAX_FORM_BOXES) form_count = MAX_FORM_BOXES;
            if (link_count > MAX_LINK_BOXES) link_count = MAX_LINK_BOXES;
            app->form_boxes = form_count ? g_new0(DFormBox, form_count) : NULL;
            app->link_boxes = link_count ? g_new0(DLinkBox, link_count) : NULL;
            app->form_count = form_count;
            app->link_count = link_count;
            if (form_count)
                d_page_form_boxes(app->document, app->form_boxes, form_count);
            if (link_count)
                d_page_link_boxes(app->document, app->link_boxes, link_count);
            if (form_count) {
                app->controls = g_new0(FormControl, form_count);
                app->control_count = form_count;
                for (size_t i = 0; i < form_count; ++i) app->controls[i].box = app->form_boxes[i];
                add_native_controls(app);
            }
        }
    }
    set_surface_size(app, page_width, page_height);
    if (app->vertical_adjustment) gtk_adjustment_set_value(app->vertical_adjustment, 0.0);
    render_visible_band(app);
    update_section_menu(app);
}

/* The images the reader may open, taken from the media links in the template.
   Reading them from the laid-out document rather than from a second file keeps
   one description of the page: what is clickable is exactly what is in this
   list. */
static void collect_page_media(App *app)
{
    if (app->page_media) g_ptr_array_free(app->page_media, TRUE);
    if (app->page_media_descriptions) g_ptr_array_free(app->page_media_descriptions, TRUE);
    app->page_media = g_ptr_array_new_with_free_func(g_free);
    app->page_media_descriptions = g_ptr_array_new_with_free_func(g_free);
    for (size_t i = 0; i < app->link_count; ++i) {
        const char *href = app->link_boxes[i].href;
        if (strncmp(href, MEDIA_SCHEME, strlen(MEDIA_SCHEME)) != 0) continue;
        const char *url = href + strlen(MEDIA_SCHEME);
        if (*url) {
            bool seen = false;
            for (guint k = 0; app->page_media && k < app->page_media->len; ++k)
                if (strcmp(g_ptr_array_index(app->page_media, k), url) == 0) { seen = true; break; }
            if (seen) continue;
            g_ptr_array_add(app->page_media, g_strdup(url));
            g_ptr_array_add(app->page_media_descriptions, g_strdup(app->link_boxes[i].title));
        }
    }
}

static void load_surface(App *app, const DAppPage *page)
{
    cancel_reader_scroll_restore(app);
    /* The page's own zoom and width decide its surface before it is laid
       out, so a history entry written at another size is not squeezed into
       whatever the menu happened to show a moment ago. */
    select_theme_id(app, page->theme);
    select_zoom(app, page->zoom);
    select_reader_width(app, page->reading_width);
    select_view_mode(app, page->view_mode);
    select_thumbnail_size(app, page->thumbnail_size);
    char *template = d_read_file(d_app_page_template_path(page), NULL);
    build_document(app, template ? template : "");
    free(template);
    /* Navigating away is another way out of viewer mode, and the downloaded
       file goes with it rather than waiting for the session to end. */
    app->viewer_active = false;
    forget_viewer_image(app);
    collect_page_media(app);
    gtk_entry_set_text(GTK_ENTRY(app->url_entry), page->url);
    gtk_widget_set_sensitive(app->back_button, d_app_history_can_back(&app->history));
    gtk_widget_set_sensitive(app->forward_button, d_app_history_can_forward(&app->history));
}

static void restore_gtk_action_view(App *app)
{
    if (!app->restore_action_view) return;
    app->restore_action_view = false;
    bool focused = false;
    if (app->restore_action_focus) {
        for (size_t i = 0; i < app->control_count; ++i) {
            if (strcmp(app->controls[i].box.node, app->restore_action_node) == 0 &&
                strcmp(app->controls[i].box.action_kind, app->restore_action_kind) == 0) {
                gtk_widget_grab_focus(app->controls[i].widget);
                focused = true;
                break;
            }
        }
    }
    if (!focused) grab_page_focus(app);
    schedule_reader_scroll_restore(app);
}

static gboolean session_tick(gpointer opaque)
{
    App *app = opaque;
    if (!app || app->closing || !app->session) {
        if (app) app->session_source = 0;
        return G_SOURCE_REMOVE;
    }
    DNavOutcome outcome = d_nav_service(app->session);
    if (outcome == D_NAV_RUNNING) return G_SOURCE_CONTINUE;
    if (outcome == D_NAV_UPDATED) {
        const DAppPage *page = d_app_history_current(&app->history);
        if (page) {
            load_surface(app, page);
            restore_gtk_action_view(app);
            gtk_window_set_title(GTK_WINDOW(app->window), page->url ? page->url : "Distill");
            set_status(app, "Ready");
        } else {
            app->restore_action_view = false;
            set_status(app, "The reader page could not be read");
        }
        return G_SOURCE_CONTINUE;
    }
    if (outcome == D_NAV_ACTION_REJECTED) {
        app->restore_action_view = false;
        set_status(app, d_nav_action_error(app->session));
        return G_SOURCE_CONTINUE;
    }
    if (outcome == D_NAV_NAVIGATE) {
        char *next = g_strdup(d_nav_navigation_url(app->session));
        bool replace = d_nav_navigation_kind(app->session) == D_NAV_RELOAD;
        DNavNavigationPolicy policy = d_nav_navigation_policy(app->session);
        if (policy == D_NAV_POLICY_BLOCK) {
            char *message = g_strdup_printf("Popup blocked: %s", next ? next : "window.open");
            set_status(app, message);
            g_free(message);
            g_free(next);
            return G_SOURCE_CONTINUE;
        }
        if (policy == D_NAV_POLICY_EXTERNAL) {
            if (next && external_uri_allowed(next)) open_external(app, next);
            else set_status(app, "Popup blocked: not an address that can be opened externally");
            g_free(next);
            return G_SOURCE_CONTINUE;
        }
        app->session_source = 0;
        app_end_session(app);
        if (next && page_uri_allowed(next))
            app_navigate(app, next, NULL, NULL, NULL, replace, false);
        else
            set_status(app, "Blocked navigation: not an address a page can be loaded from");
        g_free(next);
        return G_SOURCE_REMOVE;
    }
    if (outcome == D_NAV_HISTORY) {
        int steps = d_nav_history_steps(app->session);
        app->session_source = 0;
        app_end_session(app);
        bool moved = false;
        if (steps < 0) {
            for (int i = 0; i < -steps; ++i) {
                if (!d_app_history_back(&app->history)) break;
                moved = true;
            }
        } else {
            for (int i = 0; i < steps; ++i) {
                if (!d_app_history_forward(&app->history)) break;
                moved = true;
            }
        }
        if (moved) show_history_page(app);
        else set_status(app, "No page in history");
        return G_SOURCE_REMOVE;
    }
    if (outcome == D_NAV_AUTH_REQUIRED) {
        char *url = g_strdup(d_nav_final_url(app->session));
        char *host = g_strdup(d_nav_auth_host(app->session) ? d_nav_auth_host(app->session) : "");
        char *challenge = g_strdup(d_nav_auth_challenge(app->session)
                                       ? d_nav_auth_challenge(app->session) : "");
        app->session_source = 0;
        app_end_session(app);
        gtk_auth_prompt(app, url, host, challenge, false);
        g_free(url); g_free(host); g_free(challenge);
        return G_SOURCE_REMOVE;
    }
    if (outcome == D_NAV_SESSION_ENDED || outcome == D_NAV_TIMED_OUT ||
        outcome == D_NAV_RESOURCE_LIMIT) {
        app->restore_action_view = false;
        set_status(app, outcome == D_NAV_RESOURCE_LIMIT
                           ? "The action exceeded its memory limit; showing a snapshot"
                           : outcome == D_NAV_TIMED_OUT
                           ? "The action timed out; showing a snapshot"
                           : "The page session ended; showing a snapshot");
        update_snapshot_controls(app, true);
        app->session_source = 0;
        app_end_session(app);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void load_done(GObject *source_object, GAsyncResult *result, gpointer opaque)
{
    (void)source_object;
    App *app = opaque;
    GError *error = NULL;
    LoadResult *loaded = g_task_propagate_pointer(G_TASK(result), &error);
    if (app->closing) {
        if (loaded) free_load_result(loaded);
        if (error) g_error_free(error);
        app_unref(app);
        return;
    }
    if (error) {
        app->loading = false;
        stop_load_feedback(app);
        set_status(app, error->message);
        g_error_free(error);
        app_unref(app);
        return;
    }
    /* A stale result leaves the feedback running: what the status line is
       describing is the newer run, not this one. */
    if (!loaded || loaded->serial != app->load_serial) {
        if (loaded) free_load_result(loaded);
        app_unref(app);
        return;
    }
    app->loading = false;
    stop_load_feedback(app);
    if (!loaded->ok) {
        char *message = g_strdup_printf("Load failed: %s", loaded->error ? loaded->error : "engine failed");
        set_status(app, message);
        g_free(message);
        free_load_result(loaded);
        app_unref(app);
        return;
    }
    if (loaded->history_steps) {
        int steps = loaded->history_steps;
        free_load_result(loaded);
        bool moved = false;
        if (steps < 0) {
            for (int i = 0; i < -steps; ++i) {
                if (!d_app_history_back(&app->history)) break;
                moved = true;
            }
        } else {
            for (int i = 0; i < steps; ++i) {
                if (!d_app_history_forward(&app->history)) break;
                moved = true;
            }
        }
        if (moved) show_history_page(app);
        else set_status(app, "No page in history");
        app_unref(app);
        return;
    }
    if (loaded->navigate_url) {
        char *next = g_strdup(loaded->navigate_url);
        bool replace = loaded->navigate_replace;
        DNavNavigationPolicy policy = loaded->navigate_policy;
        if (policy == D_NAV_POLICY_SAME) {
            free_load_result(loaded);
            if (page_uri_allowed(next))
                app_navigate(app, next, NULL, NULL, NULL, replace, false);
            else
                set_status(app, "Blocked navigation: not an address a page can be loaded from");
            g_free(next);
            app_unref(app);
            return;
        }
        if (policy == D_NAV_POLICY_BLOCK) {
            char *message = g_strdup_printf("Popup blocked: %s", next ? next : "window.open");
            set_status(app, message);
            g_free(message);
        } else if (next && external_uri_allowed(next)) {
            open_external(app, next);
        } else {
            set_status(app, "Popup blocked: not an address that can be opened externally");
        }
        g_free(next);
        g_free(loaded->navigate_url);
        loaded->navigate_url = NULL;
    }
    if (loaded->auth_url) {
        char *url = g_strdup(loaded->auth_url);
        char *host = g_strdup(loaded->auth_host ? loaded->auth_host : "");
        char *challenge = g_strdup(loaded->auth_challenge ? loaded->auth_challenge : "");
        bool replace = loaded->auth_replace;
        free_load_result(loaded);
        gtk_auth_prompt(app, url, host, challenge, replace);
        g_free(url); g_free(host); g_free(challenge);
        app_unref(app);
        return;
    }
    bool history_ok;
    const DAppPage *previous = d_app_history_current(&app->history);
    DViewMode view_mode = loaded->view_mode;
    if (view_mode == D_VIEW_BROWSE_THUMBNAILS &&
        (!loaded->browse_thumbnail_template_path || !*loaded->browse_thumbnail_template_path))
        view_mode = loaded->browse_template_path && *loaded->browse_template_path
                        ? D_VIEW_BROWSE : D_VIEW_READER;
    if (loaded->replace_current && previous) {
        history_ok = d_app_history_replace_current(&app->history, loaded->url,
                                                    loaded->template_path,
                                                    loaded->browse_template_path,
                                                    loaded->browse_thumbnail_template_path,
                                                    loaded->theme, loaded->zoom,
                                                    loaded->reading_width, view_mode,
                                                    loaded->thumbnail_size, page_dispose);
    } else {
        history_ok = d_app_history_push(&app->history, loaded->url,
                                        loaded->template_path,
                                        loaded->browse_template_path,
                                        loaded->browse_thumbnail_template_path,
                                        loaded->theme, loaded->zoom,
                                        loaded->reading_width, view_mode,
                                        loaded->thumbnail_size, page_dispose);
    }
    if (!history_ok) {
        free_load_result(loaded);
        set_status(app, "Unable to update navigation history");
        app_unref(app);
        return;
    }
    /* The history owns copies of these names now. */
    g_free(loaded->template_path);
    loaded->template_path = NULL;
    g_free(loaded->browse_template_path);
    loaded->browse_template_path = NULL;
    g_free(loaded->browse_thumbnail_template_path);
    loaded->browse_thumbnail_template_path = NULL;
    const DAppPage *page = d_app_history_current(&app->history);
    load_surface(app, page);
    gtk_window_set_title(GTK_WINDOW(app->window), page && page->url ? page->url : "Distill");
    set_status(app, loaded->challenge
                    ? "Access challenge: page content was not available"
                    : "Ready");
    app->session = loaded->session;
    loaded->session = NULL;
    if (app->session) {
        GtkAllocation allocation;
        gtk_widget_get_allocation(app->window, &allocation);
        app->viewport_width = allocation.width;
        app->viewport_height = allocation.height;
        app->viewport_sent_width = allocation.width;
        app->viewport_sent_height = allocation.height;
    }
    if (app->session && !app->session_source) {
        app->session_source = g_timeout_add(50, session_tick, app);
    }
    free_load_result(loaded);
    app_unref(app);
}

static void app_begin_load_body(App *app, const char *uri, const char *method,
                                const char *data, size_t data_length,
                                const char *content_type,
                                const char *auth_user, const char *auth_password,
                                bool replace_current, bool https_guessed)
{
    char *unwrapped = unwrap_redirect(uri);
    if (unwrapped) {
        app_begin_load_body(app, unwrapped, method, data, data_length, content_type,
                            auth_user, auth_password, replace_current, false);
        g_free(unwrapped);
        return;
    }
    media_release(app);
    if (!d_address_is_search(uri) && !page_uri_allowed(uri)) {
        set_status(app, "Navigation blocked: use an http(s), file, or local path URL");
        return;
    }
    app_end_session(app);
    LoadRequest *request = g_new0(LoadRequest, 1);
    request->url = g_strdup(uri);
    request->method = g_strdup(method ? method : "");
    request->data_length = data ? data_length : 0;
    request->data = g_malloc(request->data_length + 1);
    if (request->data_length) memcpy(request->data, data, request->data_length);
    request->data[request->data_length] = '\0';
    request->content_type = g_strdup(content_type ? content_type : "");
    request->auth_user = g_strdup(auth_user ? auth_user : "");
    request->auth_password = g_strdup(auth_password ? auth_password : "");
    request->theme = g_strdup(active_theme_id(app));
    request->zoom = active_zoom(app);
    request->reading_width = active_reader_width(app);
    const DAppPage *previous_page = d_app_history_current(&app->history);
    if (app->pending_view_mode_set) {
        request->view_mode = app->pending_view_mode;
        app->pending_view_mode_set = false;
    } else if (replace_current && previous_page) {
        request->view_mode = previous_page->view_mode;
    } else {
        request->view_mode = active_view_mode(app);
    }
    request->thumbnail_size = active_thumbnail_size(app);
    request->width = reader_page_width(app);
    request->progress = load_progress_new();
    load_progress_unref(app->progress);
    app->progress = load_progress_ref(request->progress);
    request->serial = ++app->load_serial;
    request->replace_current = replace_current;
    request->https_guessed = https_guessed;
    app->loading = true;
    app_ref(app);
    set_status(app, "Loading…");
    start_load_feedback(app);
    GTask *task = g_task_new(NULL, NULL, load_done, app);
    g_task_set_task_data(task, request, (GDestroyNotify)free_load_request);
    g_task_run_in_thread(task, load_worker);
    g_object_unref(task);
}

static void app_begin_load_auth(App *app, const char *uri, const char *method,
                                const char *data, const char *content_type,
                                const char *auth_user, const char *auth_password,
                                bool replace_current, bool https_guessed)
{
    app_begin_load_body(app, uri, method, data, data ? strlen(data) : 0, content_type,
                        auth_user, auth_password, replace_current, https_guessed);
}

static void app_begin_load(App *app, const char *uri, const char *method,
                           const char *data, const char *content_type,
                           bool replace_current, bool https_guessed)
{
    app_begin_load_auth(app, uri, method, data, content_type, NULL, NULL,
                        replace_current, https_guessed);
}

static void app_navigate_auth(App *app, const char *uri, const char *method,
                              const char *data, const char *content_type,
                              const char *auth_user, const char *auth_password,
                              bool replace_current, bool https_guessed)
{
    if (app->loading) {
        set_status(app, "A page is still loading");
        return;
    }
    app_begin_load_auth(app, uri, method, data, content_type, auth_user, auth_password,
                        replace_current, https_guessed);
}

static void app_navigate_body(App *app, const char *uri, const char *method,
                              const char *data, size_t data_length,
                              const char *content_type,
                              bool replace_current, bool https_guessed)
{
    if (app->loading) {
        set_status(app, "A page is still loading");
        return;
    }
    app_begin_load_body(app, uri, method, data, data_length, content_type,
                        NULL, NULL, replace_current, https_guessed);
}

static void app_navigate(App *app, const char *uri, const char *method,
                         const char *data, const char *content_type,
                         bool replace_current, bool https_guessed)
{
    app_navigate_auth(app, uri, method, data, content_type, NULL, NULL,
                      replace_current, https_guessed);
}

static void gtk_auth_prompt(App *app, const char *url, const char *host,
                            const char *challenge, bool replace_current)
{
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Authentication required", GTK_WINDOW(app->window),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Sign in", GTK_RESPONSE_OK, NULL);
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    char *summary = g_strdup_printf("Authentication required for %s\n%s",
                                    host ? host : "", challenge ? challenge : "");
    GtkWidget *label = gtk_label_new(summary);
    g_free(summary);
    GtkWidget *user = gtk_entry_new();
    GtkWidget *password = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(user), "Username");
    gtk_entry_set_placeholder_text(GTK_ENTRY(password), "Password");
    gtk_entry_set_visibility(GTK_ENTRY(password), FALSE);
    gtk_container_add(GTK_CONTAINER(area), label);
    gtk_container_add(GTK_CONTAINER(area), user);
    gtk_container_add(GTK_CONTAINER(area), password);
    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        char *name = g_strdup(gtk_entry_get_text(GTK_ENTRY(user)));
        char *secret = g_strdup(gtk_entry_get_text(GTK_ENTRY(password)));
        gtk_widget_destroy(dialog);
        app_navigate_auth(app, url, NULL, NULL, NULL, name, secret, replace_current, false);
        memset(secret, 0, strlen(secret));
        g_free(secret);
        g_free(name);
    } else {
        gtk_widget_destroy(dialog);
        set_status(app, "Authentication cancelled");
    }
}

/* Does this token name a place, or describe one? The address bar accepts
   both, and has to decide from a single string. The rule is the one browsers
   converged on, because users have learned it: a scheme, a path, or a dotted
   host is somewhere to go; a bare word or anything containing a space is
   something to look for. "dn.se" navigates, "kingfisher hunting" searches. A
   bare word that is also a hostname -- an intranet name, say -- is searched,
   and typing a scheme forces navigation. */
static bool entry_looks_like_url(const char *text)
{
    return d_address_looks_like_url(text);
}

/* Turn what was typed into something to fetch. When the scheme is this
   function's own guess rather than something the reader wrote, it says so:
   the engine is then allowed to correct it, and only then. */
static char *resolve_entry_input(const char *raw, bool *https_guessed)
{
    return d_address_resolve(raw, https_guessed);
}

static void url_activate(GtkWidget *widget, gpointer opaque)
{
    App *app = opaque;
    bool https_guessed = false;
    char *uri = resolve_entry_input(gtk_entry_get_text(GTK_ENTRY(widget)), &https_guessed);
    if (!uri) {
        set_status(app, "Type a URL or a search term");
        return;
    }
    app_navigate(app, uri, NULL, NULL, NULL, false, https_guessed);
    g_free(uri);
}

static void show_history_page(App *app)
{
    app_end_session(app);
    const DAppPage *page = d_app_history_current(&app->history);
    if (!page) return;
    load_surface(app, page);
    gtk_window_set_title(GTK_WINDOW(app->window), page->url);
    set_status(app, "Ready");
}

static const char *view_mode_status(DViewMode mode)
{
    if (mode == D_VIEW_BROWSE) return "Browse mode";
    if (mode == D_VIEW_BROWSE_THUMBNAILS) return "Browse with thumbnail";
    return "Reader mode";
}

static void set_view_mode(App *app, DViewMode next, bool persist)
{
    if (!app || app->loading || app->viewer_active) return;
    const DAppPage *page = d_app_history_current(&app->history);
    if (next == D_VIEW_BROWSE && page &&
        (!page->browse_template_path || !*page->browse_template_path)) {
        set_status(app, "This page has no Browse view");
        select_view_mode(app, page->view_mode);
        return;
    }
    if (persist) save_view_mode(next);
    select_view_mode(app, next);
    if (!page) {
        set_status(app, view_mode_status(next));
        return;
    }
    if (next == D_VIEW_BROWSE_THUMBNAILS &&
        ((!page->browse_thumbnail_template_path || !*page->browse_thumbnail_template_path) ||
         page->thumbnail_size != active_thumbnail_size(app))) {
        app->pending_view_mode = next;
        app->pending_view_mode_set = true;
        app_begin_load(app, page->url, NULL, NULL, NULL, true, false);
        return;
    }
    if (page->view_mode == next) {
        set_status(app, view_mode_status(next));
        return;
    }
    double scroll = app->vertical_adjustment
                        ? gtk_adjustment_get_value(app->vertical_adjustment) : 0;
    if (!d_app_history_set_view_mode(&app->history, next)) return;
    page = d_app_history_current(&app->history);
    load_surface(app, page);
    app->reader_scroll_y = scroll;
    schedule_reader_scroll_restore(app);
    gtk_window_set_title(GTK_WINDOW(app->window), page->url);
    set_status(app, view_mode_status(next));
}

static void toggle_browse_mode(App *app)
{
    DViewMode current = active_view_mode(app);
    DViewMode next = current == D_VIEW_READER ? D_VIEW_BROWSE
                     : current == D_VIEW_BROWSE ? D_VIEW_BROWSE_THUMBNAILS
                                                : D_VIEW_READER;
    set_view_mode(app, next, true);
}

static void apply_thumbnail_size(App *app, DThumbnailSize size, bool persist)
{
    if (!app) return;
    if (persist) save_thumbnail_size(size);
    select_thumbnail_size(app, size);
    const DAppPage *page = d_app_history_current(&app->history);
    char *message = g_strdup_printf("Thumbnail size: %s", d_thumbnail_size_label(size));
    if (!page) {
        set_status(app, message);
        g_free(message);
        return;
    }
    if (page->view_mode == D_VIEW_BROWSE_THUMBNAILS && page->thumbnail_size != size) {
        g_free(message);
        app_begin_load(app, page->url, NULL, NULL, NULL, true, false);
        return;
    }
    set_status(app, message);
    g_free(message);
}

static void back_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    App *app = opaque;
    if (app->loading) return;
    if (d_app_history_back(&app->history)) show_history_page(app);
}

static void forward_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    App *app = opaque;
    if (app->loading) return;
    if (d_app_history_forward(&app->history)) show_history_page(app);
}

/* Export the page the reader is showing.

   The reader template is already a self-contained HTML document -- one inline
   stylesheet, no scripts, no external references -- so exporting it is a copy
   rather than a second rendering. Markdown is converted from that same file
   by the engine, for the same reason: re-fetching the URL would export a
   different reading of an address that may have changed since, or that needs
   a session this export cannot reproduce. */
static void export_page(App *app, bool as_markdown)
{
    const DAppPage *page = d_app_history_current(&app->history);
    const char *template_path = d_app_page_template_path(page);
    if (!page || !*template_path) {
        set_status(app, "There is no page to export yet");
        return;
    }
    char *suggested = suggested_filename(page->url);
    char *dot = suggested ? strrchr(suggested, '.') : NULL;
    if (dot) *dot = '\0';
    if (!suggested || !*suggested) { g_free(suggested); suggested = g_strdup("page"); }
    char *name = g_strdup_printf("%s.%s", suggested, as_markdown ? "md" : "html");
    g_free(suggested);

    GtkWidget *chooser = gtk_file_chooser_dialog_new(as_markdown ? "Export as Markdown"
                                                                 : "Export as HTML",
                                                     GTK_WINDOW(app->window),
                                                     GTK_FILE_CHOOSER_ACTION_SAVE,
                                                     "Cancel", GTK_RESPONSE_CANCEL,
                                                     "Export", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(chooser), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(chooser), name);
    g_free(name);
    char *destination = NULL;
    if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_ACCEPT)
        destination = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
    gtk_widget_destroy(chooser);
    if (!destination) return;

    bool ok = false;
    char *message = NULL;
    if (!as_markdown) {
        GError *error = NULL;
        GFile *from = g_file_new_for_path(template_path);
        GFile *to = g_file_new_for_path(destination);
        ok = g_file_copy(from, to, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &error);
        if (!ok) message = g_strdup_printf("Could not export: %s",
                                           error ? error->message : "unknown error");
        if (error) g_error_free(error);
        g_object_unref(from);
        g_object_unref(to);
    } else {
        char *engine = engine_path();
        GPtrArray *arguments = g_ptr_array_new_with_free_func(g_free);
        add_arg(arguments, engine ? engine : "distill");
        add_arg(arguments, "--markdown-from");
        add_arg(arguments, template_path);
        add_arg(arguments, "--markdown");
        add_arg(arguments, destination);
        add_arg(arguments, "--url");
        add_arg(arguments, page->url);
        g_ptr_array_add(arguments, NULL);
        GError *error = NULL;
        gint wait_status = 0;
        gboolean spawned = g_spawn_sync(NULL, (char **)arguments->pdata, NULL,
                                        G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL,
                                        &wait_status, &error);
        ok = spawned && g_spawn_check_wait_status(wait_status, &error);
        if (!ok) message = g_strdup_printf("Could not export: %s",
                                           error ? error->message : "the engine failed");
        if (error) g_error_free(error);
        g_ptr_array_free(arguments, TRUE);
        g_free(engine);
    }
    if (ok) message = g_strdup_printf("Exported to %s", destination);
    set_status(app, message ? message : "Exported");
    g_free(message);
    g_free(destination);
}

static void export_html_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    export_page(opaque, false);
}

static void export_markdown_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    export_page(opaque, true);
}

static void external_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    App *app = opaque;
    const DAppPage *page = d_app_history_current(&app->history);
    if (page) open_external(app, page->url);
}

static void view_mode_changed(GtkCheckMenuItem *item, gpointer opaque)
{
    if (!gtk_check_menu_item_get_active(item)) return;
    App *app = opaque;
    if (app->updating_view_mode) return;
    int mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "distill-view-mode"));
    if (app->loading || app->viewer_active) {
        const DAppPage *page = d_app_history_current(&app->history);
        select_view_mode(app, page ? page->view_mode : active_view_mode(app));
        return;
    }
    set_view_mode(app, (DViewMode)mode, true);
}

static void thumbnail_size_changed(GtkCheckMenuItem *item, gpointer opaque)
{
    if (!gtk_check_menu_item_get_active(item)) return;
    App *app = opaque;
    if (app->updating_thumbnail_size) return;
    int size = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "distill-thumbnail-size"));
    if (app->loading) {
        const DAppPage *page = d_app_history_current(&app->history);
        select_thumbnail_size(app, page ? page->thumbnail_size : active_thumbnail_size(app));
        return;
    }
    apply_thumbnail_size(app, (DThumbnailSize)size, true);
}

static void theme_changed(GtkCheckMenuItem *item, gpointer opaque)
{
    if (!gtk_check_menu_item_get_active(item)) return;
    App *app = opaque;
    if (app->updating_theme || app->loading) return;
    const char *theme = g_object_get_data(G_OBJECT(item), "distill-theme-id");
    if (!valid_theme_id(theme)) return;
    save_theme(theme);
    update_form_style(app, theme, active_zoom(app));
    const DAppPage *page = d_app_history_current(&app->history);
    if (!page || strcmp(theme, page->theme) == 0) return;
    app_begin_load(app, page->url, NULL, NULL, NULL, true, false);
}

/* Zoom is laid out by the engine, not scaled after the fact, so changing it
   means rendering the page again. The current entry is replaced rather than
   pushed: the same page at another size is not somewhere else to go back to. */
static void apply_zoom(App *app, int zoom)
{
    if (!valid_zoom(zoom) || app->loading) return;
    if (zoom != active_zoom(app)) select_zoom(app, zoom);
    save_zoom(zoom);
    update_form_style(app, active_theme_id(app), zoom);
    char *message = g_strdup_printf("Zoom %d%%", zoom);
    set_status(app, message);
    g_free(message);
    const DAppPage *page = d_app_history_current(&app->history);
    if (!page || page->zoom == zoom) return;
    app_begin_load(app, page->url, NULL, NULL, NULL, true, false);
}

static void zoom_changed(GtkCheckMenuItem *item, gpointer opaque)
{
    if (!gtk_check_menu_item_get_active(item)) return;
    App *app = opaque;
    if (app->updating_zoom || app->loading) return;
    int zoom = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "distill-zoom"));
    apply_zoom(app, zoom);
}

/* Width is a template setting like zoom, so changing it reloads the current
   page in place. The zoom stays where it is; the two multiply in the layout. */
static void apply_reader_width(App *app, DReaderWidth width, bool persist)
{
    if (!app || width < D_READER_WIDTH_STANDARD || width >= D_READER_WIDTH_COUNT ||
        app->loading) return;
    if (width != active_reader_width(app)) select_reader_width(app, width);
    if (persist) save_reader_width(width);
    char *message = g_strdup_printf("Width: %s", d_reader_width_label(width));
    set_status(app, message);
    g_free(message);
    const DAppPage *page = d_app_history_current(&app->history);
    if (!page || page->reading_width == width) return;
    app_begin_load(app, page->url, NULL, NULL, NULL, true, false);
}

static void reader_width_changed(GtkCheckMenuItem *item, gpointer opaque)
{
    if (!gtk_check_menu_item_get_active(item)) return;
    App *app = opaque;
    if (app->updating_width || app->loading) return;
    DReaderWidth width = (DReaderWidth)GPOINTER_TO_INT(g_object_get_data(
        G_OBJECT(item), "distill-reader-width"));
    apply_reader_width(app, width, true);
}

/* Ctrl+= and Ctrl+- move through the offered levels rather than by a fixed
   percentage, so the keys and the menu can never disagree about where the
   reader is. The ends hold rather than wrap: zooming in past the largest step
   should do nothing, not drop the page back to the smallest. */
static void step_zoom(App *app, int direction)
{
    int next = zoom_step_level(active_zoom(app), direction);
    if (next == active_zoom(app)) return;
    apply_zoom(app, next);
}

/* Three ways to say what the browser opens with, and no dialog: the page you
   want is nearly always the page you are looking at, and the two fixed answers
   are the way back from it. */
static void start_page_chosen(App *app, const char *value, const char *description)
{
    save_start_page(value);
    char *message = g_strdup_printf("Start page: %s", description);
    set_status(app, message);
    g_free(message);
}

static void start_welcome_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    start_page_chosen(opaque, START_PAGE_WELCOME, "the welcome page");
}

static void start_blank_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    start_page_chosen(opaque, START_PAGE_BLANK, "blank");
}

static void start_current_clicked(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    App *app = opaque;
    const DAppPage *page = d_app_history_current(&app->history);
    if (!page || !page->url || !*page->url) {
        set_status(app, "No page to start with yet");
        return;
    }
    char *shown = display_url(page->url);
    start_page_chosen(app, page->url, shown);
    g_free(shown);
}

static GtkWidget *make_sections_button(App *app)
{
    GtkWidget *menu = gtk_menu_new();
    for (size_t i = 0; i < PAGE_SECTION_COUNT; ++i) {
        char *label = g_strdup_printf("%s    %s", page_sections[i].label,
                                      page_sections[i].shortcut);
        GtkWidget *item = gtk_menu_item_new_with_label(label);
        g_free(label);
        g_object_set_data(G_OBJECT(item), "distill-section-index",
                          GINT_TO_POINTER((gint)i));
        gtk_widget_set_sensitive(item, FALSE);
        g_signal_connect(item, "activate", G_CALLBACK(section_item_activate), app);
        app->section_items[i] = item;
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }

    GtkWidget *button = gtk_menu_button_new();
    set_clickable_cursor(button);
    GtkWidget *icon = gtk_image_new_from_icon_name("view-list-symbolic",
                                                   GTK_ICON_SIZE_BUTTON);
    gtk_button_set_image(GTK_BUTTON(button), icon);
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(button, "Page sections · Alt+0–6");
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(button), menu);
    gtk_widget_show_all(menu);
    return button;
}

static void search_engine_changed(GtkCheckMenuItem *item, gpointer opaque)
{
    if (!gtk_check_menu_item_get_active(item)) return;
    App *app = opaque;
    const char *id = g_object_get_data(G_OBJECT(item), "distill-search-id");
    const char *path = g_object_get_data(G_OBJECT(item), "distill-search-config");
    bool configured = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "distill-search-configured"));
    if (!configured) {
        char *message = g_strdup_printf("Add credentials to %s; Wiby remains selected",
                                         path && *path ? path : "the provider config file");
        set_status(app, message);
        g_free(message);
        DSearchProviders providers = d_search_providers_load();
        const DSearchProvider *selected = d_search_selected(&providers);
        if (selected) {
            d_search_select(selected->id);
            GtkWidget *menu = gtk_widget_get_parent(GTK_WIDGET(item));
            GList *choices = gtk_container_get_children(GTK_CONTAINER(menu));
            for (GList *at = choices; at; at = at->next) {
                const char *choice_id = g_object_get_data(G_OBJECT(at->data), "distill-search-id");
                if (choice_id && !strcmp(choice_id, selected->id))
                    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(at->data), TRUE);
            }
            g_list_free(choices);
        }
        d_search_providers_free(&providers);
        return;
    }
    if (!d_search_select(id)) set_status(app, "Could not save search engine selection");
    else {
        char *message = g_strdup_printf("Search engine: %s", gtk_menu_item_get_label(GTK_MENU_ITEM(item)));
        set_status(app, message);
        g_free(message);
    }
}

static void private_session_toggled(GtkCheckMenuItem *item, gpointer opaque)
{
    App *app = opaque;
    bool enabled = gtk_check_menu_item_get_active(item);
    if (enabled == private_session) return;
    private_session = enabled;
    save_private_session_setting(private_session);
    refresh_profile_paths();
    set_status(app, private_session ? "Private session: on" : "Private session: off");
}

static void clear_cookies_clicked(GtkMenuItem *item, gpointer opaque)
{
    (void)item;
    App *app = opaque;
    if (app->session) app_end_session(app);
    bool ok = d_settings_clear_cookies();
    if (private_session && private_cookies_path && g_file_test(private_cookies_path, G_FILE_TEST_EXISTS))
        ok = unlink(private_cookies_path) == 0 && ok;
    set_status(app, ok ? "Cookies cleared" : "Could not clear cookies");
}

static GtkWidget *make_settings_button(App *app)
{
    GtkWidget *menu = gtk_menu_new();
    GtkWidget *external = gtk_menu_item_new_with_label("Open externally");
    g_signal_connect(external, "activate", G_CALLBACK(external_clicked), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), external);

    DSearchProviders search_providers = d_search_providers_load();
    const DSearchProvider *selected_search = d_search_selected(&search_providers);
    GtkWidget *search_item = gtk_menu_item_new_with_label("Search engine");
    GtkWidget *search_menu = gtk_menu_new();
    GSList *search_group = NULL;
    for (size_t i = 0; i < search_providers.count; ++i) {
        const DSearchProvider *provider = &search_providers.items[i];
        GtkWidget *choice = gtk_radio_menu_item_new_with_label(search_group, provider->name);
        search_group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(choice));
        g_object_set_data_full(G_OBJECT(choice), "distill-search-id", g_strdup(provider->id), g_free);
        g_object_set_data_full(G_OBJECT(choice), "distill-search-config",
                               g_strdup(provider->config_path ? provider->config_path : ""), g_free);
        g_object_set_data(G_OBJECT(choice), "distill-search-configured",
                          GINT_TO_POINTER(provider->configured));
        if (selected_search && !strcmp(provider->id, selected_search->id))
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(choice), TRUE);
        g_signal_connect(choice, "activate", G_CALLBACK(search_engine_changed), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(search_menu), choice);
    }
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(search_item), search_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), search_item);
    d_search_providers_free(&search_providers);

    GtkWidget *export_item = gtk_menu_item_new_with_label("Export page");
    GtkWidget *export_menu = gtk_menu_new();
    GtkWidget *export_html = gtk_menu_item_new_with_label("As HTML\u2026");
    g_signal_connect(export_html, "activate", G_CALLBACK(export_html_clicked), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(export_menu), export_html);
    GtkWidget *export_markdown = gtk_menu_item_new_with_label("As Markdown\u2026");
    g_signal_connect(export_markdown, "activate", G_CALLBACK(export_markdown_clicked), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(export_menu), export_markdown);
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(export_item), export_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), export_item);

    GtkWidget *theme_item = gtk_menu_item_new_with_label("Theme");
    GtkWidget *theme_menu = gtk_menu_new();
    GSList *group = NULL;
    for (size_t i = 0; i < D_THEME_COUNT; ++i) {
        GtkWidget *item = gtk_radio_menu_item_new_with_label(group, d_themes[i].label);
        group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(item));
        g_object_set_data(G_OBJECT(item), "distill-theme-id", (gpointer)d_themes[i].id);
        app->theme_items[i] = item;
        g_signal_connect(item, "toggled", G_CALLBACK(theme_changed), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(theme_menu), item);
    }
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->theme_items[0]), TRUE);
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(theme_item), theme_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), theme_item);

    GtkWidget *view_item = gtk_menu_item_new_with_label("View mode");
    GtkWidget *view_menu = gtk_menu_new();
    GSList *view_group = NULL;
    for (int mode = D_VIEW_READER; mode <= D_VIEW_BROWSE_THUMBNAILS; ++mode) {
        GtkWidget *item = gtk_radio_menu_item_new_with_label(
            view_group, d_view_mode_label((DViewMode)mode));
        view_group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(item));
        g_object_set_data(G_OBJECT(item), "distill-view-mode", GINT_TO_POINTER(mode));
        app->view_mode_items[mode] = item;
        g_signal_connect(item, "toggled", G_CALLBACK(view_mode_changed), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(view_menu), item);
    }
    app->updating_view_mode = true;
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->view_mode_items[D_VIEW_READER]),
                                   TRUE);
    app->updating_view_mode = false;
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(view_item), view_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), view_item);

    GtkWidget *thumb_item = gtk_menu_item_new_with_label("Thumbnail size");
    GtkWidget *thumb_menu = gtk_menu_new();
    GSList *thumb_group = NULL;
    for (int size = D_THUMBNAIL_SMALL; size <= D_THUMBNAIL_LARGE; ++size) {
        GtkWidget *item = gtk_radio_menu_item_new_with_label(
            thumb_group, d_thumbnail_size_label((DThumbnailSize)size));
        thumb_group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(item));
        g_object_set_data(G_OBJECT(item), "distill-thumbnail-size", GINT_TO_POINTER(size));
        app->thumbnail_size_items[size] = item;
        g_signal_connect(item, "toggled", G_CALLBACK(thumbnail_size_changed), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(thumb_menu), item);
    }
    app->updating_thumbnail_size = true;
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->thumbnail_size_items[D_THUMBNAIL_MEDIUM]),
                                   TRUE);
    app->updating_thumbnail_size = false;
    app->thumbnail_size_item = thumb_item;
    gtk_widget_set_sensitive(thumb_item, FALSE);
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(thumb_item), thumb_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), thumb_item);

    GtkWidget *zoom_item = gtk_menu_item_new_with_label("Zoom");
    GtkWidget *zoom_menu = gtk_menu_new();
    GSList *zoom_group = NULL;
    for (int i = 0; i < ZOOM_LEVEL_COUNT; ++i) {
        char *label = zoom_levels[i] == ZOOM_DEFAULT
                          ? g_strdup_printf("%d%%    Ctrl+0", zoom_levels[i])
                          : g_strdup_printf("%d%%", zoom_levels[i]);
        GtkWidget *item = gtk_radio_menu_item_new_with_label(zoom_group, label);
        g_free(label);
        zoom_group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(item));
        g_object_set_data(G_OBJECT(item), "distill-zoom", GINT_TO_POINTER(zoom_levels[i]));
        app->zoom_items[i] = item;
        g_signal_connect(item, "toggled", G_CALLBACK(zoom_changed), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(zoom_menu), item);
    }
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(zoom_item), zoom_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), zoom_item);

    GtkWidget *width_item = gtk_menu_item_new_with_label("Width");
    GtkWidget *width_menu = gtk_menu_new();
    GSList *width_group = NULL;
    for (int i = 0; i < D_READER_WIDTH_COUNT; ++i) {
        GtkWidget *item = gtk_radio_menu_item_new_with_label(
            width_group, d_reader_width_label((DReaderWidth)i));
        width_group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(item));
        g_object_set_data(G_OBJECT(item), "distill-reader-width", GINT_TO_POINTER(i));
        app->width_items[i] = item;
        g_signal_connect(item, "toggled", G_CALLBACK(reader_width_changed), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(width_menu), item);
    }
    app->updating_width = true;
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->width_items[D_READER_WIDTH_STANDARD]),
                                   TRUE);
    app->updating_width = false;
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(width_item), width_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), width_item);

    GtkWidget *start_item = gtk_menu_item_new_with_label("Start page");
    GtkWidget *start_menu = gtk_menu_new();
    struct { const char *label; GCallback callback; } start_items[] = {
        {"Use the current page", G_CALLBACK(start_current_clicked)},
        {"Use the welcome page", G_CALLBACK(start_welcome_clicked)},
        {"Start blank", G_CALLBACK(start_blank_clicked)}
    };
    for (size_t i = 0; i < sizeof start_items / sizeof start_items[0]; ++i) {
        GtkWidget *item = gtk_menu_item_new_with_label(start_items[i].label);
        g_signal_connect(item, "activate", start_items[i].callback, app);
        gtk_menu_shell_append(GTK_MENU_SHELL(start_menu), item);
    }
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(start_item), start_menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), start_item);

    GtkWidget *private_item = gtk_check_menu_item_new_with_label("Private session");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(private_item), private_session);
    g_signal_connect(private_item, "toggled", G_CALLBACK(private_session_toggled), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), private_item);

    GtkWidget *clear_item = gtk_menu_item_new_with_label("Clear cookies");
    g_signal_connect(clear_item, "activate", G_CALLBACK(clear_cookies_clicked), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), clear_item);

    GtkWidget *button = gtk_menu_button_new();
    set_clickable_cursor(button);
    GtkWidget *icon = gtk_image_new_from_icon_name("preferences-system-symbolic",
                                                   GTK_ICON_SIZE_BUTTON);
    gtk_button_set_image(GTK_BUTTON(button), icon);
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(button, "Settings");
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(button), menu);
    gtk_widget_show_all(menu);
    return button;
}

static GtkWidget *make_navigation_button(const char *icon_name, const char *tooltip,
                                         GCallback callback, App *app)
{
    GtkWidget *button = gtk_button_new();
    set_clickable_cursor(button);
    GtkWidget *icon = gtk_image_new_from_icon_name(icon_name, GTK_ICON_SIZE_LARGE_TOOLBAR);
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 26);
    gtk_button_set_image(GTK_BUTTON(button), icon);
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(button, tooltip);
    g_signal_connect(button, "clicked", callback, app);
    return button;
}

static void app_destroy(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    App *app = opaque;
    app->closing = true;
    if (app->transport_tick_id) { g_source_remove(app->transport_tick_id); app->transport_tick_id = 0; }
    media_release(app);
    cancel_reader_scroll_restore(app);
    cancel_engine_resize(app);
    cancel_relayout(app);
    stop_load_feedback(app);
    app_end_session(app);
    release_surface(app);
    if (app->document) d_page_destroy(app->document);
    app->document = NULL;
    clear_controls(app);
    app->text_boxes = NULL;
    app->text_count = 0;
    g_clear_pointer(&app->find_matches, g_free);
    if (app->form_css_provider) {
        GdkScreen *screen = gtk_widget_get_screen(app->window);
        if (screen)
            gtk_style_context_remove_provider_for_screen(
                screen, GTK_STYLE_PROVIDER(app->form_css_provider));
        g_object_unref(app->form_css_provider);
        app->form_css_provider = NULL;
    }
    d_app_history_clear(&app->history, page_dispose);
    if (app->page_media) g_ptr_array_free(app->page_media, TRUE);
    if (app->page_media_descriptions) g_ptr_array_free(app->page_media_descriptions, TRUE);
    forget_viewer_image(app);
    g_application_quit(app->application);
    app_unref(app);
}

/* Embedded PNGs let GTK set _NET_WM_ICON on X11, including when Distill runs
   from an extracted archive. Wayland uses the installed org.distill.Reader
   desktop entry and its icon theme assets. */
static void install_window_icon(void)
{
    GList *icons = NULL;
    for (size_t i = 0; i < sizeof distill_icon_pngs / sizeof distill_icon_pngs[0]; ++i) {
        GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
        GError *error = NULL;
        if (gdk_pixbuf_loader_write(loader, distill_icon_pngs[i].data,
                                    distill_icon_pngs[i].length, &error) &&
            gdk_pixbuf_loader_close(loader, &error)) {
            GdkPixbuf *pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
            if (pixbuf) icons = g_list_prepend(icons, g_object_ref(pixbuf));
        } else {
            /* One size failing is not a reason to go without an icon. */
            if (error) g_warning("icon: %s", error->message);
            gdk_pixbuf_loader_close(loader, NULL);
        }
        if (error) g_error_free(error);
        g_object_unref(loader);
    }
    if (!icons) return;
    gtk_window_set_default_icon_list(icons);
    g_list_free_full(icons, g_object_unref);
}

static void app_activate(GtkApplication *application, gpointer opaque)
{
    const char *initial_url = opaque;
    install_window_icon();
    private_session = load_private_session_setting();
    refresh_profile_paths();
    char *saved_theme = load_saved_theme();
    int saved_zoom = load_saved_zoom();
    DReaderWidth saved_width = load_saved_reader_width();
    DViewMode saved_view_mode = load_saved_view_mode();
    DThumbnailSize saved_thumbnail_size = load_saved_thumbnail_size();
    App *app = g_new0(App, 1);
    app->application = G_APPLICATION(application);
    app->references = 1;
    d_app_history_init(&app->history);

    app->window = gtk_application_window_new(application);
    gtk_window_set_default_size(GTK_WINDOW(app->window), 1080, 800);
    gtk_window_set_title(GTK_WINDOW(app->window), "Distill");
    g_signal_connect(app->window, "destroy", G_CALLBACK(app_destroy), app);
    g_signal_connect(app->window, "key-press-event", G_CALLBACK(window_key_press), app);
    g_signal_connect(app->window, "size-allocate", G_CALLBACK(window_size_allocate), app);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app->window), root);
    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(toolbar, 8);
    gtk_widget_set_margin_end(toolbar, 8);
    gtk_widget_set_margin_top(toolbar, 8);
    gtk_widget_set_margin_bottom(toolbar, 8);
    gtk_box_pack_start(GTK_BOX(root), toolbar, FALSE, FALSE, 0);

    app->back_button = make_navigation_button("go-previous-symbolic", "Back",
                                              G_CALLBACK(back_clicked), app);
    app->forward_button = make_navigation_button("go-next-symbolic", "Forward",
                                                  G_CALLBACK(forward_clicked), app);
    gtk_widget_set_sensitive(app->back_button, FALSE);
    gtk_widget_set_sensitive(app->forward_button, FALSE);
    gtk_box_pack_start(GTK_BOX(toolbar), app->back_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), app->forward_button, FALSE, FALSE, 0);
    app->url_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->url_entry), "Enter an http(s) URL or local HTML file");
    gtk_widget_set_hexpand(app->url_entry, TRUE);
    g_signal_connect(app->url_entry, "activate", G_CALLBACK(url_activate), app);
    gtk_box_pack_start(GTK_BOX(toolbar), app->url_entry, TRUE, TRUE, 0);
    app->section_button = make_sections_button(app);
    gtk_box_pack_start(GTK_BOX(toolbar), app->section_button, FALSE, FALSE, 0);
    app->settings_button = make_settings_button(app);
    gtk_box_pack_start(GTK_BOX(toolbar), app->settings_button, FALSE, FALSE, 0);

    app->find_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(app->find_bar, 8);
    gtk_widget_set_margin_end(app->find_bar, 8);
    gtk_widget_set_margin_bottom(app->find_bar, 6);
    app->find_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->find_entry), "Find on this page");
    gtk_widget_set_hexpand(app->find_entry, TRUE);
    app->find_status = gtk_label_new("");
    GtkWidget *find_previous = gtk_button_new_with_label("Previous");
    GtkWidget *find_next = gtk_button_new_with_label("Next");
    GtkWidget *find_close_button = gtk_button_new_with_label("Close");
    set_clickable_cursor(find_previous);
    set_clickable_cursor(find_next);
    set_clickable_cursor(find_close_button);
    gtk_box_pack_start(GTK_BOX(app->find_bar), app->find_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(app->find_bar), app->find_status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app->find_bar), find_previous, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app->find_bar), find_next, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app->find_bar), find_close_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), app->find_bar, FALSE, FALSE, 0);
    g_signal_connect(app->find_entry, "changed", G_CALLBACK(find_entry_changed), app);
    g_signal_connect(app->find_entry, "activate", G_CALLBACK(find_entry_activate), app);
    g_signal_connect(find_previous, "clicked", G_CALLBACK(find_previous_clicked), app);
    g_signal_connect(find_next, "clicked", G_CALLBACK(find_next_clicked), app);
    g_signal_connect_swapped(find_close_button, "clicked", G_CALLBACK(find_close), app);
    /* The find bar is opened explicitly with Ctrl+F. Without no_show_all the
       window-wide show_all below makes it visible on every launch and puts
       its entry in the focus chain ahead of the address bar. */
    gtk_widget_set_no_show_all(app->find_bar, TRUE);
    gtk_widget_hide(app->find_bar);
    select_zoom(app, saved_zoom);
    select_reader_width(app, saved_width);
    update_form_style(app, saved_theme, saved_zoom);
    select_theme_id(app, saved_theme);
    select_view_mode(app, saved_view_mode);
    select_thumbnail_size(app, saved_thumbnail_size);
    g_free(saved_theme);

    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    app->vertical_adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scrolled));
    g_signal_connect(app->vertical_adjustment, "value-changed",
                     G_CALLBACK(scroll_value_changed), app);
    /* The horizontal adjustment's page size is the visible width whatever the
       page requested, which is what the span is measured against. */
    app->horizontal_adjustment = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(scrolled));
    g_signal_connect(app->horizontal_adjustment, "changed",
                     G_CALLBACK(viewport_width_changed), app);
    gtk_style_context_add_class(gtk_widget_get_style_context(scrolled), "distill-desk");
    gtk_box_pack_start(GTK_BOX(root), scrolled, TRUE, TRUE, 0);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_widget_add_events(overlay, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                          GDK_POINTER_MOTION_MASK | GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(overlay, "button-release-event", G_CALLBACK(overlay_button_release), app);
    g_signal_connect(overlay, "button-press-event", G_CALLBACK(overlay_button_press), app);
    g_signal_connect(overlay, "motion-notify-event", G_CALLBACK(overlay_motion_notify), app);
    gtk_container_add(GTK_CONTAINER(scrolled), overlay);
    app->event_box = gtk_event_box_new();
    /* Focusable so that entering viewer mode can take the keys away from the
       address bar: an event box cannot hold focus by default, and
       gtk_widget_grab_focus on a widget that cannot is a no-op. */
    gtk_widget_set_can_focus(app->event_box, TRUE);
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(app->event_box), FALSE);
    gtk_event_box_set_above_child(GTK_EVENT_BOX(app->event_box), TRUE);
    gtk_widget_set_halign(app->event_box, GTK_ALIGN_CENTER);
    gtk_widget_add_events(app->event_box, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                          GDK_POINTER_MOTION_MASK | GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(app->event_box, "button-release-event", G_CALLBACK(page_button_release), app);
    g_signal_connect(app->event_box, "button-press-event", G_CALLBACK(page_button_press), app);
    g_signal_connect(app->event_box, "motion-notify-event", G_CALLBACK(page_motion_notify), app);
    app->drawing_area = gtk_drawing_area_new();

    g_signal_connect(app->drawing_area, "draw", G_CALLBACK(draw_page), app);
    gtk_container_add(GTK_CONTAINER(app->event_box), app->drawing_area);
    gtk_container_add(GTK_CONTAINER(overlay), app->event_box);
    app->form_layer = gtk_fixed_new();
    gtk_widget_set_can_focus(app->form_layer, FALSE);
    gtk_widget_set_halign(app->form_layer, GTK_ALIGN_CENTER);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), app->form_layer);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), app->form_layer, FALSE);
    set_surface_size(app, reader_page_width(app), PAGE_HEIGHT);

    app->transfer_row = build_transfer_row(app);
    gtk_box_pack_start(GTK_BOX(root), app->transfer_row, FALSE, FALSE, 0);
    app->transport_row = build_transport_row(app);
    gtk_box_pack_start(GTK_BOX(root), app->transport_row, FALSE, FALSE, 0);
    /* One tick drives the handle. The core is never asked to call into the
       front end, and the front end never blocks on the core. */
    app->transport_tick_id = g_timeout_add(200, transport_tick, app);

    GtkWidget *status_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(status_row, 10);
    gtk_widget_set_margin_top(status_row, 5);
    gtk_widget_set_margin_bottom(status_row, 5);
    app->spinner = gtk_spinner_new();
    /* Shown only while something is running: a spinner that is always there
       says nothing, and one that is there but still says the wrong thing. */
    gtk_widget_set_no_show_all(app->spinner, TRUE);
    gtk_box_pack_start(GTK_BOX(status_row), app->spinner, FALSE, FALSE, 0);
    app->status = gtk_label_new("Ready");
    gtk_widget_set_halign(app->status, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(status_row), app->status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), status_row, FALSE, FALSE, 0);
    gtk_widget_show_all(app->window);
    gtk_widget_hide(app->find_bar);
    gtk_widget_grab_focus(app->url_entry);
    /* A URL on the command line is what the reader asked for now; the setting
       is what they asked for in general, and only stands in when there is no
       other instruction. */
    if (initial_url && *initial_url) {
        app_begin_load(app, initial_url, NULL, NULL, NULL, false, false);
    } else {
        char *start = start_page_url();
        if (start) app_begin_load(app, start, NULL, NULL, NULL, false, false);
        g_free(start);
    }
}

static bool expect_resolved(const char *input, const char *expected)
{
    char *got = resolve_entry_input(input, NULL);
    bool ok = (!expected && !got) || (expected && got && strcmp(got, expected) == 0);
    if (!ok) {
        fprintf(stderr, "address bar: %s -> %s, expected %s\n",
                input, got ? got : "(nothing)", expected ? expected : "(nothing)");
    }
    g_free(got);
    return ok;
}

static bool run_coordinate_self_test(void)
{
    /* The link "Matematisk modell kan förklara resultat" sits at document
       y=1296 on one dn.se front page. Scrolled 400px down, the pointer is at
       viewport y=896. Reading that as document space and adding the scroll
       again lands at 1696 -- a different part of the page, which is why every
       click below the fold missed while clicks at the very top worked. */
    bool ok = true;
    if (document_y_from(17664, 17664, 400, 896) != 896) {
        fprintf(stderr, "coords: scrolled child must already be document space\n");
        ok = false;
    }
    if (document_y_from(17664, 1100, 400, 896) != 1296) {
        fprintf(stderr, "coords: viewport-sized widget must gain the scroll offset\n");
        ok = false;
    }
    /* At the top of the page both readings agree, which is what hid this. */
    if (document_y_from(17664, 17664, 0, 300) != document_y_from(17664, 1100, 0, 300)) {
        fprintf(stderr, "coords: readings must agree at scroll 0\n");
        ok = false;
    }
    return ok;
}

/* Which https:// the engine is allowed to step down from. Only the one this
   function invented for a bare hostname: a scheme the reader wrote, or one
   that came from a link, is an instruction and stands. */
static bool expect_guess(const char *input, bool expected)
{
    bool guessed = !expected;
    char *got = resolve_entry_input(input, &guessed);
    bool ok = guessed == expected;
    if (!ok) {
        fprintf(stderr, "address bar: %s -> %s, guessed=%d, expected %d\n",
                input, got ? got : "(nothing)", (int)guessed, (int)expected);
    }
    g_free(got);
    return ok;
}

static bool run_address_bar_self_test(void)
{
    const char *search = "distill-search://wiby/?q=";
    char *kingfisher = g_strconcat(search, "kingfisher+hunting", NULL);
    char *bare = g_strconcat(search, "kingfisher", NULL);
    char *punctuated = g_strconcat(search, "what+is+a+c%2B%2B+lambda%3F", NULL);
    char *version = g_strconcat(search, "3.14", NULL);
    bool ok =
        /* A dotted host is somewhere to go. */
        expect_resolved("dn.se", "https://dn.se") &&
        expect_resolved("  dn.se  ", "https://dn.se") &&
        expect_resolved("www.bbc.com/news", "https://www.bbc.com/news") &&
        expect_resolved("example.com/a?b=c#d", "https://example.com/a?b=c#d") &&
        /* An explicit scheme is always honoured, including for a file. */
        expect_resolved("http://example.com/", "http://example.com/") &&
        expect_resolved("https://dn.se", "https://dn.se") &&
        expect_resolved("file:///tmp/page.html", "file:///tmp/page.html") &&
        expect_resolved("/tmp/page.html", "/tmp/page.html") &&
        expect_resolved("./page.html", "./page.html") &&
        /* Loopback gets http: there is no certificate to present. */
        expect_resolved("localhost:8080", "http://localhost:8080") &&
        expect_resolved("127.0.0.1:8877/account", "http://127.0.0.1:8877/account") &&
        /* Anything with a space, or a bare word, is a search. */
        expect_resolved("kingfisher hunting", kingfisher) &&
        expect_resolved("kingfisher", bare) &&
        expect_resolved("what is a c++ lambda?", punctuated) &&
        /* A version number is not a hostname, but an address is. */
        expect_resolved("3.14", version) &&
        expect_resolved("192.168.1.10", "https://192.168.1.10") &&
        /* Nothing typed is not a search for nothing. */
        expect_resolved("", NULL) &&
        expect_resolved("   ", NULL) &&
        /* A bare hostname got its scheme from here, so the engine may correct
           it when the host turns out to serve no TLS at all. */
        expect_guess("dn.se", true) &&
        expect_guess("www.bbc.com/news", true) &&
        /* Everything else already had one. */
        expect_guess("https://dn.se", false) &&
        expect_guess("http://example.com/", false) &&
        expect_guess("file:///tmp/page.html", false) &&
        expect_guess("localhost:8080", false) &&
        expect_guess("kingfisher hunting", false) &&
        expect_guess("", false);
    g_free(kingfisher); g_free(bare); g_free(punctuated); g_free(version);
    return ok;
}

static bool run_redirect_self_test(void)
{
    char *target = unwrap_redirect(
        "https://duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fa%2Db&rut=abc");
    bool ok = target && strcmp(target, "https://example.com/a-b") == 0;
    if (!ok) fprintf(stderr, "redirect: got %s\n", target ? target : "(nothing)");
    g_free(target);
    /* Anything that is not one of those wrappers must be left alone. */
    char *untouched = unwrap_redirect("https://example.com/l/?uddg=x");
    ok = ok && untouched == NULL;
    g_free(untouched);
    return ok;
}

/* A solid PNG, written with stored-deflate blocks so the self-test can make
   one without pulling in an encoder. */
static bool write_solid_test_png(const char *path, int width, int height)
{
    size_t row = (size_t)width * 3 + 1, raw_length = row * (size_t)height;
    unsigned char *raw = g_malloc(raw_length);
    for (int y = 0; y < height; ++y) {
        unsigned char *line = raw + (size_t)y * row;
        line[0] = 0;
        for (int x = 0; x < width; ++x) {
            line[1 + x * 3] = 0x30; line[2 + x * 3] = 0x70; line[3 + x * 3] = 0xb0;
        }
    }
    GByteArray *stream = g_byte_array_new();
    g_byte_array_append(stream, (const guint8 *)"\x78\x01", 2);
    size_t left = raw_length, offset = 0;
    do {
        size_t take = left > 65535 ? 65535 : left;
        guint8 block[5] = {(guint8)((left - take) ? 0 : 1),
                           (guint8)(take & 0xff), (guint8)(take >> 8),
                           (guint8)(~take & 0xff), (guint8)((~take >> 8) & 0xff)};
        g_byte_array_append(stream, block, 5);
        g_byte_array_append(stream, raw + offset, (guint)take);
        offset += take; left -= take;
    } while (left);
    unsigned long s1 = 1, s2 = 0;
    for (size_t i = 0; i < raw_length; ++i) { s1 = (s1 + raw[i]) % 65521; s2 = (s2 + s1) % 65521; }
    unsigned long adler = (s2 << 16) | s1;
    guint8 tail[4] = {(guint8)(adler >> 24), (guint8)(adler >> 16), (guint8)(adler >> 8), (guint8)adler};
    g_byte_array_append(stream, tail, 4);
    g_free(raw);

    GByteArray *out = g_byte_array_new();
    g_byte_array_append(out, (const guint8 *)"\x89PNG\r\n\x1a\n", 8);
    guint8 ihdr[13] = {(guint8)(width >> 24), (guint8)(width >> 16), (guint8)(width >> 8), (guint8)width,
                       (guint8)(height >> 24), (guint8)(height >> 16), (guint8)(height >> 8), (guint8)height,
                       8, 2, 0, 0, 0};
    const char *types[3] = {"IHDR", "IDAT", "IEND"};
    const guint8 *bodies[3] = {ihdr, stream->data, NULL};
    size_t lengths[3] = {sizeof(ihdr), stream->len, 0};
    for (int i = 0; i < 3; ++i) {
        size_t length = lengths[i];
        guint8 size[4] = {(guint8)(length >> 24), (guint8)(length >> 16), (guint8)(length >> 8), (guint8)length};
        g_byte_array_append(out, size, 4);
        guint start = out->len;
        g_byte_array_append(out, (const guint8 *)types[i], 4);
        if (length) g_byte_array_append(out, bodies[i], (guint)length);
        guint32 check = crc32(0, out->data + start, out->len - start);
        guint8 crc[4] = {(guint8)(check >> 24), (guint8)(check >> 16), (guint8)(check >> 8), (guint8)check};
        g_byte_array_append(out, crc, 4);
    }
    g_byte_array_free(stream, TRUE);
    bool ok = g_file_set_contents(path, (const char *)out->data, out->len, NULL);
    g_byte_array_free(out, TRUE);
    return ok;
}

/* The URL behind one of the viewer's navigation links, as a click would
   resolve it: entity references and all, because the page is HTML and the
   renderer decodes it before the shell ever sees the href. */
static char *viewer_nav_target(const char *html, const char *label)
{
    char *needle = g_strdup_printf(">%s</a>", label);
    const char *end = strstr(html, needle);
    g_free(needle);
    if (!end) return NULL;
    const char *open = end;
    while (open > html && strncmp(open, "<a href=\"", 9) != 0) --open;
    if (strncmp(open, "<a href=\"", 9) != 0) return NULL;
    open += 9;
    const char *close = strchr(open, '"');
    if (!close || close > end) return NULL;
    char *raw = g_strndup(open, (size_t)(close - open));
    char *decoded = NULL;
    if (g_str_has_prefix(raw, MEDIA_SCHEME)) {
        /* g_markup escaped it on the way in; undo exactly that much. */
        char **parts = g_strsplit(raw + strlen(MEDIA_SCHEME), "&amp;", -1);
        decoded = g_strjoinv("&", parts);
        g_strfreev(parts);
    }
    g_free(raw);
    return decoded;
}

/* Walking the page's images was wrong in a way no smoke test would show: an
   unknown URL resolved to index 0, so every step after the first came back to
   the start, and Next appearing only once Previous existed moved the control
   out from under the pointer. Both are index arithmetic over a list, so both
   can be walked here without a window.

   The walk reads each step's destination out of the page the viewer actually
   generates, rather than calling the step function directly: that is what a
   reader clicking Next does, and it is the part that was broken. */
static bool run_viewer_walk_self_test(void)
{
    const char *urls[] = {
        "https://static.example.test/a/one.png?io=1&width=640",
        "https://static.example.test/a/two.jpg?io=1&width=640",
        "https://static.example.test/a/three.webp",
        "https://static.example.test/a/four.png?q=a&r=b",
    };
    const int count = (int)(sizeof(urls) / sizeof(urls[0]));
    App probe = {0};
    probe.page_media = g_ptr_array_new_with_free_func(g_free);
    for (int i = 0; i < count; ++i) g_ptr_array_add(probe.page_media, g_strdup(urls[i]));

    bool ok = true;
    /* Forwards from the first to the last, one Next at a time. */
    int at = 0;
    for (int step = 0; step < count - 1; ++step) {
        probe.viewer_index = at;
        char *html = viewer_html(&probe, urls[at], NULL, "no fetch in a self-test");
        char *target = viewer_nav_target(html, "Next");
        int resolved = target ? media_index_of(&probe, target) : -1;
        if (resolved != at + 1) {
            fprintf(stderr, "viewer walk: Next from %d resolved to %d (%s)\n",
                    at, resolved, target ? target : "no link");
            ok = false;
        }
        g_free(target);
        g_free(html);
        if (resolved < 0) break;
        at = resolved;
    }
    if (at != count - 1) {
        fprintf(stderr, "viewer walk: reached image %d of %d\n", at + 1, count);
        ok = false;
    }

    /* And backwards, which is where "Previous from the last goes to the
       first" would show up. */
    for (int step = 0; step < count - 1; ++step) {
        probe.viewer_index = at;
        char *html = viewer_html(&probe, urls[at], NULL, "no fetch in a self-test");
        char *target = viewer_nav_target(html, "Previous");
        int resolved = target ? media_index_of(&probe, target) : -1;
        if (resolved != at - 1) {
            fprintf(stderr, "viewer walk: Previous from %d resolved to %d (%s)\n",
                    at, resolved, target ? target : "no link");
            ok = false;
        }
        g_free(target);
        g_free(html);
        if (resolved < 0) break;
        at = resolved;
    }
    if (at != 0) { fprintf(stderr, "viewer walk: came back to image %d\n", at + 1); ok = false; }

    /* The ends offer no link in that direction, and say so rather than
       dropping the label and moving the other one. */
    probe.viewer_index = 0;
    char *first = viewer_html(&probe, urls[0], NULL, "x");
    char *back = viewer_nav_target(first, "Previous");
    if (back) { fprintf(stderr, "viewer walk: the first image offered Previous\n"); ok = false; }
    if (!strstr(first, ">Previous<")) { fprintf(stderr, "viewer walk: Previous label missing\n"); ok = false; }
    g_free(back); g_free(first);

    probe.viewer_index = count - 1;
    char *last = viewer_html(&probe, urls[count - 1], NULL, "x");
    char *onward = viewer_nav_target(last, "Next");
    if (onward) { fprintf(stderr, "viewer walk: the last image offered Next\n"); ok = false; }
    if (!strstr(last, ">Next<")) { fprintf(stderr, "viewer walk: Next label missing\n"); ok = false; }
    g_free(onward); g_free(last);

    /* An image the page never listed has no position and no neighbours. */
    if (media_index_of(&probe, "https://static.example.test/a/absent.png") != -1) {
        fprintf(stderr, "viewer walk: an unlisted image was placed in the list\n");
        ok = false;
    }
    g_ptr_array_free(probe.page_media, TRUE);
    return ok;
}

/* Viewer mode is mouse-and-eye work that a headless test cannot click, but
   the two decisions behind it are ordinary functions: which destinations are
   the shell's own rather than somewhere to navigate, and what a URL looks like
   once it has been cut down to fit. */
static bool run_media_self_test(void)
{
    bool ok = true;

    char *shown = display_url("https://cdn.example.com/a/photo.jpg");
    ok = shown && strcmp(shown, "cdn.example.com/a/photo.jpg") == 0 && ok;
    if (!shown || strcmp(shown, "cdn.example.com/a/photo.jpg")) 
        fprintf(stderr, "display_url: short URL became %s\n", shown ? shown : "(nothing)");
    g_free(shown);

    /* A URL past the budget keeps its host and its file name, loses the
       middle, and comes back short enough to lay out. */
    const char *long_url =
        "https://cdn.example.com/2026/09/15/assets/rendition/cache/"
        "8f2a1c9e4b7d6053a1f8/harbour-at-dawn-full-bleed.jpg";
    shown = display_url(long_url);
    ok = shown && g_str_has_prefix(shown, "cdn.example.com") && ok;
    ok = shown && g_str_has_suffix(shown, "harbour-at-dawn-full-bleed.jpg") && ok;
    ok = shown && g_utf8_strlen(shown, -1) <= DISPLAY_URL_BUDGET + 1 && ok;
    if (!ok) fprintf(stderr, "display_url: long URL became %s\n", shown ? shown : "(nothing)");
    g_free(shown);

    /* The internal destinations must never be treated as pages to fetch. */
    ok = !page_uri_allowed(MEDIA_SCHEME "https://example.com/a.png") && ok;
    ok = !page_uri_allowed(CLOSE_URI) && ok;
    ok = !external_uri_allowed(MEDIA_SCHEME "https://example.com/a.png") && ok;
    ok = !page_uri_allowed(MEDIA_PLAY_SCHEME "https://example.com/a.mp3") && ok;
    ok = !page_uri_allowed(MEDIA_DOWNLOAD_SCHEME "https://example.com/a.mp3") && ok;
    ok = !page_uri_allowed(MEDIA_OPEN_SCHEME "https://example.com/a.mp4") && ok;
    ok = !external_uri_allowed(MEDIA_PLAY_SCHEME "https://example.com/a.mp3") && ok;
    if (!ok) fprintf(stderr, "media: an internal destination was treated as a URL\n");

    /* The payload inside a media action still has to clear the allowlist: the
       action scheme is the shell's own, what it carries is the page's. */
    ok = external_uri_allowed("https://example.com/a.mp3") && ok;
    ok = !external_uri_allowed("file:///etc/passwd") && ok;
    ok = !external_uri_allowed("javascript:alert(1)") && ok;
    if (!ok) fprintf(stderr, "media: a media action carried an unsupported scheme\n");

    /* The audio core starts idle and refuses what it cannot decode, so a
       reader who never asks for audio never has a device opened for them. */
    MediaAudioState audio_state;
    media_audio_snapshot(&audio_state);
    ok = (audio_state.phase == MEDIA_AUDIO_STOPPED) && ok;
    ok = !media_audio_open_silent("/nonexistent/not-a-file.mp3", "missing") && ok;
    media_audio_close();
    if (!ok) fprintf(stderr, "media: the audio core did not start idle\n");

    /* Viewer mode's page, laid out by the renderer the shell actually uses.
       Markup and renderer have to agree about the image or the reader gets an
       empty frame, and that agreement is checkable without a window: a
       document holding a 600x400 image is at least 400 tall, and one that
       failed to find the image is nowhere near. */
    App probe = {0};
    probe.page_media = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(probe.page_media, g_strdup("https://example.test/photo.png"));
    char *source = NULL;
    int descriptor = g_file_open_tmp("distill-selftest-XXXXXX.png", &source, NULL);
    bool checked = false;
    if (descriptor >= 0) {
        close(descriptor);
        if (write_solid_test_png(source, 600, 400)) {
            char *html = viewer_html(&probe, "https://example.test/photo.png", source, NULL);
            const char *font_dir = shell_font_dir();
            int height = d_page_measure_height(html,
                                                d_reader_width_page_px(D_READER_WIDTH_STANDARD),
                                                font_dir);
            checked = true;
            if (height < 400) {
                fprintf(stderr, "viewer: a 600x400 image laid out %d tall\n", height);
                ok = false;
            }
            /* And the page must offer the ways back out of it. */
            if (!strstr(html, CLOSE_URI)) {
                fprintf(stderr, "viewer: no way to close the image\n");
                ok = false;
            }
            g_free(html);
        }
        unlink(source);
    }
    /* A skipped check is a failed check: this is the assertion that would
       have caught the image not being drawn at all. */
    if (!checked) {
        fprintf(stderr, "viewer: could not stage a test image, check skipped\n");
        ok = false;
    }
    g_free(source);
    g_ptr_array_free(probe.page_media, TRUE);

    ok = run_viewer_walk_self_test() && ok;
    return ok;
}

/* The keys and the menu read the same table, so what this checks is the part
   that can still be wrong: the ends hold, and an unknown saved value lands on
   the default rather than off the end of the table. */
static bool run_zoom_self_test(void)
{
    bool ok = true;
    if (zoom_levels[0] >= ZOOM_DEFAULT || zoom_levels[ZOOM_LEVEL_COUNT - 1] <= ZOOM_DEFAULT) {
        fprintf(stderr, "zoom: the default is not inside the offered levels\n");
        ok = false;
    }
    if (!valid_zoom(ZOOM_DEFAULT) || valid_zoom(137) || valid_zoom(0)) {
        fprintf(stderr, "zoom: level validation accepts a level the menu cannot show\n");
        ok = false;
    }
    if (zoom_step_level(zoom_levels[0], -1) != zoom_levels[0] ||
        zoom_step_level(zoom_levels[ZOOM_LEVEL_COUNT - 1], 1) !=
            zoom_levels[ZOOM_LEVEL_COUNT - 1]) {
        fprintf(stderr, "zoom: stepping past an end does not hold there\n");
        ok = false;
    }
    if (zoom_step_level(ZOOM_DEFAULT, 1) <= ZOOM_DEFAULT ||
        zoom_step_level(ZOOM_DEFAULT, -1) >= ZOOM_DEFAULT ||
        zoom_step_level(zoom_step_level(ZOOM_DEFAULT, 1), -1) != ZOOM_DEFAULT) {
        fprintf(stderr, "zoom: stepping does not move one level at a time\n");
        ok = false;
    }
    if (zoom_step_level(137, 0) != ZOOM_DEFAULT) {
        fprintf(stderr, "zoom: an unknown level does not fall back to the default\n");
        ok = false;
    }
    return ok;
}

/* The span is the whole feature: a window wider than the chosen page width
   must stop the page growing, a much narrower one must stop it shrinking, and
   between the two the page is the window. Zoom scales the span; width moves
   only its upper end, from the original page out to the widest choice. */
static bool run_width_self_test(void)
{
    bool ok = true;
    int standard = d_reader_width_page_px(D_READER_WIDTH_STANDARD);
    int widest = d_reader_width_page_px(D_READER_WIDTH_WIDEST);
    if (clamp_page_width(1920, 100, D_READER_WIDTH_STANDARD) != standard ||
        clamp_page_width(standard, 100, D_READER_WIDTH_STANDARD) != standard) {
        fprintf(stderr, "width: a wide window does not stop at the design width\n");
        ok = false;
    }
    if (clamp_page_width(320, 100, D_READER_WIDTH_STANDARD) != PAGE_WIDTH_FLOOR ||
        clamp_page_width(0, 100, D_READER_WIDTH_STANDARD) != PAGE_WIDTH_FLOOR) {
        fprintf(stderr, "width: a narrow window shrinks the page past the floor\n");
        ok = false;
    }
    if (clamp_page_width(600, 100, D_READER_WIDTH_STANDARD) != 600) {
        fprintf(stderr, "width: a window inside the span does not set the width\n");
        ok = false;
    }
    if (clamp_page_width(1920, 200, D_READER_WIDTH_STANDARD) != 2 * standard ||
        clamp_page_width(320, 200, D_READER_WIDTH_STANDARD) != 2 * PAGE_WIDTH_FLOOR) {
        fprintf(stderr, "width: zoom does not move both ends of the span\n");
        ok = false;
    }
    if (clamp_page_width(1920, 50, D_READER_WIDTH_STANDARD) >=
        clamp_page_width(1920, 100, D_READER_WIDTH_STANDARD)) {
        fprintf(stderr, "width: zooming out does not narrow the page\n");
        ok = false;
    }
    if (widest <= standard ||
        clamp_page_width(1920, 100, D_READER_WIDTH_WIDEST) != widest ||
        clamp_page_width(1920, 100, D_READER_WIDTH_WIDE) <= standard ||
        clamp_page_width(1920, 100, D_READER_WIDTH_WIDER) >= widest) {
        fprintf(stderr, "width: the wider choices do not widen the page in order\n");
        ok = false;
    }
    if (clamp_page_width(4096, 200, D_READER_WIDTH_WIDEST) != 2 * widest) {
        fprintf(stderr, "width: zoom does not scale a wider page\n");
        ok = false;
    }
    return ok;
}

/* The pipe hands over whatever it has, which is not whole lines, and the
   status line is only as truthful as this parse. The phase vocabulary is
   shared with the engine, so a name that no longer matches shows up here as
   the fallback text rather than as a wrong description of what is happening. */
static bool run_progress_self_test(void)
{
    bool ok = true;
    LoadProgress *progress = load_progress_new();
    GString *pending = g_string_new(NULL);
    int percent = 0;
    char phase[16];

    consume_progress(pending, "progress 12 fet", strlen("progress 12 fet"), progress, NULL);
    load_progress_get(progress, &percent, phase, sizeof phase);
    if (percent != 0) {
        fprintf(stderr, "progress: half a record was read as a whole one\n");
        ok = false;
    }
    const char *rest = "ch\nprogress 40 scripts\nprogress 75 ex";
    consume_progress(pending, rest, strlen(rest), progress, NULL);
    load_progress_get(progress, &percent, phase, sizeof phase);
    if (percent != 40 || strcmp(phase, "scripts") != 0) {
        fprintf(stderr, "progress: records split across reads did not arrive (%d %s)\n",
                percent, phase);
        ok = false;
    }
    consume_progress(pending, "tract\n", strlen("tract\n"), progress, NULL);
    load_progress_get(progress, &percent, phase, sizeof phase);
    if (percent != 75 || strcmp(phase, "extract") != 0) {
        fprintf(stderr, "progress: the last record did not complete (%d %s)\n",
                percent, phase);
        ok = false;
    }
    const char *noise = "phase2 scripts=3 cap_hit=false\n";
    consume_progress(pending, noise, strlen(noise), progress, NULL);
    load_progress_get(progress, &percent, phase, sizeof phase);
    if (percent != 75 || strcmp(phase, "extract") != 0) {
        fprintf(stderr, "progress: a line that is not a record moved the count\n");
        ok = false;
    }
    /* The other record on this pipe. It arrives in the middle of the run and
       decides what the address bar says and where a reload goes, so it has to
       survive the same splitting the progress records do -- and a line that
       merely starts with the word must not be mistaken for one. */
    char *location = NULL;
    const char *split = "location https://www.exam";
    consume_progress(pending, split, strlen(split), progress, &location);
    if (location) {
        fprintf(stderr, "location: half a record was read as a whole one\n");
        ok = false;
    }
    const char *tail = "ple.com/a\nlocationless\nprogress 85 render\n";
    consume_progress(pending, tail, strlen(tail), progress, &location);
    if (!location || strcmp(location, "https://www.example.com/a") != 0) {
        fprintf(stderr, "location: got %s\n", location ? location : "(nothing)");
        ok = false;
    }
    load_progress_get(progress, &percent, phase, sizeof phase);
    if (percent != 85) {
        fprintf(stderr, "location: a location record swallowed the progress after it\n");
        ok = false;
    }
    const char *empty = "location \n";
    char *before = g_strdup(location);
    consume_progress(pending, empty, strlen(empty), progress, &location);
    if (g_strcmp0(before, location) != 0) {
        fprintf(stderr, "location: an empty record replaced a real one\n");
        ok = false;
    }
    g_free(before);
    g_free(location);
    g_string_free(pending, TRUE);
    load_progress_unref(progress);

    static const char *phases[] = {"fetch", "scripts", "extract", "render", "done"};
    char *fallback = loading_message(50, "nonsense");
    for (size_t i = 0; i < sizeof phases / sizeof phases[0]; ++i) {
        char *message = loading_message(50, phases[i]);
        if (strcmp(message, fallback) == 0 || !strstr(message, "50%")) {
            fprintf(stderr, "progress: phase %s has no message of its own\n", phases[i]);
            ok = false;
        }
        g_free(message);
    }
    g_free(fallback);
    return ok;
}

/* What a selection turns into is the whole point of the feature: the runs are
   what the layout drew, and the reader wanted the text back. The joins are
   what this checks -- a wrapped line is not a new line, a new paragraph is. */
static bool run_selection_self_test(void)
{
    bool ok = true;
    DTextBox boxes[5] = {
        /* One paragraph over two lines, then a second paragraph, then two
           list items, laid out the way the page model hands them over. */
        {.x = 0, .y = 0, .width = 200, .height = 20, .block = 1, .block_tag = "p",
         .text = "The harbour was quiet"},
        {.x = 0, .y = 20, .width = 200, .height = 20, .block = 1, .block_tag = "p",
         .text = "that morning"},
        {.x = 0, .y = 60, .width = 200, .height = 20, .block = 2, .block_tag = "p",
         .text = "The tugs were tied up"},
        {.x = 0, .y = 100, .width = 200, .height = 20, .block = 3, .block_tag = "li",
         .text = "First item"},
        {.x = 0, .y = 120, .width = 200, .height = 20, .block = 4, .block_tag = "li",
         .text = "Second item"}
    };
    App app = {0};
    app.text_boxes = boxes;
    app.text_count = sizeof boxes / sizeof boxes[0];
    app.has_selection = true;
    app.selection_anchor = (DTextPoint){0, 0};
    app.selection_focus = (DTextPoint){4, strlen(boxes[4].text)};
    char *text = selection_text(&app);
    const char *expected =
        "The harbour was quiet that morning\n\n"
        "The tugs were tied up\n"
        "First item\n"
        "Second item";
    if (strcmp(text, expected) != 0) {
        fprintf(stderr, "selection: joined as \"%s\"\n", text);
        ok = false;
    }
    free(text);

    /* Backwards is the same selection: a drag that ends above where it began
       selects what lies between, not nothing. */
    app.selection_anchor = (DTextPoint){1, 4};
    app.selection_focus = (DTextPoint){0, 4};
    text = selection_text(&app);
    if (strcmp(text, "harbour was quiet that") != 0) {
        fprintf(stderr, "selection: dragged backwards gave \"%s\"\n", text);
        ok = false;
    }
    free(text);

    /* A point outside the text belongs to the nearest line rather than to
       nothing, or a drag into the margin would stop selecting. */
    if (d_text_nearest_run(boxes, app.text_count, 400, 22) != 1 ||
        d_text_nearest_run(boxes, app.text_count, -50, 105) != 3 ||
        d_text_nearest_run(boxes, app.text_count, 10, 9000) != 4) {
        fprintf(stderr, "selection: a point off the text found the wrong line\n");
        ok = false;
    }
    return ok;
}

/* The page the browser opens with is a setting, an address and a file that has
   to be where the build says it is. All three can drift apart, and the reader
   meets the result as an empty window on the first launch. */
static bool run_start_page_self_test(void)
{
    bool ok = true;
    char *path = welcome_page_path();
    if (!path) {
        fprintf(stderr, "start page: the welcome page is not where the build says\n");
        ok = false;
    } else {
        char *contents = d_read_file(path, NULL);
        if (!contents || !strstr(contents, "<title>Distill</title>")) {
            fprintf(stderr, "start page: %s is not the welcome page\n", path);
            ok = false;
        }
        free(contents);
    }

    char *welcome = start_page_for_setting(START_PAGE_WELCOME, "/tmp/welcome.html");
    if (!welcome || strcmp(welcome, "file:///tmp/welcome.html") != 0) {
        fprintf(stderr, "start page: the welcome setting gave %s\n",
                welcome ? welcome : "nothing");
        ok = false;
    }
    g_free(welcome);

    /* A welcome page that is not installed leaves an empty reader; a blank
       setting says the same thing deliberately. */
    char *missing = start_page_for_setting(START_PAGE_WELCOME, NULL);
    char *blank = start_page_for_setting(START_PAGE_BLANK, "/tmp/welcome.html");
    char *nothing = start_page_for_setting("", "/tmp/welcome.html");
    if (missing || blank || nothing) {
        fprintf(stderr, "start page: an empty reader was asked for and not given\n");
        ok = false;
    }
    g_free(missing);
    g_free(blank);
    g_free(nothing);

    char *saved = start_page_for_setting("https://example.test/news", "/tmp/welcome.html");
    if (!saved || strcmp(saved, "https://example.test/news") != 0) {
        fprintf(stderr, "start page: a saved address came back as %s\n",
                saved ? saved : "nothing");
        ok = false;
    }
    g_free(saved);
    g_free(path);
    return ok;
}

static int run_state_self_test(void)
{
    DAppHistory history;
    d_app_history_init(&history);
    bool ok = d_app_history_push(&history, "one", "one", "one-browse", "one-thumb",
                                 "warm", 100, D_READER_WIDTH_STANDARD, D_VIEW_READER,
                                 D_THUMBNAIL_MEDIUM, NULL) &&
              d_app_history_push(&history, "two", "two", "two-browse", "two-thumb",
                                 "night", 125, D_READER_WIDTH_WIDE, D_VIEW_BROWSE_THUMBNAILS,
                                 D_THUMBNAIL_LARGE, NULL) &&
              d_app_history_back(&history) &&
              d_app_history_current(&history) &&
              strcmp(d_app_history_current(&history)->url, "one") == 0 &&
              d_app_history_forward(&history);
    d_app_history_clear(&history, NULL);
    ok = run_zoom_self_test() && ok;
    ok = run_width_self_test() && ok;
    ok = run_progress_self_test() && ok;
    ok = run_selection_self_test() && ok;
    ok = run_start_page_self_test() && ok;
    ok = run_coordinate_self_test() && ok;
    ok = run_address_bar_self_test() && ok;
    ok = run_redirect_self_test() && ok;
    ok = run_media_self_test() && ok;
    if (ok) puts("app-shell: ok");
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *initial_url = NULL;
    bool self_test = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--self-test") == 0) self_test = true;
        else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) initial_url = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr, "usage: %s [--url URL] [--self-test] [--version]\n", argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            puts("distill-gtk " DISTILL_VERSION);
            return 0;
        } else if (!initial_url && argv[i][0] != '-') {
            initial_url = argv[i];
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (self_test) return run_state_self_test();
    GtkApplication *application = gtk_application_new("org.distill.Reader", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(application, "activate", G_CALLBACK(app_activate), (gpointer)initial_url);
    int result = g_application_run(G_APPLICATION(application), 0, NULL);
    g_object_unref(application);
    session_file_release();
    g_free(storage_file);
    storage_file = NULL;
    private_paths_release();
    return result;
}
