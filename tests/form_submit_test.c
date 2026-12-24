/* The request a form sends, independent of which front end filled it in. */

#include "form_submit.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static DFormStatus build(const DFormField *fields, size_t count, size_t submitter,
                         const char *action, const char *method, DFormRequest *out)
{
    return d_form_build(fields, count, submitter, action, method, NULL, out);
}

static void test_get_and_encoding(void)
{
    DFormField fields[] = {
        {.form_index = 0, .tag = "input", .type = "search", .name = "q", .value = "a b&c/\xc3\xa5"},
        {.form_index = 0, .tag = "input", .type = "hidden", .name = "token", .value = "T"},
        {.form_index = 0, .tag = "button", .type = "submit", .name = "go", .value = "Search"},
        {.form_index = 0, .tag = "button", .type = "submit", .name = "other", .value = "No"},
        {.form_index = 0, .tag = "input", .type = "text", .name = "", .value = "unnamed"},
        {.form_index = 0, .tag = "input", .type = "text", .name = "off", .value = "x", .disabled = true},
        {.form_index = 1, .tag = "input", .type = "text", .name = "elsewhere", .value = "y"},
    };
    DFormRequest request;
    assert(build(fields, 7, 2, "https://example.com/find?lang=en#top", "get", &request) == D_FORM_OK);
    assert(!strcmp(request.method, "GET"));
    assert(!request.body);
    assert(!strcmp(request.target,
                   "https://example.com/find?q=a+b%26c%2F%C3%A5&token=T&go=Search#top"));
    d_form_request_free(&request);

    assert(build(fields, 7, 2, "https://example.com/find", "GET", &request) == D_FORM_OK);
    assert(!strcmp(request.target, "https://example.com/find?q=a+b%26c%2F%C3%A5&token=T&go=Search"));
    d_form_request_free(&request);

    /* Re-submitting from a results page replaces its q instead of compounding
       it into ?q=old&q=new. */
    DFormField search[] = {
        {.form_index = 0, .tag = "input", .type = "text", .name = "q", .value = "star research"},
        {.form_index = 0, .tag = "input", .type = "submit", .name = "", .value = "Search"},
    };
    assert(build(search, 2, 1, "https://wiby.me/?q=monkeys", "get", &request) == D_FORM_OK);
    assert(!strcmp(request.target, "https://wiby.me/?q=star+research"));
    d_form_request_free(&request);
}

static void test_post_and_choices(void)
{
    DFormField fields[] = {
        {.tag = "input", .type = "password", .name = "pw", .value = "s3cret"},
        {.tag = "input", .type = "checkbox", .name = "keep", .value = "on", .checked = true},
        {.tag = "input", .type = "checkbox", .name = "spam", .value = "on", .checked = false},
        {.tag = "input", .type = "radio", .name = "size", .value = "s"},
        {.tag = "input", .type = "radio", .name = "size", .value = "m", .checked = true},
        {.tag = "select", .type = "text", .name = "pick", .value = "b"},
        {.tag = "button", .type = "submit", .name = "", .value = ""},
    };
    DFormRequest request;
    assert(build(fields, 7, 6, "https://example.com/login", "Post", &request) == D_FORM_OK);
    assert(!strcmp(request.method, "POST"));
    assert(!strcmp(request.target, "https://example.com/login"));
    assert(!strcmp(request.body, "pw=s3cret&keep=on&size=m&pick=b"));
    assert(!strcmp(request.content_type, "application/x-www-form-urlencoded"));
    d_form_request_free(&request);
    assert(!request.body && !request.target && !request.content_type);
}

static void test_refusals(void)
{
    DFormField fields[] = {
        {.tag = "input", .type = "text", .name = "who", .value = "", .required = true},
        {.tag = "input", .type = "radio", .name = "r", .value = "1", .required = true},
        {.tag = "input", .type = "radio", .name = "r", .value = "2"},
        {.tag = "button", .type = "submit", .name = "go", .value = "1"},
    };
    DFormRequest request;
    assert(build(fields, 4, 3, "https://example.com/", "get", &request) == D_FORM_MISSING_REQUIRED);
    assert(!strcmp(request.missing, "who"));
    d_form_request_free(&request);

    fields[0].value = "me";
    assert(build(fields, 4, 3, "https://example.com/", "get", &request) == D_FORM_MISSING_REQUIRED);
    assert(!strcmp(request.missing, "r"));
    d_form_request_free(&request);

    /* Any radio of the name satisfies it, not only the one marked required. */
    fields[2].checked = true;
    assert(build(fields, 4, 3, "https://example.com/", "get", &request) == D_FORM_OK);
    assert(!strcmp(request.target, "https://example.com/?who=me&r=2&go=1"));
    d_form_request_free(&request);

    assert(build(fields, 4, 3, "javascript:alert(1)", "get", &request) == D_FORM_BLOCKED);
    d_form_request_free(&request);
    assert(build(fields, 4, 9, "https://example.com/", "get", &request) == D_FORM_EMPTY);
}

