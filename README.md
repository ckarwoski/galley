# Galley

A fast text editor for Omarchy that never loses unsaved work, inspired by TextMate.

![Galley](docs/screenshot.png)

- **Columns.** Alt+drag selects a rectangle; typing, deleting, copying, pasting and filtering all work on it, also past the end of short lines. Alt+C turns an ordinary selection into a column and back.
- **Many carets.** As in TextMate: ← or → turns a column into a caret on every row, Ctrl+click adds one anywhere, Ctrl+D selects the next place with the same text, and everything found can be selected at once. Typing, pasting, commenting and filtering happen at all of them.
- **Unix commands.** Ctrl+| runs the selection, or the whole text, through any shell command and puts the output in its place as one undo step. A command that fails changes nothing. Commands get TextMate's `TM_FILEPATH`, `TM_FILENAME`, `TM_DIRECTORY`, `TM_LINE_NUMBER`, `TM_TAB_SIZE` and `TM_SOFT_TABS`.
- **Colors.** Ansible (with Jinja), CSS, diffs, git commit messages, INI, JSON, Lua, Markdown (with code in it), Python, shell, TOML and YAML, in the theme's colors. Galley goes by the file; the status bar shows the language and the indentation, and a click on either chooses another.
- **Type.** Glyphs drawn for the exact pixels of the screen, on an exact grid, with ligatures and font fallback.
- **Speed.** Only what is on screen is laid out. A 1 GB log shows at once and is ready in under half a second on a copy-on-write filesystem.
- **Recovery.** Every edit goes to a journal as it is made. Quit, crash or lose power: tabs, unsaved text and undo come back. Quitting never asks; closing a tab does. A closed file still has its undo history when it is opened again.

## The command

```bash
galley notes.txt          # open a file, starting Galley if needed
galley main.c:120         # at a line; also +120 or --line 120
git diff | galley -       # standard input in a new tab
galley <(git diff)        # so is a pipe
export EDITOR="galley --wait"
```

## Shortcuts

| Keys | Action |
| --- | --- |
| Alt+drag, Alt+Shift+arrows | Select a column |
| Alt+C | Turn a selection into a column and back |
| Ctrl+click, Ctrl+drag | Add a caret or a selection; on one that is there, take it away |
| ←, → on a column | Turn it into carets, or a selection for each row |
| Ctrl+D | Select the word, then add the next one like it |
| Ctrl+Alt+F, or Alt+Enter while finding | Select everything found |
| Shift, Shift | Drop the last selection, or all carets but the first |
| Ctrl+\| | Filter through a command, also on the right-click menu (Enter replaces, Ctrl+Enter opens a new tab, ↑ ↓ history) |
| Ctrl+F, Ctrl+H | Find, find and replace; Selection keeps it to what is selected |
| F3, Shift+F3, or Ctrl+G, Ctrl+Shift+G | Next, previous |
| Ctrl+Z, Ctrl+Shift+Z or Ctrl+Y | Undo, redo |
| Ctrl+L | Go to line |
| Alt+↑, Alt+↓ | Move lines |
| Ctrl+Shift+D | Duplicate the line or selection |
| Ctrl+/ | Comment or uncomment lines |
| Alt+Z | Wrap long lines |
| Ctrl+Shift+I | Show invisible characters: spaces, tabs, line endings, and those without width |
| Tab, Shift+Tab | Indent, outdent |
| Ctrl+N, Ctrl+O, Ctrl+S, Ctrl+Shift+S | New, open, save, save as |
| Ctrl+W, Ctrl+Q | Close the tab, quit |
| Ctrl+Shift+T | Open the last closed tab again, also one closed without saving |
| Ctrl+PgUp, Ctrl+PgDn, Ctrl+1 to 9 | Switch tabs; with Shift, PgUp and PgDn move the tab |
| Ctrl+, | Font, text size and more, as the Aa in the status bar |
| Ctrl+=, Ctrl+-, Ctrl+0 | Text size |
| F1 | Show the shortcuts |

## Settings

`~/.config/galley/galley.conf`, read when Galley starts:

```ini
[font]
family=JetBrainsMono Nerd Font
size=14
lineHeight=1.35
ligatures=true

[view]
invisibles=false
wrap=false
zoom=0

[history]
days=30
```

Without a family it uses the desktop's monospace font; Font, under Aa in the status bar, lists the others and shows the text in each. Without a size it follows the desktop's text size, as the rest of the window does. `zoom` is what Ctrl+= and Ctrl+- add to the size, and Ctrl+0 sets it back to 0. `days` is how long the undo history of closed files, and the text of tabs closed without saving, is kept; 0 keeps none.

## More languages

Galley colors with TextMate grammars. Put one, as JSON, in `~/.config/galley/grammars/` and restart: it shows up in the language menu, and its `fileTypes`, extensions or whole names like `Dockerfile`, say which files it is for, before Galley's own choice. A grammar for a language Galley has replaces its own. The ones it comes with are listed, with their licenses, in [src/grammars](src/grammars/README.md).

## Limits

- UTF-8 only. Bytes that aren't UTF-8 are shown as � and saved untouched; UTF-16 files are refused.
- Texts over 32 MB or two million lines are not wrapped.
- At most 10,000 matches are selected at once.
- Texts over 32 MB and lines over 4 KB are not colored.
- A saved file whose recorded edits come to more than 32 MB starts without its undo history on the next launch.
- Lines over 8 KB are drawn on a plain grid, without ligatures.
- In files over 64 MB, a search works in pieces of 16 MB, and a match can't go on for more than a few KB past the piece it starts in.
- A selection across text that runs right to left and text that doesn't is drawn as one block, which may not be over the characters it has.
- Recovery files in `~/.local/state/galley` hold the text of open documents, readable only by you, until the tab is closed. The undo history of a closed file, with the text it had and what was deleted from it, stays there for 30 days, up to 256 MB in all; it is dropped when the file has changed since, and for files in `/tmp`. The text of a tab closed without saving stays as long, for Ctrl+Shift+T to bring back, with the same limits. For files in `/dev/shm`, or elsewhere in memory under `$XDG_RUNTIME_DIR`, they stay in memory too, and last until you log out.
- After a crash the text is as it was, but the caret may be where it was at the last edit or tab switch: moving it is not recorded by itself.
- A save replaces the file in one step. Files with hard links, extended attributes or another owner, and those in folders you can't write to, are written in place instead, to stay the same file.
- Files whose names aren't UTF-8 can't be opened.

## Building

```bash
bin/build && bin/test
cmake --install build --prefix ~/.local
```

Needs Qt 6 (base, declarative, svg, wayland), PCRE2, Oniguruma and CMake.

## Releasing

A version is the day of the release in UTC, `YYYYMMDD`, as [Date-Ver](https://date-ver.com/) has it. Set it in `CMakeLists.txt`, `CHANGELOG.md` and `pkgbuild/PKGBUILD`, which a test compares, and tag the commit `v` and the version. The package's checksum can only be filled in after that, with `updpkgsums`.
