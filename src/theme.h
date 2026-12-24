#ifndef DISTILL_THEME_H
#define DISTILL_THEME_H

/* The reader's fixed theme set. The engine writes these colours into the
   reader page's custom properties; the shells read the same values back for
   native form controls, selection washes and menu labels, so a palette lives
   here once instead of drifting between front ends.

   The original three are the project's own. Graphite and Mist draw on the
   neutral greys and blue accents of Chrome and Safari/Edge light surfaces;
   Ember takes Brave's warm dark accent; Blossom follows the soft rose of
   Firefox's Alpenglow themes. */

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    const char *id;
    const char *label;
    bool dark;
    /* Reader page custom properties (--page-background, --page-text, ...). */
    const char *page_background;
    const char *page_text;
    const char *main_background;
    const char *heading_text;
    const char *card_background;
    const char *border;
    const char *link;
    const char *pre_background;
    const char *muted;
    /* Native GTK form controls, which are painted outside the reader page. */
    const char *entry_text;
    const char *entry_background;
    const char *field_border;
    const char *focus_border;
    const char *button_text;
    const char *button_background;
    const char *button_border;
    const char *button_hover;
    /* Selection wash over already-drawn text. */
    double selection_red;
    double selection_green;
    double selection_blue;
    double selection_alpha;
} DTheme;

