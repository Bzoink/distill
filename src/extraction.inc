#include <lexbor/dom/interfaces/element.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/html/interfaces/document.h>
#include <lexbor/html/serialize.h>


#include "dom_util.h"

typedef struct {
    char **items;
    size_t length;
    size_t capacity;
} StringVec;

/* The initial fallback candidate only needs a fast content estimate. CSS
   visibility resolution is retained for the authoritative settled pass, but
   reparsing every stylesheet for every node is disproportionate on large
   pages. The extractor is single-threaded, so this scoped flag avoids
   threading it through the many structural walkers. */
static bool extraction_fast_visibility = false;

static void string_vec_push(StringVec *vec, char *value)
{
    d_vec_reserve((void **)&vec->items, &vec->capacity, vec->length,
                  sizeof(*vec->items), vec->length + 1);
    vec->items[vec->length++] = value;
}

static void string_vec_free(StringVec *vec)
{
    for (size_t i = 0; i < vec->length; ++i) free(vec->items[i]);
    free(vec->items);
    *vec = (StringVec){0};
}

typedef struct { char *type; char *text; } ExtractBlock;
typedef struct { char *caption; NodeVec rows; } ExtractTable;
typedef struct { char *title; char *url; char *snippet; } ExtractSearch;
typedef struct { char *label; char *name; char *type; char *value; } ExtractField;
typedef struct { char *action; char *method; char *enctype; ExtractField *fields; size_t field_count; size_t field_capacity; } ExtractForm;
typedef struct { char *kind; char *url; char *poster; char *title; } ExtractVideo;
typedef struct { char *text; char *url; } ExtractLink;

typedef struct {
    lxb_dom_node_t *node;
    char *url;
    char *alt;
    char *caption;
    bool decorative;
    bool in_main;
    bool placed;
} ImageReference;

typedef struct {
    ImageReference *items;
    size_t length;
    size_t capacity;
} ImageReferences;

typedef struct {
    char *kind;
    double confidence;
    char *evidence;
} ExtractShape;

typedef struct {
    bool ok;
    char *title;
    char *byline; bool byline_null;
    char *dir; bool dir_null;
    char *lang; bool lang_null;
    char *content;
    char *text_content;
    char *excerpt; bool excerpt_null;
    char *site_name; bool site_name_null;
    char *published_time; bool published_time_null;
} ReadabilityFields;

static bool declaration_has(const char *declarations, const char *property, const char *value)
{
    char *lower = d_lower(declarations);
    DBuffer compact; dbuf_init(&compact);
    for (size_t i = 0; lower[i]; ++i) if (!d_isspace(lower[i])) dbuf_append(&compact, lower + i, 1);
    char *needle = d_cat3(property, ":", value);
    bool found = strstr(compact.data ? compact.data : "", needle) != NULL;
    free(lower); free(needle); dbuf_free(&compact);
    return found;
}

/* The selectors of the page's own <style> rules that set display:none or
   visibility:hidden. Visibility is asked of every element and every ancestor,
   so these are read once per document rather than on every question: reading
   them each time re-copied and re-parsed every stylesheet per element, which
   on a 275 KB news front page cost 130 MiB and most of a second. Keyed by the
   root and cleared when the document goes, since a new document can reuse the
   old one's address. */
typedef struct {
    lxb_dom_node_t *root;
    char **selectors;
    size_t length;
    size_t capacity;
} HideRules;

static HideRules hide_rules;

static void hide_rules_clear(void)
{
    for (size_t i = 0; i < hide_rules.length; ++i) free(hide_rules.selectors[i]);
    free(hide_rules.selectors);
    hide_rules = (HideRules){0};
}

static void hide_rules_push(char *selector)
{
    d_vec_reserve((void **)&hide_rules.selectors, &hide_rules.capacity, hide_rules.length,
                  sizeof(*hide_rules.selectors), hide_rules.length + 1);
    hide_rules.selectors[hide_rules.length++] = selector;
}

static const HideRules *hide_rules_for(lxb_dom_node_t *root)
{
    if (hide_rules.root == root) return &hide_rules;
    hide_rules_clear();
    hide_rules.root = root;
    NodeVec styles = find_selector(root, "style");
    for (size_t i = 0; i < styles.length; ++i) {
        /* A JavaScript fallback can carry a stylesheet for its own screen.
           Applying those rules to the full page can hide the live content. */
        lxb_dom_node_t *parent = styles.items[i]->parent;
        while (parent && !(is_element(parent) && parent->local_name == LXB_TAG_NOSCRIPT))
            parent = parent->parent;
        if (parent) continue;
        char *css = node_text(styles.items[i]);
        char *cursor = css;
        while (*cursor) {
            char *open = strchr(cursor, '{');
            if (!open) break;
            char *close = strchr(open + 1, '}');
            if (!close) break;
            char *declarations = d_strndup(open + 1, (size_t)(close - open - 1));
            bool hides = declaration_has(declarations, "display", "none") || declaration_has(declarations, "visibility", "hidden");
            free(declarations);
            if (hides) {
                char *selectors = d_strndup(cursor, (size_t)(open - cursor));
                char *part = selectors;
                while (part) {
                    char *comma = strchr(part, ',');
                    if (comma) *comma = 0;
                    hide_rules_push(d_trim(part));
                    part = comma ? comma + 1 : NULL;
                }
                free(selectors);
            }
            cursor = close + 1;
        }
        free(css);
    }
    free(styles.items);
    return &hide_rules;
}

static bool css_hides(lxb_dom_node_t *root, lxb_dom_node_t *target)
{
    const HideRules *rules = hide_rules_for(root);
    for (size_t i = 0; i < rules->length; ++i)
        if (selector_match(target, rules->selectors[i])) return true;
    return false;
}

static bool hidden_node(lxb_dom_node_t *root, lxb_dom_node_t *node)
{
    for (lxb_dom_node_t *current = node; current; current = current->parent) {
        if (!is_element(current)) continue;
        lxb_dom_element_t *element = lxb_dom_interface_element(current);
        if (has_attr(element, "hidden")) return true;
        if (has_attr(element, "data-distill-visible")) return false;
        char *aria = attr_value(element, "aria-hidden");
        bool hidden = d_ieq(aria, "true"); free(aria);
        if (hidden) return true;
        char *style = attr_value(element, "style");
        hidden = declaration_has(style, "display", "none") || declaration_has(style, "visibility", "hidden");
        free(style);
        if (hidden || (!extraction_fast_visibility && css_hides(root, current))) return true;
    }
    return false;
}

static bool ancestor_class(lxb_dom_node_t *node, const char *name)
{
    for (lxb_dom_node_t *current = node; current; current = current->parent)
        if (is_element(current) && class_has(lxb_dom_interface_element(current), name)) return true;
    return false;
}

static bool class_contains(lxb_dom_element_t *element, const char *needle)
{
    char *classes = attr_value(element, "class");
    bool found = d_contains(classes, needle);
    free(classes);
    return found;
}

static char *safe_uri(Engine *engine, const char *candidate, size_t *rejected)
{
    char *raw = d_trim(candidate);
    if (!*raw) { free(raw); return d_strdup(""); }
    char *resolved = resolve_url(engine->base_url, raw);
    free(raw);
    bool allowed = d_starts(resolved, "http:") || d_starts(resolved, "https:") || d_starts(resolved, "mailto:") || d_starts(resolved, "tel:");
    if (!allowed) { if (rejected) ++*rejected; free(resolved); return d_strdup(""); }
    return resolved;
}

/* Text carried by visible elements of one kind. The shape decision is a
   question about proportion -- what is most of this page? -- and answering it
   from element counts alone gets it wrong: a site-wide search box, one
   tracking iframe, or a single layout table is present on pages that are
   overwhelmingly prose. */
static size_t visible_text_chars(lxb_dom_node_t *root, const char *selector)
{
    NodeVec nodes = find_selector(root, selector);
    size_t total = 0;
    for (size_t i = 0; i < nodes.length; ++i) {
        if (hidden_node(root, nodes.items[i])) continue;
        char *text = compact_text(nodes.items[i]);
        total += strlen(text);
        free(text);
    }
    free(nodes.items);
    return total;
}

/* Enough prose that the page is about its text, whatever else it also
   contains. Calibrated against the corpus: the isolating fixtures for form,
   table, search, video, and gallery shapes carry 0-151 characters of
   paragraph text, while a real article carries thousands. */
#define DISTILL_PROSE_FLOOR 600

static bool google_search_form(lxb_dom_node_t *root, lxb_dom_node_t *form)
{
    char *action = attr_value(lxb_dom_interface_element(form), "action");
    bool search = d_eq(action, "/search") || google_page_url(action, "/search");
    free(action);
    if (!search || hidden_node(root, form)) return false;
    NodeVec fields = find_selector(form, "[name=q]");
    bool found = false;
    for (size_t i = 0; i < fields.length && !found; ++i) {
        lxb_dom_node_t *field = fields.items[i];
        found = (selector_match(field, "input") || selector_match(field, "textarea")) &&
                !selector_match(field, "input[type=hidden]") && !hidden_node(root, field);
    }
    free(fields.items);
    return found;
}

static ExtractShape shape_for(lxb_dom_node_t *root, bool google_home, size_t google_results)
{
    if (google_results)
        return (ExtractShape){d_strdup("search-results"), .95, d_strdup("linked Google result headings")};

    NodeVec forms = find_selector(root, "form");
    if (google_home) {
        for (size_t i = 0; i < forms.length; ++i) {
            if (!google_search_form(root, forms.items[i])) continue;
            free(forms.items);
            return (ExtractShape){d_strdup("form"), .95, d_strdup("Google search form")};
        }
    }
    NodeVec articles = find_selector(root, "article");
    NodeVec mains = find_selector(root, "main");
    NodeVec tables = find_selector(root, "table");
    NodeVec images = find_selector(root, "img");
    NodeVec videos = find_selector(root, "video");
    NodeVec iframes = find_selector(root, "iframe");
    NodeVec links = find_selector(root, "a");
    size_t result_links = 0, visible_images = 0;
    for (size_t i = 0; i < links.length; ++i) if (!hidden_node(root, links.items[i]) && ancestor_class(links.items[i], "result")) ++result_links;
    for (size_t i = 0; i < images.length; ++i) if (!hidden_node(root, images.items[i])) ++visible_images;
    size_t prose_chars = visible_text_chars(root, "p");
    size_t table_chars = tables.length ? visible_text_chars(root, "table") : 0;
    /* A page whose text is mostly prose is an article even when it also
       carries a search box, an embed, or a handful of images. Without this
       the first matching element decided the shape, so every encyclopaedia
       article rendered as its own site-search form. */
    bool prose_dominates = prose_chars >= DISTILL_PROSE_FLOOR;
    ExtractShape shape = {d_strdup("structured-text"), .55, d_strdup("fallback structured text")};
    if (!prose_dominates && forms.length && ((is_element(forms.items[0]) && class_contains(lxb_dom_interface_element(forms.items[0]), "search")) || ancestor_class(forms.items[0], "login"))) { free(shape.kind); free(shape.evidence); shape = (ExtractShape){d_strdup("form"), .95, d_strdup("native form controls without a prose body")}; }
    else if (!prose_dominates && result_links >= 2) { free(shape.kind); free(shape.evidence); double confidence = .65 + result_links * .06; shape = (ExtractShape){d_strdup("search-results"), confidence > .99 ? .99 : confidence, d_strdup("repeated result links")}; }
    else if (!prose_dominates && (videos.length || iframes.length || find_selector(root, "embed").length || find_selector(root, "object").length)) { free(shape.kind); free(shape.evidence); shape = (ExtractShape){d_strdup("video"), .92, d_strdup("video or embed element without a prose body")}; }
    /* A table wins only on a page that is not otherwise prose. An
       encyclopaedia article carries infoboxes and navigation boxes whose
       combined text exceeds its paragraphs, which does not make it a table. */
    else if (!prose_dominates && tables.length && table_chars >= prose_chars) { free(shape.kind); free(shape.evidence); shape = (ExtractShape){d_strdup("table"), .94, d_strdup("table holding most of the page text")}; }
    else {
        NodeVec paragraphs = find_selector(root, "p");
        NodeVec headings = find_selector(root, "h1");
        NodeVec h2 = find_selector(root, "h2");
        NodeVec h3 = find_selector(root, "h3");
        NodeVec code = find_selector(root, "pre");
        NodeVec code_inline = find_selector(root, "code");
        if (!prose_dominates && visible_images >= 3 && visible_images > articles.length + mains.length) { free(shape.kind); free(shape.evidence); double confidence = .70 + visible_images * .04; shape = (ExtractShape){d_strdup("image-heavy"), confidence > .98 ? .98 : confidence, d_strdup("multiple visible images without a prose body")}; }
        /* Reference documentation is headings plus code blocks. Inline
           <code> alone does not qualify: prose mentioning a function name is
           still prose, which is why this tests <pre> rather than counting
           every inline span. */
        else if (!articles.length && headings.length + h2.length + h3.length && code.length) { free(shape.kind); free(shape.evidence); shape = (ExtractShape){d_strdup("docs"), .88, d_strdup("headings with code blocks")}; }
        else if (articles.length || mains.length || paragraphs.length >= 2) { free(shape.kind); free(shape.evidence); double confidence = .72 + paragraphs.length * .03; shape = (ExtractShape){d_strdup("article"), confidence > .98 ? .98 : confidence, d_strdup("article/main or paragraph body")}; }
        free(paragraphs.items); free(headings.items); free(h2.items); free(h3.items); free(code.items); free(code_inline.items);
    }
    free(articles.items); free(mains.items); free(tables.items); free(forms.items); free(images.items); free(videos.items); free(iframes.items); free(links.items);
    return shape;
}

static char *meta_value(lxb_dom_node_t *root, const char *property)
{
    NodeVec metas = find_selector(root, "meta");
    for (size_t i = 0; i < metas.length; ++i) {
        char *value = attr_value(lxb_dom_interface_element(metas.items[i]), "property");
        bool match = d_ieq(value, property); free(value);
        if (match) { char *content = attr_value(lxb_dom_interface_element(metas.items[i]), "content"); free(metas.items); return content; }
    }
    free(metas.items); return d_strdup("");
}

/* Some publishers put a branded or currently-updated headline in og:title,
   while the document's h1 names the article region that should be kept. A
   profile can opt into the visible headline without teaching the matcher a
   site-specific rule. */
static char *profile_title_value(lxb_dom_node_t *root, const char *source)
{
    if (source && d_ieq(source, "document-h1")) {
        /* Prefer the heading inside <main>; many publishers use a short site
           masthead h1 before the article's actual h1. */
        NodeVec mains = find_selector(root, "main");
        for (size_t i = 0; i < mains.length; ++i) {
            NodeVec main_headings = find_selector(mains.items[i], "h1");
            for (size_t h = 0; h < main_headings.length; ++h) {
                char *text = compact_text(main_headings.items[h]);
                if (*text) {
                    free(main_headings.items); free(mains.items); return text;
                }
                free(text);
            }
            free(main_headings.items);
        }
        free(mains.items);
        NodeVec headings = find_selector(root, "h1");
        for (size_t i = 0; i < headings.length; ++i) {
            char *text = compact_text(headings.items[i]);
            if (*text) { free(headings.items); return text; }
            free(text);
        }
        free(headings.items);
        return d_strdup("");
    }
    return meta_value(root, source && *source ? source : "og:title");
}

static char *json_quote(const char *value)
{
    DBuffer out; dbuf_init(&out); dbuf_puts(&out, "\"");
    for (const unsigned char *p = (const unsigned char *)(value ? value : ""); *p; ++p) {
        switch (*p) {
            case '"': dbuf_puts(&out, "\\\""); break;
            case '\\': dbuf_puts(&out, "\\\\"); break;
            case '\n': dbuf_puts(&out, "\\n"); break;
            case '\r': dbuf_puts(&out, "\\r"); break;
            case '\t': dbuf_puts(&out, "\\t"); break;
            default: if (*p < 0x20) dbuf_printf(&out, "\\u%04x", *p); else dbuf_append(&out, (const char *)p, 1); break;
        }
    }
    dbuf_puts(&out, "\""); return dbuf_take(&out);
}

/* Embedded application state is useful only when its shape is known. This is
   the first versioned adapter: the pageContent tree used by Folksam's
   server-rendered Next.js pages. It intentionally maps a small allow-list of
   component types; unknown components remain visible through the HTML
   candidate and are reported in the extraction diagnostics. */
#define DISTILL_EMBEDDED_JSON_BYTES (2u * 1024u * 1024u)
#define DISTILL_EMBEDDED_NODES 2048u
#define DISTILL_EMBEDDED_NAVIGATION_NODES 4096u

typedef struct {
    bool detected;
    bool matched;
    char *adapter;
    char *version;
    char *title;
    DBuffer blocks;
    DBuffer links;
    DBuffer media;
    DBuffer navigation;
    StringVec block_keys;
    StringVec link_keys;
    StringVec media_keys;
    StringVec navigation_keys;
    StringVec unknown;
    /* Which script the adapter consumed, so the survey can tell a blob that
       was used from one that was merely seen. */
    char *matched_locator;
    bool first_block;
    bool first_link;
    bool first_media;
    bool first_navigation;
    size_t nodes;
    size_t navigation_nodes;
} EmbeddedCandidate;

static void embedded_init(EmbeddedCandidate *candidate)
{
    *candidate = (EmbeddedCandidate){0};
    candidate->adapter = d_strdup("");
    candidate->version = d_strdup("");
    candidate->title = d_strdup("");
    dbuf_init(&candidate->blocks);
    dbuf_init(&candidate->links);
    dbuf_init(&candidate->media);
    dbuf_init(&candidate->navigation);
    dbuf_puts(&candidate->blocks, "[");
    dbuf_puts(&candidate->links, "[");
    dbuf_puts(&candidate->media, "[");
    dbuf_puts(&candidate->navigation, "[");
    candidate->first_block = candidate->first_link = candidate->first_media = true;
    candidate->first_navigation = true;
}

static void embedded_free(EmbeddedCandidate *candidate)
{
    free(candidate->adapter); free(candidate->version); free(candidate->title);
    dbuf_free(&candidate->blocks); dbuf_free(&candidate->links); dbuf_free(&candidate->media); dbuf_free(&candidate->navigation);
    string_vec_free(&candidate->block_keys); string_vec_free(&candidate->link_keys);
    string_vec_free(&candidate->media_keys); string_vec_free(&candidate->navigation_keys); string_vec_free(&candidate->unknown);
    free(candidate->matched_locator);
    *candidate = (EmbeddedCandidate){0};
}

static char *embedded_property_string(Engine *engine, JSValueConst object,
                                      const char *const *names, size_t count)
{
    if (!JS_IsObject(object)) return d_strdup("");
    for (size_t i = 0; i < count; ++i) {
        JSValue value = JS_GetPropertyStr(engine->context, object, names[i]);
        if (JS_IsString(value) || JS_IsNumber(value)) {
            char *text = js_string(engine->context, value);
            JS_FreeValue(engine->context, value);
            char *clean = d_trim(text);
            free(text);
            if (*clean) return clean;
            free(clean);
        } else JS_FreeValue(engine->context, value);
    }
    return d_strdup("");
}

static JSValue embedded_property(Engine *engine, JSValueConst object, const char *name);

static char *embedded_property_text(Engine *engine, JSValueConst object,
                                    const char *const *names, size_t count)
{
    const char *nested_names[] = {"text", "value", "label", "name", "title"};
    if (JS_IsObject(object)) {
        for (size_t i = 0; i < count; ++i) {
            JSValue value = embedded_property(engine, object, names[i]);
            if (JS_IsObject(value)) {
                char *nested = embedded_property_string(engine, value, nested_names,
                                                         sizeof(nested_names) / sizeof(*nested_names));
                JS_FreeValue(engine->context, value);
                if (*nested) return nested;
                free(nested);
            } else JS_FreeValue(engine->context, value);
        }
    }
    return embedded_property_string(engine, object, names, count);
}

static JSValue embedded_property(Engine *engine, JSValueConst object, const char *name)
{
    return JS_GetPropertyStr(engine->context, object, name);
}

static char *embedded_plain_text(const char *value)
{
    DBuffer out; dbuf_init(&out);
    bool in_tag = false, space = false;
    for (const unsigned char *p = (const unsigned char *)(value ? value : ""); *p; ++p) {
        if (*p == '<') { in_tag = true; continue; }
        if (in_tag) { if (*p == '>') in_tag = false; continue; }
        if (*p == 0xc2 && p[1] == 0xa0) { ++p; space = out.length > 0; continue; }
        if (*p <= ' ') {
            space = out.length > 0;
            continue;
        }
        if (space && out.length) dbuf_puts(&out, " ");
        space = false;
        dbuf_append(&out, (const char *)p, 1);
    }
    char *text = dbuf_take(&out);
    char *trimmed = d_trim(text);
    free(text);
    return trimmed;
}

static bool embedded_has_key(const StringVec *keys, const char *key)
{
    for (size_t i = 0; i < keys->length; ++i)
        if (d_eq(keys->items[i], key)) return true;
    return false;
}

static void embedded_add_unknown(EmbeddedCandidate *candidate, const char *name)
{
    if (!*name || embedded_has_key(&candidate->unknown, name)) return;
    string_vec_push(&candidate->unknown, d_strdup(name));
}

static void embedded_add_block(Engine *engine, EmbeddedCandidate *candidate,
                               const char *type, const char *text, const char *raw_url,
                               size_t *rejected)
{
    char *clean = embedded_plain_text(text);
    if (!*clean) { free(clean); return; }
    char *url = safe_uri(engine, raw_url, rejected);
    char *key = d_cat4(type, "\x1f", clean, url);
    if (embedded_has_key(&candidate->block_keys, key)) {
        free(key); free(url); free(clean); return;
    }
    string_vec_push(&candidate->block_keys, key);
    char *qt = json_quote(type), *qx = json_quote(clean), *qh = json_quote(url);
    if (!candidate->first_block) dbuf_puts(&candidate->blocks, ",");
    candidate->first_block = false;
    dbuf_printf(&candidate->blocks, "{\"type\":%s,\"text\":%s,\"href\":%s,\"main\":false}", qt, qx, qh);
    free(qt); free(qx); free(qh); free(url); free(clean);
}

static void embedded_add_link(Engine *engine, EmbeddedCandidate *candidate,
                              const char *text, const char *raw_url, size_t *rejected)
{
    char *label = embedded_plain_text(text);
    char *url = safe_uri(engine, raw_url, rejected);
    if (!*label || !*url) { free(label); free(url); return; }
    char *key = d_cat4(label, "\x1f", url, "");
    if (embedded_has_key(&candidate->link_keys, key)) {
        free(key); free(label); free(url); return;
    }
    string_vec_push(&candidate->link_keys, key);
    char *qt = json_quote(label), *qu = json_quote(url);
    if (!candidate->first_link) dbuf_puts(&candidate->links, ",");
    candidate->first_link = false;
    dbuf_printf(&candidate->links, "{\"text\":%s,\"url\":%s}", qt, qu);
    free(qt); free(qu); free(label); free(url);
}

static void embedded_add_navigation(Engine *engine, EmbeddedCandidate *candidate,
                                    const char *text, const char *raw_url,
                                    size_t *rejected)
{
    char *label = embedded_plain_text(text);
    char *url = safe_uri(engine, raw_url, rejected);
    if (!*label || !*url) { free(label); free(url); return; }
    char *key = d_cat4(label, "\x1f", url, "");
    if (embedded_has_key(&candidate->navigation_keys, key)) {
        free(key); free(label); free(url); return;
    }
    string_vec_push(&candidate->navigation_keys, key);
    char *qt = json_quote(label), *qu = json_quote(url);
    if (!candidate->first_navigation) dbuf_puts(&candidate->navigation, ",");
    candidate->first_navigation = false;
    dbuf_printf(&candidate->navigation, "{\"text\":%s,\"url\":%s}", qt, qu);
    free(qt); free(qu); free(label); free(url);
}

