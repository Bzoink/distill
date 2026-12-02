#ifndef DISTILL_SEARCH_H
#define DISTILL_SEARCH_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *id;
    char *name;
    char *type;
    char *endpoint;
    char *query_parameter;
    char *auth_header;
    char *credential;
    char *results_path;
    char *title_field;
    char *url_field;
    char *snippet_field;
    char *config_path;
    bool builtin;
    bool configured;
} DSearchProvider;

typedef struct {
    DSearchProvider *items;
    size_t count;
} DSearchProviders;

DSearchProviders d_search_providers_load(void);
void d_search_providers_free(DSearchProviders *providers);
const DSearchProvider *d_search_provider_find(const DSearchProviders *providers,
                                              const char *id);
const DSearchProvider *d_search_selected(const DSearchProviders *providers);
bool d_search_select(const char *id);
char *d_search_config_directory(void);

#endif
