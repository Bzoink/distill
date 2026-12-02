#include "search.h"

#include "cutil.h"
#include "datadir.h"
#include "dfs.h"
#include "settings.h"

typedef struct { DSearchProviders *providers; } ListContext;

typedef struct { const char *source; const char *target; } CopyContext;

static bool copy_default_provider(void *opaque, const char *name, bool directory)
{
    size_t length = strlen(name);
    if (directory || length < 5 || strcmp(name + length - 4, ".ini")) return true;
    CopyContext *context = opaque;
    char *source = d_cat3(context->source, "/", name);
    char *target = d_cat3(context->target, "/", name);
    if (!d_fs_exists(target)) {
        size_t bytes = 0;
        char *data = d_read_file(source, &bytes);
        if (data) {
            d_fs_replace(target, data, bytes);
            memset(data, 0, bytes);
            free(data);
        }
    }
    free(source); free(target);
    return true;
}

static void install_default_configs_once(void)
{
    DSettings *settings = d_settings_load(NULL);
    const char *initialized = d_settings_get(settings, "search", "configs-initialized");
    if (d_eq(initialized, "true")) { d_settings_free(settings); return; }
    char *error = NULL;
    char *source = d_data_path("search-engines", &error);
    char *target = d_search_config_directory();
    if (source && d_fs_make_directories(target)) {
        CopyContext context = {.source = source, .target = target};
        d_fs_list(source, copy_default_provider, &context);
        d_settings_set(settings, "search", "configs-initialized", "true");
        d_settings_save(settings);
    }
    free(source); free(target); free(error);
    d_settings_free(settings);
}

char *d_search_config_directory(void)
{
    char *settings = d_settings_default_path();
    char *slash = strrchr(settings, '/');
    if (slash) *slash = '\0';
    char *directory = d_cat2(settings, "/search-engines");
    free(settings);
    return directory;
}

static char *setting_copy(DSettings *settings, const char *key)
{
    const char *value = d_settings_get(settings, "search", key);
    return value ? d_strdup(value) : NULL;
}

static bool provider_entry(void *opaque, const char *name, bool directory)
{
    size_t name_length = strlen(name);
    if (directory || name_length < 5 || strcmp(name + name_length - 4, ".ini")) return true;
    ListContext *context = opaque;
    char *base = d_search_config_directory();
    char *path = d_cat3(base, "/", name);
    free(base);
    DSettings *settings = d_settings_load(path);
    DSearchProvider provider = {0};
    provider.id = d_strndup(name, strlen(name) - 4);
    provider.name = setting_copy(settings, "name");
    if (!provider.name || !*provider.name) {
        free(provider.name);
        provider.name = d_strdup(provider.id);
    }
    provider.type = setting_copy(settings, "type");
    provider.endpoint = setting_copy(settings, "endpoint");
    provider.query_parameter = setting_copy(settings, "query-parameter");
    provider.auth_header = setting_copy(settings, "auth-header");
    provider.credential = setting_copy(settings, "credential");
    provider.results_path = setting_copy(settings, "results-path");
    provider.title_field = setting_copy(settings, "title-field");
    provider.url_field = setting_copy(settings, "url-field");
    provider.snippet_field = setting_copy(settings, "snippet-field");
    provider.config_path = path;
    if (!provider.query_parameter) provider.query_parameter = d_strdup("q");
    bool secure = true;
    if (provider.auth_header && provider.credential && *provider.credential) {
        unsigned mode = 0;
        DFsPrivate privacy = d_fs_ensure_private(provider.config_path, &mode);
        secure = privacy == D_FS_PRIVATE_OK || privacy == D_FS_PRIVATE_CREATED;
    }
    bool endpoint_safe = provider.endpoint && d_starts(provider.endpoint, "https://");
    bool type_supported = d_eq(provider.type, "json") || d_eq(provider.type, "html");
    bool json_fields = !d_eq(provider.type, "json") ||
                       (provider.results_path && provider.title_field && provider.url_field);
    provider.configured = provider.name && endpoint_safe && type_supported && json_fields &&
                          provider.query_parameter &&
                          (!provider.auth_header || (provider.credential && *provider.credential)) && secure;
    if (!provider.configured) {
        char *label = d_cat2(provider.name, provider.auth_header ? " (API key needed)" : " (setup needed)");
        free(provider.name);
        provider.name = label;
    }
    d_settings_free(settings);
    context->providers->items = d_xrealloc(context->providers->items,
        (context->providers->count + 1) * sizeof(*context->providers->items));
    context->providers->items[context->providers->count++] = provider;
    return true;
}

DSearchProviders d_search_providers_load(void)
{
    install_default_configs_once();
    DSearchProviders providers = {0};
    DSearchProvider wiby = {
        .id = d_strdup("wiby"), .name = d_strdup("Wiby (classic web)"),
        .type = d_strdup("html"), .endpoint = d_strdup("https://wiby.me/"),
        .query_parameter = d_strdup("q"), .builtin = true, .configured = true
    };
    providers.items = d_xmalloc(sizeof(wiby));
    providers.items[providers.count++] = wiby;
    char *directory = d_search_config_directory();
    ListContext context = {.providers = &providers};
    d_fs_list(directory, provider_entry, &context);
    free(directory);
    return providers;
}

void d_search_providers_free(DSearchProviders *providers)
{
    if (!providers) return;
    for (size_t i = 0; i < providers->count; ++i) {
        DSearchProvider *p = &providers->items[i];
        free(p->id); free(p->name); free(p->type); free(p->endpoint);
        free(p->query_parameter); free(p->auth_header);
        if (p->credential) memset(p->credential, 0, strlen(p->credential));
        free(p->credential);
        free(p->results_path); free(p->title_field); free(p->url_field);
        free(p->snippet_field); free(p->config_path);
    }
    free(providers->items);
    *providers = (DSearchProviders){0};
}

const DSearchProvider *d_search_provider_find(const DSearchProviders *providers,
                                              const char *id)
{
    if (!providers || !id) return NULL;
    for (size_t i = 0; i < providers->count; ++i)
        if (d_eq(providers->items[i].id, id)) return &providers->items[i];
    return NULL;
}

const DSearchProvider *d_search_selected(const DSearchProviders *providers)
{
    DSettings *settings = d_settings_load(NULL);
    const char *id = d_settings_get(settings, "search", "engine");
    const DSearchProvider *provider = d_search_provider_find(providers, id);
    if (!provider || !provider->configured) provider = d_search_provider_find(providers, "wiby");
    d_settings_free(settings);
    return provider;
}

bool d_search_select(const char *id)
{
    DSearchProviders providers = d_search_providers_load();
    const DSearchProvider *provider = d_search_provider_find(&providers, id);
    if (!provider || !provider->configured) { d_search_providers_free(&providers); return false; }
    DSettings *settings = d_settings_load(NULL);
    d_settings_set(settings, "search", "engine", id);
    bool saved = d_settings_save(settings);
    d_settings_free(settings);
    d_search_providers_free(&providers);
    return saved;
}
