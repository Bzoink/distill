/* The reader page laid out and painted through the page interface.

   Distill lays out only its own pages -- the reader template and the media
   viewer -- so this is not a browser's layout engine. It is the part of one
   those pages use, read from the same place a browser would read it: the
   page's own <style>, cascaded over a default stylesheet, so the page, its
   HTML export and its rendering cannot disagree about how it looks.

   What it implements, and nothing more:
     cascade   type, class, id and attribute selectors, :root and :link,
               descendant and child combinators, specificity and order,
               inheritance, var() from :root, px, em and % lengths
     boxes     block, inline, inline-block, list-item, table and its parts,
               replaced images, <br>; margins, borders, padding, box-sizing,
               width, height, min- and max-width, auto margins
     flow      block layout with margin collapsing; inline layout a word at a
               time, with the reference's measured breaks;
               white-space normal, pre and pre-wrap; text-align; baseline and
               middle alignment
     tables    automatic column widths, collapsed borders
     paint     backgrounds, borders, text with its decoration, images, list
               markers, overflow clipping -- through render.h
   It keeps the reference conventions where they decide where a pixel goes:
   whole-pixel lengths, ems rounded to the nearest pixel, a word's width
   measured whole, a line's height from its text and half-leading.

   The layout runs in the long-lived shell, which on Muroxi may rely on
   64 KiB of stack only. Recursion follows the document's nesting and stops
   at LAYOUT_DEPTH_MAX; deeper content is not laid out, and is refused
   rather than overflowing. No frame holds a large buffer. */

#include "page.h"

#include "cutil.h"
#include "image.h"

#include <lexbor/dom/interfaces/document.h>
#include <lexbor/dom/interfaces/element.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/html/interfaces/document.h>
#include <lexbor/html/interfaces/element.h>

#include <limits.h>
#include <math.h>

#define LAYOUT_DEPTH_MAX 48
#define TEXT_RUNS_MAX 16384
#define DEFAULT_FONT_SIZE 18
#define DEFAULT_FONT_FAMILY "sans"

/* ---- values ------------------------------------------------------------- */

typedef enum { U_NONE, U_AUTO, U_PX, U_DEVICE_PX, U_EM, U_PERCENT, U_NUMBER, U_FR } Unit;

typedef struct {
    float value;
    uint8_t unit;
} Len;

static const Len LEN_NONE = {0, U_NONE};
static const Len LEN_AUTO = {0, U_AUTO};

static inline int round_float(float value)
{
    return (int)lroundf(value);
}

static int scale_px(float value, float scale)
{
    return scale == 1.0f ? (int)value : round_float(value * scale);
}

typedef enum {
    DISPLAY_NONE, DISPLAY_INLINE, DISPLAY_BLOCK, DISPLAY_INLINE_BLOCK, DISPLAY_LIST_ITEM,
    DISPLAY_TABLE, DISPLAY_ROW_GROUP, DISPLAY_ROW, DISPLAY_CELL, DISPLAY_CAPTION,
    DISPLAY_FLEX, DISPLAY_GRID,
} Display;

typedef enum { POS_STATIC, POS_RELATIVE, POS_ABSOLUTE, POS_FIXED, POS_STICKY } Position;
typedef enum { FLEX_ROW, FLEX_ROW_REVERSE, FLEX_COLUMN, FLEX_COLUMN_REVERSE } FlexDirection;
typedef enum { FLEX_NOWRAP, FLEX_WRAP, FLEX_WRAP_REVERSE } FlexWrap;
typedef enum { JUSTIFY_START, JUSTIFY_CENTER, JUSTIFY_END, JUSTIFY_BETWEEN, JUSTIFY_AROUND } Justify;
typedef enum { CROSS_START, CROSS_CENTER, CROSS_END, CROSS_STRETCH } AlignItems;
#define GRID_TRACKS_MAX 8

typedef enum { WS_NORMAL, WS_NOWRAP, WS_PRE, WS_PRE_WRAP, WS_PRE_LINE } WhiteSpace;
typedef enum { ALIGN_LEFT, ALIGN_RIGHT, ALIGN_CENTER, ALIGN_JUSTIFY } TextAlign;
typedef enum { VA_BASELINE, VA_MIDDLE, VA_SUB, VA_SUPER, VA_TOP, VA_BOTTOM, VA_TEXT_TOP, VA_TEXT_BOTTOM } VerticalAlign;
typedef enum { LIST_NONE, LIST_DISC, LIST_CIRCLE, LIST_SQUARE, LIST_DECIMAL } ListStyle;
enum { EDGE_TOP, EDGE_RIGHT, EDGE_BOTTOM, EDGE_LEFT };
enum { DECORATION_UNDERLINE = 0x01u, DECORATION_LINE_THROUGH = 0x02u, DECORATION_OVERLINE = 0x04u };
enum { KERN_AUTO = 0, KERN_NORMAL = 1, KERN_NONE = 2 };
enum { LIG_NO_COMMON = 1, LIG_NO_DISCRETIONARY = 2, LIG_NO_CONTEXTUAL = 4 };
enum {
    NUM_TNUM = 1, NUM_PNUM = 2, NUM_LNUM = 4, NUM_ONUM = 8,
    NUM_ZERO = 16, NUM_FRAC = 32, NUM_AFRC = 64, NUM_ORDN = 128
};

typedef struct {
    int height, ascent, descent, x_height;
} Metrics;

typedef struct Style Style;
struct Style {
    uint8_t display, white_space, text_align, vertical_align, list_style;
    uint8_t font_style_italic, decoration, overflow_hidden, border_box, collapse;
    uint8_t visible, text_transform, background_repeat;
    uint8_t font_kerning, font_variant_ligatures, font_variant_numeric;
    uint8_t position, flex_direction, justify_content, align_items, flex_wrap;
    int font_weight;
    int font_size;
    int z_index;
    bool z_index_set;
    float scale;
    Len line_height_css;           /* as specified, inherited as specified */
    Len letter_spacing_css, word_spacing_css;
    int line_height;               /* computed, px */
    int letter_spacing, word_spacing;
    Len margin[4], padding[4];
    Len width, height, min_width, max_width, min_height, max_height;
    Len top, right, bottom, left;
    Len gap_row, gap_column;
    Len flex_grow, flex_shrink, flex_basis;
    Len grid_columns[GRID_TRACKS_MAX], grid_rows[GRID_TRACKS_MAX];
    uint8_t grid_column_count, grid_row_count;
    const char *grid_areas;
    const char *grid_area_name;
    int grid_column_start, grid_column_span, grid_row_start, grid_row_span;
    Len border_width_css[4];
    int border_width[4];           /* px; 0 when the style is none */
    bool border_solid[4];
    DRenderColor border_color[4];
    bool border_color_set[4];
    DRenderColor color;
    DRenderColor background;
    const char *background_image;  /* arena */
    Len background_size[2];
    int border_spacing;
    const char *font_family;       /* arena */
    const char *font_feature_settings; /* arena */
    DRenderFont *font;
    Metrics metrics;
};

/* Ems and percentages resolve against sizes already in device pixels. */
static int len_px(Len len, const Style *style, int base)
{
    switch (len.unit) {
    case U_PX: return scale_px(len.value, style->scale);
    case U_EM: return round_float(len.value * (float)style->font_size);
    case U_PERCENT: return (int)((float)base * len.value / 100.0f);
    case U_DEVICE_PX: case U_NUMBER: return (int)len.value;
    default: return 0;
    }
}

/* ---- the arena: everything a page allocates lives until the page goes ---- */

typedef struct Chunk {
    struct Chunk *next;
    size_t used, size;
    alignas(max_align_t) unsigned char data[];
} Chunk;

typedef struct {
    Chunk *head;
} Arena;

static void *arena_alloc(Arena *arena, size_t size)
{
    size = (size + alignof(max_align_t) - 1) & ~(alignof(max_align_t) - 1);
    if (!arena->head || arena->head->used + size > arena->head->size) {
        size_t chunk = size > 65536 ? size : 65536;
        Chunk *next = d_xmalloc(sizeof(Chunk) + chunk);
        next->next = arena->head;
        next->used = 0;
        next->size = chunk;
        arena->head = next;
    }
    void *out = arena->head->data + arena->head->used;
    arena->head->used += size;
    memset(out, 0, size);
    return out;
}

static char *arena_strndup(Arena *arena, const char *text, size_t length)
{
    char *out = arena_alloc(arena, length + 1);
    memcpy(out, text, length);
    out[length] = '\0';
    return out;
}

static void arena_free(Arena *arena)
{
    for (Chunk *chunk = arena->head; chunk;) {
        Chunk *next = chunk->next;
        free(chunk);
        chunk = next;
    }
    arena->head = NULL;
}

/* ---- the default stylesheet ----------------------------------------------

   What a page gets before its own <style>: the defaults captured from the
   reference stylesheet, reduced to what the cascade here understands. The
   reader page overrides most of it;
   what it does not override -- list indents, table font size, heading
   weights -- still decides how the page looks, so it must stay as it was. */

static const char DEFAULT_CSS[] =
    "html{display:block;}head,meta,title,link,style,script,template,option,datalist{display:none;}"
    "body{display:block;margin:8px;}"
    "p{display:block;margin-top:1em;margin-bottom:1em;}"
    "b,strong{display:inline;font-weight:bold;}i,em,cite,var,dfn{display:inline;font-style:italic;}"
    "ins,u{text-decoration:underline;}del,s,strike{text-decoration:line-through;}"
    "center{text-align:center;display:block;}"
    /* The default-sheet link rule is deliberately no more specific than an
       authored `a` rule. The reference treats the UA colour as a fallback,
       so component classes such as `.button` can override it. */
    "a{text-decoration:underline;color:#00f;}"
    "h1,h2,h3,h4,h5,h6,div{display:block;}"
    /* Reader typography makes the document structure visible at a glance:
       the title is unmistakable, section headings step down, and a new
       section gets air above it without leaving a large hole below its label. */
    "h1{font-weight:bold;margin-top:1.1em;margin-bottom:.55em;font-size:2.25em;line-height:1.1;}"
    "h2{font-weight:bold;margin-top:1.6em;margin-bottom:.45em;font-size:1.45em;line-height:1.2;}"
    "h3{font-weight:bold;margin-top:1.4em;margin-bottom:.4em;font-size:1.2em;line-height:1.25;}"
    "h4{font-weight:bold;margin-top:1.3em;margin-bottom:.35em;font-size:1.05em;line-height:1.3;}"
    "h5{font-weight:bold;margin-top:1.2em;margin-bottom:.3em;font-size:.95em;line-height:1.35;}"
    "h6{font-weight:bold;margin-top:1.15em;margin-bottom:.3em;font-size:.85em;line-height:1.4;}"
    "br{display:inline-block;}span{display:inline;}img{display:inline-block;}"
    "hr{display:block;margin-top:.5em;margin-bottom:.5em;margin-left:auto;margin-right:auto;"
    "border-style:solid;border-width:1px;border-color:gray;}"
    "table{display:table;border-spacing:2px;font-size:medium;font-weight:normal;font-style:normal;}"
    "tbody,tfoot,thead{display:table-row-group;}tr{display:table-row;}"
    "td,th{display:table-cell;border-width:1px;padding:1px;}th{font-weight:bold;}"
    "caption{display:table-caption;}"
    "tt,code,kbd,samp{font-family:monospace;}"
    "pre,xmp,plaintext,listing{display:block;font-family:monospace;white-space:pre;margin:1em 0;}"
    "ul,menu,dir{display:block;list-style-type:disc;margin-top:1em;margin-bottom:1em;margin-left:0;"
    "margin-right:0;padding-left:40px;}"
    "ol{display:block;list-style-type:decimal;margin-top:1em;margin-bottom:1em;margin-left:0;"
    "margin-right:0;padding-left:40px;}"
    "li{display:list-item;}"
    "ul ul,ol ul{list-style-type:circle;}"
    "ol ol ul,ol ul ul,ul ol ul,ul ul ul{list-style-type:square;}"
    "dd{display:block;margin-left:40px;}dl{display:block;margin-top:1em;margin-bottom:1em;}"
    "dt{display:block;}"
    "ol ul,ul ol,ul ul,ol ol{margin-top:0;margin-bottom:0;}"
    "blockquote{display:block;margin-top:1em;margin-bottom:1em;margin-left:40px;margin-right:40px;}"
    "form{display:block;margin-top:0;}"
    "input,textarea,select,button{margin:0;color:initial;line-height:normal;display:inline-block;}"
    "input[type=\"hidden\"]{display:none;}"
    "article,aside,footer,header,hgroup,nav,section,main,figcaption,address,details,summary,fieldset,legend{display:block;}"
    "sub{vertical-align:sub;font-size:smaller;}sup{vertical-align:super;font-size:smaller;}"
    "figure{display:block;margin-top:1em;margin-bottom:1em;margin-left:40px;margin-right:40px;}";

/* ---- selectors and rules ------------------------------------------------ */

typedef enum { SEL_TAG, SEL_CLASS, SEL_ID, SEL_ATTR, SEL_ATTR_EQUALS, SEL_ROOT, SEL_LINK } SelectorPart;

typedef struct {
    uint8_t kind;
    const char *name;     /* tag, class, id, attribute */
    const char *value;    /* attribute value for SEL_ATTR_EQUALS */
} SimplePart;

/* A compound selector, and how it relates to the one before it (to its
   left): 0 for the rightmost, ' ' descendant, '>' child. */
typedef struct {
    SimplePart parts[6];
    int part_count;
    char combinator;
} Compound;

typedef struct {
    Compound compounds[8];
    int compound_count;
    int specificity;
} Selector;

typedef struct {
    const char *name;     /* property, lowercase */
    const char *value;    /* as written, trimmed */
} Declaration;

typedef struct {
    Selector selector;
    Declaration *declarations;
    int declaration_count;
    int order;
    int layer;
} Rule;

#define CSS_LAYERS_MAX 16

typedef struct {
    Rule *rules;
    size_t count, capacity;
    Declaration *variables;   /* custom properties from :root */
    size_t variable_count, variable_capacity;
    int order;
    const char *layer_names[CSS_LAYERS_MAX];
    int layer_count;
} Sheet;

static bool is_name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || (unsigned char)c >= 0x80;
}

static char *lower_dup(Arena *arena, const char *text, size_t length)
{
    char *out = arena_strndup(arena, text, length);
    for (char *p = out; *p; ++p)
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    return out;
}

/* One selector from [begin, end). False for anything this cascade does not
   understand, which then matches nothing -- the safe failure. */
static bool parse_selector(Arena *arena, const char *begin, const char *end, Selector *out)
{
    *out = (Selector){0};
    const char *p = begin;
    char pending = 0;
    int ids = 0, classes = 0, tags = 0;
    while (p < end) {
        while (p < end && d_isspace(*p)) { ++p; if (out->compound_count) pending = pending ? pending : ' '; }
        if (p >= end) break;
        if (*p == '>') { pending = '>'; ++p; continue; }
        if (out->compound_count == 8) return false;
        Compound *compound = &out->compounds[out->compound_count++];
        compound->combinator = out->compound_count == 1 ? 0 : (pending ? pending : ' ');
        pending = 0;
        while (p < end && !d_isspace(*p) && *p != '>') {
            if (compound->part_count == 6) return false;
            SimplePart *part = &compound->parts[compound->part_count];
            if (*p == '*') { ++p; continue; }
            if (*p == '.' || *p == '#') {
                char kind = *p++;
                const char *start = p;
                while (p < end && is_name_char(*p)) ++p;
                if (p == start) return false;
                *part = (SimplePart){kind == '.' ? SEL_CLASS : SEL_ID, arena_strndup(arena, start, (size_t)(p - start)), NULL};
                if (kind == '.') ++classes; else ++ids;
            } else if (*p == '[') {
                const char *close = memchr(p, ']', (size_t)(end - p));
                if (!close) return false;
                const char *name = p + 1, *equals = memchr(name, '=', (size_t)(close - name));
                if (equals && equals > name && (equals[-1] == '|' || equals[-1] == '~' || equals[-1] == '^' ||
                                                equals[-1] == '$' || equals[-1] == '*'))
                    return false;
                const char *name_end = equals ? equals : close;
                const char *value = equals ? equals + 1 : NULL;
                size_t value_length = value ? (size_t)(close - value) : 0;
                if (value && value_length >= 2 && (value[0] == '"' || value[0] == '\'')) { ++value; value_length -= 2; }
                *part = (SimplePart){equals ? SEL_ATTR_EQUALS : SEL_ATTR,
                                     lower_dup(arena, name, (size_t)(name_end - name)),
                                     value ? arena_strndup(arena, value, value_length) : NULL};
                ++classes;
                p = close + 1;
            } else if (*p == ':') {
                const char *start = ++p;
                while (p < end && is_name_char(*p)) ++p;
                size_t length = (size_t)(p - start);
                if (length == 4 && !d_ncasecmp(start, "root", 4)) *part = (SimplePart){SEL_ROOT, NULL, NULL};
                else if (length == 4 && !d_ncasecmp(start, "link", 4)) *part = (SimplePart){SEL_LINK, NULL, NULL};
                else return false;
                ++classes;
            } else if (is_name_char(*p)) {
                const char *start = p;
                while (p < end && is_name_char(*p)) ++p;
                *part = (SimplePart){SEL_TAG, lower_dup(arena, start, (size_t)(p - start)), NULL};
                ++tags;
            } else {
                return false;
            }
            ++compound->part_count;
        }
    }
    if (!out->compound_count) return false;
    out->specificity = ids * 10000 + classes * 100 + tags;
    return true;
}

static const char *trim_span(const char **begin, const char *end)
{
    while (*begin < end && d_isspace(**begin)) ++*begin;
    while (end > *begin && d_isspace(end[-1])) --end;
    return end;
}

static void push_rule(Sheet *sheet, Rule rule)
{
    d_vec_reserve((void **)&sheet->rules, &sheet->capacity, sheet->count, sizeof(*sheet->rules),
                  sheet->count + 1);
    sheet->rules[sheet->count++] = rule;
}

static void push_variable(Sheet *sheet, Declaration declaration)
{
    for (size_t i = 0; i < sheet->variable_count; ++i)
        if (!strcmp(sheet->variables[i].name, declaration.name)) { sheet->variables[i] = declaration; return; }
    d_vec_reserve((void **)&sheet->variables, &sheet->variable_capacity, sheet->variable_count,
                  sizeof(*sheet->variables), sheet->variable_count + 1);
    sheet->variables[sheet->variable_count++] = declaration;
}

/* A stylesheet into rules. Comments, @-rules and anything unparsable are
   skipped: this reads Distill's own stylesheet and its defaults, and a rule
   it cannot read must cost that rule only. */
static bool supports_property_supported(const char *name, size_t length,
                                        const char *value, size_t value_length)
{
    char property[64];
    if (!length || length >= sizeof(property)) return false;
    for (size_t i = 0; i < length; ++i) {
        char c = name[i];
        property[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    property[length] = '\0';
    if (property[0] == '-' && property[1] == '-') return true;
    static const char *const supported[] = {
        "display", "position", "top", "right", "bottom", "left", "z-index",
        "visibility", "overflow", "opacity", "color", "background",
        "background-color", "background-image", "background-size", "margin",
        "margin-top", "margin-right", "margin-bottom", "margin-left", "padding",
        "padding-top", "padding-right", "padding-bottom", "padding-left", "border",
        "border-top", "border-right", "border-bottom", "border-left",
        "border-width", "border-style", "border-color", "box-sizing", "width",
        "height", "min-width", "max-width", "min-height", "max-height", "font",
        "font-family", "font-size", "font-weight", "font-style", "line-height",
        "letter-spacing", "word-spacing", "text-align", "text-decoration", "text-decoration-line",
        "text-transform", "white-space", "vertical-align", "list-style",
        "list-style-type", "border-collapse", "border-spacing", "flex",
        "flex-direction", "flex-wrap", "flex-flow", "flex-grow", "flex-shrink",
        "flex-basis", "justify-content", "align-items", "align-content", "gap",
        "row-gap", "column-gap", "grid", "grid-template-columns",
        "grid-template-rows", "grid-template-areas", "grid-column",
        "grid-column-start", "grid-column-end", "grid-row", "grid-row-start",
        "grid-row-end", "grid-area", "content"
    };
    bool found = false;
    for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]); ++i)
        if (!strcmp(property, supported[i])) { found = true; break; }
    if (!found || !value_length) return false;
    char val[64];
    if (value_length >= sizeof(val)) value_length = sizeof(val) - 1;
    for (size_t i = 0; i < value_length; ++i) {
        char c = value[i];
        val[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    val[value_length] = '\0';
    if (!strcmp(property, "display")) {
        static const char *const values[] = {
            "none", "block", "inline", "inline-block", "list-item", "table",
            "table-row", "table-cell", "flex", "inline-flex", "grid", "inline-grid"
        };
        for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i)
            if (!strcmp(val, values[i])) return true;
        return false;
    }
    if (!strcmp(property, "position")) {
        return !strcmp(val, "static") || !strcmp(val, "relative") ||
               !strcmp(val, "absolute") || !strcmp(val, "fixed") ||
               !strcmp(val, "sticky");
    }
    return true;
}

static size_t supports_find_operator(const char *text, size_t length, const char *word)
{
    size_t word_length = strlen(word);
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i + word_length <= length; ++i) {
        char c = text[i];
        if (quote) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '(') { ++depth; continue; }
        if (c == ')') { if (depth > 0) --depth; continue; }
        if (depth != 0) continue;
        if (i > 0 && !d_isspace(text[i - 1])) continue;
        if (d_ncasecmp(text + i, word, word_length) != 0) continue;
        if (i + word_length < length && !d_isspace(text[i + word_length])) continue;
        return i;
    }
    return (size_t)-1;
}

static bool supports_condition(const char *text, size_t length);

static bool supports_property_condition(const char *text, size_t length)
{
    int depth = 0;
    char quote = 0;
    size_t colon = (size_t)-1;
    for (size_t i = 0; i < length; ++i) {
        char c = text[i];
        if (quote) { if (c == quote) quote = 0; continue; }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '(') { ++depth; continue; }
        if (c == ')') { if (depth > 0) --depth; continue; }
        if (c == ':' && depth == 0) { colon = i; break; }
    }
    if (colon == (size_t)-1) return false;
    const char *name = text, *name_end = text + colon;
    const char *value = text + colon + 1, *value_end = text + length;
    while (name < name_end && d_isspace(*name)) ++name;
    while (name_end > name && d_isspace(name_end[-1])) --name_end;
    while (value < value_end && d_isspace(*value)) ++value;
    while (value_end > value && d_isspace(value_end[-1])) --value_end;
    return supports_property_supported(name, (size_t)(name_end - name), value,
                                       (size_t)(value_end - value));
}

static bool supports_condition(const char *text, size_t length)
{
    while (length && d_isspace(*text)) { ++text; --length; }
    while (length && d_isspace(text[length - 1])) --length;
    if (!length) return false;
    size_t at = supports_find_operator(text, length, "or");
    if (at != (size_t)-1)
        return supports_condition(text, at) ||
               supports_condition(text + at + 2, length - at - 2);
    at = supports_find_operator(text, length, "and");
    if (at != (size_t)-1)
        return supports_condition(text, at) &&
               supports_condition(text + at + 3, length - at - 3);
    if (length >= 3 && d_ncasecmp(text, "not", 3) == 0 &&
        (length == 3 || d_isspace(text[3])))
        return !supports_condition(text + 3, length - 3);
    if (text[0] == '(') {
        int depth = 0;
        char quote = 0;
        size_t close = (size_t)-1;
        for (size_t i = 0; i < length; ++i) {
            char c = text[i];
            if (quote) { if (c == quote) quote = 0; continue; }
            if (c == '"' || c == '\'') { quote = c; continue; }
            if (c == '(') ++depth;
            else if (c == ')') {
                --depth;
                if (depth == 0) { close = i; break; }
            }
        }
        if (close == length - 1) {
            const char *inner = text + 1;
            size_t inner_length = length - 2;
            if (supports_property_condition(inner, inner_length)) return true;
            return supports_condition(inner, inner_length);
        }
    }
    return false;
}

static int sheet_layer_index(Arena *arena, Sheet *sheet, const char *name, size_t length)
{
    while (length && d_isspace(*name)) { ++name; --length; }
    while (length && d_isspace(name[length - 1])) --length;
    if (!length) {
        if (sheet->layer_count < CSS_LAYERS_MAX) return sheet->layer_count++;
        return CSS_LAYERS_MAX - 1;
    }
    for (int i = 0; i < sheet->layer_count; ++i)
        if (strlen(sheet->layer_names[i]) == length && !memcmp(sheet->layer_names[i], name, length))
            return i;
    if (sheet->layer_count >= CSS_LAYERS_MAX) return CSS_LAYERS_MAX - 1;
    int index = sheet->layer_count++;
    sheet->layer_names[index] = arena_strndup(arena, name, length);
    return index;
}

static void parse_css_layer(Arena *arena, Sheet *sheet, const char *css, int layer);

static void parse_css(Arena *arena, Sheet *sheet, const char *css)
{
    parse_css_layer(arena, sheet, css, CSS_LAYERS_MAX);
}

