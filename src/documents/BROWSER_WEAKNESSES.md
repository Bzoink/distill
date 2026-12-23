# Browser weaknesses within reach

Assessment, 2026-12-22. Repository revision inspected: `9754010`.
This document records compatibility weaknesses that are bounded enough to be
considered part of a browser's normal behaviour. Phases 0 through 6 of the
implementation plan are implemented.

Distill already handles ordinary reading pages well, including classic
server-rendered login forms, URL-encoded POST submissions, hidden CSRF fields,
cookies across navigations, redirects, and multi-step form flows. The gaps below
are the next obvious places where its browser model is weaker than the job it is
trying to do.

## High priority

### `document.cookie` exposes `HttpOnly` cookies

In [engine.c](../engine.c), `cookie_string_from_list()` strips the
`#HttpOnly_` prefix from a cookie jar entry and then includes the cookie in the
string returned to page JavaScript. A browser must send `HttpOnly` cookies in
HTTP requests but hide them from `document.cookie`.

This is a small, clear security correction: keep the cookie in the libcurl
share used for requests, but exclude entries marked `#HttpOnly_` when producing
the value visible to scripts.

### JavaScript-set cookies ignore attributes

`import_script_cookie()` currently builds every script-created cookie with
`Domain=<page host>; Path=/` and ignores `Path`, `Max-Age`, `Expires`, and
`SameSite`. It also cannot distinguish attributes that JavaScript is not
allowed to set, such as `HttpOnly`.

A browser should parse the full `Set-Cookie` syntax, import the allowed
attributes into the cookie jar, and filter `document.cookie` by domain, path
and secure context. Without this, JavaScript-created authentication or
preference cookies can persist too long or apply to the wrong routes.

### Shell cookies disappear on restart

Framebuffer, TUI and GTK create a temporary cookie file and delete it on exit.
A login therefore survives within one running shell session, but not across
restarts. The CLI can use an explicit `--session-file`, but the interactive
shells do not expose a persistent profile cookie jar.

Persisting cookies in the profile, with private permissions and an explicit
clear-on-exit option if desired, would make the shells consistent with the
already-persistent per-origin `localStorage` file.

## Forms and networking

### `FormData`, file uploads and multipart forms

`d_form_build()` in [form_submit.c](../form_submit.c) accepts only
`application/x-www-form-urlencoded` submissions and explicitly refuses
`multipart/form-data`, `text/plain`, and file inputs.

Text-only `multipart/form-data` and `text/plain` submissions are bounded
improvements. File uploads need a shell file picker, but are still normal
browser behaviour rather than an out-of-scope feature.

### Fetch and XHR compatibility gaps

The JavaScript host lacks `FormData`, `Blob`, `File`, `TextEncoder`,
`TextDecoder`, and `crypto.subtle`. `fetch` reads only `method`, `body` and
`headers`; options such as `credentials`, `redirect` and `signal` are ignored,
and object bodies are not encoded with the normal browser content types.

`URLSearchParams` works through its string conversion, but a form body does not
automatically receive `application/x-www-form-urlencoded`. These APIs matter for
modern login and single-page-application flows.

### HTTP authentication

HTTP Basic/Digest authentication, client certificates, and credential prompts
are not supported. libcurl can perform Basic and Digest authentication; the
missing piece is a shell-facing credential flow that does not leak secrets into
diagnostics or argument lists.

## Navigation and documents

### `location.assign`, `replace` and `reload`

`location.assign` and `location.replace` currently update the in-page location
object only, and `location.reload` is a no-op. They do not ask the shell to
perform a real navigation. Client-side `history.pushState` routing works, but a
script-triggered page navigation does not reach the shell.

A small engine-to-shell navigation request protocol would close this gap.

### `window.open` and popup flows

`window.open` and popup windows are not implemented. OAuth/SSO providers and
some login widgets depend on them. At minimum, the engine could report the
requested URL so the shell can open it in the same window or hand it to the
system browser.

### Iframes

Iframe elements are recognised for shape and media purposes, but their
documents are not fetched or merged into extraction. Same-origin iframes are a
reasonable bounded improvement; cross-origin iframe loading raises separate
security and policy questions.

## CSS and extraction fidelity

### CSS `@import`

External linked stylesheets are fetched, but `@import` rules inside them are not
resolved. Sites commonly use `@import` for themes and responsive rules. A
recursive fetch with depth and size limits would fit the existing stylesheet
path.

