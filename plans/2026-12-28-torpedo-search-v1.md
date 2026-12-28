# Torpedo Search v1 build plan

Date: 28 December 2026
Target: `/Users/charliemadison/Sites/torpedo-search` (Blood 0.0.25, native macOS arm64 Metal GUI via `pkg/ui` + `pkg/ui/app`)
Design system: `charlie-neutral-design` (shadcn neutral light and dark tokens, Attio layout, Uber contrast), `product-ui-craft`, and `zero-narrative-ui`

## Architecture overview

Torpedo Search is a native macOS file search app written in Blood. It implements HoudahSpot's proven Spotlight query architecture with a friendlier Attio-style filter bar and criteria builder:

- `model.blood`: data structures for criteria groups (`All`, `Any`, `None`), leaf criteria (`field`, `op`, `value`), search locations, path exclusions, post-query regex/string filters, saved templates, saved tag sets, and search results. `@derive(std.Json)` for clean JSON persistence.
- `parser.blood`: quick search bar parser supporting shorthand tokens (`kind:pdf`, `ext:md`, `name:invoice`, `tag:tax`, `modified:7d`, `in:today`, quoted phrases, `-negation`, and `OR`), outputting both a Spotlight `MDQuery` string and highlighted search terms.
- `query.blood`: criteria tree compiler (`All`/`Any`/`None` groups, De Morgan negation for multi-attribute fields, Spotlight relational operators) + path exclusion matcher where explicit inner search scopes override outer exclusions + post-query `regex` / string filter engine.
- `spotlight.blood`: macOS Spotlight execution (`mdfind -0` with scopes and combined query string), file metadata lookup (`mdls` / `stat`), and text preview extraction (`mdimport -t -d3` with plain-text fast path and match range finder).
- `storage.blood`: JSON persistence for saved templates, saved searches, and saved tag sets under `~/.config/torpedo-search/` (with built-in starter templates such as Recent Files, PDFs, Markdown Notes, Tagged Files, Large Videos).
- `theme.blood`: Attio / `charlie-neutral-design` light and dark palette tokens (`oklch` converted to linear sRGB for `ui.Color`), typography sizes, spacing, border hairlines, and reusable styles.
- `ui_app.blood` + `main.blood`: native Metal GPU desktop window (`ui.app.run`) featuring:
  - collapsible Attio left rail: workspace header (`Torpedo Search`), quick saved templates, and saved tag sets + tag cloud filter
  - top header and quick search bar with live parsed token preview, theme toggle (Light / Dark), and `Search` primary button
  - friendlier AND / OR criteria builder: flat Attio rule rows with inline `All` / `Any` / `None` group toggle, one-click `+ Rule` and `+ OR Group`, field/operator/value pickers, and zero nested-card clutter
  - compact location scope and exclusion bar (`In` and `Exclude` path chips) + post-query regex/text filter input
  - dense Attio results table with keyboard navigation (`Up` / `Down` / `Enter` to open / `Space` to preview) and explicit loading, empty, error, and populated states
  - collapsible right preview pane showing file info, Finder tags, and extracted text preview with highlighted match context

## Phases and tasks

### Phase 1: package setup and data model
- Owner: `package.blood`, `model.blood`, `storage.blood`
- Tasks: configure `regex`, `ui`, `ui.app` dependencies; define JSON-serializable search model, starter templates, and saved tag sets.
- Acceptance criteria: `blood check` passes with zero errors; JSON round-trip tests pass for templates and tag sets.
- Verification: `blood test model_tests`

### Phase 2: query parser, criteria compiler, and filter engine
- Owner: `parser.blood`, `query.blood`, `query_tests.blood`
- Tasks: implement quick search bar parser, nested `All`/`Any`/`None` Spotlight query compiler, path exclusion engine with inner-scope overrides, and post-query regex/string filters.
- Acceptance criteria: unit tests verify nested `AND`/`OR`/`NOT` Spotlight syntax, shorthand expansion (`kind:`, `modified:`, `tag:`, quotes, negation), inner-scope exclusion overrides, and regex include/exclude filters.
- Verification: `blood test query_tests`

### Phase 3: Spotlight runner and text preview extractor
- Owner: `spotlight.blood`, `spotlight_tests.blood`
- Tasks: run live `mdfind -0` queries against macOS Spotlight, apply path exclusions and post-query filters, extract file metadata and Finder tags, and extract text previews with match snippets.
- Acceptance criteria: live test finds real files in a controlled directory, excludes a subpath, and extracts text preview with match ranges.
- Verification: `blood test spotlight_tests`

### Phase 4: Attio-style native Metal UI
- Owner: `theme.blood`, `ui_app.blood`, `main.blood`, `ui_tests.blood`
- Tasks: implement light/dark neutral tokens, left sidebar (templates + tag cloud), top quick search bar, friendly AND/OR criteria builder, location/exclusion chips, dense results table, and highlighted text preview pane.
- Acceptance criteria: headless UI tests render light and dark states, exercise adding/toggling `All`/`Any` groups, applying templates, toggling tags, and selecting results with zero layout or state errors; native binary compiles cleanly.
- Verification: `blood test && blood check && blood lint && blood build torpedo_search.main -o ./torpedo-search`
