"""Write a release notice for each Mac download without a stapled ticket."""

from pathlib import Path
import struct
import sys


def has_ticket(path):
    with path.open("rb") as image:
        size = image.seek(0, 2)
        if size < 512:
            return False
        image.seek(size - 512)
        trailer = image.read(512)
        if trailer[:4] != b"koly":
            return False
        offset, length = struct.unpack_from(">QQ", trailer, 0x128)
        if length < 12 or offset + length > size - 512:
            return False

        # The embedded signature is a SuperBlob with an index of (slot, offset) pairs.
        image.seek(offset)
        magic, total, count = struct.unpack(">III", image.read(12))
        if magic != 0xfade0cc0 or not 12 + 8 * count <= total <= length:
            return False
        for _ in range(count):
            slot, start = struct.unpack(">II", image.read(8))
            if slot == 0x10002 and 12 + 8 * count <= start < total:
                return True
        return False


if __name__ == "__main__":
    missing = [f"`{path.name}`" for path in map(Path, sys.argv[1:]) if not has_ticket(path)]
    if missing:
        print(f"macOS may report that Apple has not checked {' and '.join(missing)} "
              "and ask for permission in System Settings > Privacy & Security on first launch.")
