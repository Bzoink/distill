#include "form_submit.h"

#include "cutil.h"


static bool has_scheme(const char *uri, const char *scheme)
{
    size_t length = strlen(scheme);
    return uri && d_ncasecmp(uri, scheme, length) == 0 && uri[length] == ':';
}

bool d_page_uri_allowed(const char *uri)
{
    if (!uri || !*uri) return false;
    if (has_scheme(uri, "http") || has_scheme(uri, "https") || has_scheme(uri, "file")) return true;
#ifdef DISTILL_WINDOWS
    if (((uri[0] >= 'A' && uri[0] <= 'Z') || (uri[0] >= 'a' && uri[0] <= 'z')) &&
        uri[1] == ':' && (uri[2] == '/' || uri[2] == '\\')) return true;
#endif
    return !strchr(uri, ':');
}

bool d_external_uri_allowed(const char *uri)
{
    return has_scheme(uri, "http") || has_scheme(uri, "https") ||
           has_scheme(uri, "mailto") || has_scheme(uri, "tel");
}

char *d_form_encode(const char *text)
{
    DBuffer buffer;
    dbuf_init(&buffer);
    for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; ++p) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' ||
            *p == '.' || *p == '~') {
            dbuf_append(&buffer, (const char *)p, 1);
        } else if (*p == ' ') {
            dbuf_puts(&buffer, "+");
        } else {
            dbuf_printf(&buffer, "%%%02X", *p);
        }
    }
    if (!buffer.data) dbuf_puts(&buffer, "");
    return dbuf_take(&buffer);
}

char *d_form_append_query(const char *action, const char *data)
{
    /* A GET form submission replaces the action URL's query component rather
       than appending to it. Appending turned a search from a results page
       (?q=old) into ?q=old&q=new, and servers reading the first q kept the old
       results. */
    const char *hash = strchr(action, '#');
    size_t length = hash ? (size_t)(hash - action) : strlen(action);
    const char *question = memchr(action, '?', length);
    size_t base_length = question ? (size_t)(question - action) : length;
    char *base = d_strndup(action, base_length);
    const char *suffix = hash ? hash : "";
    char *out = data && *data ? d_cat4(base, "?", data, suffix)
                              : d_cat2(base, suffix);
    free(base);
    return out;
}

static void append_pair(DBuffer *data, const char *name, const char *value)
{
    if (!name || !*name) return;
    if (data->length) dbuf_puts(data, "&");
    char *encoded_name = d_form_encode(name);
    char *encoded_value = d_form_encode(value ? value : "");
    dbuf_puts(data, encoded_name);
    dbuf_puts(data, "=");
    dbuf_puts(data, encoded_value);
    free(encoded_name);
    free(encoded_value);
}

static bool type_is(const DFormField *field, const char *type)
{
    return field->type && d_casecmp(field->type, type) == 0;
}

static bool is_choice(const DFormField *field)
{
    return type_is(field, "checkbox") || type_is(field, "radio");
}

static bool is_action(const DFormField *field)
{
    return type_is(field, "submit") || type_is(field, "reset") || type_is(field, "button");
}

/* A required radio is satisfied by any radio of its name in its form. */
static bool field_is_empty(const DFormField *fields, size_t count, const DFormField *field)
{
    if (type_is(field, "file")) return !field->file_path || !*field->file_path;
    if (type_is(field, "radio")) {
        for (size_t i = 0; i < count; ++i) {
            const DFormField *other = &fields[i];
            if (other->form_index == field->form_index && type_is(other, "radio") &&
                !strcmp(other->name ? other->name : "", field->name ? field->name : "") &&
                other->checked)
                return false;
        }
        return true;
    }
    if (is_choice(field)) return !field->checked;
    return !field->value || !*field->value;
}

static bool field_is_successful(const DFormField *field, const DFormField *submitter)
{
    if (field->disabled || !field->name || !*field->name) return false;
    if (type_is(field, "file")) return field->file_path && *field->file_path;
    if (type_is(field, "submit")) return field == submitter;
    if (type_is(field, "reset") || type_is(field, "button")) return false;
    if (is_choice(field)) return field->checked;
    return true;
}

typedef enum {
    FORM_ENCODING_URLENCODED,
    FORM_ENCODING_MULTIPART,
    FORM_ENCODING_TEXT
} FormEncoding;

static bool parse_enctype(const char *enctype, FormEncoding *encoding)
{
    *encoding = FORM_ENCODING_URLENCODED;
    if (!enctype) return true;
    char *trimmed = d_trim(enctype);
    bool ok = true;
    if (!*trimmed || d_casecmp(trimmed, "application/x-www-form-urlencoded") == 0)
        *encoding = FORM_ENCODING_URLENCODED;
    else if (d_casecmp(trimmed, "multipart/form-data") == 0)
        *encoding = FORM_ENCODING_MULTIPART;
    else if (d_casecmp(trimmed, "text/plain") == 0)
        *encoding = FORM_ENCODING_TEXT;
    else
        ok = false;
    free(trimmed);
    return ok;
}

static uint64_t multipart_seed(const DFormField *fields, size_t count, unsigned form)
{
    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < count; ++i) {
        const DFormField *field = &fields[i];
        if (field->form_index != form) continue;
        for (const char *p = field->name ? field->name : ""; *p; ++p) {
            hash ^= (unsigned char)*p;
            hash *= 1099511628211ULL;
        }
        hash ^= 0xff;
        hash *= 1099511628211ULL;
        for (const char *p = field->value ? field->value : ""; *p; ++p) {
            hash ^= (unsigned char)*p;
            hash *= 1099511628211ULL;
        }
        hash ^= 0xfe;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void append_disposition_name(DBuffer *out, const char *name)
{
    for (const char *p = name ? name : ""; *p; ++p) {
        if (*p == '"') dbuf_puts(out, "%22");
        else if (*p == '\r') dbuf_puts(out, "%0D");
        else if (*p == '\n') dbuf_puts(out, "%0A");
        else dbuf_append(out, p, 1);
    }
}

static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path ? path : "", '/');
    const char *backslash = strrchr(path ? path : "", '\\');
    const char *last = slash > backslash ? slash : backslash;
    return last && last[1] ? last + 1 : (path ? path : "");
}

