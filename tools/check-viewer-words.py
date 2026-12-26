#!/usr/bin/env python3
"""Guard decided viewer-facing words and punctuation in translated UI text."""
import pathlib, re, sys

TECH = {"DiagnosticsOverlay.qml", "PlayerStatsPanel.qml", "MediaInfoOverlay.qml"}
RULES = [
    (re.compile(r"\bMy Media\b"), "use Home"),
    (re.compile(r"\bUp Next\b"), "use Next Up"),
    (re.compile(r"\bShow all\b"), "use See all"),
    (re.compile(r"\bSyncPlay\b"), "use Watch together outside technical views"),
    (re.compile(r"\bRetry\b"), "use Try again"),
    (re.compile(r"\bPlease\b"), "omit Please"),
    (re.compile(r"\.\.\."), "use ellipsis …"),
    (re.compile(r"\b(?:output stacks?|from stack|’s stack|'s stack)\b"), "use chain/chains, not stack"),
    (re.compile(r"\b(?:Date played|unplayed)\b"), "use watched/unwatched"),
    (re.compile(r"\bNo Results\b"), "use sentence case (No matches)"),
]
TR = re.compile(r'\b(?:qsTr|tr|translate)\s*\([^;)]*?"((?:[^"\\]|\\.)*)"')

root = pathlib.Path(__file__).resolve().parent.parent
bad = []
for base in ("qml", "src"):
    for path in sorted((root / base).rglob("*")):
        if path.suffix not in (".qml", ".js", ".cpp", ".h") or path.name in TECH:
            continue
        if "automation" in path.parts:
            continue
        for i, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            for match in TR.finditer(line):
                text = match.group(1)
                for rx, reason in RULES:
                    if rx.search(text):
                        bad.append(f"{path.relative_to(root)}:{i}: {reason} ({text})")
if bad:
    print("\n".join(bad), file=sys.stderr)
    sys.exit(1)
print("viewer words: ok")
