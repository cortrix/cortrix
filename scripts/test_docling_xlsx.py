"""Run with pytest in the Docling parser environment."""
import pytest

import docling_bridge as bridge


def test_xlsx_rows_and_sheet_limit(tmp_path):
    pytest.importorskip("docling")
    workbook = pytest.importorskip("openpyxl").Workbook()
    sheet = workbook.active
    sheet.append(["广告主", "金额", "渠道"])
    sheet.append(["星河B", 0, "搜索"])
    sheet.append(["青山C", None, "推荐"])
    other = workbook.create_sheet("第二页")
    other.append(["产品", "数量"])
    other.append(["蓝莓", 42])
    path = str(tmp_path / "投放 数据.xlsx")
    workbook.save(path)

    result = bridge.parse_document(path, 60, 0, "zh")
    assert result["status"] == bridge.OK
    first, second = result["pages"]
    rows = first["paragraphs"]
    assert rows[0]["text"] == "Worksheet Sheet, row 1: Column 1: 广告主 | Column 2: 金额 | Column 3: 渠道"
    rows = rows[1:]
    assert [p["text"] for p in rows] == [
        "Worksheet Sheet, row 2: 广告主: 星河B | 金额: 0 | 渠道: 搜索",
        "Worksheet Sheet, row 3: 广告主: 青山C | 金额: [empty] | 渠道: 推荐",
    ]
    assert all(p["type"] == "TABLE" and p["page"] == 1 for p in rows)
    assert first["page_metadata"]["char_count"] == sum(len(p["text"]) for p in first["paragraphs"])
    assert "Worksheet 第二页, row 2: 产品: 蓝莓 | 数量: 42" in second["page_text"]
    assert not result["metadata"]["truncated"]

    limited = bridge.parse_document(path, 60, 1, "zh")
    assert limited["pages"] == [first]
    assert limited["metadata"]["truncated"]
    assert limited["metadata"]["page_count_total"] == 2


def test_actual_sheet_coordinates_and_empty_column(tmp_path):
    pytest.importorskip("docling")
    workbook = pytest.importorskip("openpyxl").Workbook()
    workbook.active.title = "Sales"
    for name, header_row in [("Sales", 1), ("Returns", 2)]:
        sheet = workbook[name] if name in workbook.sheetnames else workbook.create_sheet(name)
        for row, values in enumerate(
            [("ID", "Discount", "Units"), ("A1", None, 0), ("A2", None, 2)],
            start=header_row,
        ):
            for col, value in enumerate(values, start=1):
                sheet.cell(row, col, value)
    path = str(tmp_path / "offset.xlsx")
    workbook.save(path)
    result = bridge.parse_document(path, 60, 0, "")
    text = "\n".join(p["page_text"] for p in result["pages"])
    assert "Worksheet Sales, row 2: ID: A1 | Discount: [empty] | Units: 0" in text
    assert "Worksheet Returns, row 3: ID: A1 | Discount: [empty] | Units: 0" in text


def test_blank_row_splits_sheet_without_losing_rows(tmp_path):
    pytest.importorskip("docling")
    workbook = pytest.importorskip("openpyxl").Workbook()
    sheet = workbook.active
    sheet.title = "Sales"
    for values in [("ID", "Discount", "Units"), ("A1", 5, 1),
                   (None, None, None), ("A2", 6, 2), ("A3", 7, 3)]:
        sheet.append(values)
    path = str(tmp_path / "gap.xlsx")
    workbook.save(path)
    result = bridge.parse_document(path, 60, 0, "")
    rows = [p["text"] for page in result["pages"] for p in page["paragraphs"]]
    assert "Worksheet Sales, row 4: ID: A2 | Discount: 6 | Units: 2" in rows
    assert "Worksheet Sales, row 5: ID: A3 | Discount: 7 | Units: 3" in rows
    assert all("A2: A3" not in row for row in rows)


def test_headerless_sheet_keeps_first_row(tmp_path):
    pytest.importorskip("docling")
    workbook = pytest.importorskip("openpyxl").Workbook()
    sheet = workbook.active
    sheet.title = "Unlabeled"
    sheet.append(["A1", 5, 1])
    sheet.append(["A2", 6, 2])
    path = str(tmp_path / "no_header.xlsx")
    workbook.save(path)
    result = bridge.parse_document(path, 60, 0, "")
    rows = [p["text"] for page in result["pages"] for p in page["paragraphs"]]
    assert "Worksheet Unlabeled, row 1: Column 1: A1 | Column 2: 5 | Column 3: 1" in rows
    assert "Worksheet Unlabeled, row 2: Column 1: A2 | Column 2: 6 | Column 3: 2" in rows
