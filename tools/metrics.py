#!/usr/bin/env python3
"""T08: วัด metrics ของ SmartCoaster แล้วสรุปเป็นตาราง mean / min / max

ข้อมูลระบบ (จาก Firebase export)
  1. Packet delivery rate (PDR)  จาก seq ของ node แยกตามรอบบูต (boot_id)
  2. Uptime                       สัดส่วนนาทีที่มีข้อมูลจาก node + จำนวนครั้งที่ node / gateway รีบูต
  3. Latency node → cloud         srv_ts (เวลาที่ Firebase บันทึก) - ts (เวลาที่ node วัด)

ข้อมูลที่ทีมวัดเอง (CSV, ไม่ใส่ก็ได้)
  4. ความแม่นของ load cell เทียบตาชั่งครัว         --loadcell tools/templates/loadcell_accuracy.csv
  5. ความแม่นการตรวจจับการดื่ม (ดื่มจริง 20 ครั้ง)   --drinks   tools/templates/drink_detection.csv

วิธีใช้
  Firebase console → Realtime Database → ⋮ → Export JSON  (ได้ไฟล์ เช่น smartcoaster-export.json)
  python tools/metrics.py --firebase smartcoaster-export.json
  python tools/metrics.py --firebase smartcoaster-export.json --loadcell lc.csv --drinks dr.csv --html metrics.html
  python tools/metrics.py --firebase export.json --since "2026-12-05 14:00" --until "2026-12-06 14:00"   (เฉพาะรอบรัน 24 ชม.)

ใช้แค่ไลบรารีมาตรฐานของ Python 3.8+ ไม่ต้องลงอะไรเพิ่ม
"""
import argparse
import csv
import html
import json
import math
import statistics
import sys
from collections import defaultdict
from datetime import datetime, timedelta, timezone

TH = timezone(timedelta(hours=7))   # เวลาไทย ใช้แบ่งวัน
SEND_EVERY_S = 5                    # node ส่งทุก 5 วินาที (SEND_EVERY_MS ใน node.ino)
LIVE_AGE_MS = 15000                 # ค่าที่ node วัดมาไม่เกิน 15 วิ = ค่าสด (เหมือน up.latest ใน gateway)
LIVE_UPLOAD_MS = 30000              # gateway ส่งขึ้นภายใน 30 วิ = ส่งตรง ไม่ได้ค้างใน flash ตอนเน็ตล่ม
MIN_SEGMENT_PKTS = 12               # รอบบูตที่ส่งไม่ถึง 1 นาที ไม่เอามาคิด mean/min/max ของ PDR (สั้นเกิน)
GAP_S = 60                          # ไม่มีข้อมูลนานกว่านี้ = นับเป็นช่วงที่ระบบไม่ทำงาน


# ---------------------------------------------------------------- สถิติ
def summary(values):
    """คืน dict n / mean / min / max / median / p95 (None ถ้าไม่มีข้อมูล)"""
    v = sorted(x for x in values if x is not None and not math.isnan(x))
    if not v:
        return None
    p95 = v[min(len(v) - 1, max(0, math.ceil(0.95 * len(v)) - 1))]
    return {"n": len(v), "mean": statistics.fmean(v), "min": v[0], "max": v[-1],
            "median": statistics.median(v), "p95": p95}


# จัดรูปตัวเลขให้มีจุลภาคและทศนิยมตามกำหนด (ไม่มีค่า = "–")
def fmt(x, nd=1, unit=""):
    if x is None:
        return "–"
    if isinstance(x, float) and math.isnan(x):
        return "–"
    s = f"{x:,.{nd}f}" if isinstance(x, float) else f"{x:,}"
    return s + unit


# แปลง ms เป็นวันที่ (เวลาไทย)
def day_of(ms):
    return datetime.fromtimestamp(ms / 1000, TH).strftime("%Y-%m-%d")


# แปลง ms เป็นวันที่และเวลา (เวลาไทย)
def clock(ms):
    return datetime.fromtimestamp(ms / 1000, TH).strftime("%Y-%m-%d %H:%M:%S")


# ---------------------------------------------------------------- อ่าน export
def num(v):
    try:
        f = float(v)
        return None if math.isnan(f) else f
    except (TypeError, ValueError):
        return None


