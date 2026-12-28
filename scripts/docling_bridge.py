#!/usr/bin/env python3
"""Docling document-parser bridge for F06 DoclingParser.

Invoked as a subprocess by cortrix::spc::DoclingParser:

    python3 docling_bridge.py --filepath FILE --timeout SECS \
        --max-pages N --language-hint LANG --output-format json

Emits the F06 §3.1 page-level JSON protocol on stdout:

    {"status": 0, "parser": "docling",
     "metadata": {filename, doc_title, content_title, mime_type,
                  file_size_bytes, page_count, doc_language,
                  upload_timestamp, parse_time_ms},
     "pages": [{"page_num", "page_text", "page_metadata": {...},
                "paragraphs": [{text, page, section, type, confidence,
                                language, char_offset, char_length}, ...]}, ...],
     "failed_pages": [], "error_msg": "",
     "retryable": false, "category": "NONE", "retry_after_ms": 0,
     "structured_data": {}}

On error, emits the same envelope with a non-zero `status` (matching
ParserError in parser_errors.h) and the GEN-Agent 4 fields
(retryable / category / retry_after_ms / structured_data). The process still
exits 0 in that case so the C++ side reads the structured error from stdout
rather than treating it as a crash; genuine crashes (uncaught) exit non-zero
and the C++ side maps them to SUBPROCESS_CRASHED.

D3 standalone note: real `docling` need not be installed on the dev machine —
this script reports MISSING_DEPENDENCY cleanly, and DoclingParser wrapper logic
is unit-tested against a mock bridge. Real docling end-to-end is D3.5.
"""
import argparse
import json
import os
import re
import sys
import time

# The C++ side parses this bridge's stdout as exactly one JSON object, but the
# inference stacks loaded below can print straight to fd 1 from native code
# (observed with paddlepaddle 3.1/3.2 in the sibling paddleocr bridge), which a
# Python-level sys.stdout redirect cannot intercept. Reserve the real stdout
# for the envelope and repoint fd 1 at stderr for everything else.
_ENVELOPE_FD = os.dup(1)
os.dup2(2, 1)

# ParserError integer codes (mirror parser_errors.h §2.7).
OK = 0
FILE_NOT_FOUND = 1
PARSE_TIMEOUT = 4
SUBPROCESS_FAILED = 5
INVALID_OUTPUT = 7
EMPTY_DOCUMENT = 9
PASSWORD_PROTECTED = 13
CORRUPTED_FILE = 14


def _emit(obj):
    """Write one JSON object to the reserved envelope fd (UTF-8, no escaping)."""
    payload = json.dumps(obj, ensure_ascii=False) + "\n"
    os.write(_ENVELOPE_FD, payload.encode("utf-8"))


def _error(status, msg, *, retryable=False, category="PERMANENT",
           retry_after_ms=0, structured_data=None):
    return {
        "status": status,
        "parser": "docling",
        "metadata": {},
        "pages": [],
        "failed_pages": [],
        "error_msg": msg,
        "retryable": retryable,
        "category": category,
        "retry_after_ms": retry_after_ms,
        "structured_data": structured_data or {},
    }


_MAX_TITLE_CHARS = 300
# A closing run of # counts only after a space, so "# Learning C#" keeps its last one.
_MD_H1 = re.compile(r"^#[ \t]+(.+?)(?:[ \t]+#+)?[ \t]*$")


# Docling leaves this private-use character where a heading had a line break.
_LINE_BREAK_MARK = "\ue000"


def _clean_title(text):
    """Trim, collapse inner whitespace and cut at 300 code points."""
    text = (text or "").replace(_LINE_BREAK_MARK, " ")
    return " ".join(text.split())[:_MAX_TITLE_CHARS].strip()


def _markdown_title(raw):
    """Text of the first non-empty line if it is a level-1 ATX heading, else ""."""
    raw = raw.removeprefix("\ufeff")
    for line in raw.split("\n"):
        line = line.rstrip("\r")
        if not line.strip():
            continue
        m = _MD_H1.match(line)
        return _clean_title(m.group(1)) if m else ""
    return ""


def _label_of(item):
    label = getattr(item, "label", "")
    return str(getattr(label, "value", label) or "").lower()


