# Changelog

A version is the day it was released, in UTC: see [Date-Ver](https://date-ver.com/).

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