def load_readings(path, since=None, until=None, node=None, no_demo=False, include_sim=False):
    with open(path, encoding="utf-8") as f:
        db = json.load(f)
    raw = db.get("readings") or {}
    if isinstance(raw, list):                      # export ที่ key เป็นเลขเรียงอาจออกมาเป็น list
        raw = {str(i): r for i, r in enumerate(raw) if r}
    out = []
    for key, r in raw.items():
        if not isinstance(r, dict):
            continue
        ts = num(r.get("ts"))
        seq = num(r.get("seq"))
        if ts is None or seq is None:
            continue
        if no_demo and r.get("demo"):
            continue
        if r.get("sim") and not include_sim:           # node จำลองใน gateway (multi-node) ไม่ใช่ข้อมูลจริง
            continue
        nid = int(num(r.get("node_id")) or 0)
        if node is not None and nid != node:
            continue
        if since and ts < since:
            continue
        if until and ts >= until:
            continue
        out.append({
            "key": key, "ts": ts, "seq": int(seq), "node": nid,
            "boot": r.get("boot_id"),                    # gateway เวอร์ชัน T08 ขึ้นไปถึงจะมี
            "age": num(r.get("age_ms")) or 0.0,
            "srv": num(r.get("srv_ts")),                 # gateway เวอร์ชัน T08 ขึ้นไปถึงจะมี
            "gw_up": num(r.get("gw_up_s")),
            "retried": num(r.get("pkts_retried")),
            "demo": bool(r.get("demo")),
        })
    out.sort(key=lambda r: (r["node"], r["ts"], r["seq"]))
    return out, db


def segments(readings):
    """แบ่งข้อมูลของแต่ละ node เป็นรอบบูต: ใช้ boot_id ถ้ามี ไม่มีก็ตัดตอน seq ลดลง (node รีสตาร์ต seq เริ่ม 1 ใหม่)"""
    segs = defaultdict(list)
    by_node = defaultdict(list)
    for r in readings:
        by_node[r["node"]].append(r)
    for nid, rs in by_node.items():
        with_boot = [r for r in rs if r["boot"] is not None]
        without = sorted((r for r in rs if r["boot"] is None), key=lambda r: r["ts"])
        for r in with_boot:
            segs[(nid, f"boot {r['boot']}")].append(r)
        part, prev = 0, None
        for r in without:
            if prev is not None and r["seq"] < prev - 5:   # seq ย้อนกลับ = บูตใหม่ (เผื่อสลับลำดับเล็กน้อย)
                part += 1
                prev = r["seq"]
            else:
                prev = r["seq"] if prev is None else max(prev, r["seq"])
            segs[(nid, f"seq-run {part + 1}")].append(r)
    return segs


# ---------------------------------------------------------------- 1. PDR
def pdr_metric(readings):
    rows = []
    for (nid, name), rs in sorted(segments(readings).items(), key=lambda kv: min(r["ts"] for r in kv[1])):
        seqs = [r["seq"] for r in rs]
        uniq = set(seqs)
        lo, hi = min(uniq), max(uniq)
        expected = hi - lo + 1
        retried = max((r["retried"] or 0) for r in rs)
        rows.append({
            "node": nid, "segment": name, "start": min(r["ts"] for r in rs), "end": max(r["ts"] for r in rs),
            "seq_from": lo, "seq_to": hi, "expected": expected, "received": len(uniq),
            "lost": expected - len(uniq), "dups": len(seqs) - len(uniq),
            "pdr": 100.0 * len(uniq) / expected, "retried": int(retried),
        })
    tot_exp = sum(r["expected"] for r in rows)
    tot_rcv = sum(r["received"] for r in rows)
    long_rows = [r for r in rows if r["expected"] >= MIN_SEGMENT_PKTS]
    by_day = defaultdict(lambda: [0, 0])
    for r in rows:   # แบ่งตามวันของจุดเริ่มรอบบูต (รอบที่ข้ามวันนับไว้วันแรก)
        d = by_day[day_of(r["start"])]
        d[0] += r["expected"]; d[1] += r["received"]
    days = [{"day": k, "expected": v[0], "received": v[1], "pdr": 100.0 * v[1] / v[0]} for k, v in sorted(by_day.items())]
    return {
        "rows": rows, "overall": 100.0 * tot_rcv / tot_exp if tot_exp else None,
        "expected": tot_exp, "received": tot_rcv,
        "per_segment": summary([r["pdr"] for r in long_rows]),
        "per_day": summary([d["pdr"] for d in days]), "days": days,
        "first_try": (100.0 * (tot_rcv - sum(r["retried"] for r in rows)) / tot_rcv) if tot_rcv else None,
    }


