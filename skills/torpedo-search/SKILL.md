---
name: torpedo-search
description: Search macOS files, run saved templates and Finder tag classes, and extract document text and metadata through the Torpedo Search CLI. Use when finding files by Spotlight metadata, content kind, dates, tags, scopes or exclusions, or reading PDFs and Office documents on this Mac.
argument-hint: "[search query, template name, or file path]"
---

# Torpedo Search

Use the native Torpedo Search CLI to search macOS Spotlight with scopes, exclusions, post-query filters, saved templates, Finder tag classes and document text extraction.

## Find the CLI

Run `command -v torpedo-search`. If the command is missing from PATH, try:

```bash
"/Applications/Torpedo Search.app/Contents/MacOS/Torpedo Search" --help --json
```

If neither exists, report that Torpedo Search must be built and installed from the repository. Requirements are an Apple Silicon Mac, macOS 14 or later and macOS Spotlight indexing enabled.

Run `torpedo-search --help --json` to inspect the live command schema if the installed version differs from these instructions.

## Run a search

Pass a query string with optional scopes, exclusions, Finder tags, post-query filters, sorting and limits. Always pass `--json` for structured output:

```bash
torpedo-search search "kind:pdf modified:30d" --scope ~/Documents --exclude ~/Library --sort modified --desc --limit 25 --json
```

Supported shorthand tokens inside the query string:

- `kind:pdf`, `kind:image`, `kind:video`, `kind:audio`, `kind:document`, `kind:spreadsheet`, `kind:presentation`, `kind:archive`, `kind:code`, `kind:folder`
- `ext:md`, `ext:blood`, `ext:mp4`
- `name:invoice`, `content:quarterly`, `tag:Work`
- `modified:7d`, `modified:today`, `modified:thisweek`, `modified:lastweek`, `modified:lastmonth`
- quoted phrases, `-negation` and `OR`

Search options:

- `--scope PATH`: folder to search (repeatable; defaults to `~`)
- `--exclude PATH`: folder to exclude (repeatable; defaults to `~/Library`; explicit inner `--scope` paths override outer exclusions)
- `--tag TAG`: Finder tag filter (repeatable)
- `--filter TEXT`: post-query case-insensitive substring filter on path and name
- `--regex PAT`: post-query regular expression filter on path and name
- `--sort COL`: `name`, `kind`, `modified`, `created`, `used` or `size`
- `--desc`: sort descending
- `--limit N`: maximum results (default 100)
- `--json`: emit structured JSON

## Reuse saved templates and tag classes

Inspect and run the user's saved templates and tag classes from `~/.config/torpedo-search/store.json`:

```bash
torpedo-search template list --json
torpedo-search template run "PDF Documents" --limit 20 --json
torpedo-search tags list --json
torpedo-search tags run Work --json
torpedo-search default show --json
torpedo-search default set "Recent Files"
```

## Inspect and read matched files

Use `preview` for Spotlight metadata and matched text snippets, or `read` for full document text from PDFs, Office files, Markdown and plain text without opening desktop apps:

```bash
torpedo-search preview "/path/to/report.pdf" --terms "budget,forecast" --json
torpedo-search read "/path/to/report.pdf" --json
```

## Build a search from plain English

When OpenCode is installed, translate a natural-language request into a structured query and optionally execute it:

```bash
torpedo-search ai "PDFs about invoices modified in the last 30 days" --run --json
```

## Interpret results

`search`, `template run` and `tags run` with `--json` return:

| Field | Meaning |
| --- | --- |
| `query` | compiled Spotlight `MDQuery` expression |
| `count` | number of returned files |
| `elapsed_ms` | query duration in milliseconds |
| `results` | array of matched file objects (`path`, `name`, `kind`, `size_bytes`, timestamps, tags) |

If a broad query returns 0 results across `~`, check Spotlight index status with `mdutil -s /` before assuming no files exist.