static void embedded_add_media(Engine *engine, EmbeddedCandidate *candidate,
                               const char *raw_url, const char *alt, size_t *rejected)
{
    char *url = safe_uri(engine, raw_url, rejected);
    char *description = embedded_plain_text(alt);
    if (!*url) { free(url); free(description); return; }
    char *key = d_strdup(url);
    if (embedded_has_key(&candidate->media_keys, key)) {
        free(key); free(url); free(description); return;
    }
    string_vec_push(&candidate->media_keys, key);
    char *qk = json_quote("content"), *qu = json_quote(url), *qa = json_quote(description);
    if (!candidate->first_media) dbuf_puts(&candidate->media, ",");
    candidate->first_media = false;
    dbuf_printf(&candidate->media, "{\"kind\":%s,\"url\":%s,\"alt\":%s}", qk, qu, qa);
    free(qk); free(qu); free(qa); free(url); free(description);
}

static char *embedded_nested_url(Engine *engine, JSValueConst value)
{
    const char *names[] = {"url", "href", "src", "imageUrl", "targetUrl", "selectOptionValue",
                          "path", "filename"};
    char *direct = embedded_property_string(engine, value, names, sizeof(names) / sizeof(*names));
    if (*direct || !JS_IsObject(value)) return direct;
    const char *objects[] = {"url", "link", "target", "image", "asset", "file", "fields"};
    for (size_t i = 0; i < sizeof(objects) / sizeof(*objects); ++i) {
        JSValue child = embedded_property(engine, value, objects[i]);
        if (JS_IsObject(child)) {
            char *nested = embedded_nested_url(engine, child);
            JS_FreeValue(engine->context, child);
            if (*nested) { free(direct); return nested; }
            free(nested);
        } else JS_FreeValue(engine->context, child);
    }
    return direct;
}

static char *embedded_nested_label(Engine *engine, JSValueConst value)
{
    const char *names[] = {"label", "text", "paragraphBold", "linkText", "buttonText",
                          "ctaText", "selectOptionText", "title", "name"};
    char *direct = embedded_property_text(engine, value, names, sizeof(names) / sizeof(*names));
    if (*direct || !JS_IsObject(value)) return direct;
    const char *objects[] = {"link", "heading", "label"};
    for (size_t i = 0; i < sizeof(objects) / sizeof(*objects); ++i) {
        JSValue child = embedded_property(engine, value, objects[i]);
        if (JS_IsObject(child)) {
            char *nested = embedded_nested_label(engine, child);
            JS_FreeValue(engine->context, child);
            if (*nested) { free(direct); return nested; }
            free(nested);
        } else JS_FreeValue(engine->context, child);
    }
    return direct;
}

static char *embedded_navigation_label(Engine *engine, JSValueConst value)
{
    const char *names[] = {"name", "label", "text", "linkText", "buttonText"};
    return embedded_property_text(engine, value, names, sizeof(names) / sizeof(*names));
}

static void embedded_map_navigation(Engine *engine, EmbeddedCandidate *candidate,
                                    JSValueConst value, size_t *rejected,
                                    unsigned depth)
{
    if ((!JS_IsObject(value) && !JS_IsArray(value)) || depth > 10 ||
        candidate->navigation_nodes++ >= DISTILL_EMBEDDED_NAVIGATION_NODES) return;
    if (JS_IsObject(value) && !JS_IsArray(value)) {
        char *url = embedded_nested_url(engine, value);
        /* Menu entries use name/label/text. Do not treat an illustration's
           title as a navigation label merely because its asset has a URL. */
        char *label = embedded_navigation_label(engine, value);
        if (*url && *label) embedded_add_navigation(engine, candidate, label, url, rejected);
        free(url); free(label);
    }
    JSPropertyEnum *properties = NULL;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(engine->context, &properties, &count, value,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) return;
    for (uint32_t i = 0; i < count && candidate->navigation_nodes < DISTILL_EMBEDDED_NAVIGATION_NODES; ++i) {
        const char *name = JS_AtomToCString(engine->context, properties[i].atom);
        JSValue child = JS_GetProperty(engine->context, value, properties[i].atom);
        if (JS_IsObject(child) || JS_IsArray(child))
            embedded_map_navigation(engine, candidate, child, rejected, depth + 1);
        JS_FreeValue(engine->context, child);
        if (name) JS_FreeCString(engine->context, name);
    }
    JS_FreePropertyEnum(engine->context, properties, count);
}

static void embedded_map_object(Engine *engine, EmbeddedCandidate *candidate,
                                JSValueConst object, const char *component,
                                size_t *rejected, unsigned depth)
{
    (void)component;
    if (!JS_IsObject(object) || JS_IsArray(object) || depth > 8 ||
        candidate->nodes++ >= DISTILL_EMBEDDED_NODES) return;

    const char *heading_names[] = {"heading", "headline", "title", "name"};
    const char *text_names[] = {"paragraph", "paragraphBold", "body", "description", "copy", "intro", "lead", "text", "content"};
    const char *label_names[] = {"label", "linkText", "buttonText", "ctaText", "paragraphBold", "text", "title", "name"};
    char *heading = embedded_property_text(engine, object, heading_names, sizeof(heading_names) / sizeof(*heading_names));
    char *heading_type = embedded_property_string(engine, object, (const char *[]) {"as"}, 1);
    if (!d_eq(heading_type, "h1") && !d_eq(heading_type, "h2") && !d_eq(heading_type, "h3")) {
        free(heading_type); heading_type = d_strdup("h2");
    }
    if (*heading) embedded_add_block(engine, candidate, heading_type, heading, "", rejected);
    free(heading_type);
    free(heading);
    char *text = embedded_property_text(engine, object, text_names, sizeof(text_names) / sizeof(*text_names));
    if (*text) embedded_add_block(engine, candidate, "p", text, "", rejected);
    free(text);

    char *url = embedded_nested_url(engine, object);
    char *label = embedded_property_text(engine, object, label_names, sizeof(label_names) / sizeof(*label_names));
    if (!*label) { free(label); label = embedded_nested_label(engine, object); }
    if (*url && *label) {
        embedded_add_block(engine, candidate, "p", label, url, rejected);
        embedded_add_link(engine, candidate, label, url, rejected);
    }
    free(url); free(label);

    const char *image_names[] = {"image", "media", "asset", "photo"};
    for (size_t i = 0; i < sizeof(image_names) / sizeof(*image_names); ++i) {
        JSValue image = embedded_property(engine, object, image_names[i]);
        if (!JS_IsObject(image)) { JS_FreeValue(engine->context, image); continue; }
        char *image_url = embedded_nested_url(engine, image);
        const char *alt_names[] = {"alt", "altText", "description", "title"};
        char *alt = embedded_property_string(engine, image, alt_names, sizeof(alt_names) / sizeof(*alt_names));
        if (*image_url) embedded_add_media(engine, candidate, image_url, alt, rejected);
        free(image_url); free(alt); JS_FreeValue(engine->context, image);
    }

    /* These names cover the observed collection components while keeping the
       traversal bounded. No arbitrary string flattening is performed. */
    const char *children[] = {"items", "cards", "shortcuts", "buttons", "links",
                              "cardItems", "sections", "content", "data",
                              "headings", "shortcutButtonCollection", "shortcutButtons",
                              "dropdownOptions", "textSnippets"};
    for (size_t i = 0; i < sizeof(children) / sizeof(*children); ++i) {
        JSValue child = embedded_property(engine, object, children[i]);
        if (JS_IsArray(child)) {
            int64_t length = json_array_length_for_context(engine->context, child);
            for (int64_t j = 0; j < length && candidate->nodes < DISTILL_EMBEDDED_NODES; ++j) {
                JSValue item = JS_GetPropertyUint32(engine->context, child, (uint32_t)j);
                embedded_map_object(engine, candidate, item, component, rejected, depth + 1);
                JS_FreeValue(engine->context, item);
            }
        } else if (JS_IsObject(child)) {
            embedded_map_object(engine, candidate, child, component, rejected, depth + 1);
        }
        JS_FreeValue(engine->context, child);
    }
}

static bool embedded_region_disabled(Engine *engine, JSValueConst region)
{
    JSValue meta = embedded_property(engine, region, "regionMeta");
    JSValue disabled = embedded_property(engine, meta, "turnOffRegion");
    bool result = false;
    if (JS_IsString(disabled)) {
        char *raw = js_string(engine->context, disabled);
        char *value = d_lower(raw);
        free(raw);
        result = d_eq(value, "true") || d_eq(value, "1") || d_eq(value, "yes");
        free(value);
    } else result = JS_ToBool(engine->context, disabled);
    JS_FreeValue(engine->context, disabled); JS_FreeValue(engine->context, meta);
    return result;
}

static void embedded_map_region(Engine *engine, EmbeddedCandidate *candidate,
                                JSValueConst region, size_t *rejected)
{
    if (!JS_IsObject(region) || embedded_region_disabled(engine, region)) return;
    JSValue data = embedded_property(engine, region, "regionData");
    if (!JS_IsArray(data)) { JS_FreeValue(engine->context, data); return; }
    int64_t count = json_array_length_for_context(engine->context, data);
    for (int64_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
        JSValue entry = JS_GetPropertyUint32(engine->context, data, (uint32_t)i);
        JSValue name_value = embedded_property(engine, entry, "templateName");
        char *name = js_string(engine->context, name_value);
        JS_FreeValue(engine->context, name_value);
        const char *supported[] = {"marketingBanner", "headingParagraph",
                                   "expandableShortcutButtonCollection", "imageCardCollection",
                                   "tempSimpleCardCollection", "languageSelector"};
        bool known = false;
        for (size_t s = 0; s < sizeof(supported) / sizeof(*supported); ++s)
            if (d_eq(name, supported[s])) { known = true; break; }
        if (!known) embedded_add_unknown(candidate, name);
        else {
            JSValue template_data = embedded_property(engine, entry, "templateData");
            JSValue payload = embedded_property(engine, template_data, "data");
            if (JS_IsArray(payload)) {
                int64_t payload_count = json_array_length_for_context(engine->context, payload);
                for (int64_t p = 0; p < payload_count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++p) {
                    JSValue item = JS_GetPropertyUint32(engine->context, payload, (uint32_t)p);
                    embedded_map_object(engine, candidate, item, name, rejected, 0);
                    JS_FreeValue(engine->context, item);
                }
            } else embedded_map_object(engine, candidate, payload, name, rejected, 0);
            JS_FreeValue(engine->context, payload);
            JS_FreeValue(engine->context, template_data);
        }
        free(name); JS_FreeValue(engine->context, entry);
    }
    JS_FreeValue(engine->context, data);
}

static bool embedded_path_matches(Engine *engine, const char *wanted_raw)
{
    char *wanted = d_trim(wanted_raw ? wanted_raw : "");
    if (!*wanted) { free(wanted); return true; }
    /* A saved response opened as file:// has no HTTP path to compare with
       the route recorded by Next.js. Its canonical URL/base identifies the
       captured page, so the root route is still an exact match. */
    if (d_starts(engine->source_url, "file://") && d_eq(wanted, "/")) {
        free(wanted);
        return true;
    }
    char *actual = url_path(engine->source_url);
    size_t wanted_length = strlen(wanted), actual_length = strlen(actual);
    while (wanted_length > 1 && wanted[wanted_length - 1] == '/') wanted[--wanted_length] = 0;
    while (actual_length > 1 && actual[actual_length - 1] == '/') actual[--actual_length] = 0;
    bool matches = d_eq(wanted, actual);
    free(wanted); free(actual);
    return matches;
}

static bool embedded_route_matches(Engine *engine, JSValueConst page_props)
{
    JSValue path_value = embedded_property(engine, page_props, "path");
    if (!JS_IsString(path_value)) {
        JS_FreeValue(engine->context, path_value);
        return true;
    }
    char *raw = js_string(engine->context, path_value);
    bool matches = embedded_path_matches(engine, raw);
    free(raw);
    JS_FreeValue(engine->context, path_value);
    return matches;
}

static char *embedded_first_link_in_spans(Engine *engine, JSValueConst item)
{
    JSValue spans = embedded_property(engine, item, "spans");
    char *found = d_strdup("");
    if (JS_IsArray(spans)) {
        int64_t count = json_array_length_for_context(engine->context, spans);
        for (int64_t i = 0; i < count && !*found; ++i) {
            JSValue span = JS_GetPropertyUint32(engine->context, spans, (uint32_t)i);
            if (JS_IsObject(span) && !JS_IsArray(span)) {
                JSValue data = embedded_property(engine, span, "data");
                if (JS_IsObject(data)) {
                    const char *names[] = {"url", "href"};
                    char *direct = embedded_property_string(engine, data, names, 2);
                    if (*direct) { free(found); found = direct; }
                    else {
                        free(direct);
                        JSValue link = embedded_property(engine, data, "link");
                        if (JS_IsObject(link)) {
                            char *nested = embedded_nested_url(engine, link);
                            if (*nested) { free(found); found = nested; }
                            else free(nested);
                        }
                        JS_FreeValue(engine->context, link);
                    }
                }
                JS_FreeValue(engine->context, data);
            }
            JS_FreeValue(engine->context, span);
        }
    }
    JS_FreeValue(engine->context, spans);
    return found;
}

static bool prismic_is_rich_text_array(Engine *engine, JSValueConst value)
{
    if (!JS_IsArray(value)) return false;
    if (json_array_length_for_context(engine->context, value) <= 0) return false;
    JSValue first = JS_GetPropertyUint32(engine->context, value, 0);
    bool rich = false;
    if (JS_IsObject(first) && !JS_IsArray(first)) {
        JSValue type = embedded_property(engine, first, "type");
        JSValue text = embedded_property(engine, first, "text");
        rich = JS_IsString(type) && JS_IsString(text);
        JS_FreeValue(engine->context, type);
        JS_FreeValue(engine->context, text);
    }
    JS_FreeValue(engine->context, first);
    return rich;
}

static void prismic_map_rich_text(Engine *engine, EmbeddedCandidate *candidate,
                                  JSValueConst value, size_t *rejected)
{
    int64_t count = json_array_length_for_context(engine->context, value);
    for (int64_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
        JSValue item = JS_GetPropertyUint32(engine->context, value, (uint32_t)i);
        if (JS_IsObject(item) && !JS_IsArray(item)) {
            char *type = embedded_property_string(engine, item, (const char *[]){"type"}, 1);
            char *text = embedded_property_string(engine, item, (const char *[]){"text"}, 1);
            if (*text) {
                const char *block = "p";
                if (d_starts(type, "heading1") || d_starts(type, "heading2")) block = "h2";
                else if (d_starts(type, "heading")) block = "h3";
                else if (d_eq(type, "list-item") || d_eq(type, "o-list-item")) block = "li";
                else if (d_eq(type, "preformatted")) block = "pre";
                else if (d_eq(type, "quote")) block = "blockquote";
                char *url = embedded_first_link_in_spans(engine, item);
                embedded_add_block(engine, candidate, block, text, url, rejected);
                free(url);
            }
            free(type);
            free(text);
        }
        JS_FreeValue(engine->context, item);
    }
}

static bool prismic_key_is_metadata(const char *key)
{
    static const char *const keys[] = {
        "type", "slice_type", "variation", "slice_label", "id", "uid", "lang",
        "link_type", "kind", "version", "alternate_languages", "data", "primary",
        "items", "slices"
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        if (d_eq(key, keys[i])) return true;
    return false;
}

static bool prismic_key_is_text(const char *key)
{
    return d_contains(key, "title") || d_contains(key, "headline") ||
           d_contains(key, "heading") || d_contains(key, "description") ||
           d_contains(key, "text") || d_contains(key, "body") ||
           d_contains(key, "paragraph") || d_contains(key, "caption") ||
           d_contains(key, "summary") || d_contains(key, "quote") ||
           d_contains(key, "label");
}

static bool prismic_key_is_image(const char *key)
{
    return d_contains(key, "image") || d_contains(key, "media") ||
           d_contains(key, "asset") || d_contains(key, "photo");
}

static void prismic_map_object_fields(Engine *engine, EmbeddedCandidate *candidate,
                                      JSValueConst object, size_t *rejected,
                                      unsigned depth);

static void prismic_map_value(Engine *engine, EmbeddedCandidate *candidate,
                              JSValueConst value, const char *key,
                              size_t *rejected, unsigned depth)
{
    if (depth > 10 || candidate->nodes >= DISTILL_EMBEDDED_NODES || prismic_key_is_metadata(key))
        return;
    if (JS_IsString(value)) {
        if (!prismic_key_is_text(key)) return;
        char *text = js_string(engine->context, value);
        char *clean = d_trim(text);
        free(text);
        if (*clean) {
            const char *block = (d_contains(key, "title") || d_contains(key, "headline") ||
                                 d_contains(key, "heading")) ? "h2" : "p";
            embedded_add_block(engine, candidate, block, clean, "", rejected);
            ++candidate->nodes;
        }
        free(clean);
        return;
    }
    if (JS_IsArray(value)) {
        if (prismic_is_rich_text_array(engine, value)) {
            prismic_map_rich_text(engine, candidate, value, rejected);
            return;
        }
        int64_t count = json_array_length_for_context(engine->context, value);
        for (int64_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, value, (uint32_t)i);
            if (JS_IsObject(item) && !JS_IsArray(item)) {
                char *item_url = embedded_nested_url(engine, item);
                char *item_label = embedded_nested_label(engine, item);
                if (*item_url && *item_label) {
                    embedded_add_block(engine, candidate, "p", item_label, item_url, rejected);
                    embedded_add_link(engine, candidate, item_label, item_url, rejected);
                    ++candidate->nodes;
                } else {
                    prismic_map_object_fields(engine, candidate, item, rejected, depth + 1);
                }
                free(item_url);
                free(item_label);
            }
            JS_FreeValue(engine->context, item);
        }
        return;
    }
    if (!JS_IsObject(value)) return;
    char *url = embedded_nested_url(engine, value);
    if (*url && prismic_key_is_image(key)) {
        const char *alt_names[] = {"alt", "altText", "description", "title", "caption"};
        char *alt = embedded_property_string(engine, value, alt_names,
                                             sizeof(alt_names) / sizeof(alt_names[0]));
        embedded_add_media(engine, candidate, url, alt, rejected);
        free(alt); free(url);
        ++candidate->nodes;
        return;
    }
    char *label = embedded_nested_label(engine, value);
    if (*url && *label) {
        embedded_add_block(engine, candidate, "p", label, url, rejected);
        embedded_add_link(engine, candidate, label, url, rejected);
        free(label); free(url);
        ++candidate->nodes;
        return;
    }
    free(label); free(url);
    prismic_map_object_fields(engine, candidate, value, rejected, depth + 1);
}

static void prismic_map_object_fields(Engine *engine, EmbeddedCandidate *candidate,
                                      JSValueConst object, size_t *rejected,
                                      unsigned depth)
{
    if (!JS_IsObject(object) || JS_IsArray(object) || depth > 10 ||
        candidate->nodes++ >= DISTILL_EMBEDDED_NODES) return;
    JSPropertyEnum *properties = NULL;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(engine->context, &properties, &count, object,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) return;
    for (uint32_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
        const char *name = JS_AtomToCString(engine->context, properties[i].atom);
        JSValue child = JS_GetProperty(engine->context, object, properties[i].atom);
        if (name) prismic_map_value(engine, candidate, child, name, rejected, depth + 1);
        JS_FreeValue(engine->context, child);
        if (name) JS_FreeCString(engine->context, name);
    }
    for (uint32_t i = 0; i < count; ++i) JS_FreeAtom(engine->context, properties[i].atom);
    js_free(engine->context, properties);
}

static void prismic_map_slice(Engine *engine, EmbeddedCandidate *candidate,
                              JSValueConst slice, size_t *rejected)
{
    if (!JS_IsObject(slice) || JS_IsArray(slice)) return;
    char *slice_type = embedded_property_string(engine, slice, (const char *[]){"slice_type"}, 1);
    const char *supported[] = {"hero", "information", "text", "rich_text", "quote",
                               "image", "gallery", "call_to_action", "cards", "featured", "faq"};
    bool known = false;
    for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]); ++i)
        if (d_eq(slice_type, supported[i])) { known = true; break; }
    if (!known) {
        if (*slice_type) embedded_add_unknown(candidate, slice_type);
        free(slice_type);
        return;
    }
    free(slice_type);
    JSValue primary = embedded_property(engine, slice, "primary");
    if (JS_IsObject(primary) && !JS_IsArray(primary))
        prismic_map_object_fields(engine, candidate, primary, rejected, 0);
    JS_FreeValue(engine->context, primary);
    JSValue items = embedded_property(engine, slice, "items");
    if (JS_IsArray(items)) {
        int64_t count = json_array_length_for_context(engine->context, items);
        for (int64_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, items, (uint32_t)i);
            if (JS_IsObject(item) && !JS_IsArray(item))
                prismic_map_object_fields(engine, candidate, item, rejected, 0);
            JS_FreeValue(engine->context, item);
        }
    }
    JS_FreeValue(engine->context, items);
}

static bool prismic_adapter(Engine *engine, EmbeddedCandidate *candidate,
                            JSValueConst page_props, size_t *rejected)
{
    JSValue doc = embedded_property(engine, page_props, "doc");
    if (!JS_IsObject(doc) || JS_IsArray(doc)) {
        JS_FreeValue(engine->context, doc);
        return false;
    }
    char *type = embedded_property_string(engine, doc, (const char *[]){"type"}, 1);
    JSValue data = embedded_property(engine, doc, "data");
    JSValue slices = embedded_property(engine, data, "slices");
    int64_t count = JS_IsArray(slices) ? json_array_length_for_context(engine->context, slices) : 0;
    bool ok = *type && count > 0 && embedded_route_matches(engine, page_props);
    if (!ok) {
        free(type);
        JS_FreeValue(engine->context, slices);
        JS_FreeValue(engine->context, data);
        JS_FreeValue(engine->context, doc);
        return false;
    }
    candidate->matched = true;
    free(candidate->adapter); candidate->adapter = d_strdup("prismic-slices");
    free(candidate->version); candidate->version = d_strdup("1");
    const char *title_names[] = {"title", "headline", "pageTitle"};
    char *title = embedded_property_string(engine, data, title_names, 3);
    if (*title) { free(candidate->title); candidate->title = title; }
    else free(title);
    for (int64_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
        JSValue slice = JS_GetPropertyUint32(engine->context, slices, (uint32_t)i);
        prismic_map_slice(engine, candidate, slice, rejected);
        JS_FreeValue(engine->context, slice);
    }
    free(type);
    JS_FreeValue(engine->context, slices);
    JS_FreeValue(engine->context, data);
    JS_FreeValue(engine->context, doc);
    return true;
}

static void storyblok_map_value(Engine *engine, EmbeddedCandidate *candidate,
                                JSValueConst value, size_t *rejected, unsigned depth)
{
    if (depth > 10 || candidate->nodes >= DISTILL_EMBEDDED_NODES) return;
    if (JS_IsArray(value)) {
        int64_t count = json_array_length_for_context(engine->context, value);
        for (int64_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, value, (uint32_t)i);
            storyblok_map_value(engine, candidate, item, rejected, depth + 1);
            JS_FreeValue(engine->context, item);
        }
        return;
    }
    if (!JS_IsObject(value)) return;
    embedded_map_object(engine, candidate, value, "storyblok", rejected, depth);
    const char *extra[] = {"attrs", "body", "blocks", "content", "items", "columns", "cards"};
    for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i) {
        JSValue child = embedded_property(engine, value, extra[i]);
        if (JS_IsArray(child) || (JS_IsObject(child) && !JS_IsString(child)))
            storyblok_map_value(engine, candidate, child, rejected, depth + 1);
        JS_FreeValue(engine->context, child);
    }
}

