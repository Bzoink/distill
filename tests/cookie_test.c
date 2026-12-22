/* What page JavaScript may see in document.cookie: the jar's URL filtering,
   expiry and the HttpOnly boundary between HTTP requests and scripts. */

#include "cookie.h"

#include <assert.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static struct curl_slist *jar(const char **lines, size_t count)
{
    struct curl_slist *list = NULL;
    for (size_t i = 0; i < count; ++i) list = curl_slist_append(list, lines[i]);
    return list;
}

static void test_httponly_hidden(void)
{
    const char *lines[] = {
        "#HttpOnly_example.com\tFALSE\t/\tFALSE\t0\tsid\tsecret",
        "example.com\tFALSE\t/\tFALSE\t0\ttheme\tnight",
    };
    struct curl_slist *list = jar(lines, 2);
    char *visible = d_cookie_visible_string(list, "example.com", "/", false, 1000);
    assert(!strcmp(visible, "theme=night"));
    assert(strstr(visible, "sid") == NULL && strstr(visible, "secret") == NULL);
    free(visible);
    curl_slist_free_all(list);
}

static void test_url_filtering(void)
{
    const char *lines[] = {
        "example.com\tFALSE\t/\tFALSE\t0\troot\t1",
        "example.com\tFALSE\t/admin\tFALSE\t0\tadmin\t2",
        ".example.com\tTRUE\t/\tFALSE\t0\tsub\t3",
        "example.com\tFALSE\t/\tTRUE\t0\tsecure\t4",
        "example.com\tFALSE\t/\tFALSE\t1000\texpired\t5",
        "example.com\tFALSE\t/\tFALSE\t2000\tfuture\t6",
        "other.com\tFALSE\t/\tFALSE\t0\tother\t7",
    };
    struct curl_slist *list = jar(lines, 7);
    time_t now = 1001;
    char *visible = d_cookie_visible_string(list, "example.com", "/admin/page", false, now);
    assert(!strcmp(visible, "root=1; admin=2; sub=3; future=6"));
    free(visible);

    visible = d_cookie_visible_string(list, "www.example.com", "/", true, now);
    assert(!strcmp(visible, "root=1; sub=3; secure=4; future=6"));
    free(visible);

    /* An expired cookie is hidden; a zero expiry in the jar means session. */
    visible = d_cookie_visible_string(list, "example.com", "/", false, 2001);
    assert(!strcmp(visible, "root=1; sub=3"));
    free(visible);
    curl_slist_free_all(list);
}

static void test_domain_and_path_rules(void)
{
    assert(d_cookie_domain_matches("example.com", "example.com"));
    assert(d_cookie_domain_matches(".example.com", "www.example.com"));
    assert(!d_cookie_domain_matches("example.com", "notexample.com"));
    assert(!d_cookie_domain_matches("other.com", "example.com"));

    assert(d_cookie_path_matches("/", "/anything"));
    assert(d_cookie_path_matches("/admin", "/admin"));
    assert(d_cookie_path_matches("/admin", "/admin/page"));
    assert(d_cookie_path_matches("/admin/", "/admin/page"));
    assert(!d_cookie_path_matches("/admin", "/administrator"));
    assert(!d_cookie_path_matches("/admin", "/other"));
}

static void test_script_cookie_attributes(void)
{
    time_t now = 1000;
    char *line = d_cookie_script_line("sid=abc; Path=/app; Max-Age=60; Secure; SameSite=Lax",
                                      "example.com", "/app/page", true, now);
    assert(line && !strcmp(line, "example.com\tFALSE\t/app\tTRUE\t1060\tsid\tabc"));
    free(line);

    /* Without Path, the cookie gets the request's directory. */
    line = d_cookie_script_line("a=1", "example.com", "/docs/page", false, now);
    assert(line && !strcmp(line, "example.com\tFALSE\t/docs\tFALSE\t0\ta\t1"));
    free(line);

    /* An explicit Domain makes it apply to subdomains too. */
    line = d_cookie_script_line("d=2; Domain=.example.com; Path=/",
                                "www.example.com", "/", false, now);
    assert(line && !strcmp(line, ".example.com\tTRUE\t/\tFALSE\t0\td\t2"));
    free(line);

    line = d_cookie_script_line("e=3; Expires=Wed, 21 Oct 2037 07:28:00 GMT",
                                "example.com", "/", false, now);
    assert(line && !strcmp(line, "example.com\tFALSE\t/\tFALSE\t2139722880\te\t3"));
    free(line);

    /* Max-Age takes precedence over Expires. */
    line = d_cookie_script_line("m=4; Max-Age=10; Expires=Wed, 21 Oct 2037 07:28:00 GMT",
                                "example.com", "/", false, now);
    assert(line && !strcmp(line, "example.com\tFALSE\t/\tFALSE\t1010\tm\t4"));
    free(line);

    /* Max-Age zero expires immediately. */
    line = d_cookie_script_line("gone=5; Max-Age=0", "example.com", "/", false, now);
    assert(line && strstr(line, "\t1\tgone\t5") != NULL);
    free(line);

    /* An invalid Path falls back to the default path. */
    line = d_cookie_script_line("p=6; Path=relative", "example.com", "/docs/page", false, now);
    assert(line && !strcmp(line, "example.com\tFALSE\t/docs\tFALSE\t0\tp\t6"));
    free(line);

    /* Scripts cannot create HttpOnly cookies, cross-domain cookies, or Secure
       cookies on a non-secure page. */
    assert(!d_cookie_script_line("x=1; HttpOnly", "example.com", "/", false, now));
    assert(!d_cookie_script_line("x=1; Domain=other.com", "example.com", "/", false, now));
    assert(!d_cookie_script_line("x=1; Secure", "example.com", "/", false, now));
    assert(!d_cookie_script_line("=x", "example.com", "/", false, now));
    assert(!d_cookie_script_line("x=1\r\n; Path=/", "example.com", "/", false, now));
}

int main(void)
{
    test_httponly_hidden();
    test_url_filtering();
    test_domain_and_path_rules();
    test_script_cookie_attributes();
    puts("cookie: ok");
    return 0;
}