static void test_encodings(void)
{
    DFormField fields[] = {
        {.form_index = 0, .tag = "input", .type = "text", .name = "q", .value = "x"},
        {.form_index = 0, .tag = "input", .type = "file", .name = "f", .value = ""},
        {.form_index = 0, .tag = "button", .type = "submit", .name = "go", .value = "1"},
    };
    DFormRequest request;
    /* An unselected file input contributes no part. */
    assert(d_form_build(fields, 3, 2, "https://example.com/u", "post",
                        "multipart/form-data", &request) == D_FORM_OK);
    assert(strstr(request.content_type, "multipart/form-data; boundary=") != NULL);
    assert(strstr(request.body, "name=\"q\"") != NULL);
    assert(strstr(request.body, "name=\"f\"") == NULL);
    d_form_request_free(&request);

    assert(d_form_build(fields, 3, 2, "https://example.com/u", "post",
                        "text/plain", &request) == D_FORM_OK);
    assert(!strcmp(request.body, "q=x\r\ngo=1\r\n"));
    d_form_request_free(&request);

    assert(d_form_build(fields, 3, 2, "https://example.com/u", "post",
                        "application/x-www-form-urlencoded", &request) == D_FORM_OK);
    assert(!strcmp(request.body, "q=x&go=1"));
    d_form_request_free(&request);

    const char *upload_path = "distill-form-upload.tmp";
    FILE *upload_file = fopen(upload_path, "wb");
    assert(upload_file);
    const unsigned char upload_bytes[] = {'a', 0, 'b', '\n'};
    assert(fwrite(upload_bytes, 1, sizeof(upload_bytes), upload_file) == sizeof(upload_bytes));
    fclose(upload_file);
    fields[1].file_path = upload_path;
    assert(d_form_build(fields, 3, 2, "https://example.com/u", "post",
                        "text/plain", &request) == D_FORM_UNSUPPORTED_ENCODING);
    assert(request.unsupported && strstr(request.unsupported, "multipart/form-data"));
    d_form_request_free(&request);
    assert(d_form_build(fields, 3, 2, "https://example.com/u", "post",
                        "application/x-www-form-urlencoded", &request) == D_FORM_UNSUPPORTED_ENCODING);
    d_form_request_free(&request);
    assert(d_form_build(fields, 3, 2, "https://example.com/u", "post",
                        "multipart/form-data", &request) == D_FORM_OK);
    const char *file_headers =
        "Content-Disposition: form-data; name=\"f\"; filename=\"distill-form-upload.tmp\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n";
    const char *part = strstr(request.body, file_headers);
    assert(part != NULL);
    part += strlen(file_headers);
    assert(memcmp(part, upload_bytes, sizeof(upload_bytes)) == 0);
    assert(request.body_length > sizeof(upload_bytes));
    d_form_request_free(&request);
    fields[1].file_path = NULL;
    assert(remove(upload_path) == 0);

    DFormField text_only[] = {
        {.form_index = 0, .tag = "input", .type = "text", .name = "q", .value = "x"},
        {.form_index = 0, .tag = "button", .type = "submit", .name = "go", .value = "1"},
    };
    assert(d_form_build(text_only, 2, 1, "https://example.com/u", "post",
                        "application/x-unknown", &request) == D_FORM_UNSUPPORTED_ENCODING);
    assert(request.unsupported && strstr(request.unsupported, "application/x-unknown"));
    d_form_request_free(&request);

    assert(d_form_build(text_only, 2, 1, "https://example.com/u", "post",
                        "APPLICATION/X-WWW-FORM-URLENCODED", &request) == D_FORM_OK);
    assert(!strcmp(request.body, "q=x&go=1"));
    assert(!strcmp(request.content_type, "application/x-www-form-urlencoded"));
    d_form_request_free(&request);

    assert(d_form_build(text_only, 2, 1, "https://example.com/u", "post",
                        "text/plain", &request) == D_FORM_OK);
    assert(!strcmp(request.body, "q=x\r\ngo=1\r\n"));
    assert(!strcmp(request.content_type, "text/plain"));
    d_form_request_free(&request);

    assert(d_form_build(text_only, 2, 1, "https://example.com/u", "post",
                        "multipart/form-data", &request) == D_FORM_OK);
    assert(!strncmp(request.content_type, "multipart/form-data; boundary=", 30));
    const char *boundary = request.content_type + 30;
    char expected[512];
    snprintf(expected, sizeof expected,
             "--%s\r\nContent-Disposition: form-data; name=\"q\"\r\n\r\nx\r\n"
             "--%s\r\nContent-Disposition: form-data; name=\"go\"\r\n\r\n1\r\n"
             "--%s--\r\n", boundary, boundary, boundary);
    assert(!strcmp(request.body, expected));
    d_form_request_free(&request);

    /* GET ignores the enctype and always sends a urlencoded query. */
    assert(d_form_build(text_only, 2, 1, "https://example.com/u", "get",
                        "multipart/form-data", &request) == D_FORM_OK);
    assert(!strcmp(request.target, "https://example.com/u?q=x&go=1"));
    assert(!request.body && !request.content_type);
    d_form_request_free(&request);
}

static void test_uri_rules(void)
{
    assert(d_page_uri_allowed("https://a/") && d_page_uri_allowed("file:///x") &&
           d_page_uri_allowed("example.com/path"));
    assert(!d_page_uri_allowed("distill-play:https://a/x.mp3") && !d_page_uri_allowed(""));
    assert(d_external_uri_allowed("mailto:a@b") && !d_external_uri_allowed("file:///etc/passwd"));
}

int main(void)
{
    test_get_and_encoding();
    test_post_and_choices();
    test_refusals();
    test_encodings();
    test_uri_rules();
    puts("form submit: ok");
    return 0;
}