static bool storyblok_adapter(Engine *engine, EmbeddedCandidate *candidate,
                              JSValueConst page_props, size_t *rejected)
{
    JSValue story = embedded_property(engine, page_props, "story");
    if (!JS_IsObject(story) || JS_IsArray(story)) {
        JS_FreeValue(engine->context, story);
        return false;
    }
    JSValue content = embedded_property(engine, story, "content");
    JSValue blocks = embedded_property(engine, content, "blocks");
    int64_t count = JS_IsArray(blocks) ? json_array_length_for_context(engine->context, blocks) : 0;
    bool ok = count > 0 && embedded_route_matches(engine, page_props);
    if (!ok) {
        JS_FreeValue(engine->context, blocks);
        JS_FreeValue(engine->context, content);
        JS_FreeValue(engine->context, story);
        return false;
    }
    candidate->matched = true;
    free(candidate->adapter); candidate->adapter = d_strdup("storyblok-story");
    free(candidate->version); candidate->version = d_strdup("1");
    const char *title_names[] = {"name", "title", "headline"};
    char *title = embedded_property_string(engine, story, title_names, 3);
    if (*title) { free(candidate->title); candidate->title = title; }
    else free(title);
    for (int64_t i = 0; i < count && candidate->nodes < DISTILL_EMBEDDED_NODES; ++i) {
        JSValue block = JS_GetPropertyUint32(engine->context, blocks, (uint32_t)i);
        storyblok_map_value(engine, candidate, block, rejected, 0);
        JS_FreeValue(engine->context, block);
    }
    JS_FreeValue(engine->context, blocks);
    JS_FreeValue(engine->context, content);
    JS_FreeValue(engine->context, story);
    return true;
}

/* The embedded-state survey.
 *
 * Detection above answers "can the Folksam adapter use this?". That is the
 * wrong question to ask of the corpus, because the answer is no for every
 * site but one, and the record kept of the refusal is empty: detected true,
 * matched false, unknown_components [].
 *
 * This records what was actually on the page instead -- which state blobs a
 * site ships, how big they are, and what their top-level keys are called --
 * so the question "is a generic mapper worth building?" can be counted rather
 * than argued. It observes only: no candidate here is ever mapped, and
 * nothing it finds changes what the reader shows.
 *
 * Never record blob content, only its shape. These pages carry session state.
 */
#define DISTILL_SURVEY_KEYS 12u
#define DISTILL_SURVEY_SOURCES 24u

typedef struct {
    DBuffer out;
    bool first;
    size_t count;
} EmbeddedSurvey;

/* The assignment-style blobs, which are ordinary inline script rather than
   JSON and so never reach the adapter path at all. */
static const char *const survey_markers[] = {
    "ytInitialData",        "yt-initial-data",
    "ytInitialPlayerResponse", "yt-initial-player",
    "self.__next_f",        "next-flight",
    "__NUXT__",             "nuxt",
    "__INITIAL_STATE__",    "initial-state",
    "__PRELOADED_STATE__",  "preloaded-state",
    "__APOLLO_STATE__",     "apollo-state",
    "__remixContext",       "remix",
    "__sveltekit",          "sveltekit",
    "__NEXT_REDUX_STORE__", "next-redux",
    "__staticRouterHydrationData", "react-router",
};

/* The JSON object a `name = { ... }` assignment carries, without running it:
   from the first brace after the marker to the last brace in the statement. */
static char *survey_object_slice(const char *text, const char *marker)
{
    const char *at = strstr(text, marker);
    if (!at) return NULL;
    const char *open = strchr(at, '{');
    if (!open) return NULL;
    size_t depth = 0;
    bool in_string = false, escaped = false;
    for (const char *p = open; *p; ++p) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (*p == '\\') escaped = true;
            else if (*p == '"') in_string = false;
            continue;
        }
        if (*p == '"') in_string = true;
        else if (*p == '{') ++depth;
        else if (*p == '}' && --depth == 0)
            return d_strndup(open, (size_t)(p - open) + 1);
    }
    return NULL;
}

static void survey_add(Engine *engine, EmbeddedSurvey *survey, const char *kind,
                       const char *locator, const char *body, size_t bytes,
                       bool considered, bool mapped)
{
    if (survey->count >= DISTILL_SURVEY_SOURCES) return;
    ++survey->count;
    if (!survey->first) dbuf_puts(&survey->out, ",");
    survey->first = false;

    /* Top-level key names are the whole point: recurring key sets across the
       corpus are what a generic mapper would key off. */
    DBuffer keys; dbuf_init(&keys); dbuf_puts(&keys, "[");
    bool parsed_ok = false, first_key = true;
    if (body && bytes && bytes <= DISTILL_EMBEDDED_JSON_BYTES) {
        JSValue parsed = JS_ParseJSON(engine->context, body, strlen(body), "distill-survey.json");
        if (JS_IsException(parsed)) {
            JS_FreeValue(engine->context, JS_GetException(engine->context));
        } else if (JS_IsObject(parsed) && !JS_IsArray(parsed)) {
            parsed_ok = true;
            JSPropertyEnum *properties = NULL;
            uint32_t length = 0;
            if (JS_GetOwnPropertyNames(engine->context, &properties, &length, parsed,
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (uint32_t i = 0; i < length && i < DISTILL_SURVEY_KEYS; ++i) {
                    const char *name = JS_AtomToCString(engine->context, properties[i].atom);
                    if (name) {
                        if (!first_key) dbuf_puts(&keys, ",");
                        first_key = false;
                        char *quoted = json_quote(name); dbuf_puts(&keys, quoted); free(quoted);
                        JS_FreeCString(engine->context, name);
                    }
                }
                for (uint32_t i = 0; i < length; ++i)
                    JS_FreeAtom(engine->context, properties[i].atom);
                js_free(engine->context, properties);
            }
        } else if (JS_IsArray(parsed)) {
            parsed_ok = true;
        }
        JS_FreeValue(engine->context, parsed);
    }
    dbuf_puts(&keys, "]");
    char *key_json = dbuf_take(&keys);
    char *qkind = json_quote(kind), *qlocator = json_quote(locator);
    dbuf_printf(&survey->out,
                "{\"kind\":%s,\"locator\":%s,\"bytes\":%zu,\"parsed\":%s,\"considered\":%s,\"mapped\":%s,\"top_keys\":%s}",
                qkind, qlocator, bytes, parsed_ok ? "true" : "false",
                considered ? "true" : "false", mapped ? "true" : "false", key_json);
    free(qkind); free(qlocator); free(key_json);
}

/* Walks every script once. Cheap: a substring scan per marker, and a parse
   only for blobs inside the existing byte budget. */
static char *embedded_survey_json(Engine *engine, lxb_dom_node_t *root,
                                  const char *mapped_locator)
{
    EmbeddedSurvey survey = {.first = true};
    dbuf_init(&survey.out); dbuf_puts(&survey.out, "[");
    NodeVec scripts = find_selector(root, "script");
    for (size_t i = 0; i < scripts.length; ++i) {
        lxb_dom_element_t *element = lxb_dom_interface_element(scripts.items[i]);
        char *id = attr_value(element, "id");
        char *type_raw = attr_value(element, "type");
        char *type = d_lower(type_raw); free(type_raw);
        char *text = node_text(scripts.items[i]);
        size_t bytes = strlen(text);

        if (d_eq(id, "__NEXT_DATA__")) {
            char *body = d_trim(text);
            survey_add(engine, &survey, "next-data", "script#__NEXT_DATA__", body, strlen(body), true,
                       mapped_locator && d_eq(mapped_locator, "script#__NEXT_DATA__"));
            free(body);
        } else if (d_contains(type, "application/json") && bytes) {
            char *body = d_trim(text);
            char *locator = *id ? d_cat3("script#", id, "") : d_strdup("script[type=json]");
            survey_add(engine, &survey, "json-script", locator, body, strlen(body), true,
                       mapped_locator && d_eq(mapped_locator, locator));
            free(locator); free(body);
        } else if (!d_contains(type, "ld+json") && bytes) {
            /* Ordinary inline script: the assignment-style blobs live here and
               the adapter path never looks at them. */
            for (size_t m = 0; m < sizeof(survey_markers) / sizeof(survey_markers[0]); m += 2) {
                if (!strstr(text, survey_markers[m])) continue;
                char *body = survey_object_slice(text, survey_markers[m]);
                survey_add(engine, &survey, survey_markers[m + 1], survey_markers[m],
                           body, body ? strlen(body) : bytes, false, false);
                free(body);
                break;
            }
        }
        free(id); free(type); free(text);
    }
    free(scripts.items);
    dbuf_puts(&survey.out, "]");
    return dbuf_take(&survey.out);
}

static EmbeddedCandidate embedded_candidate(Engine *engine, lxb_dom_node_t *root,
                                             size_t *rejected)
{
    EmbeddedCandidate candidate;
    embedded_init(&candidate);
    NodeVec scripts = find_selector(root, "script");
    for (size_t i = 0; i < scripts.length && !candidate.matched; ++i) {
        lxb_dom_element_t *element = lxb_dom_interface_element(scripts.items[i]);
        char *id = attr_value(element, "id");
        char *type_raw = attr_value(element, "type");
        char *type = d_lower(type_raw);
        free(type_raw);
        bool candidate_script = d_eq(id, "__NEXT_DATA__") || d_contains(type, "application/json");
        char *locator = d_eq(id, "__NEXT_DATA__") ? d_strdup("script#__NEXT_DATA__")
                        : (*id ? d_cat3("script#", id, "") : d_strdup("script[type=json]"));
        free(id); free(type);
        if (!candidate_script) { free(locator); continue; }
        char *text = node_text(scripts.items[i]);
        if (strlen(text) > DISTILL_EMBEDDED_JSON_BYTES) { free(text); free(locator); continue; }
        char *body = d_trim(text); free(text);
        if (!*body) { free(body); free(locator); continue; }
        candidate.detected = true;
        if (!strstr(body, "\"pageProps\"")) {
            free(body);
            free(locator);
            continue;
        }
        JSValue parsed = JS_ParseJSON(engine->context, body, strlen(body), "distill-embedded.json");
        free(body);
        if (JS_IsException(parsed)) {
            JS_FreeValue(engine->context, JS_GetException(engine->context));
            free(locator);
            continue;
        }
        JSValue props = embedded_property(engine, parsed, "props");
        JSValue page_props = embedded_property(engine, props, "pageProps");
        if (JS_IsObject(page_props) && !JS_IsArray(page_props)) {
            JSValue page_data = embedded_property(engine, page_props, "pageData");
            JSValue data = embedded_property(engine, page_data, "data");
            JSValue content = embedded_property(engine, data, "pageContent");
            if (JS_IsArray(content) && embedded_route_matches(engine, page_props)) {
                candidate.matched = true;
                free(candidate.matched_locator); candidate.matched_locator = d_strdup(locator);
                free(candidate.adapter); candidate.adapter = d_strdup("folksam-page-content");
                free(candidate.version); candidate.version = d_strdup("1");
                JSValue meta = embedded_property(engine, page_data, "meta");
                const char *title_names[] = {"title", "headline", "pageTitle"};
                free(candidate.title); candidate.title = embedded_property_string(engine, meta, title_names, sizeof(title_names) / sizeof(*title_names));
                JS_FreeValue(engine->context, meta);
                int64_t count = json_array_length_for_context(engine->context, content);
                for (int64_t r = 0; r < count && candidate.nodes < DISTILL_EMBEDDED_NODES; ++r) {
                    JSValue region = JS_GetPropertyUint32(engine->context, content, (uint32_t)r);
                    embedded_map_region(engine, &candidate, region, rejected);
                    JS_FreeValue(engine->context, region);
                }
            }
            JS_FreeValue(engine->context, content);
            JS_FreeValue(engine->context, data);
            JS_FreeValue(engine->context, page_data);
            if (!candidate.matched && prismic_adapter(engine, &candidate, page_props, rejected)) {
                free(candidate.matched_locator); candidate.matched_locator = d_strdup(locator);
            }
            if (!candidate.matched && storyblok_adapter(engine, &candidate, page_props, rejected)) {
                free(candidate.matched_locator); candidate.matched_locator = d_strdup(locator);
            }
            if (candidate.matched) {
                JSValue menu = embedded_property(engine, page_props, "menuData");
                if (JS_IsObject(menu)) embedded_map_navigation(engine, &candidate, menu, rejected, 0);
                JS_FreeValue(engine->context, menu);
            }
        }
        JS_FreeValue(engine->context, page_props);
        JS_FreeValue(engine->context, props);
        JS_FreeValue(engine->context, parsed);
        free(locator);
    }
    free(scripts.items);
    dbuf_puts(&candidate.blocks, "]");
    dbuf_puts(&candidate.links, "]");
    dbuf_puts(&candidate.media, "]");
    dbuf_puts(&candidate.navigation, "]");
    return candidate;
}

static char *embedded_array_take(DBuffer *buffer)
{
    return dbuf_take(buffer);
}

static char *merge_json_arrays(Engine *engine, const char *primary, const char *extra,
                               const char *kind)
{
    JSValue left = JS_ParseJSON(engine->context, primary ? primary : "[]",
                                primary ? strlen(primary) : 2, "distill-array-left.json");
    JSValue right = JS_ParseJSON(engine->context, extra ? extra : "[]",
                                 extra ? strlen(extra) : 2, "distill-array-right.json");
    if (JS_IsException(left) || JS_IsException(right)) {
        if (JS_IsException(left)) JS_FreeValue(engine->context, JS_GetException(engine->context));
        if (JS_IsException(right)) JS_FreeValue(engine->context, JS_GetException(engine->context));
        JS_FreeValue(engine->context, left); JS_FreeValue(engine->context, right);
        return d_strdup(primary ? primary : "[]");
    }
    JSValue result = JS_NewArray(engine->context);
    StringVec keys = {0};
    int64_t out_index = 0;
    bool media = d_eq(kind, "media");
    const char *first_name = d_eq(kind, "blocks") ? "text" : "url";
    const char *second_name = d_eq(kind, "blocks") ? "href" : "text";
    JSValue arrays[] = {left, right};
    for (size_t a = 0; a < 2; ++a) {
        int64_t length = json_array_length_for_context(engine->context, arrays[a]);
        for (int64_t i = 0; i < length; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, arrays[a], (uint32_t)i);
            char *key = embedded_property_string(engine, item, &first_name, 1);
            if (!media) {
                JSValue value = embedded_property(engine, item, second_name);
                char *second = js_string(engine->context, value);
                JS_FreeValue(engine->context, value);
                char *combined = d_cat4(key, "\x1f", second, "");
                free(key); free(second);
                key = combined;
            }
            if (!embedded_has_key(&keys, key)) {
                string_vec_push(&keys, key);
                JS_SetPropertyUint32(engine->context, result, (uint32_t)out_index++, JS_DupValue(engine->context, item));
            } else free(key);
            JS_FreeValue(engine->context, item);
        }
    }
    JSValue serialized = JS_JSONStringify(engine->context, result, JS_UNDEFINED, JS_UNDEFINED);
    char *out = JS_IsException(serialized) ? d_strdup(primary ? primary : "[]") : js_string(engine->context, serialized);
    if (JS_IsException(serialized)) JS_FreeValue(engine->context, JS_GetException(engine->context));
    JS_FreeValue(engine->context, serialized); JS_FreeValue(engine->context, result);
    JS_FreeValue(engine->context, left); JS_FreeValue(engine->context, right);
    string_vec_free(&keys);
    return out;
}

static void free_readability(ReadabilityFields *fields)
{
    free(fields->title); free(fields->byline); free(fields->dir); free(fields->lang); free(fields->content); free(fields->text_content);
    free(fields->excerpt); free(fields->site_name); free(fields->published_time); *fields = (ReadabilityFields){0};
}

static char *readability_property(Engine *engine, JSValueConst object, const char *name, bool *nullish)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    bool is_null = JS_IsNull(value) || JS_IsUndefined(value);
    if (nullish) *nullish = is_null;
    char *out = is_null ? d_strdup("") : js_string(engine->context, value);
    JS_FreeValue(engine->context, value); return out;
}

static bool readability_void_tag(const char *name)
{
    const char *tags[] = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "param", "source", "track", "wbr"};
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i) if (d_eq(name, tags[i])) return true;
    return false;
}

static char *readability_snapshot(const char *html)
{
    DBuffer out; dbuf_init(&out);
    char *lower_html = d_lower(html ? html : "");
    bool wrapped = !d_contains(lower_html, "<html");
    free(lower_html);
    if (wrapped) dbuf_puts(&out, "<!DOCTYPE html><html><head></head><body>");
    for (size_t i = 0; html && html[i];) {
        if (html[i] != '<') { dbuf_append(&out, html + i, 1); ++i; continue; }
        const char *end = strchr(html + i, '>');
        if (!end) { dbuf_puts(&out, html + i); break; }
        size_t length = (size_t)(end - html - i + 1);
        char *tag = d_strndup(html + i, length);
        char *tag_lower = d_lower(tag);
        if (d_starts(tag_lower, "<!doctype")) {
            if (!wrapped) dbuf_puts(&out, "<!DOCTYPE html>");
            free(tag_lower); free(tag); i += length; continue;
        }
        free(tag_lower);
        size_t name_start = 1;
        while (name_start + 1 < length && d_isspace(tag[name_start])) ++name_start;
        if (name_start < length && tag[name_start] != '/' && tag[name_start] != '!' && tag[name_start] != '?') {
            size_t name_end = name_start;
            while (name_end < length && !d_isspace(tag[name_end]) && tag[name_end] != '/' && tag[name_end] != '>') ++name_end;
            char *raw_name = d_strndup(tag + name_start, name_end - name_start);
            char *name = d_lower(raw_name); free(raw_name);
            bool closed = length >= 3 && tag[length - 2] == '/';
            if (readability_void_tag(name) && !closed) {
                dbuf_append(&out, tag, length - 1); dbuf_puts(&out, "/> ");
                --out.length; out.data[out.length] = 0;
            } else dbuf_append(&out, tag, length);
            free(name);
        } else dbuf_append(&out, tag, length);
        free(tag); i += length;
    }
    if (wrapped) dbuf_puts(&out, "</body></html>");
    return dbuf_take(&out);
}

static ReadabilityFields run_readability(Engine *engine, const char *serialized)
{
    ReadabilityFields fields = {0};
    /* Both compiled at build time (embedded_js.h): read, then run. */
    uint64_t load_started = clock_ms();
    ++run_stats.readability_loads;
    JSValue code = JS_ReadObject(engine->context, distill_js_jsdomparser,
                                 distill_js_jsdomparser_size, JS_READ_OBJ_BYTECODE);
    JSValue result = JS_IsException(code) ? code : JS_EvalFunction(engine->context, code);
    if (JS_IsException(result)) { note_exception(engine, "Readability parser"); JS_FreeValue(engine->context, result); return fields; }
    JS_FreeValue(engine->context, result);
    code = JS_ReadObject(engine->context, distill_js_readability,
                         distill_js_readability_size, JS_READ_OBJ_BYTECODE);
    result = JS_IsException(code) ? code : JS_EvalFunction(engine->context, code);
    run_stats.readability_load_ms += clock_ms() - load_started;
    if (JS_IsException(result)) { note_exception(engine, "Readability"); JS_FreeValue(engine->context, result); return fields; }
    JS_FreeValue(engine->context, result);
    char *snapshot = readability_snapshot(serialized);
    JS_SetPropertyStr(engine->context, engine->global, "__distill_readability_html", js_str(engine->context, snapshot));
    JS_SetPropertyStr(engine->context, engine->global, "__distill_readability_url", js_str(engine->context, engine->base_url));
    const char *run = "(function(){var doc=new JSDOMParser().parse(__distill_readability_html,__distill_readability_url);return new Readability(doc,{disableJSONLD:false}).parse();})()";
    result = JS_Eval(engine->context, run, strlen(run), "distill-readability.js", JS_EVAL_TYPE_GLOBAL);
    free(snapshot);
    if (JS_IsException(result) || JS_IsNull(result) || JS_IsUndefined(result)) { if (JS_IsException(result)) note_exception(engine, "Readability.parse"); JS_FreeValue(engine->context, result); return fields; }
    fields.ok = true;
    fields.title = readability_property(engine, result, "title", NULL);
    fields.byline = readability_property(engine, result, "byline", &fields.byline_null);
    fields.dir = readability_property(engine, result, "dir", &fields.dir_null);
    fields.lang = readability_property(engine, result, "lang", &fields.lang_null);
    fields.content = readability_property(engine, result, "content", NULL);
    fields.text_content = readability_property(engine, result, "textContent", NULL);
    fields.excerpt = readability_property(engine, result, "excerpt", &fields.excerpt_null);
    fields.site_name = readability_property(engine, result, "siteName", &fields.site_name_null);
    fields.published_time = readability_property(engine, result, "publishedTime", &fields.published_time_null);
    JS_FreeValue(engine->context, result); return fields;
}

static char *sanitize_content(const char *html)
{
    DBuffer out; dbuf_init(&out);
    for (const char *p = html ? html : ""; *p;) {
        if (*p != '<') { dbuf_append(&out, p, 1); ++p; continue; }
        const char *end = strchr(p, '>'); if (!end) break;
        size_t length = (size_t)(end - p + 1); char *tag = d_strndup(p, length); char *lower = d_lower(tag);
        if (!d_contains(lower, "javascript:") && !d_contains(lower, "data:")) dbuf_append(&out, tag, length);
        free(tag); free(lower); p = end + 1;
    }
    return dbuf_take(&out);
}

/* The destination a block of text points at, if any. A front page is a list
   of headlines that are themselves links, and a headline stripped of its link
   is not usable information -- the reader shows the words but gives the reader
   no way to follow them. Look outwards first, because the common shape is an
   anchor wrapping the heading, then inwards for a heading containing a single
   link. */
static char *block_href(Engine *engine, lxb_dom_node_t *root, lxb_dom_node_t *node,
                        size_t *rejected)
{
    for (lxb_dom_node_t *up = node->parent; up; up = up->parent) {
        if (!is_element(up)) continue;
        char *tag = node_tag(up);
        bool anchor = d_eq(tag, "a");
        free(tag);
        if (!anchor) continue;
        char *raw = attr_value(lxb_dom_interface_element(up), "href");
        char *url = safe_uri(engine, raw, rejected);
        free(raw);
        if (*url) return url;
        free(url);
        break;
    }
    NodeVec inner = find_selector(node, "a");
    char *block_text = compact_text(node);
    char *found = d_strdup("");
    for (size_t i = 0; i < inner.length; ++i) {
        /* Only a block that is entirely one link gets the block-level href.
           A paragraph mentioning several links must stay text with its own
           inline links, not become one large link to the first of them. */
        char *link_text = compact_text(inner.items[i]);
        bool whole_block = d_eq(block_text, link_text);
        free(link_text);
        if (!whole_block) continue;
        char *raw = attr_value(lxb_dom_interface_element(inner.items[i]), "href");
        char *url = safe_uri(engine, raw, rejected);
        free(raw);
        if (*url) { free(found); found = url; break; }
        free(url);
    }
    free(block_text);
    free(inner.items);
    (void)root;
    return found;
}

/* The tags that carry a block of readable text. Shared so that the page-level
   list and the main-content list cannot drift apart on what counts as one. */
static const char *const kBlockTags[] = {
    "h1", "h2", "h3", "h4", "h5", "h6", "p", "pre", "blockquote", "li", "dt", "dd"
};

static bool block_tag(const char *tag)
{
    for (size_t i = 0; i < sizeof(kBlockTags) / sizeof(kBlockTags[0]); ++i)
        if (d_eq(tag, kBlockTags[i])) return true;
    return false;
}

/* The page's own statement about which part of itself the request asked for.

   A liveblog permalink, a forum thread anchored on one post, an item inside a
   catalogue: the URL names one thing and the document ships the whole stream
   around it. Readability is no help, because it scores the densest container
   and the densest container is the stream -- a DN Direkt permalink extracts
   all fifty posts, of which the requested one is 2.5% of the text. schema.org
   has a vocabulary for exactly this case and publishers that use it hand over
   a CSS selector for the requested item, so read that first. */
