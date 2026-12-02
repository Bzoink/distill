# Distill 1.2

## New

- Search the web from the address bar using configurable API-backed providers.
  Wiby works without credentials; providers such as Brave Search can be set up
  with keys in the user's search-engine configuration directory.
- Find text on the current page with Ctrl+F in the GTK and terminal readers.
- See an image's description, taken from its alt text or caption, in the full
  image view.
- Build a macOS Apple Silicon package from GitHub Actions, including the GTK
  reader app, command-line reader, and terminal reader.

## Improved

- Search snippets remove HTML tags instead of showing the markup as text.
- The Windows reader handles display scaling and text interaction more
  consistently.

## macOS package notes

The macOS package is an early build. It requires the Homebrew runtime libraries
listed in its `README.txt` and is not signed or notarized. See
[release instructions](RELEASE.md#macos).
