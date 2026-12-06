#!/usr/bin/env python3
"""T09: แปลงตาราง test plan (CSV) เป็นหน้า HTML อ่านง่าย พร้อมสรุปผ่าน / ไม่ผ่าน แยกตามหมวด

ไฟล์ต้นฉบับ: tests/plan/t09_test_plan.csv  (เปิดกรอกด้วย Excel ได้ กรอกคอลัมน์ actual / result / evidence / tester_date)
  result ใส่ได้: ผ่าน / ไม่ผ่าน / บางส่วน (หรือ pass / fail / partial)  เว้นว่าง = ยังไม่ทดสอบ

วิธีใช้
  python tools/test_plan_report.py
  python tools/test_plan_report.py tests/plan/t09_test_plan.csv -o docs/test-plan-t09.html
"""
import argparse
import csv
import html
from collections import OrderedDict
from datetime import datetime, timedelta, timezone

TH = timezone(timedelta(hours=7))
CATS = OrderedDict([
    ("Normal", "การใช้งานปกติ (Normal)"),
    ("Edge", "กรณีขอบ (Edge case)"),
    ("Failure", "กรณีผิดพลาด (Failure)"),
])
RESULT = {   # ค่าที่กรอก → (คีย์, ข้อความ)
    "ผ่าน": "pass", "pass": "pass", "p": "pass", "ok": "pass", "✓": "pass",
    "ไม่ผ่าน": "fail", "fail": "fail", "f": "fail", "x": "fail", "✗": "fail",
    "บางส่วน": "partial", "partial": "partial", "ผ่านบางส่วน": "partial",
}
LABEL = {"pass": "ผ่าน", "fail": "ไม่ผ่าน", "partial": "ผ่านบางส่วน", "todo": "ยังไม่ทดสอบ"}


def read_rows(path):
    # Excel บน Windows อาจเซฟเป็น UTF-8 (มี BOM) หรือ cp874 (ภาษาไทย) ลองทั้งสองแบบ
    for enc in ("utf-8-sig", "cp874"):
        try:
            with open(path, encoding=enc, newline="") as f:
                return [r for r in csv.DictReader(f) if (r.get("id") or "").strip()]
        except UnicodeDecodeError:
            continue
    raise SystemExit(f"อ่าน {path} ไม่ได้ (ให้เซฟเป็น CSV UTF-8)")


# แปลงค่าในคอลัมน์ result เป็น pass / fail / partial / todo
def result_key(v):
    return RESULT.get((v or "").strip().lower(), "todo")


# escape ข้อความให้ปลอดภัยใน HTML และแปลงขึ้นบรรทัดเป็น <br>
def cell(text):
    return html.escape((text or "").strip()).replace("\n", "<br>")


