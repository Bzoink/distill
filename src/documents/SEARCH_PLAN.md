# Search providers

**Status:** Initial provider system implemented; API keys and live provider responses still need user verification.

## Purpose

Address-bar searches should work without setup, and users should be able to
choose search providers that return reliable results to Distill. Search
providers can require credentials, so their connection details belong in local
configuration files rather than in the source tree or a compiled default.

## User experience

- Wiby is the built-in default. It works without an API key and has a useful
  index for classic and lightweight websites.
- A search-engine menu in the top-right menu area lists the configured
  providers. The selected provider is marked and remembered across launches.
- The selected provider receives queries typed in the address bar. Explicit
  URLs continue to navigate directly.
- Providers that need credentials appear in the menu even when their
  credentials are missing. Selecting one explains which configuration file
  needs credentials, then continues with Wiby until the configuration is
  complete.
- If a saved provider is removed, invalid, or no longer has required
  credentials, Distill selects Wiby and reports why.
- A provider response that is blocked, rate-limited, or unavailable is shown as
  a provider error with an option to open that query in the system browser.
  Distill does not silently send the query to a different provider.

## Provider configuration

Store one file per provider in the user's configuration directory. On first
launch, Distill copies its Brave and Marginalia starter files there with private
permissions; users edit those files to add keys. Removing the files leaves
Wiby as the only provider.

```text
~/.config/distill/search-engines/
  brave.ini
  marginalia.ini
```

The provider directory is beside Distill's `settings.ini` file on each
platform. Wiby remains available even when provider files exist and is used
when no usable provider selection is saved.

Each file describes the menu name, provider type, request endpoint, query
parameter, response format, result field mapping, authentication method, and
credential value. API providers can map their JSON response fields to the
common result fields `title`, `url`, and `snippet`. A provider may also define
the HTTP status codes or response fields that indicate a challenge or quota
error. The configuration format should use the existing INI-style settings
reader where its syntax fits, with a small validated schema for provider
fields.

Example shape, subject to the format chosen during implementation:

```ini
[search]
name=Brave Search
type=json
endpoint=https://api.search.brave.com/res/v1/web/search
query-parameter=q
auth-header=X-Subscription-Token
credential=
results-path=web.results
title-field=title
url-field=url
snippet-field=description
```

The provider configuration file is local user data. Create the directory with
private permissions and restrict credential-bearing files to the current user
where the platform supports it. Never write credentials to logs, process
arguments, generated reader pages, or the repository. Treat missing or
malformed required values as an unconfigured provider, not as a fatal startup
error.

## Selection and persistence

Store the selected provider identifier in `settings.ini`, for example under
`[search] engine=wiby`. Keep provider identity separate from its display name
so that renaming a menu item does not lose the saved choice.

At startup, read the provider files, validate them, add the built-in Wiby
provider, then resolve the remembered selection. If no usable saved selection
exists, select Wiby. Selecting an unconfigured provider shows its setup
message and leaves Wiby active. Save another selection only after its
configuration is usable.

## Request and result handling

Introduce a search-provider boundary between address resolution and page
navigation. It accepts a query and provider definition, performs the
provider-specific request, and returns a common result list. HTML providers
can initially reuse the current extraction path. JSON providers use the
configured endpoint and authentication header, validate each result URL as
HTTP or HTTPS, and normalize titles and snippets before rendering them through
Distill's existing result-card template.

Keep the provider request in the engine's network layer so shell front ends
continue to share one implementation. Do not send API requests from the GTK,
framebuffer, or terminal UI code. Reuse address-bar URL-versus-query
resolution and existing search-result rendering where possible.

Provider errors should distinguish missing credentials, invalid credentials,
rate limits, provider outages, malformed responses, and human-verification
pages. Show a short actionable message in the reader or shell status area.
Offer a browser handoff for a query when that is meaningful. Do not treat an
error document as search results.

## Initial providers

- **Wiby** is the no-key built-in fallback. Its index is intentionally
  specialized, so the menu should describe it as classic-web search.
- **Brave Search API** is included as the first general-web JSON provider. It
  requires a user-provided API key.
- **Marginalia Search API** is included as an optional independent index. Its
  public test key is rate-limited; key terms depend on the user's account.
- **Mojeek Search API** remains a candidate. Its API key is passed as a query
  parameter, so it needs a credential-safe request path before it can be
  offered by a starter file.

HTML search pages remain supported on a best-effort basis, but they are not the
reliability contract for API-backed providers. Do not work around provider
CAPTCHAs or verification challenges. Report them and offer a browser handoff.

## Delivery stages

1. Define and validate a provider configuration schema. Add the built-in Wiby
   provider and search-engine menu, saved selection, missing-credential
   message, and fallback behavior.
2. Add the common search-result model and JSON response adapter.
3. Integrate Brave Search API and verify the actual results, credential
   handling, and provider error cases.
4. Add Mojeek and other providers one at a time after checking their current
   API contracts and terms.
5. Make the provider list and credential setup easy to discover in the
   documentation and, if appropriate, the settings UI.

## Acceptance criteria

- A clean install can search with Wiby without a key or configuration file.
- The last usable provider selection survives restart.
- Provider files populate the menu, including providers missing credentials.
- Selecting a provider without credentials gives a clear setup instruction
  and keeps Wiby active.
- A configured JSON provider returns validated, clickable result cards in
  Distill.
- Missing credentials, bad keys, quota errors, network errors, challenges, and
  invalid JSON have distinct, readable feedback.
- Credentials stay out of logs, command arguments, output pages, and source
  control.
- Provider selection and query submission work through the desktop,
  framebuffer, and TUI front ends.
