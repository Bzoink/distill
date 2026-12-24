#ifndef DISTILL_APP_STATE_H
#define DISTILL_APP_STATE_H

#include "settings.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *url;
    char *template_path;         /* Reader mode page */
    char *browse_template_path;  /* Browse mode page, when generated */
    char *browse_thumbnail_template_path; /* Browse with thumbnail page */
    char *theme;
    /* The zoom the template was laid out at. A history entry replays a file
       that was written at one size, so the setting travels with the page
       rather than with the window. */
    int zoom;
    /* The reading width the template was laid out at, for the same reason. */
    DReaderWidth reading_width;
    DViewMode view_mode;         /* selected presentation mode */
    DThumbnailSize thumbnail_size; /* size used by the thumbnail template */
} DAppPage;

typedef struct {
    DAppPage *entries;
    size_t length;
    size_t capacity;
    size_t current;
} DAppHistory;

typedef void (*DAppPageDisposer)(DAppPage *page);

void d_app_history_init(DAppHistory *history);
void d_app_history_clear(DAppHistory *history, DAppPageDisposer disposer);
bool d_app_history_push(DAppHistory *history, const char *url,
                        const char *template_path,
                        const char *browse_template_path,
                        const char *browse_thumbnail_template_path,
                        const char *theme, int zoom, DReaderWidth reading_width,
                        DViewMode view_mode, DThumbnailSize thumbnail_size,
                        DAppPageDisposer disposer);
bool d_app_history_replace_current(DAppHistory *history, const char *url,
                                   const char *template_path,
                                   const char *browse_template_path,
                                   const char *browse_thumbnail_template_path,
                                   const char *theme, int zoom, DReaderWidth reading_width,
                                   DViewMode view_mode, DThumbnailSize thumbnail_size,
                                   DAppPageDisposer disposer);
bool d_app_history_set_view_mode(DAppHistory *history, DViewMode view_mode);
bool d_app_history_back(DAppHistory *history);
bool d_app_history_forward(DAppHistory *history);
bool d_app_history_can_back(const DAppHistory *history);
bool d_app_history_can_forward(const DAppHistory *history);
const DAppPage *d_app_history_current(const DAppHistory *history);
const char *d_app_page_template_path(const DAppPage *page);

#endif
