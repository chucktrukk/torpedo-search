# Torpedo Search Design System

Grounded in Charlie's Neutral Design (`charlie-neutral-design`: Attio layout, Uber contrast, shadcn neutral tokens), `product-ui-craft`, `impeccable` (Operate mode), and `zero-narrative-ui`.

## Layout & Spacing Grid (4pt base)

- Top titlebar tab strip: `38pt` height, `80pt` left clearance for macOS traffic lights, vertically centered (`align: .Center`), `4pt` gap between tabs.
- Unified 3-column header bar: `44pt` height across Sidebar (`228pt` default), Center Workspace (`Fill`), and Preview Pane (`380pt` default), separated by `1pt` hairlines.
- Unified bottom utility bar: `36pt` height aligning the sidebar footer and the results path breadcrumb bar.
- Padding scale: `4pt` (tight), `6pt` (control gaps), `8pt` (card insets), `12pt` (panel padding), `16pt`–`20pt` (workspace horizontal gutters).

## Color & Contrast Tokens

- Surface hierarchy:
  - Recessed chrome track (`p.muted`): titlebar tab strip, segmented control tracks.
  - Secondary rail (`p.sidebar`): left navigation sidebar, preview pane, table header.
  - Primary canvas (`p.bg`): workspace, active tab, inputs, floating popovers.
  - Zebra alternation (`p.row_alt`): subtle alternating rows in results and attribute tables.
- Ink hierarchy: high-contrast primary (`p.fg`), secondary (`p.muted_fg`), structural `1pt` hairlines (`p.border`).
- Semantic accents (used sparingly for state and recognition):
  - Include / active selection: cobalt (`p.tint_blue`, `p.highlight_bg` / `p.highlight_fg`).
  - Exclude / destructive: crimson (`p.tint_red`, `p.badge_excl_bg` / `p.badge_excl_fg`).
  - Category cues: purple (notes), amber (tags/default star), teal (media), green (copied/confirmed).

## Radii & Elevation

- Controls, tabs, buttons, inputs: `6pt`–`8pt`.
- Floating popovers and modals: `10pt`–`12pt` with `frost` blur (`0.78`–`0.86`) and soft ambient shadow.
- Pills and circular icon buttons (`+`, close `×`): `999pt`.

## Component Rules

- **Tabs**: hug content (`min_w: 84pt`, `max_w: 168pt`) so short titles never leave dead whitespace; active tab rises in `p.bg` with `1pt` border; inactive tabs hide `×` until hover; middle-click closes, right-click clones, drag reorders.
- **Overlays & Popovers**: always mounted on `app-stack` with click-outside dismissal on both backdrop and wrapper, `Esc` to close, and `InputKind.Wheel` scrolling for lists.
- **Zero Narrative UI**: icon-only toolbar actions with hover tooltips including shortcuts; no redundant action words, no filler descriptions under self-evident labels, no unrequested status chrome.
