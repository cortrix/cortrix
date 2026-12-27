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


@pytest.mark.parametrize(
    "line, title",
    [("# Learning C#", "Learning C#"), ("# F# ##", "F#"), ("# Title #", "Title")],
)
def test_markdown_closing_hashes_need_a_space(bridge, tmp_path, line, title):
    assert _parse(bridge, tmp_path, "a.md", line + "\n\ntext\n")["content_title"] == title


def test_markdown_hash_without_space_is_not_a_heading(bridge, tmp_path):
    assert _parse(bridge, tmp_path, "a.md", "#hashtag\n\ntext\n")["content_title"] == ""


def test_txt_never_has_a_title(bridge, tmp_path):
    assert _parse(bridge, tmp_path, "a.txt", "# Not a title\n\ntext\n")["content_title"] == ""


def test_over_long_title_is_cut_at_300_code_points(bridge, tmp_path):
    md = _parse(bridge, tmp_path, "a.md", "# " + "\u00e9" * 400 + "\n\ntext\n")
    assert md["content_title"] == "\u00e9" * 300


# --- Docling path, with a fake document object -------------------------------------

class _Item:
    def __init__(self, label, text, layer="body"):
        self.label = label
        self.text = text
        self.content_layer = layer


class _Doc:
    def __init__(self, items=None, page_title=None, boom=False):
        self._items = items or []
        self._boom = boom
        self.texts = list(self._items)
        if page_title is not None:
            self.texts.insert(0, _Item("title", page_title, layer="furniture"))

    def iterate_items(self):
        if self._boom:
            raise RuntimeError("broken document")
        for it in self._items:
            yield (it, 0)


def _title(bridge, items, ext=".docx", page_title=None):
    return bridge._docling_title(_Doc(items, page_title), ext)


def test_docling_label_enum_value_is_read(bridge):
    label = types.SimpleNamespace(value="title")
    assert _title(bridge, [_Item(label, "Enum Title")]) == "Enum Title"


@pytest.mark.parametrize("ext", [".docx", ".html", ".pptx", ".pdf"])
def test_docling_single_title_is_used_for_every_format(bridge, ext):
    items = [_Item("section_header", "Intro"), _Item("title", "  Real \n Title ")]
    assert _title(bridge, items, ext, page_title="Something else") == "Real Title"


@pytest.mark.parametrize("ext", [".docx", ".html", ".pptx", ".pdf"])
def test_docling_only_section_headers_gives_no_title(bridge, ext):
    items = [_Item("section_header", "A"), _Item("text", "B")]
    assert _title(bridge, items, ext, page_title="Page") == ""


def test_docling_never_falls_back_to_document_name(bridge):
    doc = _Doc([_Item("text", "body")])
    doc.name = "scan_0001"
    assert bridge._docling_title(doc, ".docx") == ""


def test_docling_exception_is_isolated(bridge):
    assert bridge._docling_title(_Doc(boom=True), ".docx") == ""


def test_docling_line_break_mark_becomes_a_space(bridge):
    assert _title(bridge, [_Item("title", "Annual Report \ue000 Growth")]) == "Annual Report Growth"


# Word: a title and its subtitle, both in the Title style

def test_word_consecutive_titles_are_joined_in_order(bridge):
    items = [_Item("title", "Spring Contest 2026"), _Item("title", "Team Roles"),
             _Item("text", "Body")]
    assert _title(bridge, items) == "Spring Contest 2026 Team Roles"


def test_word_blank_items_do_not_split_a_title(bridge):
    items = [_Item("title", "Main"), _Item("text", "  "), _Item("title", " "),
             _Item("title", "Sub")]
    assert _title(bridge, items) == "Main Sub"


@pytest.mark.parametrize("between", [_Item("text", "Intro"), _Item("table", ""),
                                     _Item("picture", "")])
def test_word_titles_after_other_content_are_ignored(bridge, between):
    items = [_Item("title", "Handbook"), between, _Item("title", "Chapter 1"),
             _Item("title", "Chapter 2")]
    assert _title(bridge, items) == "Handbook"


def test_word_joined_title_is_cut_at_300_code_points(bridge):
    items = [_Item("title", "a" * 200), _Item("title", "b" * 200)]
    assert _title(bridge, items) == "a" * 200 + " " + "b" * 99


# HTML: several h1 headings

def _page(*headings):
    items = []
    for h in headings:
        items += [_Item("title", h), _Item("text", "body")]
    return items


def test_html_heading_that_matches_the_page_title_wins(bridge):
    items = _page("Computer Science > Databases", "Title: Fast Joins in Practice", "Demos")
    page = "[2601.00001] Fast Joins in Practice"
    assert _title(bridge, items, ".html", page) == "Title: Fast Joins in Practice"


def test_html_first_heading_when_none_matches(bridge):
    items = _page("Know what you store", "Next steps")
    assert _title(bridge, items, ".html", "Investor deck v4") == "Know what you store"


@pytest.mark.parametrize("page_title", [None, "", " - | "])
def test_html_first_heading_without_a_usable_page_title(bridge, page_title):
    assert _title(bridge, _page("First", "Second"), ".html", page_title) == "First"


def test_html_longest_match_wins(bridge):
    items = _page("Guide", "Upgrade Guide")
    assert _title(bridge, items, ".htm", "Upgrade Guide | Docs") == "Upgrade Guide"


def test_html_consecutive_headings_are_not_joined(bridge):
    items = [_Item("title", "Guides"), _Item("title", "1 - Upload"), _Item("text", "body")]
    assert _title(bridge, items, ".html", "Guides | Docs") == "Guides"


def test_html_page_title_alone_is_not_a_title(bridge):
    assert _title(bridge, [_Item("text", "body")], ".html", "Home") == ""


def test_html_match_ignores_case_and_whitespace(bridge):
    items = _page("Overview", "FAST\n Joins  in Practice")
    assert _title(bridge, items, ".html", " Fast joins in\tpractice - Docs") == "FAST Joins in Practice"


def test_html_match_with_a_line_break_in_text_without_word_spaces(bridge):
    items = _page("\u6982\u8ff0", "\u8bed\u4e49\ue000\u5b58\u50a8")
    page = "\u8bed\u4e49\u5b58\u50a8 | Docs"
    assert _title(bridge, items, ".html", page) == "\u8bed\u4e49 \u5b58\u50a8"


def test_html_partly_contained_heading_does_not_match(bridge):
    items = _page("Overview", "Fast Joins in Practice, Part 2")
    assert _title(bridge, items, ".html", "Fast Joins in Practice") == "Overview"


def test_html_heading_that_is_only_a_title_label_does_not_match(bridge):
    items = _page("Overview", "Title:")
    assert _title(bridge, items, ".html", "Fast Joins") == "Overview"


def test_html_site_name_longer_than_the_heading_wins(bridge):
    """Known limit of taking the longest match."""
    items = _page("Intro", "Example Documentation")
    assert _title(bridge, items, ".html", "Intro - Example Documentation") == "Example Documentation"


# Slides: one title per slide

def test_slides_first_title_wins_even_when_titles_are_consecutive(bridge):
    items = [_Item("title", "  "), _Item("title", "Kickoff"), _Item("title", "Agenda")]
    assert _title(bridge, items, ".pptx") == "Kickoff"