typedef struct {
    NodeVec nodes;    /* every element the locator matched, in document order */
    char *source;     /* how it was located */
    char *selector;   /* the selector that matched, when there was one */
    char *title;      /* the item's own headline */
    char *profile;    /* the profile that supplied the locator, when any */
    bool article_only;
} MainContent;

typedef struct {
    char *name;
    StringVec hosts;
    StringVec paths;
    StringVec containers;
    StringVec headings;
    char *title_source;
} MainContentProfile;

static void free_main_content(MainContent *item)
{
    free(item->nodes.items); free(item->source); free(item->selector); free(item->title);
    free(item->profile);
    *item = (MainContent){0};
}

static void free_main_content_profile(MainContentProfile *profile)
{
    free(profile->name);
    string_vec_free(&profile->hosts);
    string_vec_free(&profile->paths);
    string_vec_free(&profile->containers);
    string_vec_free(&profile->headings);
    free(profile->title_source);
    *profile = (MainContentProfile){0};
}

static const char *after_scheme(const char *url)
{
    if (d_starts(url, "https://")) return url + 8;
    if (d_starts(url, "http://")) return url + 7;
    return url;
}

static bool equal_ignoring_case(const char *a, size_t la, const char *b, size_t lb)
{
    if (la != lb) return false;
    for (size_t i = 0; i < la; ++i) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

/* Two spellings of one document. The record carries the canonical URL and the
   reader may have arrived by any equivalent spelling, so the scheme and a
   trailing slash are ignored: a record written http: for a page served https:
   is not a different page.

   The fragment counts only when the record uses one. A stream that gives each
   of its items an anchor is naming different items and the anchor is the whole
   difference between them; a request that merely arrived at some anchor of a
   record which claims no fragment is still at that record. */
static bool same_document_url(const char *record, const char *request)
{
    if (!record || !request) return false;
    const char *a = after_scheme(record), *b = after_scheme(request);
    size_t path_a = strcspn(a, "#"), path_b = strcspn(b, "#");
    size_t trimmed_a = path_a, trimmed_b = path_b;
    while (trimmed_a && a[trimmed_a - 1] == '/') --trimmed_a;
    while (trimmed_b && b[trimmed_b - 1] == '/') --trimmed_b;
    if (!trimmed_a || !equal_ignoring_case(a, trimmed_a, b, trimmed_b)) return false;
    if (!a[path_a]) return true;
    return equal_ignoring_case(a + path_a, strlen(a + path_a), b + path_b, strlen(b + path_b));
}

static char *json_ld_string(Engine *engine, JSValueConst object, const char *name)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    char *out = JS_IsString(value) ? js_string(engine->context, value) : d_strdup("");
    JS_FreeValue(engine->context, value);
    return out;
}

/* mainEntityOfPage is written either as a bare URL or as a WebPage object
   carrying @id; url is the older spelling of the same claim. */
static char *json_ld_page_url(Engine *engine, JSValueConst record)
{
    JSValue value = JS_GetPropertyStr(engine->context, record, "mainEntityOfPage");
    char *out = d_strdup("");
    if (JS_IsString(value)) { free(out); out = js_string(engine->context, value); }
    else if (JS_IsObject(value)) { free(out); out = json_ld_string(engine, value, "@id"); }
    JS_FreeValue(engine->context, value);
    if (!*out) { free(out); out = json_ld_string(engine, record, "url"); }
    return out;
}

/* hasPart names the region of the page a record occupies, as one object or an
   array of them. It is the same field publishers use to mark which part of a
   page is outside a paywall, so both uses arrive here. */
static char *json_ld_selector(Engine *engine, JSValueConst record)
{
    JSValue parts = JS_GetPropertyStr(engine->context, record, "hasPart");
    char *out = d_strdup("");
    if (JS_IsArray(parts)) {
        int64_t count = json_array_length_for_context(engine->context, parts);
        for (int64_t i = 0; i < count && !*out; ++i) {
            JSValue part = JS_GetPropertyUint32(engine->context, parts, (uint32_t)i);
            if (JS_IsObject(part)) { free(out); out = json_ld_string(engine, part, "cssSelector"); }
            JS_FreeValue(engine->context, part);
        }
    } else if (JS_IsObject(parts)) {
        free(out); out = json_ld_string(engine, parts, "cssSelector");
    }
    JS_FreeValue(engine->context, parts);
    return out;
}

static bool json_ld_record_matches(Engine *engine, JSValueConst record,
                                   char **selector, char **title)
{
    char *page = json_ld_page_url(engine, record);
    bool match = *page && (same_document_url(page, engine->base_url) ||
                           same_document_url(page, engine->source_url));
    free(page);
    if (!match) return false;
    char *found = json_ld_selector(engine, record);
    if (!*found) { free(found); return false; }
    free(*selector); *selector = found;
    free(*title); *title = json_ld_string(engine, record, "headline");
    if (!**title) { free(*title); *title = json_ld_string(engine, record, "name"); }
    return true;
}

/* Records nest: a @graph holds them, a LiveBlogPosting holds its updates, an
   ItemList holds its entries. Descend through the containers that are known to
   hold records rather than over every key, and cap the depth -- the block is
   page-controlled text. */
static bool json_ld_find_selector(Engine *engine, JSValueConst value,
                                  char **selector, char **title, int depth)
{
    if (depth > 4 || !JS_IsObject(value)) return false;
    if (JS_IsArray(value)) {
        int64_t count = json_array_length_for_context(engine->context, value);
        for (int64_t i = 0; i < count; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, value, (uint32_t)i);
            bool found = json_ld_find_selector(engine, item, selector, title, depth + 1);
            JS_FreeValue(engine->context, item);
            if (found) return true;
        }
        return false;
    }
    if (json_ld_record_matches(engine, value, selector, title)) return true;
    const char *containers[] = {"@graph", "liveBlogUpdate", "itemListElement", "mainEntity"};
    for (size_t c = 0; c < sizeof(containers) / sizeof(containers[0]); ++c) {
        JSValue child = JS_GetPropertyStr(engine->context, value, containers[c]);
        bool found = json_ld_find_selector(engine, child, selector, title, depth + 1);
        JS_FreeValue(engine->context, child);
        if (found) return true;
    }
    return false;
}

static void profile_strings_from_json(Engine *engine, JSValueConst object,
                                      const char *name, StringVec *out)
{
    JSValue value = JS_GetPropertyStr(engine->context, object, name);
    if (JS_IsString(value)) {
        string_vec_push(out, js_string(engine->context, value));
    } else if (JS_IsArray(value)) {
        int64_t count = json_array_length_for_context(engine->context, value);
        for (int64_t i = 0; i < count; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, value, (uint32_t)i);
            if (JS_IsString(item)) string_vec_push(out, js_string(engine->context, item));
            JS_FreeValue(engine->context, item);
        }
    }
    JS_FreeValue(engine->context, value);
}

static bool profile_glob_matches(const char *value, const char *pattern, bool fold_case)
{
    if (!value || !pattern) return false;
    while (*pattern) {
        if (*pattern == '*') {
            ++pattern;
            if (!*pattern) return true;
            for (const char *cursor = value;; ++cursor) {
                if (profile_glob_matches(cursor, pattern, fold_case)) return true;
                if (!*cursor) break;
            }
            return false;
        }
        char actual = *value++, wanted = *pattern++;
        if (fold_case) {
            if (actual >= 'A' && actual <= 'Z') actual = (char)(actual - 'A' + 'a');
            if (wanted >= 'A' && wanted <= 'Z') wanted = (char)(wanted - 'A' + 'a');
        }
        if (actual != wanted) return false;
        if (!actual) return true;
    }
    return *value == 0;
}

static bool profile_value_matches(const char *value, const StringVec *patterns,
                                  bool fold_case)
{
    if (!patterns->length) return true;
    for (size_t i = 0; i < patterns->length; ++i)
        if (profile_glob_matches(value, patterns->items[i], fold_case)) return true;
    return false;
}

static bool profile_matches_url(const MainContentProfile *profile, const char *url)
{
    char *host = d_lower(url_cookie_domain(url));
    char *path = url_path(url);
    bool matches = profile_value_matches(host, &profile->hosts, true) &&
                   profile_value_matches(path, &profile->paths, false);
    free(host);
    free(path);
    return matches;
}

static char *profile_file_stem(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && d_ieq(dot, ".json") ? d_strndup(name, (size_t)(dot - name)) : d_strdup(name);
}

static bool profile_from_json(Engine *engine, JSValueConst value, const char *filename,
                              const char *url, MainContentProfile *out)
{
    if (!JS_IsObject(value)) return false;
    MainContentProfile candidate = {0};
    candidate.name = json_ld_string(engine, value, "name");
    if (!*candidate.name) { free(candidate.name); candidate.name = profile_file_stem(filename); }

    JSValue match = JS_GetPropertyStr(engine->context, value, "match");
    if (JS_IsObject(match)) {
        profile_strings_from_json(engine, match, "hosts", &candidate.hosts);
        profile_strings_from_json(engine, match, "paths", &candidate.paths);
    }
    bool matches = profile_matches_url(&candidate, url);
    JS_FreeValue(engine->context, match);
    if (!matches) { free_main_content_profile(&candidate); return false; }

    JSValue main = JS_GetPropertyStr(engine->context, value, "main_content");
    if (JS_IsObject(main)) {
        profile_strings_from_json(engine, main, "containers", &candidate.containers);
        profile_strings_from_json(engine, main, "headings", &candidate.headings);
        candidate.title_source = json_ld_string(engine, main, "title");
    }
    JS_FreeValue(engine->context, main);
    if (!candidate.containers.length) {
        free_main_content_profile(&candidate);
        return false;
    }
    *out = candidate;
    return true;
}

static char *main_content_profile_directory(void)
{
    const char *configured = getenv("DISTILL_PROFILE_DIR");
    if (configured && *configured) return d_strdup(configured);
    char *installed = d_data_path("profiles", NULL);
    return installed ? installed : d_strdup("");
}

typedef struct {
    Engine *engine;
    const char *directory;
    const char *url;
    MainContentProfile *out;
    bool found;
} ProfileSearch;

static bool profile_candidate(void *opaque, const char *name, bool is_directory)
{
    ProfileSearch *search = opaque;
    size_t length = strlen(name);
    if (is_directory || length < 6 || !d_ieq(name + length - 5, ".json")) return true;
    char *path = d_cat3(search->directory, "/", name);
    size_t body_length = 0;
    char *body = d_read_file(path, &body_length);
    free(path);
    if (!body || !body_length) { free(body); return true; }
    Engine *engine = search->engine;
    JSValue parsed = JS_ParseJSON(engine->context, body, body_length, name);
    if (JS_IsException(parsed)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
    } else {
        search->found = profile_from_json(engine, parsed, name, search->url, search->out);
    }
    JS_FreeValue(engine->context, parsed);
    free(body);
    return !search->found;
}

static bool main_content_profile_load(Engine *engine, const char *url,
                                      MainContentProfile *out)
{
    char *directory = main_content_profile_directory();
    if (!*directory) { free(directory); return false; }
    ProfileSearch search = {engine, directory, url, out, false};
    d_fs_list(directory, profile_candidate, &search);
    free(directory);
    return search.found;
}

static bool main_content_candidate_matches(lxb_dom_node_t *root, lxb_dom_node_t *candidate,
                                            const char *wanted, const StringVec *headings,
                                            bool allow_title_suffix)
{
    if (hidden_node(root, candidate)) return false;
    const char *defaults[] = {"h1", "h2", "h3"};
    const char *const *selectors = headings && headings->length ? (const char *const *)headings->items : defaults;
    size_t count = headings && headings->length ? headings->length : sizeof(defaults) / sizeof(defaults[0]);
    for (size_t h = 0; h < count; ++h) {
        NodeVec found = find_selector(candidate, selectors[h]);
        for (size_t i = 0; i < found.length; ++i) {
            char *text = compact_text(found.items[i]);
            bool match = *text && d_eq(text, wanted);
            if (!match && allow_title_suffix && *text && d_starts(wanted, text)) {
                const char *suffix = wanted + strlen(text);
                match = d_starts(suffix, " - ") || d_starts(suffix, " – ") ||
                        d_starts(suffix, " — ") || d_starts(suffix, " | ");
            }
            free(text);
            if (match) { free(found.items); return true; }
        }
        free(found.items);
    }
    return false;
}

static bool main_content_try_headline(lxb_dom_node_t *root, const StringVec *profile_containers,
                                       const char *const *generic_containers,
                                       size_t generic_count, bool match_page_title,
                                       const char *wanted, const StringVec *headings,
                                       MainContent *item, const char *source,
                                       const char *profile_name)
{
    size_t count = profile_containers ? profile_containers->length : generic_count;
    for (size_t s = 0; s < count; ++s) {
        const char *selector = profile_containers ? profile_containers->items[s] : generic_containers[s];
        NodeVec candidates = find_selector(root, selector);
        for (size_t i = 0; i < candidates.length; ++i)
            if (main_content_candidate_matches(root, candidates.items[i], wanted, headings,
                                               match_page_title))
                node_vec_push(&item->nodes, candidates.items[i]);
        free(candidates.items);
        if (item->nodes.length) {
            item->source = d_strdup(source);
            item->profile = profile_name ? d_strdup(profile_name) : d_strdup("");
            char *h1[] = {"h1"};
            const StringVec article_headings = {.items = h1, .length = 1};
            item->article_only = match_page_title && item->nodes.length == 1 &&
                (d_eq(selector, "article") || d_eq(selector, "*[role=\"article\"]")) &&
                main_content_candidate_matches(root, item->nodes.items[0], wanted,
                                               &article_headings, true);
            return true;
        }
    }
    return false;
}

static char *document_title(lxb_dom_node_t *root);

/* The page still says what it is about even when it provides no usable
   selector. og:title or the document h1 names the requested item, and a
   semantic region containing that visible heading is strong evidence for the
   main content. Streams without such a heading fall through to JSON-LD. */
static MainContent main_content_by_headline(lxb_dom_node_t *root,
                                            const MainContentProfile *profile)
{
    MainContent item = {0};
    const StringVec *profile_containers = profile && profile->containers.length ? &profile->containers : NULL;
    if (profile_containers) {
        const char *title_source = profile->title_source && *profile->title_source
                                       ? profile->title_source : "og:title";
        char *wanted = profile_title_value(root, title_source);
        if (*wanted)
            main_content_try_headline(root, profile_containers, NULL, 0, false, wanted,
                                      &profile->headings, &item,
                                      "profile-headline", profile->name);
        if (item.nodes.length) {
            item.selector = d_strdup("");
            item.title = wanted;
            return item;
        }
        free(wanted);
    }

    /* Most article pages expose one semantic region, not a stream of sibling
       candidates. A matching visible headline is strong evidence there, so
       these generic candidates do not need the old multiple-candidate guard. */
    const char *generic_containers[] = {
        "article", "*[role=\"article\"]", "*[itemprop=\"articleBody\"]",
        "main", "*[role=\"main\"]", "*[data-selector=\"content-wrapper\"]", "section"
    };
    size_t generic_count = sizeof(generic_containers) / sizeof(generic_containers[0]);
    NodeVec mains = find_selector(root, "main");
    /* A section outside the main region is often an introduction or banner. */
    if (mains.length) --generic_count;
    free(mains.items);
    const char *title_sources[] = {"og:title", "document-title", "document-h1"};
    for (size_t t = 0; t < sizeof(title_sources) / sizeof(title_sources[0]); ++t) {
        bool match_page_title = t < 2;
        char *wanted = t == 1 ? document_title(root) : profile_title_value(root, title_sources[t]);
        if (!*wanted) { free(wanted); continue; }
        main_content_try_headline(root, NULL, generic_containers,
                                  generic_count, match_page_title, wanted, NULL, &item,
                                  "article-headline", NULL);
        if (item.nodes.length) {
            item.selector = d_strdup("");
            item.title = wanted;
            return item;
        }
        free(wanted);
    }
    return item;
}

static MainContent find_main_content(Engine *engine, lxb_dom_node_t *root,
                                     const MainContentProfile *profile)
{
    MainContent item = {0};
    /* An explicit site profile identifies the requested article region. Give
       that authorisation precedence over page-controlled JSON-LD hasPart
       selectors, which often point only at a paywall or ad wrapper. */
    if (profile && profile->containers.length) {
        item = main_content_by_headline(root, profile);
        if (item.nodes.length) return item;
        free_main_content(&item);
    }
    /* Prefer a visible semantic headline over page-controlled JSON-LD
       hasPart selectors. The latter often point only at a paywall or ad
       wrapper; retaining it as a fallback preserves liveblog extraction. */
    item = main_content_by_headline(root, NULL);
    if (item.nodes.length) return item;
    free_main_content(&item);
    char *selector = d_strdup(""), *title = d_strdup("");
    NodeVec scripts = find_selector(root, "script");
    for (size_t i = 0; i < scripts.length && !*selector; ++i) {
        lxb_dom_element_t *element = lxb_dom_interface_element(scripts.items[i]);
        char *type_raw = attr_value(element, "type");
        char *type = d_lower(type_raw);
        free(type_raw);
        bool ld = d_contains(type, "ld+json");
        free(type);
        if (!ld) continue;
        char *text = node_text(scripts.items[i]);
        char *body = d_trim(text);
        free(text);
        if (*body) {
            JSValue parsed = JS_ParseJSON(engine->context, body, strlen(body), "distill-ld.json");
            if (JS_IsException(parsed)) JS_FreeValue(engine->context, JS_GetException(engine->context));
            else json_ld_find_selector(engine, parsed, &selector, &title, 0);
            JS_FreeValue(engine->context, parsed);
        }
        free(body);
    }
    free(scripts.items);
    /* The selector is page-controlled and may name a region this document does
       not have, or use syntax the matcher does not implement. Either way the
       result is no match. */
    if (*selector) {
        NodeVec matched = find_selector(root, selector);
        for (size_t i = 0; i < matched.length; ++i)
            if (!hidden_node(root, matched.items[i])) node_vec_push(&item.nodes, matched.items[i]);
        free(matched.items);
        if (item.nodes.length) {
            item.source = d_strdup("json-ld-haspart");
            item.selector = selector;
            item.title = title;
            return item;
        }
        free(item.nodes.items);
        item.nodes = (NodeVec){0};
    }
    free(selector); free(title);
    return (MainContent){0};
}

/* A permalinked item commonly appears twice -- pinned at the top of the stream
   and again in its chronological place -- so the locator keeps every match and
   the whole set counts as the main content. That also settles the duplicate:
   both copies leave the remainder together. */
static bool main_content_holds(const MainContent *item, lxb_dom_node_t *node)
{
    if (!item) return false;
    for (lxb_dom_node_t *up = node; up; up = up->parent)
        for (size_t i = 0; i < item->nodes.length; ++i)
            if (item->nodes.items[i] == up) return true;
    return false;
}

static void remove_article_extras(lxb_dom_node_t *article)
{
    const char *selectors[] = {
        "nav", "footer", "#comments", ".comments", ".comments-area",
        "#related-posts", ".related-posts", ".related-articles"
    };
    for (size_t i = 0; i < sizeof(selectors) / sizeof(selectors[0]); ++i) {
        NodeVec extras = find_selector(article, selectors[i]);
        for (size_t j = 0; j < extras.length; ++j)
            if (extras.items[j] != article) lxb_dom_node_remove(extras.items[j]);
        free(extras.items);
    }
}

static bool node_within(lxb_dom_node_t *node, lxb_dom_node_t *ancestor)
{
    for (; node; node = node->parent)
        if (node == ancestor) return true;
    return false;
}

static void append_image_block(DBuffer *out, ImageReferences *images, lxb_dom_node_t *node,
                               bool *first)
{
    for (size_t i = 0; i < images->length; ++i) {
        ImageReference *image = &images->items[i];
        if (image->node != node || image->decorative) continue;
        if (!*first) dbuf_puts(out, ",");
        *first = false;
        char *url = json_quote(image->url);
        char *alt = json_quote(image->alt);
        char *caption = json_quote(image->caption);
        dbuf_printf(out, "{\"type\":\"image\",\"href\":%s,\"alt\":%s,\"caption\":%s}",
                    url, alt, caption);
        free(url); free(alt); free(caption);
        image->placed = true;
        return;
    }
}

/* One traversal for both block lists. It walks visible nodes in document
   order, stops at the first block element on each branch so nested blocks do
   not repeat their parent's words, and emits text runs from generic
   containers such as a product row made of spans. Images are optional: the
   promoted main-content list places them inline, while the page-level list
   leaves them to the media extractor. */
typedef struct {
    DBuffer text;
    char *href;
    lxb_dom_node_t *node;
} BlockInlineRun;

typedef struct {
    DBuffer *out;
    bool first;
    const NodeVec *forms;
    const NodeVec *tables;
    const NodeVec *links;
    const ImageReferences *images;
    bool article_only_media;
} SequenceBuild;

typedef struct {
    bool ordered;
    int counter;
} ListContext;

typedef struct {
    Engine *engine;
    lxb_dom_node_t *root;
    ImageReferences *images;
    size_t *rejected;
    DBuffer *out;
    bool first;
    const MainContent *main_item;
    bool include_main_flag;
    bool images_only;
    size_t chars;
    SequenceBuild *sequence;
    size_t block_index;
    ListContext lists[16];
    int list_depth;
    bool emit_list_metadata;
    bool emit_list_ordered;
    int emit_list_level;
    int emit_list_number;
} BlockWalk;

static bool block_skip_subtree(const char *tag)
{
    static const char *const tags[] = {
        "script", "style", "noscript", "template", "head", "title", "meta", "link",
        "base", "nav", "footer", "aside", "form", "table", "select", "option",
        "optgroup", "textarea", "input", "button", "svg", "canvas", "iframe",
        "video", "audio", "object", "embed", "source", "track", "map", "area",
        "datalist", "output", "progress", "meter"
    };
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i)
        if (d_eq(tag, tags[i])) return true;
    return false;
}

/* SVG <title>/<desc> nodes are accessibility metadata, not visible prose.
   Text extraction skips the whole svg subtree so an icon-only button does not
   turn into a button labelled by its icon's internal title. */
static void collect_text_without_svg(lxb_dom_node_t *node, DBuffer *out, bool skip_lists)
{
    if (!node) return;
    if (!is_element(node)) {
        if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
            char *text = node_text(node);
            dbuf_puts(out, text);
            free(text);
        } else {
            for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
                collect_text_without_svg(child, out, skip_lists);
        }
        return;
    }
    char *tag = node_tag(node);
    bool skip = d_eq(tag, "svg") || d_eq(tag, "script") || d_eq(tag, "style") ||
                d_eq(tag, "noscript") || d_eq(tag, "template") ||
                (skip_lists && (d_eq(tag, "ul") || d_eq(tag, "ol") || d_eq(tag, "dl")));
    free(tag);
    if (skip) return;
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
        collect_text_without_svg(child, out, skip_lists);
}

static char *compact_raw_text(const char *raw)
{
    DBuffer out;
    dbuf_init(&out);
    bool space = false;
    size_t length = strlen(raw ? raw : "");
    for (size_t i = 0; i < length;) {
        size_t whitespace = 0;
        const unsigned char *current = (const unsigned char *)raw + i;
        if (d_isspace((char)*current)) whitespace = 1;
        else if (i + 1 < length && current[0] == 0xc2 && current[1] == 0xa0) whitespace = 2;
        else if (i + 2 < length && current[0] == 0xe2 && current[1] == 0x80 &&
                 ((current[2] >= 0x80 && current[2] <= 0x8a) || current[2] == 0xaf)) whitespace = 3;
        else if (i + 2 < length && current[0] == 0xe3 && current[1] == 0x80 && current[2] == 0x80) whitespace = 3;
        if (whitespace) { if (out.length) space = true; i += whitespace; continue; }
        if (space && out.length) dbuf_puts(&out, " ");
        space = false;
        dbuf_append(&out, raw + i, 1);
        ++i;
    }
    return dbuf_take(&out);
}