### Layout remains approximate

Specificity, inheritance and `!important` precedence have improved, but the
layout model still approximates flex, grid, tables, positioning, margins,
padding and font metrics. This is a larger project rather than a quick fix.

## Shell polish

### Snapshot controls are not visually unavailable

When a live page session ends, standalone action controls remain drawn as
active and only report an error when activated. Muting or disabling them would
make the snapshot state clearer.

### Persistent-action resource reporting

The shell now has a wall-clock action timeout, but peak resident memory across
repeated persistent actions is not yet measured or gated.

## Suggested order

1. Hide `HttpOnly` cookies from `document.cookie`.
2. Parse and preserve JavaScript-set cookie attributes.
3. Persist the shell cookie jar in the private profile.
4. Add `FormData`, `Blob` and proper fetch body handling.
5. Support text-only multipart and `text/plain` forms.
6. Add real `location.assign`/`replace`/`reload` navigation.
7. Handle `window.open` targets and same-origin iframes.
8. Resolve CSS `@import` with bounded recursion.

The first three are cookie-correctness work and give the largest improvement to
login reliability for the smallest change. The form and fetch work then covers
the common modern login and SPA submission paths.

## Implementation plan

The work is divided into phases so each change is testable before the next
browser surface is widened. Each phase should add focused unit tests and, where
relevant, a shell-level smoke test.

Status (2026-12-22): Phases 0 through 6 are implemented. The cookie parser
lives in `src/cookie.c` with unit tests in `tests/cookie_test.c`; the corpus has
`18b-cookie-contract`, `18c-fetch-contract`, `70-iframe-merge`, `72-css-import`
and `73-css-import-limits` gates; and the framebuffer, TUI and GTK shells share
a private `cookies.txt` in the profile, flushed by a graceful engine close.
`SameSite` is parsed and accepted, though libcurl's jar has no field to store
it. Phase 2 adds `FormData`, `Blob`, `File`, `TextEncoder`, `TextDecoder`,
`crypto.subtle.digest` (SHA-256), fetch body types and
`credentials`/`redirect`/`signal` options, plus `text/plain` and text-only
`multipart/form-data` form submission; file inputs remain explicitly refused.
Phase 3 adds engine-to-shell navigation requests for
`location.assign`/`replace`/`reload` and `window.open` (opened in the same
window), and merges same-origin iframe documents into extraction with depth,
count and size limits while skipping cross-origin frames. Phase 4 adds HTTP
Basic and Digest authentication through libcurl, interactive shell prompts with
masked passwords and cancellation, and a non-interactive CLI path using
`--auth-user` with a private `--auth-password-file` (shell request files carry
the credentials privately and are removed after use). Phase 5 adds bounded
recursive CSS `@import` resolution (depth 4, 512 KiB per import, 1 MiB total,
cycle detection, relative URLs and media conditions), mutes standalone action
controls in ended snapshots, and reports/gates persistent-action peak RSS
(default 256 MiB, overridable with `DISTILL_ACTION_RSS_LIMIT_KIB` for tests).
Phase 6 defines measurable layout targets and regression fixtures in
[LAYOUT_TARGETS.md](LAYOUT_TARGETS.md), and implements bounded flex, grid and
positioning support in `reader_layout` while pinning margins, padding, tables
and font metrics with the new `distill-layout-phase6` CTest.

### Phase 0: Baseline and test scaffolding

- Add tests around `cookie_string_from_list()` and `import_script_cookie()` in
  `engine.c`, `d_form_build()` in `form_submit.c`, and shell session persistence
  in `tests/shell_session_test.c`.
- Confirm how framebuffer, TUI and GTK create and remove their temporary cookie
  files, and compare that with the CLI's explicit `--session-file` path.
- Add local HTTP fixtures or scripted test pages for cookie, form, redirect and
  stylesheet cases if they are not already present.

Exit criterion: the existing suite passes and pending tests express the Phase 1
cookie rules.

### Phase 1: Cookie correctness

1. Hide `HttpOnly` cookies from `document.cookie`. Detect the `#HttpOnly_`
   prefix before stripping it in `cookie_string_from_list()`, keep the cookie in
   the libcurl jar for requests, and exclude it from the script-visible string.