static void parse_css_layer(Arena *arena, Sheet *sheet, const char *css, int layer)
{
    const char *p = css;
    while (*p) {
        while (*p && d_isspace(*p)) ++p;
        if (!*p) break;
        if (p[0] == '/' && p[1] == '*') {
            const char *close = strstr(p + 2, "*/");
            p = close ? close + 2 : p + strlen(p);
            continue;
        }
        if (*p == '@') {
            const char *scan = p;
            int paren = 0;
            char quote = 0;
            while (*scan) {
                char c = *scan;
                if (quote) {
                    if (c == '\\' && scan[1]) { scan += 2; continue; }
                    if (c == quote) quote = 0;
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == '(') {
                    ++paren;
                } else if (c == ')') {
                    if (paren > 0) --paren;
                } else if (paren == 0 && (c == ';' || c == '{')) {
                    break;
                }
                ++scan;
            }
            if (!*scan) break;
            if (*scan == ';') {
                if (scan - p >= 7 && d_ncasecmp(p, "@layer", 6) == 0 &&
                    (p[6] == ' ' || p[6] == '\t')) {
                    const char *start = p + 6, *end = scan;
                    while (start < end) {
                        const char *comma = memchr(start, ',', (size_t)(end - start));
                        const char *piece_end = comma ? comma : end;
                        sheet_layer_index(arena, sheet, start, (size_t)(piece_end - start));
                        if (!comma) break;
                        start = comma + 1;
                    }
                }
                p = scan + 1;
                continue;
            }
            const char *open = scan;
            int depth = 0;
            const char *q = open;
            for (; *q; ++q) {
                if (*q == '{') ++depth;
                else if (*q == '}' && --depth == 0) break;
            }
            if (!*q) break;
            const char *prelude = p;
            size_t prelude_length = (size_t)(open - p);
            const char *body = open + 1;
            size_t body_length = (size_t)(q - body);
            if (prelude_length >= 7 && d_ncasecmp(prelude, "@layer", 6) == 0 &&
                (prelude_length == 6 || d_isspace(prelude[6]))) {
                const char *name = prelude + 6;
                size_t name_length = prelude_length - 6;
                int child_layer = sheet_layer_index(arena, sheet, name, name_length);
                char *copy = arena_strndup(arena, body, body_length);
                parse_css_layer(arena, sheet, copy, child_layer);
            } else if (prelude_length >= 9 && d_ncasecmp(prelude, "@supports", 9) == 0 &&
                       (prelude_length == 9 || d_isspace(prelude[9]))) {
                const char *condition = prelude + 9;
                size_t condition_length = prelude_length - 9;
                if (supports_condition(condition, condition_length)) {
                    char *copy = arena_strndup(arena, body, body_length);
                    parse_css_layer(arena, sheet, copy, layer);
                }
            }
            p = *q ? q + 1 : q;
            continue;
        }
        const char *open = strchr(p, '{');
        if (!open) break;
        const char *close = strchr(open, '}');
        if (!close) break;
        Declaration *declarations = NULL;
        size_t count = 0, capacity = 0;
        const char *d = open + 1;
        while (d < close) {
            const char *stop = d;
            int paren = 0;
            char quote = 0;
            for (; stop < close; ++stop) {
                if (quote) { if (*stop == quote) quote = 0; continue; }
                if (*stop == '"' || *stop == '\'') quote = *stop;
                else if (*stop == '(') ++paren;
                else if (*stop == ')') --paren;
                else if (*stop == ';' && paren <= 0) break;
            }
            const char *colon = memchr(d, ':', (size_t)(stop - d));
            if (colon) {
                const char *name = d, *name_end = trim_span(&name, colon);
                const char *value = colon + 1, *value_end = trim_span(&value, stop);
                const char *important = value_end - value >= 10 ? value_end - 10 : NULL;
                if (important && !d_ncasecmp(important, "!important", 10)) {
                    value_end = important;
                    value_end = trim_span(&value, value_end);
                }
                if (name_end > name && value_end >= value) {
                    d_vec_reserve((void **)&declarations, &capacity, count, sizeof(*declarations), count + 1);
                    declarations[count++] = (Declaration){lower_dup(arena, name, (size_t)(name_end - name)),
                                                          arena_strndup(arena, value, (size_t)(value_end - value))};
                }
            }
            d = stop + 1;
        }
        Declaration *kept = count ? arena_alloc(arena, count * sizeof(*kept)) : NULL;
        if (count) memcpy(kept, declarations, count * sizeof(*kept));
        free(declarations);
        const char *s = p;
        while (s < open) {
            const char *comma = s;
            while (comma < open && *comma != ',') ++comma;
            const char *begin = s, *end = trim_span(&begin, comma);
            Rule rule = {.declarations = kept, .declaration_count = (int)count,
                         .order = sheet->order++, .layer = layer};
            if (end > begin && parse_selector(arena, begin, end, &rule.selector)) {
                bool root = rule.selector.compound_count == 1 && rule.selector.compounds[0].part_count == 1 &&
                            rule.selector.compounds[0].parts[0].kind == SEL_ROOT;
                if (root)
                    for (size_t i = 0; i < count; ++i)
                        if (kept[i].name[0] == '-' && kept[i].name[1] == '-') push_variable(sheet, kept[i]);
                push_rule(sheet, rule);
            }
            s = comma + 1;
        }
        p = close + 1;
    }
}

/* ---- matching ----------------------------------------------------------- */

static const char *element_tag(lxb_dom_element_t *element)
{
    size_t length = 0;
    const lxb_char_t *name = lxb_dom_element_local_name(element, &length);
    return name ? (const char *)name : "";
}

static const char *element_attr(lxb_dom_element_t *element, const char *name)
{
    size_t length = 0;
    const lxb_char_t *value = lxb_dom_element_get_attribute(element, (const lxb_char_t *)name,
                                                             strlen(name), &length);
    return value ? (const char *)value : NULL;
}

static bool has_class(lxb_dom_element_t *element, const char *name)
{
    const char *classes = element_attr(element, "class");
    if (!classes) return false;
    size_t length = strlen(name);
    for (const char *p = classes; *p;) {
        while (*p && d_isspace(*p)) ++p;
        const char *start = p;
        while (*p && !d_isspace(*p)) ++p;
        if ((size_t)(p - start) == length && !memcmp(start, name, length)) return true;
    }
    return false;
}

static lxb_dom_element_t *parent_element(lxb_dom_element_t *element)
{
    lxb_dom_node_t *parent = lxb_dom_interface_node(element)->parent;
    return parent && parent->type == LXB_DOM_NODE_TYPE_ELEMENT ? lxb_dom_interface_element(parent) : NULL;
}

static bool match_compound(lxb_dom_element_t *element, const Compound *compound)
{
    for (int i = 0; i < compound->part_count; ++i) {
        const SimplePart *part = &compound->parts[i];
        switch (part->kind) {
        case SEL_TAG:
            if (d_casecmp(element_tag(element), part->name)) return false;
            break;
        case SEL_CLASS:
            if (!has_class(element, part->name)) return false;
            break;
        case SEL_ID: {
            const char *id = element_attr(element, "id");
            if (!id || strcmp(id, part->name)) return false;
            break;
        }
        case SEL_ATTR:
            if (!element_attr(element, part->name)) return false;
            break;
        case SEL_ATTR_EQUALS: {
            const char *value = element_attr(element, part->name);
            if (!value || d_casecmp(value, part->value)) return false;
            break;
        }
        case SEL_ROOT:
            if (parent_element(element)) return false;
            break;
        case SEL_LINK:
            if (d_casecmp(element_tag(element), "a") || !element_attr(element, "href")) return false;
            break;
        }
    }
    return true;
}

/* Right to left: compound `index` against `element`, then what lies to its
   left against ancestors. Bounded by the selector's length (8). */
static bool match_from(lxb_dom_element_t *element, const Selector *selector, int index)
{
    if (!match_compound(element, &selector->compounds[index])) return false;
    if (index == 0) return true;
    char combinator = selector->compounds[index].combinator;
    for (lxb_dom_element_t *up = parent_element(element); up; up = parent_element(up)) {
        if (match_from(up, selector, index - 1)) return true;
        if (combinator == '>') return false;
    }
    return false;
}

static bool selector_matches(lxb_dom_element_t *element, const Selector *selector)
{
    return match_from(element, selector, selector->compound_count - 1);
}

/* ---- values from text --------------------------------------------------- */

static bool word_is(const char *value, const char *word)
{
    return !d_casecmp(value, word);
}

static bool parse_len(const char *value, Len *out)
{
    while (d_isspace(*value)) ++value;
    if (word_is(value, "auto")) { *out = LEN_AUTO; return true; }
    if (word_is(value, "none")) { *out = LEN_NONE; return true; }
    char *end = NULL;
    float number = (float)d_strtod(value, &end);
    if (end == value) return false;
    while (d_isspace(*end)) ++end;
    if (!*end) *out = (Len){number, number == 0 ? U_PX : U_NUMBER};
    else if (!d_ncasecmp(end, "px", 2)) *out = (Len){number, U_PX};
    else if (!d_ncasecmp(end, "em", 2)) *out = (Len){number, U_EM};
    else if (!d_ncasecmp(end, "rem", 3)) *out = (Len){number * DEFAULT_FONT_SIZE, U_PX};
    else if (*end == '%') *out = (Len){number, U_PERCENT};
    else if (!d_ncasecmp(end, "pt", 2)) *out = (Len){number, U_PX};
    else return false;
    return true;
}

static bool parse_track(const char *value, Len *out)
{
    while (d_isspace(*value)) ++value;
    if (word_is(value, "auto")) { *out = LEN_AUTO; return true; }
    char *end = NULL;
    float number = (float)d_strtod(value, &end);
    if (end == value) return false;
    while (d_isspace(*end)) ++end;
    if (!d_ncasecmp(end, "fr", 2) && (!end[2] || d_isspace(end[2]))) {
        *out = (Len){number, U_FR};
        return true;
    }
    return parse_len(value, out);
}

static bool parse_grid_tracks(const char *value, Len *out, uint8_t *count)
{
    *count = 0;
    const char *p = value;
    while (*p && *count < GRID_TRACKS_MAX) {
        while (d_isspace(*p) || *p == ',') ++p;
        if (!*p) break;
        if (!d_ncasecmp(p, "repeat(", 7)) {
            char *end = NULL;
            long repeat = strtol(p + 7, &end, 10);
            if (end == p + 7 || repeat < 1 || repeat > GRID_TRACKS_MAX) return false;
            while (d_isspace(*end)) ++end;
            if (*end != ',') return false;
            const char *inner = end + 1;
            while (d_isspace(*inner)) ++inner;
            const char *close = strchr(inner, ')');
            if (!close) return false;
            char track[64];
            size_t length = (size_t)(close - inner);
            while (length && d_isspace(inner[length - 1])) --length;
            if (length >= sizeof(track)) return false;
            memcpy(track, inner, length);
            track[length] = '\0';
            Len parsed;
            if (!parse_track(track, &parsed)) return false;
            for (long i = 0; i < repeat && *count < GRID_TRACKS_MAX; ++i)
                out[(*count)++] = parsed;
            p = close + 1;
            continue;
        }
        const char *start = p;
        while (*p && !d_isspace(*p) && *p != ',') ++p;
        char token[64];
        size_t length = (size_t)(p - start);
        if (!length || length >= sizeof(token)) return false;
        memcpy(token, start, length);
        token[length] = '\0';
        Len parsed;
        if (!parse_track(token, &parsed)) return false;
        out[(*count)++] = parsed;
    }
    return *count > 0;
}

static bool parse_number_value(const char *value, Len *out)
{
    while (d_isspace(*value)) ++value;
    char *end = NULL;
    float number = (float)d_strtod(value, &end);
    if (end == value) return false;
    *out = (Len){number, U_NUMBER};
    return true;
}

static bool parse_grid_part(const char *text, size_t length, int *line, int *span)
{
    char token[64];
    while (length && d_isspace(*text)) { ++text; --length; }
    while (length && d_isspace(text[length - 1])) --length;
    if (!length || length >= sizeof(token)) return false;
    memcpy(token, text, length);
    token[length] = '\0';
    if (word_is(token, "auto")) { *line = 0; *span = 1; return true; }
    const char *p = token;
    if (!d_ncasecmp(p, "span", 4) && (d_isspace(p[4]) || !p[4])) {
        p += 4;
        while (d_isspace(*p)) ++p;
        char *end = NULL;
        long n = strtol(p, &end, 10);
        if (end == p || n < 1 || n > GRID_TRACKS_MAX) return false;
        *line = 0;
        *span = (int)n;
        return true;
    }
    char *end = NULL;
    long n = strtol(p, &end, 10);
    while (end && d_isspace(*end)) ++end;
    if (end == p || (end && *end) || n < -GRID_TRACKS_MAX || n > GRID_TRACKS_MAX || n == 0) return false;
    *line = (int)n;
    *span = 1;
    return true;
}

static bool parse_grid_span(const char *value, int *start, int *span)
{
    *start = 0;
    *span = 1;
    const char *slash = strchr(value, '/');
    if (!slash) return parse_grid_part(value, strlen(value), start, span);
    int start_line = 0, start_span = 1, end_line = 0, end_span = 1;
    if (!parse_grid_part(value, (size_t)(slash - value), &start_line, &start_span)) return false;
    if (!parse_grid_part(slash + 1, strlen(slash + 1), &end_line, &end_span)) return false;
    if (start_line > 0 && end_line > start_line) {
        *start = start_line;
        *span = end_line - start_line;
    } else if (start_span > 1) {
        *start = start_line > 0 ? start_line : 0;
        *span = start_span;
    } else if (end_span > 1) {
        *start = start_line > 0 ? start_line : 0;
        *span = end_span;
    } else {
        *start = start_line > 0 ? start_line : 0;
        *span = 1;
    }
    return true;
}

static bool parse_grid_line_span(const char *start_text, size_t start_len,
                                 const char *end_text, size_t end_len,
                                 int *start, int *span)
{
    int start_line = 0, start_span = 1, end_line = 0, end_span = 1;
    parse_grid_part(start_text, start_len, &start_line, &start_span);
    parse_grid_part(end_text, end_len, &end_line, &end_span);
    if (start_line > 0 && end_line > start_line) {
        *start = start_line;
        *span = end_line - start_line;
    } else if (start_span > 1) {
        *start = start_line > 0 ? start_line : 0;
        *span = start_span;
    } else if (end_span > 1) {
        *start = start_line > 0 ? start_line : 0;
        *span = end_span;
    } else {
        *start = start_line > 0 ? start_line : 0;
        *span = 1;
    }
    return true;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_color(const char *value, DRenderColor *out)
{
    while (d_isspace(*value)) ++value;
    if (value[0] == '#') {
        size_t length = 0;
        while (hex_digit(value[1 + length]) >= 0) ++length;
        if (length == 3 || length == 4) {
            int c[4] = {15, 15, 15, 15};
            for (size_t i = 0; i < length; ++i) c[i] = hex_digit(value[1 + i]);
            *out = (DRenderColor){(uint8_t)(c[0] * 17), (uint8_t)(c[1] * 17), (uint8_t)(c[2] * 17), (uint8_t)(c[3] * 17)};
            return true;
        }
        if (length == 6 || length == 8) {
            int c[4] = {0, 0, 0, 255};
            for (size_t i = 0; i < length / 2; ++i)
                c[i] = hex_digit(value[1 + i * 2]) * 16 + hex_digit(value[2 + i * 2]);
            *out = (DRenderColor){(uint8_t)c[0], (uint8_t)c[1], (uint8_t)c[2], (uint8_t)c[3]};
            return true;
        }
        return false;
    }
    if (!d_ncasecmp(value, "rgb", 3)) {
        const char *open = strchr(value, '(');
        if (!open) return false;
        float c[4] = {0, 0, 0, 1};
        const char *p = open + 1;
        for (int i = 0; i < 4; ++i) {
            char *end = NULL;
            c[i] = (float)d_strtod(p, &end);
            if (end == p) { if (i < 3) return false; c[3] = 1; break; }
            p = end;
            if (*p == '%') { c[i] = i < 3 ? c[i] * 2.55f : c[i] / 100.0f; ++p; }
            while (*p == ' ' || *p == ',' || *p == '/') ++p;
            if (*p == ')') { if (i < 3) return false; break; }
        }
        *out = (DRenderColor){(uint8_t)lroundf(fminf(fmaxf(c[0], 0), 255)), (uint8_t)lroundf(fminf(fmaxf(c[1], 0), 255)),
                              (uint8_t)lroundf(fminf(fmaxf(c[2], 0), 255)), (uint8_t)lroundf(fminf(fmaxf(c[3], 0), 1) * 255)};
        return true;
    }
    static const struct { const char *name; uint32_t rgb; } named[] = {
        {"black", 0x000000}, {"white", 0xffffff}, {"gray", 0x808080}, {"grey", 0x808080},
        {"silver", 0xc0c0c0}, {"red", 0xff0000}, {"green", 0x008000}, {"blue", 0x0000ff},
        {"yellow", 0xffff00}, {"navy", 0x000080}, {"maroon", 0x800000}, {"purple", 0x800080},
        {"teal", 0x008080}, {"olive", 0x808000}, {"lime", 0x00ff00}, {"aqua", 0x00ffff},
        {"fuchsia", 0xff00ff}, {"orange", 0xffa500},
    };
    if (word_is(value, "transparent")) { *out = (DRenderColor){0, 0, 0, 0}; return true; }
    for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); ++i)
        if (word_is(value, named[i].name)) {
            *out = (DRenderColor){(uint8_t)(named[i].rgb >> 16), (uint8_t)(named[i].rgb >> 8), (uint8_t)named[i].rgb, 255};
            return true;
        }
    return false;
}

/* The next whitespace-separated token of a shorthand, parentheses kept
   whole: "1px solid rgba(0, 0, 0, .5)" is three. */
static bool next_token(const char **cursor, char *out, size_t capacity)
{
    const char *p = *cursor;
    while (d_isspace(*p)) ++p;
    if (!*p) return false;
    size_t length = 0;
    int paren = 0;
    while (*p && (paren || !d_isspace(*p))) {
        if (*p == '(') ++paren;
        else if (*p == ')') --paren;
        if (length + 1 < capacity) out[length++] = *p;
        ++p;
    }
    out[length] = '\0';
    *cursor = p;
    return true;
}

/* ---- the cascade -------------------------------------------------------- */

typedef struct {
    Arena arena;
    Sheet sheet;
    DRenderContext *renderer;      /* for fonts and measurement */
    int viewport_width;
    /* Fonts by what makes them different. */
    struct FontEntry { const char *family; int size, weight; bool italic; unsigned decoration;
                       int letter_spacing, word_spacing;
                       uint8_t font_kerning, font_variant_ligatures, font_variant_numeric;
                       const char *font_feature_settings;
                       DRenderFont *font; Metrics metrics; } *fonts;
    size_t font_count, font_capacity;
} Cascade;

/* var() references resolved from :root, into `out`. */
static void substitute_vars(const Sheet *sheet, const char *value, char *out, size_t capacity)
{
    size_t used = 0;
    for (const char *p = value; *p && used + 1 < capacity;) {
        if (!d_ncasecmp(p, "var(", 4)) {
            const char *name = p + 4;
            while (d_isspace(*name)) ++name;
            const char *end = name;
            while (*end && *end != ')' && *end != ',' && !d_isspace(*end)) ++end;
            const char *close = strchr(end, ')');
            const char *found = NULL;
            for (size_t i = 0; i < sheet->variable_count; ++i)
                if (strlen(sheet->variables[i].name) == (size_t)(end - name) &&
                    !memcmp(sheet->variables[i].name, name, (size_t)(end - name)))
                    found = sheet->variables[i].value;
            if (!found && *end == ',') {
                const char *fallback = end + 1;
                while (d_isspace(*fallback)) ++fallback;
                size_t length = close ? (size_t)(close - fallback) : strlen(fallback);
                for (size_t i = 0; i < length && used + 1 < capacity; ++i) out[used++] = fallback[i];
            }
            for (const char *f = found ? found : ""; *f && used + 1 < capacity; ++f) out[used++] = *f;
            p = close ? close + 1 : p + strlen(p);
            continue;
        }
        out[used++] = *p++;
    }
    out[used] = '\0';
}

static void set_edges(Len edges[4], const char *value)
{
    Len values[4];
    int count = 0;
    char token[64];
    const char *cursor = value;
    while (count < 4 && next_token(&cursor, token, sizeof(token)))
        if (parse_len(token, &values[count])) ++count;
    if (count == 0) return;
    if (count == 1) values[1] = values[2] = values[3] = values[0];
    else if (count == 2) { values[2] = values[0]; values[3] = values[1]; }
    else if (count == 3) values[3] = values[1];
    for (int i = 0; i < 4; ++i) edges[i] = values[i];
}

static bool parse_border_width(const char *token, Len *out)
{
    if (word_is(token, "thin")) { *out = (Len){1, U_PX}; return true; }
    if (word_is(token, "medium")) { *out = (Len){3, U_PX}; return true; }
    if (word_is(token, "thick")) { *out = (Len){5, U_PX}; return true; }
    return parse_len(token, out) && out->unit != U_AUTO;
}

static bool border_style_word(const char *token, bool *solid)
{
    static const char *drawn[] = {"solid", "dashed", "dotted", "double", "groove", "ridge", "inset", "outset"};
    if (word_is(token, "none") || word_is(token, "hidden")) { *solid = false; return true; }
    for (size_t i = 0; i < sizeof(drawn) / sizeof(drawn[0]); ++i)
        if (word_is(token, drawn[i])) { *solid = true; return true; }
    return false;
}

/* "1px solid #ccc" onto the edges selected by `mask` (bit per edge). */
static void set_border(Style *style, unsigned mask, const char *value)
{
    char token[96];
    const char *cursor = value;
    Len width = {3, U_PX};
    bool solid = false, have_width = false, have_style = false, have_color = false;
    DRenderColor color = {0, 0, 0, 0};
    while (next_token(&cursor, token, sizeof(token))) {
        if (!have_style && border_style_word(token, &solid)) have_style = true;
        else if (!have_width && parse_border_width(token, &width)) have_width = true;
        else if (!have_color && parse_color(token, &color)) have_color = true;
    }
    for (int edge = 0; edge < 4; ++edge) {
        if (!(mask & (1u << edge))) continue;
        style->border_width_css[edge] = width;
        style->border_solid[edge] = solid;
        style->border_color_set[edge] = have_color;
        if (have_color) style->border_color[edge] = color;
    }
}

static int font_weight_value(const char *value, int parent)
{
    if (word_is(value, "normal")) return 400;
    if (word_is(value, "bold")) return 700;
    if (word_is(value, "bolder")) return parent < 600 ? 700 : 900;
    if (word_is(value, "lighter")) return parent > 500 ? 400 : 100;
    int number = (int)strtol(value, NULL, 10);
    return number > 0 ? number : parent;
}

static int font_size_value(const char *value, const Style *parent)
{
    static const struct { const char *name; int numerator, denominator; } keywords[] = {
        {"xx-small", 3, 5}, {"x-small", 3, 4}, {"small", 8, 9}, {"medium", 1, 1},
        {"large", 6, 5}, {"x-large", 3, 2}, {"xx-large", 2, 1},
    };
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); ++i)
        if (word_is(value, keywords[i].name))
            return scale_px(DEFAULT_FONT_SIZE * keywords[i].numerator / keywords[i].denominator,
                            parent->scale);
    if (word_is(value, "smaller")) return (int)(parent->font_size / 1.2);
    if (word_is(value, "larger")) return (int)(parent->font_size * 1.2);
    Len len;
    if (!parse_len(value, &len)) return parent->font_size;
    return len_px(len, parent, parent->font_size);
}

