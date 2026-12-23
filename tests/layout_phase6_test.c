/* Phase 6 layout targets: measurable geometry for flex, grid, positioning,
   margins/padding, tables and font metrics on the reader layout. */

#include "page.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DISTILL_TEST_FONT_DIR
#define DISTILL_TEST_FONT_DIR "../external/fonts"
#endif

typedef struct {
    DTextBox *items;
    size_t count;
} Runs;

static Runs runs_of(DPage *page)
{
    Runs runs = {0};
    runs.count = d_page_text_boxes(page, NULL, 0);
    assert(runs.count > 0);
    runs.items = calloc(runs.count, sizeof(*runs.items));
    assert(runs.items);
    assert(d_page_text_boxes(page, runs.items, runs.count) == runs.count);
    return runs;
}

static const DTextBox *run_with(const Runs *runs, const char *needle)
{
    for (size_t i = 0; i < runs->count; ++i)
        if (strstr(runs->items[i].text, needle)) return &runs->items[i];
    return NULL;
}

static void runs_free(Runs *runs)
{
    free(runs->items);
    *runs = (Runs){0};
}

static void test_flex_row(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".row{display:flex;gap:10px;width:400px;height:60px;align-items:center}"
        ".item{width:80px;height:20px;margin:0}</style>"
        "<div class='row'><div class='item'>A</div><div class='item'>B</div>"
        "<div class='item'>C</div></div>";
    DPage *page = d_page_create(html, 500, 300, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *a = run_with(&runs, "A");
    const DTextBox *b = run_with(&runs, "B");
    const DTextBox *c = run_with(&runs, "C");
    assert(a && b && c);
    assert(b->x - a->x == 90);
    assert(c->x - b->x == 90);
    assert(a->y == b->y && b->y == c->y);
    assert(a->y >= 20 && a->y < 60);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_flex_grow_and_column(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".grow{display:flex;width:300px;gap:10px}"
        ".a{flex-grow:1;flex-basis:0;height:20px}"
        ".b{flex-grow:2;flex-basis:0;height:20px}"
        ".col{display:flex;flex-direction:column;gap:5px;width:200px}"
        ".c,.d{height:20px}</style>"
        "<div class='grow'><div class='a'>A</div><div class='b'>B</div></div>"
        "<div class='col'><div class='c'>C</div><div class='d'>D</div></div>";
    DPage *page = d_page_create(html, 500, 400, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *a = run_with(&runs, "A");
    const DTextBox *b = run_with(&runs, "B");
    const DTextBox *c = run_with(&runs, "C");
    const DTextBox *d = run_with(&runs, "D");
    assert(a && b && c && d);
    /* 300 wide minus one 10px gap: 1:2 gives 97 and 193, second at x=107. */
    assert(b->x - a->x == 107);
    assert(d->y - c->y == 25);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_grid_columns_and_rows(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".grid{display:grid;grid-template-columns:100px 1fr 50px;gap:10px;width:400px}"
        ".grid div{height:20px}</style>"
        "<div class='grid'><div>A</div><div>B</div><div>C</div>"
        "<div>D</div><div>E</div><div>F</div></div>";
    DPage *page = d_page_create(html, 500, 400, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *a = run_with(&runs, "A");
    const DTextBox *b = run_with(&runs, "B");
    const DTextBox *c = run_with(&runs, "C");
    const DTextBox *d = run_with(&runs, "D");
    const DTextBox *e = run_with(&runs, "E");
    assert(a && b && c && d && e);
    assert(b->x - a->x == 110);
    assert(c->x - b->x == 240);
    assert(d->x == a->x && d->y - a->y == 30);
    assert(e->x == b->x);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_positioning(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".wrap{position:relative;width:200px;height:100px}"
        ".rel{position:relative;left:20px;top:10px;width:50px;height:20px}"
        ".abs{position:absolute;left:30px;top:40px;width:60px;height:20px}</style>"
        "<div class='wrap'><div class='rel'>Rel</div><div class='abs'>Abs</div></div>";
    DPage *page = d_page_create(html, 500, 300, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *rel = run_with(&runs, "Rel");
    const DTextBox *abs = run_with(&runs, "Abs");
    assert(rel && abs);
    assert(rel->x == 20 && rel->y == 10);
    assert(abs->x == 30 && abs->y == 40);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_box_model_and_table(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".box{margin:10px 20px;padding:5px 7px;border:2px solid #000;"
        "box-sizing:border-box;width:200px;height:50px}"
        "table{border-collapse:collapse;width:300px}"
        "td{padding:1px}</style>"
        "<div class='box'>Boxed</div>"
        "<table><tr><td>CellA</td><td>CellB</td></tr></table>";
    DPage *page = d_page_create(html, 500, 400, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *box = run_with(&runs, "Boxed");
    const DTextBox *ca = run_with(&runs, "CellA");
    const DTextBox *cb = run_with(&runs, "CellB");
    assert(box && ca && cb);
    assert(box->x == 29 && box->y == 17);
    assert(cb->x > ca->x + 20);
    assert(ca->y == cb->y);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_font_metrics(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px}"
        "p{margin:0;line-height:30px}</style>"
        "<p>First line</p><p>Second line</p>";
    DPage *page = d_page_create(html, 500, 300, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *first = run_with(&runs, "First");
    const DTextBox *second = run_with(&runs, "Second");
    assert(first && second);
    assert(second->y - first->y == 30);
    assert(first->height > 0);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_flex_wrap(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".row{display:flex;flex-wrap:wrap;width:200px;column-gap:10px;row-gap:15px}"
        ".item{width:80px;height:20px}</style>"
        "<div class='row'><div class='item'>A</div><div class='item'>B</div>"
        "<div class='item'>C</div><div class='item'>D</div></div>";
    DPage *page = d_page_create(html, 400, 300, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *a = run_with(&runs, "A");
    const DTextBox *b = run_with(&runs, "B");
    const DTextBox *c = run_with(&runs, "C");
    const DTextBox *d = run_with(&runs, "D");
    assert(a && b && c && d);
    assert(b->x - a->x == 90);
    assert(c->x == a->x && c->y - a->y == 35);
    assert(d->x - c->x == 90 && d->y == c->y);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_flex_percentage_gap_and_shrink(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".gap{display:flex;width:200px;column-gap:10%}"
        ".gap div{width:50px;height:20px}"
        ".shrink{display:flex;width:100px}"
        ".a{width:80px;flex-shrink:2;height:20px}"
        ".b{width:80px;flex-shrink:1;height:20px}</style>"
        "<div class='gap'><div>A</div><div>B</div></div>"
        "<div class='shrink'><div class='a'>C</div><div class='b'>D</div></div>";
    DPage *page = d_page_create(html, 400, 300, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *a = run_with(&runs, "A");
    const DTextBox *b = run_with(&runs, "B");
    const DTextBox *c = run_with(&runs, "C");
    const DTextBox *d = run_with(&runs, "D");
    assert(a && b && c && d);
    assert(b->x - a->x == 70);
    assert(d->x - c->x == 40);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_grid_areas_and_spans(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".areas{display:grid;width:300px;grid-template-columns:100px 200px;"
        "grid-template-rows:30px 40px;grid-template-areas:\"head head\" \"side main\"}"
        ".head{grid-area:head}.side{grid-area:side}.main{grid-area:main}"
        ".spans{display:grid;width:340px;grid-template-columns:100px 100px 100px;"
        "column-gap:10px;row-gap:5px}"
        ".wide{grid-column:span 2;height:20px}.side2{height:20px}"
        ".tall{grid-row:span 2;height:45px}.tail{grid-column:2 / span 2;height:20px}"
        ".auto{display:grid;width:400px;grid-template-columns:auto 1fr;column-gap:10px}"
        ".label{width:80px;height:20px}.value{height:20px}</style>"
        "<div class='areas'><div class='head'>Head</div><div class='side'>Side</div>"
        "<div class='main'>Main</div></div>"
        "<div class='spans'><div class='wide'>Wide</div><div class='side2'>Side2</div>"
        "<div class='tall'>Tall</div><div class='tail'>Tail</div></div>"
        "<div class='auto'><div class='label'>Label</div><div class='value'>Value</div></div>";
    DPage *page = d_page_create(html, 500, 500, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *head = run_with(&runs, "Head");
    const DTextBox *side = run_with(&runs, "Side");
    const DTextBox *main = run_with(&runs, "Main");
    const DTextBox *wide = run_with(&runs, "Wide");
    const DTextBox *side2 = run_with(&runs, "Side2");
    const DTextBox *tall = run_with(&runs, "Tall");
    const DTextBox *tail = run_with(&runs, "Tail");
    const DTextBox *label = run_with(&runs, "Label");
    const DTextBox *value = run_with(&runs, "Value");
    assert(head && side && main && wide && side2 && tall && tail && label && value);
    assert(side->x == head->x && side->y - head->y == 30);
    assert(main->x - head->x == 100 && main->y == side->y);
    assert(side2->x - wide->x == 220);
    assert(tall->x == wide->x && tall->y - wide->y == 25);
    assert(tail->x - wide->x == 110 && tail->y == tall->y);
    assert(value->x - label->x == 90);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_table_spans(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        "table{border-collapse:collapse;width:300px}"
        "td{width:100px;height:20px;padding:0;border:0}</style>"
        "<table><tr><td colspan='2'>Wide</td><td>Corner</td></tr>"
        "<tr><td>Left</td><td rowspan='2'>Tall</td><td>Right</td></tr>"
        "<tr><td>Bottom</td><td>Last</td></tr></table>";
    DPage *page = d_page_create(html, 500, 400, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *wide = run_with(&runs, "Wide");
    const DTextBox *corner = run_with(&runs, "Corner");
    const DTextBox *left = run_with(&runs, "Left");
    const DTextBox *tall = run_with(&runs, "Tall");
    const DTextBox *right = run_with(&runs, "Right");
    const DTextBox *bottom = run_with(&runs, "Bottom");
    const DTextBox *last = run_with(&runs, "Last");
    assert(wide && corner && left && tall && right && bottom && last);
    assert(corner->x - wide->x == 200 && corner->y == wide->y);
    assert(left->x == wide->x && left->y - wide->y == 20);
    assert(tall->x - wide->x == 100 && tall->y == left->y);
    assert(right->x - wide->x == 200 && right->y == left->y);
    assert(bottom->x == wide->x && bottom->y - wide->y == 40);
    assert(last->x - wide->x == 200 && last->y == bottom->y);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_font_spacing(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        "p{margin:0}.spaced{letter-spacing:10px;word-spacing:20px}</style>"
        "<p>A B</p><p class='spaced'>C D</p>";
    DPage *page = d_page_create(html, 400, 300, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *a = run_with(&runs, "A");
    const DTextBox *b = run_with(&runs, "B");
    const DTextBox *c = run_with(&runs, "C");
    const DTextBox *d = run_with(&runs, "D");
    assert(a && b && c && d);
    assert((d->x - c->x) - (b->x - a->x) == 40);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_font_features(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}"
        "body{font-family:'Source Serif 4';font-size:32px;line-height:40px}"
        "p{margin:0}.noliga{font-variant-ligatures:none}"
        ".frac{font-variant-numeric:diagonal-fractions}"
        ".smcp{font-feature-settings:'smcp' 1}</style>"
        "<p>fifi</p><p class='noliga'>fifi</p>"
        "<p>1/2</p><p class='frac'>1/2</p>"
        "<p>Hello</p><p class='smcp'>Hello</p>";
    DPage *page = d_page_create(html, 600, 500, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *fifi[2] = {NULL, NULL}, *half[2] = {NULL, NULL}, *hello[2] = {NULL, NULL};
    for (size_t i = 0; i < runs.count; ++i) {
        const char *text = runs.items[i].text;
        if (!strcmp(text, "fifi")) { if (!fifi[0]) fifi[0] = &runs.items[i]; else fifi[1] = &runs.items[i]; }
        else if (!strcmp(text, "1/2")) { if (!half[0]) half[0] = &runs.items[i]; else half[1] = &runs.items[i]; }
        else if (!strcmp(text, "Hello")) { if (!hello[0]) hello[0] = &runs.items[i]; else hello[1] = &runs.items[i]; }
    }
    assert(fifi[0] && fifi[1] && fifi[1]->width > fifi[0]->width);
    assert(half[0] && half[1] && half[1]->width < half[0]->width);
    assert(hello[0] && hello[1] && hello[1]->width > hello[0]->width);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_supports_and_layers(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".row{display:flex;width:400px}"
        "@layer base, override;"
        "@layer base { .a{width:100px;height:20px} .b{width:50px;height:20px} }"
        "@layer override { .a{width:200px} }"
        ".b{width:75px}"
        "@supports (display: grid) { .grid{display:grid;width:300px;"
        "grid-template-columns:80px 1fr;column-gap:10px} }"
        "@supports not (display: grid) { .grid{display:block} }"
        "@supports (unknown-prop: 1) { .grid{display:block} }"
        "</style>"
        "<div class='row'><div class='a'>A</div><div class='b'>B</div></div>"
        "<div class='grid'><div>G1</div><div>G2</div></div>";
    DPage *page = d_page_create(html, 500, 400, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *a = run_with(&runs, "A");
    const DTextBox *b = run_with(&runs, "B");
    const DTextBox *g1 = run_with(&runs, "G1");
    const DTextBox *g2 = run_with(&runs, "G2");
    assert(a && b && g1 && g2);
    assert(b->x - a->x == 200);
    assert(g2->x - g1->x == 90 && g2->y == g1->y);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_sticky_static_offset(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}body{font-size:18px;line-height:20px}"
        ".wrap{height:100px}.sticky{position:sticky;top:5px;left:7px;height:20px}</style>"
        "<div class='wrap'><div class='sticky'>Sticky</div></div>";
    DPage *page = d_page_create(html, 300, 200, DISTILL_TEST_FONT_DIR);
    assert(page);
    Runs runs = runs_of(page);
    const DTextBox *sticky = run_with(&runs, "Sticky");
    assert(sticky);
    assert(sticky->x == 7 && sticky->y == 5);
    runs_free(&runs);
    d_page_destroy(page);
}

static void test_sticky_scroll_paint(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}"
        ".wrap{height:300px;background:#ffffff}"
        ".sticky{position:sticky;top:0;height:40px;background:#ff0000}"
        ".body{height:300px;background:#0000ff}</style>"
        "<div class='wrap'><div class='sticky'>Sticky</div><div class='body'>Body</div></div>";
    DPage *page = d_page_create(html, 200, 100, DISTILL_TEST_FONT_DIR);
    assert(page && d_page_paint(page, 50));
    DRenderPixels pixels;
    assert(d_page_pixels(page, &pixels) && pixels.data && pixels.stride >= pixels.width * 4);
    const unsigned char *row = (const unsigned char *)pixels.data + (size_t)10 * (size_t)pixels.stride;
    uint32_t color = ((const uint32_t *)row)[10];
    assert(((color >> 16) & 0xff) > 200 && ((color >> 8) & 0xff) < 60);
    const unsigned char *body_row = (const unsigned char *)pixels.data + (size_t)60 * (size_t)pixels.stride;
    uint32_t body_color = ((const uint32_t *)body_row)[10];
    assert(((body_color >> 16) & 0xff) < 60 && (body_color & 0xff) > 200);
    d_page_destroy(page);
}

static uint32_t page_pixel(DPage *page, int x, int y)
{
    assert(d_page_paint(page, 0));
    DRenderPixels pixels;
    assert(d_page_pixels(page, &pixels) && pixels.data && pixels.stride >= pixels.width * 4);
    const unsigned char *row = (const unsigned char *)pixels.data + (size_t)y * (size_t)pixels.stride;
    return ((const uint32_t *)row)[x];
}

static void test_stacking_context_tree_paint(void)
{
    const char *bubbling =
        "<!doctype html><style>html,body{margin:0}"
        ".wrap{position:relative;width:100px;height:100px}"
        ".holder{}"
        ".low{position:absolute;left:0;top:0;width:60px;height:60px;background:#ff0000;z-index:2}"
        ".high{position:absolute;left:0;top:0;width:60px;height:60px;background:#00ff00;z-index:10}"
        "</style><div class='wrap'><div class='holder'><div class='high'>H</div></div>"
        "<div class='low'>L</div></div>";
    DPage *page = d_page_create(bubbling, 200, 200, DISTILL_TEST_FONT_DIR);
    assert(page);
    uint32_t color = page_pixel(page, 40, 40);
    assert(((color >> 8) & 0xff) > 200 && ((color >> 16) & 0xff) < 60);
    d_page_destroy(page);

    const char *nested =
        "<!doctype html><style>html,body{margin:0}"
        ".wrap{position:relative;width:100px;height:100px}"
        ".parent{position:absolute;left:0;top:0;width:60px;height:60px;background:#ff0000;z-index:1}"
        ".child{position:absolute;left:0;top:0;width:30px;height:30px;background:#00ff00;z-index:100}"
        ".sibling{position:absolute;left:0;top:0;width:60px;height:60px;background:#0000ff;z-index:2}"
        "</style><div class='wrap'><div class='parent'><div class='child'>C</div></div>"
        "<div class='sibling'>S</div></div>";
    page = d_page_create(nested, 200, 200, DISTILL_TEST_FONT_DIR);
    assert(page);
    color = page_pixel(page, 40, 40);
    assert((color & 0xff) > 200 && ((color >> 16) & 0xff) < 60);
    d_page_destroy(page);
}

static void test_stacking_order_paint(void)
{
    const char *html =
        "<!doctype html><style>html,body{margin:0}"
        ".wrap{position:relative;width:100px;height:100px}"
        ".low{position:absolute;left:0;top:0;width:60px;height:60px;background:#ff0000;z-index:5}"
        ".high{position:absolute;left:0;top:0;width:60px;height:60px;background:#00ff00;z-index:2}</style>"
        "<div class='wrap'><div class='low'>L</div><div class='high'>H</div></div>";
    DPage *page = d_page_create(html, 200, 200, DISTILL_TEST_FONT_DIR);
    assert(page && d_page_paint(page, 0));
    DRenderPixels pixels;
    assert(d_page_pixels(page, &pixels) && pixels.data && pixels.stride >= pixels.width * 4);
    const unsigned char *row = (const unsigned char *)pixels.data + (size_t)10 * (size_t)pixels.stride;
    uint32_t color = ((const uint32_t *)row)[10];
    assert(((color >> 16) & 0xff) > 200 && ((color >> 8) & 0xff) < 60);
    d_page_destroy(page);
}

int main(void)
{
    test_flex_row();
    test_flex_grow_and_column();
    test_grid_columns_and_rows();
    test_positioning();
    test_box_model_and_table();
    test_font_metrics();
    test_flex_wrap();
    test_flex_percentage_gap_and_shrink();
    test_grid_areas_and_spans();
    test_table_spans();
    test_supports_and_layers();
    test_font_spacing();
    test_font_features();
    test_sticky_static_offset();
    test_sticky_scroll_paint();
    test_stacking_context_tree_paint();
    test_stacking_order_paint();
    puts("layout phase6: ok");
    return 0;
}