2. Parse full `Set-Cookie` syntax in the JavaScript cookie path. Support
   `Path`, `Domain`, `Max-Age`, `Expires`, `Secure` and `SameSite`, ignore
   attributes scripts may not set such as `HttpOnly`, import allowed attributes
   into the jar, and filter `document.cookie` by domain, path, expiry and secure
   context. Remove or constrain the separate `script_cookies` fallback so it
   cannot bypass those checks.
3. Persist the shell cookie jar in the private profile for framebuffer, TUI and
   GTK, with private permissions and an explicit clear-on-exit or reset option
   if desired. Flush cookies on shutdown and keep error paths from exposing the
   file.

Exit criterion: cookie tests pass, `HttpOnly` cookies are sent on requests but
invisible to scripts, and a scripted login survives a shell restart.

### Phase 2: Forms and fetch compatibility

1. Add `FormData`, `Blob`, `File`, `TextEncoder`, `TextDecoder` and the needed
   `crypto.subtle` surface to the JavaScript host. Extend `fetch` to honor
   `credentials`, `redirect` and `signal`, and encode object bodies with the
   normal browser content types. Make `URLSearchParams` bodies receive
   `application/x-www-form-urlencoded`.
2. Extend `d_form_build()` to produce `text/plain` and text-only
   `multipart/form-data` bodies with generated boundaries, and propagate the
   selected content type through the framebuffer, TUI and GTK submit paths. Keep
   file inputs explicitly unsupported until a shell file picker is designed.

Exit criterion: tests cover each encoding and header, and an SPA-style login
using `FormData` or `URLSearchParams` submits correctly.

### Phase 3: Navigation and documents

1. Add an engine-to-shell navigation request protocol and make
   `location.assign`, `location.replace` and `location.reload` perform real
   navigations. Preserve the history distinction between assign and replace.
2. Record `window.open` requests and report them to the shell so it can open the
   target in the same window, hand it to the system browser, or block it with a
   clear message.
3. Fetch and merge same-origin iframe documents into extraction with depth and
   size limits. Keep cross-origin iframe loading out of scope with a documented
   policy.

Exit criterion: script-triggered navigation reaches the shell and reloads the
page, `window.open` has a deterministic shell outcome, and same-origin iframe
content appears in extraction.

### Phase 4: HTTP authentication

Add a shell-facing Basic and Digest credential flow using libcurl. Credentials
must not appear in URLs, diagnostics, logs or process argument lists. Provide a
secure interactive prompt where available and a non-interactive mechanism for
the CLI and tests. Test successful access, retry after failure and cancellation.

Exit criterion: Basic and Digest protected pages are reachable without secret
leakage in logs or argv.

### Phase 5: CSS `@import` and shell polish

1. Resolve `@import` rules through the existing stylesheet path with relative
   URL resolution, cycle detection, and depth and size limits. Test nested
   imports, cycles and limit enforcement.
2. Mute or disable standalone snapshot action controls when the live page
   session ends. Add peak resident-memory reporting and gating for repeated
   persistent actions alongside the existing wall-clock timeout.

Exit criterion: bounded `@import` tests pass, ended snapshots cannot look
actionable, and persistent-action memory is measured and capped.

### Phase 6: Deferred layout work

Treat the approximate layout model as a separate larger project. Define
measurable layout targets and regression fixtures before changing flex, grid,
tables, positioning, margins, padding or font metrics.

## Follow-up suggestions

These are not required to close the original plan, but are useful next steps.

### High value

1. **Implemented: Real `location.href` and cross-document history navigation**
   - Direct `location.href = ...` now requests real shell navigation.
   - `history.back`/`forward`/`go` past the current document's in-page entries
     now requests cross-document movement through the shell history protocol.

2. **Implemented: `SameSite` cookie metadata and enforcement**
   - `SameSite` is stored beside libcurl jar entries (including session-file
     persistence) for server-set and script-set cookies.
   - Cross-site fetch/XHR/subresource requests with credentials include only
     `SameSite=None` cookies carrying `Secure`; same-site requests still send
     Lax/Strict cookies.

3. **Implemented: Real file uploads**
   - TUI, framebuffer and GTK shells provide a file picker for `<input
     type="file">`.
   - Multipart form bodies carry selected files as binary parts with
     filename and Content-Type, preserving NUL bytes through the shell
     request protocol and engine.
   - Text-only multipart and `text/plain` submissions remain supported.