static char *compact_text_without_svg(lxb_dom_node_t *node)
{
    DBuffer raw;
    dbuf_init(&raw);
    collect_text_without_svg(node, &raw, false);
    if (!raw.data) dbuf_puts(&raw, "");
    char *text = compact_raw_text(raw.data);
    dbuf_free(&raw);
    return text;
}

static char *compact_list_item_text(lxb_dom_node_t *node)
{
    DBuffer raw;
    dbuf_init(&raw);
    collect_text_without_svg(node, &raw, true);
    if (!raw.data) dbuf_puts(&raw, "");
    char *text = compact_raw_text(raw.data);
    dbuf_free(&raw);
    return text;
}

typedef struct {
    DBuffer parts;
    bool first;
    bool has_link;
    bool has_style;
} CellParts;

static char *compact_part_text(const char *raw, bool keep_leading)
{
    DBuffer out; dbuf_init(&out);
    bool space = false;
    size_t length = strlen(raw ? raw : "");
    for (size_t i = 0; i < length;) {
        size_t whitespace = 0;
        const unsigned char *current = (const unsigned char *)raw + i;
        if (d_isspace((char)*current)) whitespace = 1;
        else if (i + 1 < length && current[0] == 0xc2 && current[1] == 0xa0) whitespace = 2;
        else if (i + 2 < length && current[0] == 0xe2 && current[1] == 0x80 &&
                 ((current[2] >= 0x80 && current[2] <= 0x8a) || current[2] == 0xaf)) whitespace = 3;
        else if (i + 2 < length && current[0] == 0xe3 && current[1] == 0x80 && current[2] == 0x80) whitespace = 3;
        if (whitespace) { space = true; i += whitespace; continue; }
        if (space) {
            if (out.length || keep_leading) dbuf_puts(&out, " ");
            space = false;
        }
        dbuf_append(&out, raw + i, 1);
        ++i;
    }
    if (space && out.length) dbuf_puts(&out, " ");
    return dbuf_take(&out);
}

static void cell_parts_flush_text(CellParts *parts, DBuffer *run, unsigned style)
{
    char *raw = run->data ? dbuf_take(run) : d_strdup("");
    char *text = compact_part_text(raw, !parts->first);
    free(raw);
    dbuf_init(run);
    if (*text) {
        if (!parts->first) dbuf_puts(&parts->parts, ",");
        parts->first = false;
        char *q = json_quote(text);
        dbuf_printf(&parts->parts, "{\"text\":%s", q);
        free(q);
        static const struct { unsigned bit; const char *name; } styles[] = {
            {1u, "strong"}, {2u, "em"}, {4u, "code"}, {8u, "underline"},
            {16u, "strike"}, {32u, "sub"}, {64u, "sup"},
        };
        for (size_t i = 0; i < sizeof(styles) / sizeof(styles[0]); ++i) {
            if (style & styles[i].bit) {
                dbuf_printf(&parts->parts, ",\"%s\":true", styles[i].name);
                parts->has_style = true;
            }
        }
        dbuf_puts(&parts->parts, "}");
    }
    free(text);
}

static unsigned link_descendant_style_bits(lxb_dom_node_t *node)
{
    static const struct { const char *tag; unsigned bit; } tags[] = {
        {"strong", 1u}, {"b", 1u}, {"em", 2u}, {"i", 2u}, {"cite", 2u},
        {"var", 2u}, {"dfn", 2u}, {"code", 4u}, {"tt", 4u}, {"kbd", 4u},
        {"samp", 4u}, {"u", 8u}, {"ins", 8u}, {"s", 16u}, {"strike", 16u},
        {"del", 16u}, {"sub", 32u}, {"sup", 64u},
    };
    unsigned bits = 0;
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i) {
        if (bits & tags[i].bit) continue;
        NodeVec found = find_selector(node, tags[i].tag);
        if (found.length) bits |= tags[i].bit;
        free(found.items);
    }
    return bits;
}

static void collect_cell_parts(Engine *engine, lxb_dom_node_t *node, CellParts *parts,
                               DBuffer *run, unsigned style, bool skip_lists, size_t *rejected)
{
    if (!node) return;
    if (!is_element(node)) {
        if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
            char *text = node_text(node);
            dbuf_puts(run, text);
            free(text);
        } else {
            for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
                collect_cell_parts(engine, child, parts, run, style, skip_lists, rejected);
        }
        return;
    }
    char *tag = node_tag(node);
    bool skip = d_eq(tag, "svg") || d_eq(tag, "script") || d_eq(tag, "style") ||
                d_eq(tag, "noscript") || d_eq(tag, "template") || d_eq(tag, "table") ||
                (skip_lists && (d_eq(tag, "ul") || d_eq(tag, "ol") || d_eq(tag, "dl")));
    if (skip) { free(tag); return; }
    if (d_eq(tag, "br")) {
        dbuf_puts(run, " ");
        free(tag);
        return;
    }
    unsigned inner_style = style;
    if (d_eq(tag, "strong") || d_eq(tag, "b")) inner_style |= 1u;
    else if (d_eq(tag, "em") || d_eq(tag, "i") || d_eq(tag, "cite") ||
             d_eq(tag, "var") || d_eq(tag, "dfn")) inner_style |= 2u;
    else if (d_eq(tag, "code") || d_eq(tag, "tt") || d_eq(tag, "kbd") ||
             d_eq(tag, "samp")) inner_style |= 4u;
    else if (d_eq(tag, "u") || d_eq(tag, "ins")) inner_style |= 8u;
    else if (d_eq(tag, "s") || d_eq(tag, "strike") || d_eq(tag, "del")) inner_style |= 16u;
    else if (d_eq(tag, "sub")) inner_style |= 32u;
    else if (d_eq(tag, "sup")) inner_style |= 64u;
    if (inner_style != style) {
        cell_parts_flush_text(parts, run, style);
        for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
            collect_cell_parts(engine, child, parts, run, inner_style, skip_lists, rejected);
        cell_parts_flush_text(parts, run, inner_style);
        free(tag);
        return;
    }
    if (d_eq(tag, "a")) {
        char *raw = attr_value(lxb_dom_interface_element(node), "href");
        char *url = safe_uri(engine, raw, rejected);
        free(raw);
        char *text = compact_text_without_svg(node);
        if (*url && *text) {
            cell_parts_flush_text(parts, run, style);
            if (!parts->first) dbuf_puts(&parts->parts, ",");
            parts->first = false;
            unsigned link_style = style | link_descendant_style_bits(node);
            char *qt = json_quote(text), *qu = json_quote(url);
            dbuf_printf(&parts->parts, "{\"text\":%s,\"url\":%s", qt, qu);
            free(qt); free(qu);
            static const struct { unsigned bit; const char *name; } styles[] = {
                {1u, "strong"}, {2u, "em"}, {4u, "code"}, {8u, "underline"},
                {16u, "strike"}, {32u, "sub"}, {64u, "sup"},
            };
            for (size_t s = 0; s < sizeof(styles) / sizeof(styles[0]); ++s) {
                if (link_style & styles[s].bit) {
                    dbuf_printf(&parts->parts, ",\"%s\":true", styles[s].name);
                    parts->has_style = true;
                }
            }
            dbuf_puts(&parts->parts, "}");
            parts->has_link = true;
        } else {
            dbuf_puts(run, text);
        }
        free(url); free(text); free(tag);
        return;
    }
    free(tag);
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
        collect_cell_parts(engine, child, parts, run, style, skip_lists, rejected);
}

/* A search-result blockquote (Wiby and similar old-web engines) keeps the
   title link, a p.url and a p summary as siblings. Compacting the whole quote
   into one block made the URL and summary part of the title link; walking its
   children instead keeps each line separate and only the title clickable. */
static bool blockquote_is_search_result(lxb_dom_node_t *node)
{
    NodeVec paragraphs = find_selector(node, "p");
    bool found = false;
    for (size_t i = 0; i < paragraphs.length; ++i) {
        if (class_contains(lxb_dom_interface_element(paragraphs.items[i]), "url")) {
            found = true;
            break;
        }
    }
    free(paragraphs.items);
    return found;
}

static bool block_container_tag(const char *tag)
{
    static const char *const tags[] = {
        "html", "body", "div", "section", "article", "main", "header", "footer",
        "nav", "aside", "ul", "ol", "dl", "li", "figure", "details", "summary",
        "fieldset", "legend", "dialog"
    };
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i)
        if (d_eq(tag, tags[i])) return true;
    return false;
}

static char *compact_block_run(const char *raw)
{
    DBuffer out; dbuf_init(&out);
    bool space = false;
    size_t length = strlen(raw ? raw : "");
    for (size_t i = 0; i < length;) {
        size_t whitespace = 0;
        const unsigned char *current = (const unsigned char *)raw + i;
        if (d_isspace((char)*current)) whitespace = 1;
        else if (i + 1 < length && current[0] == 0xc2 && current[1] == 0xa0) whitespace = 2;
        else if (i + 2 < length && current[0] == 0xe2 && current[1] == 0x80 &&
                 ((current[2] >= 0x80 && current[2] <= 0x8a) || current[2] == 0xaf)) whitespace = 3;
        else if (i + 2 < length && current[0] == 0xe3 && current[1] == 0x80 && current[2] == 0x80) whitespace = 3;
        if (whitespace) { if (out.length) space = true; i += whitespace; continue; }
        if (space && out.length) dbuf_puts(&out, " ");
        space = false;
        dbuf_append(&out, raw + i, 1);
        ++i;
    }
    return dbuf_take(&out);
}

static size_t node_index_in_vec(const NodeVec *nodes, lxb_dom_node_t *node)
{
    if (!nodes) return SIZE_MAX;
    for (size_t i = 0; i < nodes->length; ++i)
        if (nodes->items[i] == node) return i;
    return SIZE_MAX;
}

static size_t sequence_media_index(const SequenceBuild *sequence, lxb_dom_node_t *node)
{
    if (!sequence || !sequence->images) return SIZE_MAX;
    size_t index = 0;
    for (size_t i = 0; i < sequence->images->length; ++i) {
        const ImageReference *image = &sequence->images->items[i];
        if (sequence->article_only_media && !image->in_main) continue;
        if (image->node == node) return index;
        ++index;
    }
    return SIZE_MAX;
}

static void sequence_emit(BlockWalk *walk, const char *kind, size_t index,
                          lxb_dom_node_t *node)
{
    if (!walk->sequence) return;
    SequenceBuild *sequence = walk->sequence;
    if (!sequence->first) dbuf_puts(sequence->out, ",");
    sequence->first = false;
    dbuf_printf(sequence->out, "{\"kind\":\"%s\",\"index\":%zu,\"main\":%s}",
                kind, index,
                main_content_holds(walk->main_item, node) ? "true" : "false");
}

static void sequence_walk_links(BlockWalk *walk, lxb_dom_node_t *node)
{
    if (!node || !walk->sequence || !walk->sequence->links) return;
    if (is_element(node)) {
        if (hidden_node(walk->root, node)) return;
        if (node->local_name == LXB_TAG_A) {
            size_t index = node_index_in_vec(walk->sequence->links, node);
            if (index != SIZE_MAX) sequence_emit(walk, "link", index, node);
        }
    }
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
        sequence_walk_links(walk, child);
}

static void block_walk_emit(BlockWalk *walk, const char *type, const char *text,
                            const char *href, const char *parts, lxb_dom_node_t *node)
{
    if (!text || !*text) return;
    if (!walk->first) dbuf_puts(walk->out, ",");
    walk->first = false;
    char *qt = json_quote(type), *qx = json_quote(text), *qh = json_quote(href ? href : "");
    dbuf_printf(walk->out, "{\"type\":%s,\"text\":%s,\"href\":%s", qt, qx, qh);
    if (parts && *parts) dbuf_printf(walk->out, ",\"parts\":[%s]", parts);
    if (d_eq(type, "li") && walk->emit_list_metadata)
        dbuf_printf(walk->out, ",\"list\":\"%s\",\"level\":%d,\"number\":%d",
                    walk->emit_list_ordered ? "ordered" : "bullet",
                    walk->emit_list_level, walk->emit_list_number);
    if (walk->include_main_flag)
        dbuf_printf(walk->out, ",\"main\":%s}",
                    main_content_holds(walk->main_item, node) ? "true" : "false");
    else
        dbuf_puts(walk->out, "}");
    walk->chars += strlen(text);
    free(qt); free(qx); free(qh);
    if (walk->sequence) {
        sequence_emit(walk, "block", walk->block_index, node);
        ++walk->block_index;
    }
}

static void block_walk_flush(BlockWalk *walk, BlockInlineRun *run)
{
    if (!run) return;
    if (!run->text.length) {
        free(run->href);
        run->href = NULL;
        run->node = NULL;
        return;
    }
    char *text = compact_block_run(run->text.data ? run->text.data : "");
    char *href = run->href;
    lxb_dom_node_t *node = run->node;
    run->href = NULL;
    run->node = NULL;
    dbuf_free(&run->text);
    dbuf_init(&run->text);
    if (*text) block_walk_emit(walk, "p", text, href ? href : "", NULL, node);
    free(text);
    free(href);
}

static void block_walk_append_text(BlockInlineRun *run, lxb_dom_node_t *node,
                                   const char *text)
{
    if (!text || !*text) return;
    if (!run->node) run->node = node;
    dbuf_puts(&run->text, text);
}

static void block_walk_note_href(BlockWalk *walk, BlockInlineRun *run,
                                 lxb_dom_node_t *node)
{
    if (run->href && *run->href) return;
    char *raw = attr_value(lxb_dom_interface_element(node), "href");
    char *url = safe_uri(walk->engine, raw, walk->rejected);
    free(raw);
    if (*url) { free(run->href); run->href = url; }
    else free(url);
}

static void block_walk_node(BlockWalk *walk, lxb_dom_node_t *node, bool at_item_root,
                            BlockInlineRun *run)
{
    if (!node) return;
    if (!is_element(node)) {
        if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
            if (!walk->images_only) {
                char *text = node_text(node);
                block_walk_append_text(run, node, text);
                free(text);
            }
            return;
        }
        for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
            block_walk_node(walk, child, false, run);
        return;
    }
    if (hidden_node(walk->root, node)) return;
    if (node->local_name == LXB_TAG_IMG) {
        if (walk->sequence && walk->sequence->images) {
            size_t index = sequence_media_index(walk->sequence, node);
            if (index != SIZE_MAX) sequence_emit(walk, "media", index, node);
        }
        if (walk->images) {
            block_walk_flush(walk, run);
            append_image_block(walk->out, walk->images, node, &walk->first);
        }
        return;
    }
    if (node->local_name == LXB_TAG_FIGCAPTION) return;
    char *tag = node_tag(node);
    if (!walk->images_only) {
        lxb_dom_element_t *element = lxb_dom_interface_element(node);
        bool action_button = d_eq(tag, "button");
        if (!action_button) {
            char *role = attr_value(element, "role");
            /* A role=button with a popup/disclosure attribute is a page
               popover trigger, not a standalone action the reader can replay. */
            action_button = d_eq(role, "button") &&
                            !has_attr(element, "aria-haspopup") &&
                            !has_attr(element, "aria-expanded");
            free(role);
        }
        if (action_button) {
            char *node_id = attr_value(element, "data-distill-node");
            if (*node_id) {
                char *text = compact_text_without_svg(node);
                if (*text) {
                    char *href = d_cat2("distill-action:", node_id);
                    block_walk_flush(walk, run);
                    block_walk_emit(walk, "button", text, href, NULL, node);
                    free(href);
                }
                free(text);
                free(node_id);
                free(tag);
                return;
            }
            free(node_id);
        }
    }
    if (walk->sequence && (d_eq(tag, "form") || d_eq(tag, "table"))) {
        size_t index = SIZE_MAX;
        if (d_eq(tag, "form")) {
            index = node_index_in_vec(walk->sequence->forms, node);
            if (index != SIZE_MAX) sequence_emit(walk, "form", index, node);
        } else {
            index = node_index_in_vec(walk->sequence->tables, node);
            if (index != SIZE_MAX) sequence_emit(walk, "table", index, node);
        }
        if (index == SIZE_MAX && d_eq(tag, "table")) {
            /* A layout table is not a table entry of its own; walk through it
               so its text and any real inner data table still appear. */
            for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
                block_walk_node(walk, child, false, run);
            block_walk_flush(walk, run);
            free(tag);
            return;
        }
        sequence_walk_links(walk, node);
        block_walk_flush(walk, run);
        free(tag);
        return;
    }
    if (block_skip_subtree(tag)) {
        if (walk->sequence && walk->sequence->links &&
            (d_eq(tag, "nav") || d_eq(tag, "footer") || d_eq(tag, "aside")))
            sequence_walk_links(walk, node);
        bool inline_control = d_eq(tag, "input") || d_eq(tag, "textarea") ||
                              d_eq(tag, "select") || d_eq(tag, "option") ||
                              d_eq(tag, "optgroup") || d_eq(tag, "datalist") ||
                              d_eq(tag, "output") || d_eq(tag, "progress") ||
                              d_eq(tag, "meter") || d_eq(tag, "source") ||
                              d_eq(tag, "track") || d_eq(tag, "map") ||
                              d_eq(tag, "area");
        if (!inline_control) block_walk_flush(walk, run);
        free(tag);
        return;
    }
    if (walk->images_only) {
        for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
            block_walk_node(walk, child, false, run);
        free(tag);
        return;
    }
    if (d_eq(tag, "ul") || d_eq(tag, "ol")) {
        block_walk_flush(walk, run);
        bool pushed = walk->list_depth < (int)(sizeof(walk->lists) / sizeof(walk->lists[0]));
        if (pushed) {
            int start = 1;
            if (d_eq(tag, "ol")) {
                char *raw = attr_value(lxb_dom_interface_element(node), "start");
                char *end = NULL;
                long value = *raw ? strtol(raw, &end, 10) : 0;
                if (end && end != raw && value >= 0 && value <= 1000000) start = (int)value;
                free(raw);
            }
            walk->lists[walk->list_depth++] =
                (ListContext){.ordered = d_eq(tag, "ol"), .counter = start - 1};
        }
        for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
            block_walk_node(walk, child, false, run);
        if (pushed) --walk->list_depth;
        block_walk_flush(walk, run);
        free(tag);
        return;
    }
    if (d_eq(tag, "li") && walk->list_depth > 0) {
        block_walk_flush(walk, run);
        ListContext *list = &walk->lists[walk->list_depth - 1];
        lxb_dom_element_t *element = lxb_dom_interface_element(node);
        char *raw_value = attr_value(element, "value");
        if (*raw_value) {
            char *end = NULL;
            long value = strtol(raw_value, &end, 10);
            if (end && end != raw_value && value >= 0 && value <= 1000000)
                list->counter = (int)value - 1;
        }
        free(raw_value);
        ++list->counter;
        walk->emit_list_metadata = true;
        walk->emit_list_ordered = list->ordered;
        walk->emit_list_level = walk->list_depth;
        walk->emit_list_number = list->ordered ? list->counter : 0;
        char *text = compact_list_item_text(node);
        if (*text) {
            char *href = block_href(walk->engine, walk->root, node, walk->rejected);
            CellParts parts = {0};
            dbuf_init(&parts.parts);
            parts.first = true;
            DBuffer part_run; dbuf_init(&part_run);
            collect_cell_parts(walk->engine, node, &parts, &part_run, 0, true, walk->rejected);
            cell_parts_flush_text(&parts, &part_run, 0);
            dbuf_free(&part_run);
            block_walk_emit(walk, "li", text, href,
                            (parts.has_link || parts.has_style) && parts.parts.data
                                ? parts.parts.data : NULL,
                            node);
            dbuf_free(&parts.parts);
            free(href);
        }
        free(text);
        walk->emit_list_metadata = false;
        for (lxb_dom_node_t *child = node->first_child; child; child = child->next) {
            if (!is_element(child)) continue;
            char *child_tag = node_tag(child);
            bool nested_list = d_eq(child_tag, "ul") || d_eq(child_tag, "ol");
            free(child_tag);
            if (nested_list) block_walk_node(walk, child, false, run);
        }
        block_walk_flush(walk, run);
        free(tag);
        return;
    }
    /* An entry wrapper can itself be a <li>. Do not collapse that wrapper
       into one reader-list-item; its heading and paragraphs are the readable
       blocks the promoted item is meant to preserve. */
    bool entry_list_wrapper = at_item_root && d_eq(tag, "li");
    bool result_quote = d_eq(tag, "blockquote") && blockquote_is_search_result(node);
    if (block_tag(tag) && !entry_list_wrapper && !result_quote) {
        block_walk_flush(walk, run);
        char *text = compact_text_without_svg(node);
        if (*text) {
            char *href = block_href(walk->engine, walk->root, node, walk->rejected);
            CellParts parts = {0};
            dbuf_init(&parts.parts);
            parts.first = true;
            DBuffer part_run; dbuf_init(&part_run);
            collect_cell_parts(walk->engine, node, &parts, &part_run, 0, false, walk->rejected);
            cell_parts_flush_text(&parts, &part_run, 0);
            dbuf_free(&part_run);
            block_walk_emit(walk, tag, text, href,
                            (parts.has_link || parts.has_style) && parts.parts.data
                                ? parts.parts.data : NULL,
                            node);
            dbuf_free(&parts.parts);
            free(href);
        }
        free(text);
        if ((walk->images && walk->images->length) ||
            (walk->sequence && walk->sequence->images)) {
            BlockWalk images_walk = *walk;
            images_walk.images_only = true;
            BlockInlineRun unused = {0};
            dbuf_init(&unused.text);
            for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
                block_walk_node(&images_walk, child, false, &unused);
            walk->first = images_walk.first;
            dbuf_free(&unused.text);
            free(unused.href);
        }
        free(tag);
        return;
    }
    if (block_container_tag(tag) || entry_list_wrapper || result_quote) {
        for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
            block_walk_node(walk, child, false, run);
        block_walk_flush(walk, run);
        free(tag);
        return;
    }
    if (d_eq(tag, "a")) block_walk_note_href(walk, run, node);
    if (d_eq(tag, "br")) {
        if (run->text.length) dbuf_puts(&run->text, " ");
        free(tag);
        return;
    }
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next)
        block_walk_node(walk, child, false, run);
    free(tag);
}

/* Returns the characters emitted. */
static size_t append_main_blocks(Engine *engine, DBuffer *out, lxb_dom_node_t *root,
                                 lxb_dom_node_t *node, ImageReferences *images,
                                 size_t *rejected, bool *first, bool at_item_root,
                                 bool images_only)
{
    BlockWalk walk = {
        .engine = engine, .root = root, .images = images, .rejected = rejected,
        .out = out, .first = *first, .images_only = images_only
    };
    BlockInlineRun run = {0};
    dbuf_init(&run.text);
    block_walk_node(&walk, node, at_item_root, &run);
    block_walk_flush(&walk, &run);
    dbuf_free(&run.text);
    free(run.href);
    *first = walk.first;
    return walk.chars;
}

/* Enough text that the located region is worth promoting. A selector that
   matched a share button or an empty wrapper is a selector we misread, and
   hoisting it would bury the page under a heading with nothing beneath it. */
#define DISTILL_MAIN_CONTENT_FLOOR 160

/* Promotion is for an item inside something larger, and that is a question of
   proportion rather than of whether a locator matched. A region holding most
   of the page's prose IS the page: there is nothing to lift it above, and
   lifting it would take an ordinary article away from Readability, which
   cleans up a body far better than walking its blocks does. Publishers mark
   the free part of a paywalled article with the same hasPart selector, so
   without this an article page would arrive here as often as a stream does. */
static bool main_content_is_a_minority(lxb_dom_node_t *root, const MainContent *item)
{
    if (!item->nodes.length) return false;
    size_t page_prose = visible_text_chars(root, "p");
    size_t item_prose = visible_text_chars(item->nodes.items[0], "p");
    /* The item's repeat appearances are the same item, so they are taken out
       of the page total rather than counted against it. A post that is pinned
       at the top and shown again in place would otherwise look twice as large
       a share of its own stream as it is. */
    for (size_t i = 1; i < item->nodes.length; ++i) {
        size_t copy = visible_text_chars(item->nodes.items[i], "p");
        page_prose = copy < page_prose ? page_prose - copy : 0;
    }
    return item_prose && item_prose * 2 <= page_prose;
}

