# Changelog

A version is the day it was released, in UTC: see [Date-Ver](https://date-ver.com/).

## 20261228

Fixes only, most of them found by using the app at length. Everyone should update: the first two could lose files or text.

Files and recovery:

- Closing a tab without saving while it was still being saved could empty the folder Galley was started in, usually the home folder.
- Another program's change right after a save was taken for Galley's own, and the next save went over it.
- Ctrl+Shift+T reaches every version of a file that was closed without saving, and they are no longer deleted when 50 more tabs have been closed. A closed file comes back with its caret, language and indentation.
- `days=30d`, or anything else that isn't a number, in the settings deleted all history. It counts as not set now.
- Save As to somewhere that isn't a local file saved over the original.
- Quitting while `galley --wait` was waiting, and a recovery copy that can't be read, crashed Galley.
- A caret restored after a crash could be inside a character, where typing made the file invalid UTF-8.
- Files that are deleted, moved away or only touched and come back the same are no conflict, also after a restart. Those that come back changed are noticed.
- When a file changes on disk, the view stays at what is being read.
- Large files open again where they were, and `galley file:LINE` works while files are loading, for several at once too.
- Saving keeps the setuid, setgid and sticky bits.

Editing:

- Filters over several selections lost, joined or misplaced lines when the selections were whole lines or the output had more or fewer lines than they did.
- Tab on one whole selected line replaced it with spaces. It indents the line.
- Enter in a column took the text between its corners. Every row gets a new line.
- Typing and Backspace in a column stay in order where its edge is in a tab or a wide character. A pasted column leaves a caret, so pasting again doesn't replace it.
- Dragged text that is dropped in another tab, or after its file was read again, is copied there. It took other text away.
- Keys pressed while a dialog or the help was closing were lost, or went into the next file.
- Undo down to one line turned a file with `\r\n` line endings into one with `\n`.
- Ctrl+/ broke lines that start and end with two different comments.
- Lines moved with Alt+↑ or Alt+↓ stay selected with their last line ending.
- Moves by word, and double clicks, stop at punctuation that isn't ASCII.

Finding:

- Some searches in text that isn't UTF-8 never ended.
- Replacing `^`, `$` and others that match nothing much is quick, and Esc cancels replacing all.
- In files over 64 MB, matches at the seams between the pieces that are searched were missed or made up.
- "Too many matches" is only said when there are.

The window:

- Ctrl+| opens the filter on layouts, such as the US one, where it did nothing.
- A notch of the mouse wheel is three lines with every compositor.
- Tabs scrolled to the right stay so, and never look empty. The current tab stays in sight when the window gets narrower.
- Many open tabs no longer slow down typing after a start, and thousands of carets take much less memory.
- The status bar and the help fit narrow windows, and menus are mirrored in right-to-left languages.
- Letters beside Chinese, Japanese or Korean ones are no longer lower than the rest, and wrapping counts emoji as wide as they are.

Languages:

- Your own grammars go before Galley's choice of language, and a broken one no longer hangs it or takes the place of another.

## 20261222

The first release.

- Column selections and many carets, for typing, pasting, commenting and filtering.
- Filtering the selection or the whole text through any shell command.
- Colors for Ansible, CSS, diffs, git commit messages, INI, JSON, Lua, Markdown, Python, shell, TOML and YAML, and for any TextMate grammar you add.
- Find and replace, with regular expressions and within a selection.
- Recovery of tabs, unsaved text and undo after quitting, a crash or a power cut.
- Undo history for closed files, and Ctrl+Shift+T for tabs closed without saving. Both are kept for 30 days in `~/.local/state/galley`; `days=0` under `[history]` in the settings turns that off.
- The `galley` command, with `--wait` for `EDITOR` and standard input as a new tab.
- The Omarchy theme, font and text size, followed live.