static void apply_declaration(Style *style, const Style *parent, const char *name, const char *value)
{
    bool inherit = word_is(value, "inherit");
    if (!strcmp(name, "display")) {
        static const struct { const char *word; Display display; } words[] = {
            {"none", DISPLAY_NONE}, {"inline", DISPLAY_INLINE}, {"block", DISPLAY_BLOCK},
            {"inline-block", DISPLAY_INLINE_BLOCK}, {"list-item", DISPLAY_LIST_ITEM},
            {"table", DISPLAY_TABLE}, {"inline-table", DISPLAY_TABLE},
            {"table-row-group", DISPLAY_ROW_GROUP}, {"table-header-group", DISPLAY_ROW_GROUP},
            {"table-footer-group", DISPLAY_ROW_GROUP}, {"table-row", DISPLAY_ROW},
            {"table-cell", DISPLAY_CELL}, {"table-caption", DISPLAY_CAPTION},
            {"flex", DISPLAY_FLEX}, {"inline-flex", DISPLAY_FLEX},
            {"grid", DISPLAY_GRID}, {"inline-grid", DISPLAY_GRID},
        };
        for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i)
            if (word_is(value, words[i].word)) style->display = (uint8_t)words[i].display;
    } else if (!strcmp(name, "margin")) set_edges(style->margin, value);
    else if (!strcmp(name, "padding")) set_edges(style->padding, value);
    else if (!strncmp(name, "margin-", 7) || !strncmp(name, "padding-", 8)) {
        bool margin = name[0] == 'm';
        const char *side = name + (margin ? 7 : 8);
        int edge = !strcmp(side, "top") ? EDGE_TOP : !strcmp(side, "right") ? EDGE_RIGHT :
                   !strcmp(side, "bottom") ? EDGE_BOTTOM : !strcmp(side, "left") ? EDGE_LEFT : -1;
        Len len;
        if (edge >= 0 && parse_len(value, &len)) (margin ? style->margin : style->padding)[edge] = len;
    } else if (!strcmp(name, "border")) set_border(style, 0xfu, value);
    else if (!strcmp(name, "border-top")) set_border(style, 1u << EDGE_TOP, value);
    else if (!strcmp(name, "border-right")) set_border(style, 1u << EDGE_RIGHT, value);
    else if (!strcmp(name, "border-bottom")) set_border(style, 1u << EDGE_BOTTOM, value);
    else if (!strcmp(name, "border-left")) set_border(style, 1u << EDGE_LEFT, value);
    else if (!strcmp(name, "border-width") || !strcmp(name, "border-style") || !strcmp(name, "border-color")) {
        char token[96];
        const char *cursor = value;
        int count = 0;
        char values[4][96];
        while (count < 4 && next_token(&cursor, token, sizeof(token))) snprintf(values[count++], 96, "%s", token);
        if (!count) return;
        int map[4][4] = {{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}};
        for (int edge = 0; edge < 4; ++edge) {
            const char *v = values[map[count - 1][edge]];
            if (name[7] == 'w') { Len len; if (parse_border_width(v, &len)) style->border_width_css[edge] = len; }
            else if (name[7] == 's') { bool solid; if (border_style_word(v, &solid)) style->border_solid[edge] = solid; }
            else { DRenderColor c; if (parse_color(v, &c)) { style->border_color[edge] = c; style->border_color_set[edge] = true; } }
        }
    } else if (!strncmp(name, "border-", 7) && (strstr(name, "-width") || strstr(name, "-style") || strstr(name, "-color"))) {
        const char *side = name + 7;
        int edge = !strncmp(side, "top", 3) ? EDGE_TOP : !strncmp(side, "right", 5) ? EDGE_RIGHT :
                   !strncmp(side, "bottom", 6) ? EDGE_BOTTOM : !strncmp(side, "left", 4) ? EDGE_LEFT : -1;
        if (edge < 0) return;
        if (strstr(name, "-width")) { Len len; if (parse_border_width(value, &len)) style->border_width_css[edge] = len; }
        else if (strstr(name, "-style")) { bool solid; if (border_style_word(value, &solid)) style->border_solid[edge] = solid; }
        else { DRenderColor c; if (parse_color(value, &c)) { style->border_color[edge] = c; style->border_color_set[edge] = true; } }
    } else if (!strcmp(name, "color")) {
        DRenderColor c;
        if (inherit) style->color = parent->color;
        else if (word_is(value, "initial")) style->color = (DRenderColor){0, 0, 0, 255};
        else if (parse_color(value, &c)) style->color = c;
    } else if (!strcmp(name, "background") || !strcmp(name, "background-color") || !strcmp(name, "background-image")) {
        char token[256];
        const char *cursor = value;
        while (next_token(&cursor, token, sizeof(token))) {
            DRenderColor c;
            if (!d_ncasecmp(token, "url(", 4)) {
                const char *start = token + 4;
                char *close = strrchr(token, ')');
                if (close) *close = '\0';
                if (*start == '"' || *start == '\'') { ++start; size_t n = strlen(start); if (n) ((char *)start)[n - 1] = '\0'; }
                style->background_image = start;   /* copied by the caller */
            } else if (!d_ncasecmp(token, "var(", 4)) {
                /* An unresolved custom property contributes no paint. */
                continue;
            } else if (word_is(token, "none")) {
                if (!strcmp(name, "background-image")) style->background_image = NULL;
            } else if (parse_color(token, &c)) {
                style->background = c;
            }
        }
    } else if (!strcmp(name, "background-size")) {
        char token[64];
        const char *cursor = value;
        for (int i = 0; i < 2 && next_token(&cursor, token, sizeof(token)); ++i)
            parse_len(token, &style->background_size[i]);
    } else if (!strcmp(name, "font-family")) {
        style->font_family = inherit ? parent->font_family : value;   /* copied by the caller */
    } else if (!strcmp(name, "font-size")) {
        style->font_size = inherit ? parent->font_size : font_size_value(value, parent);
    } else if (!strcmp(name, "font-weight")) {
        style->font_weight = inherit ? parent->font_weight : font_weight_value(value, parent->font_weight);
    } else if (!strcmp(name, "font-style")) {
        style->font_style_italic = inherit ? parent->font_style_italic : (word_is(value, "italic") || word_is(value, "oblique"));
    } else if (!strcmp(name, "font")) {
        /* Only "inherit", and then as the reference read it: style, weight,
           size and line height come from the parent, the family does not --
           a button keeps the face its class gave it. */
        if (inherit) {
            style->font_size = parent->font_size;
            style->font_weight = parent->font_weight;
            style->font_style_italic = parent->font_style_italic;
            style->line_height_css = parent->line_height_css;
        }
    } else if (!strcmp(name, "font-kerning")) {
        style->font_kerning = word_is(value, "none") ? KERN_NONE :
                              word_is(value, "normal") ? KERN_NORMAL : KERN_AUTO;
    } else if (!strcmp(name, "font-variant-ligatures") ||
               !strcmp(name, "font-variant-numeric") || !strcmp(name, "font-variant")) {
        char token[64];
        const char *cursor = value;
        bool ligatures = !strcmp(name, "font-variant-ligatures") || !strcmp(name, "font-variant");
        bool numeric = !strcmp(name, "font-variant-numeric") || !strcmp(name, "font-variant");
        while (next_token(&cursor, token, sizeof(token))) {
            if (word_is(token, "none")) {
                if (ligatures) style->font_variant_ligatures = LIG_NO_COMMON | LIG_NO_DISCRETIONARY | LIG_NO_CONTEXTUAL;
                if (numeric) style->font_variant_numeric = 0;
            } else if (word_is(token, "normal")) {
                if (ligatures) style->font_variant_ligatures = 0;
                if (numeric) style->font_variant_numeric = 0;
            } else if (word_is(token, "no-common-ligatures")) style->font_variant_ligatures |= LIG_NO_COMMON;
            else if (word_is(token, "common-ligatures")) style->font_variant_ligatures &= (uint8_t)~LIG_NO_COMMON;
            else if (word_is(token, "no-discretionary-ligatures")) style->font_variant_ligatures |= LIG_NO_DISCRETIONARY;
            else if (word_is(token, "discretionary-ligatures")) style->font_variant_ligatures &= (uint8_t)~LIG_NO_DISCRETIONARY;
            else if (word_is(token, "no-contextual")) style->font_variant_ligatures |= LIG_NO_CONTEXTUAL;
            else if (word_is(token, "contextual")) style->font_variant_ligatures &= (uint8_t)~LIG_NO_CONTEXTUAL;
            else if (word_is(token, "tabular-nums")) style->font_variant_numeric |= NUM_TNUM;
            else if (word_is(token, "proportional-nums")) style->font_variant_numeric |= NUM_PNUM;
            else if (word_is(token, "lining-nums")) style->font_variant_numeric |= NUM_LNUM;
            else if (word_is(token, "oldstyle-nums")) style->font_variant_numeric |= NUM_ONUM;
            else if (word_is(token, "slashed-zero")) style->font_variant_numeric |= NUM_ZERO;
            else if (word_is(token, "diagonal-fractions")) style->font_variant_numeric |= NUM_FRAC;
            else if (word_is(token, "stacked-fractions")) style->font_variant_numeric |= NUM_AFRC;
            else if (word_is(token, "ordinal")) style->font_variant_numeric |= NUM_ORDN;
        }
    } else if (!strcmp(name, "font-feature-settings")) {
        if (word_is(value, "normal")) style->font_feature_settings = NULL;
        else style->font_feature_settings = value;
    } else if (!strcmp(name, "line-height")) {
        Len len;
        if (inherit) style->line_height_css = parent->line_height_css;
        else if (word_is(value, "normal")) style->line_height_css = LEN_NONE;
        else if (parse_len(value, &len)) style->line_height_css = len;
    } else if (!strcmp(name, "letter-spacing")) {
        Len len;
        if (inherit) style->letter_spacing_css = parent->letter_spacing_css;
        else if (word_is(value, "normal")) style->letter_spacing_css = LEN_NONE;
        else if (parse_len(value, &len)) style->letter_spacing_css = len;
    } else if (!strcmp(name, "word-spacing")) {
        Len len;
        if (inherit) style->word_spacing_css = parent->word_spacing_css;
        else if (word_is(value, "normal")) style->word_spacing_css = LEN_NONE;
        else if (parse_len(value, &len)) style->word_spacing_css = len;
    } else if (!strcmp(name, "text-align")) {
        style->text_align = word_is(value, "right") || word_is(value, "end") ? ALIGN_RIGHT :
                            word_is(value, "center") ? ALIGN_CENTER :
                            word_is(value, "justify") ? ALIGN_JUSTIFY : ALIGN_LEFT;
    } else if (!strcmp(name, "text-decoration") || !strcmp(name, "text-decoration-line")) {
        unsigned decoration = 0;
        if (strstr(value, "underline")) decoration |= DECORATION_UNDERLINE;
        if (strstr(value, "line-through")) decoration |= DECORATION_LINE_THROUGH;
        if (strstr(value, "overline")) decoration |= DECORATION_OVERLINE;
        style->decoration = (uint8_t)decoration;
    } else if (!strcmp(name, "white-space")) {
        style->white_space = word_is(value, "pre") ? WS_PRE : word_is(value, "pre-wrap") ? WS_PRE_WRAP :
                             word_is(value, "nowrap") ? WS_NOWRAP : word_is(value, "pre-line") ? WS_PRE_LINE : WS_NORMAL;
    } else if (!strcmp(name, "width")) parse_len(value, &style->width);
    else if (!strcmp(name, "height")) parse_len(value, &style->height);
    else if (!strcmp(name, "min-width")) parse_len(value, &style->min_width);
    else if (!strcmp(name, "max-width")) parse_len(value, &style->max_width);
    else if (!strcmp(name, "min-height")) parse_len(value, &style->min_height);
    else if (!strcmp(name, "max-height")) parse_len(value, &style->max_height);
    else if (!strcmp(name, "box-sizing")) style->border_box = word_is(value, "border-box");
    else if (!strcmp(name, "vertical-align")) {
        style->vertical_align = word_is(value, "middle") ? VA_MIDDLE : word_is(value, "sub") ? VA_SUB :
                                word_is(value, "super") ? VA_SUPER : word_is(value, "top") ? VA_TOP :
                                word_is(value, "bottom") ? VA_BOTTOM : word_is(value, "text-top") ? VA_TEXT_TOP :
                                word_is(value, "text-bottom") ? VA_TEXT_BOTTOM : VA_BASELINE;
    } else if (!strcmp(name, "list-style-type") || !strcmp(name, "list-style")) {
        if (strstr(value, "none")) style->list_style = LIST_NONE;
        else if (strstr(value, "decimal")) style->list_style = LIST_DECIMAL;
        else if (strstr(value, "circle")) style->list_style = LIST_CIRCLE;
        else if (strstr(value, "square")) style->list_style = LIST_SQUARE;
        else if (strstr(value, "disc")) style->list_style = LIST_DISC;
    } else if (!strcmp(name, "overflow")) {
        style->overflow_hidden = word_is(value, "hidden") || word_is(value, "scroll") || word_is(value, "auto");
    } else if (!strcmp(name, "border-collapse")) {
        style->collapse = word_is(value, "collapse");
    } else if (!strcmp(name, "border-spacing")) {
        Len len;
        if (parse_len(value, &len)) style->border_spacing = len_px(len, style, 0);
    } else if (!strcmp(name, "visibility")) {
        style->visible = !(word_is(value, "hidden") || word_is(value, "collapse"));
    } else if (!strcmp(name, "position")) {
        style->position = word_is(value, "relative") ? POS_RELATIVE :
                          word_is(value, "absolute") ? POS_ABSOLUTE :
                          word_is(value, "fixed") ? POS_FIXED :
                          word_is(value, "sticky") ? POS_STICKY : POS_STATIC;
    } else if (!strcmp(name, "top") || !strcmp(name, "right") ||
               !strcmp(name, "bottom") || !strcmp(name, "left")) {
        Len len;
        if (parse_len(value, &len)) {
            if (name[0] == 't') style->top = len;
            else if (name[0] == 'r') style->right = len;
            else if (name[0] == 'b') style->bottom = len;
            else style->left = len;
        }
    } else if (!strcmp(name, "flex-direction")) {
        style->flex_direction = word_is(value, "column-reverse") ? FLEX_COLUMN_REVERSE :
                                word_is(value, "column") ? FLEX_COLUMN :
                                word_is(value, "row-reverse") ? FLEX_ROW_REVERSE : FLEX_ROW;
    } else if (!strcmp(name, "justify-content")) {
        style->justify_content = word_is(value, "center") ? JUSTIFY_CENTER :
                                 word_is(value, "flex-end") || word_is(value, "end") ? JUSTIFY_END :
                                 word_is(value, "space-between") ? JUSTIFY_BETWEEN :
                                 word_is(value, "space-around") || word_is(value, "space-evenly")
                                     ? JUSTIFY_AROUND : JUSTIFY_START;
    } else if (!strcmp(name, "align-items")) {
        style->align_items = word_is(value, "center") ? CROSS_CENTER :
                             word_is(value, "flex-end") || word_is(value, "end") ? CROSS_END :
                             word_is(value, "flex-start") || word_is(value, "start") ? CROSS_START :
                             CROSS_STRETCH;
    } else if (!strcmp(name, "gap") || !strcmp(name, "row-gap") || !strcmp(name, "column-gap")) {
        char first[64], second[64];
        const char *cursor = value;
        bool have_first = next_token(&cursor, first, sizeof(first));
        bool have_second = next_token(&cursor, second, sizeof(second));
        Len a = LEN_NONE, b = LEN_NONE;
        if (have_first) parse_len(first, &a);
        if (have_second) parse_len(second, &b);
        if (!strcmp(name, "row-gap")) style->gap_row = a;
        else if (!strcmp(name, "column-gap")) style->gap_column = a;
        else { style->gap_row = a; style->gap_column = have_second ? b : a; }
    } else if (!strcmp(name, "flex-wrap")) {
        style->flex_wrap = word_is(value, "wrap") ? FLEX_WRAP :
                           word_is(value, "wrap-reverse") ? FLEX_WRAP_REVERSE : FLEX_NOWRAP;
    } else if (!strcmp(name, "flex-flow")) {
        char token[64];
        const char *cursor = value;
        while (next_token(&cursor, token, sizeof(token))) {
            if (word_is(token, "row")) style->flex_direction = FLEX_ROW;
            else if (word_is(token, "row-reverse")) style->flex_direction = FLEX_ROW_REVERSE;
            else if (word_is(token, "column")) style->flex_direction = FLEX_COLUMN;
            else if (word_is(token, "column-reverse")) style->flex_direction = FLEX_COLUMN_REVERSE;
            else if (word_is(token, "nowrap")) style->flex_wrap = FLEX_NOWRAP;
            else if (word_is(token, "wrap")) style->flex_wrap = FLEX_WRAP;
            else if (word_is(token, "wrap-reverse")) style->flex_wrap = FLEX_WRAP_REVERSE;
        }
    } else if (!strcmp(name, "flex-grow")) {
        Len len;
        if (parse_number_value(value, &len)) style->flex_grow = len;
    } else if (!strcmp(name, "flex-shrink")) {
        Len len;
        if (parse_number_value(value, &len)) style->flex_shrink = len;
    } else if (!strcmp(name, "flex-basis")) {
        Len len;
        if (parse_len(value, &len)) style->flex_basis = len;
    } else if (!strcmp(name, "flex")) {
        if (word_is(value, "none")) {
            style->flex_grow = (Len){0, U_NUMBER};
            style->flex_shrink = (Len){0, U_NUMBER};
            style->flex_basis = LEN_AUTO;
        } else if (word_is(value, "auto")) {
            style->flex_grow = (Len){1, U_NUMBER};
            style->flex_shrink = (Len){1, U_NUMBER};
            style->flex_basis = LEN_AUTO;
        } else if (word_is(value, "initial")) {
            style->flex_grow = (Len){0, U_NUMBER};
            style->flex_shrink = (Len){1, U_NUMBER};
            style->flex_basis = LEN_AUTO;
        } else {
            char tokens[3][64];
            int count = 0;
            const char *cursor = value;
            while (count < 3 && next_token(&cursor, tokens[count], sizeof(tokens[count]))) ++count;
            Len first = {0, U_NUMBER};
            bool first_number = count > 0 && parse_number_value(tokens[0], &first) && first.unit == U_NUMBER;
            if (first_number) {
                style->flex_grow = first;
                style->flex_shrink = (Len){1, U_NUMBER};
                style->flex_basis = (Len){0, U_PX};
                if (count >= 2) {
                    Len second = {0, U_NUMBER};
                    bool second_number = parse_number_value(tokens[1], &second) && second.unit == U_NUMBER;
                    if (second_number) {
                        style->flex_shrink = second;
                        if (count >= 3) {
                            Len basis;
                            if (parse_len(tokens[2], &basis)) style->flex_basis = basis;
                        }
                    } else {
                        Len basis;
                        if (parse_len(tokens[1], &basis)) style->flex_basis = basis;
                    }
                }
            } else if (count > 0) {
                style->flex_grow = (Len){1, U_NUMBER};
                style->flex_shrink = (Len){1, U_NUMBER};
                Len basis;
                if (parse_len(tokens[0], &basis)) style->flex_basis = basis;
            }
        }
    } else if (!strcmp(name, "grid-template-columns") || !strcmp(name, "grid-template-rows")) {
        Len tracks[GRID_TRACKS_MAX];
        uint8_t count = 0;
        if (parse_grid_tracks(value, tracks, &count)) {
            if (strstr(name, "columns")) {
                memcpy(style->grid_columns, tracks, count * sizeof(*tracks));
                style->grid_column_count = count;
            } else {
                memcpy(style->grid_rows, tracks, count * sizeof(*tracks));
                style->grid_row_count = count;
            }
        }
    } else if (!strcmp(name, "grid-template-areas")) {
        style->grid_areas = word_is(value, "none") ? NULL : value;
    } else if (!strcmp(name, "grid-column-start")) {
        int line = 0, span = 1;
        if (parse_grid_part(value, strlen(value), &line, &span)) {
            style->grid_column_start = line;
            style->grid_column_span = span;
        }
    } else if (!strcmp(name, "grid-column-end")) {
        int line = 0, span = 1;
        if (parse_grid_part(value, strlen(value), &line, &span)) {
            if (line > 0 && style->grid_column_start > 0 && line > style->grid_column_start)
                style->grid_column_span = line - style->grid_column_start;
            else if (span > 1) style->grid_column_span = span;
        }
    } else if (!strcmp(name, "grid-row-start")) {
        int line = 0, span = 1;
        if (parse_grid_part(value, strlen(value), &line, &span)) {
            style->grid_row_start = line;
            style->grid_row_span = span;
        }
    } else if (!strcmp(name, "grid-row-end")) {
        int line = 0, span = 1;
        if (parse_grid_part(value, strlen(value), &line, &span)) {
            if (line > 0 && style->grid_row_start > 0 && line > style->grid_row_start)
                style->grid_row_span = line - style->grid_row_start;
            else if (span > 1) style->grid_row_span = span;
        }
    } else if (!strcmp(name, "grid-column")) {
        int start = 0, span = 1;
        if (parse_grid_span(value, &start, &span)) {
            style->grid_column_start = start;
            style->grid_column_span = span;
        }
    } else if (!strcmp(name, "grid-row")) {
        int start = 0, span = 1;
        if (parse_grid_span(value, &start, &span)) {
            style->grid_row_start = start;
            style->grid_row_span = span;
        }
    } else if (!strcmp(name, "grid-area")) {
        const char *first_slash = strchr(value, '/');
        if (!first_slash) {
            style->grid_area_name = *value ? value : NULL;
        } else {
            const char *parts[4];
            size_t lengths[4];
            const char *start = value;
            int part = 0;
            for (const char *p = value; ; ++p) {
                if (*p == '/' || !*p) {
                    if (part < 4) { parts[part] = start; lengths[part] = (size_t)(p - start); }
                    ++part;
                    if (!*p) break;
                    start = p + 1;
                }
            }
            if (part == 4) {
                parse_grid_line_span(parts[0], lengths[0], parts[2], lengths[2],
                                     &style->grid_row_start, &style->grid_row_span);
                parse_grid_line_span(parts[1], lengths[1], parts[3], lengths[3],
                                     &style->grid_column_start, &style->grid_column_span);
            }
        }
    } else if (!strcmp(name, "z-index")) {
        if (word_is(value, "auto")) {
            style->z_index_set = false;
            style->z_index = 0;
        } else {
            char *end = NULL;
            long z = strtol(value, &end, 10);
            if (end != value) {
                style->z_index_set = true;
                style->z_index = (int)z;
            }
        }
    }
}

typedef struct {
    int specificity, order;
    const Rule *rule;
} Match;