def _title_blocks(doc):
    """Title items grouped into runs: items with no other content between them share a
    run. An item with neither text nor a picture or table role (an empty paragraph)
    does not end a run."""
    blocks = []
    in_run = False
    for element in doc.iterate_items():
        item = element[0] if isinstance(element, tuple) else element
        label = _label_of(item)
        text = _clean_title(getattr(item, "text", ""))
        if label == "title":
            if text:
                if in_run:
                    blocks[-1].append(text)
                else:
                    blocks.append([text])
                in_run = True
        elif text or label in ("picture", "table"):
            in_run = False
    return blocks


def _page_title(doc):
    """The HTML <title>, which Docling keeps outside the body as a furniture item."""
    for item in getattr(doc, "texts", None) or []:
        layer = getattr(item, "content_layer", "")
        layer = str(getattr(layer, "value", layer) or "").lower()
        if layer == "furniture" and _label_of(item) == "title":
            return _clean_title(getattr(item, "text", ""))
    return ""


def _title_key(text):
    """Text as it is compared with <title>: no whitespace, no case. A line break in a
    heading reads as a space, which text without word spaces does not have in <title>."""
    return "".join(text.split()).casefold()


def _match_page_title(headings, page_title):
    """The longest heading contained in the page's <title>, or "" when none is. A
    leading "Title:" label in the heading is not compared."""
    page = _title_key(page_title)
    best, best_len = "", 0
    for heading in headings:
        key = _title_key(heading).removeprefix("title:")
        if len(key) > best_len and key in page:
            best, best_len = heading, len(key)
    return best


def _docling_title(doc, ext):
    """The document's title from items labelled exactly "title"; never a section header
    or the document name. With several title items:

    - Word: consecutive ones are a title and its subtitle, joined in order; later ones
      are ignored.
    - HTML: the longest h1 contained in the page's <title>, else the first.
    - Anything else (slides): the first.

    A failure here must not fail the parse."""
    try:
        blocks = _title_blocks(doc)
        if not blocks:
            return ""
        if ext == ".docx":
            return _clean_title(" ".join(blocks[0]))
        headings = [text for block in blocks for text in block]
        if ext in (".html", ".htm") and len(headings) > 1:
            return _match_page_title(headings, _page_title(doc)) or headings[0]
        return headings[0]
    except Exception:  # noqa: BLE001
        return ""


def _classify_type(element):
    """Map a Docling element to an F06 ChunkType string."""
    label = (getattr(element, "label", "") or "").lower()
    if "table" in label:
        return "TABLE"
    if "code" in label:
        return "CODE"
    if "caption" in label or "picture" in label or "figure" in label:
        return "IMAGE_CAPTION"
    return "TEXT"


def _page_segments(item, text):
    """Split an element's text into (page_no, text) parts, one per page.

    Returns (parts, kept_whole). kept_whole is True when the element has provenance
    entries for more than one page but spans that cannot be used, so it was kept
    whole under its first page; the caller counts those that run past the page
    limit, because part of their later-page text is then indexed.

    Docling merges a paragraph that continues across a page break into one element
    with one provenance entry per page, each carrying the character span of that
    page's part. Splitting on those spans files each part under its own page, so
    the page numbers are right and the page limit cuts at the page boundary, not
    at the paragraph boundary. The spans must account for every character: what
    lies before the first span, between two spans, or after the last one may only
    be whitespace. When the spans do not describe the text (missing, out of order,
    out of range, or leaving anything but whitespace outside them), the element is
    kept whole under its first page, so no text is dropped.
    """
    prov = getattr(item, "prov", None) or []
    if not prov:
        return [(-1, text)], False
    first = prov[0].page_no
    if len(prov) == 1:
        return [(first, text)], False
    parts = _split_on_spans(prov, text)
    if parts is None:
        return [(first, text)], True
    return parts or [(first, text)], False


def _split_on_spans(prov, text):
    """The (page_no, text) parts given by the provenance spans, or None when the
    spans do not describe the text."""
    parts = []
    last_end = 0
    for pv in prov:
        try:
            start, end = int(pv.charspan[0]), int(pv.charspan[1])
        except Exception:  # noqa: BLE001 - no usable span on this entry
            return None
        if start < last_end or end < start or end > len(text):
            return None
        # The text before this span (the paragraph's start, or the gap after the
        # previous span) is dropped by the split, so it must be a separator.
        if text[last_end:start].strip():
            return None
        parts.append((pv.page_no, text[start:end]))
        last_end = end
    # Likewise the text after the last span.
    if text[last_end:].strip():
        return None
    out = []
    for page_no, part in parts:
        part = part.strip()
        if not part:
            continue
        if out and out[-1][0] == page_no:
            out[-1] = (page_no, out[-1][1] + " " + part)
        else:
            out.append((page_no, part))
    return out


