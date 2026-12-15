#!/usr/bin/env python3
"""Hold the webOS stand-in headers to the SDK headers they stand for.

usage: check-syntax-stubs.py <sdk-include-dir> [<stand-in-dir>]

The host parses src/platform/webos against tools/webos/syntax-stubs. That check
is worth what the stand-ins are: one that differs from its SDK header lets the
host accept code the IPK build rejects. So every declaration in a stand-in must
be a declaration of the SDK header at the same path, token for token. A
function the SDK defines inline may be declared without its body.
"""
import pathlib
import re
import sys


def declarations(text):
    """The file-scope declarations of a C header, each as its tokens."""
    text = re.sub(r"/\*.*?\*/|//[^\n]*", " ", text, flags=re.S)
    text = re.sub(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", " ", text, flags=re.M)
    text = re.sub(r'extern\s+"C"\s*\{', " ", text)
    found, start, depth = set(), 0, 0

    def add(end):
        head = text[start:end].split("{", 1)[0]
        # A function's signature is its declaration, with or without a body.
        item = head if head.rstrip().endswith(")") else text[start:end]
        tokens = re.findall(r"\w+|\S", item)
        if tokens:
            found.add(" ".join(token for token in tokens if token not in ("static", "inline")))

    for index, char in enumerate(text):
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth < 0:  # the end of extern "C"
                depth = 0
            elif depth == 0 and text[start:index].split("{", 1)[0].rstrip().endswith(")"):
                add(index)
            else:
                continue
            start = index + 1
        elif char == ";" and depth == 0:
            add(index)
            start = index + 1
    return found


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    sdk = pathlib.Path(sys.argv[1])
    stand_ins = pathlib.Path(sys.argv[2] if len(sys.argv) == 3 else pathlib.Path(__file__).parent / "syntax-stubs")
    headers = sorted(stand_ins.rglob("*.h"))
    if not headers:
        sys.exit(f"no stand-in headers in {stand_ins}")
    failed = False
    for header in headers:
        path = header.relative_to(stand_ins)
        if not (sdk / path).is_file():
            print(f"{path}: the SDK has no such header in {sdk}", file=sys.stderr)
            failed = True
            continue
        real = declarations((sdk / path).read_text(errors="replace"))
        for declaration in sorted(declarations(header.read_text()) - real):
            print(f"{path}: not a declaration of the SDK header: {declaration}", file=sys.stderr)
            failed = True
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
