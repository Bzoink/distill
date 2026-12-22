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
  `gap` / `row-gap` / `column-gap`, `flex-grow`, `flex-basis`, the basic `flex`
  shorthand, `justify-content` (start, center, end, space-between,
  space-around), and `align-items` (start, center, end, stretch).
- **Grid**: `display:grid` / `inline-grid`, `grid-template-columns` and
  `grid-template-rows` with px, em, %, auto, `fr`, and `repeat(n, track)`,
  row-major auto-placement, and `gap` / `row-gap` / `column-gap`.
- **Positioning**: `position: static | relative | absolute | fixed`, with
  `top`, `right`, `bottom`, and `left`; relative offsets do not change flow,
  and absolute/fixed children are taken out of normal flow.
- **Existing box model**: margins, padding, borders, `box-sizing`, tables with
  automatic columns and collapsed borders, and font-size/line-height metrics
  remain covered and pinned by regression assertions.

## Fixtures and targets

| Fixture | Target | Assertion |
|---|---|---|
| Flex row | `gap`, fixed item width, `align-items:center` | item x deltas are 90 px; y is centered within 60 px |
| Flex grow and column | `flex-grow` distribution, `flex-direction:column` | 1:2 grow produces x delta 107 px; column gap produces y delta 25 px |
| Grid | `grid-template-columns:100px 1fr 50px`, `gap`, auto rows | columns land at x 0, 110, 350; second row is 30 px below |
| Positioning | relative and absolute offsets | relative box at (20,10), absolute at (30,40) |
| Box model and table | border-box, margins, padding, table cells | content starts at (29,17); second cell is to the right on the same row |
| Font metrics | `line-height:30px` | consecutive paragraph runs differ by 30 px vertically |

Regression suite: `tests/layout_phase6_test.c`, registered as
`distill-layout-phase6` in CTest.

## Deliberately out of scope

Full browser flexbox/grid line breaking and alignment beyond the subset above,
percentage gaps, grid spans and named areas, sticky positioning, stacking
contexts/z-index, and pixel-identical layout for arbitrary third-party CSS.
