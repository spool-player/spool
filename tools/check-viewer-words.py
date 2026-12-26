#!/usr/bin/env python3
"""Guard decided viewer-facing words, punctuation, and QML translatability."""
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
VIEWER_PROP = re.compile(
    r'(?:^|[^\w.])"?(?:text|title|label|message|detail|help|placeholderText|emptyText|'
    r'Accessible\.(?:name|description)|accessibleName|confirmText)"?\s*:\s*(.+)'
)
PLAIN_STR = re.compile(r'"((?:[^"\\]|\\.)*)"')
STRIP_TR = re.compile(r'\b(?:qsTr|qsTranslate|QT_TR_NOOP)\s*\((?:[^()"]|"(?:[^"\\]|\\.)*")*(?:\)|$)')
# Non-translatable exceptions in QML viewer properties:
# - Ag / A\nA / A\nA\nA / Widescreen Cinema HD: invisible TextMetrics sizing samples
# - download_done / downloading / check: Material icon glyphs in MediaItemCard
# - /media/usb/Spool / 192.168.1.20 / Spool: path, IP example, product name
EXCEPT_EXACT = {"Ag", r"A\nA", r"A\nA\nA", "Widescreen Cinema HD", "download_done", "downloading", "check", "Spool"}
EXCEPT_RE = re.compile(r'^(?:[\s\d\W_%]+|(?:\\n)+|/.*|https?://.*|\d+(?:\.\d+){3}|[a-z][a-z0-9_]*)$')

root = pathlib.Path(__file__).resolve().parent.parent
bad = []
for base in ("qml", "src"):
    for path in sorted((root / base).rglob("*")):
        if path.suffix not in (".qml", ".js", ".cpp", ".h") or path.name in TECH:
            continue
        if "automation" in path.parts:
            continue
        for i, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            code = line.split("//", 1)[0]
            for match in TR.finditer(code):
                text = match.group(1)
                for rx, reason in RULES:
                    if rx.search(text):
                        bad.append(f"{path.relative_to(root)}:{i}: {reason} ({text})")
            if path.suffix == ".qml" and (pm := VIEWER_PROP.search(code)):
                rhs = STRIP_TR.sub("", pm.group(1))
                for sm in PLAIN_STR.finditer(rhs):
                    s = sm.group(1).strip()
                    before, after = rhs[: sm.start()].rstrip(), rhs[sm.end() :].lstrip()
                    if not s or s in EXCEPT_EXACT or EXCEPT_RE.match(s):
                        continue
                    if before.endswith(("===", "!==", "==", "!=", "[")) or after.startswith(("===", "!==", "==", "!=")):
                        continue
                    bad.append(f"{path.relative_to(root)}:{i}: unmarked QML viewer string ({s})")
if bad:
    print("\n".join(bad), file=sys.stderr)
    sys.exit(1)
print("viewer words: ok")
