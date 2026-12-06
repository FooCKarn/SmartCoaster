#!/usr/bin/env python3
"""
เติมช่วงข้อมูลที่หาย (missing value) ใน /readings เพื่อใช้เทรน AI

    python tools/impute_gaps.py export.json \
        --from 2026-12-05T19:10+07:00 --to 2026-12-06T19:14+07:00 \
        --out-json ai/data/readings_imputed.json --out-csv ai/data/longrun_imputed.csv

- อ่าน Firebase export (Realtime Database → ⋮ → Export JSON)
- หา gap ที่แถวจริงของโหนดห่างกันเกิน --min-gap วินาที (ค่าเริ่มต้น 120 s)
- สร้างแถวเติมทุก --step วินาที (ค่าเริ่มต้น 30 s ให้น้ำหนักน้อยกว่าแถวจริงที่มาทุก 5 s)
- ไม่แตะ /readings เดิม ผลที่เติมอยู่ใน readings_imputed แยกต่างหาก

วิธีเติม ai_x (ลำดับเดียวกับ FEATURES ใน ai/train.py)
  anchor ซ้าย = แถวจริงสุดท้ายก่อน gap
  anchor ขวา  = แถวจริงแรกหลัง gap ที่ผ่านไปแล้ว --warmup วินาที (แถวแรกหลังบูตเป็นค่า warm-up ไม่ใช่ค่าจริง)
  mins_since_drink : ต่อจาก anchor ซ้าย + เวลาที่ผ่านไป (ตัดที่ 240) = สมมติว่าไม่มีการดื่มใน gap
                     (ตรงกับข้อมูลจริง: ml_today ก่อนและหลัง gap เท่ากัน)
  ml_last_hour     : เท่ากับ anchor ซ้าย จนครบ 60 นาทีหลังการดื่มครั้งล่าสุด แล้วเป็น 0
  ml_today         : เท่ากับ anchor ซ้าย (เป็น 0 ถ้าข้ามเที่ยงคืน)
  room_t, room_rh, sound_p2p : linear interpolation ตามเวลา
  present          : ใช้ค่าของ anchor ที่ใกล้กว่า
"""
import argparse
import csv
import json
import sys
from datetime import datetime, timedelta, timezone

# ชื่อ feature ของ ai_x (ลำดับเดียวกับ gateway) และเขตเวลาไทย
FEATURES = ["mins_since_drink", "ml_last_hour", "ml_today", "room_t", "room_rh", "present", "sound_p2p"]
BKK = timezone(timedelta(hours=7))


# แปลงเวลาจาก command line (ms หรือ ISO) เป็น ms; ไม่ใส่ = None
def to_ms(s):
    if s is None:
        return None
    if s.isdigit():
        return int(s)
    return int(datetime.fromisoformat(s).timestamp() * 1000)


# ดึง readings จริงของ node ที่มี ai_x ครบ (ตัดข้อมูล demo / sim ออก) เรียงตามเวลา
def real_rows(db, node_id):
    rows = [r for r in (db.get("readings") or {}).values()
            if isinstance(r, dict) and r.get("ts") and r.get("node_id", 1) == node_id
            and isinstance(r.get("ai_x"), list) and len(r["ai_x"]) == len(FEATURES)
            and not r.get("demo") and not r.get("sim")]
    rows.sort(key=lambda r: r["ts"])
    return rows


# หาช่วงที่ข้อมูลขาดนานกว่า min_gap_ms ภายในช่วงเวลา t0..t1 (คืนตำแหน่งแถวหลังช่องว่าง)
def find_gaps(rows, t0, t1, min_gap_ms):
    out = []
    for i in range(1, len(rows)):
        a, b = rows[i - 1], rows[i]
        if b["ts"] - a["ts"] > min_gap_ms and a["ts"] >= t0 and b["ts"] <= t1:
            out.append(i)
    return out


# เลือกแถวฝั่งขวาของช่องว่างที่ผ่านช่วง warmup แล้ว (ค่าหลังบูตใหม่ๆ ยังไม่นิ่ง)
def right_anchor(rows, i, warmup_ms):
    b0 = rows[i]["ts"]
    for r in rows[i:]:
        if r["ts"] >= b0 + warmup_ms:
            return r
    return rows[i]


