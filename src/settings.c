#include "settings.h"

#include "cutil.h"
#include "dfs.h"

#include <errno.h>

/* The file is kept as its lines. Reading one finds it; writing one replaces
   it in place, or adds it at the end of its group. */
struct DSettings {
    char *path;
    char **lines;
    size_t count;
    size_t capacity;
    char *last_read;    /* what the last d_settings_get returned */
};

char *d_settings_default_path(void)
{
    const char *config = getenv("XDG_CONFIG_HOME");
    if (config && *config) return d_cat2(config, "/distill/settings.ini");
    const char *home = getenv("HOME");
    return d_cat2(home && *home ? home : ".", "/.config/distill/settings.ini");
}

static char *settings_sibling_path(const char *name, const char *fallback)
{
    char *settings = d_settings_default_path();
    char *slash = strrchr(settings, '/');
    if (!slash) {
        char *path = d_cat2(settings, fallback);
        free(settings);
        return path;
    }
    *slash = '\0';
    if (*settings) d_fs_make_directories(settings);
    char *path = d_cat2(settings, "/");
    char *joined = d_cat2(path, name);
    free(path);
    free(settings);
    return joined;
}

char *d_settings_storage_path(void)
{
    return settings_sibling_path("storage.json", ".storage.json");
}

char *d_settings_cookies_path(void)
{
    return settings_sibling_path("cookies.txt", ".cookies.txt");
}

static void push_line(DSettings *settings, size_t at, char *line)
{
    d_vec_reserve((void **)&settings->lines, &settings->capacity, settings->count,
                  sizeof(*settings->lines), settings->count + 1);
    memmove(settings->lines + at + 1, settings->lines + at,
            (settings->count - at) * sizeof(*settings->lines));
    settings->lines[at] = line;
    ++settings->count;
}

DSettings *d_settings_load(const char *path)
{
    DSettings *settings = d_xcalloc(1, sizeof(*settings));
    settings->path = path ? d_strdup(path) : d_settings_default_path();
    size_t length = 0;
    char *data = d_read_file(settings->path, &length);
    if (!data) return settings;
    char *start = data;
    while (start < data + length) {
        char *end = memchr(start, '\n', (size_t)(data + length - start));
        size_t line_length = end ? (size_t)(end - start) : (size_t)(data + length - start);
        if (line_length && start[line_length - 1] == '\r') --line_length;
        push_line(settings, settings->count, d_strndup(start, line_length));
        if (!end) break;
        start = end + 1;
    }
    free(data);
    return settings;
}

void d_settings_free(DSettings *settings)
{
    if (!settings) return;
    for (size_t i = 0; i < settings->count; ++i) free(settings->lines[i]);
    free(settings->lines);
    free(settings->path);
    free(settings->last_read);
    free(settings);
}

static bool is_group_line(const char *line, const char *group)
{
    const char *at = line;
    while (*at == ' ' || *at == '\t') ++at;
    if (*at != '[') return false;
    if (!group) return true;
    size_t length = strlen(group);
    return !strncmp(at + 1, group, length) && at[1 + length] == ']';
}

/* The key a line assigns, if it assigns one: GKeyFile allows spaces around
   the '='. Returns the start of the raw value. */
static const char *line_value(const char *line, const char *key)
{
    const char *at = line;
    while (*at == ' ' || *at == '\t') ++at;
    if (*at == '#' || *at == ';' || *at == '[' || !*at) return NULL;
    size_t length = strlen(key);
    if (strncmp(at, key, length)) return NULL;
    at += length;
    while (*at == ' ' || *at == '\t') ++at;
    if (*at != '=') return NULL;
    ++at;
    while (*at == ' ' || *at == '\t') ++at;
    return at;
}

/* Find the line holding group.key; also reports where the group's lines end,
   which is where a new key belongs. */
static bool find_key(const DSettings *settings, const char *group, const char *key,
                     size_t *line, size_t *group_end, bool *group_found)
{
    bool in_group = false;
    *group_found = false;
    *group_end = settings->count;
    for (size_t i = 0; i < settings->count; ++i) {
        const char *text = settings->lines[i];
        if (is_group_line(text, NULL)) {
            if (in_group) { *group_end = i; in_group = false; }
            if (is_group_line(text, group)) { in_group = true; *group_found = true; *group_end = settings->count; }
            continue;
        }
        if (in_group && line_value(text, key)) { *line = i; return true; }
    }
    return false;
}

static char *unescape(const char *raw)
{
    DBuffer out;
    dbuf_init(&out);
    for (const char *at = raw; *at; ++at) {
        if (*at != '\\' || !at[1]) { dbuf_append(&out, at, 1); continue; }
        char c = *++at;
        const char *replacement = c == 's' ? " " : c == 'n' ? "\n" : c == 't' ? "\t"
                                : c == 'r' ? "\r" : c == '\\' ? "\\" : NULL;
        if (replacement) dbuf_puts(&out, replacement);
        else { dbuf_append(&out, "\\", 1); dbuf_append(&out, &c, 1); }
    }
    /* Trailing whitespace is not part of a GKeyFile value. */
    while (out.length && (out.data[out.length - 1] == ' ' || out.data[out.length - 1] == '\t') &&
           !(out.length >= 2 && out.data[out.length - 2] == '\\'))
        --out.length;
    if (!out.data) dbuf_puts(&out, "");
    else out.data[out.length] = '\0';
    return dbuf_take(&out);
}

