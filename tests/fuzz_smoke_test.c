/* Deterministic smoke fuzzing for the parsers and builders that accept page
   input. The goal is not exhaustive fuzzing but catching crashes, leaks of
   state and malformed output on hostile strings in ordinary CTest runs. */

#include "form_submit.h"
#include "page.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DISTILL_TEST_FONT_DIR
#define DISTILL_TEST_FONT_DIR "../external/fonts"
#endif

static unsigned int next_word(unsigned int *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static void random_text(unsigned int *state, char *out, size_t capacity,
                        const char *alphabet)
{
    size_t alphabet_length = strlen(alphabet);
    size_t length = next_word(state) % (capacity - 1);
    for (size_t i = 0; i < length; ++i)
        out[i] = alphabet[next_word(state) % alphabet_length];
    out[length] = '\0';
}

static void test_layout_fuzz(void)
{
    static const char alphabet[] =
        "abcdefghijklmnopqrstuvwxyz0123456789{}[]():;,.@#%+-/*_\\\"' =\\t\\n<>";
    static const char *const prefixes[] = {
        "div{", ".a{", "#b{", "div > span{", "[data-x] {", ":root{",
        "@media screen{", "@supports (display: grid){", "@layer a, b;",
        "@import url(\"x.css\");", "div:is(.a,.b){", "div:where(.a){",
    };
    unsigned int state = 0x1a2b3c4du;
    char css[512];
    char html[2048];
    for (int iteration = 0; iteration < 180; ++iteration) {
        random_text(&state, css, sizeof(css), alphabet);
        const char *prefix = prefixes[next_word(&state) % (sizeof(prefixes) / sizeof(prefixes[0]))];
        snprintf(html, sizeof(html),
                 "<!doctype html><meta charset=\"utf-8\">"
                 "<style>%s%s</style>"
                 "<div class=\"a\" id=\"b\" data-x=\"1\"><span>Text %d</span>"
                 "<p style=\"%s\">Paragraph</p></div>",
                 prefix, css, iteration, css);
        int width = 120 + (int)(next_word(&state) % 500);
        DPage *page = d_page_create(html, width, 120, DISTILL_TEST_FONT_DIR);
        assert(page);
        size_t count = d_page_text_boxes(page, NULL, 0);
        assert(count <= 16384);
        if (count) {
            DTextBox *boxes = calloc(count, sizeof(*boxes));
            assert(boxes);
            assert(d_page_text_boxes(page, boxes, count) == count);
            free(boxes);
        }
        d_page_destroy(page);
    }
}

static void test_form_fuzz(void)
{
    static const char alphabet[] = "abcXYZ019 &%+/=;\\r\\n\\t<>\\\"'";
    static const char *const types[] = {"text", "password", "hidden", "checkbox", "radio", "file", "submit"};
    static const char *const enctypes[] = {
        "", "application/x-www-form-urlencoded", "multipart/form-data", "text/plain", "application/unknown",
    };
    static const char *const methods[] = {"get", "post", "GET", "POST", "bad"};
    unsigned int state = 0x9e3779b9u;
    for (int iteration = 0; iteration < 600; ++iteration) {
        DFormField fields[6];
        memset(fields, 0, sizeof(fields));
        char names[6][32];
        char values[6][64];
        for (size_t i = 0; i < 6; ++i) {
            random_text(&state, names[i], sizeof(names[i]), alphabet);
            random_text(&state, values[i], sizeof(values[i]), alphabet);
            fields[i] = (DFormField){
                .form_index = (unsigned)(next_word(&state) % 2),
                .tag = "input",
                .type = types[next_word(&state) % (sizeof(types) / sizeof(types[0]))],
                .name = names[i],
                .value = values[i],
                .checked = (next_word(&state) & 1) != 0,
                .disabled = (next_word(&state) & 7) == 0,
                .required = (next_word(&state) & 3) == 0,
            };
        }
        size_t submitter = next_word(&state) % 6;
        DFormRequest request;
        DFormStatus status = d_form_build(fields, 6, submitter,
                                          (next_word(&state) & 1) ? "https://example.test/u" : "javascript:x",
                                          methods[next_word(&state) % (sizeof(methods) / sizeof(methods[0]))],
                                          enctypes[next_word(&state) % (sizeof(enctypes) / sizeof(enctypes[0]))],
                                          &request);
        assert(status >= D_FORM_OK && status <= D_FORM_UNSUPPORTED_ENCODING);
        if (status == D_FORM_OK) {
            assert(request.target && request.method);
            if (!strcmp(request.method, "GET")) assert(request.body == NULL);
            if (request.body && request.body_length)
                assert(request.body[request.body_length] == '\0');
        }
        d_form_request_free(&request);
        assert(request.target == NULL && request.body == NULL);
    }
}

int main(void)
{
    test_layout_fuzz();
    test_form_fuzz();
    puts("fuzz smoke: ok");
    return 0;
}