static void append_blocks(Engine *engine, DBuffer *out, lxb_dom_node_t *root,
                          const MainContent *item, size_t *rejected,
                          SequenceBuild *sequence)
{
    BlockWalk walk = {
        .engine = engine, .root = root, .rejected = rejected, .out = out,
        .first = true, .main_item = item, .include_main_flag = true,
        .sequence = sequence
    };
    BlockInlineRun run = {0};
    dbuf_init(&run.text);
    dbuf_puts(out, "[");
    block_walk_node(&walk, root, false, &run);
    block_walk_flush(&walk, &run);
    dbuf_puts(out, "]");
    dbuf_free(&run.text);
    free(run.href);
}

/* The document's own title. Readability supplies one when it runs, but it
   returns nothing at all on pages it cannot parse -- which are exactly the
   pages where the reader has least else to show, and where labelling the tab
   "Untitled page" is least helpful. */
static char *document_title(lxb_dom_node_t *root)
{
    NodeVec titles = find_selector(root, "title");
    char *text = d_strdup("");
    for (size_t i = 0; i < titles.length; ++i) {
        free(text);
        text = compact_text(titles.items[i]);
        if (*text) break;
    }
    free(titles.items);
    if (!*text) { free(text); text = meta_value(root, "og:title"); }
    return text;
}

static lxb_dom_node_t *nearest_ancestor_tag(lxb_dom_node_t *node, const char *wanted)
{
    for (lxb_dom_node_t *up = node ? node->parent : NULL; up; up = up->parent) {
        if (!is_element(up)) continue;
        char *tag = node_tag(up);
        bool match = d_eq(tag, wanted);
        free(tag);
        if (match) return up;
    }
    return NULL;
}

static void collect_row_cells(lxb_dom_node_t *node, lxb_dom_node_t *row, NodeVec *out)
{
    for (lxb_dom_node_t *child = node ? node->first_child : NULL; child; child = child->next) {
        if (!is_element(child)) continue;
        char *tag = node_tag(child);
        bool cell = d_eq(tag, "th") || d_eq(tag, "td");
        free(tag);
        if (cell && nearest_ancestor_tag(child, "tr") == row) {
            node_vec_push(out, child);
            continue;
        }
        collect_row_cells(child, row, out);
    }
}

static int table_span_value(lxb_dom_element_t *element, const char *name)
{
    char *raw = attr_value(element, name);
    if (!*raw) { free(raw); return 1; }
    char *end = NULL;
    long value = strtol(raw, &end, 10);
    bool valid = end && end != raw;
    free(raw);
    if (!valid || value < 1) return 1;
    if (value > 1000) value = 1000;
    return (int)value;
}

static bool table_is_layout(lxb_dom_node_t *table)
{
    if (!is_element(table)) return true;
    lxb_dom_element_t *element = lxb_dom_interface_element(table);
    char *role = attr_value(element, "role");
    bool presentational = d_ieq(role, "presentation") || d_ieq(role, "none");
    free(role);
    if (presentational) return true;
    /* An outer table wrapping another table is a layout frame, not data. */
    NodeVec nested = find_selector(table, "table");
    bool has_nested = nested.length > 1;
    free(nested.items);
    if (has_nested) return true;
    NodeVec rows = find_selector(table, "tr");
    size_t row_count = 0, max_columns = 0;
    bool has_th = false;
    for (size_t r = 0; r < rows.length; ++r) {
        lxb_dom_node_t *row = rows.items[r];
        if (nearest_ancestor_tag(row, "table") != table) continue;
        ++row_count;
        NodeVec cells = {0};
        collect_row_cells(row, row, &cells);
        size_t columns = 0;
        for (size_t c = 0; c < cells.length; ++c) {
            lxb_dom_element_t *cell = lxb_dom_interface_element(cells.items[c]);
            columns += (size_t)table_span_value(cell, "colspan");
            char *cell_tag = node_tag(cells.items[c]);
            if (d_eq(cell_tag, "th")) has_th = true;
            free(cell_tag);
        }
        if (columns > max_columns) max_columns = columns;
        free(cells.items);
    }
    free(rows.items);
    NodeVec captions = find_selector(table, "caption");
    bool has_caption = captions.length > 0;
    free(captions.items);
    if (row_count < 2 || max_columns < 2) return true;
    char *border_raw = attr_value(element, "border");
    char *border = d_trim(border_raw);
    bool zero_border = d_eq(border, "0");
    bool has_border_attr = has_attr(element, "border");
    free(border);
    free(border_raw);
    bool legacy_layout = has_attr(element, "align") || has_attr(element, "bgcolor") ||
                         has_attr(element, "cellpadding") || has_attr(element, "cellspacing") ||
                         has_attr(element, "width");
    if (!has_th && !has_caption &&
        (zero_border || (!has_border_attr && legacy_layout)))
        return true;
    return false;
}

static bool table_is_extractable(lxb_dom_node_t *root, lxb_dom_node_t *table)
{
    if (hidden_node(root, table)) return false;
    if (table_is_layout(table)) return false;
    NodeVec rows = find_selector(table, "tr");
    bool has_content = false;
    for (size_t r = 0; r < rows.length && !has_content; ++r) {
        if (nearest_ancestor_tag(rows.items[r], "table") != table) continue;
        NodeVec cells = {0};
        collect_row_cells(rows.items[r], rows.items[r], &cells);
        for (size_t c = 0; c < cells.length; ++c) {
            char *text = compact_text_without_svg(cells.items[c]);
            if (*text) has_content = true;
            free(text);
            if (has_content) break;
        }
        free(cells.items);
    }
    free(rows.items);
    return has_content;
}

static char *table_json(Engine *engine, lxb_dom_node_t *root, size_t *rejected)
{
    DBuffer out; dbuf_init(&out); dbuf_puts(&out, "["); bool first_table = true;
    NodeVec tables = find_selector(root, "table");
    for (size_t i = 0; i < tables.length; ++i) {
        lxb_dom_node_t *table = tables.items[i];
        if (!table_is_extractable(root, table)) continue;

        NodeVec captions = find_selector(table, "caption");
        NodeVec rows = find_selector(table, "tr");
        DBuffer row_out; dbuf_init(&row_out);
        bool first_row = true, has_content = false;
        for (size_t r = 0; r < rows.length; ++r) {
            lxb_dom_node_t *row = rows.items[r];
            if (nearest_ancestor_tag(row, "table") != table) continue;
            NodeVec cells = {0};
            collect_row_cells(row, row, &cells);
            if (!cells.length) { free(cells.items); continue; }
            if (!first_row) dbuf_puts(&row_out, ",");
            first_row = false;
            dbuf_puts(&row_out, "[");
            for (size_t c = 0; c < cells.length; ++c) {
                if (c) dbuf_puts(&row_out, ",");
                lxb_dom_element_t *element = lxb_dom_interface_element(cells.items[c]);
                int colspan = table_span_value(element, "colspan");
                int rowspan = table_span_value(element, "rowspan");
                char *text = compact_text_without_svg(cells.items[c]);
                if (*text) has_content = true;
                CellParts parts = {0};
                dbuf_init(&parts.parts);
                parts.first = true;
                DBuffer run; dbuf_init(&run);
                collect_cell_parts(engine, cells.items[c], &parts, &run, 0, false, rejected);
                cell_parts_flush_text(&parts, &run, 0);
                dbuf_free(&run);
                if (colspan > 1 || rowspan > 1 || parts.has_link || parts.has_style) {
                    char *q = json_quote(text);
                    dbuf_printf(&row_out, "{\"text\":%s,\"colspan\":%d,\"rowspan\":%d,\"parts\":[",
                                q, colspan, rowspan);
                    free(q);
                    if (parts.parts.data) dbuf_puts(&row_out, parts.parts.data);
                    dbuf_puts(&row_out, "]}");
                } else {
                    char *q = json_quote(text);
                    dbuf_puts(&row_out, q);
                    free(q);
                }
                dbuf_free(&parts.parts);
                free(text);
            }
            dbuf_puts(&row_out, "]");
            free(cells.items);
        }
        free(rows.items);
        if (!has_content) {
            dbuf_free(&row_out);
            free(captions.items);
            continue;
        }
        if (!first_table) dbuf_puts(&out, ",");
        first_table = false;
        char *caption = captions.length ? compact_text(captions.items[0]) : d_strdup("");
        char *qc = json_quote(caption);
        dbuf_printf(&out, "{\"caption\":%s,\"rows\":[", qc);
        dbuf_puts(&out, row_out.data ? row_out.data : "");
        dbuf_puts(&out, "]}");
        free(qc); free(caption);
        dbuf_free(&row_out);
        free(captions.items);
    }
    free(tables.items); dbuf_puts(&out, "]"); return dbuf_take(&out);
}

static char *search_json(Engine *engine, lxb_dom_node_t *root, size_t *rejected)
{
    DBuffer out; dbuf_init(&out); dbuf_puts(&out, "["); bool first = true; NodeVec links = find_selector(root, "a");
    for (size_t i = 0; i < links.length; ++i) {
        if (hidden_node(root, links.items[i]) || !ancestor_class(links.items[i], "result")) continue;
        char *raw = attr_value(lxb_dom_interface_element(links.items[i]), "href"); char *url = safe_uri(engine, raw, rejected); free(raw);
        char *title = compact_text(links.items[i]); char *snippet = compact_text(links.items[i]->parent); if (d_eq(snippet, title)) { free(snippet); snippet = d_strdup(""); }
        if (!*url || !*title) { free(url); free(title); free(snippet); continue; }
        if (!first) dbuf_puts(&out, ","); first = false;
        char *qt = json_quote(title), *qu = json_quote(url), *qs = json_quote(snippet);
        dbuf_printf(&out, "{\"title\":%s,\"url\":%s,\"snippet\":%s}", qt, qu, qs); free(qt); free(qu); free(qs); free(url); free(title); free(snippet);
    }
    free(links.items); dbuf_puts(&out, "]"); return dbuf_take(&out);
}

static char *google_result_target(const char *url)
{
    if (!google_page_url(url, "/url")) return d_strdup(url);

    const char *query = strpbrk(url, "?#");
    if (!query || *query != '?') return NULL;
    for (const char *param = query + 1; *param;) {
        size_t length = strcspn(param, "&#");
        size_t key = d_starts(param, "url=") ? 4 : d_starts(param, "q=") ? 2 : 0;
        if (key && length > key) {
            char *encoded = d_strndup(param + key, length - key);
            char *target = d_xmalloc(length - key + 1);
            size_t decoded = percent_decode(target, encoded);
            free(encoded);
            if (strlen(target) == decoded && is_http_url(target) &&
                strcspn(target, " \t\r\n") == decoded)
                return target;
            free(target);
        }
        if (param[length] != '&') break;
        param += length + 1;
    }
    return NULL;
}

static char *google_result_snippet(lxb_dom_node_t *root, lxb_dom_node_t *heading,
                                   lxb_dom_node_t *region)
{
    for (lxb_dom_node_t *node = heading->parent; node && node != region; node = node->parent) {
        if (!selector_match(node, ".MjjYud") && !selector_match(node, ".Ww4FFb") &&
            !selector_match(node, ".g"))
            continue;
        NodeVec snippets = find_selector(node, ".VwiC3b");
        char *snippet = snippets.length == 1 && !hidden_node(root, snippets.items[0])
                            ? compact_text(snippets.items[0]) : d_strdup("");
        free(snippets.items);
        return snippet;
    }
    return d_strdup("");
}

static char *google_results_json(Engine *engine, lxb_dom_node_t *root, size_t *count)
{
    NodeVec regions = find_selector(root, "#rso");
    DBuffer out;
    dbuf_init(&out);
    dbuf_puts(&out, "[");
    /* Google exposes result titles as level-three headings. Limit the walk
       to the results region to keep navigation and filter links out. */
    for (size_t r = 0; r < regions.length; ++r) {
        lxb_dom_node_t *region = regions.items[r];
        NodeVec headings = find_selector(region, "h3");
        for (size_t i = 0; i < headings.length; ++i) {
            lxb_dom_node_t *heading = headings.items[i];
            if (hidden_node(root, heading)) continue;
            lxb_dom_node_t *link = heading->parent;
            while (link && link != region && !selector_match(link, "a[href]")) link = link->parent;
            if (link == region || !link) continue;

            char *href = attr_value(lxb_dom_interface_element(link), "href");
            char *resolved = safe_uri(engine, href, NULL);
            free(href);
            char *url = google_result_target(resolved);
            free(resolved);
            char *title = compact_text(heading);
            if (url && is_http_url(url) && !google_page_url(url, "/search") && *title) {
                char *snippet = google_result_snippet(root, heading, region);
                char *qt = json_quote(title), *qu = json_quote(url), *qs = json_quote(snippet);
                if (*count) dbuf_puts(&out, ",");
                ++*count;
                dbuf_printf(&out, "{\"title\":%s,\"url\":%s,\"snippet\":%s}", qt, qu, qs);
                free(qt); free(qu); free(qs); free(snippet);
            }
            free(url);
            free(title);
        }
        free(headings.items);
    }
    free(regions.items);
    dbuf_puts(&out, "]");
    return dbuf_take(&out);
}

static void append_form_options_json(lxb_dom_node_t *select, DBuffer *out)
{
    NodeVec options = find_selector(select, "option");
    dbuf_puts(out, "[");
    for (size_t i = 0; i < options.length; ++i) {
        lxb_dom_element_t *option = lxb_dom_interface_element(options.items[i]);
        char *value = attr_value(option, "value");
        char *label = compact_text(options.items[i]);
        if (!*value) {
            free(value);
            value = d_strdup(label);
        }
        if (i) dbuf_puts(out, ",");
        char *quoted_value = json_quote(value);
        char *quoted_label = json_quote(label);
        dbuf_printf(out, "{\"value\":%s,\"label\":%s,\"selected\":%s,\"disabled\":%s}",
                    quoted_value, quoted_label,
                    has_attr(option, "selected") ? "true" : "false",
                    has_attr(option, "disabled") ? "true" : "false");
        free(quoted_value);
        free(quoted_label);
        free(value);
        free(label);
    }
    free(options.items);
    dbuf_puts(out, "]");
}

typedef struct {
    lxb_dom_node_t *node;
    char *id;
    char *action;
    char *method;
    char *enctype;
} FormRecord;

typedef struct {
    lxb_dom_node_t *node;
    size_t form;
} FormControlRef;

/* A form with neither an action nor a method declares no submission target or
   transport of its own; on modern pages it is usually a signup or search box
   wired entirely by script. Rendering it as a GET back to the current article
   would only produce a dead control. */
static bool form_has_submission(lxb_dom_node_t *node)
{
    if (!is_element(node)) return false;
    lxb_dom_element_t *form = lxb_dom_interface_element(node);
    return has_attr(form, "action") || has_attr(form, "method");
}

/* Forms are emitted in document order, and each form's fields follow the
   document's control order rather than grouping by tag. A control's form
   attribute names its owner even when the control sits outside that form. */
static char *forms_json(Engine *engine, lxb_dom_node_t *root, size_t *rejected)
{
    DBuffer out;
    dbuf_init(&out);
    dbuf_puts(&out, "[");
    NodeVec form_nodes = find_selector(root, "form");
    FormRecord *records = d_xcalloc(form_nodes.length ? form_nodes.length : 1, sizeof(*records));
    size_t record_count = 0;
    for (size_t i = 0; i < form_nodes.length; ++i) {
        if (hidden_node(root, form_nodes.items[i]) ||
            !form_has_submission(form_nodes.items[i])) continue;
        FormRecord *record = &records[record_count++];
        lxb_dom_element_t *form = lxb_dom_interface_element(form_nodes.items[i]);
        record->node = form_nodes.items[i];
        record->id = attr_value(form, "id");
        char *raw = attr_value(form, "action");
        record->action = safe_uri(engine, raw, rejected);
        free(raw);
        if (!*record->action) { free(record->action); record->action = d_strdup(engine->base_url); }
        char *method_raw = attr_value(form, "method");
        record->method = d_lower(method_raw);
        free(method_raw);
        if (!*record->method) { free(record->method); record->method = d_strdup("get"); }
        char *enctype = attr_value(form, "enctype");
        if (*enctype) record->enctype = enctype;
        else { free(enctype); record->enctype = d_strdup("application/x-www-form-urlencoded"); }
    }

    NodeVec all = find_selector(root, "*");
    FormControlRef *controls = d_xcalloc(all.length ? all.length : 1, sizeof(*controls));
    size_t control_count = 0;
    for (size_t i = 0; i < all.length; ++i) {
        lxb_dom_node_t *node = all.items[i];
        char *tag = node_tag(node);
        bool control_tag = d_eq(tag, "input") || d_eq(tag, "textarea") ||
                           d_eq(tag, "select") || d_eq(tag, "button");
        free(tag);
        if (!control_tag || hidden_node(root, node)) continue;
        lxb_dom_element_t *element = lxb_dom_interface_element(node);
        char *owner_attr = attr_value(element, "form");
        size_t owner = SIZE_MAX;
        if (*owner_attr) {
            for (size_t f = 0; f < record_count; ++f)
                if (d_eq(records[f].id, owner_attr)) { owner = f; break; }
        } else {
            for (lxb_dom_node_t *up = node->parent; up; up = up->parent) {
                if (!is_element(up)) continue;
                char *up_tag = node_tag(up);
                bool is_form = d_eq(up_tag, "form");
                free(up_tag);
                if (!is_form) continue;
                for (size_t f = 0; f < record_count; ++f)
                    if (records[f].node == up) { owner = f; break; }
                break;
            }
        }
        free(owner_attr);
        if (owner == SIZE_MAX) continue;
        controls[control_count++] = (FormControlRef){node, owner};
    }
    free(all.items);

    for (size_t form_index = 0; form_index < record_count; ++form_index) {
        FormRecord *record = &records[form_index];
        if (form_index) dbuf_puts(&out, ",");
        char *q = json_quote(record->action);
        dbuf_printf(&out, "{\"action\":%s,\"method\":", q);
        free(q);
        q = json_quote(record->method);
        dbuf_puts(&out, q);
        free(q);
        q = json_quote(record->enctype);
        dbuf_printf(&out, ",\"enctype\":%s,\"fields\":[", q);
        free(q);
        bool first_field = true;
        for (size_t c = 0; c < control_count; ++c) {
            if (controls[c].form != form_index) continue;
            lxb_dom_node_t *field_node = controls[c].node;
            lxb_dom_element_t *field = lxb_dom_interface_element(field_node);
            char *tag = node_tag(field_node);
            char *name = attr_value(field, "name");
            char *type_raw = attr_value(field, "type");
            char *type = d_lower(type_raw);
            free(type_raw);
            if (!*type) {
                free(type);
                type = d_strdup(d_eq(tag, "button") ? "submit" : d_eq(tag, "input") ? "text" : tag);
            }
            char *value = attr_value(field, "value");
            if (!*value) {
                free(value);
                value = d_eq(tag, "textarea") ? node_text(field_node) : compact_text(field_node);
            }
            char *caption = compact_text(field_node);
            char *placeholder = attr_value(field, "placeholder");
            char *id = attr_value(field, "id");
            char *label = d_strdup("");
            NodeVec labels = find_selector(root, "label");
            for (size_t l = 0; l < labels.length; ++l) {
                char *for_id = attr_value(lxb_dom_interface_element(labels.items[l]), "for");
                if ((*id && d_eq(id, for_id)) || labels.items[l] == field_node->parent) {
                    free(label);
                    label = compact_text(labels.items[l]);
                    free(for_id);
                    break;
                }
                free(for_id);
            }
            free(labels.items);
            free(id);
            if (!*label) { free(label); label = attr_value(field, "aria-label"); }

            char *formaction_raw = attr_value(field, "formaction");
            char *formaction = *formaction_raw ? safe_uri(engine, formaction_raw, rejected) : d_strdup("");
            free(formaction_raw);
            char *formmethod_raw = attr_value(field, "formmethod");
            char *formmethod = d_lower(formmethod_raw);
            free(formmethod_raw);
            char *formenctype = attr_value(field, "formenctype");

            if (!first_field) dbuf_puts(&out, ",");
            first_field = false;
            char *ql = json_quote(label), *qn = json_quote(name), *qt = json_quote(type);
            char *qv = json_quote(value), *qc = json_quote(caption), *qp = json_quote(placeholder);
            dbuf_printf(&out, "{\"label\":%s,\"name\":%s,\"type\":%s,\"value\":%s,"
                        "\"caption\":%s,\"placeholder\":%s,\"checked\":%s,\"disabled\":%s,\"required\":%s",
                        ql, qn, qt, qv, qc, qp,
                        has_attr(field, "checked") ? "true" : "false",
                        has_attr(field, "disabled") ? "true" : "false",
                        has_attr(field, "required") ? "true" : "false");
            if (*formaction) { char *qa = json_quote(formaction); dbuf_printf(&out, ",\"formaction\":%s", qa); free(qa); }
            if (*formmethod) { char *qm = json_quote(formmethod); dbuf_printf(&out, ",\"formmethod\":%s", qm); free(qm); }
            if (*formenctype) { char *qe = json_quote(formenctype); dbuf_printf(&out, ",\"formenctype\":%s", qe); free(qe); }
            dbuf_puts(&out, ",\"options\":");
            if (d_eq(tag, "select")) append_form_options_json(field_node, &out);
            else dbuf_puts(&out, "[]");
            dbuf_puts(&out, "}");
            free(ql); free(qn); free(qt); free(qv); free(qc); free(qp);
            free(label); free(name); free(type); free(value); free(caption); free(placeholder);
            free(formaction); free(formmethod); free(formenctype); free(tag);
        }
        dbuf_puts(&out, "]}");
    }
    free(controls);
    free(form_nodes.items);
    for (size_t i = 0; i < record_count; ++i) {
        free(records[i].id); free(records[i].action); free(records[i].method); free(records[i].enctype);
    }
    free(records);
    dbuf_puts(&out, "]");
    return dbuf_take(&out);
}

/* Seconds from the spellings pages actually use: a bare number, or an ISO-8601
   duration. Unknown stays 0 rather than guessing -- the reader shows an
   indeterminate bar for 0, which is honest, and a wrong number is not. */
static double media_duration_seconds(const char *value)
{
    if (!value || !*value) return 0;
    while (*value == ' ') ++value;
    if (*value != 'P' && *value != 'p') {
        char *end = NULL;
        double seconds = d_strtod(value, &end);
        if (end == value || seconds < 0) return 0;
        /* HH:MM:SS, the other spelling that turns up in data- attributes. */
        if (end && *end == ':') {
            double parts[3] = {seconds, 0, 0}; size_t count = 1;
            while (*end == ':' && count < 3) {
                const char *next = end + 1; char *stop = NULL;
                double part = d_strtod(next, &stop);
                if (stop == next) break;
                parts[count++] = part; end = stop;
            }
            if (count == 2) return parts[0] * 60 + parts[1];
            if (count == 3) return parts[0] * 3600 + parts[1] * 60 + parts[2];
        }
        return seconds;
    }
    double total = 0; bool time_part = false;
    for (const char *at = value + 1; *at; ++at) {
        if (*at == 'T' || *at == 't') { time_part = true; continue; }
        char *end = NULL;
        double amount = d_strtod(at, &end);
        if (end == at) break;
        switch (*end) {
            case 'H': case 'h': total += amount * 3600; break;
            case 'M': case 'm': total += time_part ? amount * 60 : amount * 2592000; break;
            case 'S': case 's': total += amount; break;
            case 'D': case 'd': total += amount * 86400; break;
            default: return total;
        }
        at = end;
    }
    return total;
}