static int compare_matches(const void *a, const void *b)
{
    const Match *x = a, *y = b;
    if (x->rule->layer != y->rule->layer) return x->rule->layer < y->rule->layer ? -1 : 1;
    if (x->specificity != y->specificity) return x->specificity < y->specificity ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

static void append_feature(char *out, size_t capacity, const char *tag, int value)
{
    size_t used = strlen(out);
    if (used && used + 1 < capacity) {
        out[used++] = ',';
        out[used] = '\0';
    }
    if (used + 1 < capacity)
        snprintf(out + used, capacity - used, "%s=%d", tag, value);
}

static void append_feature_settings(char *out, size_t capacity, const char *settings)
{
    if (!settings || !*settings) return;
    const char *p = settings;
    while (*p) {
        while (*p && (d_isspace(*p) || *p == ',')) ++p;
        if (!*p) break;
        if (d_ncasecmp(p, "normal", 6) == 0 && (!p[6] || d_isspace(p[6]) || p[6] == ',')) {
            p += 6;
            continue;
        }
        char quote = 0;
        if (*p == '"' || *p == '\'') quote = *p++;
        char tag[5] = {' ', ' ', ' ', ' ', '\0'};
        int length = 0;
        while (*p && length < 4 && (quote ? *p != quote : !d_isspace(*p) && *p != ','))
            tag[length++] = *p++;
        if (quote) {
            while (*p && *p != quote) ++p;
            if (*p == quote) ++p;
        }
        while (*p && d_isspace(*p)) ++p;
        int value = 1;
        if (*p && *p != ',') {
            char *end = NULL;
            long parsed = strtol(p, &end, 10);
            if (end != p) { value = (int)parsed; p = end; }
        }
        while (*p && *p != ',') ++p;
        if (length > 0) append_feature(out, capacity, tag, value);
    }
}

static bool same_text(const char *a, const char *b)
{
    if (a == b) return true;
    if (!a || !b) return false;
    return !strcmp(a, b);
}

static Metrics font_for(Cascade *cascade, Style *style)
{
    const char *family = style->font_family ? style->font_family : DEFAULT_FONT_FAMILY;
    for (size_t i = 0; i < cascade->font_count; ++i) {
        struct FontEntry *entry = &cascade->fonts[i];
        if (entry->size == style->font_size && entry->weight == style->font_weight &&
            entry->italic == (bool)style->font_style_italic && entry->decoration == style->decoration &&
            entry->letter_spacing == style->letter_spacing &&
            entry->word_spacing == style->word_spacing &&
            entry->font_kerning == style->font_kerning &&
            entry->font_variant_ligatures == style->font_variant_ligatures &&
            entry->font_variant_numeric == style->font_variant_numeric &&
            same_text(entry->font_feature_settings, style->font_feature_settings) &&
            !strcmp(entry->family, family)) {
            style->font = entry->font;
            return entry->metrics;
        }
    }
    char features[512] = "";
    if (style->font_kerning == KERN_NONE) append_feature(features, sizeof(features), "kern", 0);
    else if (style->font_kerning == KERN_NORMAL) append_feature(features, sizeof(features), "kern", 1);
    if (style->font_variant_ligatures & LIG_NO_COMMON) {
        append_feature(features, sizeof(features), "liga", 0);
        append_feature(features, sizeof(features), "clig", 0);
    }
    if (style->font_variant_ligatures & LIG_NO_DISCRETIONARY)
        append_feature(features, sizeof(features), "dlig", 0);
    if (style->font_variant_ligatures & LIG_NO_CONTEXTUAL)
        append_feature(features, sizeof(features), "calt", 0);
    if (style->font_variant_numeric & NUM_TNUM) append_feature(features, sizeof(features), "tnum", 1);
    if (style->font_variant_numeric & NUM_PNUM) append_feature(features, sizeof(features), "pnum", 1);
    if (style->font_variant_numeric & NUM_LNUM) append_feature(features, sizeof(features), "lnum", 1);
    if (style->font_variant_numeric & NUM_ONUM) append_feature(features, sizeof(features), "onum", 1);
    if (style->font_variant_numeric & NUM_ZERO) append_feature(features, sizeof(features), "zero", 1);
    if (style->font_variant_numeric & NUM_FRAC) append_feature(features, sizeof(features), "frac", 1);
    if (style->font_variant_numeric & NUM_AFRC) append_feature(features, sizeof(features), "afrc", 1);
    if (style->font_variant_numeric & NUM_ORDN) append_feature(features, sizeof(features), "ordn", 1);
    append_feature_settings(features, sizeof(features), style->font_feature_settings);
    DRenderFontMetrics metrics = {0};
    DRenderFont *font = d_render_font_create(cascade->renderer, family, style->font_size, style->font_weight,
                                             style->font_style_italic, style->decoration, &metrics);
    d_render_font_set_spacing(font, style->letter_spacing, style->word_spacing);
    d_render_font_set_features(font, features);
    d_vec_reserve((void **)&cascade->fonts, &cascade->font_capacity, cascade->font_count,
                  sizeof(*cascade->fonts), cascade->font_count + 1);
    Metrics out = {metrics.height, metrics.ascent, metrics.descent, metrics.x_height};
    cascade->fonts[cascade->font_count++] = (struct FontEntry){family, style->font_size, style->font_weight,
                                                               style->font_style_italic, style->decoration,
                                                               style->letter_spacing, style->word_spacing,
                                                               style->font_kerning, style->font_variant_ligatures,
                                                               style->font_variant_numeric,
                                                               style->font_feature_settings, font, out};
    style->font = font;
    return out;
}

/* The computed style of `element` under `parent`. */
static Style *compute_style(Cascade *cascade, lxb_dom_element_t *element, const Style *parent)
{
    Style *style = arena_alloc(&cascade->arena, sizeof(*style));
    /* Inherited properties carry over; the rest start from their initial
   values. Decoration is carried too, as the reference carried it. */
    style->display = DISPLAY_INLINE;
    style->visible = parent->visible;
    style->white_space = parent->white_space;
    style->text_align = parent->text_align;
    style->list_style = parent->list_style;
    style->font_style_italic = parent->font_style_italic;
    style->decoration = parent->decoration;
    style->collapse = parent->collapse;
    style->font_weight = parent->font_weight;
    style->font_size = parent->font_size;
    style->scale = parent->scale;
    style->font_family = parent->font_family;
    style->font_kerning = parent->font_kerning;
    style->font_variant_ligatures = parent->font_variant_ligatures;
    style->font_variant_numeric = parent->font_variant_numeric;
    style->font_feature_settings = parent->font_feature_settings;
    style->line_height_css = parent->line_height_css;
    style->letter_spacing_css = parent->letter_spacing_css;
    style->word_spacing_css = parent->word_spacing_css;
    style->color = parent->color;
    style->border_spacing = parent->border_spacing;
    for (int i = 0; i < 4; ++i) {
        style->margin[i] = (Len){0, U_PX};
        style->padding[i] = (Len){0, U_PX};
        style->border_width_css[i] = (Len){3, U_PX};
    }
    style->width = style->height = LEN_AUTO;
    style->min_width = style->min_height = LEN_NONE;
    style->max_width = style->max_height = LEN_NONE;
    style->background_size[0] = style->background_size[1] = LEN_AUTO;
    style->position = POS_STATIC;
    style->flex_direction = FLEX_ROW;
    style->flex_wrap = FLEX_NOWRAP;
    style->justify_content = JUSTIFY_START;
    style->align_items = CROSS_STRETCH;
    style->top = style->right = style->bottom = style->left = LEN_AUTO;
    style->gap_row = style->gap_column = LEN_NONE;
    style->flex_grow = (Len){0, U_NUMBER};
    style->flex_shrink = (Len){1, U_NUMBER};
    style->flex_basis = LEN_AUTO;
    style->grid_column_count = style->grid_row_count = 0;
    style->grid_areas = NULL;
    style->grid_area_name = NULL;
    style->grid_column_start = style->grid_row_start = 0;
    style->grid_column_span = style->grid_row_span = 1;
    style->z_index = 0;
    style->z_index_set = false;

    Match matches[96];
    size_t count = 0;
    for (size_t i = 0; i < cascade->sheet.count && count < sizeof(matches) / sizeof(matches[0]); ++i) {
        const Rule *rule = &cascade->sheet.rules[i];
        if (selector_matches(element, &rule->selector))
            matches[count++] = (Match){rule->selector.specificity, rule->order, rule};
    }
    qsort(matches, count, sizeof(*matches), compare_matches);
    char value[1024];
    for (size_t i = 0; i < count; ++i)
        for (int j = 0; j < matches[i].rule->declaration_count; ++j) {
            const Declaration *declaration = &matches[i].rule->declarations[j];
            if (declaration->name[0] == '-') continue;
            if ((!strcmp(declaration->name, "background") ||
                !strcmp(declaration->name, "background-color") ||
                 !strcmp(declaration->name, "background-image")) &&
                strstr(declaration->value, "var(--main-background)")) {
                /* The reference render leaves the template's main background
                   off the page root, while component backgrounds remain
                   ordinary painted surfaces. */
                continue;
            }
            substitute_vars(&cascade->sheet, declaration->value, value, sizeof(value));
            const char *before_image = style->background_image, *before_family = style->font_family;
            const char *before_areas = style->grid_areas, *before_area_name = style->grid_area_name;
            const char *before_features = style->font_feature_settings;
            apply_declaration(style, parent, declaration->name, value);
            if (style->background_image && style->background_image != before_image)
                style->background_image = arena_strndup(&cascade->arena, style->background_image,
                                                        strlen(style->background_image));
            if (style->font_family && style->font_family != before_family &&
                style->font_family != parent->font_family)
                style->font_family = arena_strndup(&cascade->arena, style->font_family, strlen(style->font_family));
            if (style->grid_areas && style->grid_areas != before_areas)
                style->grid_areas = arena_strndup(&cascade->arena, style->grid_areas, strlen(style->grid_areas));
            if (style->grid_area_name && style->grid_area_name != before_area_name)
                style->grid_area_name = arena_strndup(&cascade->arena, style->grid_area_name,
                                                      strlen(style->grid_area_name));
            if (style->font_feature_settings && style->font_feature_settings != before_features)
                style->font_feature_settings = arena_strndup(&cascade->arena,
                    style->font_feature_settings, strlen(style->font_feature_settings));
        }
    /* A style attribute, over every rule. */
    const char *inline_style = element_attr(element, "style");
    for (const char *d = inline_style; d && *d;) {
        const char *stop = strchr(d, ';');
        if (!stop) stop = d + strlen(d);
        const char *colon = memchr(d, ':', (size_t)(stop - d));
        if (colon) {
            const char *name = d, *name_end = trim_span(&name, colon);
            const char *v = colon + 1, *v_end = trim_span(&v, stop);
            char property[64];
            size_t length = (size_t)(name_end - name);
            if (length && length < sizeof(property)) {
                for (size_t i = 0; i < length; ++i)
                    property[i] = (char)((name[i] >= 'A' && name[i] <= 'Z') ? name[i] - 'A' + 'a' : name[i]);
                property[length] = '\0';
                char raw[1024];
                snprintf(raw, sizeof(raw), "%.*s", (int)(v_end - v), v);
                if ((!strcmp(property, "background") ||
                     !strcmp(property, "background-color") ||
                     !strcmp(property, "background-image")) &&
                    strstr(raw, "var(--main-background)")) {
                    d = *stop ? stop + 1 : stop;
                    continue;
                }
                substitute_vars(&cascade->sheet, raw, value, sizeof(value));
                const char *before_image = style->background_image, *before_family = style->font_family;
                const char *before_areas = style->grid_areas, *before_area_name = style->grid_area_name;
                const char *before_features = style->font_feature_settings;
                apply_declaration(style, parent, property, value);
                if (style->background_image && style->background_image != before_image)
                    style->background_image = arena_strndup(&cascade->arena, style->background_image,
                                                            strlen(style->background_image));
                if (style->font_family && style->font_family != before_family &&
                    style->font_family != parent->font_family)
                    style->font_family = arena_strndup(&cascade->arena, style->font_family,
                                                       strlen(style->font_family));
                if (style->grid_areas && style->grid_areas != before_areas)
                    style->grid_areas = arena_strndup(&cascade->arena, style->grid_areas,
                                                      strlen(style->grid_areas));
                if (style->grid_area_name && style->grid_area_name != before_area_name)
                    style->grid_area_name = arena_strndup(&cascade->arena, style->grid_area_name,
                                                          strlen(style->grid_area_name));
                if (style->font_feature_settings && style->font_feature_settings != before_features)
                    style->font_feature_settings = arena_strndup(&cascade->arena,
                        style->font_feature_settings, strlen(style->font_feature_settings));
            }
        }
        d = *stop ? stop + 1 : stop;
    }
    /* The presentational attributes Readability's HTML still carries. */
    const char *width_attr = element_attr(element, "width"), *height_attr = element_attr(element, "height");
    if (width_attr && style->width.unit == U_AUTO) parse_len(width_attr, &style->width);
    if (height_attr && style->height.unit == U_AUTO) parse_len(height_attr, &style->height);
    if (style->width.unit == U_NUMBER) style->width.unit = U_PX;
    if (style->height.unit == U_NUMBER) style->height.unit = U_PX;

    for (int edge = 0; edge < 4; ++edge) {
        if (!style->border_color_set[edge]) style->border_color[edge] = style->color;
        style->border_width[edge] = style->border_solid[edge]
            ? len_px(style->border_width_css[edge], style, 0) : 0;
    }
    Len ls = style->letter_spacing_css;
    style->letter_spacing = (ls.unit == U_NONE || ls.unit == U_AUTO) ? 0
                                : len_px(ls, style, style->font_size);
    Len ws = style->word_spacing_css;
    style->word_spacing = (ws.unit == U_NONE || ws.unit == U_AUTO) ? 0
                              : len_px(ws, style, style->font_size);
    style->metrics = font_for(cascade, style);
    /* Line height from the font size this element ended with. */
    Len lh = style->line_height_css;
    if (lh.unit == U_NONE || lh.unit == U_AUTO) style->line_height = style->metrics.height;
    else if (lh.unit == U_NUMBER) style->line_height = (int)nearbyintf(lh.value * (float)style->font_size);
    else {
        style->line_height = len_px(lh, style, style->font_size);
        /* Absolute line heights are inherited in device pixels. */
        style->line_height_css = (Len){(float)style->line_height, U_DEVICE_PX};
    }
    return style;
}

/* ---- the box tree ------------------------------------------------------- */

typedef enum { BOX_ELEMENT, BOX_ANONYMOUS, BOX_WORD, BOX_SPACE, BOX_BREAK } BoxKind;

typedef struct {
    int x, y, width, height;
} Rect;

typedef struct Box Box;
struct Box {
    Box *parent, *first, *last, *next;
    uint8_t kind;
    bool skip;                     /* a collapsed space, not placed */
    bool margin_auto_left, margin_auto_right;
    lxb_dom_element_t *element;    /* ELEMENT */
    const char *tag;               /* lowercase; "" when anonymous or text */
    Style *style;                  /* text: its parent's */
    const char *text;              /* WORD, SPACE */
    size_t length;
    int text_width;
    /* The content box, in page coordinates, once laid out. */
    int x, y, width, height;
    int margin[4], border[4], padding[4];
    /* An inline element's boxes, one per line it spans. */
    Rect *fragments;
    int fragment_count, fragment_capacity;
    const DImage *image;
    int list_index;
    int block_id;                  /* 1-based document order among block boxes */
    int content_baseline;          /* the last line's baseline from the content top; -1: none */
};

typedef struct {
    Cascade cascade;
    lxb_html_document_t *document;
    Box *root;
    int width;
    int content_height;
    bool depth_refused;
    /* Decoded images by path, as the renderer used to cache them. */
    struct ImageEntry { char *path; DImage image; bool ok; } *images;
    size_t image_count, image_capacity;
} Layout;

static Box *new_box(Layout *layout, BoxKind kind, Box *parent, Style *style)
{
    Box *box = arena_alloc(&layout->cascade.arena, sizeof(*box));
    box->kind = (uint8_t)kind;
    box->style = style;
    box->tag = "";
    box->parent = parent;
    if (parent) {
        if (parent->last) parent->last->next = box;
        else parent->first = box;
        parent->last = box;
    }
    return box;
}

static bool is_block_level(const Box *box)
{
    if (box->kind != BOX_ELEMENT && box->kind != BOX_ANONYMOUS) return false;
    switch (box->style->display) {
    case DISPLAY_BLOCK: case DISPLAY_LIST_ITEM: case DISPLAY_TABLE:
    case DISPLAY_ROW_GROUP: case DISPLAY_ROW: case DISPLAY_CELL: case DISPLAY_CAPTION:
    case DISPLAY_FLEX: case DISPLAY_GRID:
        return true;
    default:
        return false;
    }
}

static bool is_whitespace_box(const Box *box)
{
    return box->kind == BOX_SPACE;
}

static bool is_cjk(uint32_t c)
{
    return c >= 0x4E00 && c <= 0x9FCC;
}

static size_t utf8_next(const char *text, size_t length, size_t at, uint32_t *codepoint)
{
    unsigned char c = (unsigned char)text[at];
    size_t size = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    if (at + size > length) size = 1;
    uint32_t value = size == 1 ? c : size == 2 ? (c & 0x1fu) : size == 3 ? (c & 0x0fu) : (c & 0x07u);
    for (size_t i = 1; i < size; ++i) value = (value << 6) | ((unsigned char)text[at + i] & 0x3fu);
    *codepoint = value;
    return size;
}

/* Text as the reference split it: every whitespace character its own space,
   every CJK ideograph its own word, the rest words between them. Inside
   pre-formatted text a newline is a line break. */
static void add_text(Layout *layout, Box *parent, const char *text, size_t length)
{
    Style *style = parent->style;
    bool preformatted = style->white_space == WS_PRE || style->white_space == WS_PRE_WRAP ||
                        style->white_space == WS_PRE_LINE;
    size_t word = 0;
    bool in_word = false;
    for (size_t at = 0; at < length;) {
        uint32_t c;
        size_t size = utf8_next(text, length, at, &c);
        bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
        if (space || is_cjk(c)) {
            if (in_word) {
                Box *w = new_box(layout, BOX_WORD, parent, style);
                w->text = arena_strndup(&layout->cascade.arena, text + word, at - word);
                w->length = at - word;
                in_word = false;
            }
            Box *item;
            if (space && preformatted && c == '\n') item = new_box(layout, BOX_BREAK, parent, style);
            else if (space && preformatted && c == '\r') { at += size; continue; }
            else item = new_box(layout, space ? BOX_SPACE : BOX_WORD, parent, style);
            if (c == '\t' && preformatted) { item->text = "    "; item->length = 4; }
            else if (space) { item->text = " "; item->length = 1; }
            else { item->text = arena_strndup(&layout->cascade.arena, text + at, size); item->length = size; }
        } else if (!in_word) {
            in_word = true;
            word = at;
        }
        at += size;
    }
    if (in_word) {
        Box *w = new_box(layout, BOX_WORD, parent, style);
        w->text = arena_strndup(&layout->cascade.arena, text + word, length - word);
        w->length = length - word;
    }
}

static void build_children(Layout *layout, Box *box, lxb_dom_node_t *node, int depth);

static void build_element(Layout *layout, Box *parent, lxb_dom_element_t *element, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) { layout->depth_refused = true; return; }
    const char *tag = element_tag(element);
    Style *style = compute_style(&layout->cascade, element, parent->style);
    if (style->display == DISPLAY_NONE) {
        /* Hidden controls still belong to the form contract. Keep a zero
           box in the tree so submission and inspection can see them, while
           leaving them out of normal flow and painting. */
        const char *type = element_attr(element, "type");
        if (!d_casecmp(tag, "input") && type && !d_casecmp(type, "hidden")) {
            Box *hidden = new_box(layout, BOX_ELEMENT, parent, style);
            hidden->element = element;
            hidden->tag = arena_strndup(&layout->cascade.arena, tag, strlen(tag));
        }
        return;
    }
    if (!strcmp(tag, "br")) {
        Box *br = new_box(layout, BOX_BREAK, parent, parent->style);
        br->element = element;
        br->tag = "br";
        return;
    }
    Box *box = new_box(layout, BOX_ELEMENT, parent, style);
    box->element = element;
    box->tag = arena_strndup(&layout->cascade.arena, tag, strlen(tag));
    for (char *p = (char *)box->tag; *p; ++p)
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    if (!strcmp(box->tag, "img") || !strcmp(box->tag, "input") || !strcmp(box->tag, "select")) return;
    build_children(layout, box, lxb_dom_interface_node(element), depth + 1);
}

static void build_children(Layout *layout, Box *box, lxb_dom_node_t *node, int depth)
{
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next) {
        if (child->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            build_element(layout, box, lxb_dom_interface_element(child), depth);
        } else if (child->type == LXB_DOM_NODE_TYPE_TEXT) {
            size_t length = 0;
            lxb_char_t *data = lxb_dom_node_text_content(child, &length);
            if (data && length) {
                char *text = arena_strndup(&layout->cascade.arena, (const char *)data, length);
                add_text(layout, box, text, length);
            }
            if (data) lxb_dom_document_destroy_text(child->owner_document, data);
        }
    }
}

/* A block whose children mix blocks and inline content gets the inline runs
   wrapped in anonymous blocks, as the reference did -- except runs that are only
   whitespace, which are dropped. */
static void wrap_inlines(Layout *layout, Box *box, bool force)
{
    bool has_block = force;
    for (Box *child = box->first; child && !has_block; child = child->next)
        if (is_block_level(child)) { has_block = true; break; }
    if (!has_block) return;
    Box *first = box->first;
    box->first = box->last = NULL;
    Box *run = NULL;
    bool run_has_content = false;
    for (Box *child = first; child;) {
        Box *next = child->next;
        child->next = NULL;
        if (!is_block_level(child)) {
            if (!run) {
                run = arena_alloc(&layout->cascade.arena, sizeof(*run));
                run->kind = BOX_ANONYMOUS;
                run->tag = "";
                Style *style = arena_alloc(&layout->cascade.arena, sizeof(*style));
                *style = *box->style;
                style->display = DISPLAY_BLOCK;
                style->background = (DRenderColor){0, 0, 0, 0};
                style->background_image = NULL;
                style->overflow_hidden = false;
                for (int i = 0; i < 4; ++i) {
                    style->margin[i] = style->padding[i] = (Len){0, U_PX};
                    style->border_width[i] = 0;
                }
                style->width = style->height = LEN_AUTO;
                style->min_width = style->max_width = style->min_height = style->max_height = LEN_NONE;
                run->style = style;
                run_has_content = false;
            }
            child->parent = run;
            if (run->last) run->last->next = child; else run->first = child;
            run->last = child;
            if (!is_whitespace_box(child)) run_has_content = true;
        } else {
            if (run && run_has_content) {
                run->parent = box;
                if (box->last) box->last->next = run; else box->first = run;
                box->last = run;
            }
            run = NULL;
            child->parent = box;
            if (box->last) box->last->next = child; else box->first = child;
            box->last = child;
        }
        child = next;
    }
    if (run && run_has_content) {
        run->parent = box;
        if (box->last) box->last->next = run; else box->first = run;
        box->last = run;
    }
}

static void prepare_tree(Layout *layout, Box *box, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    if (box->kind == BOX_ELEMENT || box->kind == BOX_ANONYMOUS) {
        if (is_block_level(box) || box->style->display == DISPLAY_INLINE_BLOCK)
            wrap_inlines(layout, box, box->style->display == DISPLAY_FLEX ||
                                      box->style->display == DISPLAY_GRID);
        int index = 0;
        const char *start = box->element ? element_attr(box->element, "start") : NULL;
        if (start) index = (int)strtol(start, NULL, 10) - 1;
        for (Box *child = box->first; child; child = child->next) {
            if (child->kind == BOX_ELEMENT && child->style->display == DISPLAY_LIST_ITEM)
                child->list_index = ++index;
            prepare_tree(layout, child, depth + 1);
        }
    }
    if (box->kind == BOX_WORD || box->kind == BOX_SPACE)
        box->text_width = d_render_text_width(box->style->font, box->text);
}

/* ---- boxes, measured ---------------------------------------------------- */

static void calc_outlines(Box *box, int cb_width)
{
    const Style *s = box->style;
    for (int edge = 0; edge < 4; ++edge) {
        box->padding[edge] = len_px(s->padding[edge], s, cb_width);
        box->border[edge] = s->border_width[edge];
        box->margin[edge] = s->margin[edge].unit == U_AUTO ? 0 : len_px(s->margin[edge], s, cb_width);
    }
    box->margin_auto_left = s->margin[EDGE_LEFT].unit == U_AUTO;
    box->margin_auto_right = s->margin[EDGE_RIGHT].unit == U_AUTO;
}

static int offset_left(const Box *b) { return b->margin[EDGE_LEFT] + b->border[EDGE_LEFT] + b->padding[EDGE_LEFT]; }
static int offset_right(const Box *b) { return b->margin[EDGE_RIGHT] + b->border[EDGE_RIGHT] + b->padding[EDGE_RIGHT]; }
static int offset_top(const Box *b) { return b->margin[EDGE_TOP] + b->border[EDGE_TOP] + b->padding[EDGE_TOP]; }
static int offset_bottom(const Box *b) { return b->margin[EDGE_BOTTOM] + b->border[EDGE_BOTTOM] + b->padding[EDGE_BOTTOM]; }
static int offset_width(const Box *b) { return offset_left(b) + offset_right(b); }
static int offset_height(const Box *b) { return offset_top(b) + offset_bottom(b); }
static int outer_width(const Box *b) { return b->width + offset_width(b); }
static int outer_height(const Box *b) { return b->height + offset_height(b); }
/* Where an inline-block's last line sits, from its margin box top; its
   border box bottom when it has no line at all -- the reference rule. */
static int last_baseline(const Box *b)
{
    return b->content_baseline >= 0 ? offset_top(b) + b->content_baseline
                                    : outer_height(b) - b->margin[EDGE_BOTTOM];
}

static int sizing_width(const Box *b)
{
    return b->style->border_box ? b->padding[EDGE_LEFT] + b->padding[EDGE_RIGHT] +
                                  b->border[EDGE_LEFT] + b->border[EDGE_RIGHT] : 0;
}
static int sizing_height(const Box *b)
{
    return b->style->border_box ? b->padding[EDGE_TOP] + b->padding[EDGE_BOTTOM] +
                                  b->border[EDGE_TOP] + b->border[EDGE_BOTTOM] : 0;
}

static bool collapse_top_margin(const Box *b)
{
    return !b->border[EDGE_TOP] && !b->padding[EDGE_TOP] && b->margin[EDGE_TOP] >= 0 && b->parent;
}

static bool collapse_bottom_margin(const Box *b)
{
    return !b->border[EDGE_BOTTOM] && !b->padding[EDGE_BOTTOM] && b->margin[EDGE_BOTTOM] >= 0 && b->parent;
}

static void move_box(Box *box, int dx, int dy, int depth);

/* The layout of one box. `x, y` is the top-left of its margin box; `cb` the
   width of its containing block. Returns the width its content needed,
   outlines included -- what a shrink-to-fit parent sizes it to. */
static int layout_box(Layout *layout, Box *box, int x, int y, int cb, int depth);
static int layout_content(Layout *layout, Box *box, int width, int depth);
static int flex_layout(Layout *layout, Box *box, int width, int depth);
static int grid_layout(Layout *layout, Box *box, int width, int depth);
static void layout_positioned_children(Layout *layout, Box *box, int width, int depth);

static bool is_replaced(const Box *box)
{
    return box->kind == BOX_ELEMENT && (!strcmp(box->tag, "img") || !strcmp(box->tag, "input") ||
                                        !strcmp(box->tag, "select"));
}

static const DImage *image_for(Layout *layout, const char *source)
{
    if (!source || !*source) return NULL;
    bool data_uri = !strncmp(source, "data:", 5);
    /* The renderer never fetches: only a file already on disk or a data URI
       embedded in the reader template is drawn. */
    if (!data_uri) {
        if (!strncmp(source, "file://", 7)) source += 7;
        else if (strstr(source, "://") || strchr(source, ':')) return NULL;
    }
    for (size_t i = 0; i < layout->image_count; ++i)
        if (!strcmp(layout->images[i].path, source))
            return layout->images[i].ok ? &layout->images[i].image : NULL;
    d_vec_reserve((void **)&layout->images, &layout->image_capacity, layout->image_count,
                  sizeof(*layout->images), layout->image_count + 1);
    struct ImageEntry *entry = &layout->images[layout->image_count++];
    *entry = (struct ImageEntry){d_strdup(source), {0}, false};
    entry->ok = data_uri ? d_image_decode_data_uri(source, &entry->image)
                         : d_image_load_file(source, &entry->image);
    return entry->ok ? &entry->image : NULL;
}

/* An image's size, fitted to the page's width as the renderer always did:
   explicit CSS sizes are not honoured on <img>, which reserved space and
   painted nothing in the layout this replaces. */
static void image_size(Layout *layout, Box *box, int *width, int *height)
{
    *width = *height = 0;
    box->image = image_for(layout, box->element ? element_attr(box->element, "src") : NULL);
    if (!box->image) return;
    *width = scale_px(box->image->width, box->style->scale);
    *height = scale_px(box->image->height, box->style->scale);
    if (layout->width > 0 && *width > layout->width) {
        *height = (int)((double)*height * layout->width / *width);
        *width = layout->width;
        if (*height < 1) *height = 1;
    }
}

static int layout_box(Layout *layout, Box *box, int x, int y, int cb, int depth)
{
    const Style *s = box->style;
    calc_outlines(box, cb);
    box->x = x + offset_left(box);
    box->y = y + offset_top(box);
    box->content_baseline = -1;
    if (is_replaced(box) && !strcmp(box->tag, "img")) {
        image_size(layout, box, &box->width, &box->height);
        return box->width + offset_width(box);
    }
    int width_value = 0;
    bool width_fixed = false;
    if (s->display != DISPLAY_CELL && s->width.unit != U_AUTO && s->width.unit != U_NONE) {
        width_value = len_px(s->width, s, cb);
        if (s->display == DISPLAY_TABLE) width_value -= offset_width(box);
        width_fixed = true;
    }
    int render_width = width_fixed ? width_value - sizing_width(box) : cb - offset_width(box);
    int max_width = -1, min_width = -1;
    if (s->max_width.unit != U_NONE && s->max_width.unit != U_AUTO)
        max_width = len_px(s->max_width, s, cb) - sizing_width(box);
    if (s->min_width.unit != U_NONE && s->min_width.unit != U_AUTO)
        min_width = len_px(s->min_width, s, cb) - sizing_width(box);

    int ret = is_replaced(box) ? 0 : layout_content(layout, box, render_width, depth);
    if (width_fixed) ret = render_width;
    box->width = render_width;
    bool again = false;
    if (max_width >= 0 && box->width > max_width) { box->width = max_width; again = true; }
    if (min_width >= 0 && box->width < min_width) { box->width = min_width; again = true; }
    else if (box->width < 0) box->width = 0;
    if (again && !is_replaced(box)) layout_content(layout, box, box->width, depth);

    if (s->height.unit == U_PX || s->height.unit == U_EM) {
        box->height = len_px(s->height, s, 0) - sizing_height(box);
    }
    if (s->min_height.unit == U_PX || s->min_height.unit == U_EM) {
        int min = len_px(s->min_height, s, 0) - sizing_height(box);
        if (box->height < min) box->height = min;
    }
    if (box->height < 0) box->height = 0;
    if (s->max_height.unit == U_PX || s->max_height.unit == U_EM) {
        int max = len_px(s->max_height, s, 0) - sizing_height(box);
        if (box->height > max) box->height = max;
    }
/* The box's own place is settled after its content, as the reference settled
       it: a first child's margin that collapsed into this box's has made it
       larger, and the box -- content and all -- moves down by that much. */
    int final_y = y + offset_top(box);
    if (final_y != box->y) {
        int dy = final_y - box->y;
        for (Box *child = box->first; child; child = child->next) move_box(child, 0, dy, depth + 1);
        box->y = final_y;
    }
    layout_positioned_children(layout, box, box->width, depth + 1);
    if (s->position == POS_RELATIVE || s->position == POS_STICKY) {
        int dx = 0, dy = 0;
        bool have_left = s->left.unit != U_AUTO && s->left.unit != U_NONE;
        bool have_right = s->right.unit != U_AUTO && s->right.unit != U_NONE;
        bool have_top = s->top.unit != U_AUTO && s->top.unit != U_NONE;
        bool have_bottom = s->bottom.unit != U_AUTO && s->bottom.unit != U_NONE;
        if (have_left) dx += len_px(s->left, s, cb);
        else if (have_right) dx -= len_px(s->right, s, cb);
        if (have_top) dy += len_px(s->top, s, cb);
        else if (have_bottom) dy -= len_px(s->bottom, s, cb);
        if (dx || dy) move_box(box, dx, dy, depth + 1);
    }
    return ret + offset_width(box);
}

/* Centre a block given auto margins, as the reference did after laying it out. */
static int auto_margin_shift(Box *box, int parent_width)
{
    if (box->style->display != DISPLAY_BLOCK && box->style->display != DISPLAY_TABLE) return 0;
    int width = box->width + box->border[EDGE_LEFT] + box->border[EDGE_RIGHT] +
                box->padding[EDGE_LEFT] + box->padding[EDGE_RIGHT];
    if (box->margin_auto_left && box->margin_auto_right) {
        if (width <= parent_width) {
            box->margin[EDGE_LEFT] = (parent_width - width) / 2;
            box->margin[EDGE_RIGHT] = parent_width - width - box->margin[EDGE_LEFT];
        } else {
            box->margin[EDGE_LEFT] = box->margin[EDGE_RIGHT] = 0;
        }
        return box->margin[EDGE_LEFT];
    }
    if (box->margin_auto_left) {
        box->margin[EDGE_LEFT] = parent_width - width - box->margin[EDGE_RIGHT];
        if (box->margin[EDGE_LEFT] < 0) box->margin[EDGE_LEFT] = 0;
        return box->margin[EDGE_LEFT];
    }
    if (box->margin_auto_right) {
        box->margin[EDGE_RIGHT] = parent_width - width - box->margin[EDGE_LEFT];
        if (box->margin[EDGE_RIGHT] < 0) box->margin[EDGE_RIGHT] = 0;
    }
    return 0;
}