# สร้างแถวเติมทุก step_ms ระหว่างแถว a กับ b
def impute_gap(a, b, step_ms, node_id):
    ta, tb = a["ts"], b["ts"]
    ax = [float(v) for v in a["ai_x"]]
    bx = [float(v) for v in b["ai_x"]]
    # เวลาดื่มครั้งล่าสุดคำนวณย้อนจาก mins_since_drink ของแถว a
    last_drink = ta - ax[0] * 60000
    day_a = datetime.fromtimestamp(ta / 1000, BKK).date()
    out = []
    t = ta + step_ms
    while t < b_first_real_ts(b, tb):
        # f = สัดส่วนเวลาในช่องว่าง (0..1) ใช้ประมาณค่าเชิงเส้น
        f = (t - ta) / (tb - ta)
        lin = lambda k: round(ax[k] + (bx[k] - ax[k]) * f, 3)
        same_day = datetime.fromtimestamp(t / 1000, BKK).date() == day_a
        # feature: นาทีตั้งแต่ดื่มนับต่อ, ml ชั่วโมงล่าสุด/วันนี้ใช้ค่าเดิม (ข้ามวันเป็น 0), อุณหภูมิ/ความชื้น/เสียงประมาณเชิงเส้น, มีคนใช้ค่าฝั่งที่ใกล้กว่า
        x = [
            round(min(240.0, ax[0] + (t - ta) / 60000), 3),
            ax[1] if t < last_drink + 3600000 else 0.0,
            ax[2] if same_day else 0.0,
            lin(3), lin(4),
            ax[5] if f < 0.5 else bx[5],
            round(lin(6)),
        ]
        # เก็บแถวพร้อมระบุว่าเป็นค่าเติมและมาจากช่องว่างไหน
        out.append({"ts": int(t), "node_id": node_id, "impute_method": "linear+carry",
                    "gap_from": int(ta), "gap_to": int(tb), "ai_x": x,
                    "room_t": x[3], "room_rh": x[4], "present": bool(x[5]), "sound_p2p": x[6],
                    "mins_since_drink": x[0], "ml_today": x[2]})
        t += step_ms
    return out


def b_first_real_ts(b, tb):
    # หยุดเติมที่แถวจริงแรกหลัง gap (ไม่ใช่ anchor ขวาที่เลื่อนไปหลัง warm-up)
    return b.get("_gap_end", tb)


# ตัวเลือก: ไฟล์ export, ช่วงเวลา, node, ช่องว่างขั้นต่ำ / ระยะเติม / warmup (วินาที), ไฟล์ผลลัพธ์
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("export")
    ap.add_argument("--from", dest="t0")
    ap.add_argument("--to", dest="t1")
    ap.add_argument("--node", type=int, default=1)
    ap.add_argument("--min-gap", type=float, default=120)
    ap.add_argument("--step", type=float, default=30)
    ap.add_argument("--warmup", type=float, default=60)
    ap.add_argument("--out-json", default="ai/data/readings_imputed.json")
    ap.add_argument("--out-csv", default="ai/data/longrun_imputed.csv")
    a = ap.parse_args()

    # อ่าน export จาก Firebase แล้วกำหนดช่วงเวลา (ไม่ระบุ = ทั้งหมด)
    with open(a.export, encoding="utf-8") as f:
        db = json.load(f)
    rows = real_rows(db, a.node)
    if not rows:
        sys.exit("ไม่พบ readings ที่มี ai_x")
    t0 = to_ms(a.t0) or rows[0]["ts"]
    t1 = to_ms(a.t1) or rows[-1]["ts"]

    # เติมทุกช่องว่างที่เจอ แล้วพิมพ์ว่าเติมช่วงไหนไปกี่แถว
    imputed = {}
    for i in find_gaps(rows, t0, t1, a.min_gap * 1000):
        left = rows[i - 1]
        right = dict(right_anchor(rows, i, a.warmup * 1000))
        right["_gap_end"] = rows[i]["ts"]
        fill = impute_gap(left, right, int(a.step * 1000), a.node)
        for r in fill:
            imputed[f'{r["ts"]}-{a.node}-imp'] = r
        fmt = lambda ms: datetime.fromtimestamp(ms / 1000, BKK).strftime("%d/%m %H:%M:%S")
        print(f"gap {fmt(left['ts'])} → {fmt(rows[i]['ts'])} ({(rows[i]['ts'] - left['ts']) / 60000:.1f} นาที): เติม {len(fill)} แถว")

    # บันทึกแถวเติมเป็น JSON (ไว้อัปขึ้น Firebase /readings_imputed)
    with open(a.out_json, "w", encoding="utf-8") as f:
        json.dump({"readings_imputed": imputed}, f, ensure_ascii=False)

    # รวมแถวจริงกับแถวเติม เรียงตามเวลา แล้วเขียน CSV สำหรับเทรน/ทำกราฟ
    window = [r for r in rows if t0 <= r["ts"] <= t1]
    allrows = [(r["ts"], 0, r["ai_x"]) for r in window] + [(r["ts"], 1, r["ai_x"]) for r in imputed.values()]
    allrows.sort()
    with open(a.out_csv, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["ts", "time_bkk"] + FEATURES)
        for ts, imp, x in allrows:
            w.writerow([ts, datetime.fromtimestamp(ts / 1000, BKK).strftime("%Y-%m-%d %H:%M:%S")]
                       + [round(float(v), 3) for v in x])
    print(f"จริง {len(window)} แถว + เติม {len(imputed)} แถว → {a.out_csv}, {a.out_json}")


# รันเมื่อเรียกไฟล์นี้โดยตรง
if __name__ == "__main__":
    main()