/* A declared type wins; otherwise the extension is the only hint there is.
   Both are hints, never a decision -- see media_is_playable. */
static char *media_mime(const char *declared, const char *url)
{
    if (declared && *declared) {
        char *out = d_lower(declared);
        char *semicolon = strchr(out, ';');
        if (semicolon) *semicolon = '\0';
        return out;
    }
    static const char *const known[] = {
        ".mp3", "audio/mpeg", ".m4a", "audio/mp4", ".aac", "audio/aac",
        ".oga", "audio/ogg", ".ogg", "audio/ogg", ".opus", "audio/opus",
        ".wav", "audio/wav", ".flac", "audio/flac",
        ".mp4", "video/mp4", ".m4v", "video/mp4", ".webm", "video/webm",
        ".ogv", "video/ogg", ".mov", "video/quicktime",
        ".m3u8", "application/vnd.apple.mpegurl", ".mpd", "application/dash+xml",
    };
    char *lower = d_lower(url ? url : "");
    size_t length = strcspn(lower, "?#");
    char *out = d_strdup("");
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i += 2) {
        size_t suffix = strlen(known[i]);
        if (length > suffix && memcmp(lower + length - suffix, known[i], suffix) == 0) {
            free(out); out = d_strdup(known[i + 1]); break;
        }
    }
    free(lower);
    return out;
}

/* A manifest is a playlist of segments, not a file. Offering to download one
   would hand the user a few kilobytes of XML and call it a video. */
static bool media_is_manifest(const char *mime, const char *url)
{
    if (d_contains(mime, "mpegurl") || d_contains(mime, "dash+xml")) return true;
    char *lower = d_lower(url ? url : "");
    size_t length = strcspn(lower, "?#");
    bool manifest = (length > 5 && memcmp(lower + length - 5, ".m3u8", 5) == 0) ||
                    (length > 4 && memcmp(lower + length - 4, ".mpd", 4) == 0);
    free(lower);
    return manifest;
}

/* The decoders the audio core actually ships: WAV, MP3, FLAC. Anything else
   is a download, and the card must not offer a Play it cannot honour. */
static bool media_is_playable(const char *mime)
{
    static const char *const playable[] = {
        "audio/mpeg", "audio/mp3", "audio/wav", "audio/x-wav", "audio/wave",
        "audio/vnd.wave", "audio/flac", "audio/x-flac",
    };
    for (size_t i = 0; i < sizeof(playable) / sizeof(playable[0]); ++i)
        if (d_eq(mime, playable[i])) return true;
    return false;
}

/* The file behind a media element, wherever the page put it. A <video> or
   <audio> carrying only <source> children is the common form, and reading the
   src attribute alone left those cards pointing at nothing. */
static char *media_source_url(Engine *engine, lxb_dom_node_t *node,
                              char **declared_type, size_t *rejected)
{
    lxb_dom_element_t *element = lxb_dom_interface_element(node);
    char *raw = attr_value(element, "src");
    char *url = safe_uri(engine, raw, rejected);
    free(raw);
    if (*url) { if (declared_type) *declared_type = attr_value(element, "type"); return url; }
    free(url);
    for (lxb_dom_node_t *child = node->first_child; child; child = child->next) {
        char *tag = node_tag(child);
        bool source = d_eq(tag, "source");
        free(tag);
        if (!source) continue;
        lxb_dom_element_t *candidate = lxb_dom_interface_element(child);
        char *candidate_raw = attr_value(candidate, "src");
        char *candidate_url = safe_uri(engine, candidate_raw, rejected);
        free(candidate_raw);
        if (!*candidate_url) { free(candidate_url); continue; }
        if (declared_type) *declared_type = attr_value(candidate, "type");
        return candidate_url;
    }
    if (declared_type) *declared_type = d_strdup("");
    return d_strdup("");
}

/* The last path segment: what a file is called when nothing else names it. */
static char *media_file_name(const char *url)
{
    const char *tail = url ? strrchr(url, '/') : NULL;
    char *name = d_strdup(tail && tail[1] ? tail + 1 : "audio");
    char *cut = strpbrk(name, "?#");
    if (cut) *cut = '\0';
    if (!*name) { free(name); name = d_strdup("audio"); }
    return name;
}

/* Pages spell a duration in whichever attribute their player wanted. */
static char *media_duration_attr(lxb_dom_element_t *element)
{
    const char *names[] = {"data-duration", "duration", "data-length"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        char *value = attr_value(element, names[i]);
        if (*value) return value;
        free(value);
    }
    return d_strdup("");
}

/* A label for the card. The element's own words first; the page's title is a
   fallback, not an answer, so it is used only when nothing else exists. */
static char *media_label(lxb_dom_node_t *root, lxb_dom_element_t *element)
{
    const char *names[] = {"title", "aria-label", "data-title", "alt"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        char *value = attr_value(element, names[i]);
        if (*value) return value;
        free(value);
    }
    return meta_value(root, "og:title");
}

/* Video references, classified by what they are rather than by what their URL
   looks like. A <video> stands in front of a file; an iframe, <embed> or
   <object> stands in front of somebody else's player. Only the first can be
   downloaded, and neither is ever decoded here -- see MEDIA_PLAYBACK_PLAN.md. */
static char *videos_json(Engine *engine, lxb_dom_node_t *root, size_t *rejected)
{
    DBuffer out; dbuf_init(&out); dbuf_puts(&out, "["); bool first = true;
    const char *tags[] = {"video", "iframe", "embed", "object"};
    for (size_t t = 0; t < 4; ++t) {
        NodeVec nodes = find_selector(root, tags[t]);
        for (size_t i = 0; i < nodes.length; ++i) {
            lxb_dom_element_t *element = lxb_dom_interface_element(nodes.items[i]);
            bool is_video = d_eq(tags[t], "video");
            char *declared = NULL, *url = NULL;
            if (is_video) {
                url = media_source_url(engine, nodes.items[i], &declared, rejected);
            } else {
                char *raw = attr_value(element, "src");
                if (!*raw) { free(raw); raw = attr_value(element, "data"); }
                url = safe_uri(engine, raw, rejected); free(raw);
                declared = attr_value(element, "type");
            }
            char *mime = media_mime(declared, url); free(declared);
            char *poster_raw = attr_value(element, "poster");
            char *poster = safe_uri(engine, poster_raw, rejected); free(poster_raw);
            char *title = attr_value(element, "title");
            if (!*title) { free(title); title = meta_value(root, "og:title"); }
            char *duration_raw = media_duration_attr(element);
            double duration = media_duration_seconds(duration_raw); free(duration_raw);
            bool direct = is_video && *url && !media_is_manifest(mime, url);
            if (!first) dbuf_puts(&out, ","); first = false;
            char *qk = json_quote(is_video ? "video" : "embed"), *qu = json_quote(url),
                 *qp = json_quote(poster), *qt = json_quote(title), *qm = json_quote(mime);
            dbuf_printf(&out, "{\"kind\":%s,\"url\":%s,\"poster\":%s,\"title\":%s,\"mime\":%s,\"duration\":%.0f,\"direct\":%s,\"element\":\"%s\"}",
                        qk, qu, qp, qt, qm, duration, direct ? "true" : "false", tags[t]);
            free(qk); free(qu); free(qp); free(qt); free(qm);
            free(url); free(poster); free(title); free(mime);
        }
        free(nodes.items);
    }
    if (first) {
        char *raw = meta_value(root, "og:video");
        if (*raw) {
            char *url = safe_uri(engine, raw, rejected);
            char *poster_raw = meta_value(root, "og:image");
            char *poster = safe_uri(engine, poster_raw, rejected); free(poster_raw);
            char *title = meta_value(root, "og:title");
            char *declared = meta_value(root, "og:video:type");
            char *mime = media_mime(declared, url); free(declared);
            char *duration_raw = meta_value(root, "og:video:duration");
            double duration = media_duration_seconds(duration_raw); free(duration_raw);
            char *qk = json_quote("embed"), *qu = json_quote(url), *qp = json_quote(poster),
                 *qt = json_quote(title), *qm = json_quote(mime);
            dbuf_printf(&out, "{\"kind\":%s,\"url\":%s,\"poster\":%s,\"title\":%s,\"mime\":%s,\"duration\":%.0f,\"direct\":false,\"element\":\"metadata\"}",
                        qk, qu, qp, qt, qm, duration);
            free(qk); free(qu); free(qp); free(qt); free(qm);
            free(url); free(poster); free(title);
        }
        free(raw);
    }
    dbuf_puts(&out, "]"); return dbuf_take(&out);
}

typedef struct { DBuffer out; bool first; size_t seen; size_t *rejected; StringVec urls; } AudioSink;

static void audio_sink_add(AudioSink *sink, const char *url, const char *title,
                           const char *mime, double duration, const char *source)
{
    if (!url || !*url || sink->seen >= 64) return;
    /* A listing often links the same file twice, once from a heading and once
       from a "Download" button. One file, one reference. */
    for (size_t i = 0; i < sink->urls.length; ++i)
        if (d_eq(sink->urls.items[i], url)) return;
    string_vec_push(&sink->urls, d_strdup(url));
    if (!sink->first) dbuf_puts(&sink->out, ",");
    sink->first = false; ++sink->seen;
    char *qu = json_quote(url), *qt = json_quote(title), *qm = json_quote(mime), *qs = json_quote(source);
    dbuf_printf(&sink->out, "{\"kind\":\"audio\",\"url\":%s,\"title\":%s,\"mime\":%s,\"duration\":%.0f,\"direct\":true,\"playable\":%s,\"source\":%s}",
                qu, qt, qm, duration, media_is_playable(mime) ? "true" : "false", qs);
    free(qu); free(qt); free(qm); free(qs);
}

/* Schema.org describes an episode's file as an AudioObject hanging off the
   record, under whichever of these names the publisher's CMS emits. */
static void json_ld_collect_audio(Engine *engine, JSValueConst value, AudioSink *sink, int depth)
{
    if (depth > 5 || !JS_IsObject(value)) return;
    if (JS_IsArray(value)) {
        int64_t count = json_array_length_for_context(engine->context, value);
        for (int64_t i = 0; i < count; ++i) {
            JSValue item = JS_GetPropertyUint32(engine->context, value, (uint32_t)i);
            json_ld_collect_audio(engine, item, sink, depth + 1);
            JS_FreeValue(engine->context, item);
        }
        return;
    }
    char *type = json_ld_string(engine, value, "@type");
    char *lower = d_lower(type); free(type);
    if (d_contains(lower, "audioobject") || d_contains(lower, "podcastepisode")) {
        char *url = json_ld_string(engine, value, "contentUrl");
        if (!*url) { free(url); url = json_ld_string(engine, value, "url"); }
        char *name = json_ld_string(engine, value, "name");
        char *encoding = json_ld_string(engine, value, "encodingFormat");
        char *duration = json_ld_string(engine, value, "duration");
        char *safe = safe_uri(engine, url, sink->rejected);
        char *mime = media_mime(encoding, safe);
        audio_sink_add(sink, safe, name, mime, media_duration_seconds(duration), "json-ld");
        free(url); free(name); free(encoding); free(duration); free(safe); free(mime);
    }
    free(lower);
    const char *containers[] = {"@graph", "audio", "associatedMedia", "mainEntity",
                                "itemListElement", "hasPart", "encoding"};
    for (size_t c = 0; c < sizeof(containers) / sizeof(containers[0]); ++c) {
        JSValue child = JS_GetPropertyStr(engine->context, value, containers[c]);
        json_ld_collect_audio(engine, child, sink, depth + 1);
        JS_FreeValue(engine->context, child);
    }
}

/* Audio references: the one medium the reader plays itself. Declarative
   sources only -- a player assembled in JavaScript is source-site UI, out of
   scope on the same grounds as a div-built date picker. */
static char *audio_json(Engine *engine, lxb_dom_node_t *root, size_t *rejected)
{
    AudioSink sink = {.first = true, .rejected = rejected};
    dbuf_init(&sink.out); dbuf_puts(&sink.out, "[");
    NodeVec nodes = find_selector(root, "audio");
    for (size_t i = 0; i < nodes.length; ++i) {
        lxb_dom_element_t *element = lxb_dom_interface_element(nodes.items[i]);
        char *declared = NULL;
        char *url = media_source_url(engine, nodes.items[i], &declared, rejected);
        char *mime = media_mime(declared, url); free(declared);
        char *title = media_label(root, element);
        char *duration_raw = media_duration_attr(element);
        audio_sink_add(&sink, url, title, mime, media_duration_seconds(duration_raw), "element");
        free(url); free(mime); free(title); free(duration_raw);
    }
    free(nodes.items);
    /* A link to an audio file is as declarative as an <audio> element, and on
       a page that offers files for download it is the only form there is.
       Recorded as a reference so the reader can play it where it stands
       rather than making it a navigation that lands on a bare file. */
    NodeVec anchors = find_selector(root, "a");
    for (size_t i = 0; i < anchors.length; ++i) {
        if (hidden_node(root, anchors.items[i])) continue;
        lxb_dom_element_t *element = lxb_dom_interface_element(anchors.items[i]);
        char *raw = attr_value(element, "href");
        char *url = safe_uri(engine, raw, rejected);
        free(raw);
        char *mime = media_mime(NULL, url);
        if (!*url || !d_starts(mime, "audio/")) { free(url); free(mime); continue; }
        /* "Download" is what these links usually say, which names the action
           rather than the file; the file name is the more useful label. */
        char *text = compact_text(anchors.items[i]);
        char *name = media_file_name(url);
        bool useful = *text && !d_ieq(text, "download") && strlen(text) > 3;
        audio_sink_add(&sink, url, useful ? text : name, mime, 0, "link");
        free(text); free(name); free(url); free(mime);
    }
    free(anchors.items);
    NodeVec scripts = find_selector(root, "script");
    for (size_t i = 0; i < scripts.length; ++i) {
        lxb_dom_element_t *element = lxb_dom_interface_element(scripts.items[i]);
        char *raw_type = attr_value(element, "type");
        char *type = d_lower(raw_type); free(raw_type);
        bool ld = d_contains(type, "ld+json");
        free(type);
        if (!ld) continue;
        char *text = node_text(scripts.items[i]);
        JSValue parsed = JS_ParseJSON(engine->context, text, strlen(text), "distill-audio-ld.json");
        if (JS_IsException(parsed)) JS_FreeValue(engine->context, JS_GetException(engine->context));
        else json_ld_collect_audio(engine, parsed, &sink, 0);
        JS_FreeValue(engine->context, parsed);
        free(text);
    }
    free(scripts.items);
    dbuf_puts(&sink.out, "]");
    string_vec_free(&sink.urls);
    return dbuf_take(&sink.out);
}

/* The extractor has no CSS viewport. Use a stable target for both extraction
   and the fit-to-width viewer, so media indices survive a resize. */
#define DISTILL_IMAGE_TARGET_WIDTH 1024

static char *image_http_url(Engine *engine, const char *raw, size_t *rejected)
{
    char *url = safe_uri(engine, raw, rejected);
    if (is_http_url(url)) return url;
    free(url);
    return NULL;
}

static char *image_srcset(Engine *engine, const char *list, size_t *rejected)
{
    char *best = NULL;
    double best_scale = 0;
    const char *at = list;
    while (*at) {
        while (d_isspace(*at) || *at == ',') ++at;
        const char *url = at;
        /* Commas can be part of the URL. Trailing commas end a candidate
           without a descriptor, and commas after descriptors delimit lists. */
        while (*at && !d_isspace(*at)) ++at;
        const char *url_end = at;
        while (url_end > url && url_end[-1] == ',') --url_end;
        if (url == url_end) continue;
        double scale = 1;
        if (url_end == at) {
            const char *descriptor = at;
            while (*at && *at != ',') ++at;
            while (d_isspace(*descriptor)) ++descriptor;
            if (descriptor < at) {
                char *end;
                scale = d_strtod(descriptor, &end);
                if (scale <= 0 || scale > 10000000 || (end == descriptor) ||
                    (*end != 'w' && *end != 'x'))
                    continue;
                if (*end == 'w') {
                    const char *digits = descriptor;
                    while (*digits >= '0' && *digits <= '9') ++digits;
                    if (digits != end) continue;
                    scale /= DISTILL_IMAGE_TARGET_WIDTH;
                }
                ++end;
                while (d_isspace(*end)) ++end;
                if (end != at) continue;
            }
        }
        char *raw = d_strndup(url, (size_t)(url_end - url));
        char *candidate = image_http_url(engine, raw, rejected);
        free(raw);
        if (!candidate) continue;
        /* Smallest source at or above the target, or the largest below it. */
        if (!best || (best_scale < 1 ? scale > best_scale : scale >= 1 && scale < best_scale)) {
            free(best);
            best = candidate;
            best_scale = scale;
        } else {
            free(candidate);
        }
    }
    return best;
}

static bool picture_media_matches(const char *condition)
{
    if (!*condition || d_ieq(condition, "all") || d_ieq(condition, "screen")) return true;
    if (d_starts(condition, "screen and ")) condition += strlen("screen and ");
    if (*condition != '(') return false;
    ++condition;
    while (d_isspace(*condition)) ++condition;
    bool minimum = d_starts(condition, "min-width");
    if (!minimum && !d_starts(condition, "max-width")) return false;
    condition += strlen("min-width");
    while (d_isspace(*condition)) ++condition;
    if (*condition != ':') return false;
    ++condition;
    char *end;
    double width = d_strtod(condition, &end);
    if (end == condition || !d_starts(end, "px")) return false;
    end += 2;
    while (d_isspace(*end)) ++end;
    if (!d_eq(end, ")") || width < 0) return false;
    return minimum ? width <= DISTILL_IMAGE_TARGET_WIDTH : width >= DISTILL_IMAGE_TARGET_WIDTH;
}

static char *image_sources(Engine *engine, lxb_dom_element_t *element, size_t *rejected)
{
    char *list = attr_value(element, "srcset");
    char *url = image_srcset(engine, list, rejected);
    free(list);
    if (url) return url;
    list = attr_value(element, "data-srcset");
    url = image_srcset(engine, list, rejected);
    free(list);
    return url;
}

static char *picture_source(Engine *engine, lxb_dom_node_t *image, size_t *rejected)
{
    lxb_dom_node_t *picture = image->parent;
    if (!picture || picture->local_name != LXB_TAG_PICTURE) return NULL;
    for (lxb_dom_node_t *node = picture->first_child; node && node != image; node = node->next) {
        if (!is_element(node) || node->local_name != LXB_TAG_SOURCE) continue;
        lxb_dom_element_t *source = lxb_dom_interface_element(node);
        char *type = attr_value(source, "type");
        char *raw_media = attr_value(source, "media");
        char *trimmed_media = d_trim(raw_media);
        char *media = d_lower(trimmed_media);
        bool usable = (!*type || d_ieq(type, "image/png") || d_ieq(type, "image/jpeg") ||
                       d_ieq(type, "image/webp")) && picture_media_matches(media);
        free(type); free(raw_media); free(trimmed_media); free(media);
        if (!usable) continue;
        char *url = image_sources(engine, source, rejected);
        if (url) return url;
    }
    return NULL;
}

static bool image_placeholder(lxb_dom_element_t *element, const char *url)
{
    char *width = attr_value(element, "width");
    char *height = attr_value(element, "height");
    bool tiny = (d_eq(width, "1") || d_eq(width, "2")) &&
                (d_eq(height, "1") || d_eq(height, "2"));
    free(width); free(height);
    if (tiny) return true;
    const char *end = url + strcspn(url, "?#");
    const char *tail = end;
    while (tail > url && tail[-1] != '/') --tail;
    char *name = d_strndup(tail, (size_t)(end - tail));
    char *lower = d_lower(name);
    bool placeholder = d_contains(lower, "placeholder") || d_starts(lower, "spacer.") ||
                       d_starts(lower, "blank.") || d_starts(lower, "transparent.") ||
                       d_starts(lower, "pixel.");
    free(lower); free(name);
    return placeholder;
}

static char *image_source(Engine *engine, lxb_dom_node_t *node, size_t *rejected)
{
    char *url = picture_source(engine, node, rejected);
    if (url) return url;
    lxb_dom_element_t *element = lxb_dom_interface_element(node);
    url = image_sources(engine, element, rejected);
    if (url) return url;

    char *raw = attr_value(element, "src");
    char *fallback = image_http_url(engine, raw, rejected);
    free(raw);
    if (fallback && !image_placeholder(element, fallback)) return fallback;
    const char *lazy_attrs[] = {"data-src", "data-lazy-src", "data-original"};
    for (size_t i = 0; i < sizeof(lazy_attrs) / sizeof(lazy_attrs[0]); ++i) {
        raw = attr_value(element, lazy_attrs[i]);
        url = image_http_url(engine, raw, rejected);
        free(raw);
        if (url) {
            free(fallback);
            return url;
        }
    }
    return fallback;
}

static lxb_dom_node_t *image_figure(lxb_dom_node_t *node)
{
    for (node = node->parent; node; node = node->parent)
        if (is_element(node) && node->local_name == LXB_TAG_FIGURE) return node;
    return NULL;
}

static char *image_caption(lxb_dom_node_t *root, lxb_dom_node_t *figure)
{
    for (lxb_dom_node_t *child = figure ? figure->first_child : NULL; child; child = child->next)
        if (child->local_name == LXB_TAG_FIGCAPTION && !hidden_node(root, child))
            return compact_text(child);
    return d_strdup("");
}

static bool image_decorative(lxb_dom_element_t *element, bool figure, const char *alt,
                             const char *caption)
{
    if (*caption) return false;
    char *role = attr_value(element, "role");
    bool decorative = d_ieq(role, "presentation") || d_ieq(role, "none");
    free(role);
    if (decorative || class_contains(element, "avatar")) return true;
    return !figure && (class_has(element, "icon") || class_has(element, "spacer") ||
                       (!*alt && has_attr(element, "alt")));
}

static void free_image_reference(ImageReference *image)
{
    free(image->url); free(image->alt); free(image->caption);
}

static void add_image_reference(ImageReferences *images, ImageReference image)
{
    for (size_t i = 0; i < images->length; ++i) {
        ImageReference *existing = &images->items[i];
        if (!d_eq(existing->url, image.url)) continue;
        /* Keep an occurrence in the article when the same URL also appears
           elsewhere. Within that scope, prefer an image with a caption. */
        if ((existing->decorative && !image.decorative) ||
            (existing->decorative == image.decorative &&
             (image.in_main != existing->in_main ? image.in_main :
              *image.caption && !*existing->caption))) {
            ImageReference previous = *existing;
            *existing = image;
            image = previous;
        }
        if (existing->in_main == image.in_main && !*existing->alt && *image.alt) {
            char *previous = existing->alt;
            existing->alt = image.alt;
            image.alt = previous;
        }
        free_image_reference(&image);
        return;
    }
    d_vec_reserve((void **)&images->items, &images->capacity, images->length,
                  sizeof(*images->items), images->length + 1);
    images->items[images->length++] = image;
}

static ImageReferences collect_images(Engine *engine, lxb_dom_node_t *root,
                                      lxb_dom_node_t *main, bool normalize, size_t *rejected)
{
    ImageReferences images = {0};
    NodeVec nodes = find_selector(root, "img");
    for (size_t i = 0; i < nodes.length; ++i) {
        lxb_dom_node_t *node = nodes.items[i];
        if (hidden_node(root, node)) continue;
        char *url = image_source(engine, node, rejected);
        if (!url) continue;
        lxb_dom_element_t *element = lxb_dom_interface_element(node);
        lxb_dom_node_t *figure = image_figure(node);
        char *alt = attr_value(element, "alt");
        char *caption = image_caption(root, figure);
        bool decorative = image_decorative(element, figure != NULL, alt, caption);
        if (normalize) {
            lxb_dom_element_set_attribute(element, (const lxb_char_t *)"src", 3,
                                          (const lxb_char_t *)url, strlen(url));
            /* Keep Readability's own lazy-image pass from reselecting a URL. */
            const char *responsive_attrs[] = {"srcset", "data-srcset"};
            for (size_t a = 0; a < sizeof(responsive_attrs) / sizeof(responsive_attrs[0]); ++a)
                lxb_dom_element_remove_attribute(element, (const lxb_char_t *)responsive_attrs[a],
                                                 strlen(responsive_attrs[a]));
        }
        add_image_reference(&images, (ImageReference){
            .node = node, .url = url, .alt = alt, .caption = caption,
            .decorative = decorative, .in_main = node_within(node, main)
        });
    }
    free(nodes.items);
    return images;
}

