#!/usr/bin/env python3
"""Exercise the module-seam guard against isolated source trees."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class ModuleSeamTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="spool seam ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / "tools").mkdir()
        shutil.copy2(ROOT / "tools/check-module-seam.sh", self.root / "tools")

    def source(self, relative, text):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def check(self):
        return subprocess.run(["bash", str(self.root / "tools/check-module-seam.sh")],
                              cwd=self.root.parent, capture_output=True, text=True, timeout=10)

    def test_allows_provider_interface_and_composition_root(self):
        self.source("src/catalog/Catalog.cpp", '#include "provider/Provider.h"\n')
        self.source("src/main.cpp", '#include "providers/LocalProvider.h"\n')
        self.source("src/providers/local/LocalProvider.cpp", '#include "providers/LocalProvider.h"\n')
        self.source("src/catalog/README.md", '#include "providers/LocalProvider.h"\n')
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout, "module seam: ok\n")

    def test_rejects_direct_and_relative_includes_in_every_checked_language(self):
        for suffix, include in (("cpp", '#include "providers/LocalProvider.h"'),
                                ("h", '  # include "../providers/LocalProvider.h"'),
                                ("mm", '\t#include "../../providers/LocalProvider.h"')):
            with self.subTest(suffix=suffix):
                relative = f"src/catalog/Bad.{suffix}"
                self.source(relative, include + "\n")
                result = self.check()
                self.assertEqual(result.returncode, 1)
                self.assertIn("core includes a native provider:", result.stderr)
                self.assertIn(relative + ":1:", result.stderr)
                (self.root / relative).unlink()

    def test_exemptions_do_not_leak_to_similarly_named_core_paths(self):
        for relative in ("src/main.cpp.h", "src/providersExtra/Core.cpp", "src/nested/main.cpp"):
            with self.subTest(relative=relative):
                self.source(relative, '#include "providers/LocalProvider.h"\n')
                result = self.check()
                self.assertEqual(result.returncode, 1)
                self.assertIn(relative, result.stderr)
                (self.root / relative).unlink()

    def test_rejects_watch_state_pushed_into_lists(self):
        for method in ("updateResumeTicks", "updateFavorite", "updatePlayed", "applyLocalPlaybackState"):
            with self.subTest(method=method):
                self.source("src/app/Rows.cpp", f"m_rows.{method}(id, value);\n")
                result = self.check()
                self.assertEqual(result.returncode, 1)
                self.assertIn("src/app/Rows.cpp:1:", result.stderr)


if __name__ == "__main__":
    unittest.main()