4. **Implemented: Broader WebCrypto, fetch and Response support**
   - `crypto.subtle` provides SHA-1/SHA-256/SHA-384/SHA-512 digests, HMAC
     signing and verification, PBKDF2 key derivation and authenticated
     AES-GCM encryption/decryption with import/export/generateKey.
   - Fetch supports `Response` and `Request` constructors, response clones,
     arrayBuffer/blob/bytes/text/json/body streams, `ReadableStream`,
     `AbortSignal.timeout`/`abort`, and cache/mode/referrerPolicy handling.
   - XHR supports `arraybuffer`, `blob` and `json` response types, lifecycle
     and progress events, `abort()` and `timeout`.

### Layout and extraction

5. **Partially implemented: Extend Phase 6 layout coverage**
   - Flex supports `flex-wrap`/`wrap-reverse`, `flex-shrink`, intrinsic
     min/max sizing and percentage gaps.
   - Grid supports intrinsic `auto` tracks, column/row spans and
     `grid-template-areas`/`grid-area`.
   - Tables support `colspan` and `rowspan`; `position:sticky` pins vertically
     while scrolling.
   - Stacking contexts are collected by their nearest ancestor context with
     negative, in-flow, zero/auto and positive paint layers.
   - Letter-spacing and word-spacing affect measured and painted text;
     `font-kerning`, `font-variant-ligatures`, `font-variant-numeric`,
     `font-variant` and `font-feature-settings` select HarfBuzz features.
   - Remaining: opacity/filter stacking contexts and variable-font/stretch
     controls. Geometry and paint assertions were added to
     `distill-layout-phase6`.

6. **Implemented: CSS fidelity**
   - `@import` is resolved recursively with depth, size, cycle and media
     limits inside inline `<style>` blocks as well as linked stylesheets.
   - Conditional `@supports` blocks and named cascade `@layer` ordering are
     handled by both the DOM computed-style parser and `reader_layout`.
   - `:is()`, `:where()` and `:not()` specificity is accounted for in the DOM
     style parser; broader selector syntax and full layer `!important`
     semantics remain bounded edge cases.

### Navigation and documents

7. **Implemented: Cross-origin iframe policy**
   - Same-origin frames are merged into extraction with depth, count and size
     limits. Sandboxed and cross-origin frames are never fetched or merged;
     HTTP(S) frame URLs are surfaced as external-reference links with their
     title and URL.

8. **Implemented: `window.open` policy**
   - `--window-open-policy` (or `DISTILL_WINDOW_OPEN_POLICY`) selects
     `same-window` (default), `external` (system handler), or `block`.
   - Blocked popups and external hand-offs keep the current page; TUI,
     framebuffer and GTK shells report the outcome or open the external URL.

### Robustness and shell polish

9. **Implemented: HTTP authentication beyond main documents**
   - Per-origin Basic/Digest credentials are cached for the run and applied to
     same-origin fetch/XHR requests and subresources (stylesheets, scripts,
     frames); `credentials: 'omit'` and cross-origin requests do not receive
     them.
   - A same-origin fetch/XHR/subresource 401 challenge without cached
     credentials is reported to the shell so it can prompt and retry the page;
     credentials are never logged or placed in argv.

10. **Implemented: Cookie/profile UX**
    - Added explicit clear-cookies and private-session controls in the TUI
      (`p` / `C`), framebuffer menu and GTK menu.
    - Private sessions keep cookies and localStorage in per-run temporary files
      removed on exit and are saved as `[browser] private-session`.
    - Clearing cookies cancels the live session first so the old engine cannot
      recreate the jar.
    - Saved HTTP auth credentials still use the per-run credential cache;
      a keyring or persistent credential store remains a future option.

11. **Implemented: Additional automated coverage**
    - Added a Linux GitHub Actions workflow that builds the vendored
      dependencies and runs CTest plus the engine, extraction, TUI, framebuffer,
      paint and desktop-shell gates.
    - Added deterministic smoke fuzzing for cookie parsing, CSS/HTML layout and
      form builders (`distill-fuzz-smoke` and `distill-cookie`).
    - Added limit fixtures for inline CSS `@import` depth/size and iframe
      depth/size, plus bounded/sanitized long and tabbed authentication
      challenges.

### Recommended next order

1. Variable-font axes, stretch and remaining stacking-context features.
2. Keyring or persistent HTTP-auth credential store.
3. Continue extending fuzz coverage as new browser APIs land.