# สร้างหน้า HTML: นับผลแยกหมวด แล้วทำตารางของแต่ละหมวด
def build(rows, src):
    count = OrderedDict((c, {"pass": 0, "fail": 0, "partial": 0, "todo": 0}) for c in CATS)
    for r in rows:
        count.setdefault(r["category"], {"pass": 0, "fail": 0, "partial": 0, "todo": 0})
        count[r["category"]][result_key(r.get("result"))] += 1

    out = ["<!DOCTYPE html><html lang='th'><head><meta charset='utf-8'>",
           "<meta name='viewport' content='width=device-width, initial-scale=1'>",
           "<title>SmartCoaster: Test plan และผลทดสอบ (T09)</title><style>",
           "body{font-family:'Sarabun','Noto Sans Thai',system-ui,sans-serif;max-width:1200px;margin:28px auto;"
           "padding:0 16px;color:#1f2933;line-height:1.5}",
           "h1{font-size:26px;margin:0 0 4px}h2{font-size:20px;margin-top:34px;border-bottom:2px solid #2b7bb9;"
           "padding-bottom:4px}p{margin:6px 0}.muted{color:#66788a;font-size:13px}",
           "table{border-collapse:collapse;width:100%;margin:10px 0;font-size:13.5px}",
           "th,td{border:1px solid #d5dde5;padding:6px 8px;text-align:left;vertical-align:top}",
           "th{background:#eef4f9;position:sticky;top:0}td.id{white-space:nowrap;font-weight:600}",
           ".b{display:inline-block;padding:1px 8px;border-radius:10px;font-weight:600;white-space:nowrap}",
           ".pass{background:#dcf5e3;color:#17663a}.fail{background:#fde2e1;color:#a4231d}",
           ".partial{background:#fff1cc;color:#8a5a00}.todo{background:#eceff2;color:#55626f}",
           ".sum td,.sum th{text-align:center}.sum td:first-child{text-align:left}",
           "col.c-case{width:15%}col.c-setup{width:15%}col.c-steps{width:22%}col.c-exp{width:24%}col.c-act{width:12%}col.c-ev{width:8%}",
           "@media print{th{position:static}body{margin:0;max-width:none}h2{break-after:avoid}tr{break-inside:avoid}}",
           "</style></head><body>",
           "<h1>SmartCoaster: Test plan และผลทดสอบ (T09)</h1>",
           f"<p class='muted'>ต้นฉบับ {html.escape(src)}<br>สร้างเมื่อ {datetime.now(TH):%Y-%m-%d %H:%M} (เวลาไทย) "
           "ด้วย tools/test_plan_report.py</p>",
           "<h2>สรุปผล</h2><table class='sum'><tr><th>หมวด</th><th>จำนวนกรณี</th><th>ผ่าน</th><th>ผ่านบางส่วน</th>"
           "<th>ไม่ผ่าน</th><th>ยังไม่ทดสอบ</th></tr>"]
    tot = {"n": 0, "pass": 0, "fail": 0, "partial": 0, "todo": 0}
    for c, k in count.items():
        n = sum(k.values())
        if not n:
            continue
        tot["n"] += n
        for x in ("pass", "fail", "partial", "todo"):
            tot[x] += k[x]
        out.append(f"<tr><td>{html.escape(CATS.get(c, c))}</td><td>{n}</td><td>{k['pass']}</td>"
                   f"<td>{k['partial']}</td><td>{k['fail']}</td><td>{k['todo']}</td></tr>")
    out.append(f"<tr><th>รวม</th><th>{tot['n']}</th><th>{tot['pass']}</th><th>{tot['partial']}</th>"
               f"<th>{tot['fail']}</th><th>{tot['todo']}</th></tr></table>")
    tested = tot["n"] - tot["todo"]
    if tested:
        out.append(f"<p>ทดสอบแล้ว {tested} จาก {tot['n']} กรณี ผ่าน {tot['pass']} กรณี "
                   f"({100 * tot['pass'] / tested:.0f} % ของที่ทดสอบแล้ว)</p>")
    else:
        out.append("<p>ยังไม่ได้กรอกผลทดสอบ</p>")
    out.append("<p class='muted'>เวลาในขั้นตอนอ้างอิง VIDEO_MODE 1 ตามที่ระบุในคอลัมน์ \"เตรียม\" "
               "(ไม่ดื่ม 1 นาที = ยกธง, ยกแก้วค้างได้ 30 วิ, อุ่นเครื่อง 30 วิ) ทดสอบเสร็จตั้งกลับเป็น 0</p>")

    # ตารางของแต่ละหมวด (ข้ามหมวดที่ไม่มีกรณี)
    for c in count:
        rs = [r for r in rows if r["category"] == c]
        if not rs:
            continue
        out.append(f"<h2>{html.escape(CATS.get(c, c))}</h2>")
        out.append("<table><colgroup><col><col class='c-case'><col class='c-setup'><col class='c-steps'>"
                   "<col class='c-exp'><col class='c-act'><col><col class='c-ev'></colgroup>"
                   "<tr><th>ID</th><th>กรณี</th><th>เตรียม</th><th>ขั้นตอน</th><th>ผลที่คาด</th>"
                   "<th>ผลจริง</th><th>ผ่านไหม</th><th>หลักฐาน / ผู้ทดสอบ</th></tr>")
        # แถวละ 1 กรณี พร้อมป้ายผล และรวมหลักฐาน / ผู้ทดสอบ / หมายเหตุไว้คอลัมน์สุดท้าย
        for r in rs:
            k = result_key(r.get("result"))
            extra = "<br>".join(x for x in (cell(r.get("evidence")), cell(r.get("tester_date")), cell(r.get("note"))) if x)
            out.append(f"<tr><td class='id'>{cell(r['id'])}</td><td>{cell(r.get('case'))}</td>"
                       f"<td>{cell(r.get('setup'))}</td><td>{cell(r.get('steps'))}</td>"
                       f"<td>{cell(r.get('expected'))}</td><td>{cell(r.get('actual'))}</td>"
                       f"<td><span class='b {k}'>{LABEL[k]}</span></td><td>{extra}</td></tr>")
        out.append("</table>")
    out.append("</body></html>")
    return "\n".join(out), tot


# อ่าน CSV แล้วเขียน HTML พร้อมพิมพ์สรุปจำนวนผ่าน/ไม่ผ่าน
def main():
    ap = argparse.ArgumentParser(description="แปลง test plan CSV เป็น HTML (T09)")
    ap.add_argument("csv", nargs="?", default="tests/plan/t09_test_plan.csv")
    ap.add_argument("-o", "--out", default="docs/test-plan-t09.html")
    a = ap.parse_args()
    rows = read_rows(a.csv)
    page, tot = build(rows, a.csv)
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(page)
    print(f"{len(rows)} กรณี ผ่าน {tot['pass']} ไม่ผ่าน {tot['fail']} บางส่วน {tot['partial']} "
          f"ยังไม่ทดสอบ {tot['todo']} → {a.out}")


# รันเมื่อเรียกไฟล์นี้โดยตรง
if __name__ == "__main__":
    main()