def _parent_section(element):
    """Best-effort section heading for an element (empty if unknown)."""
    parent = getattr(element, "parent", None)
    if parent is not None:
        label = (getattr(parent, "label", "") or "").lower()
        if "header" in label or "title" in label or "section" in label:
            return getattr(parent, "text", "") or ""
    return ""


def _parse_plain_text(filepath, max_pages, lang_hint):
    """txt/md fast path: one synthetic page, blank-line paragraph split."""
    start = time.time()
    try:
        with open(filepath, "r", encoding="utf-8", errors="replace") as f:
            raw = f.read()
    except OSError as e:
        return _error(CORRUPTED_FILE, "Cannot read file: %s" % e,
                      structured_data={"code": "CX_ERR_CORRUPTED_FILE",
                                       "magic_bytes_expected": "",
                                       "magic_bytes_actual": ""})

    chunks = [c.strip() for c in raw.split("\n\n")]
    paras = []
    offset = 0
    for c in chunks:
        if c:
            paras.append({
                "text": c,
                "page": 1,
                "section": "",
                "type": "paragraph",
                "confidence": 1.0,
                "language": lang_hint or "",
                "char_offset": -1,  # offsets are a downstream extension
                "char_length": len(c),
            })
        offset += len(c) + 2

    pages = []
    if paras:
        pages.append({
            "page_num": 1,
            "page_text": "\n".join(p["text"] for p in paras),
            "page_metadata": {
                "page_num": 1,
                "parser_used": "plaintext",
                "page_confidence": 1.0,
                "is_scan_page": False,
                "char_count": sum(p["char_length"] for p in paras),
            },
            "paragraphs": paras,
        })

    filename = os.path.basename(filepath)
    try:
        size = os.path.getsize(filepath)
    except OSError:
        size = 0

    content_title = _markdown_title(raw) if ext_is_md(filepath) else ""

    return {
        "status": OK if pages else EMPTY_DOCUMENT,
        "parser": "plaintext",
        "metadata": {
            "filename": filename,
            "doc_title": "",
            "content_title": content_title,
            "mime_type": "text/markdown" if ext_is_md(filepath) else "text/plain",
            "file_size_bytes": size,
            "page_count": len(pages),
            "doc_language": lang_hint or "",
            "upload_timestamp": int(time.time() * 1000),
            "parse_time_ms": int((time.time() - start) * 1000),
        },
        "pages": pages,
        "failed_pages": [],
        "error_msg": "" if pages else "Document produced no text",
        "retryable": False,
        "category": "NONE",
        "retry_after_ms": 0,
        "structured_data": {} if pages else {"empty_reason": "all_pages_blank"},
    }


def ext_is_md(filepath):
    return os.path.splitext(filepath)[1].lower() in (".md", ".markdown")


def _xlsx_rows(grid, sheet_name, start_row, headers=None, new_header=False):
    """Emit every source row, including one Docling marked as a header."""
    if headers is None:
        headers = []
    for index, row in enumerate(grid):
        fields = []
        for col, cell in enumerate(row):
            value = str(getattr(cell, "text", "") or "").strip()
            label = headers[col] if (index > 0 or not new_header) and col < len(headers) else ""
            label = label or f"Column {col + 1}"
            if value:
                fields.append(f"{label}: {value}")
            elif (index > 0 or not new_header) and col < len(headers) and headers[col]:
                fields.append(f"{label}: [empty]")
        if fields:
            yield f"Worksheet {sheet_name}, row {start_row + index}: " + " | ".join(fields)


def _xlsx_header(grid):
    """Use Docling's heading only when the row looks like column labels."""
    if not grid or not any(getattr(cell, "column_header", False) for cell in grid[0]):
        return []
    values = [str(getattr(cell, "text", "") or "").strip() for cell in grid[0]]
    # Docling also marks the first data row after a blank row as a heading.
    # Numeric cells make that interpretation unsafe.
    if any(value and value.replace(".", "", 1).isdigit() for value in values):
        return []
    return values