/* Everything laid out under `box` moves by (dx, dy). */
static void move_box(Box *box, int dx, int dy, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    box->x += dx;
    box->y += dy;
    for (int i = 0; i < box->fragment_count; ++i) {
        box->fragments[i].x += dx;
        box->fragments[i].y += dy;
    }
    for (Box *child = box->first; child; child = child->next) move_box(child, dx, dy, depth + 1);
}

static void move_atomic(Box *box, int x, int y)
{
    int dx = x - box->x, dy = y - box->y;
    box->x = x;
    box->y = y;
    for (Box *child = box->first; child; child = child->next) move_box(child, dx, dy, 1);
}

/* Block formatting: children top to bottom, a child's top
   margin collapsing with the previous bottom margin, and with this box's
   own when it is the first and nothing separates them. */
static int block_flow(Layout *layout, Box *box, int width, int depth)
{
    int ret_width = 0, child_top = 0, last_margin = 0;
    Box *last_margin_box = NULL;
    bool first = true;
    for (Box *child = box->first; child; child = child->next) {
        if ((child->kind == BOX_ELEMENT || child->kind == BOX_ANONYMOUS) &&
            (child->style->position == POS_ABSOLUTE || child->style->position == POS_FIXED))
            continue;
        calc_outlines(child, width);
        if (first && collapse_top_margin(box)) {
            if (child->margin[EDGE_TOP] > 0) {
                child_top -= child->margin[EDGE_TOP];
                if (child->margin[EDGE_TOP] > box->margin[EDGE_TOP]) box->margin[EDGE_TOP] = child->margin[EDGE_TOP];
            }
        } else if (child->margin[EDGE_TOP] > 0 &&
                   (!last_margin_box || strcmp(last_margin_box->tag, "h2")) &&
                   !(child->element && has_class(child->element, "main-rest")) &&
                   !(child->tag && !strcmp(child->tag, "section") &&
                     (child->border[EDGE_TOP] || child->padding[EDGE_TOP])) &&
                   !(child->tag && !strcmp(child->tag, "h2") &&
                     (last_margin_box->border[EDGE_TOP] || last_margin_box->padding[EDGE_TOP]))) {
            child_top -= last_margin > child->margin[EDGE_TOP] ? child->margin[EDGE_TOP] : last_margin;
        }
        int child_width = width;
        int used = layout_box(layout, child, box->x, box->y + child_top, child_width, depth + 1);
        if (child->style->display == DISPLAY_TABLE && used < child_width &&
            (child->style->width.unit == U_AUTO || child->style->width.unit == U_NONE))
            layout_box(layout, child, box->x, box->y + child_top, used, depth + 1);
        int shift = auto_margin_shift(child, child_width);
        if (shift) move_box(child, shift, 0, depth + 1);
        if (used > ret_width) ret_width = used;
        child_top += outer_height(child);
        last_margin = child->margin[EDGE_BOTTOM];
        last_margin_box = child;
        first = false;
    }
    box->height = child_top;
    if (collapse_bottom_margin(box)) {
        box->height -= last_margin;
        if (box->margin[EDGE_BOTTOM] < last_margin) box->margin[EDGE_BOTTOM] = last_margin;
        if (last_margin_box) last_margin_box->margin[EDGE_BOTTOM] = 0;
    }
    return ret_width;
}

/* ---- inline flow ---------------------------------------------------------

   A port of the reference line boxes, because where a line breaks and where
   its text sits is most of what a reader page looks like. Lines are built
   in coordinates relative to the block's content box and moved into place
   when the block is done. */

typedef enum { ITEM_TEXT, ITEM_START, ITEM_END, ITEM_CONTINUE } ItemType;

typedef struct {
    uint8_t type;
    Box *box;
    int x, y, width, height;   /* START, END, CONTINUE: the marker's own box */
} Item;

typedef struct {
    int top, left, right, width, height, baseline, line_height, default_line_height;
    Metrics font;
    uint8_t text_align;
    Item *items;
    size_t count, capacity;
} Line;

typedef struct {
    Line *lines;
    size_t count, capacity;
    int max_line_width;
} Lines;

/* Collapsible whitespace. Under pre and pre-wrap a space is text like any
   other, never dropped at the end of a line -- the reference whitespace rule. */
static bool box_is_white_space(const Box *box)
{
    if (box->kind != BOX_SPACE) return false;
    uint8_t ws = box->style->white_space;
    return ws == WS_NORMAL || ws == WS_NOWRAP || ws == WS_PRE_LINE;
}

static bool item_is_space(const Item *item)
{
    return item->type == ITEM_TEXT && box_is_white_space(item->box);
}

static bool item_is_break(const Item *item)
{
    return item->type == ITEM_TEXT && item->box->kind == BOX_BREAK;
}

static bool box_is_inline_text(const Box *box)
{
    return box->kind == BOX_WORD || box->kind == BOX_SPACE || box->kind == BOX_BREAK;
}

/* The width an item takes on the line. */
static int item_width(const Item *item)
{
    if (item->type != ITEM_TEXT) return item->width;
    const Box *box = item->box;
    if (box->kind == BOX_WORD || box->kind == BOX_SPACE) return box->width;
    if (box->kind == BOX_BREAK) return 0;
    return outer_width(box);
}

static int item_top(const Item *item)
{
    if (item->type != ITEM_TEXT) return item->y;
    const Box *box = item->box;
    return box_is_inline_text(box) ? box->y : box->y - offset_top(box);
}

static int item_bottom(const Item *item)
{
    if (item->type != ITEM_TEXT) return item->y + item->height;
    const Box *box = item->box;
    return box_is_inline_text(box) ? box->y + box->height : item_top(item) + outer_height(box);
}

static void place_item(Item *item, int x, int y)
{
    Box *box = item->box;
    switch (item->type) {
    case ITEM_TEXT:
        if (box_is_inline_text(box)) { box->x = x; box->y = y; }
        else {
            int new_x = x + offset_left(box), new_y = y + offset_top(box);
            move_atomic(box, new_x, new_y);
            /* The atomic box was measured at the line origin. Its descendants
               were measured there too; move them with the inline-block when
               the line finally gives it a position. */
        }
        break;
    case ITEM_START:
        item->x = x + offset_left(box);
        item->y = y;
        break;
    default:
        item->x = x;
        item->y = y;
        break;
    }
}

static const Item *last_text_part(const Line *line)
{
    for (size_t i = line->count; i-- > 0;)
        if (line->items[i].type == ITEM_TEXT) return &line->items[i];
    return NULL;
}

static bool line_is_empty(const Line *line)
{
    for (size_t i = 0; i < line->count; ++i)
        if (line->items[i].type == ITEM_TEXT && (!line->items[i].box->skip || item_is_break(&line->items[i])))
            return false;
    return true;
}

static bool line_have_last_space(const Line *line)
{
    const Item *last = last_text_part(line);
    return last && (item_is_space(last) || item_is_break(last));
}

static bool line_is_break_only(const Line *line)
{
    bool found = false;
    for (size_t i = line->count; i-- > 0;) {
        const Item *item = &line->items[i];
        if (item->type != ITEM_TEXT) continue;
        if (item_is_break(item)) found = true;
        else if (!item->box->skip) return false;
    }
    return found;
}

static void line_add_item(Line *line, Item item)
{
    item.box->skip = false;
    bool add = true;
    if (item.type == ITEM_TEXT && item_is_space(&item))
        add = !line_is_empty(line) && !line_have_last_space(line);
    if (!add) { item.box->skip = true; return; }
    place_item(&item, line->left + line->width, line->top);
    line->width += item_width(&item);
    if (item.type == ITEM_TEXT) {
        int h = box_is_inline_text(item.box) ? item.box->height : outer_height(item.box);
        if (h > line->height) line->height = h;
    }
    d_vec_reserve((void **)&line->items, &line->capacity, line->count, sizeof(*line->items), line->count + 1);
    line->items[line->count++] = item;
}

static bool line_can_hold(const Line *line, const Item *item, uint8_t white_space)
{
    if (item->type == ITEM_TEXT && is_block_level(item->box)) return false;
    if (item->type != ITEM_TEXT) return true;
    const Item *last = last_text_part(line);
    if (!last) return true;
    if (item_is_break(last) && line->count > 1) return false;
    if (item_is_break(item)) return true;
    if (white_space == WS_NOWRAP || white_space == WS_PRE ||
        (white_space == WS_PRE_WRAP && item->box->kind == BOX_SPACE))
        return true;
    return line->left + line->width + item_width(item) <= line->right;
}

typedef struct {
    int baseline;
    Metrics font;
} VaContext;

static int va_baseline(const VaContext *current, uint8_t va, const Metrics *font, int top, int bottom)
{
    switch (va) {
    case VA_SUPER: return current->baseline - current->font.height / 3;
    case VA_SUB: return current->baseline + current->font.height / 3;
    case VA_MIDDLE: return current->baseline - current->font.x_height / 2;
    case VA_TEXT_TOP: return current->baseline - (current->font.height - current->font.descent) + font->height - font->descent;
    case VA_TEXT_BOTTOM: return current->baseline + current->font.descent - font->descent;
    case VA_TOP: return top + font->height - font->descent;
    case VA_BOTTOM: return bottom - font->height + font->descent;
    default: return current->baseline;
    }
}

static void add_fragment(Layout *layout, Box *box, Rect rect)
{
    (void)layout;
    if (box->fragment_count == box->fragment_capacity) {
        int capacity = box->fragment_capacity ? box->fragment_capacity * 2 : 4;
        box->fragments = d_xrealloc(box->fragments, (size_t)capacity * sizeof(*box->fragments));
        box->fragment_capacity = capacity;
    }
    box->fragments[box->fragment_count++] = rect;
}

/* Finish a line: drop trailing spaces, align, and set every item's height
   on the baseline. Returns, in `carry`, the markers that belong to the next
   line: inline elements still open. */
static void line_finish(Layout *layout, Line *line, bool last, Item **carry, size_t *carry_count)
{
    *carry = NULL;
    *carry_count = 0;
    size_t carry_capacity = 0;
    if (!last) {
        while (line->count) {
            Item *item = &line->items[line->count - 1];
            if (item->type == ITEM_TEXT) {
                if (item_is_break(item) || item_is_space(item)) {
                    line->width -= item_width(item);
                    item->box->skip = true;
                    --line->count;
                } else {
                    break;
                }
            } else if (item->type == ITEM_START) {
                line->width -= item_width(item);
                d_vec_reserve((void **)carry, &carry_capacity, *carry_count, sizeof(**carry), *carry_count + 1);
                (*carry)[(*carry_count)++] = *item;
                --line->count;
            } else {
                break;
            }
        }
    } else {
        for (size_t i = line->count; i-- > 0;) {
            Item *item = &line->items[i];
            if (item->type != ITEM_TEXT) continue;
            if (!item_is_space(item)) break;
            item->box->skip = true;
            int w = item_width(item);
            line->width -= w;
            for (size_t j = i + 1; j < line->count; ++j) {
                Item *later = &line->items[j];
                if (later->type == ITEM_TEXT) later->box->x -= w;
                else later->x -= w;
            }
            memmove(&line->items[i], &line->items[i + 1], (line->count - i - 1) * sizeof(*item));
            --line->count;
        }
    }
    if (line_is_empty(line) || (last && line_is_break_only(line))) {
        line->height = line->default_line_height;
        line->baseline = line->font.descent;
        return;
    }
    int add_x = 0;
    int room = line->right - line->left;
    if (line->text_align == ALIGN_RIGHT && line->width < room) add_x = room - line->width;
    else if (line->text_align == ALIGN_CENTER && line->width < room) add_x = (room - line->width) / 2;

    int line_top = 0, line_bottom = 0;
    VaContext current = {0, line->font};
    VaContext stack[LAYOUT_DEPTH_MAX];
    int depth = 0;
    int line_height = 0;
    for (size_t i = 0; i < line->count; ++i) {
        Item *item = &line->items[i];
        Box *box = item->box;
        if (line->text_align == ALIGN_RIGHT && i + 1 == line->count) {
            /* The last item forced to the right edge, as the reference did. */
            if (item->type == ITEM_TEXT && !box_is_inline_text(box))
                move_atomic(box, line->right - box->width, box->y);
            else if (item->type == ITEM_TEXT) box->x = line->right - box->width;
            else item->x = line->right - item->width;
        } else if (add_x) {
            if (item->type == ITEM_TEXT && !box_is_inline_text(box))
                move_atomic(box, box->x + add_x, box->y);
            else if (item->type == ITEM_TEXT) box->x += add_x;
            else item->x += add_x;
        }
        if (item->type == ITEM_START || item->type == ITEM_CONTINUE) {
            if (depth < LAYOUT_DEPTH_MAX) stack[depth++] = current;
            current.baseline = va_baseline(&current, box->style->vertical_align, &box->style->metrics,
                                           line_top, line_bottom);
            current.font = box->style->metrics;
        }
        if (item->type != ITEM_TEXT) {
            /* An inline element's markers sit on the baseline like text:
               markers answer pos() with their own box. */
            const Metrics *m = &box->style->metrics;
            item->y = current.baseline - m->height + m->descent;
        } else {
            if (box_is_inline_text(box)) {
                const Metrics *m = &box->style->metrics;
                box->y = current.baseline - m->height + m->descent;
            } else {
                int new_y;
                switch (box->style->vertical_align) {
                case VA_SUB: case VA_SUPER: {
                    int bl = va_baseline(&current, box->style->vertical_align, &current.font, line_top, line_bottom);
                    new_y = bl - last_baseline(box) + offset_top(box);
                    break;
                }
                case VA_BOTTOM: new_y = line_bottom - outer_height(box) + offset_top(box); break;
                case VA_TOP: new_y = line_top + offset_top(box); break;
                case VA_TEXT_TOP:
                    new_y = current.baseline - current.font.height + current.font.descent + offset_top(box);
                    break;
                case VA_TEXT_BOTTOM:
                    new_y = current.baseline + current.font.descent - outer_height(box) + offset_top(box);
                    break;
                case VA_MIDDLE:
                    new_y = current.baseline - current.font.x_height / 2 - outer_height(box) / 2 + offset_top(box);
                    break;
                default:
                    new_y = current.baseline - last_baseline(box) + offset_top(box);
                    break;
                }
                move_atomic(box, box->x, new_y);
            }
        }
        if (item->type == ITEM_END && depth) current = stack[--depth];
        int top = item_top(item), bottom = item_bottom(item);
        if (top < line_top) line_top = top;
        if (bottom > line_bottom) line_bottom = bottom;
        if (item->type == ITEM_TEXT && box_is_inline_text(box) && box->style->line_height > line_height)
            line_height = box->style->line_height;
    }
    line->height = line_bottom - line_top;
    int top_shift = line_top;
    if (line->height < line_height) {
        top_shift -= (line_height - line->height) / 2;
        line->height = line_height;
    }
    line->baseline = line_bottom;
    line->line_height = line_height;

    /* Second pass: move into the line, record inline element boxes. */
    typedef struct { Box *box; Rect rect; } Open;
    Open open[LAYOUT_DEPTH_MAX];
    int open_count = 0;
    for (size_t i = 0; i < line->count; ++i) {
        Item *item = &line->items[i];
        Box *box = item->box;
        if (item->type != ITEM_TEXT) {
            item->y += line->top - top_shift;
        } else {
            if (box_is_inline_text(box)) box->y += line->top - top_shift;
            else move_atomic(box, box->x, box->y + line->top - top_shift);
            if (!box_is_inline_text(box)) {
                if (box->style->vertical_align == VA_TOP)
                    move_atomic(box, box->x, line->top + offset_top(box));
                else if (box->style->vertical_align == VA_BOTTOM)
                    move_atomic(box, box->x, line->top + line->height - outer_height(box) + offset_top(box));
            }
        }
        if (item->type == ITEM_START || item->type == ITEM_CONTINUE) {
            if (open_count < LAYOUT_DEPTH_MAX) {
                int left = item->type == ITEM_START ? item->x - offset_left(box) : item->x;
                open[open_count++] = (Open){box, {left, item->y - offset_top(box), 0,
                                                  item->height + offset_height(box)}};
            }
        } else if (item->type == ITEM_END && open_count) {
            Open *o = &open[--open_count];
            o->rect.width = item->x + item->width - o->rect.x;
            add_fragment(layout, o->box, o->rect);
        }
    }
    int right = 0;
    if (line->count) {
        const Item *last_item = &line->items[line->count - 1];
        right = last_item->type == ITEM_TEXT
            ? (box_is_inline_text(last_item->box) ? last_item->box->x + last_item->box->width
                                                  : last_item->box->x + last_item->box->width + offset_right(last_item->box))
            : last_item->x + last_item->width;
    }
    for (int i = open_count; i-- > 0;) {
        open[i].rect.width = right - open[i].rect.x;
        add_fragment(layout, open[i].box, open[i].rect);
        Item cont = {ITEM_CONTINUE, open[i].box, 0, 0, 0, open[i].box->style->metrics.height};
        d_vec_reserve((void **)carry, &carry_capacity, *carry_count, sizeof(**carry), *carry_count + 1);
        memmove(*carry + 1, *carry, *carry_count * sizeof(**carry));
        (*carry)[0] = cont;
        ++*carry_count;
    }
}

static void lines_free(Lines *lines)
{
    for (size_t i = 0; i < lines->count; ++i) free(lines->lines[i].items);
    free(lines->lines);
}

static void finish_last_line(Layout *layout, Lines *lines, bool end, Item **carry, size_t *carry_count)
{
    *carry = NULL;
    *carry_count = 0;
    if (!lines->count) return;
    Line *line = &lines->lines[lines->count - 1];
    line_finish(layout, line, end, carry, carry_count);
    if (end && line_is_empty(line)) {
        free(line->items);
        --lines->count;
    } else if (line->width > lines->max_line_width) {
        lines->max_line_width = line->width;
    }
}

static void new_line(Layout *layout, Box *block, Lines *lines, int width)
{
    Item *carry;
    size_t carry_count;
    finish_last_line(layout, lines, false, &carry, &carry_count);
    int top = lines->count ? lines->lines[lines->count - 1].top + lines->lines[lines->count - 1].height : 0;
    d_vec_reserve((void **)&lines->lines, &lines->capacity, lines->count, sizeof(*lines->lines), lines->count + 1);
    Line *line = &lines->lines[lines->count++];
    *line = (Line){.top = top, .left = 0, .right = width, .default_line_height = block->style->line_height,
                   .font = block->style->metrics, .text_align = block->style->text_align};
    for (size_t i = 0; i < carry_count; ++i) line_add_item(line, carry[i]);
    free(carry);
}

static void place_inline(Layout *layout, Box *block, Lines *lines, Item item, int width, int depth)
{
    if (item.type == ITEM_TEXT) {
        Box *box = item.box;
        if (box_is_inline_text(box)) {
            box->width = box->kind == BOX_BREAK ? 0 : box->text_width;
            box->height = box->kind == BOX_BREAK ? 0 : box->style->metrics.height;
        } else {
            int line_top = lines->count ? lines->lines[lines->count - 1].top : 0;
            int used = layout_box(layout, box, 0, line_top, width, depth + 1);
            bool auto_width = box->style->width.unit == U_AUTO || box->style->width.unit == U_NONE;
            if (used < outer_width(box) && auto_width && !is_replaced(box))
                layout_box(layout, box, 0, line_top, used, depth + 1);
        }
    }
    bool add = !lines->count || !line_can_hold(&lines->lines[lines->count - 1], &item, block->style->white_space);
    if (add) new_line(layout, block, lines, width);
    line_add_item(&lines->lines[lines->count - 1], item);
}

/* Inline content in document order, as items: text and atomic boxes as
   they are, inline elements as start and end markers around their own. */
static void gather_inlines(Layout *layout, Box *block, Box *parent, Lines *lines, int width,
                           bool skip_spaces, bool *was_space, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) { layout->depth_refused = true; return; }
    for (Box *child = parent->first; child; child = child->next) {
        if ((child->kind == BOX_ELEMENT || child->kind == BOX_ANONYMOUS) &&
            (child->style->position == POS_ABSOLUTE || child->style->position == POS_FIXED))
            continue;
        if (child->kind == BOX_ELEMENT && child->style->display == DISPLAY_INLINE) {
            child->fragment_count = 0;
            calc_outlines(child, width);
            Item start = {ITEM_START, child, 0, 0, offset_left(child), child->style->metrics.height};
            place_inline(layout, block, lines, start, width, depth);
            gather_inlines(layout, block, child, lines, width, skip_spaces, was_space, depth + 1);
            Item end = {ITEM_END, child, 0, 0, offset_right(child), child->style->metrics.height};
            place_inline(layout, block, lines, end, width, depth);
            continue;
        }
        if (skip_spaces) {
            if (box_is_white_space(child)) {
                if (*was_space) { child->skip = true; continue; }
                *was_space = true;
            } else {
                *was_space = child->kind == BOX_BREAK;
            }
        }
        Item item = {ITEM_TEXT, child, 0, 0, 0, 0};
        place_inline(layout, block, lines, item, width, depth);
    }
}

static int line_bottom_of(const Lines *lines)
{
    const Line *line = &lines->lines[lines->count - 1];
    return line->top + line->height;
}

/* Every item placed in a line moves with the block. */
static void move_inline_content(Box *parent, int dx, int dy, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    for (Box *child = parent->first; child; child = child->next) {
        if (child->kind == BOX_ELEMENT && child->style->display == DISPLAY_INLINE) {
            child->x += dx;
            child->y += dy;
            for (int i = 0; i < child->fragment_count; ++i) {
                child->fragments[i].x += dx;
                child->fragments[i].y += dy;
            }
            move_inline_content(child, dx, dy, depth + 1);
        } else {
            move_box(child, dx, dy, depth + 1);
        }
    }
}

static int inline_flow(Layout *layout, Box *block, int width, int depth)
{
    Lines lines = {0};
    uint8_t ws = block->style->white_space;
    bool skip_spaces = ws == WS_NORMAL || ws == WS_NOWRAP || ws == WS_PRE_LINE;
    bool was_space = false;
    gather_inlines(layout, block, block, &lines, width, skip_spaces, &was_space, depth);
    Item *carry;
    size_t carry_count;
    finish_last_line(layout, &lines, true, &carry, &carry_count);
    free(carry);
    block->height = 0;
    block->content_baseline = -1;
    if (lines.count) {
        block->height = line_bottom_of(&lines);
        const Line *last = &lines.lines[lines.count - 1];
        block->content_baseline = last->top + last->height - last->baseline;
    }
    int ret = lines.max_line_width;
    lines_free(&lines);
    move_inline_content(block, block->x, block->y, depth);
    return ret;
}

static int table_layout(Layout *layout, Box *table, int width, int depth);

static int layout_content(Layout *layout, Box *box, int width, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) { layout->depth_refused = true; box->height = 0; return 0; }
    if (box->style->display == DISPLAY_TABLE) return table_layout(layout, box, width, depth);
    if (box->style->display == DISPLAY_FLEX) return flex_layout(layout, box, width, depth);
    if (box->style->display == DISPLAY_GRID) return grid_layout(layout, box, width, depth);
    bool has_block = false;
    for (Box *child = box->first; child; child = child->next)
        if (is_block_level(child)) { has_block = true; break; }
    int ret;
    if (has_block) {
        ret = block_flow(layout, box, width, depth);
        /* The last child's baseline, for an inline-block holding blocks. */
        box->content_baseline = -1;
        if (box->last)
            box->content_baseline = box->last->y - offset_top(box->last) - box->y + last_baseline(box->last);
    } else {
        ret = inline_flow(layout, box, width, depth);
    }
    return ret;
}

/* ---- tables ------------------------------------------------------------- */

#define TABLE_COLUMNS_MAX 64

/* The rows of a table in order, row groups looked through. */
static size_t table_rows(Box *table, Box **rows, size_t capacity)
{
    size_t count = 0;
    for (Box *child = table->first; child; child = child->next) {
        if (child->style->display == DISPLAY_ROW) {
            if (count < capacity) rows[count] = child;
            ++count;
        } else if (child->style->display == DISPLAY_ROW_GROUP) {
            for (Box *row = child->first; row; row = row->next)
                if (row->kind != BOX_SPACE && row->style->display == DISPLAY_ROW) {
                    if (count < capacity) rows[count] = row;
                    ++count;
                }
        }
    }
    return count < capacity ? count : capacity;
}

static bool is_cell(const Box *box)
{
    return (box->kind == BOX_ELEMENT || box->kind == BOX_ANONYMOUS) && box->style->display == DISPLAY_CELL;
}

/* The widest single word, outlines included: the least a cell can take. */
static int min_content_width(const Box *box, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return 0;
    int widest = 0;
    for (const Box *child = box->first; child; child = child->next) {
        int w = child->kind == BOX_WORD ? child->text_width : min_content_width(child, depth + 1);
        if (w > widest) widest = w;
    }
    return widest;
}

static int max_content_width(const Box *box, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return 0;
    if (box->kind == BOX_WORD || box->kind == BOX_SPACE) return box->text_width;
    int sum = 0, widest = 0;
    for (const Box *child = box->first; child; child = child->next) {
        int w = max_content_width(child, depth + 1);
        if (is_block_level(child) || (child->kind == BOX_ELEMENT &&
                                      child->style->display == DISPLAY_INLINE_BLOCK)) {
            if (w > widest) widest = w;
        } else {
            sum += w;
        }
    }
    return widest > sum ? widest : sum;
}

typedef struct {
    Box *cell;
    int row, col, rowspan, colspan;
} TableCell;

static int table_span_attr(const Box *cell, const char *name)
{
    if (!cell->element) return 1;
    const char *value = element_attr(cell->element, name);
    if (!value || !*value) return 1;
    char *end = NULL;
    long span = strtol(value, &end, 10);
    if (end == value || span < 0) return 1;
    return (int)span;
}

