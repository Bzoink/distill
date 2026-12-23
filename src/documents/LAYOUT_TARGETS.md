# Layout targets and regression fixtures

Status: Phase 6 implemented 2026-12-22.

This document defines the measurable layout targets for `reader_layout`. The
layout engine lays out Distill's own reader template and viewer pages; these
targets are deliberately scoped to that bounded page vocabulary rather than to
arbitrary site CSS.

## Measurable targets

1. **Deterministic geometry**: at scale 1, every regression fixture must place
   its measured boxes at the exact CSS pixel coordinates asserted by
   `tests/layout_phase6_test.c`. No fixture may depend on font fallback
   differences beyond the bundled fonts.
2. **No overflow**: flex and grid children must stay within their container
   width; a child that cannot fit is shrunk proportionally rather than painted
   outside the container.
3. **Bounded recursion**: all new layout paths obey `LAYOUT_DEPTH_MAX` and the
   existing 64 KiB stack guarantee for shells.
4. **No paint regression**: the existing `--paint` comparison against Cairo must
   stay within the established limits (mean channel difference 0.5, largest
   differing region 16 pixels), and the existing layout geometry test must pass.
5. **Extraction stability**: layout changes must not change extraction output
   or hidden-content behavior; the full local corpus gates and `--extract`
   gates remain green.

## Supported in Phase 6

- **Flex**: `display:flex` / `inline-flex`, row/column and reverse directions,
  `flex-wrap` (`wrap`, `wrap-reverse`), `gap` / `row-gap` / `column-gap`
  including percentages, `flex-grow`, `flex-shrink`, `flex-basis`, the `flex`
  shorthand, intrinsic min/max sizing, `justify-content` (start, center, end,
  space-between, space-around), and `align-items` (start, center, end,
  stretch).
- **Grid**: `display:grid` / `inline-grid`, `grid-template-columns` and
  `grid-template-rows` with px, em, %, auto, `fr`, and `repeat(n, track)`,
  intrinsic `auto` track sizing, row-major auto-placement, `grid-column` /
  `grid-row` spans and line numbers, `grid-template-areas` / `grid-area`,
  and percentage gaps.
- **Positioning**: `position: static | relative | absolute | fixed | sticky`,
  with `top`, `right`, `bottom`, and `left`; relative offsets do not change
  flow, absolute/fixed children are taken out of normal flow, and sticky boxes
  pin vertically within their containing block while scrolling. Positioned
  boxes and flex/grid items with `z-index` form stacking contexts collected by
  their nearest ancestor context, with negative, in-flow, zero/auto and
  positive paint layers.
- **Tables**: automatic columns, collapsed borders, `colspan`, and `rowspan`.
- **Existing box model**: margins, padding, borders, `box-sizing`,
  font-size/line-height metrics, and letter/word spacing remain covered and
  pinned by regression assertions.
- **Font features**: `font-kerning`, `font-variant-ligatures`,
  `font-variant-numeric`, the `font-variant` shorthand and
  `font-feature-settings` drive HarfBuzz feature selection and font caching.

## Fixtures and targets

| Fixture | Target | Assertion |
|---|---|---|
| Flex row | `gap`, fixed item width, `align-items:center` | item x deltas are 90 px; y is centered within 60 px |
| Flex grow and column | `flex-grow` distribution, `flex-direction:column` | 1:2 grow produces x delta 107 px; column gap produces y delta 25 px |
| Grid | `grid-template-columns:100px 1fr 50px`, `gap`, auto rows | columns land at x 0, 110, 350; second row is 30 px below |
| Positioning | relative and absolute offsets | relative box at (20,10), absolute at (30,40) |
| Box model and table | border-box, margins, padding, table cells | content starts at (29,17); second cell is to the right on the same row |
| Font metrics | `line-height:30px` | consecutive paragraph runs differ by 30 px vertically |
| Flex wrap | `flex-wrap:wrap`, row and column gaps | wrapped line starts at x 0 and y 35; next item is 90 px right |
| Flex gap and shrink | percentage column gap, `flex-shrink` weighting | gap produces 70 px delta; 2:1 shrink produces 40 px delta |
| Grid areas and spans | `grid-template-areas`, `grid-column: span`, `grid-row: span`, intrinsic auto column | named boxes land in their areas; spanning cells use the spanned tracks; `auto` column is 80 px |
| Table spans | `colspan` and `rowspan` | cells after spans land in the next free column; rowspan keeps following row aligned |
| Sticky static offset | `position:sticky` with `top`/`left` | static offset is 7 px right and 5 px down |
| Sticky scroll pinning | `position:sticky;top:0` in a 300 px container | after scrolling 50 px the sticky background still covers viewport y 10; body is visible below it |
| Font spacing | `letter-spacing:10px;word-spacing:20px` | next word is 40 px farther right than in the plain paragraph |
| Font features | `font-variant-ligatures:none`, `diagonal-fractions`, `smcp` | ligatures and fractions change measured width; small caps widen `Hello` |
| Stacking order | overlapping `z-index` boxes | higher `z-index` paints above later document-order boxes |
| Stacking context tree | `z-index` descendant under a static holder, and nested context isolation | the higher descendant bubbles to its ancestor context; a child cannot escape a lower-z parent context |

Regression suite: `tests/layout_phase6_test.c`, registered as
`distill-layout-phase6` in CTest.

## Deliberately out of scope

Stacking-context features beyond positioned/flex/grid items (such as
opacity/filter/mask contexts), variable-font axes and stretch (`font-stretch`,
`font-variation-settings`), and pixel-identical layout for arbitrary
third-party CSS.