def parse_document(filepath, timeout, max_pages, lang_hint):
    """Drive Docling and assemble the §3.1 page-level envelope.

    Returns the JSON-able dict (never raises for expected conditions; unexpected
    exceptions propagate to main() which maps them to a crash exit code).
    """
    if not os.path.isfile(filepath):
        return _error(FILE_NOT_FOUND, "File not found: %s" % filepath,
                      structured_data={"code": "CX_ERR_FILE_NOT_FOUND",
                                       "filepath": filepath})

    # Plain-text fast path (txt/md): no document *structure* to recover, so the
    # heavy docling stack is pointless — read the bytes, split paragraphs, emit
    # the same §3.1 envelope. Keeps plain ingestion working on deployments that
    # ship without the docling dependency (the all-in-one image installs it only
    # for the real-model pass, D-R3 #483).
    ext = os.path.splitext(filepath)[1].lower().lstrip(".")
    if ext in ("txt", "md", "markdown"):
        return _parse_plain_text(filepath, max_pages, lang_hint)

    try:
        from docling.document_converter import DocumentConverter
    except ImportError as e:
        # Dependency missing — surface as SUBPROCESS_FAILED so the Agent gets a
        # clear, non-retryable signal (and D3.5 knows to install docling).
        return _error(SUBPROCESS_FAILED,
                      "docling not installed: %s" % e,
                      structured_data={"code": "CX_ERR_SUBPROCESS_FAILED",
                                       "hint": "pip install -r requirements-parser.txt"})

    start = time.time()
    try:
        converter = DocumentConverter()
        result = converter.convert(filepath)
    except Exception as e:  # noqa: BLE001 — map known doc failures, re-raise rest
        text = str(e).lower()
        if "password" in text or "encrypt" in text:
            return _error(PASSWORD_PROTECTED, "Password-protected document",
                          structured_data={"code": "CX_ERR_PASSWORD_PROTECTED",
                                           "hint": "Provide the password or upload an unencrypted version"})
        if "corrupt" in text or "cannot open" in text or "damaged" in text:
            return _error(CORRUPTED_FILE, "Corrupted file: %s" % e,
                          structured_data={"code": "CX_ERR_CORRUPTED_FILE",
                                           "magic_bytes_expected": "",
                                           "magic_bytes_actual": ""})
        raise  # unexpected → crash (non-zero exit) → SUBPROCESS_CRASHED on C++ side

    # Group elements by page, then assemble pages[]/paragraphs[] (v1.0.1).
    doc = result.document
    pages_map = {}  # page_num -> {"paragraphs": [...], "char_count": int}
    kept_whole_past_limit = 0  # paragraphs kept whole that run past max_pages
    last_prov_page = 0  # highest page any element's provenance names
    sheet_headers = {}  # (sheet page, first column, column count) -> labels
    for element in doc.iterate_items():
        # iterate_items() yields (item, level) in newer docling; tolerate both.
        item = element[0] if isinstance(element, tuple) else element
        prov = getattr(item, "prov", None)
        for pv in prov or []:
            last_prov_page = max(last_prov_page, getattr(pv, "page_no", 0) or 0)
        text = getattr(item, "text", "") or ""
        ctype = _classify_type(item)
        grid = None
        if ext == "xlsx" and ctype == "TABLE":
            page = (getattr(prov[0], "page_no", 1) if prov else 1) or 1
            if max_pages and 0 < max_pages < page:
                continue
            grid = getattr(getattr(item, "data", None), "grid", None)
        if grid:
            # Excel provenance uses zero-based grid coordinates, not PDF points.
            parent = getattr(item, "parent", None)
            sheet = parent.resolve(doc) if hasattr(parent, "resolve") else parent
            sheet_name = getattr(sheet, "name", None) or f"Sheet {page}"
            bbox = getattr(prov[0], "bbox", None) if prov else None
            start_row = int(bbox.t) + 1 if bbox is not None else 1
            first_col = int(getattr(bbox, "l", 0)) if bbox is not None else 0
            key = (page, first_col, len(grid[0]))
            headers = sheet_headers.get(key)
            new_header = headers is None
            if new_header:
                headers = _xlsx_header(grid)
                if headers:
                    sheet_headers[key] = headers
            segments = ((page, row) for row in _xlsx_rows(grid, sheet_name, start_row, headers, new_header))
            kept_whole = False
        elif text:
            segments, kept_whole = _page_segments(item, text)
        else:
            continue
        conf = 0.9
        if prov and hasattr(prov[0], "confidence") and prov[0].confidence is not None:
            conf = float(prov[0].confidence)
        section = _parent_section(item)
        if kept_whole and max_pages and max_pages > 0:
            last_page = max((getattr(pv, "page_no", 0) or 0) for pv in prov)
            if segments[0][0] <= max_pages < last_page:
                kept_whole_past_limit += 1
        for page_no, part in segments:
            para = {
                "text": part,
                "page": page_no,
                "section": section,
                "type": ctype,
                "confidence": conf,
                "language": lang_hint or "",
                "char_offset": -1,   # offsets are a downstream extension
                "char_length": len(part),
            }
            bucket = pages_map.setdefault(page_no, {"paragraphs": [], "char_count": 0})
            bucket["paragraphs"].append(para)
            bucket["char_count"] += len(part)

    # Pages in the source file (docling numbers them from 1). Without a page list
    # on the document object, falls back to the highest page any element came
    # from, including later pages of a paragraph kept whole under its first page.
    try:
        total_pages = len(getattr(doc, "pages", None) or {})
    except Exception:  # noqa: BLE001
        total_pages = 0
    if not total_pages:
        total_pages = max([last_prov_page] + list(pages_map))
    truncated = bool(max_pages and max_pages > 0 and total_pages > max_pages)

    pages = []
    for page_num in sorted(pages_map):
        if max_pages and max_pages > 0 and page_num > max_pages:
            break  # honor max_pages: keep pages 1..max_pages
        paras = pages_map[page_num]["paragraphs"]
        avg = sum(p["confidence"] for p in paras) / len(paras) if paras else 0.0
        pages.append({
            "page_num": page_num,
            "page_text": "\n".join(p["text"] for p in paras),
            "page_metadata": {
                "page_num": page_num,
                "parser_used": "docling",
                "page_confidence": avg,
                "is_scan_page": False,
                "char_count": pages_map[page_num]["char_count"],
            },
            "paragraphs": paras,
        })

    filename = os.path.basename(filepath)
    try:
        size = os.path.getsize(filepath)
    except OSError:
        size = 0
    title = ""
    try:
        title = getattr(doc, "name", "") or ""
    except Exception:  # noqa: BLE001
        title = ""

    return {
        "status": OK if pages else EMPTY_DOCUMENT,
        "parser": "docling",
        "metadata": {
            "filename": filename,
            "doc_title": title,
            "content_title": _docling_title(doc, os.path.splitext(filepath)[1].lower()),
            "mime_type": "",
            "file_size_bytes": size,
            "page_count": len(pages),
            "page_count_total": total_pages,
            "truncated": truncated,
            "max_pages": max_pages or 0,
            "paragraphs_kept_whole_past_limit": kept_whole_past_limit,
            "doc_language": lang_hint or "",
            "upload_timestamp": int(time.time() * 1000),
            "parse_time_ms": int((time.time() - start) * 1000),
        },
        "pages": pages,
        "failed_pages": [],
        "error_msg": "" if pages else "Document produced no text",
        "retryable": False,
        "category": "NONE",
        "retry_after_ms": 0,
        "structured_data": {} if pages else {"empty_reason": "all_pages_blank"},
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description="Docling parser bridge (F06)")
    parser.add_argument("--filepath", required=True)
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--max-pages", type=int, default=200)
    parser.add_argument("--language-hint", default="")
    parser.add_argument("--output-format", default="json")
    args = parser.parse_args(argv)

    if args.output_format != "json":
        _emit(_error(INVALID_OUTPUT,
                     "unsupported output format: %s" % args.output_format,
                     structured_data={"code": "CX_ERR_INVALID_OUTPUT",
                                      "parse_error_pos": -1}))
        return 0

    result = parse_document(args.filepath, args.timeout,
                            args.max_pages, args.language_hint)
    _emit(result)
    return 0


if __name__ == "__main__":
    sys.exit(main())