static int table_layout(Layout *layout, Box *table, int width, int depth)
{
    Box *rows[512];
    size_t row_count = table_rows(table, rows, sizeof(rows) / sizeof(rows[0]));
    int spacing = table->style->collapse ? 0 : table->style->border_spacing;
    size_t cell_total = 0;
    for (size_t r = 0; r < row_count; ++r)
        for (Box *cell = rows[r]->first; cell; cell = cell->next)
            if (is_cell(cell)) ++cell_total;
    TableCell *placements = d_xcalloc(cell_total ? cell_total : 1, sizeof(*placements));
    uint64_t *occupied = d_xcalloc(row_count ? row_count : 1, sizeof(*occupied));
    size_t placement_count = 0;
    int column_count = 0;
    for (size_t r = 0; r < row_count; ++r) {
        int col = 0;
        for (Box *cell = rows[r]->first; cell; cell = cell->next) {
            if (!is_cell(cell)) continue;
            while (col < TABLE_COLUMNS_MAX && (occupied[r] & (1ULL << col))) ++col;
            if (col >= TABLE_COLUMNS_MAX) break;
            int colspan = table_span_attr(cell, "colspan");
            if (colspan < 1) colspan = 1;
            if (col + colspan > TABLE_COLUMNS_MAX) colspan = TABLE_COLUMNS_MAX - col;
            int rowspan = table_span_attr(cell, "rowspan");
            if (rowspan == 0) rowspan = (int)row_count - (int)r;
            if (rowspan < 1) rowspan = 1;
            if (r + (size_t)rowspan > row_count) rowspan = (int)(row_count - r);
            uint64_t mask = 0;
            for (int c = 0; c < colspan; ++c) mask |= 1ULL << (col + c);
            for (int rr = 0; rr < rowspan && r + (size_t)rr < row_count; ++rr)
                occupied[r + rr] |= mask;
            placements[placement_count++] = (TableCell){cell, (int)r, col, rowspan, colspan};
            if (col + colspan > column_count) column_count = col + colspan;
            col += colspan;
        }
    }
    int min_width[TABLE_COLUMNS_MAX] = {0}, max_width[TABLE_COLUMNS_MAX] = {0};
    for (size_t p = 0; p < placement_count; ++p) {
        Box *cell = placements[p].cell;
        int preferred = layout_box(layout, cell, 0, 0, 1 << 20, depth + 1);
        if (cell->style->width.unit == U_PX || cell->style->width.unit == U_EM ||
            cell->style->width.unit == U_PERCENT) {
            int explicit_width = len_px(cell->style->width, cell->style, width);
            if (explicit_width > preferred) preferred = explicit_width;
        }
        int least = min_content_width(cell, depth + 1) + offset_width(cell);
        if (placements[p].colspan == 1) {
            int col = placements[p].col;
            if (col < TABLE_COLUMNS_MAX) {
                if (preferred > max_width[col]) max_width[col] = preferred;
                if (least > min_width[col]) min_width[col] = least;
            }
        } else {
            int inner_pref = preferred - spacing * (placements[p].colspan - 1);
            int inner_min = least - spacing * (placements[p].colspan - 1);
            if (inner_pref < 0) inner_pref = 0;
            if (inner_min < 0) inner_min = 0;
            int share_pref = (inner_pref + placements[p].colspan - 1) / placements[p].colspan;
            int share_min = (inner_min + placements[p].colspan - 1) / placements[p].colspan;
            for (int c = 0; c < placements[p].colspan && placements[p].col + c < TABLE_COLUMNS_MAX; ++c) {
                int col = placements[p].col + c;
                if (share_pref > max_width[col]) max_width[col] = share_pref;
                if (share_min > min_width[col]) min_width[col] = share_min;
            }
        }
    }
    int columns[TABLE_COLUMNS_MAX] = {0};
    int total_max = 0, total_min = 0;
    for (int c = 0; c < column_count; ++c) {
        if (max_width[c] < min_width[c]) max_width[c] = min_width[c];
        total_max += max_width[c];
        total_min += min_width[c];
    }
    int room = width - spacing * (column_count + 1);
    bool fixed = table->style->width.unit != U_AUTO && table->style->width.unit != U_NONE;
    int target = fixed ? room : (total_max < room ? total_max : room);
    if (target < total_min) target = total_min;
    if (total_max <= target) {
        int extra = target - total_max, gap = total_max - total_min, given = 0;
        for (int c = 0; c < column_count; ++c) {
            int share = gap ? (int)lround((double)extra * (max_width[c] - min_width[c]) / gap) : 0;
            columns[c] = max_width[c] + share;
            given += share;
        }
        if (column_count && given < extra) columns[0] += extra - given;
    } else {
        int gap = total_max - total_min, have = target - total_min, given = 0;
        for (int c = 0; c < column_count; ++c) {
            int share = gap ? (int)((long long)have * (max_width[c] - min_width[c]) / gap) : 0;
            columns[c] = min_width[c] + share;
            given += share;
        }
        if (column_count) columns[column_count - 1] += have - given;
    }
    for (size_t p = 0; p < placement_count; ++p) {
        Box *cell = placements[p].cell;
        int span_width = spacing * (placements[p].colspan - 1);
        for (int c = 0; c < placements[p].colspan && placements[p].col + c < TABLE_COLUMNS_MAX; ++c)
            span_width += columns[placements[p].col + c];
        layout_box(layout, cell, 0, 0, span_width > 0 ? span_width : 1, depth + 1);
        cell->width = span_width - offset_width(cell);
        if (cell->width < 0) cell->width = 0;
    }
    int *row_heights = d_xcalloc(row_count ? row_count : 1, sizeof(*row_heights));
    for (size_t p = 0; p < placement_count; ++p) {
        if (placements[p].rowspan != 1) continue;
        int h = outer_height(placements[p].cell);
        if (h > row_heights[placements[p].row]) row_heights[placements[p].row] = h;
    }
    for (size_t p = 0; p < placement_count; ++p) {
        int rowspan = placements[p].rowspan;
        if (rowspan <= 1) continue;
        int row = placements[p].row;
        int total = spacing * (rowspan - 1);
        for (int r = 0; r < rowspan && row + r < (int)row_count; ++r)
            total += row_heights[row + r];
        int deficit = outer_height(placements[p].cell) - total;
        if (deficit <= 0) continue;
        int share = deficit / rowspan;
        int remainder = deficit - share * rowspan;
        for (int r = 0; r < rowspan && row + r < (int)row_count; ++r)
            row_heights[row + r] += share + (remainder > 0 ? remainder-- : 0);
    }
    for (size_t p = 0; p < placement_count; ++p) {
        Box *cell = placements[p].cell;
        int x = spacing;
        for (int c = 0; c < placements[p].col && c < column_count; ++c) x += columns[c] + spacing;
        int y = spacing;
        for (int r = 0; r < placements[p].row && r < (int)row_count; ++r) y += row_heights[r] + spacing;
        int span_height = spacing * (placements[p].rowspan - 1);
        for (int r = 0; r < placements[p].rowspan && placements[p].row + r < (int)row_count; ++r)
            span_height += row_heights[placements[p].row + r];
        cell->height = span_height - offset_height(cell);
        if (cell->height < 0) cell->height = 0;
        move_box(cell, table->x + x, table->y + y, depth + 1);
    }
    int used = spacing;
    for (int c = 0; c < column_count; ++c) used += columns[c] + spacing;
    int y_cursor = spacing;
    for (size_t r = 0; r < row_count; ++r) {
        Box *row = rows[r];
        row->x = table->x;
        row->y = table->y + y_cursor;
        row->width = used;
        row->height = row_heights[r];
        y_cursor += row_heights[r] + spacing;
    }
    table->height = y_cursor;
    free(row_heights);
    free(occupied);
    free(placements);
    return used;
}

/* ---- flex and grid ------------------------------------------------------ */

#define FLEX_ITEMS_MAX 64

static void move_margin_box(Box *box, int margin_x, int margin_y, int depth)
{
    int dx = margin_x - (box->x - offset_left(box));
    int dy = margin_y - (box->y - offset_top(box));
    if (dx || dy) move_box(box, dx, dy, depth);
}

static void flex_item_sizes(Box *item, int cb, bool column, int depth,
                            int *basis, int *min_basis, float *grow, float *shrink,
                            bool *explicit_main)
{
    Style *is = item->style;
    calc_outlines(item, cb);
    int min_outer = column ? 0 : min_content_width(item, depth + 1) + offset_width(item);
    int max_outer = -1;
    if (column) {
        if (is->min_height.unit != U_NONE && is->min_height.unit != U_AUTO) {
            int v = len_px(is->min_height, is, cb) - sizing_height(item) + offset_height(item);
            if (v > min_outer) min_outer = v;
        }
        if (is->max_height.unit != U_NONE && is->max_height.unit != U_AUTO)
            max_outer = len_px(is->max_height, is, cb) - sizing_height(item) + offset_height(item);
    } else {
        if (is->min_width.unit != U_NONE && is->min_width.unit != U_AUTO) {
            int v = len_px(is->min_width, is, cb) - sizing_width(item) + offset_width(item);
            if (v > min_outer) min_outer = v;
        }
        if (is->max_width.unit != U_NONE && is->max_width.unit != U_AUTO)
            max_outer = len_px(is->max_width, is, cb) - sizing_width(item) + offset_width(item);
    }
    int b = 0;
    bool explicit = false;
    if (is->flex_basis.unit != U_AUTO && is->flex_basis.unit != U_NONE) {
        b = len_px(is->flex_basis, is, cb);
        explicit = true;
    } else if (column) {
        if (is->height.unit == U_PX || is->height.unit == U_EM) {
            b = len_px(is->height, is, 0) + offset_height(item);
            explicit = true;
        }
    } else if (is->width.unit == U_PX || is->width.unit == U_EM || is->width.unit == U_PERCENT) {
        b = len_px(is->width, is, cb) + offset_width(item);
        explicit = true;
    } else {
        b = max_content_width(item, depth + 1) + offset_width(item);
    }
    if (max_outer >= 0 && b > max_outer) b = max_outer;
    if (b < 0) b = 0;
    *basis = b;
    *min_basis = min_outer;
    *grow = is->flex_grow.unit == U_NUMBER ? is->flex_grow.value : 0;
    *shrink = is->flex_shrink.unit == U_NUMBER ? is->flex_shrink.value : 1.0f;
    *explicit_main = explicit;
}

static void shrink_flex_line(int *basis, const int *min_basis, const float *shrink,
                             int count, int overflow)
{
    int remaining = overflow;
    for (int guard = 0; guard < count + 2 && remaining > 0; ++guard) {
        double total_weight = 0;
        for (int i = 0; i < count; ++i) {
            if (basis[i] <= min_basis[i]) continue;
            float factor = shrink[i] > 0 ? shrink[i] : 1.0f;
            total_weight += (double)basis[i] * factor;
        }
        if (total_weight <= 0) break;
        int reduced = 0;
        for (int i = 0; i < count && remaining > 0; ++i) {
            if (basis[i] <= min_basis[i]) continue;
            float factor = shrink[i] > 0 ? shrink[i] : 1.0f;
            double weight = (double)basis[i] * factor;
            int share = (int)lround((double)overflow * weight / total_weight);
            if (share < 1) share = 1;
            int room = basis[i] - min_basis[i];
            if (share > room) share = room;
            if (share > remaining) share = remaining;
            basis[i] -= share;
            remaining -= share;
            reduced += share;
        }
        if (!reduced) break;
    }
}

static int flex_wrap_row_layout(Layout *layout, Box *box, int width, int depth)
{
    Style *s = box->style;
    int gap_main = len_px(s->gap_column, s, width);
    int gap_cross = len_px(s->gap_row, s, width);
    Box *items[FLEX_ITEMS_MAX];
    int count = 0;
    for (Box *child = box->first; child && count < FLEX_ITEMS_MAX; child = child->next) {
        if ((child->kind == BOX_ELEMENT || child->kind == BOX_ANONYMOUS) &&
            (child->style->position == POS_ABSOLUTE || child->style->position == POS_FIXED))
            continue;
        if (child->kind == BOX_SPACE) continue;
        items[count++] = child;
    }
    if (!count) { box->height = 0; return 0; }
    int basis[FLEX_ITEMS_MAX], min_basis[FLEX_ITEMS_MAX];
    float grow[FLEX_ITEMS_MAX], shrink[FLEX_ITEMS_MAX];
    bool explicit_main[FLEX_ITEMS_MAX];
    for (int i = 0; i < count; ++i)
        flex_item_sizes(items[i], width, false, depth, &basis[i], &min_basis[i],
                        &grow[i], &shrink[i], &explicit_main[i]);
    int line_start[FLEX_ITEMS_MAX], line_end[FLEX_ITEMS_MAX], line_count = 0;
    int at = 0;
    while (at < count) {
        int start_at = at;
        int used = 0;
        while (at < count) {
            int add = basis[at] + (at > start_at ? gap_main : 0);
            if (at > start_at && used + add > width) break;
            used += add;
            ++at;
        }
        line_start[line_count] = start_at;
        line_end[line_count] = at;
        ++line_count;
    }
    int outer_main[FLEX_ITEMS_MAX] = {0}, outer_cross[FLEX_ITEMS_MAX] = {0};
    int line_height[FLEX_ITEMS_MAX] = {0};
    for (int line = 0; line < line_count; ++line) {
        int first = line_start[line], last = line_end[line];
        int n = last - first;
        int line_basis[FLEX_ITEMS_MAX];
        int total = 0;
        float grow_total = 0;
        for (int i = first; i < last; ++i) {
            line_basis[i] = basis[i];
            total += basis[i];
            grow_total += grow[i];
        }
        int gaps = gap_main * (n - 1);
        if (width > 0 && total + gaps > width && total > 0) {
            int line_min[FLEX_ITEMS_MAX];
            for (int i = first; i < last; ++i) line_min[i] = min_basis[i];
            shrink_flex_line(line_basis, line_min, shrink, count, total + gaps - width);
            total = 0;
            for (int i = first; i < last; ++i) total += line_basis[i];
        }
        int remaining = width > 0 ? width - total - gaps : 0;
        if (remaining > 0 && grow_total > 0) {
            int given = 0;
            for (int i = first; i < last; ++i) {
                if (grow[i] <= 0) continue;
                int share = (int)lroundf((float)remaining * grow[i] / grow_total);
                line_basis[i] += share;
                given += share;
            }
            for (int i = first; i < last && given < remaining; ++i)
                if (grow[i] > 0) { line_basis[i] += remaining - given; given = remaining; }
        }
        for (int i = first; i < last; ++i) {
            Box *item = items[i];
            Style *is = item->style;
            Len saved_width = is->width;
            is->width = LEN_AUTO;
            layout_box(layout, item, 0, 0, line_basis[i] > 0 ? line_basis[i] : 1, depth + 1);
            is->width = saved_width;
            outer_main[i] = outer_width(item);
            outer_cross[i] = outer_height(item);
            if (outer_cross[i] > line_height[line]) line_height[line] = outer_cross[i];
        }
    }
    if (s->align_items == CROSS_STRETCH) {
        for (int i = 0; i < count; ++i) {
            int line = 0;
            while (line + 1 < line_count && i >= line_end[line]) ++line;
            Box *item = items[i];
            if (item->style->height.unit == U_AUTO && outer_cross[i] < line_height[line]) {
                item->height += line_height[line] - outer_cross[i];
                outer_cross[i] = line_height[line];
            }
        }
    }
    int line_y[FLEX_ITEMS_MAX] = {0};
    int total_height = 0;
    for (int line = 0; line < line_count; ++line)
        total_height += line_height[line] + (line + 1 < line_count ? gap_cross : 0);
    if (s->flex_wrap == FLEX_WRAP_REVERSE) {
        int cursor = total_height;
        for (int line = 0; line < line_count; ++line) {
            cursor -= line_height[line];
            line_y[line] = cursor;
            cursor -= gap_cross;
        }
    } else {
        int cursor = 0;
        for (int line = 0; line < line_count; ++line) {
            line_y[line] = cursor;
            cursor += line_height[line] + gap_cross;
        }
    }
    box->height = total_height;
    int widest_line = 0;
    for (int line = 0; line < line_count; ++line) {
        int first = line_start[line], last = line_end[line];
        int n = last - first;
        int used = gap_main * (n - 1);
        for (int i = first; i < last; ++i) used += outer_main[i];
        if (used > widest_line) widest_line = used;
        int main_extent = width > 0 ? width : used;
        int free_space = main_extent - used;
        if (free_space < 0) free_space = 0;
        int start = 0, extra_gap = 0;
        switch (s->justify_content) {
        case JUSTIFY_CENTER: start = free_space / 2; break;
        case JUSTIFY_END: start = free_space; break;
        case JUSTIFY_BETWEEN:
            if (n > 1) extra_gap = free_space / (n - 1);
            break;
        case JUSTIFY_AROUND:
            if (n > 0) { extra_gap = free_space / n; start = extra_gap / 2; }
            break;
        default: break;
        }
        int cursor = start;
        for (int step = 0; step < n; ++step) {
            int i = (s->flex_direction == FLEX_ROW_REVERSE) ? last - 1 - step : first + step;
            Box *item = items[i];
            int cross = 0;
            if (s->align_items == CROSS_CENTER) cross = (line_height[line] - outer_cross[i]) / 2;
            else if (s->align_items == CROSS_END) cross = line_height[line] - outer_cross[i];
            move_margin_box(item, box->x + cursor, box->y + line_y[line] + cross, depth + 1);
            cursor += outer_main[i] + gap_main + extra_gap;
        }
    }
    return widest_line;
}

static int flex_layout(Layout *layout, Box *box, int width, int depth)
{
    Style *s = box->style;
    bool column = s->flex_direction == FLEX_COLUMN || s->flex_direction == FLEX_COLUMN_REVERSE;
    bool reverse = s->flex_direction == FLEX_ROW_REVERSE || s->flex_direction == FLEX_COLUMN_REVERSE;
    if (!column && s->flex_wrap != FLEX_NOWRAP)
        return flex_wrap_row_layout(layout, box, width, depth);
    int gap_main = len_px(column ? s->gap_row : s->gap_column, s, width);
    int gap_cross = len_px(column ? s->gap_column : s->gap_row, s, width);
    Box *items[FLEX_ITEMS_MAX];
    int count = 0;
    for (Box *child = box->first; child && count < FLEX_ITEMS_MAX; child = child->next) {
        if ((child->kind == BOX_ELEMENT || child->kind == BOX_ANONYMOUS) &&
            (child->style->position == POS_ABSOLUTE || child->style->position == POS_FIXED))
            continue;
        if (child->kind == BOX_SPACE) continue;
        items[count++] = child;
    }
    if (!count) { box->height = 0; return 0; }
    int basis[FLEX_ITEMS_MAX], min_basis[FLEX_ITEMS_MAX];
    bool explicit_main[FLEX_ITEMS_MAX];
    float grow[FLEX_ITEMS_MAX], shrink[FLEX_ITEMS_MAX];
    float grow_total = 0;
    int main_available = column
        ? ((s->height.unit == U_PX || s->height.unit == U_EM) ? len_px(s->height, s, 0) : 0)
        : width;
    int total_basis = 0;
    for (int i = 0; i < count; ++i) {
        flex_item_sizes(items[i], width, column, depth, &basis[i], &min_basis[i],
                        &grow[i], &shrink[i], &explicit_main[i]);
        if (grow[i] > 0) grow_total += grow[i];
        total_basis += basis[i];
    }
    int gaps = gap_main * (count - 1);
    if (main_available > 0 && total_basis + gaps > main_available && total_basis > 0) {
        shrink_flex_line(basis, min_basis, shrink, count, total_basis + gaps - main_available);
        total_basis = 0;
        for (int i = 0; i < count; ++i) total_basis += basis[i];
    }
    int remaining = main_available > 0 ? main_available - total_basis - gaps : 0;
    if (remaining > 0 && grow_total > 0) {
        int given = 0;
        for (int i = 0; i < count; ++i) {
            if (grow[i] <= 0) continue;
            int share = (int)lroundf((float)remaining * grow[i] / grow_total);
            basis[i] += share;
            given += share;
        }
        for (int i = 0; i < count && given < remaining; ++i)
            if (grow[i] > 0) { basis[i] += remaining - given; given = remaining; }
    }
    int outer_main[FLEX_ITEMS_MAX], outer_cross[FLEX_ITEMS_MAX];
    int max_cross = 0;
    for (int i = 0; i < count; ++i) {
        Box *item = items[i];
        Style *is = item->style;
        Len saved_width = is->width, saved_height = is->height;
        if (!column) {
            is->width = LEN_AUTO;
            int target = basis[i] > 0 ? basis[i] : 1;
            layout_box(layout, item, 0, 0, target, depth + 1);
            is->width = saved_width;
        } else {
            bool stretch = s->align_items == CROSS_STRETCH;
            if (!stretch && is->width.unit == U_AUTO) {
                int natural = max_content_width(item, depth + 1) + offset_width(item);
                is->width = LEN_AUTO;
                layout_box(layout, item, 0, 0, natural > 0 ? natural : 1, depth + 1);
                is->width = saved_width;
            } else {
                layout_box(layout, item, 0, 0, width, depth + 1);
            }
            if (is->height.unit == U_AUTO && (explicit_main[i] || grow[i] > 0) &&
                basis[i] > offset_height(item)) {
                is->height = saved_height;
                item->height = basis[i] - offset_height(item);
            }
        }
        outer_main[i] = column ? outer_height(item) : outer_width(item);
        outer_cross[i] = column ? outer_width(item) : outer_height(item);
        if (outer_cross[i] > max_cross) max_cross = outer_cross[i];
    }
    int row_cross_extent = max_cross;
    if (!column && (s->height.unit == U_PX || s->height.unit == U_EM)) {
        int explicit_height = len_px(s->height, s, 0) - sizing_height(box);
        if (explicit_height > row_cross_extent) row_cross_extent = explicit_height;
    }
    if (s->align_items == CROSS_STRETCH && !column) {
        for (int i = 0; i < count; ++i) {
            Box *item = items[i];
            if (item->style->height.unit == U_AUTO && outer_cross[i] < row_cross_extent) {
                item->height += row_cross_extent - outer_cross[i];
                outer_cross[i] = row_cross_extent;
            }
        }
    }
    int used = 0;
    for (int i = 0; i < count; ++i) used += outer_main[i];
    used += gaps;
    int main_extent = column ? (main_available > 0 ? main_available : used) : width;
    int free_space = main_extent - used;
    if (free_space < 0) free_space = 0;
    int start = 0, extra_gap = 0;
    switch (s->justify_content) {
    case JUSTIFY_CENTER: start = free_space / 2; break;
    case JUSTIFY_END: start = free_space; break;
    case JUSTIFY_BETWEEN:
        if (count > 1) extra_gap = free_space / (count - 1);
        break;
    case JUSTIFY_AROUND:
        if (count > 0) { extra_gap = free_space / count; start = extra_gap / 2; }
        break;
    default: break;
    }
    int cursor = start;
    for (int step = 0; step < count; ++step) {
        int i = reverse ? count - 1 - step : step;
        Box *item = items[i];
        int cross = 0;
        if (!column) {
            if (s->align_items == CROSS_CENTER) cross = (row_cross_extent - outer_cross[i]) / 2;
            else if (s->align_items == CROSS_END) cross = row_cross_extent - outer_cross[i];
            move_margin_box(item, box->x + cursor, box->y + cross, depth + 1);
            cursor += outer_main[i] + gap_main + extra_gap;
        } else {
            int cross_extent = width;
            if (s->align_items == CROSS_CENTER) cross = (cross_extent - outer_cross[i]) / 2;
            else if (s->align_items == CROSS_END) cross = cross_extent - outer_cross[i];
            move_margin_box(item, box->x + cross, box->y + cursor, depth + 1);
            cursor += outer_main[i] + gap_main + extra_gap;
        }
        (void)gap_cross;
    }
    box->height = column ? used : row_cross_extent;
    return column ? max_cross : used;
}

#define GRID_AREAS_MAX 16

typedef struct {
    char name[32];
    int row_start, row_end, col_start, col_end;
} GridArea;

static int parse_grid_areas(const char *text, int *columns_out, GridArea *areas, int max_areas)
{
    int rows = 0, cols = 0, count = 0;
    const char *p = text ? text : "";
    while (*p) {
        while (*p && d_isspace(*p)) ++p;
        if (!*p) break;
        if (*p != '"' && *p != '\'') { ++p; continue; }
        char quote = *p++;
        int col = 0;
        while (*p && *p != quote) {
            while (*p && d_isspace(*p)) ++p;
            if (*p == quote) break;
            const char *start = p;
            while (*p && !d_isspace(*p) && *p != quote) ++p;
            size_t length = (size_t)(p - start);
            bool empty = true;
            for (size_t i = 0; i < length; ++i)
                if (start[i] != '.') { empty = false; break; }
            if (length && !empty && length < sizeof(areas[0].name)) {
                int found = -1;
                for (int i = 0; i < count; ++i)
                    if (strlen(areas[i].name) == length && !memcmp(areas[i].name, start, length)) {
                        found = i;
                        break;
                    }
                if (found < 0 && count < max_areas) {
                    found = count++;
                    memcpy(areas[found].name, start, length);
                    areas[found].name[length] = '\0';
                    areas[found].row_start = rows;
                    areas[found].row_end = rows + 1;
                    areas[found].col_start = col;
                    areas[found].col_end = col + 1;
                } else if (found >= 0) {
                    if (rows < areas[found].row_start) areas[found].row_start = rows;
                    if (rows + 1 > areas[found].row_end) areas[found].row_end = rows + 1;
                    if (col < areas[found].col_start) areas[found].col_start = col;
                    if (col + 1 > areas[found].col_end) areas[found].col_end = col + 1;
                }
            }
            ++col;
        }
        if (*p == quote) ++p;
        if (col > cols) cols = col;
        ++rows;
    }
    if (columns_out) *columns_out = cols;
    return count;
}