static char *escape(const char *value)
{
    DBuffer out;
    dbuf_init(&out);
    for (const char *at = value; *at; ++at) {
        if (*at == ' ' && at == value) dbuf_puts(&out, "\\s");
        else if (*at == '\n') dbuf_puts(&out, "\\n");
        else if (*at == '\t') dbuf_puts(&out, "\\t");
        else if (*at == '\r') dbuf_puts(&out, "\\r");
        else if (*at == '\\') dbuf_puts(&out, "\\\\");
        else dbuf_append(&out, at, 1);
    }
    if (!out.data) dbuf_puts(&out, "");
    return dbuf_take(&out);
}

const char *d_settings_get(const DSettings *settings, const char *group, const char *key)
{
    if (!settings) return NULL;
    size_t line = 0, end = 0;
    bool found_group = false;
    if (!find_key(settings, group, key, &line, &end, &found_group)) return NULL;
    DSettings *owner = (DSettings *)settings;
    free(owner->last_read);
    owner->last_read = unescape(line_value(settings->lines[line], key));
    return owner->last_read;
}

int d_settings_get_int(const DSettings *settings, const char *group, const char *key, int fallback)
{
    const char *value = d_settings_get(settings, group, key);
    if (!value || !*value) return fallback;
    char *end = NULL;
    errno = 0;
    long number = strtol(value, &end, 10);
    if (errno || !end || *end || number < -2147483647L || number > 2147483647L) return fallback;
    return (int)number;
}

bool d_settings_get_bool(const DSettings *settings, const char *group, const char *key,
                         bool fallback)
{
    const char *value = d_settings_get(settings, group, key);
    if (!value || !*value) return fallback;
    if (d_ieq(value, "true") || d_ieq(value, "yes") || d_ieq(value, "on") || !strcmp(value, "1"))
        return true;
    if (d_ieq(value, "false") || d_ieq(value, "no") || d_ieq(value, "off") || !strcmp(value, "0"))
        return false;
    return fallback;
}

const char *d_view_mode_name(DViewMode mode)
{
    switch (mode) {
    case D_VIEW_BROWSE: return "browse";
    case D_VIEW_BROWSE_THUMBNAILS: return "browse-thumbnails";
    case D_VIEW_READER:
    default: return "reader";
    }
}

const char *d_view_mode_label(DViewMode mode)
{
    switch (mode) {
    case D_VIEW_BROWSE: return "Browse";
    case D_VIEW_BROWSE_THUMBNAILS: return "Browse with thumbnail";
    case D_VIEW_READER:
    default: return "Reader";
    }
}

DViewMode d_view_mode_parse(const char *value, DViewMode fallback)
{
    if (!value || !*value) return fallback;
    if (d_ieq(value, "reader")) return D_VIEW_READER;
    if (d_ieq(value, "browse")) return D_VIEW_BROWSE;
    if (d_ieq(value, "browse-thumbnails") || d_ieq(value, "browse-thumbnail") ||
        d_ieq(value, "thumbnails"))
        return D_VIEW_BROWSE_THUMBNAILS;
    return fallback;
}

const char *d_thumbnail_size_name(DThumbnailSize size)
{
    switch (size) {
    case D_THUMBNAIL_SMALL: return "small";
    case D_THUMBNAIL_LARGE: return "large";
    case D_THUMBNAIL_MEDIUM:
    default: return "medium";
    }
}

const char *d_thumbnail_size_label(DThumbnailSize size)
{
    switch (size) {
    case D_THUMBNAIL_SMALL: return "Small";
    case D_THUMBNAIL_LARGE: return "Large";
    case D_THUMBNAIL_MEDIUM:
    default: return "Medium";
    }
}

DThumbnailSize d_thumbnail_size_parse(const char *value, DThumbnailSize fallback)
{
    if (!value || !*value) return fallback;
    if (d_ieq(value, "small")) return D_THUMBNAIL_SMALL;
    if (d_ieq(value, "medium")) return D_THUMBNAIL_MEDIUM;
    if (d_ieq(value, "large")) return D_THUMBNAIL_LARGE;
    return fallback;
}

/* The original page is 760 design pixels with a 612-pixel text column; each
   wider step adds the same amount to both, keeping the gutters and margins
   unchanged. */
