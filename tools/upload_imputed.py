#!/usr/bin/env python3
"""
อัปโหลดแถวที่เติมจาก tools/impute_gaps.py เข้า /readings ใน Firebase ให้ข้อมูลต่อเนื่อง

    python tools/upload_imputed.py ai/data/readings_imputed.json --dry-run   # ดูก่อนว่าจะเขียนกี่แถว
    python tools/upload_imputed.py ai/data/readings_imputed.json             # เขียนจริง
    python tools/upload_imputed.py ai/data/readings_imputed.json --undo      # ลบแถวที่เคยอัปโหลดออก

- อ่าน DB_URL / FB_API_KEY / FB_EMAIL / FB_PASSWORD / DB_AUTH จาก gateway/secrets.h
- ใช้ PATCH ที่ราก ทีละ --batch แถว → เพิ่มเฉพาะ key ใหม่ ไม่ทับ /readings เดิม
- key เป็น <ts>-<node>-imp เรียงตามเวลาเหมือนแถวจริง และยังมี impute_method / gap_from / gap_to ให้แยกออกได้
"""
import argparse
import json
import re
import sys
import urllib.parse
import urllib.request
from pathlib import Path

# อ่าน DB_URL และข้อมูลล็อกอินจาก gateway/secrets.h
SECRETS = Path(__file__).resolve().parent.parent / "gateway" / "secrets.h"


def define(src, name):
    m = re.search(r'#define\s+%s\s+"([^"]*)"' % name, src)
    return m.group(1) if m else ""


# ส่งคำขอ HTTP แบบ JSON ไปที่ Firebase แล้วคืนผลเป็น object
def http(method, url, body=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(url, data=data, method=method, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=60) as f:
        return json.loads(f.read() or b"null")


def auth_param(src):
    # ล็อกอินแบบเดียวกับ gateway (email/password) ถ้ามี ไม่งั้นใช้ DB_AUTH ถ้ามี
    key, email, pw = define(src, "FB_API_KEY"), define(src, "FB_EMAIL"), define(src, "FB_PASSWORD")
    if key and email:
        r = http("POST", f"https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key={key}",
                 {"email": email, "password": pw, "returnSecureToken": True})
        return r["idToken"]
    return define(src, "DB_AUTH")


# ตัวเลือก: ไฟล์ JSON, ขนาด batch, --dry-run (ดูอย่างเดียว), --undo (ลบที่เคยอัป)
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("imputed_json")
    ap.add_argument("--batch", type=int, default=500)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--undo", action="store_true")
    a = ap.parse_args()

    # อ่านแถวที่เติมแล้วพิมพ์สรุปช่วงเวลา
    rows = json.load(open(a.imputed_json, encoding="utf-8")).get("readings_imputed") or {}
    if not rows:
        sys.exit("ไม่มีแถวใน readings_imputed")
    ts = sorted(r["ts"] for r in rows.values())
    print(f"{len(rows)} แถว ts {ts[0]} → {ts[-1]} ({'ลบ' if a.undo else 'เขียน'} ที่ /readings)")
    if a.dry_run:
        return

    # สร้าง URL ของฐานข้อมูล (แนบ token ถ้ามี)
    src = SECRETS.read_text(encoding="utf-8")
    base = define(src, "DB_URL").rstrip("/")
    tok = auth_param(src)
    url = f"{base}/.json" + (f"?auth={urllib.parse.quote(tok)}" if tok else "")

    # ส่ง PATCH ทีละ batch (--undo ส่ง null เพื่อลบ)
    items = sorted(rows.items())
    for i in range(0, len(items), a.batch):
        body = {f"readings/{k}": (None if a.undo else v) for k, v in items[i:i + a.batch]}
        http("PATCH", url, body)
        print(f"  {min(i + a.batch, len(items))}/{len(items)}")
    print("เสร็จ")


# รันเมื่อเรียกไฟล์นี้โดยตรง
if __name__ == "__main__":
    main()
