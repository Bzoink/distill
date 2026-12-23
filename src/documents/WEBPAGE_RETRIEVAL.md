# Webpage retrieval and interaction in the framebuffer and TUI

Engineering analysis and proposal, 2026-12-22. Source revision `7bcb9f6`.

**Start with an optional Browse mode that preserves content and controls in
document order.** The framebuffer and TUI shells already display the same
reader page. In local tests, Distill downloaded a catalogue, built its DOM and
extracted its next-page URL, yet the reader showed only the heading and an
incomplete-content warning. Fixing that loss in the shared engine benefits
both shells.

Two further changes address different problems. A structured-data extractor
could recover content that a script downloads but never puts in the DOM.
A persistent JavaScript environment could let users operate controls whose
behaviour exists only in the running page. These are proposals. The current
engine produces a snapshot per navigation.

Throughout this document, *frontend* means the framebuffer or TUI shell. The
GTK desktop shell uses the same reader template and engine output, so
shared-engine changes apply there too; the shell-specific interaction details
in §3 are described for the framebuffer and TUI.

## How a page reaches the screen today

```text
                  URL or form submission
                            |
                       libcurl
                            |
                     Original HTML ----------------------+
                            |                            |
                    QuickJS + LinkeDOM                   |
                            |                            |
               Scripts, fetch, XHR, timers               |
                            |                            |
                       Settled DOM                Fallback HTML
                            |                            |
                            +-------------+--------------+
                                          |
                             Extraction and selection
                                          |
                                  Extraction JSON
                                          |
                                Reader HTML template
                                  /               \
                         Pixel layout           Cell layout
                              |                      |
                          Framebuffer               TUI
```

