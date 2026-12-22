#ifndef DISTILL_COOKIE_H
#define DISTILL_COOKIE_H

/* Cookie-jar rules shared by the engine and its tests.

   The jar itself is libcurl's, in the share used by every request. What lives
   here is how a jar line is interpreted for page JavaScript: which cookies
   belong to a URL, and which of those a script is allowed to see. */

#include <stdbool.h>
#include <time.h>

struct curl_slist;

/* Build the `document.cookie` value visible to scripts for a URL with `host`,
   `path` and `secure_url`. `list` is a CURLINFO_COOKIELIST result in Netscape
   format. Entries marked `#HttpOnly_` stay in the jar for HTTP requests but
   are omitted here. Caller frees. */
char *d_cookie_visible_string(const struct curl_slist *list, const char *host,
                              const char *path, bool secure_url, time_t now);

bool d_cookie_domain_matches(const char *cookie_domain, const char *host);
bool d_cookie_path_matches(const char *cookie_path, const char *path);

/* Turn one `document.cookie = "name=value; Path=...; ..."` assignment into a
   Netscape cookie-jar line for libcurl. Attributes scripts may set are
   honored: Path, Domain, Max-Age, Expires, Secure and SameSite (accepted, as
   libcurl's jar has no same-site field). HttpOnly is refused, as are a Domain
   that does not match `host` and Secure on a non-secure context. Returns NULL
   when the assignment must be ignored. Caller frees. */
char *d_cookie_script_line(const char *assignment, const char *host,
                           const char *request_path, bool secure_context, time_t now);

#endif