static const struct {
    const char *name;
    const char *label;
    int page_px;
    int column_px;
} reader_widths[D_READER_WIDTH_COUNT] = {
    [D_READER_WIDTH_STANDARD] = {"standard", "Standard", 760, 612},
    [D_READER_WIDTH_WIDE] = {"wide", "Wide", 920, 772},
    [D_READER_WIDTH_WIDER] = {"wider", "Wider", 1080, 932},
    [D_READER_WIDTH_WIDEST] = {"widest", "Widest", 1240, 1092},
};

static DReaderWidth reader_width_clamp(DReaderWidth width)
{
    if (width < D_READER_WIDTH_STANDARD || width >= D_READER_WIDTH_COUNT)
        return D_READER_WIDTH_STANDARD;
    return width;
}

const char *d_reader_width_name(DReaderWidth width)
{
    return reader_widths[reader_width_clamp(width)].name;
}

const char *d_reader_width_label(DReaderWidth width)
{
    return reader_widths[reader_width_clamp(width)].label;
}

DReaderWidth d_reader_width_parse(const char *value, DReaderWidth fallback)
{
    if (!value || !*value) return fallback;
    for (size_t i = 0; i < D_READER_WIDTH_COUNT; ++i)
        if (d_ieq(value, reader_widths[i].name)) return (DReaderWidth)i;
    return fallback;
}

int d_reader_width_page_px(DReaderWidth width)
{
    return reader_widths[reader_width_clamp(width)].page_px;
}

int d_reader_width_column_px(DReaderWidth width)
{
    return reader_widths[reader_width_clamp(width)].column_px;
}

DViewMode d_settings_view_mode(const DSettings *settings)
{
    return d_view_mode_parse(d_settings_get(settings, "browser", "view-mode"),
                             D_VIEW_READER);
}

DThumbnailSize d_settings_thumbnail_size(const DSettings *settings)
{
    return d_thumbnail_size_parse(d_settings_get(settings, "browser", "thumbnail-size"),
                                  D_THUMBNAIL_MEDIUM);
}

DReaderWidth d_settings_reader_width(const DSettings *settings)
{
    return d_reader_width_parse(d_settings_get(settings, "browser", "width"),
                                D_READER_WIDTH_STANDARD);
}

void d_settings_set_view_mode(DSettings *settings, DViewMode mode)
{
    d_settings_set(settings, "browser", "view-mode", d_view_mode_name(mode));
}

void d_settings_set_thumbnail_size(DSettings *settings, DThumbnailSize size)
{
    d_settings_set(settings, "browser", "thumbnail-size", d_thumbnail_size_name(size));
}

void d_settings_set_reader_width(DSettings *settings, DReaderWidth width)
{
    d_settings_set(settings, "browser", "width", d_reader_width_name(width));
}

bool d_settings_private_session(const DSettings *settings)
{
    return d_settings_get_bool(settings, "browser", "private-session", false);
}

bool d_settings_clear_cookies(void)
{
    char *path = d_settings_cookies_path();
    bool ok = !d_fs_exists(path) || d_fs_remove(path);
    free(path);
    return ok;
}

void d_settings_set(DSettings *settings, const char *group, const char *key, const char *value)
{
    if (!settings || !group || !key) return;
    char *escaped = escape(value ? value : "");
    char *line = d_cat3(key, "=", escaped);
    free(escaped);
    size_t at = 0, end = 0;
    bool found_group = false;
    if (find_key(settings, group, key, &at, &end, &found_group)) {
        free(settings->lines[at]);
        settings->lines[at] = line;
        return;
    }
    if (!found_group) {
        /* GKeyFile separates groups with a blank line. */
        if (settings->count && *settings->lines[settings->count - 1])
            push_line(settings, settings->count, d_strdup(""));
        push_line(settings, settings->count, d_cat3("[", group, "]"));
        push_line(settings, settings->count, line);
        return;
    }
    /* After the group's last key, before any blank lines that end it. */
    while (end > 0 && !*settings->lines[end - 1] && !is_group_line(settings->lines[end - 1], NULL)) --end;
    push_line(settings, end, line);
}

void d_settings_set_int(DSettings *settings, const char *group, const char *key, int value)
{
    char number[32];
    snprintf(number, sizeof(number), "%d", value);
    d_settings_set(settings, group, key, number);
}

/* The directory the file goes in, made private if it is missing. */
static bool make_directories(const char *path)
{
    char *copy = d_strdup(path);
    char *slash = strrchr(copy, '/');
    if (!slash) { free(copy); return true; }
    *slash = '\0';
    bool ok = d_fs_make_directories(copy);
    free(copy);
    return ok;
}

bool d_settings_save(const DSettings *settings)
{
    if (!settings || !make_directories(settings->path)) return false;
    DBuffer out;
    dbuf_init(&out);
    for (size_t i = 0; i < settings->count; ++i) {
        dbuf_puts(&out, settings->lines[i]);
        dbuf_puts(&out, "\n");
    }
    /* Replaced whole, never rewritten in place: a crash mid-save must leave
       the old settings, not half of the new ones. */
    bool ok = d_fs_replace(settings->path, out.data ? out.data : "", out.length);
    dbuf_free(&out);
    return ok;
}
