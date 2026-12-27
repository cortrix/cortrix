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
    assert [p["text"] for p in rows] == [
        "广告主: 星河B | 金额: 0 | 渠道: 搜索",
        "广告主: 青山C | 渠道: 推荐",
    ]
    assert all(p["type"] == "TABLE" and p["page"] == 1 for p in rows)
    assert first["page_metadata"]["char_count"] == sum(len(p["text"]) for p in rows)
    assert second["page_text"] == "产品: 蓝莓 | 数量: 42"
    assert not result["metadata"]["truncated"]

    limited = bridge.parse_document(path, 60, 1, "zh")
    assert limited["pages"] == [first]
    assert limited["metadata"]["truncated"]
    assert limited["metadata"]["page_count_total"] == 2