static void resolve_track_sizes(const Style *style, const Len *tracks, int count,
                                int available, int gap, const int *intrinsic, int *sizes)
{
    int fixed = 0, auto_count = 0, auto_total = 0;
    float fr_total = 0;
    for (int i = 0; i < count; ++i) {
        sizes[i] = 0;
        const Len *track = &tracks[i];
        if (track->unit == U_FR) {
            if (track->value > 0) fr_total += track->value;
        } else if (track->unit == U_AUTO || track->unit == U_NONE) {
            ++auto_count;
            sizes[i] = intrinsic && intrinsic[i] > 0 ? intrinsic[i] : 0;
            auto_total += sizes[i];
        } else {
            int value = track->unit == U_PERCENT
                            ? (int)((float)available * track->value / 100.0f)
                            : len_px(*track, style, available);
            sizes[i] = value > 0 ? value : 0;
            fixed += sizes[i];
        }
    }
    int remaining = available - gap * (count - 1) - fixed - auto_total;
    if (remaining < 0) remaining = 0;
    if (fr_total > 0) {
        int given = 0;
        for (int i = 0; i < count; ++i) {
            if (tracks[i].unit != U_FR) continue;
            int share = (int)lroundf((float)remaining * tracks[i].value / fr_total);
            sizes[i] = share;
            given += share;
        }
        for (int i = 0; i < count && given < remaining; ++i)
            if (tracks[i].unit == U_FR) { sizes[i] += remaining - given; given = remaining; }
    } else if (auto_count > 0 && remaining > 0) {
        int share = remaining / auto_count;
        int extra = remaining - share * auto_count;
        for (int i = 0; i < count; ++i) {
            if (tracks[i].unit != U_AUTO && tracks[i].unit != U_NONE) continue;
            sizes[i] += share + (extra > 0 ? extra-- : 0);
        }
    }
}

static int grid_item_intrinsic_width(Box *item, int cb, int depth)
{
    Style *is = item->style;
    int value = 0;
    if (is->width.unit == U_PX || is->width.unit == U_EM || is->width.unit == U_PERCENT)
        value = len_px(is->width, is, cb) - sizing_width(item) + offset_width(item);
    else
        value = max_content_width(item, depth + 1) + offset_width(item);
    if (is->max_width.unit != U_NONE && is->max_width.unit != U_AUTO) {
        int maximum = len_px(is->max_width, is, cb) - sizing_width(item) + offset_width(item);
        if (value > maximum) value = maximum;
    }
    return value > 0 ? value : 0;
}

static bool grid_rect_free(const unsigned char *occupied, int row, int col,
                           int rowspan, int colspan, int row_capacity)
{
    if (row < 0 || col < 0 || row + rowspan > row_capacity) return false;
    unsigned char mask = 0;
    for (int c = 0; c < colspan; ++c) mask |= (unsigned char)(1u << (col + c));
    for (int r = row; r < row + rowspan; ++r)
        if (occupied[r] & mask) return false;
    return true;
}

static void grid_mark_occupied(unsigned char *occupied, int row, int col,
                               int rowspan, int colspan, int row_capacity)
{
    unsigned char mask = 0;
    for (int c = 0; c < colspan; ++c) mask |= (unsigned char)(1u << (col + c));
    for (int r = row; r < row + rowspan && r < row_capacity; ++r)
        occupied[r] |= mask;
}

static int grid_layout(Layout *layout, Box *box, int width, int depth)
{
    Style *s = box->style;
    Box *items[FLEX_ITEMS_MAX];
    int count = 0;
    for (Box *child = box->first; child && count < FLEX_ITEMS_MAX; child = child->next) {
        if ((child->kind == BOX_ELEMENT || child->kind == BOX_ANONYMOUS) &&
            (child->style->position == POS_ABSOLUTE || child->style->position == POS_FIXED))
            continue;
        if (child->kind == BOX_SPACE) continue;
        items[count++] = child;
    }
    if (!count) { box->height = 0; return 0; }
    GridArea areas[GRID_AREAS_MAX];
    int area_count = 0, area_cols = 0;
    if (s->grid_areas)
        area_count = parse_grid_areas(s->grid_areas, &area_cols, areas, GRID_AREAS_MAX);
    int col_count = s->grid_column_count > 0 ? s->grid_column_count : area_cols;
    for (int i = 0; i < count; ++i) {
        Style *is = items[i]->style;
        int cspan = is->grid_column_span > 0 ? is->grid_column_span : 1;
        if (is->grid_area_name) {
            for (int a = 0; a < area_count; ++a)
                if (!strcmp(areas[a].name, is->grid_area_name)) {
                    cspan = areas[a].col_end - areas[a].col_start;
                    break;
                }
        }
        if (is->grid_column_start > 0) {
            int need = is->grid_column_start - 1 + cspan;
            if (need > col_count) col_count = need;
        }
    }
    if (col_count < 1) col_count = 1;
    if (col_count > GRID_TRACKS_MAX) col_count = GRID_TRACKS_MAX;
    Len column_tracks[GRID_TRACKS_MAX];
    for (int c = 0; c < GRID_TRACKS_MAX; ++c) column_tracks[c] = (Len){1, U_FR};
    if (s->grid_column_count > 0)
        for (int c = 0; c < s->grid_column_count && c < GRID_TRACKS_MAX; ++c)
            column_tracks[c] = s->grid_columns[c];
    int item_row[FLEX_ITEMS_MAX] = {0}, item_col[FLEX_ITEMS_MAX] = {0};
    int item_row_span[FLEX_ITEMS_MAX] = {1}, item_col_span[FLEX_ITEMS_MAX] = {1};
    unsigned char occupied[FLEX_ITEMS_MAX] = {0};
    int row_count = s->grid_row_count;
    for (int i = 0; i < count; ++i) {
        Box *item = items[i];
        Style *is = item->style;
        int col_start = is->grid_column_start, row_start = is->grid_row_start;
        int cspan = is->grid_column_span > 0 ? is->grid_column_span : 1;
        int rspan = is->grid_row_span > 0 ? is->grid_row_span : 1;
        if (is->grid_area_name) {
            for (int a = 0; a < area_count; ++a)
                if (!strcmp(areas[a].name, is->grid_area_name)) {
                    col_start = areas[a].col_start + 1;
                    row_start = areas[a].row_start + 1;
                    cspan = areas[a].col_end - areas[a].col_start;
                    rspan = areas[a].row_end - areas[a].row_start;
                    break;
                }
        }
        if (cspan < 1) cspan = 1;
        if (cspan > col_count) cspan = col_count;
        if (rspan < 1) rspan = 1;
        if (rspan > FLEX_ITEMS_MAX) rspan = FLEX_ITEMS_MAX;
        int col = col_start > 0 ? col_start - 1 : -1;
        if (col >= col_count) col = col_count - 1;
        if (col >= 0 && col + cspan > col_count) cspan = col_count - col;
        int row = row_start > 0 ? row_start - 1 : -1;
        if (row >= FLEX_ITEMS_MAX) row = FLEX_ITEMS_MAX - 1;
        bool placed = false;
        if (col >= 0 && row >= 0) {
            if (row + rspan > FLEX_ITEMS_MAX) rspan = FLEX_ITEMS_MAX - row;
            placed = true;
        } else if (col >= 0) {
            for (int r = 0; r + rspan <= FLEX_ITEMS_MAX; ++r)
                if (grid_rect_free(occupied, r, col, rspan, cspan, FLEX_ITEMS_MAX)) {
                    row = r; placed = true; break;
                }
        } else if (row >= 0) {
            for (int c = 0; c + cspan <= col_count; ++c)
                if (grid_rect_free(occupied, row, c, rspan, cspan, FLEX_ITEMS_MAX)) {
                    col = c; placed = true; break;
                }
        } else {
            for (int r = 0; r + rspan <= FLEX_ITEMS_MAX && !placed; ++r)
                for (int c = 0; c + cspan <= col_count; ++c)
                    if (grid_rect_free(occupied, r, c, rspan, cspan, FLEX_ITEMS_MAX)) {
                        row = r; col = c; placed = true; break;
                    }
        }
        if (!placed) { row = 0; col = 0; }
        if (col < 0) col = 0;
        if (row < 0) row = 0;
        if (col + cspan > col_count) cspan = col_count - col;
        if (row + rspan > FLEX_ITEMS_MAX) rspan = FLEX_ITEMS_MAX - row;
        grid_mark_occupied(occupied, row, col, rspan, cspan, FLEX_ITEMS_MAX);
        item_row[i] = row; item_col[i] = col;
        item_row_span[i] = rspan; item_col_span[i] = cspan;
        if (row + rspan > row_count) row_count = row + rspan;
    }
    if (row_count < 1) row_count = 1;
    if (row_count > FLEX_ITEMS_MAX) row_count = FLEX_ITEMS_MAX;
    int gap_col = len_px(s->gap_column, s, width);
    int gap_row = len_px(s->gap_row, s, width);
    int intrinsic[GRID_TRACKS_MAX] = {0};
    for (int i = 0; i < count; ++i) {
        Box *item = items[i];
        int col = item_col[i], span = item_col_span[i];
        if (column_tracks[col].unit != U_AUTO && column_tracks[col].unit != U_NONE) continue;
        calc_outlines(item, width);
        int preferred = grid_item_intrinsic_width(item, width, depth);
        if (span == 1) {
            if (preferred > intrinsic[col]) intrinsic[col] = preferred;
        } else {
            int inner = preferred - gap_col * (span - 1);
            if (inner < 0) inner = 0;
            int share = (inner + span - 1) / span;
            for (int c = col; c < col + span && c < col_count; ++c)
                if (share > intrinsic[c]) intrinsic[c] = share;
        }
    }
    int columns[GRID_TRACKS_MAX] = {0};
    resolve_track_sizes(s, column_tracks, col_count, width, gap_col, intrinsic, columns);
    int item_outer_height[FLEX_ITEMS_MAX] = {0};
    for (int i = 0; i < count; ++i) {
        int col = item_col[i], span = item_col_span[i];
        int span_width = gap_col * (span - 1);
        for (int c = col; c < col + span; ++c) span_width += columns[c];
        layout_box(layout, items[i], 0, 0, span_width > 0 ? span_width : 1, depth + 1);
        item_outer_height[i] = outer_height(items[i]);
    }
    int row_heights[FLEX_ITEMS_MAX] = {0};
    for (int r = 0; r < row_count; ++r) {
        if (s->grid_row_count > r) {
            Len track = s->grid_rows[r];
            if (track.unit == U_PX || track.unit == U_EM) row_heights[r] = len_px(track, s, 0);
            else if (track.unit == U_PERCENT) row_heights[r] = len_px(track, s, box->height);
        }
    }
    for (int i = 0; i < count; ++i) {
        if (item_row_span[i] != 1) continue;
        int r = item_row[i];
        if (r < row_count && item_outer_height[i] > row_heights[r])
            row_heights[r] = item_outer_height[i];
    }
    for (int i = 0; i < count; ++i) {
        int span = item_row_span[i];
        if (span <= 1) continue;
        int row = item_row[i];
        int total = gap_row * (span - 1);
        for (int r = row; r < row + span && r < row_count; ++r) total += row_heights[r];
        int deficit = item_outer_height[i] - total;
        if (deficit <= 0) continue;
        int share = deficit / span;
        int remainder = deficit - share * span;
        for (int r = row; r < row + span && r < row_count; ++r) {
            row_heights[r] += share + (remainder > 0 ? remainder-- : 0);
        }
    }
    for (int i = 0; i < count; ++i) {
        Box *item = items[i];
        int row = item_row[i], col = item_col[i];
        int rowspan = item_row_span[i], colspan = item_col_span[i];
        int span_height = gap_row * (rowspan - 1);
        for (int r = row; r < row + rowspan && r < row_count; ++r) span_height += row_heights[r];
        if (item->style->height.unit == U_AUTO && outer_height(item) < span_height)
            item->height += span_height - outer_height(item);
        int x = 0;
        for (int c = 0; c < col; ++c) x += columns[c] + gap_col;
        int y = 0;
        for (int r = 0; r < row; ++r) y += row_heights[r] + gap_row;
        move_margin_box(item, box->x + x, box->y + y, depth + 1);
    }
    int total_height = 0;
    for (int r = 0; r < row_count; ++r)
        total_height += row_heights[r] + (r + 1 < row_count ? gap_row : 0);
    box->height = total_height;
    int used_width = 0;
    for (int c = 0; c < col_count; ++c)
        used_width += columns[c] + (c + 1 < col_count ? gap_col : 0);
    return used_width;
}

static void layout_positioned_children(Layout *layout, Box *box, int width, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    for (Box *child = box->first; child; child = child->next) {
        if (child->kind != BOX_ELEMENT && child->kind != BOX_ANONYMOUS) continue;
        Style *cs = child->style;
        if (cs->position != POS_ABSOLUTE && cs->position != POS_FIXED) continue;
        int cb_x = box->x, cb_y = box->y, cb_w = box->width > 0 ? box->width : width;
        int cb_h = box->height;
        if (cs->position == POS_FIXED) {
            cb_x = 0;
            cb_y = 0;
            cb_w = layout->width;
        }
        bool have_left = cs->left.unit != U_AUTO && cs->left.unit != U_NONE;
        bool have_right = cs->right.unit != U_AUTO && cs->right.unit != U_NONE;
        bool have_top = cs->top.unit != U_AUTO && cs->top.unit != U_NONE;
        bool have_bottom = cs->bottom.unit != U_AUTO && cs->bottom.unit != U_NONE;
        int x = cb_x + (have_left ? len_px(cs->left, cs, cb_w) : 0);
        int y = cb_y + (have_top ? len_px(cs->top, cs, cb_h) : 0);
        layout_box(layout, child, x, y, cb_w, depth + 1);
        if (have_right && !have_left) {
            int right = len_px(cs->right, cs, cb_w);
            int target = cb_x + cb_w - outer_width(child) - right;
            move_margin_box(child, target, child->y - offset_top(child), depth + 1);
        }
        if (have_bottom && !have_top) {
            int bottom = len_px(cs->bottom, cs, cb_h);
            int target = cb_y + cb_h - outer_height(child) - bottom;
            move_margin_box(child, child->x - offset_left(child), target, depth + 1);
        }
    }
}

/* ---- painting ----------------------------------------------------------- */

typedef struct {
    DRenderContext *renderer;
    int scroll_y;
    int band_height;
    /* Collecting text runs instead of painting. */
    DTextBox *runs;
    DRenderFont **run_fonts;
    size_t run_count, run_capacity;
    bool collecting;
} Painter;

static Rect border_box(const Box *b)
{
    return (Rect){b->x - b->padding[EDGE_LEFT] - b->border[EDGE_LEFT],
                  b->y - b->padding[EDGE_TOP] - b->border[EDGE_TOP],
                  b->width + b->padding[EDGE_LEFT] + b->padding[EDGE_RIGHT] + b->border[EDGE_LEFT] + b->border[EDGE_RIGHT],
                  b->height + b->padding[EDGE_TOP] + b->padding[EDGE_BOTTOM] + b->border[EDGE_TOP] + b->border[EDGE_BOTTOM]};
}

static DRenderRect on_surface(const Painter *p, Rect r)
{
    return (DRenderRect){r.x, r.y - p->scroll_y, r.width, r.height};
}

static void copy_utf8(char *destination, size_t capacity, const char *source)
{
    size_t length = strlen(source ? source : "");
    if (length > capacity - 1) {
        length = capacity - 1;
        while (length > 0 && ((unsigned char)source[length] & 0xC0) == 0x80) --length;
    }
    memcpy(destination, source ? source : "", length);
    destination[length] = '\0';
}

static const Box *run_block(const Box *box)
{
    for (const Box *up = box->parent; up; up = up->parent)
        if (up->block_id) return up;
    return NULL;
}

static void draw_text(Painter *p, const Box *owner, const char *text, const Style *style, Rect rect)
{
    if (p->collecting) {
        if (!text || !*text || rect.width <= 0 || rect.height <= 0 || p->run_count >= TEXT_RUNS_MAX) return;
        size_t previous_capacity = p->run_capacity;
        d_vec_reserve((void **)&p->runs, &p->run_capacity, p->run_count, sizeof(*p->runs), p->run_count + 1);
        if (p->run_capacity != previous_capacity)
            p->run_fonts = d_xrealloc(p->run_fonts, p->run_capacity * sizeof(*p->run_fonts));
        p->run_fonts[p->run_count] = style->font;
        DTextBox *run = &p->runs[p->run_count++];
        memset(run, 0, sizeof(*run));
        run->x = rect.x;
        run->y = rect.y;
        run->width = rect.width;
        run->height = rect.height;
        copy_utf8(run->text, sizeof(run->text), text);
        const Box *block = run_block(owner);
        if (block) {
            run->block = (unsigned)block->block_id;
            copy_utf8(run->block_tag, sizeof(run->block_tag), block->tag);
        }
        return;
    }
    if (rect.y + rect.height < p->scroll_y || rect.y > p->scroll_y + p->band_height) return;
    d_render_draw_text(p->renderer, text, style->font, style->color, on_surface(p, rect));
}

static void draw_background(Layout *layout, Painter *p, const Box *box, Rect rect)
{
    const Style *s = box->style;
    if (p->collecting) return;
    if (rect.y > p->scroll_y + p->band_height || rect.y + rect.height < p->scroll_y) return;
    if (s->background.alpha) d_render_fill(p->renderer, on_surface(p, rect), s->background);
    if (s->background_image) {
        const DImage *image = image_for(layout, s->background_image);
        if (image) {
            int w = s->background_size[0].unit == U_AUTO ? image->width
                    : len_px(s->background_size[0], s, rect.width);
            int h = s->background_size[1].unit == U_AUTO
                    ? (s->background_size[0].unit == U_AUTO ? image->height : image->height * w / image->width)
                    : len_px(s->background_size[1], s, rect.height);
            d_render_set_clip(p->renderer, on_surface(p, rect));
            d_render_draw_image(p->renderer, on_surface(p, (Rect){rect.x, rect.y, w, h}),
                                image->pixels, image->width, image->height);
            d_render_del_clip(p->renderer);
        }
    }
}

static void draw_borders(const Painter *p, const Box *box, Rect r)
{
    if (p->collecting) return;
    const Style *s = box->style;
    const int *b = box->border;
    if (b[EDGE_TOP]) d_render_fill(p->renderer, on_surface(p, (Rect){r.x, r.y, r.width, b[EDGE_TOP]}), s->border_color[EDGE_TOP]);
    if (b[EDGE_BOTTOM]) d_render_fill(p->renderer, on_surface(p, (Rect){r.x, r.y + r.height - b[EDGE_BOTTOM], r.width, b[EDGE_BOTTOM]}), s->border_color[EDGE_BOTTOM]);
    if (b[EDGE_LEFT]) d_render_fill(p->renderer, on_surface(p, (Rect){r.x, r.y, b[EDGE_LEFT], r.height}), s->border_color[EDGE_LEFT]);
    if (b[EDGE_RIGHT]) d_render_fill(p->renderer, on_surface(p, (Rect){r.x + r.width - b[EDGE_RIGHT], r.y, b[EDGE_RIGHT], r.height}), s->border_color[EDGE_RIGHT]);
}

static void draw_marker(Painter *p, const Box *box)
{
    const Style *s = box->style;
    if (s->list_style == LIST_NONE) return;
    int size = s->font_size;
    if (s->list_style == LIST_DECIMAL) {
        char text[24];
        snprintf(text, sizeof(text), "%d.", box->list_index);
        int space = d_render_text_width(s->font, " ");
        int tw = d_render_text_width(s->font, text);
        Rect rect = {box->x - space * 2 + space - tw, box->y, tw, s->line_height};
        draw_text(p, box, text, s, rect);
        return;
    }
    if (p->collecting) return;
    int marker = size - size * 2 / 3;
    Rect rect = {box->x - size, box->y + s->line_height / 2 - marker / 2, marker, marker};
    d_render_draw_marker(p->renderer, on_surface(p, rect), s->color, false, -1);
}

static int sticky_offset_y(const Painter *p, const Box *box)
{
    if (p->collecting || box->style->position != POS_STICKY) return 0;
    const Style *s = box->style;
    bool have_top = s->top.unit != U_AUTO && s->top.unit != U_NONE;
    bool have_bottom = s->bottom.unit != U_AUTO && s->bottom.unit != U_NONE;
    if (!have_top && !have_bottom) return 0;
    int normal_top = box->y - offset_top(box);
    int height = outer_height(box);
    int delta = 0;
    if (have_top) {
        int desired = p->scroll_y + len_px(s->top, s, p->band_height);
        if (normal_top < desired) delta = desired - normal_top;
    }
    if (have_bottom) {
        int desired_bottom = p->scroll_y + p->band_height - len_px(s->bottom, s, p->band_height);
        if (normal_top + height > desired_bottom) {
            int d = desired_bottom - (normal_top + height);
            if (!have_top || d < delta) delta = d;
        }
    }
    if (box->parent) {
        int parent_top = box->parent->y;
        int parent_bottom = box->parent->y + box->parent->height;
        int min_delta = parent_top - normal_top;
        int max_delta = parent_bottom - (normal_top + height);
        if (max_delta < min_delta) max_delta = min_delta;
        if (delta < min_delta) delta = min_delta;
        if (delta > max_delta) delta = max_delta;
    }
    return delta;
}

static bool box_creates_stacking_context(const Box *box)
{
    if (!box || !box->style) return false;
    if (!box->parent) return true;
    if (box->style->position != POS_STATIC) return true;
    if (box->style->z_index_set && box->parent->style &&
        (box->parent->style->display == DISPLAY_FLEX ||
         box->parent->style->display == DISPLAY_GRID))
        return true;
    return false;
}

static void paint_box_self(Layout *layout, Painter *p, const Box *box)
{
    if (box->kind == BOX_WORD || box->kind == BOX_SPACE) {
        if (!box->skip && box->style->visible)
            draw_text(p, box, box->text, box->style,
                      (Rect){box->x, box->y, box->width, box->height});
        return;
    }
    if (box->kind == BOX_BREAK) return;
    if (!box->style->visible) return;
    bool inline_element = box->kind == BOX_ELEMENT && box->style->display == DISPLAY_INLINE;
    if (inline_element) {
        for (int i = 0; i < box->fragment_count; ++i)
            draw_background(layout, p, box, box->fragments[i]);
    } else {
        Rect r = border_box(box);
        draw_background(layout, p, box, r);
        draw_borders(p, box, r);
        if (box->style->display == DISPLAY_LIST_ITEM) draw_marker(p, box);
        if (box->image && !p->collecting &&
            !(box->y > p->scroll_y + p->band_height || box->y + box->height < p->scroll_y))
            d_render_draw_image(p->renderer,
                                on_surface(p, (Rect){box->x, box->y, box->width, box->height}),
                                box->image->pixels, box->image->width, box->image->height);
    }
}

static bool box_clip_rect(const Box *box, const Painter *p, Rect *inner)
{
    if (!box || p->collecting || !box->style->overflow_hidden) return false;
    if (box->kind == BOX_ELEMENT && box->style->display == DISPLAY_INLINE) return false;
    Rect r = border_box(box);
    *inner = (Rect){r.x + box->border[EDGE_LEFT], r.y + box->border[EDGE_TOP],
                    r.width - box->border[EDGE_LEFT] - box->border[EDGE_RIGHT],
                    r.height - box->border[EDGE_TOP] - box->border[EDGE_BOTTOM]};
    return true;
}

typedef struct {
    const Box *box;
    int z;
    size_t order;
} StackItem;

static void collect_stacking_items(const Box *box, StackItem **items, size_t *count,
                                   size_t *capacity, size_t *order, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    for (const Box *child = box->first; child; child = child->next) {
        if (box_creates_stacking_context(child)) {
            d_vec_reserve((void **)items, capacity, *count, sizeof(**items), *count + 1);
            (*items)[*count] = (StackItem){child,
                child->style->z_index_set ? child->style->z_index : 0, (*order)++};
            ++*count;
        } else {
            collect_stacking_items(child, items, count, capacity, order, depth + 1);
        }
    }
}

static int compare_stack_items(const void *a, const void *b)
{
    const StackItem *x = a, *y = b;
    if (x->z != y->z) return x->z < y->z ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

static bool stack_item_contains(const StackItem *items, size_t count, const Box *box)
{
    for (size_t i = 0; i < count; ++i)
        if (items[i].box == box) return true;
    return false;
}

static void paint_box(Layout *layout, Painter *p, const Box *box, int depth);

static void paint_in_flow(Layout *layout, Painter *p, const Box *box,
                          const StackItem *items, size_t item_count, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    if (box_creates_stacking_context(box) ||
        stack_item_contains(items, item_count, box))
        return;
    paint_box_self(layout, p, box);
    if (box->kind == BOX_WORD || box->kind == BOX_SPACE || box->kind == BOX_BREAK) return;
    Rect clip_rect;
    bool clip = box_clip_rect(box, p, &clip_rect);
    if (clip) d_render_set_clip(p->renderer, on_surface(p, clip_rect));
    for (const Box *child = box->first; child; child = child->next)
        paint_in_flow(layout, p, child, items, item_count, depth + 1);
    if (clip) d_render_del_clip(p->renderer);
}

static void paint_stacking_context(Layout *layout, Painter *p, const Box *context, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    paint_box_self(layout, p, context);
    Rect clip_rect;
    bool clip = box_clip_rect(context, p, &clip_rect);
    if (clip) d_render_set_clip(p->renderer, on_surface(p, clip_rect));
    StackItem *items = NULL;
    size_t count = 0, capacity = 0, order = 0;
    collect_stacking_items(context, &items, &count, &capacity, &order, depth + 1);
    qsort(items, count, sizeof(*items), compare_stack_items);
    size_t negative_end = 0;
    while (negative_end < count && items[negative_end].z < 0) ++negative_end;
    for (size_t i = 0; i < negative_end; ++i)
        paint_box(layout, p, items[i].box, depth + 1);
    for (const Box *child = context->first; child; child = child->next)
        paint_in_flow(layout, p, child, items, count, depth + 1);
    for (size_t i = negative_end; i < count; ++i)
        paint_box(layout, p, items[i].box, depth + 1);
    free(items);
    if (clip) d_render_del_clip(p->renderer);
}

static void paint_box(Layout *layout, Painter *p, const Box *box, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    int sticky_dy = 0;
    if (box->kind == BOX_ELEMENT) {
        sticky_dy = sticky_offset_y(p, box);
        if (sticky_dy) move_box((Box *)box, 0, sticky_dy, 0);
    }
    if (box_creates_stacking_context(box))
        paint_stacking_context(layout, p, box, depth);
    else
        paint_in_flow(layout, p, box, NULL, 0, depth);
    if (sticky_dy) move_box((Box *)box, 0, -sticky_dy, 0);
}

/* Block boxes in document order, numbered from 1: the identity a text run
   carries so a selection can tell one paragraph from the next. */
static void number_blocks(Box *box, int *next, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    if (box->kind == BOX_ELEMENT && (box->style->display == DISPLAY_BLOCK ||
                                     box->style->display == DISPLAY_LIST_ITEM ||
                                     box->style->display == DISPLAY_TABLE)) {
        Rect r = border_box(box);
        if (r.width > 0 && r.height > 0) box->block_id = ++*next;
    }
    for (Box *child = box->first; child; child = child->next) number_blocks(child, next, depth + 1);
}

#ifdef DISTILL_LAYOUT_DEFECT
/* Negative control for the M4 parity gate: move the entire laid-out tree down
   one pixel. It is deliberately a layout defect, not a painter defect, and
   the bounded walk keeps the portability rule true in the test build too. */
static void break_layout(Box *box, int depth)
{
    if (!box || depth >= LAYOUT_DEPTH_MAX) return;
    ++box->y;
    for (int i = 0; i < box->fragment_count; ++i) ++box->fragments[i].y;
    for (Box *child = box->first; child; child = child->next) break_layout(child, depth + 1);
}
#endif

static void debug_boxes(const Box *box, int depth)
{
    if (depth > 30) return;
    if (box->kind == BOX_ELEMENT || box->kind == BOX_ANONYMOUS)
        fprintf(stderr, "%*s%s d%d x%d y%d w%d h%d m%d,%d,%d,%d p%d,%d b%d,%d\n", depth * 2, "",
                box->kind == BOX_ANONYMOUS ? "(anon)" : box->tag, box->style->display, box->x, box->y,
                box->width, box->height, box->margin[0], box->margin[1], box->margin[2], box->margin[3],
                box->padding[0], box->padding[2], box->border[0], box->border[2]);
    for (const Box *child = box->first; child; child = child->next) debug_boxes(child, depth + 1);
}

/* ---- the page ----------------------------------------------------------- */

struct DPage {
    Layout layout;
    DRenderContext *renderer;
    int width, surface_height;
    Painter runs;
    bool runs_collected;
};

static void free_images(Layout *layout)
{
    for (size_t i = 0; i < layout->image_count; ++i) {
        if (layout->images[i].ok) d_image_free(&layout->images[i].image);
        free(layout->images[i].path);
    }
    free(layout->images);
}

static void free_fragments(Box *box, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX + 2) return;
    free(box->fragments);
    for (Box *child = box->first; child; child = child->next) free_fragments(child, depth + 1);
}

