#include "app_state.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void dispose(DAppPage *page)
{
    (void)page;
}

int main(void)
{
    DAppHistory history;
    d_app_history_init(&history);
    assert(!d_app_history_can_back(&history));
    assert(d_app_history_push(&history, "https://one.test", "one.html", "one-browse.html",
                              "one-thumb.html", "warm", 100, D_READER_WIDTH_STANDARD,
                              D_VIEW_READER, D_THUMBNAIL_SMALL, dispose));
    assert(d_app_history_push(&history, "https://two.test", "two.html", "two-browse.html",
                              "two-thumb.html", "night", 150, D_READER_WIDTH_WIDER,
                              D_VIEW_BROWSE_THUMBNAILS, D_THUMBNAIL_LARGE, dispose));
    assert(d_app_history_can_back(&history));
    assert(!d_app_history_can_forward(&history));
    assert(d_app_history_back(&history));
    assert(strcmp(d_app_history_current(&history)->url, "https://one.test") == 0);
    assert(d_app_history_forward(&history));
    assert(strcmp(d_app_history_current(&history)->theme, "night") == 0);
    /* The zoom a page was laid out at travels with it, so going back does not
       claim the old template was rendered at the current size. */
    assert(d_app_history_current(&history)->zoom == 150);
    assert(d_app_history_current(&history)->reading_width == D_READER_WIDTH_WIDER);
    assert(d_app_history_current(&history)->view_mode == D_VIEW_BROWSE_THUMBNAILS);
    assert(d_app_history_current(&history)->thumbnail_size == D_THUMBNAIL_LARGE);
    assert(strcmp(d_app_page_template_path(d_app_history_current(&history)),
                  "two-thumb.html") == 0);
    assert(d_app_history_set_view_mode(&history, D_VIEW_BROWSE));
    assert(strcmp(d_app_page_template_path(d_app_history_current(&history)),
                  "two-browse.html") == 0);
    assert(d_app_history_set_view_mode(&history, D_VIEW_READER));
    assert(strcmp(d_app_page_template_path(d_app_history_current(&history)),
                  "two.html") == 0);
    assert(d_app_history_back(&history));
    assert(d_app_history_push(&history, "https://three.test", "three.html", "three-browse.html",
                              "three-thumb.html", "paper", 100, D_READER_WIDTH_STANDARD,
                              D_VIEW_READER, D_THUMBNAIL_MEDIUM, dispose));
    assert(!d_app_history_can_forward(&history));
    assert(strcmp(d_app_history_current(&history)->url, "https://three.test") == 0);
    assert(d_app_history_replace_current(&history, "https://four.test", "four.html", "four-browse.html",
                                         "four-thumb.html", "warm", 125, D_READER_WIDTH_WIDE,
                                         D_VIEW_BROWSE, D_THUMBNAIL_MEDIUM, dispose));
    assert(strcmp(d_app_page_template_path(d_app_history_current(&history)),
                  "four-browse.html") == 0);
    assert(strcmp(d_app_history_current(&history)->url, "https://four.test") == 0);
    assert(d_app_history_current(&history)->zoom == 125);
    assert(d_app_history_current(&history)->reading_width == D_READER_WIDTH_WIDE);
    d_app_history_clear(&history, dispose);
    puts("app-state: ok");
    return 0;
}