static char *media_json(ImageReferences *images, bool article_only, bool main_found)
{
    DBuffer out;
    dbuf_init(&out);
    dbuf_puts(&out, "[");
    bool first = true;
    for (size_t i = 0; i < images->length; ++i) {
        const ImageReference *image = &images->items[i];
        if (article_only && !image->in_main) continue;
        if (!first) dbuf_puts(&out, ",");
        first = false;
        char *url = json_quote(image->url);
        char *alt = json_quote(image->alt);
        char *caption = json_quote(image->caption);
        dbuf_printf(&out, "{\"kind\":\"%s\",\"url\":%s,\"alt\":%s,\"caption\":%s,\"inline\":%s}",
                    image->decorative ? "decorative" : "content", url, alt, caption,
                    main_found && image->placed ? "true" : "false");
        free(url); free(alt); free(caption);
    }
    dbuf_puts(&out, "]");
    for (size_t i = 0; i < images->length; ++i) free_image_reference(&images->items[i]);
    free(images->items);
    return dbuf_take(&out);
}

static char *links_json(Engine *engine, lxb_dom_node_t *root, size_t *rejected)
{
    DBuffer out; dbuf_init(&out); dbuf_puts(&out, "["); bool first = true; NodeVec links = find_selector(root, "a");
    for (size_t i = 0; i < links.length; ++i) { if (hidden_node(root, links.items[i])) continue; char *raw = attr_value(lxb_dom_interface_element(links.items[i]), "href"); char *url = safe_uri(engine, raw, rejected); free(raw); if (!*url) { free(url); continue; } char *text = compact_text(links.items[i]); if (!first) dbuf_puts(&out, ","); first = false; char *qt = json_quote(text), *qu = json_quote(url); dbuf_printf(&out, "{\"text\":%s,\"url\":%s}", qt, qu); free(qt); free(qu); free(text); free(url); }
    free(links.items); dbuf_puts(&out, "]"); return dbuf_take(&out);
}

/* Pages that never finish hydrating still ship their record in a JSON-LD
   block, and the script discovery pass deliberately skips those blocks
   instead of executing them. Reading them here recovers the page's own
   description of itself without depending on the application starting. */
static char *structured_data_json(Engine *engine, lxb_dom_node_t *root)
{
    DBuffer out; dbuf_init(&out); dbuf_puts(&out, "["); bool first = true;
    NodeVec scripts = find_selector(root, "script");
    for (size_t i = 0; i < scripts.length; ++i) {
        lxb_dom_element_t *element = lxb_dom_interface_element(scripts.items[i]);
        char *type_raw = attr_value(element, "type");
        char *type = d_lower(type_raw);
        free(type_raw);
        if (!d_contains(type, "ld+json")) { free(type); continue; }
        free(type);
        char *text = node_text(scripts.items[i]);
        char *body = d_trim(text);
        free(text);
        if (!*body) { free(body); continue; }
        /* The block is page-controlled text. It is parsed to confirm it is
           well formed and to lift a few common fields; malformed blocks are
           reported rather than dropped, and the raw text is always emitted as
           a JSON string so one bad block cannot corrupt our own output. */
        JSValue parsed = JS_ParseJSON(engine->context, body, strlen(body),
                                      "distill-ld.json");
        bool valid = !JS_IsException(parsed);
        char *kind = d_strdup(""), *name = d_strdup(""), *description = d_strdup("");
        if (valid) {
            JSValue object = parsed;
            /* A top-level array or @graph wrapper holds the real records. */
            if (JS_IsArray(object)) {
                JSValue zero = JS_GetPropertyUint32(engine->context, object, 0);
                if (JS_IsObject(zero)) { JS_FreeValue(engine->context, object); object = zero; }
                else JS_FreeValue(engine->context, zero);
            }
            const char *fields[] = {"@type", "name", "description"};
            char **targets[] = {&kind, &name, &description};
            for (size_t f = 0; f < 3; ++f) {
                JSValue value = JS_GetPropertyStr(engine->context, object, fields[f]);
                if (JS_IsString(value)) {
                    const char *raw = JS_ToCString(engine->context, value);
                    if (raw) { free(*targets[f]); *targets[f] = d_strdup(raw); JS_FreeCString(engine->context, raw); }
                }
                JS_FreeValue(engine->context, value);
            }
            if (!*name) {
                JSValue value = JS_GetPropertyStr(engine->context, object, "headline");
                if (JS_IsString(value)) {
                    const char *raw = JS_ToCString(engine->context, value);
                    if (raw) { free(name); name = d_strdup(raw); JS_FreeCString(engine->context, raw); }
                }
                JS_FreeValue(engine->context, value);
            }
            JS_FreeValue(engine->context, object);
        } else {
            JS_FreeValue(engine->context, JS_GetException(engine->context));
        }
        if (!first) dbuf_puts(&out, ","); first = false;
        char *qk = json_quote(kind), *qn = json_quote(name), *qd = json_quote(description), *qc = json_quote(body);
        dbuf_printf(&out, "{\"format\":\"ld+json\",\"valid\":%s,\"type\":%s,\"name\":%s,\"description\":%s,\"content\":%s}",
                    valid ? "true" : "false", qk, qn, qd, qc);
        free(qk); free(qn); free(qd); free(qc);
        free(kind); free(name); free(description); free(body);
    }
    free(scripts.items);
    dbuf_puts(&out, "]"); return dbuf_take(&out);
}

static int64_t json_array_count_cstr(Engine *engine, const char *json)
{
    if (!json) return 0;
    JSValue parsed = JS_ParseJSON(engine->context, json, strlen(json), "distill-count.json");
    if (JS_IsException(parsed)) {
        JS_FreeValue(engine->context, JS_GetException(engine->context));
        return 0;
    }
    int64_t length = json_array_length_for_context(engine->context, parsed);
    JS_FreeValue(engine->context, parsed);
    return length;
}

static char *append_json_arrays_raw(const char *left, const char *right)
{
    if (!right || d_eq(right, "[]")) return d_strdup(left ? left : "[]");
    if (!left || d_eq(left, "[]")) return d_strdup(right);
    size_t ll = strlen(left), rl = strlen(right);
    if (ll < 2 || rl < 2) return d_strdup(left);
    char *out = d_xmalloc(ll + rl + 1);
    memcpy(out, left, ll - 1);
    out[ll - 1] = ',';
    memcpy(out + ll, right + 1, rl - 1);
    out[ll + rl - 1] = '\0';
    return out;
}

static bool response_text_present(const char *text, const char *dom_blocks,
                                  const char *serialized, const char *content)
{
    (void)serialized;
    if (!text || !*text) return true;
    if (dom_blocks && strstr(dom_blocks, text)) return true;
    if (content && strstr(content, text)) return true;
    return false;
}

static bool response_record_duplicate(const ResponseRecord *record, const char *dom_blocks,
                                      const char *serialized, const char *content)
{
    for (size_t i = 0; i < record->paragraph_count; ++i)
        if (!response_text_present(record->paragraphs[i], dom_blocks, serialized, content))
            return false;
    return true;
}

static char *response_blocks_json(Engine *engine, const char *dom_blocks,
                                  const char *serialized, const char *content,
                                  size_t *block_count_out, bool *matched_out)
{
    DBuffer out;
    dbuf_init(&out);
    dbuf_puts(&out, "[");
    bool first = true;
    size_t block_count = 0;
    bool matched = false;
    for (size_t i = 0; i < engine->response_count; ++i) {
        const ResponseRecord *record = &engine->responses[i];
        matched = true;
        if (response_record_duplicate(record, dom_blocks, serialized, content)) continue;
        if (!first) dbuf_puts(&out, ",");
        first = false;
        char *qt = json_quote("h2"), *qx = json_quote(record->title), *qh = json_quote("");
        dbuf_printf(&out, "{\"type\":%s,\"text\":%s,\"href\":%s}", qt, qx, qh);
        free(qt); free(qx); free(qh);
        ++block_count;
        for (size_t p = 0; p < record->paragraph_count; ++p) {
            if (!first) dbuf_puts(&out, ",");
            first = false;
            qt = json_quote("p");
            qx = json_quote(record->paragraphs[p]);
            qh = json_quote("");
            dbuf_printf(&out, "{\"type\":%s,\"text\":%s,\"href\":%s}", qt, qx, qh);
            free(qt); free(qx); free(qh);
            ++block_count;
        }
    }
    dbuf_puts(&out, "]");
    *block_count_out = block_count;
    *matched_out = matched;
    return dbuf_take(&out);
}

static char *response_data_json(Engine *engine, const char *response_blocks,
                                const char *dom_blocks, const char *serialized,
                                const char *content)
{
    DBuffer out;
    dbuf_init(&out);
    bool detected = engine->response_json_seen > 0;
    bool matched = engine->response_count > 0;
    const char *adapter = matched ? engine->responses[0].adapter : "";
    const char *version = matched ? engine->responses[0].version : "";
    char *qa = json_quote(adapter), *qv = json_quote(version);
    dbuf_printf(&out, "{\"detected\":%s,\"matched\":%s,\"inspected\":%zu,"
                "\"adapter\":%s,\"version\":%s,\"blocks\":%s,\"sources\":[",
                detected ? "true" : "false", matched ? "true" : "false",
                engine->response_json_seen, qa, qv, response_blocks);
    free(qa); free(qv);
    bool first = true;
    for (size_t i = 0; i < engine->response_count; ++i) {
        const ResponseRecord *record = &engine->responses[i];
        if (!first) dbuf_puts(&out, ",");
        first = false;
        char *qu = json_quote(record->url);
        char *qad = json_quote(record->adapter);
        char *qver = json_quote(record->version);
        char *qct = json_quote(record->content_type ? record->content_type : "");
        bool deduplicated = response_record_duplicate(record, dom_blocks, serialized, content);
        dbuf_printf(&out, "{\"url\":%s,\"adapter\":%s,\"version\":%s,\"status\":%ld,"
                    "\"content_type\":%s,\"bytes\":%zu,\"paragraphs\":%zu,"
                    "\"deduplicated\":%s}",
                    qu, qad, qver, record->status, qct, record->bytes,
                    record->paragraph_count, deduplicated ? "true" : "false");
        free(qu); free(qad); free(qver); free(qct);
    }
    dbuf_puts(&out, "]}");
    return dbuf_take(&out);
}

static char *run_extraction(Engine *engine, const char *serialized, bool include_readability)
{
    lxb_html_document_t *document = lxb_html_document_create();
    if (!document || lxb_html_document_parse(document, (const lxb_char_t *)serialized, strlen(serialized)) != LXB_STATUS_OK) { if (document) lxb_html_document_destroy(document); return d_strdup("{\"schema\":1,\"readability\":null}"); }
    bool previous_fast_visibility = extraction_fast_visibility;
    extraction_fast_visibility = !include_readability;
    lxb_dom_node_t *root = lxb_dom_interface_node(document);
    NodeVec all_elements = find_selector(root, "*");
    for (size_t i = 0; i < all_elements.length; ++i) {
        lxb_dom_element_t *element = lxb_dom_interface_element(all_elements.items[i]);
        if (hidden_node(root, all_elements.items[i])) {
            lxb_dom_element_set_attribute(element, (const lxb_char_t *)"hidden", 6,
                                          (const lxb_char_t *)"true", 4);
        } else {
            lxb_dom_element_set_attribute(element, (const lxb_char_t *)"data-distill-visible", 20,
                                          (const lxb_char_t *)"true", 4);
        }
    }
    free(all_elements.items);
    size_t google_results = 0;
    char *search = google_page_url(engine->source_url, "/search")
                       ? google_results_json(engine, root, &google_results) : NULL;
    ExtractShape shape = shape_for(root, google_page_url(engine->source_url, "/"), google_results);
    ReadabilityFields readability = {0}; size_t rejected = 0;
    MainContentProfile profile = {0};
    main_content_profile_load(engine, engine->source_url, &profile);
    /* Locate the requested item before anything renders, so the block list can
       say which of its entries have already been shown at the top. */
    MainContent item = find_main_content(engine, root, &profile);
    if (item.article_only) remove_article_extras(item.nodes.items[0]);
    lxb_dom_node_t *primary = item.nodes.length ? item.nodes.items[0] : NULL;
    ImageReferences images = collect_images(engine, root, primary, include_readability, &rejected);
    if (include_readability) {
        lexbor_str_t filtered = {0};
        lxb_html_serialize_tree_str(root, &filtered);
        readability = run_readability(engine, filtered.data ? (const char *)filtered.data : serialized);
    }
    DBuffer main_blocks; dbuf_init(&main_blocks); dbuf_puts(&main_blocks, "[");
    bool main_first = true; size_t main_chars = 0;
    if (primary)
        main_chars = append_main_blocks(engine, &main_blocks, root, primary, &images, &rejected,
                                       &main_first, true, false);
    dbuf_puts(&main_blocks, "]");
    char *main_blocks_json = dbuf_take(&main_blocks);
    /* An explicit profile authorises promotion of the named region, including
       a full article page. A generic headline match is also strong enough to
       identify a short article or video, while ordinary selector matches keep
       the existing prose-floor and minority-region safeguards. */
    bool profile_selected = profile.name && *profile.name && item.source && d_eq(item.source, "profile-headline");
    /* A profile or matching visible headline may identify a short video or
       paywalled article whose text is below the normal prose floor. */
    /* An image-heavy page with only a <main> heading needs its gallery.
       An identified article can place its figures in the story itself. */
    bool headline_selected = item.source && d_eq(item.source, "article-headline") &&
                             (item.article_only || !d_eq(shape.kind, "image-heavy"));
    bool main_found = item.nodes.length &&
                      ((profile_selected || headline_selected) ? main_chars > 0 :
                       main_chars >= DISTILL_MAIN_CONTENT_FLOOR &&
                       main_content_is_a_minority(root, &item));
    lxb_dom_node_t *content_root = main_found && item.article_only ? item.nodes.items[0] : root;
    char *content = sanitize_content(readability.content);
    char *tables = table_json(engine, content_root, &rejected);
    if (!google_results) {
        free(search);
        search = search_json(engine, content_root, &rejected);
    }
    char *forms = forms_json(engine, content_root, &rejected);
    char *videos = videos_json(engine, content_root, &rejected);
    char *audio = audio_json(engine, content_root, &rejected);
    char *links = links_json(engine, root, &rejected);
    char *structured = structured_data_json(engine, root);

    NodeVec visible_forms = {0};
    NodeVec form_nodes = find_selector(content_root, "form");
    for (size_t i = 0; i < form_nodes.length; ++i)
        if (!hidden_node(content_root, form_nodes.items[i]) &&
            form_has_submission(form_nodes.items[i]))
            node_vec_push(&visible_forms, form_nodes.items[i]);
    free(form_nodes.items);
    NodeVec all_tables = find_selector(content_root, "table");
    NodeVec table_nodes = {0};
    for (size_t i = 0; i < all_tables.length; ++i)
        if (table_is_extractable(content_root, all_tables.items[i]))
            node_vec_push(&table_nodes, all_tables.items[i]);
    free(all_tables.items);
    NodeVec visible_links = {0};
    NodeVec link_nodes = find_selector(root, "a");
    for (size_t i = 0; i < link_nodes.length; ++i) {
        lxb_dom_node_t *node = link_nodes.items[i];
        if (hidden_node(root, node)) continue;
        char *raw = attr_value(lxb_dom_interface_element(node), "href");
        char *url = safe_uri(engine, raw, NULL);
        free(raw);
        if (*url) node_vec_push(&visible_links, node);
        free(url);
    }
    free(link_nodes.items);

    EmbeddedCandidate embedded = embedded_candidate(engine, root, &rejected);
    char *embedded_sources = embedded_survey_json(engine, root, embedded.matched_locator);
    char *embedded_blocks = embedded_array_take(&embedded.blocks);
    char *embedded_links = embedded_array_take(&embedded.links);
    char *embedded_media = embedded_array_take(&embedded.media);
    char *embedded_navigation = embedded_array_take(&embedded.navigation);
    DBuffer sequence_buffer;
    dbuf_init(&sequence_buffer);
    dbuf_puts(&sequence_buffer, "[");
    SequenceBuild sequence = {
        .out = &sequence_buffer, .first = true, .forms = &visible_forms,
        .tables = &table_nodes, .links = &visible_links, .images = &images,
        .article_only_media = main_found && item.article_only
    };
    DBuffer dom_blocks_buffer; dbuf_init(&dom_blocks_buffer);
    append_blocks(engine, &dom_blocks_buffer, root, main_found ? &item : NULL, &rejected,
                  &sequence);
    char *dom_blocks = dbuf_take(&dom_blocks_buffer);
    free(visible_forms.items);
    free(table_nodes.items);
    free(visible_links.items);
    char *media = media_json(&images, main_found && item.article_only, main_found);
    char *blocks = embedded.matched ? merge_json_arrays(engine, dom_blocks, embedded_blocks, "blocks") : d_strdup(dom_blocks);
    if (embedded.matched) {
        char *merged_links = merge_json_arrays(engine, links, embedded_links, "links");
        char *merged_media = merge_json_arrays(engine, media, embedded_media, "media");
        free(links); links = merged_links;
        free(media); media = merged_media;
    }
    size_t response_block_count = 0;
    bool response_matched = false;
    char *response_blocks = response_blocks_json(engine, dom_blocks, serialized, content,
                                                 &response_block_count, &response_matched);
    if (response_block_count > 0) {
        size_t base = (size_t)json_array_count_cstr(engine, blocks);
        for (size_t i = 0; i < response_block_count; ++i) {
            if (!sequence.first) dbuf_puts(&sequence_buffer, ",");
            sequence.first = false;
            dbuf_printf(&sequence_buffer, "{\"kind\":\"block\",\"index\":%zu,\"main\":true}",
                        base + i);
        }
        char *merged = append_json_arrays_raw(blocks, response_blocks);
        free(blocks);
        blocks = merged;
    }
    char *response_data = response_data_json(engine, response_blocks, dom_blocks, serialized, content);
    dbuf_puts(&sequence_buffer, "]");
    char *sequence_json = dbuf_take(&sequence_buffer);
    const char *selected = "structured-text"; if (d_eq(shape.kind, "article")) selected = readability.ok ? "readability" : "structured-text"; else if (d_eq(shape.kind, "table")) selected = "table"; else if (d_eq(shape.kind, "search-results")) selected = "search-results"; else if (d_eq(shape.kind, "form")) selected = "form"; else if (d_eq(shape.kind, "video")) selected = "video-metadata"; else if (d_eq(shape.kind, "image-heavy")) selected = "media-reference";
    DBuffer out; dbuf_init(&out); char *page_title = document_title(root);
    if (!*page_title && *embedded.title) { free(page_title); page_title = d_strdup(embedded.title); }
    char *qurl = json_quote(engine->source_url), *qbase = json_quote(engine->base_url), *qkind = json_quote(shape.kind), *qevidence = json_quote(shape.evidence), *qselected = json_quote(selected), *qtitle = json_quote(page_title);
    dbuf_printf(&out, "{\"schema\":1,\"url\":%s,\"base_url\":%s,\"title\":%s,\"shape\":{\"kind\":%s,\"confidence\":%.2f,\"evidence\":%s},\"extractor\":%s,\"extractor_registry\":[\"readability\",\"structured-text\",\"table\",\"search-results\",\"form\",\"video-metadata\",\"media-reference\"],\"readability\":", qurl, qbase, qtitle, qkind, shape.confidence, qevidence, qselected);
    if (!readability.ok) dbuf_puts(&out, "null"); else { char *qt = json_quote(readability.title), *qb = json_quote(readability.byline), *qd = json_quote(readability.dir), *ql = json_quote(readability.lang), *qc = json_quote(content), *qtc = json_quote(readability.text_content), *qe = json_quote(readability.excerpt), *qs = json_quote(readability.site_name), *qp = json_quote(readability.published_time); dbuf_printf(&out, "{\"title\":%s,\"byline\":%s,\"dir\":%s,\"lang\":%s,\"content\":%s,\"textContent\":%s,\"excerpt\":%s,\"siteName\":%s,\"publishedTime\":%s}", qt, readability.byline_null ? "null" : qb, readability.dir_null ? "null" : qd, readability.lang_null ? "null" : ql, qc, qtc, readability.excerpt_null ? "null" : qe, readability.site_name_null ? "null" : qs, readability.published_time_null ? "null" : qp); free(qt); free(qb); free(qd); free(ql); free(qc); free(qtc); free(qe); free(qs); free(qp); }
    char *qsource = json_quote(main_found ? item.source : "");
    char *qselector = json_quote(main_found ? item.selector : "");
    char *qmain_title = json_quote(main_found ? item.title : "");
    char *qprofile = json_quote(main_found ? item.profile : "");
    dbuf_printf(&out, ",\"main_content\":{\"found\":%s,\"source\":%s,\"profile\":%s,\"selector\":%s,\"title\":%s,\"article_only\":%s,\"matches\":%zu,\"blocks\":%s}",
                main_found ? "true" : "false", qsource, qprofile, qselector, qmain_title,
                main_found && item.article_only ? "true" : "false",
                main_found ? item.nodes.length : (size_t)0, main_found ? main_blocks_json : "[]");
    free(qsource); free(qprofile); free(qselector); free(qmain_title);
    char *qembedded_adapter = json_quote(embedded.adapter);
    char *qembedded_version = json_quote(embedded.version);
    char *qembedded_title = json_quote(embedded.title);
    dbuf_printf(&out, ",\"sequence\":%s,\"blocks\":%s,\"tables\":%s,\"search_results\":%s,\"forms\":%s,\"videos\":%s,\"audio\":%s,\"media\":%s,\"links\":%s,\"structured_data\":%s,\"response_data\":%s,\"embedded_data\":{\"detected\":%s,\"matched\":%s,\"adapter\":%s,\"version\":%s,\"title\":%s,\"unknown_components\":[", sequence_json, blocks, tables, search, forms, videos, audio, media, links, structured, response_data, embedded.detected ? "true" : "false", embedded.matched ? "true" : "false", qembedded_adapter, qembedded_version, qembedded_title);
    for (size_t i = 0; i < embedded.unknown.length; ++i) {
        if (i) dbuf_puts(&out, ",");
        char *quoted = json_quote(embedded.unknown.items[i]); dbuf_puts(&out, quoted); free(quoted);
    }
    dbuf_printf(&out, "],\"sources\":%s,\"blocks\":%s,\"links\":%s,\"media\":%s,\"navigation\":%s},\"sanitization\":{\"allowed_schemes\":[\"http\",\"https\",\"mailto\",\"tel\"],\"rejected_uris\":%zu}}", embedded_sources, embedded_blocks, embedded_links, embedded_media, embedded_navigation, rejected);
    free(qembedded_adapter); free(qembedded_version); free(qembedded_title); free(qurl); free(qbase); free(qtitle); free(page_title); free(qkind); free(qevidence); free(qselected); free(content); free(tables); free(search); free(forms); free(videos); free(audio); free(media); free(links); free(structured); free(response_data); free(response_blocks); free(sequence_json); free(blocks); free(dom_blocks); free(embedded_sources); free(embedded_blocks); free(embedded_links); free(embedded_media); free(embedded_navigation); free(shape.kind); free(shape.evidence); free(main_blocks_json); embedded_free(&embedded); free_main_content(&item); free_main_content_profile(&profile); free_readability(&readability); hide_rules_clear(); lxb_html_document_destroy(document); extraction_fast_visibility = previous_fast_visibility; return dbuf_take(&out);
}
