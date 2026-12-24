#include "theme.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static bool hex_color(const char *value)
{
    if (!value || strlen(value) != 7 || value[0] != '#') return false;
    for (int i = 1; i < 7; ++i) {
        char c = value[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

static double channel(const char *value, int offset)
{
    int high = value[offset] <= '9' ? value[offset] - '0'
                                    : (value[offset] | 32) - 'a' + 10;
    int low = value[offset + 1] <= '9' ? value[offset + 1] - '0'
                                       : (value[offset + 1] | 32) - 'a' + 10;
    return (high * 16 + low) / 255.0;
}

static double luminance(const char *value)
{
    double c[3];
    for (int i = 0; i < 3; ++i) {
        double linear = channel(value, 1 + i * 2);
        c[i] = linear <= 0.04045 ? linear / 12.92
                                 : pow((linear + 0.055) / 1.055, 2.4);
    }
    return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
}

static double contrast(const char *foreground, const char *background)
{
    double a = luminance(foreground), b = luminance(background);
    if (a < b) {
        double swap = a;
        a = b;
        b = swap;
    }
    return (a + 0.05) / (b + 0.05);
}

int main(void)
{
    assert(D_THEME_COUNT == 7);
    assert(!strcmp(d_theme_default()->id, "warm"));
    assert(d_theme_find(NULL) == NULL);
    assert(d_theme_find("not-a-theme") == NULL);
    assert(!d_theme_valid(NULL));
    assert(!d_theme_valid("not-a-theme"));
    assert(d_theme_get(NULL) == d_theme_default());
    assert(d_theme_get("not-a-theme") == d_theme_default());
    assert(d_theme_next("not-a-theme") == d_theme_default());

    int dark = 0, light = 0;
    for (size_t i = 0; i < D_THEME_COUNT; ++i) {
        const DTheme *theme = &d_themes[i];
        assert(theme->id && *theme->id);
        assert(theme->label && *theme->label);
        assert(d_theme_find(theme->id) == theme);
        assert(d_theme_get(theme->id) == theme);
        assert(d_theme_next(theme->id) == &d_themes[(i + 1) % D_THEME_COUNT]);
        if (theme->dark) ++dark;
        else ++light;

        for (size_t j = 0; j < i; ++j) {
            assert(strcmp(theme->id, d_themes[j].id) != 0);
            assert(strcmp(theme->label, d_themes[j].label) != 0);
        }

        const char *colors[] = {
            theme->page_background, theme->page_text, theme->main_background,
            theme->heading_text, theme->card_background, theme->border,
            theme->link, theme->pre_background, theme->muted,
            theme->entry_text, theme->entry_background, theme->field_border,
            theme->focus_border, theme->button_text, theme->button_background,
            theme->button_border, theme->button_hover,
        };
        for (size_t c = 0; c < sizeof(colors) / sizeof(colors[0]); ++c)
            assert(hex_color(colors[c]));

        /* Body text and links must stay comfortably readable on the reader's
           main surface; muted annotations may be lighter but still AA large. */
        assert(contrast(theme->page_text, theme->main_background) >= 7.0);
        assert(contrast(theme->heading_text, theme->main_background) >= 7.0);
        assert(contrast(theme->link, theme->main_background) >= 4.5);
        assert(contrast(theme->muted, theme->main_background) >= 3.5);
        assert(contrast(theme->button_text, theme->button_background) >= 4.5);
        assert(theme->selection_alpha > 0.0 && theme->selection_alpha < 1.0);
    }
    assert(dark >= 3 && light >= 3);

    /* Existing IDs and order stay stable: settings and the cycling tests use
       warm -> night -> paper before reaching the newer themes. */
    assert(!strcmp(d_themes[0].id, "warm") && !d_themes[0].dark);
    assert(!strcmp(d_themes[1].id, "night") && d_themes[1].dark);
    assert(!strcmp(d_themes[2].id, "paper") && !d_themes[2].dark);
    assert(!strcmp(d_theme_next("warm")->id, "night"));
    assert(!strcmp(d_theme_next("night")->id, "paper"));
    assert(!strcmp(d_theme_next(d_themes[D_THEME_COUNT - 1].id)->id, "warm"));

    puts("theme: palettes, ordering and contrast are sound");
    return 0;
}
