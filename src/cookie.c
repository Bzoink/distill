#include "cookie.h"

#include "cutil.h"

#include <curl/curl.h>

#include <limits.h>

bool d_cookie_domain_matches(const char *cookie_domain, const char *host)
{
    while (*cookie_domain == '.') ++cookie_domain;
    size_t domain_length = strlen(cookie_domain);
    size_t host_length = strlen(host);
    if (domain_length > host_length) return false;
    const char *suffix = host + host_length - domain_length;
    return d_ieq(suffix, cookie_domain) &&
           (suffix == host || suffix[-1] == '.');
}

bool d_cookie_path_matches(const char *cookie_path, const char *path)
{
    if (!cookie_path || !*cookie_path) cookie_path = "/";
    if (!path || !*path) path = "/";
    size_t length = strlen(cookie_path);
    if (strncmp(cookie_path, path, length) != 0) return false;
    return length == 1 || path[length] == '\0' || cookie_path[length - 1] == '/' ||
           path[length] == '/';
}

static bool cookie_has_control(const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p)
        if (*p < 0x20 || *p == 0x7f) return true;
    return false;
}

static bool cookie_name_valid(const char *name)
{
    if (!*name || cookie_has_control(name)) return false;
    for (const char *p = name; *p; ++p)
        if (*p == ' ' || *p == '\t' || *p == '=' || *p == ';' || *p == ',') return false;
    return true;
}

static bool cookie_is_ip_literal(const char *host)
{
    if (strchr(host, ':')) return true;
    for (const char *p = host; *p; ++p)
        if (!((*p >= '0' && *p <= '9') || *p == '.')) return false;
    return strchr(host, '.') != NULL;
}

static char *cookie_default_path(const char *request_path)
{
    if (!request_path || request_path[0] != '/') return d_strdup("/");
    const char *slash = strrchr(request_path, '/');
    if (!slash || slash == request_path) return d_strdup("/");
    return d_strndup(request_path, (size_t)(slash - request_path));
}

/* Parse a non-negative decimal attribute; returns false for anything else. */
static bool cookie_parse_seconds(const char *value, long long *seconds)
{
    if (!*value) return false;
    const char *p = value;
    bool negative = false;
    if (*p == '-' || *p == '+') {
        negative = *p == '-';
        ++p;
    }
    if (!*p) return false;
    long long result = 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        if (result > (LLONG_MAX - 9) / 10) return false;
        result = result * 10 + (*p - '0');
    }
    *seconds = negative ? -result : result;
    return true;
}

