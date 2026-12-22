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

int main(void)
{
    test_flex_row();
    test_flex_grow_and_column();
    test_grid_columns_and_rows();
    test_positioning();
    test_box_model_and_table();
    test_font_metrics();
    puts("layout phase6: ok");
    return 0;
}
