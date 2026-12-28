#!/usr/bin/env python3
"""Rebuilds src/grammars from the projects the grammars come from.

usage: scripts/grammars.py VSCODE_EXTENSIONS VSCODE_ANSIBLE TAPLO
(checkouts of microsoft/vscode's extensions folder, ansible/vscode-ansible and
tamasfe/taplo)
"""
import json, plistlib, sys
from pathlib import Path

vscode, ansible, taplo = map(Path, sys.argv[1:4])
out = Path(__file__).resolve().parent.parent / "src/grammars"


def is_note(key, value):
    """A rule can be called "comment" too: only text is a note to people."""
    texts = value if isinstance(value, list) else [value]
    return key in ("comment", "comments", "information_for_contributors") and all(isinstance(t, str) for t in texts)


def clean(node):
    """Notes to people take a good part of the files, and nothing reads them."""
    if isinstance(node, dict):
        return {k: clean(v) for k, v in node.items() if not is_note(k, v)}
    return [clean(v) for v in node] if isinstance(node, list) else node


def save(name, grammar):
    (out / f"{name}.json").write_text(json.dumps(clean(grammar), ensure_ascii=False, separators=(",", ":")) + "\n")


for name, path in {
    "markdown": "markdown-basics/syntaxes/markdown.tmLanguage.json",
    "python": "python/syntaxes/MagicPython.tmLanguage.json",
    "shell": "shellscript/syntaxes/shell-unix-bash.tmLanguage.json",
    "json": "json/syntaxes/JSON.tmLanguage.json",
    "lua": "lua/syntaxes/lua.tmLanguage.json",
    "css": "css/syntaxes/css.tmLanguage.json",
    "diff": "diff/syntaxes/diff.tmLanguage.json",
    "git-commit": "git-base/syntaxes/git-commit.tmLanguage.json",
}.items():
    save(name, json.loads((vscode / path).read_text()))

# Strings on one line end with it, closed or not: one being typed would color the
# rest of the file.
toml = json.loads((taplo / "editors/vscode/toml.tmLanguage.json").read_text())
for pattern in toml["repository"]["value"]["patterns"]:
    if pattern.get("name", "") in ("string.quoted.single.basic.line.toml", "string.quoted.single.literal.line.toml"):
        pattern["end"] += "|$"
save("toml", toml)

# An apostrophe in a value, as in Comment=Don't, would make a string of the
# rest of the file: values end with their line.
ini = json.loads((vscode / "ini/syntaxes/ini.tmLanguage.json").read_text())
for pattern in ini["patterns"]:
    if pattern.get("name", "").startswith("string.quoted"):
        pattern["end"] += "|$"
save("ini", ini)

save("jinja", json.loads((ansible / "syntaxes/external/jinja.tmLanguage.json").read_text()))
base = plistlib.loads((ansible / "syntaxes/external/YAML.tmLanguage").read_bytes())
save("ansible", base)
for name in ("keywords", "jinja-braces", "jinja-conditionals", "jinja-single-quote-escape", "jinja-double-quote-escape"):
    save("ansible-" + name, plistlib.loads((ansible / f"syntaxes/ansible/generated/{name}.tmLanguage").read_bytes()))

# Ansible's base is TextMate's YAML grammar with its scopes renamed: undone, it
# is the YAML grammar, with the fixes made there.
base["patterns"] = [p for p in base["patterns"] if not p.get("include", "").startswith("injection.")]
save("yaml", json.loads(json.dumps(clean(base)).replace(".ansible", ".yaml")))