char *d_cookie_script_line(const char *assignment, const char *host,
                           const char *request_path, bool secure_context, time_t now)
{
    if (!assignment || !host || !*host) return NULL;
    if (cookie_has_control(assignment)) return NULL;

    char *copy = d_strdup(assignment);
    char *semicolon = strchr(copy, ';');
    if (semicolon) *semicolon = '\0';
    char *equals = strchr(copy, '=');
    if (!equals) { free(copy); return NULL; }
    *equals = '\0';
    char *raw_name = d_trim(copy);
    char *raw_value = d_trim(equals + 1);
    char *name = d_strdup(raw_name);
    char *value = d_strdup(raw_value);
    if (!cookie_name_valid(name) || strchr(value, '\t')) {
        free(copy); free(name); free(value);
        return NULL;
    }

    char *domain_attr = NULL;
    char *path_attr = NULL;
    bool secure = false;
    bool have_max_age = false;
    long long max_age = 0;
    bool have_expires = false;
    time_t expires = 0;

    char *cursor = semicolon ? semicolon + 1 : NULL;
    while (cursor && *cursor) {
        char *next = strchr(cursor, ';');
        if (next) *next = '\0';
        char *piece = d_trim(cursor);
        if (*piece) {
            char *eq = strchr(piece, '=');
            char *attr_name = piece;
            char *attr_value = "";
            if (eq) {
                *eq = '\0';
                attr_value = d_trim(eq + 1);
                attr_name = d_trim(attr_name);
            }
            if (d_ieq(attr_name, "HttpOnly")) {
                /* A script may not create an HttpOnly cookie. */
                free(domain_attr); free(path_attr);
                free(copy); free(name); free(value);
                return NULL;
            }
            if (d_ieq(attr_name, "Path")) {
                free(path_attr);
                path_attr = d_strdup(attr_value);
            } else if (d_ieq(attr_name, "Domain")) {
                free(domain_attr);
                domain_attr = d_strdup(attr_value);
            } else if (d_ieq(attr_name, "Secure")) {
                secure = true;
            } else if (d_ieq(attr_name, "Max-Age")) {
                long long seconds = 0;
                if (cookie_parse_seconds(attr_value, &seconds)) {
                    have_max_age = true;
                    max_age = seconds;
                }
            } else if (d_ieq(attr_name, "Expires")) {
                time_t parsed = curl_getdate(attr_value, NULL);
                if (parsed != (time_t)-1) {
                    have_expires = true;
                    expires = parsed;
                }
            }
            /* SameSite is syntactically accepted; libcurl's jar has no field
               for it, and single-origin engine requests are same-site. */
        }
        cursor = next ? next + 1 : NULL;
    }

    if (secure && !secure_context) {
        free(domain_attr); free(path_attr);
        free(copy); free(name); free(value);
        return NULL;
    }

    char *host_lower = d_lower(host);
    bool domain_cookie = false;
    char *domain = NULL;
    if (domain_attr && *domain_attr) {
        const char *raw = domain_attr;
        while (*raw == '.') ++raw;
        char *normalized = d_lower(raw);
        if (!*normalized || cookie_has_control(normalized) || strchr(normalized, '\t') ||
            !d_cookie_domain_matches(normalized, host_lower) ||
            (cookie_is_ip_literal(host_lower) && !d_eq(normalized, host_lower)) ||
            (!d_eq(normalized, host_lower) && !strchr(normalized, '.'))) {
            free(normalized);
            free(domain_attr); free(path_attr);
            free(host_lower); free(copy); free(name); free(value);
            return NULL;
        }
        domain = d_cat2(".", normalized);
        domain_cookie = true;
        free(normalized);
    } else {
        domain = d_strdup(host_lower);
    }
    free(host_lower);

    char *path = NULL;
    if (path_attr && path_attr[0] == '/' && !cookie_has_control(path_attr) &&
        !strchr(path_attr, '\t'))
        path = d_strdup(path_attr);
    else
        path = cookie_default_path(request_path);

    time_t expiry = 0;
    if (have_max_age) {
        if (max_age <= 0) expiry = 1;
        else if (max_age > (long long)(LLONG_MAX - now)) expiry = (time_t)LLONG_MAX;
        else expiry = now + (time_t)max_age;
    } else if (have_expires) {
        expiry = expires;
    }

    DBuffer line;
    dbuf_init(&line);
    dbuf_printf(&line, "%s\t%s\t%s\t%s\t%lld\t%s\t%s",
                domain, domain_cookie ? "TRUE" : "FALSE", path,
                secure ? "TRUE" : "FALSE", (long long)expiry, name, value);

    free(domain);
    free(path);
    free(domain_attr); free(path_attr);
    free(copy); free(name); free(value);
    return dbuf_take(&line);
}

char *d_cookie_visible_string(const struct curl_slist *list, const char *host,
                              const char *path, bool secure_url, time_t now)
{
    DBuffer out;
    dbuf_init(&out);
    for (const struct curl_slist *item = list; item; item = item->next) {
        char *line = d_strdup(item->data);
        char *fields[7] = {0};
        size_t field_count = 0;
        char *cursor = line;
        while (field_count < 7) {
            fields[field_count++] = cursor;
            char *tab = strchr(cursor, '\t');
            if (!tab) break;
            *tab = '\0';
            cursor = tab + 1;
        }
        if (field_count == 7) {
            const char *domain = fields[0];
            /* libcurl marks an HttpOnly cookie on the domain field. The
               cookie remains in the jar for requests; scripts must not see
               it in document.cookie. */
            bool http_only = d_starts(domain, "#HttpOnly_");
            if (http_only) domain += strlen("#HttpOnly_");
            long long expires = strtoll(fields[4], NULL, 10);
            bool valid_expiry = expires <= 0 || (time_t)expires > now;
            bool domain_ok = d_cookie_domain_matches(domain, host ? host : "");
            bool path_ok = d_cookie_path_matches(fields[2], path ? path : "/");
            bool secure_ok = !d_ieq(fields[3], "TRUE") || secure_url;
            if (!http_only && valid_expiry && domain_ok && path_ok && secure_ok &&
                *fields[5]) {
                if (out.length) dbuf_puts(&out, "; ");
                dbuf_printf(&out, "%s=%s", fields[5], fields[6]);
            }
        }
        free(line);
    }
    return dbuf_take(&out);
}
