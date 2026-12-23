"""Title extraction in scripts/docling_bridge.py (metadata.content_title).

Run with: python -m pytest tests/unit/test_docling_bridge_title.py
"""
import importlib.util
import os
import types

import pytest

_PATH = os.path.join(os.path.dirname(__file__), "..", "..", "scripts", "docling_bridge.py")


@pytest.fixture(scope="module")
def bridge():
    # The module repoints fd 1 at stderr on import; load it once for the module.
    spec = importlib.util.spec_from_file_location("docling_bridge_under_test", _PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _parse(bridge, tmp_path, name, content):
    path = tmp_path / name
    path.write_bytes(content.encode("utf-8"))
    out = bridge.parse_document(str(path), 30, 200, "")
    return out["metadata"]


def test_markdown_h1_is_title_and_doc_title_is_unchanged(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.md", "# Quarterly Report\n\nBody text.\n")
    assert md["content_title"] == "Quarterly Report"
    assert md["doc_title"] == ""


def test_markdown_chunk_text_is_unchanged(bridge, tmp_path):
    path = tmp_path / "a.md"
    path.write_text("# Title\n\nBody text.\n", encoding="utf-8")
    out = bridge.parse_document(str(path), 30, 200, "")
    assert [p["text"] for p in out["pages"][0]["paragraphs"]] == ["# Title", "Body text."]


def test_markdown_bom_is_stripped(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.markdown", "\ufeff# With BOM\n\ntext\n")
    assert md["content_title"] == "With BOM"


def test_markdown_without_heading(bridge, tmp_path):
    assert _parse(bridge, tmp_path, "a.md", "Just text.\n\nMore.\n")["content_title"] == ""


def test_markdown_level_two_only(bridge, tmp_path):
    assert _parse(bridge, tmp_path, "a.md", "## Section\n\ntext\n")["content_title"] == ""


def test_markdown_heading_not_on_first_line(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.md", "Intro line\n\n# Late Heading\n")
    assert md["content_title"] == ""


def test_markdown_leading_blank_lines_are_skipped(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.md", "\n\n  \n# After Blanks\n")
    assert md["content_title"] == "After Blanks"


def test_markdown_front_matter_gives_no_title(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.md", "---\ntitle: X\n---\n\n# Heading\n")
    assert md["content_title"] == ""


def test_markdown_closing_hashes_and_spaces(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.md", "#   Spaced   out\ttitle  ##  \n\ntext\n")
    assert md["content_title"] == "Spaced out title"


def test_markdown_hash_without_space_is_not_a_heading(bridge, tmp_path):
    assert _parse(bridge, tmp_path, "a.md", "#hashtag\n\ntext\n")["content_title"] == ""


def test_txt_never_has_a_title(bridge, tmp_path):
    assert _parse(bridge, tmp_path, "a.txt", "# Not a title\n\ntext\n")["content_title"] == ""


def test_over_long_title_is_cut_at_300_code_points(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.md", "# " + "\u00e9" * 400 + "\n\ntext\n")
    assert md["content_title"] == "\u00e9" * 300


# --- Docling path, with a fake document object -------------------------------------

class _Item:
    def __init__(self, label, text):
        self.label = label
        self.text = text


class _Doc:
    def __init__(self, items=None, boom=False):
        self._items = items or []
        self._boom = boom

    def iterate_items(self):
        if self._boom:
            raise RuntimeError("broken document")
        for it in self._items:
            yield (it, 0)


def test_docling_first_title_item_wins(bridge):
    doc = _Doc([_Item("section_header", "Intro"), _Item("title", "  Real \n Title "),
                _Item("title", "Second")])
    assert bridge._docling_title(doc) == "Real Title"


def test_docling_label_enum_value_is_read(bridge):
    label = types.SimpleNamespace(value="title")
    assert bridge._docling_title(_Doc([_Item(label, "Enum Title")])) == "Enum Title"


def test_docling_only_section_headers_gives_no_title(bridge):
    doc = _Doc([_Item("section_header", "A"), _Item("text", "B")])
    assert bridge._docling_title(doc) == ""


def test_docling_blank_title_is_skipped(bridge):
    doc = _Doc([_Item("title", "   "), _Item("title", "Next")])
    assert bridge._docling_title(doc) == "Next"


def test_docling_never_falls_back_to_document_name(bridge):
    doc = _Doc([_Item("text", "body")])
    doc.name = "scan_0001"
    assert bridge._docling_title(doc) == ""


def test_docling_exception_is_isolated(bridge):
    assert bridge._docling_title(_Doc(boom=True)) == ""


def test_docling_long_title_is_cut(bridge):
    assert len(bridge._docling_title(_Doc([_Item("title", "x " * 400)]))) <= 300