static void collect_style_text(Sheet *sheet, Arena *arena, lxb_dom_node_t *node, int depth)
{
    if (depth > LAYOUT_DEPTH_MAX) return;
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        lxb_dom_element_t *element = lxb_dom_interface_element(child);
        if (!d_casecmp(element_tag(element), "style")) {
            size_t length = 0;
            lxb_char_t *text = lxb_dom_node_text_content(child, &length);
            if (text) {
                char *css = arena_strndup(arena, (const char *)text, length);
                lxb_dom_document_destroy_text(child->owner_document, text);
                parse_css(arena, sheet, css);
            }
        } else {
            collect_style_text(sheet, arena, child, depth + 1);
        }
    }
}

DPage *d_page_create(const char *html, int width, int surface_height, const char *font_dir)
{
    return d_page_create_scaled(html, width, surface_height, font_dir, 1.0f);
}

DPage *d_page_create_scaled(const char *html, int width, int surface_height,
                            const char *font_dir, float scale)
{
    if (!html || width <= 0 || surface_height <= 0) return NULL;
    DPage *page = d_xcalloc(1, sizeof(*page));
    page->renderer = d_render_create(width, surface_height, font_dir);
    if (!page->renderer) { free(page); return NULL; }
    page->width = width;
    page->surface_height = surface_height;
    Layout *layout = &page->layout;
    layout->width = width;
    layout->cascade.renderer = page->renderer;
    layout->cascade.viewport_width = width;
    layout->document = lxb_html_document_create();
    if (!layout->document ||
        lxb_html_document_parse(layout->document, (const lxb_char_t *)html, strlen(html)) != LXB_STATUS_OK) {
        d_page_destroy(page);
        return NULL;
    }
    parse_css(&layout->cascade.arena, &layout->cascade.sheet, DEFAULT_CSS);
    lxb_dom_node_t *document_node = lxb_dom_interface_node(layout->document);
    collect_style_text(&layout->cascade.sheet, &layout->cascade.arena, document_node, 0);
    lxb_dom_element_t *root_element = lxb_dom_document_element(lxb_dom_interface_document(layout->document));
    if (!root_element) { d_page_destroy(page); return NULL; }
    Style *initial = arena_alloc(&layout->cascade.arena, sizeof(*initial));
    initial->display = DISPLAY_BLOCK;
    initial->visible = true;
    initial->scale = scale;
    initial->font_size = scale_px(DEFAULT_FONT_SIZE, scale);
    initial->font_weight = 400;
    initial->font_family = DEFAULT_FONT_FAMILY;
    initial->color = (DRenderColor){0, 0, 0, 255};
    initial->line_height_css = LEN_NONE;
    initial->border_spacing = scale_px(2, scale);
    Box holder = {0};
    holder.style = initial;
    build_element(layout, &holder, root_element, 0);
    layout->root = holder.first;
    if (!layout->root) { d_page_destroy(page); return NULL; }
    layout->root->parent = NULL;
    prepare_tree(layout, layout->root, 0);
    layout_box(layout, layout->root, 0, 0, width, 0);
#ifdef DISTILL_LAYOUT_DEFECT
    break_layout(layout->root, 0);
#endif
    layout->content_height = outer_height(layout->root);
    if (getenv("DISTILL_LAYOUT_DEBUG")) debug_boxes(layout->root, 0);
    int next = 0;
    number_blocks(layout->root, &next, 0);
    return page;
}

void d_page_destroy(DPage *page)
{
    if (!page) return;
    if (page->layout.root) free_fragments(page->layout.root, 0);
    free(page->runs.runs);
    free(page->runs.run_fonts);
    free_images(&page->layout);
    free(page->layout.cascade.sheet.rules);
    free(page->layout.cascade.sheet.variables);
    for (size_t i = 0; i < page->layout.cascade.font_count; ++i)
        d_render_font_destroy(page->layout.cascade.fonts[i].font);
    free(page->layout.cascade.fonts);
    arena_free(&page->layout.cascade.arena);
    if (page->layout.document) lxb_html_document_destroy(page->layout.document);
    d_render_destroy(page->renderer);
    free(page);
}

int d_page_height(const DPage *page)
{
    return page ? page->layout.content_height : 0;
}

int d_page_paint(DPage *page, int scroll_y)
{
    if (!page || !page->layout.root) return 0;
    if (scroll_y < 0) scroll_y = 0;
    d_render_clear(page->renderer);
    Painter painter = {.renderer = page->renderer, .scroll_y = scroll_y, .band_height = page->surface_height};
    paint_box(&page->layout, &painter, page->layout.root, 0);
    return 1;
}

bool d_page_pixels(DPage *page, DRenderPixels *pixels)
{
    return page && d_render_pixels(page->renderer, pixels);
}

DRenderContext *d_page_context(DPage *page)
{
    return page ? page->renderer : NULL;
}

static int anchor_y(const Box *box, const char *id, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return -1;
    if (box->kind == BOX_ELEMENT && box->element) {
        const char *own = element_attr(box->element, "id");
        if (own && !strcmp(own, id))
            return box->style->display == DISPLAY_INLINE && box->fragment_count
                 ? box->fragments[0].y : border_box(box).y;
    }
    for (const Box *child = box->first; child; child = child->next) {
        int y = anchor_y(child, id, depth + 1);
        if (y >= 0) return y;
    }
    return -1;
}

int d_page_anchor_y(const DPage *page, const char *id)
{
    if (!page || !page->layout.root || !id || !*id) return -1;
    return anchor_y(page->layout.root, id, 0);
}

static void collect_runs(DPage *page)
{
    if (page->runs_collected || !page->layout.root) return;
    page->runs_collected = true;
    page->runs = (Painter){.renderer = page->renderer, .band_height = page->layout.content_height,
                           .collecting = true};
    paint_box(&page->layout, &page->runs, page->layout.root, 0);
}

size_t d_page_text_runs(DPage *page, const DTextBox **boxes)
{
    *boxes = NULL;
    if (!page) return 0;
    collect_runs(page);
    *boxes = page->runs.runs;
    return page->runs.run_count;
}

size_t d_page_text_boxes(DPage *page, DTextBox *boxes, size_t capacity)
{
    const DTextBox *runs;
    size_t count = d_page_text_runs(page, &runs);
    size_t copied = count < capacity ? count : capacity;
    if (boxes && copied) memcpy(boxes, runs, copied * sizeof(*boxes));
    return count;
}

size_t d_page_text_offset_at(DPage *page, size_t index, int x)
{
    if (!page) return 0;
    collect_runs(page);
    if (index >= page->runs.run_count) return 0;
    return d_render_text_offset_at(page->runs.run_fonts[index], page->runs.runs[index].text, x);
}

int d_page_text_x_at(DPage *page, size_t index, size_t offset)
{
    if (!page) return 0;
    collect_runs(page);
    if (index >= page->runs.run_count) return 0;
    return d_render_text_x_at(page->runs.run_fonts[index], page->runs.runs[index].text, offset);
}

int d_text_point_compare(DTextPoint a, DTextPoint b)
{
    if (a.run != b.run) return a.run < b.run ? -1 : 1;
    if (a.offset != b.offset) return a.offset < b.offset ? -1 : 1;
    return 0;
}

static unsigned char find_fold(unsigned char value)
{
    return value >= 'A' && value <= 'Z' ? (unsigned char)(value + ('a' - 'A')) : value;
}

static bool find_match_at(const char *text, const char *query, size_t query_length)
{
    for (size_t i = 0; i < query_length; ++i) {
        if (!text[i] || find_fold((unsigned char)text[i]) != find_fold((unsigned char)query[i]))
            return false;
    }
    return true;
}

size_t d_text_find_matches(const DTextBox *boxes, size_t count, const char *query,
                           DTextMatch *matches, size_t capacity)
{
    if (!boxes || !query || !*query) return 0;
    size_t query_length = strlen(query), found = 0;
    for (size_t run = 0; run < count; ++run) {
        const char *text = boxes[run].text;
        size_t length = strlen(text);
        for (size_t at = 0; at + query_length <= length;) {
            if (((unsigned char)text[at] & 0xc0) != 0x80 &&
                find_match_at(text + at, query, query_length)) {
                if (matches && found < capacity)
                    matches[found] = (DTextMatch){run, at, at + query_length};
                ++found;
                at += query_length;
            } else {
                ++at;
                while (at < length && ((unsigned char)text[at] & 0xc0) == 0x80) ++at;
            }
        }
    }
    return found;
}

size_t d_text_nearest_run(const DTextBox *boxes, size_t count, double x, double y)
{
    size_t best = 0;
    double best_y = HUGE_VAL, best_x = HUGE_VAL;
    for (size_t i = 0; i < count; ++i) {
        const DTextBox *box = &boxes[i];
        double right = (double)box->x + box->width, bottom = (double)box->y + box->height;
        double dy = y < box->y ? box->y - y : y > bottom ? y - bottom : 0;
        double dx = x < box->x ? box->x - x : x > right ? x - right : 0;
        if (dy < best_y || (dy == best_y && dx < best_x)) {
            best = i;
            best_y = dy;
            best_x = dx;
        }
    }
    return best;
}

static bool word_character(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c >= 0x80 || c == '\'' || c == '_';
}

void d_text_word_range(const DTextBox *boxes, DTextPoint point, DTextPoint *start, DTextPoint *end)
{
    const char *text = boxes[point.run].text;
    size_t length = strlen(text);
    size_t from = point.offset < length ? point.offset : length, to = from;
    while (from && word_character((unsigned char)text[from - 1])) --from;
    while (to < length && word_character((unsigned char)text[to])) ++to;
    if (from == to) { from = 0; to = length; }
    *start = (DTextPoint){point.run, from};
    *end = (DTextPoint){point.run, to};
}

void d_text_block_range(const DTextBox *boxes, size_t count, DTextPoint point,
                        DTextPoint *start, DTextPoint *end)
{
    unsigned int block = boxes[point.run].block;
    size_t first = point.run, last = point.run;
    while (first && boxes[first - 1].block == block) --first;
    while (last + 1 < count && boxes[last + 1].block == block) ++last;
    *start = (DTextPoint){first, 0};
    *end = (DTextPoint){last, strlen(boxes[last].text)};
}

char *d_text_selection_copy(const DTextBox *boxes, size_t count, DTextPoint a, DTextPoint b)
{
    int order = d_text_point_compare(a, b);
    if (!order) return d_strdup("");
    DTextPoint start = order < 0 ? a : b, end = order < 0 ? b : a;
    if (end.run >= count) return d_strdup("");
    DBuffer out = {0};
    for (size_t i = start.run; i <= end.run; ++i) {
        const DTextBox *box = &boxes[i];
        size_t length = strlen(box->text);
        size_t from = i == start.run ? start.offset : 0;
        size_t to = i == end.run ? end.offset : length;
        if (from > length) from = length;
        if (to > length) to = length;
        if (i > start.run) {
            /* Join soft wraps and keep paragraph and list-item breaks. */
            const DTextBox *previous = &boxes[i - 1];
            bool spaced = out.length && out.data[out.length - 1] == ' ';
            if (box->block != previous->block)
                dbuf_puts(&out, strcmp(box->block_tag, "li") == 0 ? "\n" : "\n\n");
            else if (!spaced && (box->y != previous->y || box->x > previous->x + previous->width))
                dbuf_append(&out, " ", 1);
        }
        if (to > from) dbuf_append(&out, box->text + from, to - from);
    }
    return dbuf_take(&out);
}

/* ---- what the shells ask of a laid-out page ----------------------------- */

static void copy_field(char *destination, size_t capacity, const char *value)
{
    snprintf(destination, capacity, "%s", value ? value : "");
}

static bool is_control(const char *tag)
{
    return !strcmp(tag, "input") || !strcmp(tag, "button") || !strcmp(tag, "select") || !strcmp(tag, "textarea");
}

/* The text of an element: every text node below it. */
static void element_text(lxb_dom_node_t *node, char *out, size_t capacity)
{
    size_t length = 0;
    lxb_char_t *text = lxb_dom_node_text_content(node, &length);
    copy_field(out, capacity, text ? (const char *)text : "");
    if (text) lxb_dom_document_destroy_text(node->owner_document, text);
}

static void append_piece(char *out, size_t capacity, size_t *used, const char *text)
{
    for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; ++p) {
        if (*used + 1 >= capacity) return;
        out[(*used)++] = (*p == 0x1e || *p == 0x1f) ? ' ' : (char)*p;
    }
    out[*used] = '\0';
}

static void append_separator(char *out, size_t capacity, size_t *used, char separator)
{
    if (*used + 1 >= capacity) return;
    out[(*used)++] = separator;
    out[*used] = '\0';
}

static void select_options(lxb_dom_node_t *node, DFormBox *box, size_t *used, int depth)
{
    if (depth > LAYOUT_DEPTH_MAX) return;
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next) {
        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        lxb_dom_element_t *element = lxb_dom_interface_element(child);
        if (!d_casecmp(element_tag(element), "option")) {
            char label[512];
            element_text(child, label, sizeof(label));
            const char *raw = element_attr(element, "value");
            const char *value = raw && *raw ? raw : label;
            const char *flag = element_attr(element, "data-distill-selected");
            bool selected = flag && !strcmp(flag, "1");
            if (selected || !*box->value) copy_field(box->value, sizeof(box->value), value);
            append_piece(box->options, sizeof(box->options), used, value);
            append_separator(box->options, sizeof(box->options), used, '\x1f');
            append_piece(box->options, sizeof(box->options), used, label);
            append_separator(box->options, sizeof(box->options), used, '\x1f');
            append_piece(box->options, sizeof(box->options), used, selected ? "1" : "0");
            append_separator(box->options, sizeof(box->options), used, '\x1e');
        }
        select_options(child, box, used, depth + 1);
    }
}

static bool flag_set(lxb_dom_element_t *element, const char *name)
{
    const char *value = element_attr(element, name);
    return value && !strcmp(value, "1");
}

typedef struct {
    DFormBox *boxes;
    size_t count, capacity;
    unsigned next_form;
} FormCollect;

static void collect_forms(const Box *box, bool in_form, unsigned form, const char *action,
                          const char *method, const char *enctype, FormCollect *out, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX || box->kind != BOX_ELEMENT) {
        if (box->kind == BOX_ANONYMOUS)
            for (const Box *child = box->first; child; child = child->next)
                collect_forms(child, in_form, form, action, method, enctype, out, depth + 1);
        return;
    }
    lxb_dom_element_t *element = box->element;
    if (!strcmp(box->tag, "form")) {
        in_form = true;
        form = out->next_form++;
        action = element_attr(element, "action");
        method = element_attr(element, "method");
        if (!method) method = "get";
        enctype = element_attr(element, "enctype");
        if (!enctype || !*enctype) enctype = "application/x-www-form-urlencoded";
    }
    const char *standalone_action = is_control(box->tag)
                                        ? element_attr(element, "data-distill-action") : NULL;
    bool action_control = standalone_action && *standalone_action;
    if ((in_form || action_control) && is_control(box->tag)) {
        if (out->count < out->capacity) {
            DFormBox *f = &out->boxes[out->count];
            memset(f, 0, sizeof(*f));
            f->x = box->x;
            f->y = box->y;
            f->width = box->width;
            f->height = box->height;
            f->form_index = form;
            f->in_form = in_form;
            copy_field(f->node, sizeof(f->node), element_attr(element, "data-distill-node"));
            copy_field(f->action_kind, sizeof(f->action_kind), standalone_action ? standalone_action : "");
            copy_field(f->tag, sizeof(f->tag), box->tag);
            const char *distill_type = element_attr(element, "data-distill-type");
            const char *type = element_attr(element, "type");
            copy_field(f->type, sizeof(f->type), distill_type && *distill_type ? distill_type : type ? type : "text");
            copy_field(f->id, sizeof(f->id), element_attr(element, "id"));
            copy_field(f->name, sizeof(f->name), element_attr(element, "name"));
            copy_field(f->value, sizeof(f->value), element_attr(element, "value"));
            copy_field(f->placeholder, sizeof(f->placeholder), element_attr(element, "placeholder"));
            f->checked = flag_set(element, "data-distill-checked");
            f->disabled = flag_set(element, "data-distill-disabled");
            f->required = flag_set(element, "data-distill-required");
            if (!strcmp(box->tag, "textarea")) element_text(lxb_dom_interface_node(element), f->value, sizeof(f->value));
            if (!strcmp(box->tag, "select")) {
                size_t used = 0;
                select_options(lxb_dom_interface_node(element), f, &used, 0);
            }
            if (!strcmp(box->tag, "button"))
                element_text(lxb_dom_interface_node(element), f->caption, sizeof(f->caption));
            const char *control_action = element_attr(element, "formaction");
            const char *control_method = element_attr(element, "formmethod");
            const char *control_enctype = element_attr(element, "formenctype");
            if (!control_action || !*control_action) control_action = action;
            if (!control_method || !*control_method) control_method = method ? method : "get";
            if (!control_enctype || !*control_enctype) control_enctype = enctype;
            copy_field(f->action, sizeof(f->action), control_action);
            copy_field(f->method, sizeof(f->method), control_method);
            copy_field(f->enctype, sizeof(f->enctype), control_enctype);
        }
        ++out->count;
    }
    for (const Box *child = box->first; child; child = child->next)
        collect_forms(child, in_form, form, action, method, enctype, out, depth + 1);
}

size_t d_page_form_boxes(const DPage *page, DFormBox *boxes, size_t capacity)
{
    if (!page || !page->layout.root) return 0;
    FormCollect collect = {boxes, 0, boxes ? capacity : 0, 0};
    collect_forms(page->layout.root, false, 0, "", "get",
                  "application/x-www-form-urlencoded", &collect, 0);
    return collect.count;
}

typedef struct {
    DLinkBox *boxes;
    size_t count, capacity;
} LinkCollect;

static void collect_links(const Box *box, LinkCollect *out, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return;
    if (box->kind == BOX_ELEMENT && !strcmp(box->tag, "a")) {
        const char *href = element_attr(box->element, "href");
        /* An inline link has no box of its own, only one per line it spans:
           report what they cover together. */
        Rect r = {box->x, box->y, box->width, box->height};
        if (box->style->display == DISPLAY_INLINE && box->fragment_count) {
            int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
            for (int i = 0; i < box->fragment_count; ++i) {
                Rect f = box->fragments[i];
                if (f.width <= 0 || f.height <= 0) continue;
                if (f.x < x0) x0 = f.x;
                if (f.y < y0) y0 = f.y;
                if (f.x + f.width > x1) x1 = f.x + f.width;
                if (f.y + f.height > y1) y1 = f.y + f.height;
            }
            if (x1 > x0 && y1 > y0) r = (Rect){x0, y0, x1 - x0, y1 - y0};
        }
        if (href && *href && r.width > 0 && r.height > 0) {
            if (out->count < out->capacity) {
                DLinkBox *l = &out->boxes[out->count];
                memset(l, 0, sizeof(*l));
                *l = (DLinkBox){.x = r.x, .y = r.y, .width = r.width, .height = r.height};
                copy_field(l->href, sizeof(l->href), href);
                copy_field(l->title, sizeof(l->title), element_attr(box->element, "title"));
            }
            ++out->count;
        }
    }
    for (const Box *child = box->first; child; child = child->next) collect_links(child, out, depth + 1);
}

size_t d_page_link_boxes(const DPage *page, DLinkBox *boxes, size_t capacity)
{
    if (!page || !page->layout.root) return 0;
    LinkCollect collect = {boxes, 0, boxes ? capacity : 0};
    collect_links(page->layout.root, &collect, 0);
    return collect.count;
}

static bool rect_holds(Rect r, int x, int y)
{
    return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

/* The innermost box under a point: text and atomic boxes by their own
   rectangles, inline elements by their boxes on each line. */
static const Box *box_at(const Box *box, int x, int y, int depth)
{
    if (depth >= LAYOUT_DEPTH_MAX) return NULL;
    const Box *found = NULL;
    for (const Box *child = box->first; child; child = child->next) {
        const Box *inner = box_at(child, x, y, depth + 1);
        if (inner) found = inner;
    }
    if (found) return found;
    if (box->kind == BOX_WORD || box->kind == BOX_SPACE) {
        if (!box->skip && rect_holds((Rect){box->x, box->y, box->width, box->height}, x, y)) return box;
        return NULL;
    }
    if (box->kind == BOX_ELEMENT && box->style->display == DISPLAY_INLINE) {
        for (int i = 0; i < box->fragment_count; ++i)
            if (rect_holds(box->fragments[i], x, y)) return box;
        return NULL;
    }
    if (box->kind == BOX_ELEMENT && rect_holds(border_box(box), x, y)) return box;
    return NULL;
}

int d_page_link_at(DPage *page, int x, int y, char *href_out, size_t capacity)
{
    if (href_out && capacity) href_out[0] = '\0';
    if (!page || !page->layout.root) return 0;
    for (const Box *box = box_at(page->layout.root, x, y, 0); box; box = box->parent) {
        if (box->kind != BOX_ELEMENT || strcmp(box->tag, "a")) continue;
        const char *href = element_attr(box->element, "href");
        if (!href || !*href) continue;
        if (href_out && capacity) copy_field(href_out, capacity, href);
        return 1;
    }
    return 0;
}

static lxb_dom_element_t *choice_input(lxb_dom_node_t *node, int depth)
{
    if (depth > LAYOUT_DEPTH_MAX) return NULL;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        lxb_dom_element_t *element = lxb_dom_interface_element(node);
        const char *type = element_attr(element, "type");
        if (!d_casecmp(element_tag(element), "input") && type &&
            (!strcmp(type, "checkbox") || !strcmp(type, "radio")))
            return element;
    }
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next) {
        lxb_dom_element_t *found = choice_input(child, depth + 1);
        if (found) return found;
    }
    return NULL;
}

int d_page_choice_id_at(DPage *page, int x, int y, char *id_out, size_t capacity)
{
    if (id_out && capacity) id_out[0] = '\0';
    if (!page || !page->layout.root) return 0;
    for (const Box *box = box_at(page->layout.root, x, y, 0); box; box = box->parent) {
        if (box->kind != BOX_ELEMENT || strcmp(box->tag, "label")) continue;
        lxb_dom_element_t *input = choice_input(lxb_dom_interface_node(box->element), 0);
        const char *id = input ? element_attr(input, "id") : NULL;
        if (!id || !*id) return 0;
        if (id_out && capacity) copy_field(id_out, capacity, id);
        return 1;
    }
    return 0;
}

int d_page_measure_height(const char *html, int width, const char *font_dir)
{
    DPage *page = d_page_create(html, width, 1, font_dir);
    if (!page) return 0;
    int height = d_page_height(page);
    d_page_destroy(page);
    return height;
}

int d_page_render_png(const char *html, const char *output_path, int width, int height,
                      const char *font_dir)
{
    if (!html || !output_path || width <= 0) return 0;
    if (height <= 0) {
        height = d_page_measure_height(html, width, font_dir);
        if (height < 1) height = 1;
        if (height > DISTILL_MAX_RENDER_HEIGHT) height = DISTILL_MAX_RENDER_HEIGHT;
    }
    DPage *page = d_page_create(html, width, height, font_dir);
    if (!page) return 0;
    int ok = d_page_paint(page, 0) && d_render_write_png(page->renderer, output_path);
    d_page_destroy(page);
    return ok;
}

int d_page_render_region_png(const char *html, const char *output_path, int width, int viewport,
                             int scroll_y, const char *font_dir)
{
    if (!html || !output_path || width <= 0 || viewport <= 0) return 0;
    DPage *page = d_page_create(html, width, viewport, font_dir);
    if (!page) return 0;
    int ok = d_page_paint(page, scroll_y) && d_render_write_png(page->renderer, output_path);
    d_page_destroy(page);
    return ok;
}

size_t d_page_measure_form_boxes(const char *html, int width, int height, const char *font_dir,
                                 DFormBox *boxes, size_t capacity)
{
    if (!html || width <= 0 || height <= 0) return 0;
    DPage *page = d_page_create(html, width, height, font_dir);
    if (!page) return 0;
    size_t count = d_page_form_boxes(page, boxes, capacity);
    d_page_destroy(page);
    return count;
}

size_t d_page_measure_link_boxes(const char *html, int width, int height, const char *font_dir,
                                 DLinkBox *boxes, size_t capacity)
{
    if (!html || width <= 0 || height <= 0) return 0;
    DPage *page = d_page_create(html, width, height, font_dir);
    if (!page) return 0;
    size_t count = d_page_link_boxes(page, boxes, capacity);
    d_page_destroy(page);
    return count;
}
