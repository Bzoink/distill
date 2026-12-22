#ifndef DISTILL_COOKIE_H
#define DISTILL_COOKIE_H

/* Cookie-jar rules shared by the engine and its tests.

   The jar itself is libcurl's, in the share used by every request. What lives
   here is how a jar line is interpreted for page JavaScript: which cookies
   belong to a URL, and which of those a script is allowed to see. */

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

struct curl_slist;

typedef enum {
    D_COOKIE_SAMESITE_LAX = 0,
    D_COOKIE_SAMESITE_STRICT = 1,
    D_COOKIE_SAMESITE_NONE = 2
} DCookieSameSite;

/* SameSite metadata lives beside libcurl's jar because Netscape cookie lines
   have no field for it. */
typedef struct {
    char *domain, *path, *name;
    DCookieSameSite samesite;
} DCookieMeta;

typedef struct {
    DCookieMeta *items;
    size_t count, capacity;
} DCookieMetadata;

void d_cookie_metadata_free(DCookieMetadata *metadata);
void d_cookie_metadata_set(DCookieMetadata *metadata, const char *domain,
                           const char *path, const char *name, DCookieSameSite samesite);
DCookieSameSite d_cookie_metadata_get(const DCookieMetadata *metadata, const char *domain,
                                      const char *path, const char *name);
void d_cookie_metadata_record_line(DCookieMetadata *metadata, const char *line,
                                   DCookieSameSite samesite);

/* Build the `document.cookie` value visible to scripts for a URL with `host`,
   `path` and `secure_url`. `list` is a CURLINFO_COOKIELIST result in Netscape
   format. Entries marked `#HttpOnly_` stay in the jar for HTTP requests but
   are omitted here. Caller frees. */
char *d_cookie_visible_string(const struct curl_slist *list, const char *host,
                              const char *path, bool secure_url, time_t now);

/* Build the Cookie header value for an HTTP request. Unlike the script value,
   HttpOnly cookies are included. When `same_site_request` is false, only
   SameSite=None cookies with the Secure attribute are included. Caller frees. */
char *d_cookie_request_string(const struct curl_slist *list, const char *host,
                              const char *path, bool secure_url, time_t now,
                              bool same_site_request, const DCookieMetadata *metadata);

bool d_cookie_domain_matches(const char *cookie_domain, const char *host);
bool d_cookie_path_matches(const char *cookie_path, const char *path);

/* Turn one `document.cookie = "name=value; Path=...; ..."` assignment into a
   Netscape cookie-jar line for libcurl. Attributes scripts may set are
   honored: Path, Domain, Max-Age, Expires, Secure and SameSite. HttpOnly is
   refused, as are a Domain that does not match `host` and Secure on a
   non-secure context. Returns NULL when the assignment must be ignored.
   Caller frees. */
char *d_cookie_script_line(const char *assignment, const char *host,
                           const char *request_path, bool secure_context, time_t now,
                           DCookieSameSite *samesite_out);

/* The same for a server Set-Cookie header value. Server cookies may set
   HttpOnly and Secure; SameSite defaults to Lax when absent or invalid. */
char *d_cookie_server_line(const char *header_value, const char *host,
                           const char *request_path, bool secure_context, time_t now,
                           DCookieSameSite *samesite_out);

#endif