DFormStatus d_form_build(const DFormField *fields, size_t count, size_t submitter_index,
                         const char *action, const char *method, const char *enctype,
                         DFormRequest *out)
{
    *out = (DFormRequest){0};
    if (!fields || submitter_index >= count) return D_FORM_EMPTY;
    const DFormField *submitter = &fields[submitter_index];
    unsigned form = submitter->form_index;
    size_t in_form = 0;
    for (size_t i = 0; i < count; ++i) in_form += fields[i].form_index == form;
    if (!in_form) return D_FORM_EMPTY;

    FormEncoding encoding;
    if (!parse_enctype(enctype, &encoding)) {
        out->unsupported = d_cat2("unsupported form encoding: ", enctype ? enctype : "");
        return D_FORM_UNSUPPORTED_ENCODING;
    }
    bool has_selected_file = false;
    for (size_t i = 0; i < count; ++i) {
        if (fields[i].form_index == form && type_is(&fields[i], "file") &&
            fields[i].file_path && *fields[i].file_path) {
            has_selected_file = true;
            break;
        }
    }
    if (has_selected_file && encoding != FORM_ENCODING_MULTIPART) {
        out->unsupported = d_strdup("file uploads require multipart/form-data");
        return D_FORM_UNSUPPORTED_ENCODING;
    }

    for (size_t i = 0; i < count; ++i) {
        const DFormField *field = &fields[i];
        if (field->form_index != form || field->disabled || !field->required || is_action(field))
            continue;
        if (field_is_empty(fields, count, field)) {
            out->missing = d_strdup(field->name && *field->name ? field->name : "field");
            return D_FORM_MISSING_REQUIRED;
        }
    }

    if (!d_page_uri_allowed(action)) return D_FORM_BLOCKED;
    bool post = method && d_casecmp(method, "post") == 0;

    DBuffer data;
    dbuf_init(&data);
    if (!post || encoding == FORM_ENCODING_URLENCODED) {
        for (size_t i = 0; i < count; ++i) {
            const DFormField *field = &fields[i];
            if (field->form_index != form || !field_is_successful(field, submitter)) continue;
            append_pair(&data, field->name, field->value);
        }
    } else if (encoding == FORM_ENCODING_TEXT) {
        for (size_t i = 0; i < count; ++i) {
            const DFormField *field = &fields[i];
            if (field->form_index != form || !field_is_successful(field, submitter)) continue;
            dbuf_printf(&data, "%s=%s\r\n", field->name, field->value ? field->value : "");
        }
    } else {
        char boundary[64];
        snprintf(boundary, sizeof(boundary), "----DistillFormBoundary%016llx",
                 (unsigned long long)multipart_seed(fields, count, form));
        for (size_t i = 0; i < count; ++i) {
            const DFormField *field = &fields[i];
            if (field->form_index != form || !field_is_successful(field, submitter)) continue;
            dbuf_printf(&data, "--%s\r\nContent-Disposition: form-data; name=\"", boundary);
            append_disposition_name(&data, field->name);
            if (type_is(field, "file")) {
                size_t file_length = 0;
                char *file_data = d_read_file(field->file_path, &file_length);
                if (!file_data) {
                    out->unsupported = d_cat2("unable to read file: ", field->file_path);
                    dbuf_free(&data);
                    free(out->content_type);
                    out->content_type = NULL;
                    return D_FORM_UNSUPPORTED_ENCODING;
                }
                dbuf_puts(&data, "\"; filename=\"");
                append_disposition_name(&data, path_basename(field->file_path));
                dbuf_puts(&data, "\"\r\nContent-Type: application/octet-stream\r\n\r\n");
                dbuf_append(&data, file_data, file_length);
                dbuf_puts(&data, "\r\n");
                free(file_data);
            } else {
                dbuf_puts(&data, "\"\r\n\r\n");
                dbuf_puts(&data, field->value ? field->value : "");
                dbuf_puts(&data, "\r\n");
            }
        }
        dbuf_printf(&data, "--%s--\r\n", boundary);
        char *header = d_cat2("multipart/form-data; boundary=", boundary);
        out->content_type = header;
    }
    const char *body = data.data ? data.data : "";
    out->method = d_strdup(post ? "POST" : "GET");
    out->target = post ? d_strdup(action) : d_form_append_query(action, body);
    if (post) {
        out->body_length = data.length;
        out->body = d_xmalloc(data.length + 1);
        if (data.length) memcpy(out->body, data.data, data.length);
        out->body[data.length] = '\0';
    } else {
        out->body = NULL;
        out->body_length = 0;
    }
    if (post && encoding == FORM_ENCODING_URLENCODED)
        out->content_type = d_strdup("application/x-www-form-urlencoded");
    else if (post && encoding == FORM_ENCODING_TEXT)
        out->content_type = d_strdup("text/plain");
    dbuf_free(&data);
    return D_FORM_OK;
}

void d_form_request_free(DFormRequest *request)
{
    if (!request) return;
    free(request->target);
    free(request->method);
    free(request->content_type);
    /* The body may be a password. */
    if (request->body) memset(request->body, 0, request->body_length);
    free(request->body);
    free(request->missing);
    free(request->unsupported);
    *request = (DFormRequest){0};
}