static const DTheme d_themes[] = {
    {
        .id = "warm",
        .label = "Warm (Light)",
        .dark = false,
        .page_background = "#f4f1ea",
        .page_text = "#282622",
        .main_background = "#fffdf8",
        .heading_text = "#171614",
        .card_background = "#f5f2ec",
        .border = "#ddd5c9",
        .link = "#165d7a",
        .pre_background = "#f0eee8",
        .muted = "#827a6e",
        .entry_text = "#282622",
        .entry_background = "#ffffff",
        .field_border = "#cfc7bb",
        .focus_border = "#165d7a",
        .button_text = "#ffffff",
        .button_background = "#165d7a",
        .button_border = "#0f4a63",
        .button_hover = "#1d708f",
        .selection_red = 0.09,
        .selection_green = 0.36,
        .selection_blue = 0.48,
        .selection_alpha = 0.24,
    },
    {
        .id = "night",
        .label = "Night (Dark)",
        .dark = true,
        .page_background = "#17191b",
        .page_text = "#e7e2d8",
        .main_background = "#202326",
        .heading_text = "#fffaf0",
        .card_background = "#292d31",
        .border = "#454b50",
        .link = "#78b9cf",
        .pre_background = "#2b3034",
        .muted = "#a7a39b",
        .entry_text = "#e7e2d8",
        .entry_background = "#202326",
        .field_border = "#454b50",
        .focus_border = "#78b9cf",
        .button_text = "#17191b",
        .button_background = "#78b9cf",
        .button_border = "#9ed1df",
        .button_hover = "#9ed1df",
        .selection_red = 0.47,
        .selection_green = 0.73,
        .selection_blue = 0.81,
        .selection_alpha = 0.32,
    },
    {
        .id = "paper",
        .label = "Paper (Light)",
        .dark = false,
        .page_background = "#e7dfd0",
        .page_text = "#332d24",
        .main_background = "#f8f0df",
        .heading_text = "#261f17",
        .card_background = "#eee3cf",
        .border = "#d1c1a8",
        .link = "#79533b",
        .pre_background = "#e8dcc7",
        .muted = "#85735f",
        .entry_text = "#332d24",
        .entry_background = "#ffffff",
        .field_border = "#d1c1a8",
        .focus_border = "#79533b",
        .button_text = "#ffffff",
        .button_background = "#79533b",
        .button_border = "#5f402d",
        .button_hover = "#936b4f",
        .selection_red = 0.47,
        .selection_green = 0.33,
        .selection_blue = 0.23,
        .selection_alpha = 0.26,
    },
    {
        .id = "graphite",
        .label = "Graphite (Dark)",
        .dark = true,
        .page_background = "#202124",
        .page_text = "#e8eaed",
        .main_background = "#292a2d",
        .heading_text = "#f8f9fa",
        .card_background = "#303134",
        .border = "#5f6368",
        .link = "#8ab4f8",
        .pre_background = "#1f2124",
        .muted = "#9aa0a6",
        .entry_text = "#e8eaed",
        .entry_background = "#202124",
        .field_border = "#5f6368",
        .focus_border = "#8ab4f8",
        .button_text = "#202124",
        .button_background = "#8ab4f8",
        .button_border = "#aecbfa",
        .button_hover = "#aecbfa",
        .selection_red = 0.541,
        .selection_green = 0.706,
        .selection_blue = 0.973,
        .selection_alpha = 0.32,
    },
    {
        .id = "ember",
        .label = "Ember (Dark)",
        .dark = true,
        .page_background = "#1d1917",
        .page_text = "#eee6df",
        .main_background = "#272220",
        .heading_text = "#fff7ef",
        .card_background = "#322b27",
        .border = "#5c4e45",
        .link = "#f6a97a",
        .pre_background = "#1f1a18",
        .muted = "#b5a69a",
        .entry_text = "#eee6df",
        .entry_background = "#1d1917",
        .field_border = "#5c4e45",
        .focus_border = "#f6a97a",
        .button_text = "#1d1917",
        .button_background = "#f6a97a",
        .button_border = "#ffc7a3",
        .button_hover = "#ffc7a3",
        .selection_red = 0.965,
        .selection_green = 0.663,
        .selection_blue = 0.478,
        .selection_alpha = 0.30,
    },
    {
        .id = "mist",
        .label = "Mist (Light)",
        .dark = false,
        .page_background = "#f5f5f7",
        .page_text = "#1d1d1f",
        .main_background = "#ffffff",
        .heading_text = "#111113",
        .card_background = "#f2f2f7",
        .border = "#d2d2d7",
        .link = "#0066cc",
        .pre_background = "#f2f2f7",
        .muted = "#6e6e73",
        .entry_text = "#1d1d1f",
        .entry_background = "#ffffff",
        .field_border = "#c7c7cc",
        .focus_border = "#0066cc",
        .button_text = "#ffffff",
        .button_background = "#0066cc",
        .button_border = "#0055aa",
        .button_hover = "#0077ed",
        .selection_red = 0.0,
        .selection_green = 0.4,
        .selection_blue = 0.8,
        .selection_alpha = 0.24,
    },
    {
        .id = "blossom",
        .label = "Blossom (Light)",
        .dark = false,
        .page_background = "#f7eef0",
        .page_text = "#33272b",
        .main_background = "#fffafb",
        .heading_text = "#24171c",
        .card_background = "#f6e8ec",
        .border = "#e0c8d0",
        .link = "#9d2f58",
        .pre_background = "#f3e3e8",
        .muted = "#7d6470",
        .entry_text = "#33272b",
        .entry_background = "#ffffff",
        .field_border = "#d8bcc6",
        .focus_border = "#9d2f58",
        .button_text = "#ffffff",
        .button_background = "#9d2f58",
        .button_border = "#7f2446",
        .button_hover = "#b33e6b",
        .selection_red = 0.616,
        .selection_green = 0.184,
        .selection_blue = 0.345,
        .selection_alpha = 0.22,
    },
};

#define D_THEME_COUNT (sizeof(d_themes) / sizeof(d_themes[0]))

static inline const DTheme *d_theme_default(void)
{
    return &d_themes[0];
}

static inline const DTheme *d_theme_find(const char *id)
{
    if (!id) return NULL;
    for (size_t i = 0; i < D_THEME_COUNT; ++i)
        if (strcmp(d_themes[i].id, id) == 0) return &d_themes[i];
    return NULL;
}

static inline const DTheme *d_theme_get(const char *id)
{
    const DTheme *theme = d_theme_find(id);
    return theme ? theme : d_theme_default();
}

static inline bool d_theme_valid(const char *id)
{
    return d_theme_find(id) != NULL;
}

static inline const DTheme *d_theme_next(const char *id)
{
    const DTheme *theme = d_theme_find(id);
    if (!theme) return d_theme_default();
    size_t index = (size_t)(theme - d_themes);
    return &d_themes[(index + 1) % D_THEME_COUNT];
}

#endif
