# Torpedo Search

Finding a specific file on a Mac often means wrestling with Spotlight syntax or clicking through nested Finder windows. Torpedo Search gives you a fast visual criteria builder, live inline previews and a matching command-line tool built on the same macOS Spotlight engine.

Torpedo Search is a free native macOS app and CLI written in Blood and released under the MIT license. You can use the desktop window yourself or let your AI agent run the same searches, templates, tag classes and document reads from the terminal.

Start with [installation](#install-and-build-from-source), then give your agent the [copyable AI prompt](#use-with-your-ai).

## How it works

Torpedo Search queries macOS Spotlight directly through CoreServices `MDQuery`, prefetching core file attributes in bulk so searches return in tens of milliseconds.

The workflow is:

1. Type shorthand in the search bar or build rules with All (AND), Any (OR) and None (NOT) groups.
2. Narrow results with included folders, excluded folders, Finder tags and post-query text or regex filters.
3. Preview matched files inline on the right, including PDF pages, native video and audio playback, images, Markdown, code and extracted document text.
4. Save recurring searches as templates or reusable tag classes, and run them from the app or the terminal.

A CLI search looks like this:

```bash
torpedo-search search "kind:pdf modified:30d" --exclude ~/Library --limit 20 --json
```

The command returns one JSON object with the compiled Spotlight query, elapsed time and matched files:

```json
{"query":"((kMDItemContentTypeTree == \"com.adobe.pdf\" || kMDItemFSName == \"*.pdf\"cdw) && kMDItemContentModificationDate >= $time.today(-30))","count":12,"elapsed_ms":34,"results":[{"path":"/Users/alex/Documents/proposal.pdf","name":"proposal.pdf","kind":"PDF","size_bytes":482190}]}
```

## What you need

Torpedo Search runs on Apple Silicon and Intel Macs (Universal Binary) with macOS 14 or later and macOS Spotlight indexing enabled. End users running the prebuilt `.dmg` do not need Blood installed. Building from source requires the Blood 0.0.25 toolchain and Xcode command-line tools. The optional natural-language AI search command requires the OpenCode CLI.

## Install from the DMG

1. Download `Torpedo-Search-0.1.0-universal.dmg` from [GitHub Releases](https://github.com/chucktrukk/torpedo-search/releases/latest).
2. Open the disk image and drag **Torpedo Search** onto **Applications**.
3. Open **Torpedo Search** from Applications.

The app uses a local ad hoc signature without an Apple Developer ID signature or notarization. macOS may block the first launch. If you trust the build, follow [Apple's instructions for opening an app from an unidentified developer](https://support.apple.com/102445).

## Build from source

To build the app and Universal Binary `.dmg` yourself:

1. Install the Xcode command-line tools if you do not have them:

   ```bash
   xcode-select --install
   ```

2. Install the Blood 0.0.25 toolchain and add it to your PATH:

   ```bash
   export PATH="$HOME/.blood/bin:$PATH"
   ```

3. Clone the repository, verify the build and bundle the macOS app:

   ```bash
   git clone https://github.com/chucktrukk/torpedo-search.git
   cd torpedo-search
   blood test
   blood check
   ./scripts/bundle-app.sh
   ```

4. Open **Torpedo Search** from `/Applications/Torpedo Search.app`.

The bundle script builds the native binary, packages `dist/Torpedo Search.app`, installs it into `/Applications/Torpedo Search.app` and links the command-line tool. If `torpedo-search` is not on your PATH, link the compiled binary directly:

```bash
ln -sf "/Applications/Torpedo Search.app/Contents/MacOS/Torpedo Search" ~/.local/bin/torpedo-search
```

The app uses a local ad hoc signature without an Apple Developer ID signature or notarization. macOS may block the first launch. If you trust your build, follow [Apple's instructions for opening an app from an unidentified developer](https://support.apple.com/102445).

## Use the desktop app

Launch **Torpedo Search** from Applications or run `torpedo-search` with no arguments.

### Quick search bar and criteria builder

Type plain words or shorthand tokens in the search bar and press Return:

- `kind:pdf`, `kind:image`, `kind:video`, `kind:audio`, `kind:document`, `kind:spreadsheet`, `kind:presentation`, `kind:archive`, `kind:code`, `kind:folder`
- `ext:md`, `ext:blood`, `ext:mp4`
- `name:invoice`, `content:quarterly`, `tag:Work`
- `modified:7d`, `modified:today`, `modified:thisweek`, `modified:lastweek`, `modified:lastmonth`
- quoted phrases, `-negation` and `OR`

Below the search bar, build structured criteria with All (AND), Any (OR) and None (NOT) groups. Each rule adapts its operators and units to the chosen field, including date units from minutes to years, file size units from KB to GB and 18 content kinds.

### Locations, exclusions and post-query filters

Add search folders or excluded folders with the Finder picker or by dragging folders onto the bar. An explicit included folder inside an excluded folder overrides the outer exclusion. For example, excluding `~/Library` while including `~/Library/Application Support/Keep` still searches `Keep`.

Use the post-query filter to narrow results by substring or regular expression without re-running Spotlight.

### Tabs, windows and columns

Open multiple searches in top tabs or separate windows. Drag tabs to reorder them, middle-click to close and right-click to duplicate.

Switch between list and grid views. In list view, drag column headers to reorder them, drag dividers to resize them and open the column picker to choose from 24 Spotlight metadata attributes.

### Inline previews

Select any file to preview it live in the right pane without opening another app:

- PDF documents with page navigation
- video and audio files with native playback controls
- images with dimensions and metadata
- Markdown, plain text, code and Office documents with matched search terms highlighted

### Templates and tag classes

Save any search setup as a template in the left sidebar, set a startup default template or organize Finder tags into reusable tag classes. Saved templates and tag classes live in `~/.config/torpedo-search/store.json` and work in both the desktop app and the CLI.

### Keyboard shortcuts

| Shortcut | Action |
| --- | --- |
| Cmd+T | open a new tab |
| Cmd+W | close the current tab |
| Cmd+N | open a new window |
| Cmd+F | focus the search bar |
| Cmd+K | open the command palette |
| Cmd+Return | run the current search |
| Cmd+Shift+L | toggle criteria between top and left layout |
| Cmd+Shift+P | show or hide the preview pane |
| Cmd+Shift+A | toggle the AI search bar |
| Cmd+R | reveal the selected file in Finder |
| Up, Down, Return | move through results and open the selected file |

## Use the terminal

The CLI uses the same Spotlight query compiler, exclusion engine, templates, tag classes and document extractors as the desktop app. Add `--json` to any command for structured output.

```bash
torpedo-search --help
torpedo-search --help --json
```

### Run a search

```bash
torpedo-search search "kind:pdf modified:14d" --scope ~/Documents --exclude ~/Library --sort modified --desc --limit 25 --json
```

Search options:

| Option | Meaning |
| --- | --- |
| `--scope PATH` | folder to search, repeatable, defaults to `~` |
| `--exclude PATH` | folder to exclude, repeatable, defaults to `~/Library` |
| `--tag TAG` | Finder tag filter, repeatable |
| `--filter TEXT` | post-query case-insensitive substring filter on path and name |
| `--regex PAT` | post-query regular expression filter on path and name |
| `--sort COL` | `name`, `kind`, `modified`, `created`, `used` or `size` |
| `--desc` | sort descending |
| `--limit N` | maximum results to return, default 100 |
| `--json` | emit structured JSON for agents and scripts |

### Run saved templates, tags and defaults

```bash
torpedo-search template list --json
torpedo-search template run "PDF Documents" --limit 20 --json
torpedo-search tags list --json
torpedo-search tags run Work --json
torpedo-search default show --json
torpedo-search default set "Recent Files"
```

### Preview and read documents

Extract Spotlight metadata and matched text snippets:

```bash
torpedo-search preview "/path/to/report.pdf" --terms "budget,forecast" --json
```

Extract full document text and metadata from PDFs, Office files, Markdown and plain text:

```bash
torpedo-search read "/path/to/report.pdf" --json
```

### Build a search with AI

Translate a plain-English request into a Torpedo Search query using OpenCode, and optionally run it right away:

```bash
torpedo-search ai "PDFs about invoices modified in the last 30 days" --run --json
```

### Benchmark Spotlight templates

```bash
torpedo-search --bench
```

## Use with your AI

Your AI agent needs terminal access on the same Mac where Torpedo Search is installed.

Copy this prompt into your agent and replace the last line with what you want to find:

```text
Use Torpedo Search to find and inspect files on this Mac.

Check `torpedo-search --help --json`. If `torpedo-search` is missing from PATH,
try "/Applications/Torpedo Search.app/Contents/MacOS/Torpedo Search".
Run `torpedo-search search "<QUERY>" --json` with `--scope`, `--exclude`,
`--sort` and `--limit` as needed. Use `torpedo-search template list --json`
and `torpedo-search tags list --json` to reuse saved searches.
Use `torpedo-search preview "<PATH>" --terms "..." --json` or
`torpedo-search read "<PATH>" --json` to inspect matched documents without
opening desktop apps.

Find: [describe the files you want]
```

### Install the reusable skill

The [Torpedo Search skill](skills/torpedo-search/SKILL.md) gives your agent the full CLI workflow, query syntax, JSON schema and document reading commands. Install it once, then ask your agent to search or read local files.

Give your agent this setup prompt:

```text
Install the Torpedo Search agent skill in your personal skills directory.
Read skills/torpedo-search/SKILL.md from this repository first.
Copy the whole skills/torpedo-search folder using your agent's skill
installation conventions. Check any existing installation and preserve
local customizations. Tell me where it is installed and how to invoke it.
```

## Troubleshooting and current limits

| Situation | What to do |
| --- | --- |
| macOS blocks the first launch | follow Apple's instructions for opening an unsigned local build linked above |
| searches return 0 files across your home folder | check that Spotlight indexing is enabled for that volume with `mdutil -s /` |
| `torpedo-search` is not found in the terminal | symlink `/Applications/Torpedo Search.app/Contents/MacOS/Torpedo Search` into `~/.local/bin/torpedo-search` or `/usr/local/bin/torpedo-search` |
| `torpedo-search ai` fails to start | install the OpenCode CLI and verify `/opt/homebrew/bin/opencode` is available |
| Intel Macs | supported via the Universal Binary `.dmg` (`arm64` + `x86_64`) on macOS 14 or later |
| Linux or Windows | outside the current scope; Torpedo Search uses macOS CoreServices Spotlight APIs |

## License

MIT. See [LICENSE](LICENSE).
