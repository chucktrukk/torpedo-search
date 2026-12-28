# Torpedo Search

Native macOS Spotlight file search app built in Blood (`pkg/ui` Metal GUI) with Attio neutral design (`charlie-neutral-design`, light and dark mode).

## Features

- Quick search bar: parses `kind:`, `ext:`, `name:`, `content:`, `tag:`, `modified:` (`7d`, `today`, `lastweek`, `thisweek`, `lastmonth`), quoted phrases, `-negation`, and `OR` with live parsed token pills.
- Friendly AND / OR criteria builder: flat rule rows with inline `All` / `Any` / `None` toggles, nested subgroups with hairline connectors (no nested cards), and De Morgan negation for multi-attribute fields.
- Search locations and path exclusions: explicit inner search scopes automatically override outer excluded paths.
- Post-query results filter: case-insensitive text include/exclude and full regex include/exclude (`pkg/regex`).
- Saved templates and saved tag classes: persisted as JSON in `~/.config/torpedo-search/store.json`, preloaded with starter templates and tag classes.
- Text preview with match highlighting: direct plain-text fast path plus macOS `mdimport -t -d3` Spotlight importer fallback, plus `Open` and `Reveal in Finder`.

## Run and build

```sh
export PATH="$HOME/.blood/bin:$PATH"
blood test
blood check
blood build torpedo_search.main -o ./torpedo-search
./torpedo-search
```