# ---------------------------------------------------------------- 2. Uptime
def uptime_metric(readings, run_gap_min):
    """แบ่งข้อมูลเป็น "รอบทดสอบ" (ช่องว่างเกิน run_gap_min นาที = ปิดระบบ/ไม่ได้ทดสอบ ไม่นับเป็น downtime)
    ในแต่ละรอบ Uptime = นาทีที่มีข้อมูลจาก node อย่างน้อย 1 ค่า / นาทีทั้งหมดของรอบ"""
    by_node = defaultdict(list)
    for r in readings:
        by_node[r["node"]].append(r["ts"])
    runs = []
    for nid, tss in sorted(by_node.items()):
        tss = sorted(tss)
        cur = [tss[0]]
        groups = []
        for a, b in zip(tss, tss[1:]):
            if run_gap_min and b - a > run_gap_min * 60000:
                groups.append(cur); cur = []
            cur.append(b)
        groups.append(cur)
        for g in groups:
            minutes = {int(t // 60000) for t in g}
            total = int(g[-1] // 60000) - int(g[0] // 60000) + 1
            gaps = sorted(((a, b, (b - a) / 1000) for a, b in zip(g, g[1:]) if b - a > GAP_S * 1000),
                          key=lambda x: -x[2])
            runs.append({"node": nid, "first": g[0], "last": g[-1], "total_min": total, "up_min": len(minutes),
                         "uptime": 100.0 * len(minutes) / total, "gaps": gaps,
                         "downtime_s": sum(x[2] for x in gaps)})
    runs.sort(key=lambda r: r["first"])
    seg = segments(readings)
    node_reboots = {nid: max(0, sum(1 for (n, _) in seg if n == nid) - 1) for nid in by_node}
    gw = sorted((r["ts"], r["gw_up"]) for r in readings if r["gw_up"] is not None)
    gw_reboots = sum(1 for (_, a), (_, b) in zip(gw, gw[1:]) if b + 30 < a)   # gw_up_s ลดลง = รีบูต
    up = sum(r["up_min"] for r in runs)
    total = sum(r["total_min"] for r in runs)
    long_runs = [r for r in runs if r["total_min"] >= 10]
    return {"runs": runs, "overall": 100.0 * up / total if total else None, "up_min": up, "total_min": total,
            "per_run": summary([r["uptime"] for r in long_runs]),
            "node_reboots": node_reboots, "gw_reboots": gw_reboots if gw else None}


# ---------------------------------------------------------------- 3. Latency
def latency_metric(readings):
    live_total, live_gw, live_age, buffered = [], [], [], 0
    neg = 0
    per_day = defaultdict(list)
    have = 0
    for r in readings:
        if r["srv"] is None or r["srv"] == r["ts"]:      # ไม่มี srv_ts หรือ gateway ยังไม่ได้เวลา NTP (ts มาจาก server เหมือนกัน)
            continue
        have += 1
        total = r["srv"] - r["ts"]                       # node วัด → Firebase บันทึก
        gwc = total - r["age"]                           # gateway รับ → Firebase บันทึก
        if gwc < -2000:                                  # นาฬิกาเพี้ยนเกิน 2 วิ ทิ้ง
            neg += 1
            continue
        if r["age"] < LIVE_AGE_MS and gwc < LIVE_UPLOAD_MS:
            live_total.append(max(total, 0)); live_gw.append(max(gwc, 0)); live_age.append(r["age"])
            per_day[day_of(r["ts"])].append(max(total, 0))
        else:
            buffered += 1
    days = [{"day": d, **summary(v)} for d, v in sorted(per_day.items())]
    return {"with_srv": have, "total": summary(live_total), "gw_cloud": summary(live_gw),
            "node_gw": summary(live_age), "buffered": buffered, "skew_dropped": neg, "days": days,
            "per_day_mean": summary([d["mean"] for d in days])}


# ---------------------------------------------------------------- 4. Load cell (CSV ทีม)
def loadcell_metric(path):
    groups = defaultdict(list)
    skipped = 0
    with open(path, encoding="utf-8-sig", newline="") as f:
        for row in csv.DictReader(f):
            ref, got = num(row.get("ref_g")), num(row.get("coaster_g"))
            if ref is None or got is None:
                skipped += 1
                continue
            item = (row.get("item") or "").strip() or f"{ref:g} g"
            groups[(ref, item)].append(got)
    rows, errs, pcts = [], [], []
    for (ref, item), vals in sorted(groups.items()):
        e = [v - ref for v in vals]
        ae = [abs(x) for x in e]
        errs += ae
        if ref > 0:
            pcts += [100.0 * a / ref for a in ae]
        rows.append({"item": item, "ref": ref, "n": len(vals), "mean_meas": statistics.fmean(vals),
                     "min_meas": min(vals), "max_meas": max(vals), "bias": statistics.fmean(e),
                     "mae": statistics.fmean(ae), "max_err": max(ae),
                     "pct": (100.0 * statistics.fmean(ae) / ref) if ref > 0 else None,
                     "sd": statistics.stdev(vals) if len(vals) > 1 else 0.0})
    return {"rows": rows, "abs_err": summary(errs), "pct_err": summary(pcts), "skipped": skipped}


# ---------------------------------------------------------------- 5. ตรวจจับการดื่ม (CSV ทีม)
def yes(v):
    return str(v).strip().lower() in ("1", "y", "yes", "true", "ใช่", "จับได้", "✓")


def drink_metric(path):
    real = tp = fp = 0
    errs, signed, pct = [], [], []
    rows = []
    skipped = 0
    with open(path, encoding="utf-8-sig", newline="") as f:
        for row in csv.DictReader(f):
            actual = num(row.get("actual_ml"))
            det_raw = (row.get("detected") or "").strip()
            det_ml = num(row.get("detected_ml"))
            if actual is None and not det_raw:
                skipped += 1
                continue
            detected = yes(det_raw)
            if actual is None:                     # ไม่ได้ดื่มจริงแต่ระบบนับว่าดื่ม = false positive
                fp += detected
                rows.append({"trial": row.get("trial"), "actual": None, "detected": detected, "det_ml": det_ml, "err": None})
                continue
            real += 1
            err = None
            if detected:
                tp += 1
                if det_ml is not None:
                    err = det_ml - actual
                    errs.append(abs(err)); signed.append(err)
                    if actual > 0:
                        pct.append(100.0 * abs(err) / actual)
            rows.append({"trial": row.get("trial"), "actual": actual, "detected": detected, "det_ml": det_ml, "err": err})
    return {"rows": rows, "real": real, "tp": tp, "fp": fp,
            "recall": 100.0 * tp / real if real else None,
            "precision": 100.0 * tp / (tp + fp) if (tp + fp) else None,
            "abs_err": summary(errs), "bias": statistics.fmean(signed) if signed else None,
            "pct_err": summary(pct), "skipped": skipped}


# ---------------------------------------------------------------- แสดงผล
class Report:
    """เก็บหัวข้อ / ตาราง / หมายเหตุ แล้วพิมพ์ออกจอหรือเขียน HTML"""

    # เริ่มต้นด้วยรายการบล็อกว่าง
    def __init__(self):
        self.blocks = []

    # เพิ่มหัวข้อ
    def h(self, text):
        self.blocks.append(("h", text))

    # เพิ่มย่อหน้า
    def p(self, text):
        self.blocks.append(("p", text))

    # เพิ่มตาราง (หัวตาราง + แถว)
    def table(self, head, rows):
        self.blocks.append(("t", (head, rows)))

    # แปลงทุกบล็อกเป็นข้อความสำหรับพิมพ์ออกจอ (จัดคอลัมน์ให้ตรงกัน)
    def text(self):
        out = []
        for kind, v in self.blocks:
            if kind == "h":
                out += ["", "=" * 70, v, "=" * 70]
            elif kind == "p":
                out.append(v)
            else:
                head, rows = v
                # หาความกว้างของแต่ละคอลัมน์จากข้อความยาวสุด
                cells = [head] + [[str(c) for c in r] for r in rows]
                w = [max(len(r[i]) for r in cells) for i in range(len(head))]
                out.append("  ".join(c.ljust(w[i]) for i, c in enumerate(head)))
                out.append("  ".join("-" * w[i] for i in range(len(head))))
                for r in cells[1:]:
                    out.append("  ".join(c.ljust(w[i]) for i, c in enumerate(r)))
        return "\n".join(out)

    def html(self, title):
        parts = [f"<!DOCTYPE html><html lang='th'><head><meta charset='utf-8'><title>{html.escape(title)}</title>",
                 "<meta name='viewport' content='width=device-width, initial-scale=1'><style>",
                 "body{font-family:'Sarabun','Noto Sans Thai',system-ui,sans-serif;max-width:1000px;margin:32px auto;"
                 "padding:0 16px;color:#1f2933;line-height:1.55}h1{font-size:26px;margin-bottom:4px}"
                 "h2{font-size:19px;margin-top:34px;border-bottom:2px solid #2b7bb9;padding-bottom:4px}"
                 "table{border-collapse:collapse;width:100%;margin:10px 0 6px;font-size:14px}"
                 "th,td{border:1px solid #d5dde5;padding:5px 8px;text-align:left}th{background:#eef4f9}"
                 "tr:nth-child(even) td{background:#fafcfd}p{margin:6px 0}.muted{color:#66788a;font-size:13px}",
                 "</style></head><body>", f"<h1>{html.escape(title)}</h1>"]
        for kind, v in self.blocks:
            if kind == "h":
                parts.append(f"<h2>{html.escape(v)}</h2>")
            elif kind == "p":
                parts.append(f"<p>{html.escape(v)}</p>")
            else:
                head, rows = v
                parts.append("<table><tr>" + "".join(f"<th>{html.escape(str(c))}</th>" for c in head) + "</tr>")
                for r in rows:
                    parts.append("<tr>" + "".join(f"<td>{html.escape(str(c))}</td>" for c in r) + "</tr>")
                parts.append("</table>")
        parts.append(f"<p class='muted'>สร้างโดย tools/metrics.py เมื่อ {datetime.now(TH):%Y-%m-%d %H:%M} (เวลาไทย)</p>")
        parts.append("</body></html>")
        return "\n".join(parts)


# แถวสถิติ n / mean / min / max / median / p95 ของค่าหนึ่ง
def stat_row(name, s, unit, nd=1):
    if not s:
        return [name, "0", "–", "–", "–", "–", "–"]
    return [name, s["n"], fmt(s["mean"], nd, unit), fmt(s["min"], nd, unit), fmt(s["max"], nd, unit),
            fmt(s["median"], nd, unit), fmt(s["p95"], nd, unit)]


# หัวตารางสถิติที่ใช้ร่วมกัน
STAT_HEAD = ["ค่า", "n", "mean", "min", "max", "median", "p95"]


def build_report(a, readings):
    rep = Report()
    summary_rows = []   # ตารางสรุปท้ายรายงาน

    # บอกช่วงเวลาของข้อมูล และเตือนถ้ามีข้อมูลโหมดอัดคลิปปนอยู่
    if readings is not None:
        span = f"{clock(min(r['ts'] for r in readings))} ถึง {clock(max(r['ts'] for r in readings))}"
        demo = sum(r["demo"] for r in readings)
        rep.p(f"ข้อมูล: {a.firebase}  readings {len(readings):,} รายการ  ช่วง {span} (เวลาไทย)")
        if demo:
            rep.p(f"มีข้อมูลโหมดอัดคลิป (demo:true) {demo:,} รายการ ใส่ --no-demo ถ้าไม่ต้องการนับ")

        # 1. PDR
        pdr = pdr_metric(readings)
        rep.h("1. Packet delivery rate (PDR) จาก seq")
        rep.p("PDR = จำนวน seq ที่ไปถึง Firebase (ไม่นับซ้ำ) / จำนวน seq ที่ node ส่ง (seq สุดท้าย - seq แรก + 1) แยกตามรอบบูตของ node")
        rep.table(["node", "รอบ", "เริ่ม", "จบ", "seq", "ควรได้", "ได้", "หาย", "ซ้ำ", "ส่งซ้ำ (retry)", "PDR"],
                  [[r["node"], r["segment"], clock(r["start"]), clock(r["end"]), f"{r['seq_from']}–{r['seq_to']}",
                    f"{r['expected']:,}", f"{r['received']:,}", f"{r['lost']:,}", r["dups"], f"{r['retried']:,}",
                    fmt(r["pdr"], 2, " %")] for r in pdr["rows"]])
        rep.p(f"รวมทุกรอบ: ได้ {pdr['received']:,} จาก {pdr['expected']:,} แพ็กเก็ต  PDR = {fmt(pdr['overall'], 2, ' %')}")
        if pdr["first_try"] is not None:
            rep.p(f"ส่งถึงในครั้งแรกโดยไม่ต้อง retry (ประมาณจาก pkts_retried): {fmt(pdr['first_try'], 2, ' %')}")
        if len(pdr["days"]) > 1:
            rep.table(["วัน", "ควรได้", "ได้", "PDR"],
                      [[d["day"], f"{d['expected']:,}", f"{d['received']:,}", fmt(d["pdr"], 2, " %")] for d in pdr["days"]])
        rep.table(STAT_HEAD, [stat_row(f"PDR ต่อรอบบูต (≥ {MIN_SEGMENT_PKTS} แพ็กเก็ต)", pdr["per_segment"], " %", 2),
                              stat_row("PDR ต่อวัน", pdr["per_day"], " %", 2)])
        summary_rows.append(["Packet delivery rate", fmt(pdr["overall"], 2, " %"),
                             *(fmt(pdr["per_segment"][k], 2, " %") if pdr["per_segment"] else "–" for k in ("mean", "min", "max")),
                             f"{len(pdr['rows'])} รอบบูต"])

        # 2. Uptime
        up = uptime_metric(readings, a.run_gap)
        rep.h("2. Uptime")
        rep.p(f"Uptime = นาทีที่มีข้อมูลจาก node อย่างน้อย 1 ค่า / นาทีทั้งหมดของรอบทดสอบ  "
              f"ช่องว่างเกิน {GAP_S} วิ = ระบบหยุด  "
              + (f"ช่องว่างเกิน {a.run_gap:g} นาที = ปิดเครื่อง/จบรอบทดสอบ (ไม่นับ)" if a.run_gap
                 else "นับทั้งช่วงเป็นรอบเดียว (--run-gap 0)"))
        rep.table(["รอบ", "node", "เริ่ม", "จบ", "นาทีทั้งหมด", "นาทีที่มีข้อมูล", "Uptime", "ช่วงหยุด > 60 วิ", "รวมเวลาหยุด"],
                  [[i + 1, n["node"], clock(n["first"]), clock(n["last"]), f"{n['total_min']:,}", f"{n['up_min']:,}",
                    fmt(n["uptime"], 2, " %"), len(n["gaps"]), fmt(n["downtime_s"] / 60, 1, " นาที")]
                   for i, n in enumerate(up["runs"])])
        gaps = sorted(((g, i + 1) for i, n in enumerate(up["runs"]) for g in n["gaps"]), key=lambda x: -x[0][2])
        if gaps:
            rep.p("ช่วงที่หยุดนานที่สุด (สูงสุด 5 ช่วง)")
            rep.table(["รอบ", "ตั้งแต่", "ถึง", "นาน"],
                      [[i, clock(g[0]), clock(g[1]), fmt(g[2] / 60, 1, " นาที")] for g, i in gaps[:5]])
        rep.p(f"รวมทุกรอบ: มีข้อมูล {up['up_min']:,} จาก {up['total_min']:,} นาที  Uptime = {fmt(up['overall'], 2, ' %')}")
        rep.p("node รีบูต: " + ", ".join(f"node {k} {v} ครั้ง" for k, v in sorted(up["node_reboots"].items()))
              + " (นับจากจำนวนรอบบูตในข้อ 1)")
        rep.p("gateway รีบูต: " + ("ไม่มีข้อมูล gw_up_s (gateway ยังไม่ได้อัปเวอร์ชัน T08)" if up["gw_reboots"] is None
                                     else f"{up['gw_reboots']} ครั้ง (ดูจาก gw_up_s ที่ลดลง)"))
        rep.table(STAT_HEAD, [stat_row("Uptime ต่อรอบทดสอบ (≥ 10 นาที)", up["per_run"], " %", 2)])
        summary_rows.append(["Uptime", fmt(up["overall"], 2, " %"),
                             *(fmt(up["per_run"][k], 2, " %") if up["per_run"] else "–" for k in ("mean", "min", "max")),
                             f"{len(up['runs'])} รอบทดสอบ"])

        # 3. Latency
        lat = latency_metric(readings)
        rep.h("3. Latency node → gateway → Firebase")
        if not lat["with_srv"]:
            rep.p("ยังไม่มี srv_ts ในข้อมูล: อัปโหลด gateway เวอร์ชัน T08 แล้วเก็บข้อมูลใหม่ก่อน "
                  "(ระหว่างนี้ดูค่า [LAT] ใน Serial Monitor ของ gateway ได้ พิมพ์ s เพื่อดู mean/min/max)")
            summary_rows.append(["Latency node → cloud", "รอข้อมูล srv_ts", "–", "–", "–", ""])
        else:
            rep.p("node→gateway = age_ms (node วัดค่า → ส่งสำเร็จ)  "
                  "gateway→Firebase = srv_ts - ts - age_ms (รวมรอคิวใน gateway + HTTPS)  "
                  "รวม = srv_ts - ts")
            rep.p(f"นับเฉพาะค่าสดที่ส่งตรง {lat['total']['n'] if lat['total'] else 0:,} รายการ  "
                  f"ไม่นับค่าที่ค้างคิว/ค้างใน flash ตอนเน็ตล่ม {lat['buffered']:,} รายการ"
                  + (f"  ทิ้งเพราะนาฬิกาเพี้ยน {lat['skew_dropped']}" if lat["skew_dropped"] else ""))
            rep.table(STAT_HEAD, [stat_row("node → gateway", lat["node_gw"], " ms", 0),
                                  stat_row("gateway → Firebase", lat["gw_cloud"], " ms", 0),
                                  stat_row("รวม node → Firebase", lat["total"], " ms", 0)])
            if len(lat["days"]) > 1:
                rep.table(["วัน", "n", "mean", "min", "max", "p95"],
                          [[d["day"], d["n"], fmt(d["mean"], 0, " ms"), fmt(d["min"], 0, " ms"),
                            fmt(d["max"], 0, " ms"), fmt(d["p95"], 0, " ms")] for d in lat["days"]])
            rep.p("หมายเหตุ: ts มาจากนาฬิกา gateway (NTP) ส่วน srv_ts มาจากนาฬิกา Firebase คลาดกันได้หลักสิบ ms")
            t = lat["total"]
            summary_rows.append(["Latency node → cloud", fmt(t["median"], 0, " ms") + " (median)" if t else "–",
                                 *(fmt(t[k], 0, " ms") if t else "–" for k in ("mean", "min", "max")),
                                 f"{t['n']:,} แพ็กเก็ต" if t else ""])

    # 4. Load cell
    if a.loadcell:
        lc = loadcell_metric(a.loadcell)
        rep.h("4. ความแม่นของ load cell เทียบตาชั่งครัว")
        if not lc["rows"]:
            rep.p(f"ยังไม่มีข้อมูลใน {a.loadcell} (กรอก ref_g และ coaster_g)")
        else:
            rep.table(["ของที่ชั่ง", "ตาชั่งครัว", "n", "coaster mean", "min", "max", "SD", "bias", "|error| mean", "|error| max", "% error"],
                      [[r["item"], fmt(r["ref"], 1, " g"), r["n"], fmt(r["mean_meas"], 1, " g"), fmt(r["min_meas"], 1, " g"),
                        fmt(r["max_meas"], 1, " g"), fmt(r["sd"], 2, " g"), fmt(r["bias"], 1, " g"), fmt(r["mae"], 1, " g"),
                        fmt(r["max_err"], 1, " g"), fmt(r["pct"], 2, " %")] for r in lc["rows"]])
            rep.table(STAT_HEAD, [stat_row("|error| ทุกครั้ง", lc["abs_err"], " g", 1),
                                  stat_row("% error ทุกครั้ง", lc["pct_err"], " %", 2)])
            e = lc["abs_err"]
            summary_rows.append(["Load cell |error|", fmt(e["mean"], 1, " g") if e else "–",
                                 *(fmt(e[k], 1, " g") if e else "–" for k in ("mean", "min", "max")),
                                 f"{len(lc['rows'])} น้ำหนัก, {e['n'] if e else 0} ครั้ง"])
        if lc["skipped"]:
            rep.p(f"ข้ามแถวที่ยังไม่กรอก {lc['skipped']} แถว")

    # 5. Drink detection
    if a.drinks:
        dr = drink_metric(a.drinks)
        rep.h("5. ความแม่นการตรวจจับการดื่ม")
        if not dr["rows"]:
            rep.p(f"ยังไม่มีข้อมูลใน {a.drinks} (กรอก actual_ml, detected, detected_ml)")
        else:
            rep.table(["ครั้งที่", "ดื่มจริง", "จับได้", "ระบบบอก", "ต่างจริง"],
                      [[r["trial"], fmt(r["actual"], 0, " ml") if r["actual"] is not None else "ไม่ได้ดื่ม",
                        "ใช่" if r["detected"] else "ไม่", fmt(r["det_ml"], 0, " ml"),
                        fmt(r["err"], 0, " ml") if r["err"] is not None else "–"] for r in dr["rows"]])
            rep.p(f"ดื่มจริง {dr['real']} ครั้ง จับได้ {dr['tp']} ครั้ง  Detection rate = {fmt(dr['recall'], 1, ' %')}")
            rep.p(f"จับผิด (ไม่ได้ดื่มแต่นับ) {dr['fp']} ครั้ง  Precision = {fmt(dr['precision'], 1, ' %')}")
            if dr["bias"] is not None:
                rep.p(f"ปริมาณที่ระบบบอกเฉลี่ย{'มากกว่า' if dr['bias'] >= 0 else 'น้อยกว่า'}ของจริง {abs(dr['bias']):.1f} ml")
            rep.table(STAT_HEAD, [stat_row("|ml ต่างจริง|", dr["abs_err"], " ml", 1),
                                  stat_row("% ต่างจริง", dr["pct_err"], " %", 1)])
            e = dr["abs_err"]
            summary_rows.append(["Drink detection rate", fmt(dr["recall"], 1, " %"), "–", "–", "–",
                                 f"{dr['tp']}/{dr['real']} ครั้ง"])
            summary_rows.append(["Drink |ml error|", fmt(e["mean"], 1, " ml") if e else "–",
                                 *(fmt(e[k], 1, " ml") if e else "–" for k in ("mean", "min", "max")),
                                 f"{e['n'] if e else 0} ครั้ง"])
        if dr["skipped"]:
            rep.p(f"ข้ามแถวที่ยังไม่กรอก {dr['skipped']} แถว")

    # ตารางสรุปรวมท้ายรายงาน
    rep.h("สรุป metrics (ใส่ใน report)")
    rep.table(["Metric", "ค่ารวม", "mean", "min", "max", "จาก"], summary_rows)
    return rep


def parse_day(s, end=False):
    """รับ YYYY-MM-DD หรือ "YYYY-MM-DD HH:MM" (เวลาไทย)  --until แบบมีแต่วันที่ = ถึงสิ้นวันนั้น"""
    s = s.strip()
    for f in ("%Y-%m-%d %H:%M", "%Y-%m-%dT%H:%M"):
        try:
            return datetime.strptime(s, f).replace(tzinfo=TH).timestamp() * 1000
        except ValueError:
            pass
    d = datetime.strptime(s, "%Y-%m-%d").replace(tzinfo=TH)
    if end:
        d += timedelta(days=1)
    return d.timestamp() * 1000


# ตัวเลือก: ไฟล์ข้อมูล (Firebase / load cell / ดื่มจริง), ช่วงเวลา, node และไฟล์ HTML
def main():
    ap = argparse.ArgumentParser(description="T08: วัด metrics SmartCoaster (PDR, uptime, latency, load cell, การดื่ม)")
    ap.add_argument("--firebase", metavar="EXPORT_JSON", help="ไฟล์ Export JSON จาก Firebase RTDB")
    ap.add_argument("--loadcell", metavar="CSV", help="ผลชั่ง load cell เทียบตาชั่งครัว (tools/templates/loadcell_accuracy.csv)")
    ap.add_argument("--drinks", metavar="CSV", help="ผลทดลองดื่มจริง (tools/templates/drink_detection.csv)")
    ap.add_argument("--since", metavar="WHEN", help='นับตั้งแต่ YYYY-MM-DD หรือ "YYYY-MM-DD HH:MM" (เวลาไทย)')
    ap.add_argument("--until", metavar="WHEN", help='นับถึง YYYY-MM-DD (สิ้นวัน) หรือ "YYYY-MM-DD HH:MM" (เวลาไทย)')
    ap.add_argument("--run-gap", type=float, default=30, metavar="MIN",
                    help="ไม่มีข้อมูลนานกว่านี้ (นาที) = ปิดเครื่อง/คนละรอบทดสอบ ไม่นับเป็น downtime (ค่าเริ่ม 30, 0 = นับทั้งหมดเป็นรอบเดียว)")
    ap.add_argument("--node", type=int, help="นับเฉพาะ node_id นี้")
    ap.add_argument("--no-demo", action="store_true", help="ไม่นับข้อมูลโหมดอัดคลิป (demo:true)")
    ap.add_argument("--include-sim", action="store_true", help="นับข้อมูล node จำลอง (sim:true) ด้วย (ค่าเริ่มไม่นับ)")
    ap.add_argument("--html", metavar="OUT_HTML", help="เขียนรายงานเป็นไฟล์ HTML ด้วย")
    a = ap.parse_args()
    if not (a.firebase or a.loadcell or a.drinks):
        ap.error("ใส่อย่างน้อย 1 อย่าง: --firebase <export.json>, --loadcell <csv> หรือ --drinks <csv>")

    # โหลด readings จาก export ตามช่วงเวลาและตัวกรองที่เลือก
    readings = None
    if a.firebase:
        since = parse_day(a.since) if a.since else None
        until = parse_day(a.until, end=True) if a.until else None
        readings, _ = load_readings(a.firebase, since, until, a.node, a.no_demo, a.include_sim)
        if not readings:
            sys.exit("ไม่พบ readings ที่มี ts และ seq ในไฟล์ export (หรือช่วงวันที่ / node ที่เลือกไม่มีข้อมูล)")

    rep = build_report(a, readings)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")   # Windows console ให้แสดงภาษาไทยได้
    print(rep.text())
    if a.html:
        with open(a.html, "w", encoding="utf-8") as f:
            f.write(rep.html("SmartCoaster: ผลวัด metrics (T08)"))
        print(f"\nเขียนรายงาน HTML แล้ว: {a.html}")


# รันเมื่อเรียกไฟล์นี้โดยตรง
if __name__ == "__main__":
    main()
