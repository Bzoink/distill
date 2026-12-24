#ifndef DISTILL_SETTINGS_H
#define DISTILL_SETTINGS_H

/* Browser preferences in ~/.config/distill/settings.ini, readable and
   writable without GLib.

   The desktop shell wrote this file through GKeyFile before any other front
   end existed, so this reads what GKeyFile writes -- groups, key=value lines,
   comments, and its escapes (\s \n \t \r \\) -- and writes the same. Every
   front end reads one file, and a preference set in one is the preference in
   the other. Setting a key rewrites that one line and keeps every other line
   of the file as it was, comments included. */

#include <stdbool.h>

typedef struct DSettings DSettings;

/* How a reader page is presented. Reader is the focused extraction; Browse
   keeps the ordered page sequence; Browse with thumbnail also fills image
   entries with small previews where the front end can draw images. */
typedef enum {
    D_VIEW_READER = 0,
    D_VIEW_BROWSE = 1,
    D_VIEW_BROWSE_THUMBNAILS = 2
} DViewMode;

typedef enum {
    D_THUMBNAIL_SMALL = 0,
    D_THUMBNAIL_MEDIUM = 1,
    D_THUMBNAIL_LARGE = 2
} DThumbnailSize;

/* The reading measure. Standard is the original 760 design-pixel page; the
   wider choices grow the page and its text column together, and zoom still
   scales the whole layout as before. */
typedef enum {
    D_READER_WIDTH_STANDARD = 0,
    D_READER_WIDTH_WIDE = 1,
    D_READER_WIDTH_WIDER = 2,
    D_READER_WIDTH_WIDEST = 3,
    D_READER_WIDTH_COUNT = 4
} DReaderWidth;

/* Load `path`, or the default location when NULL. A missing file is an empty
   settings object, not an error. */
DSettings *d_settings_load(const char *path);
void d_settings_free(DSettings *settings);

/* NULL when absent. The string belongs to the settings object and stays
   valid until the next d_settings_get on it. */
const char *d_settings_get(const DSettings *settings, const char *group, const char *key);
int d_settings_get_int(const DSettings *settings, const char *group, const char *key,
                       int fallback);
bool d_settings_get_bool(const DSettings *settings, const char *group, const char *key,
                         bool fallback);

void d_settings_set(DSettings *settings, const char *group, const char *key, const char *value);
void d_settings_set_int(DSettings *settings, const char *group, const char *key, int value);

/* Written whole through a temporary file and a rename, as GKeyFile does, so
   a crash mid-write cannot leave half a file. Creates the directory 0700. */
bool d_settings_save(const DSettings *settings);

/* $XDG_CONFIG_HOME/distill/settings.ini, else ~/.config/distill/settings.ini.
   Caller frees. */
char *d_settings_default_path(void);

/* The sibling storage.json holding persistent localStorage; the directory is
   created when possible. Caller frees. */
char *d_settings_storage_path(void);

/* The sibling cookies.txt holding the private Netscape cookie jar used by the
   interactive shells; the directory is created when possible. Caller frees. */
char *d_settings_cookies_path(void);

/* The saved View mode, Thumbnail size and reading width, with safe defaults. */
DViewMode d_settings_view_mode(const DSettings *settings);
DThumbnailSize d_settings_thumbnail_size(const DSettings *settings);
DReaderWidth d_settings_reader_width(const DSettings *settings);
void d_settings_set_view_mode(DSettings *settings, DViewMode mode);
void d_settings_set_thumbnail_size(DSettings *settings, DThumbnailSize size);
void d_settings_set_reader_width(DSettings *settings, DReaderWidth width);

/* Stable settings keys and display labels. */
const char *d_view_mode_name(DViewMode mode);
const char *d_view_mode_label(DViewMode mode);
DViewMode d_view_mode_parse(const char *value, DViewMode fallback);
const char *d_thumbnail_size_name(DThumbnailSize size);
const char *d_thumbnail_size_label(DThumbnailSize size);
DThumbnailSize d_thumbnail_size_parse(const char *value, DThumbnailSize fallback);
const char *d_reader_width_name(DReaderWidth width);
const char *d_reader_width_label(DReaderWidth width);
DReaderWidth d_reader_width_parse(const char *value, DReaderWidth fallback);
/* Design pixels at 100% zoom: the page surface and its text column. */
int d_reader_width_page_px(DReaderWidth width);
int d_reader_width_column_px(DReaderWidth width);

/* True when [browser] private-session is enabled. */
bool d_settings_private_session(const DSettings *settings);

/* Remove the profile cookie jar, if present. True when it is gone afterward. */
bool d_settings_clear_cookies(void);

#endif
