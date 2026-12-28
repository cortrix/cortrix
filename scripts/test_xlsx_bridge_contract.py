"""Dependency-free subprocess tests for the actual parser bridge."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

BRIDGE = Path(__file__).with_name("docling_bridge.py").resolve()

class XlsxBridgeContract(unittest.TestCase):
    def test_empty_column_and_source_coordinates(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            package = root / "docling"
            package.mkdir()
            (package / "__init__.py").write_text("")
            (package / "document_converter.py").write_text("""
from types import SimpleNamespace as N
def table(name, page, top):
    grid = [[N(text=v, column_header=(r == 0)) for v in row]
            for r, row in enumerate([["ID", "Discount", "Units"],
                                    ["A1", "", "0"], ["A2", "", "2"]])]
    return N(label="table", parent=N(name=name),
             data=N(grid=grid),
             prov=[N(page_no=page, bbox=N(t=top))])
class DocumentConverter:
    def convert(self, path):
        return N(document=N(name="fixture", pages={1: None, 2: None},
                 iterate_items=lambda: [(table("Sales", 1, 0), 1),
                                        (table("Returns", 2, 1), 1)]))
""")
            source = root / "fixture.xlsx"
            source.touch()
            env = dict(os.environ, PYTHONPATH=str(root))
            result = subprocess.run(
                [sys.executable, str(BRIDGE), "--filepath", str(source)],
                env=env, capture_output=True, text=True, check=True)
            doc = json.loads(result.stdout)
            self.assertEqual(doc["status"], 0)
            first, second = doc["pages"]
            a = first["paragraphs"][1]["text"]
            b = second["paragraphs"][1]["text"]
            self.assertIn("Discount: [empty]", a)
            self.assertIn("Units: 0", a)
            self.assertIn("Worksheet Sales, row 2:", a)
            self.assertIn("Worksheet Returns, row 3:", b)
            self.assertNotEqual(a, b)
            self.assertIn("Worksheet Returns, row 4:", second["paragraphs"][2]["text"])
            for page in doc["pages"]:
                self.assertEqual(page["page_metadata"]["char_count"],
                                 sum(len(p["text"]) for p in page["paragraphs"]))

if __name__ == "__main__":
    unittest.main()
