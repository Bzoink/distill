# Distill 1.3

## New

- Seven reader themes, adding Graphite, Ember, Mist, and Blossom to Warm,
  Night, and Paper.
- Reading width choices from Standard to Wider and Widest, so longer lines
  can use more of a wide window.
- Browse mode with page thumbnails and a saved view-mode setting.
- First-frame GIF decoding in the GTK, Windows, framebuffer, and terminal
  readers.
- Private session controls and cookie clearing.
- Linux release archives bundle their runtime libraries, including libjpeg,
  so the package needs fewer distribution packages.
- A user-local Linux installer script, `Distill/install.sh`, installs the
  commands, desktop entry, and icons under `~/.local`.

## Improved

- Reader extraction preserves document order, form controls, and generic text,
  prefers link-rich blocks on front pages, and recovers structured content
  from JSON responses and Prismic or Storyblok embedded data.
- Expanded web compatibility for cookies, HTTP authentication, CSS imports and
  cascade layers, flex and grid layout, sticky positioning, OpenType features,
  iframes, `window.open`, forms, and WebCrypto, fetch, and XMLHttpRequest.
- Persistent engine sessions and shell actions keep page state across
  interactions.
- The GTK find bar starts closed, and Browse thumbnails show the alt marker
  below the image.