| Stage | What happens | Code |
| --- | --- | --- |
| Navigation | The shell starts an engine run and requests a private reader template. | [shell_nav.c](../shell_nav.c#L21), [engine.h](../engine.h) |
| Retrieval | The engine handles HTTP redirects, cookies, GET and POST, records the final URL and retains the original response. | [fetch_sync_request](../engine.c#L921), [session handling](../engine.c#L4217) |
| Script execution | QuickJS runs page scripts against LinkeDOM. The host supplies browser APIs, including fetch, XHR and timers. | [host APIs](../engine.c#L1943), [discover_scripts](../engine.c#L2199) |
| Settling | The engine processes network completions, pending JavaScript jobs, timers and load events until it considers the page ready or reaches its limit. | [settle](../engine.c#L2466) |
| Extraction | Lexbor parses a serialized snapshot. The engine estimates visibility, classifies the page, finds main content and collects text, links, forms, tables, media and structured data. Readability supplies an article candidate. | [run_extraction](../extraction.inc#L2822) |
| Selection | The engine normally uses the settled DOM. It can recover original HTML after script failure, timeout, an empty result or an error page. | [candidate generation](../engine.c#L4769), [select_extraction](../engine.c#L2703) |
| Presentation | The selected page type and main-content decision determine which parts of the extraction JSON reach the reader HTML. | [reader_template](../engine.c#L3651) |
| Display | The framebuffer lays out the reader page in pixels. The TUI walks it and lays out character cells. | [fb.c](../fb.c#L565), [reader_layout.c](../reader_layout.c), [tui.c](../tui.c#L467), [reader_cells.c](../reader_cells.c) |

The [default limits](../engine.c#L4982) are a five-second budget measured from
navigation start, a 128 MiB JavaScript heap, 1,000 scripts and eight concurrent
transfers. The heap limit covers JavaScript allocations only. The settling
budget is a ceiling. The engine can finish well before it expires.

The framebuffer and TUI shells already follow links and
[build URL-encoded form requests](../form_submit.c#L113).
A shared cookie file can keep a login alive across navigations. History can
redisplay saved reader templates. The engine [releases the original DOM and
JavaScript runtime](../engine.c#L4917) after producing its output. The saved
template cannot call a listener that belonged to that runtime.

## Evidence from local tests

The checks used the existing Linux executable, a temporary loopback HTTP
server, repository fixtures and small synthetic pages. They covered extraction
JSON, generated reader HTML, PNG generation and cell output. They did not
exercise a physical framebuffer or measure compatibility on live websites.

| Test | Observed result |
| --- | --- |
| [Fetch and render](../../corpus/local/04-fetch-render.html) | The script downloaded JSON and created paragraphs. The article reached the template and cells. |
| [Hydration failure](../../corpus/local/34-initial-fallback.html) | A script replaced useful content with an error. Distill selected the original HTML. |
| [Embedded page data](../../corpus/local/35-folksam-embedded.html) | The Folksam adapter matched the embedded structure and recovered content. |
| [Challenge shell](../../corpus/local/21-challenge-shell.html) | The engine identified the challenge and returned status 4. |
| [Unfinished catalogue](../../corpus/local/47-incomplete-content.html) | The engine returned status 0 and marked the extraction incomplete. |
| Synthetic catalogue | The settled DOM contained a product, price, button and link. The extraction had one link. The template and cells omitted all four items. |
| Synthetic manual | The extraction contained a search form. The documentation template omitted it and grouped headings ahead of their instructions. |
| Synthetic JSON-only page | The script received two paragraphs and stored them in memory. Only the count reached the reader. |
| Synthetic delayed update | A 50 ms update appeared. An otherwise identical 900 ms update with no loading indicator was missed. |
| Synthetic purchase form | Extraction omitted an external field associated by `form="f"`, reordered the controls and lost the submit button's `formaction` override. |

Separate from those tests, code inspection shows that the request path ignores
declared form encoding: extraction records `enctype`, but
[`d_form_build`](../form_submit.c#L113) has no encoding parameter and always
builds URL-encoded GET or POST data. A form declaring `multipart/form-data` or
`text/plain` would therefore be sent as a different request today. That is
within the v1 scope cut recorded in [PLAN.md](PLAN.md), but the reader should
report the unsupported submission rather than silently send it.

Minimal reproductions of the synthetic cases appear under
[Synthetic fixture sketches](#synthetic-fixture-sketches); check them into the
corpus with assertions before implementing phases 1–4.

### A catalogue that loses content at two stages

A minimal version of the catalogue page is shown below.

```html
<main>
  <h1>Catalogue</h1>
  <div><span>Product A</span> <span>99 SEK</span></div>
  <button id="load">More items</button>
  <a href="/next">Next page</a>
</main>
<script>
  document.getElementById("load").onclick = () =>
    document.querySelector("main").insertAdjacentHTML("beforeend", "<p>Product B</p>")
</script>
```

The terminal output contained only these lines.

```text
Catalogue
Main content may be incomplete.
```

The [block tag list](../extraction.inc#L1251) recognises headings, paragraphs,
preformatted text, quotations, list items and definition lists. The product
and price live in generic containers. The standalone button also falls outside
the [form extractor](../extraction.inc#L2078). The next-page URL survived in
the links array, but the [selected template branch](../engine.c#L3909) did
not present it. The omission is broader than that branch: the main-content,
article and documentation branches never call `append_json_links`, and the
documentation branch also drops tables, forms, videos and media. Phase 3 should
audit every shape branch rather than patch only the catalogue case. A better
text walk, a navigation fallback and a way to invoke the button each solve a
different part of this example.

### A manual that loses its reading order

| Source order | Observed cell order |
| --- | --- |
| Step 1 | Step 1 |
| Do this first | Step 2 |
| `one()` | Do this first |
| Step 2 | Do this next |
| Do this next | `one()` |
| `two()` | `two()` |

[append_blocks](../extraction.inc#L1889) searches the whole page once per tag.
[append_main_blocks](../extraction.inc#L1816) already walks a selected subtree
in document order and avoids repeating nested text. Reuse that traversal
strategy for the whole page. The [documentation branch](../engine.c#L3938)
also needs a way to expose the search form and other structured content it
currently leaves behind.

### Downloaded data that never reaches the DOM

The synthetic page fetched the same [article JSON](../../corpus/local/04-article.json)
as the successful corpus example. It stored the result in `window.data` and
wrote only “Received 2 paragraphs” into the document. The server recorded a
successful request. Neither paragraph appeared in the extraction JSON.

This isolates the limitation of DOM-only extraction. Waiting longer cannot
recover paragraphs that the application never intends to display on that view.
A response adapter needs evidence that the data belongs to the current page
before presenting it.

### Why a 900 ms timer can be missed

When requests and jobs have drained, [settle](../engine.c#L2466) looks for
timers due within 500 ms. A page that still reports loading can receive a
bounded grace period for a one-shot timer due within 1,500 ms. The synthetic
page initially said “Offers” and gave no loading signal. The engine finished
before the timer fired. Raising the overall cap alone would leave this case
unchanged.

## Proposed changes

### 1. Preserve an ordered view of the page

Keep Reader mode for focused reading. Add Browse mode for users who need to
find and operate everything relevant on the page.

| Behaviour | Reader mode | Proposed Browse mode |
| --- | --- | --- |
| Main content | Promote the selected article or item | Preserve document order and offer a jump to main content |
| Navigation | De-emphasise secondary links | Keep menus, pagination and standalone links reachable |
| Mixed content | Choose presentation by page type | Keep text, tables, forms and media together in context |
| Controls | Present supported forms | Include labelled controls, state and available actions |

Walk visible nodes once in document order. Emit text runs from generic
containers, preserve inline links and group related items. Avoid flattening a
parent into text and then emitting its children again. Treat a table, form or
figure as a structured unit at its original position. Use accessible names,
roles, labels and expanded or disabled state where available. A role alone
does not establish that an action will work.

Keep the existing JSON fields for compatibility. Add an ordered sequence
that can reference the existing links, forms, tables and media, and treat that
sequence as the source of truth for reader presentation; validate the
compatibility arrays against it in extraction tests so the two cannot drift.
Generate the shared reader HTML from that sequence. Use page classification to
guide emphasis, while keeping useful controls available across classifications.

Default to Reader mode. A shell should be able to switch the current page
between Reader and Browse without a fresh navigation, either by retaining the
extraction JSON and ordered sequence or by generating both templates when the
page loads. History entries record the selected mode. Markdown export uses
Reader mode unless Browse is explicitly requested. A mode switch should preserve
scroll and focus where the target exists, or return predictably to the top or
the main-content marker.

The shared setting is **View mode** with **Reader**, **Browse** and **Browse
with thumbnail**, plus **Thumbnail size** with **Small**, **Medium** and
**Large**. Browse labels image entries as `Image | alt text`; Browse with
thumbnail also embeds a fetched, downscaled preview in the template where the
front end can paint images. The terminal cell layout has no inline images, so
it keeps Reader and Browse and treats a saved thumbnail mode as Browse.

For forms, preserve owner and document order, honour submitter-specific action
and method, and carry the encoding through submission. Report unsupported
encodings and uploads explicitly. The current [form builder](../form_submit.c#L113)
handles URL-encoded GET and POST; extraction already records `enctype`, but the
shell request path ignores it, so declared `multipart/form-data` or
`text/plain` submissions are currently sent URL-encoded. An unsupported
submission should never silently send a different request.

### 2. Recover structured content from known sources

| Source | Current capability | Proposed improvement |
| --- | --- | --- |
| Original HTML | Retained for fallback | Compare useful sections when scripts leave a partial page. |
| JavaScript-generated DOM | Captured after settling | Record why settling ended and which regions remain incomplete. |
| JSON-LD | Parsed for metadata and selected features | Map relevant articles, products, prices and breadcrumbs to ordered content. |
| Embedded application data | Several formats detected, with a specific Folksam mapper | Add schema-specific adapters with route checks and fixtures. |
| Fetch, XHR and GraphQL responses | Available to scripts | Inspect bounded responses for recognised page content before discarding them. |
| JavaScript-only state | Generally absent from serialized HTML | Prefer documented state containers with known schemas. |
| WebSockets and streaming updates | Outside the current snapshot model | Treat live updates as a separate capability with explicit resource limits. |

Start at [finish_request](../engine.c#L1774), where the response is available
before the fetch promise resolves. Inspect a bounded copy of eligible JSON
without consuming or altering the response that the script receives. Check
the final URL, origin, status, content type, size, schema and relationship to
the active page. Map recognised records to content candidates. Keep the
source of each candidate visible in diagnostics and deduplicate against the
DOM using stable identifiers or canonical URLs.

A response may contain unrelated account information, prefetched pages or
private fields. Extract only fields named by a matching adapter. Exclude raw
bodies, credentials and tokens from logs and exports. When a match is
uncertain, leave the response to the application.

Extend [embedded_candidate](../extraction.inc#L972) and the existing
[embedded-state survey](../extraction.inc#L928) incrementally. Candidate
formats include Next.js page props, Nuxt state, Redux state, Apollo records,
CMS component trees and Next.js server component payloads. Each needs its
own validation. Detecting a framework marker tells us little about the
meaning of its data. See the [CMS survey](HEADLESS_CMS_SURVEY.md) and
[site profiles](../../profiles/README.md) for existing examples and scope.

### 3. Give the framebuffer and TUI the same action model

An illustrative extension to the extraction JSON could look like this.

```json
{
  "generation": 7,
  "nodes": [
    { "role": "heading", "text": "Products" },
    {
      "role": "group",
      "children": [
        { "role": "text", "text": "Product A" },
        { "role": "text", "text": "99 SEK" },
        { "id": 42, "role": "button", "text": "Add to cart", "action": "click" }
      ]
    },
    { "id": 43, "role": "link", "text": "Next page", "href": "https://example.org/next" }
  ]
}
```

The framebuffer can paint a button and hit-test its box. The TUI can expose
the same action through a focusable cell range or a numbered shortcut.

```text
Framebuffer                         TUI
+----------------------------+      Products
| Products                   |      --------------------------
| Product A          99 SEK  |      Product A           99 SEK
| [ Add to cart ]            |      [1] Add to cart
| [ Next page ]              |      [2] Next page
+----------------------------+      Tab moves focus, Enter activates
```

A shell shortcut such as `1` maps to the engine's identifier `42` for this
generation. The identifier must come from the engine's mapping to the live
node. A page-supplied HTML ID or an index in a reparsed document is insufficient.
Use the normal URL path for links and supported native forms. Mark actions
that require a live environment as unavailable when the page is a snapshot.

### 4. Keep a live page for JavaScript interaction

The [original architecture plan](PLAN.md#deferred-fork-live-realm-re-dispatch)
already identifies this option. Keep the one-shot engine for ordinary reading
and exports. For interactive pages, retain one isolated engine for the active
page, including its QuickJS runtime, DOM, listeners and application state.

```text
    User presses Enter or clicks a control
                     |
        Shell sends generation and node ID
                     |
        Engine validates target and action
                     |
          Dispatch event into live DOM
                     |
       Run jobs, requests and bounded timers
                     |
         Extract updated page and actions
                     |
        Restore focus and scroll position
```

Possible operations include `CLICK`, `INPUT`, `CHANGE`, `SUBMIT`, `EXPAND`,
`SCROLL` and `SNAPSHOT`. Begin with a complete refreshed template after each
action. Consider incremental updates once measurements show that a full
refresh costs too much.

**Engine lifetime and shell protocol.** Today [shell_nav.c](../shell_nav.c#L21)
spawns one engine process per navigation and receives a finished template;
[engine.h](../engine.h) describes that one-navigation contract, and history
stores only the rendered template. A live page needs a persistent engine
instance, ideally still in a separate process so a page crash cannot take the
shell down. Define a local request/response protocol for opening a page,
dispatching an action with its generation and node ID, receiving a refreshed
template and action map, and closing the instance. Carry credentials and input
values over private pipes or request files, not process arguments or
diagnostics. The shell owns cancellation, reaping and per-tab ownership; decide
whether each tab gets its own engine instance and how shared cookies and
session files behave across them. If the engine exits or crashes, mark the
page snapshot-only or offer a reload; do not silently recreate it and replay
an action. Keep the one-shot engine path for reading, exports and history
replay.

Reject stale targets after a DOM replacement or navigation. Keep input values
out of diagnostics. Respect disabled controls, event cancellation and default
actions so that a JavaScript handler and the shell cannot submit the same
form twice. Never replay a purchase or other state-changing action
automatically after a timeout.

Give each action a new bounded settling interval. Limit memory and pending
work, allow cancellation, and tear down the runtime on navigation or close.
Track peak resident memory across repeated actions. Saved history entries
can remain snapshots with an explicit reload path.

This design could support tabs, accordions, “Load more”, filtering, dynamic
search, shopping carts and some client-side routing. Its reach depends on
event propagation and the browser APIs each application uses.

### 5. Improve browser compatibility where tests show a need

The [host implementation](../engine.c#L1943) supplies approximations of several
browser APIs. These choices can help article extraction while confusing
interactive applications.

| API or behaviour | Current approximation | Likely failure |
| --- | --- | --- |
| Element geometry | Fixed 800 × 20 rectangles | Virtual lists calculate the wrong visible items. |
| IntersectionObserver | Every observed item intersects | Infinite feeds may load too much or never see a transition. |
| MutationObserver | Immediate synthetic callback | Components miss subsequent changes. |
| matchMedia and viewport | Queries return false, viewport fixed at 1280 × 1024 | Responsive menus or layouts choose the wrong branch. |
| Scrolling | Window scroll methods do nothing | Scroll-triggered fetching never starts. |
| Local and session storage | In-memory objects per runtime | Preferences and application state disappear across runs. |
| History | Limited URL updates | Client-side routes and back navigation diverge. |
| Visibility | Attribute checks, inline styles and selected embedded CSS rules | External styles, cascading rules or responsive variants can hide or duplicate content. |

Prioritise event propagation, mutation delivery, navigation and storage
semantics. Add viewport and scroll behaviour against specific fixtures.
Measure delayed content against startup latency. A manual retry or extended
wait for incomplete pages can help without delaying every static document.

## Where extraction will still fail

These are engineering estimates **after** the proposed changes. They describe
likely capabilities and limitations, with no measured live-site success rates.

| Page type | Expected fit | Remaining obstacles |
| --- | --- | --- |
| News, articles, documentation and encyclopaedias | Very good | Access restrictions, complex navigation and large tables |
| Traditional forums | Very good | Authentication and custom editors |
| Search and news portals | Good to variable | Dynamic results, challenges and framework startup |
| Online shops | Moderate to good for browsing | Stateful carts, checkout, payment and authentication |
| Social feeds | Limited to moderate | Virtual lists, infinite scrolling and live updates |
| Webmail | Limited | Persistent state, complex editors and streaming updates |
| Banking | Poor | Authentication and browser-specific requirements |
| Office applications | Poor | Rich editing, selection and precise layout |
| Maps and browser games | Poor to very poor | Canvas, WebGL, spatial input and real-time graphics |
| Protected streaming | Very poor | Protected playback and media requirements |

The engine cannot recover content that the server never delivers to the
session. A challenge page or sign-in requirement should remain identifiable.
Canvas pixels may have no corresponding text, links or controls. Cross-origin
frames can have independent documents and state. Even a complete extraction
can lose meaning when a page depends on precise spatial relationships.

## Implementation order and verification

| Phase | Change | Estimated effort | Acceptance check |
| --- | --- | --- | --- |
| 1 | Document-order traversal | Low | Each manual step stays with its instructions and code. |
| 2 | Generic container text | Low to medium | Product and price appear once in their original group. |
| 3 | Links, forms and controls across page types | Low to medium | Next page remains reachable and the manual retains its search form. |
| 4 | Optional Browse mode | Medium | Both shells expose the same actions; switching modes does not re-navigate; Reader mode retains its existing corpus results. |
| 5 | Network JSON extraction | Medium | A recognised response supplies missing content. Unrelated JSON, tokens and raw bodies stay out of extraction, logs and diagnostics. |
| 6 | Embedded-data adapters | Medium | Each adapter passes matching, wrong-route, malformed and duplicate-content cases without leaking credentials or raw bodies. |
| 7 | Persistent engine | High | The active page survives repeated interactions, rejects stale targets and releases runtime and memory on navigation or exit; peak RSS stays within budget. |
| 8 | Event dispatch and refresh | High | Load more adds Product B once, preserves focus, rejects stale actions and does not double-submit or replay after a timeout. |
| 9 | Browser API compatibility | Ongoing | Each change fixes a reproducible fixture within time and memory budgets. |

### Diagnosing a missing element

Run the [local corpus server](../../corpus/serve.py) from the repository root
in one terminal.

```sh
python3 corpus/serve.py --port 8731
```

In another terminal, capture the stages for the same deterministic fixture.

```sh
out=$(mktemp -d)
url=http://127.0.0.1:8731/04-fetch-render.html
build/distill --url "$url" --dump-dom > "$out/dom.html"
build/distill --url "$url" --extract > "$out/extraction.json"
build/distill --url "$url" --native-forms --template "$out/reader.html" \
    --render "$out/reader.png" --height 0
build/distill --cells-from "$out/reader.html" --columns 80 \
    --dump-cells "$out/cells.txt"
printf 'Captured files in %s\n' "$out"
```

The DOM and extraction commands each perform a fresh navigation. The
template/render command performs one navigation and writes both the template
and PNG; the cells command reuses the saved template. For changing sites,
record a deterministic fixture before comparing separate runs.

1. Check the served HTML, request outcomes and settled DOM. Missing content
   here points to retrieval, script execution, browser APIs or timing.
2. Check `diagnostics.selected_source`, `content_status`, `script_errors` and
   `cap_hit` in the extraction JSON. An intentional fallback can produce a
   reader page that differs from the settled DOM.
3. Compare text, links and controls in the selected source with the JSON.
   Loss here points to visibility, traversal, classification or an adapter.
4. Compare the JSON with the reader HTML. Loss here points to template
   selection or presentation rules.
5. Compare the HTML with the PNG and cells. Test keyboard and pointer input
   in the actual shells to verify that visible controls are reachable and
   perform the expected action.

Check the [synthetic fixture sketches](#synthetic-fixture-sketches) into the
[corpus](../../corpus/README.md) as regression fixtures when implementing the
changes. Track content coverage, duplicate text, reachable controls,
successful actions, time to first usable page and peak memory. The first
milestone is a catalogue that shows the product and price and lets a user
follow the next-page link in either shell.

## Synthetic fixture sketches

These are minimal reproductions of the synthetic cases in the evidence table.
Check them into `corpus/local/` with assertions for the observed failures
before implementing phases 1–4.

### Catalogue

The catalogue snippet in [A catalogue that loses content at two
stages](#a-catalogue-that-loses-content-at-two-stages) is the first fixture.
It should show the product and price once, keep the button as an action and
make `/next` reachable.

### Manual

```html
<!doctype html>
<meta charset="utf-8">
<title>Manual</title>
<main>
  <h1>Manual</h1>
  <h2>Step 1</h2>
  <p>Do this first</p>
  <pre>one()</pre>
  <h2>Step 2</h2>
  <p>Do this next</p>
  <pre>two()</pre>
  <form action="/search"><input name="q"><button>Search</button></form>
</main>
```

### JSON-only response

Serve alongside the existing `04-article.json` fixture.

```html
<!doctype html>
<meta charset="utf-8">
<title>JSON-only page</title>
<main id="content"><p>Received 0 paragraphs</p></main>
<script>
  fetch("04-article.json").then(response => response.json()).then(data => {
    window.data = data;
    document.querySelector("#content p").textContent =
      "Received " + data.paragraphs.length + " paragraphs";
  });
</script>
```

### Delayed update

Use `900` for the missed case and `50` for the control case.

```html
<!doctype html>
<meta charset="utf-8">
<title>Delayed offers</title>
<main><p id="offers">Offers</p></main>
<script>
  setTimeout(() => {
    document.getElementById("offers").textContent = "Offer A 50 SEK";
  }, 900);
</script>
```

### Purchase form

```html
<!doctype html>
<meta charset="utf-8">
<title>Purchase</title>
<form id="f" action="/buy" method="post">
  <button type="submit" formaction="/confirm">Buy</button>
  <input name="name">
</form>
<input name="coupon" form="f">
```

Extraction should preserve the document order, include the external `coupon`
field in form `f`, and keep the submit button's `/confirm` action.
