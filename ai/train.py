#!/usr/bin/env python3
"""
ai/train.py — เทรนโมเดล AI ของ SmartCoaster แล้วเขียนไฟล์ gateway/ai_model.h

โมเดล = logistic regression (tabular) ทำนายว่า "ชั่วโมงถัดไปผู้ใช้จะดื่มน้ำไม่พอ" (ความเสี่ยง 0..1)
gateway ใช้ค่าความเสี่ยงนี้ตัดสินใจยกป้ายด้วยเซอร์โว + ส่ง LINE (closed loop)

ใช้แค่ numpy:  pip install numpy

วิธีใช้
  1) ยังไม่มีข้อมูลจริง:
       python ai/make_dataset.py                                   # สร้าง dataset ตามงานวิจัย (ai/data/)
       python ai/train.py --csv ai/data/office_hydration_v1.csv    # ← ค่าเริ่มต้นที่ใช้อยู่
     (แบบเก่า: python ai/train.py --synthetic จำลองง่าย ๆ 60 วัน)

  2) มีข้อมูลจริงแล้ว (หลังเปิดระบบเก็บข้อมูลหลายวัน):
       Firebase console → Realtime Database → ⋮ → Export JSON  (ได้ไฟล์ เช่น smartcoaster-export.json)
       python ai/train.py --firebase smartcoaster-export.json            # วัดผลอย่างเดียว (แบ่งตามวัน)
       python ai/train.py --firebase smartcoaster-export.json --write    # เขียน ai_model.h ด้วย
     ผลวัด 7 ธ.ค.: ข้อมูลจริงยังน้อยเกิน โมเดลไม่ชนะ baseline → ดู docs/ai-real-data-eval.md
     ถ้าข้อมูลจริงยังน้อย เติมข้อมูลจำลองผสมได้:
       python ai/train.py --firebase smartcoaster-export.json --mix-synthetic
       python ai/train.py --firebase smartcoaster-export.json --with-imputed export   # รวม /readings_imputed

  ผลลัพธ์ (accuracy / precision / recall / F1 + confusion matrix) พิมพ์ออกจอ ใช้ใส่ report หัวข้อ AI accuracy ได้
  แล้วคัดลอก gateway/ai_model.h ที่ได้ไปอัปโหลดลง gateway ใหม่

ลำดับ feature ต้องตรงกับ computeFeatures() ใน gateway/gateway.ino (gateway บันทึก ai_x ไว้ทุก reading)
"""
import argparse
import json
import math
import os
import sys

import numpy as np

FEATURES = [
    "mins_since_drink",  # นาทีตั้งแต่ดื่มครั้งล่าสุด (ตัดที่ 240)
    "ml_last_hour",      # ปริมาณที่ดื่มใน 60 นาทีที่ผ่านมา
    "ml_today",          # ปริมาณสะสมวันนี้
    "room_t",            # อุณหภูมิห้อง °C (DHT11)
    "room_rh",           # ความชื้น % (DHT11)
    "present",           # มีคนนั่งอยู่ (PIR หรือ ultrasonic < 80 cm) 0/1
    "sound_p2p",         # ระดับเสียงห้อง (KY-038, peak-to-peak ADC)
]
HORIZON_MIN = 60       # มองไปข้างหน้า 60 นาที
# ควรดื่มอย่างน้อยเท่านี้ใน 1 ชม.: EFSA แนะนำน้ำรวม 2.0 L (หญิง) / 2.5 L (ชาย) ต่อวัน ~70–80 % มาจากเครื่องดื่ม
# = 1.5–2.0 L ตลอด ~16 ชม. ที่ตื่น ≈ 95–125 ml/ชม. ใช้ 100 (ดู ai/data/SOURCES.md)
DEFAULT_NEED_ML = 100


def need_ml(room_t, base=DEFAULT_NEED_ML):
    """ปริมาณที่ควรดื่มใน 1 ชม. ห้องร้อนต้องดื่มมากขึ้น"""
    t = 26.0 if room_t is None or math.isnan(room_t) else room_t
    return base + 10.0 * max(0.0, t - 28.0)


# ---------------------------------------------------------------- data: synthetic
def simulate(days=60, seed=1):
    """จำลองพฤติกรรมการดื่มน้ำ 08:00–20:00 คืนค่า X, y, t (นาทีนับจากเริ่ม)"""
    rng = np.random.default_rng(seed)
    X, y, T = [], [], []
    for d in range(days):
        day_t = rng.uniform(25, 33)
        day_rh = rng.uniform(45, 80)
        minutes = 12 * 60
        present = np.zeros(minutes, bool)
        busy = np.zeros(minutes, bool)
        p, b = True, False
        for m in range(minutes):
            if p and rng.random() < 1 / 100: p = False      # ลุกไปไหน ~ทุก 100 นาที
            elif not p and rng.random() < 1 / 30: p = True  # ไป ~30 นาที
            if b and rng.random() < 1 / 80: b = False       # ช่วงยุ่ง/โฟกัสยาว ~80 นาที
            elif not b and rng.random() < 1 / 80: b = True
            present[m], busy[m] = p, b
        temp = day_t + 2 * np.sin(np.arange(minutes) / minutes * np.pi) + rng.normal(0, 0.3, minutes)
        rh = day_rh + rng.normal(0, 2, minutes)
        sound = np.where(busy, 380, 240) + rng.normal(0, 150, minutes)   # เสียงบอกความยุ่งได้แค่คร่าว ๆ

        drinks = np.zeros(minutes)
        since = 60.0
        for m in range(minutes):
            since += 1
            if present[m]:
                # ยิ่งไม่ได้ดื่มนาน ยิ่งลืม (นี่คือปัญหาที่ป้ายเตือนแก้), ยุ่ง/โฟกัส (ห้องเสียงดัง) ก็ลืม
                # ห้องร้อนดื่มบ่อยขึ้นเล็กน้อย
                h = ((1 / 12) * (0.35 if busy[m] else 1.0) * (1 + 0.04 * (temp[m] - 28))
                     * (0.25 + 0.75 * np.exp(-since / 45)))
                if rng.random() < h:
                    drinks[m] = rng.uniform(40, 120)
                    since = 0

        # ไล่ทีละนาที: จับเวลาตั้งแต่ดื่มครั้งล่าสุด และยอดสะสมวันนี้
        since = 120.0
        today = 0.0
        hist = []
        for m in range(minutes):
            if drinks[m] > 0:
                since = 0; today += drinks[m]; hist.append((m, drinks[m]))
            else:
                since += 1
            # เก็บตัวอย่างทุก 5 นาที (ข้ามช่วงท้ายที่ไม่มีข้อมูลอนาคตครบ 60 นาที)
            if m % 5 or m + HORIZON_MIN >= minutes:
                continue
            # feature: ยอดชั่วโมงที่ผ่านมา, มีคนในรอบ 5 นาทีไหม และค่าอื่นๆ ตามลำดับ FEATURES
            last_hour = sum(a for (tm, a) in hist if m - tm < 60)
            pres = 1.0 if present[max(0, m - 5):m + 1].any() else 0.0
            X.append([min(since, 240), last_hour, today, temp[m], rh[m], pres, max(sound[m], 0)])
            # label = 1 ถ้าชั่วโมงถัดไปดื่มน้อยกว่าที่ควร
            future = drinks[m + 1:m + 1 + HORIZON_MIN].sum()
            y.append(1.0 if future < need_ml(temp[m]) else 0.0)
            T.append(d * 1440 + m)
    return np.array(X, float), np.array(y, float), np.array(T, float)


# ---------------------------------------------------------------- data: Firebase export
# 7 ธ.ค.: สร้าง feature ใหม่จากค่าดิบใน reading แทน ai_x (ai_x ถูก gateway ตัดไว้ที่ mean ± 3 SD ของชุดเทรนเดิม
# เช่น room_rh ค้างที่ 71.7 ทั้งที่ห้องจริง 70–82 %) และคัดเฉพาะแถวที่ label เชื่อถือได้
TZ_MIN = 7 * 60          # เวลาไทย
DAY_START_H, DAY_END_H = 7, 22   # ตรงกับ QUIET_START_H / QUIET_END_H ของ gateway (นอกช่วงนี้ไม่ยกป้ายอยู่แล้ว)
MIN_COVER_MIN = 45       # ใน 60 นาทีข้างหน้าต้องมี reading อย่างน้อยเท่านี้ ไม่งั้น gateway ดับ → ไม่รู้ว่าดื่มไหม


def load_firebase(path, imputed_path=None, label="need60", since=None):
    """คืน X, y, T(นาที), D(วันที่ไทย 'YYYY-MM-DD') — 1 แถวต่อนาที เฉพาะ node 1, ไม่รวม demo/sim"""
    import datetime as dt
    with open(path, encoding="utf-8") as f:
        db = json.load(f)
    src = list((db.get("readings") or {}).values())
    if imputed_path:
        # แถวเติมจาก tools/impute_gaps.py (ไฟล์ .json) หรือ node /readings_imputed ใน export เดียวกัน (ใส่ "export")
        imp_db = db if imputed_path == "export" else json.load(open(imputed_path, encoding="utf-8"))
        imp = list((imp_db.get("readings_imputed") or {}).values())
        print(f"รวมแถวที่เติม (imputed) {len(imp)} แถว")
        src += imp
    by_min = {}
    for r in sorted((r for r in src if isinstance(r, dict) and r.get("ts") and not r.get("demo")
                     and not r.get("sim") and r.get("node_id", 1) == 1
                     # เวลาไม่แม่น (gateway ไม่ได้ NTP แล้วรีบูต) หรือเพิ่งบูตยังไม่ได้คืนยอดดื่มจาก flash (ml_today 0)
                     and not r.get("ts_unsync") and r.get("drink_state") != "pending"
                     and not (r.get("gw_up_s") is not None and r["gw_up_s"] < 60)), key=lambda r: r["ts"]):
        by_min[int(r["ts"] // 60000)] = r          # แถวสุดท้ายของแต่ละนาที
    drinks = sorted((float(v["ts"]), float(v.get("ml", 0)))
                    for v in (db.get("drinks") or {}).values()
                    if isinstance(v, dict) and v.get("ts") and not v.get("demo") and not v.get("sim"))
    if not by_min:
        sys.exit("ไม่พบ readings ในไฟล์ export (ต้องปิด VIDEO_MODE ตอนเก็บข้อมูล)")
    dts = np.array([d[0] for d in drinks]) if drinks else np.zeros(0)
    dml = np.array([d[1] for d in drinks]) if drinks else np.zeros(0)
    have = set(by_min)
    X, y, T, D = [], [], [], []
    for m in sorted(by_min):
        r = by_min[m]
        lm = m + TZ_MIN
        if not (DAY_START_H <= (lm % 1440) // 60 < DAY_END_H):
            continue
        day = dt.datetime.fromtimestamp(lm // 1440 * 86400, dt.timezone.utc).strftime("%Y-%m-%d")
        if since and day < since:
            continue
        if any(r.get(k) is None for k in ("room_t", "room_rh", "sound_p2p")):
            continue
        if sum((m + k) in have for k in range(1, HORIZON_MIN + 1)) < MIN_COVER_MIN:
            continue
        ax = r.get("ai_x") if isinstance(r.get("ai_x"), list) else []
        x = [min(float(r.get("mins_since_drink") or 0), 240.0),
             max(float(ax[1]) if len(ax) > 1 and ax[1] is not None else 0.0, 0.0),
             float(r.get("ml_today") or 0), float(r["room_t"]), float(r["room_rh"]),
             1.0 if r.get("present") else 0.0, max(float(r["sound_p2p"]), 0.0)]
        ts = float(r["ts"])
        if label == "nodrink30":   # 30 นาทีข้างหน้าไม่ได้ยกดื่มเลย
            y.append(0.0 if ((dts > ts) & (dts <= ts + 30 * 60000)).any() else 1.0)
        else:                      # need60 (เดิม): 60 นาทีข้างหน้าดื่มน้อยกว่า need_ml
            future = dml[(dts > ts) & (dts <= ts + HORIZON_MIN * 60000)].sum()
            y.append(1.0 if future < need_ml(x[3]) else 0.0)
        X.append(x); T.append(float(m)); D.append(day)
    print(f"Firebase: {len(X)} นาที (กลางวัน {DAY_START_H}–{DAY_END_H} น., มีข้อมูลอนาคต ≥ {MIN_COVER_MIN}/60 นาที), "
          f"drinks {len(drinks)} ครั้ง, label = {label}")
    for d in sorted(set(D)):
        idx = [i for i, v in enumerate(D) if v == d]
        print(f"  {d}: {len(idx)} แถว, 'เสี่ยง' {int(sum(y[i] for i in idx))}")
    return np.array(X, float), np.array(y, float), np.array(T, float), np.array(D)


# ---------------------------------------------------------------- data: CSV จาก ai/make_dataset.py
def load_csv(path):
    import csv
    X, y, T = [], [], []
    with open(path, encoding="utf-8") as f:
        for r in csv.DictReader(f):
            x = [float(r[n]) for n in FEATURES]
            X.append(x)
            y.append(1.0 if float(r["future_ml_60"]) < need_ml(x[3]) else 0.0)
            hh, mm = r["time"].split(":")
            # เรียงตามคน แล้ววัน แล้วเวลา → แบ่ง 80/20 = test เป็น "คนที่โมเดลไม่เคยเห็น"
            T.append(int(r["person"]) * 100000 + int(r["day"]) * 1440 + int(hh) * 60 + int(mm))
    print(f"CSV {path}: {len(X)} แถว")
    return np.array(X, float), np.array(y, float), np.array(T, float)


# ---------------------------------------------------------------- model
def fit_logreg(X, y, l2=1e-2, lr=0.2, epochs=3000, balance=False):
    """balance=True: ถ่วงน้ำหนักคลาสให้เท่ากัน (ข้อมูลจริง 'เสี่ยง' ~90 % ถ้าไม่ถ่วง โมเดลจะตอบ 'เสี่ยง' ตลอด)"""
    mean, std = X.mean(0), X.std(0)
    std[std < 1e-6] = 1.0
    Z = (X - mean) / std
    w = np.zeros(X.shape[1]); b = 0.0
    n = len(y); npos = y.sum()
    sw = np.where(y == 1, n / (2 * npos), n / (2 * (n - npos))) if balance and 0 < npos < n else np.ones(n)
    for _ in range(epochs):
        p = 1 / (1 + np.exp(-(Z @ w + b)))
        g = (p - y) * sw
        w -= lr * (Z.T @ g / n + l2 * w)
        b -= lr * g.mean()
    return mean, std, w, b


# คำนวณความน่าจะเป็นจากโมเดล: sigmoid(((X - mean) / std) · w + b)
def predict(model, X):
    mean, std, w, b = model
    return 1 / (1 + np.exp(-(((X - mean) / std) @ w + b)))


def confusion(y, yhat):
    yhat = np.asarray(yhat, bool)
    tp = int((yhat & (y == 1)).sum()); tn = int((~yhat & (y == 0)).sum())
    fp = int((yhat & (y == 0)).sum()); fn = int((~yhat & (y == 1)).sum())
    return tp, fp, fn, tn


def balanced_acc(y, yhat):
    tp, fp, fn, tn = confusion(y, yhat)
    return (tp / max(tp + fn, 1) + tn / max(tn + fp, 1)) / 2


# พิมพ์ accuracy / precision / recall / F1 / balanced accuracy และ confusion matrix
# (ทำนาย "เสี่ยง" เมื่อ p ≥ thr; ถ้าส่ง yhat ที่เป็น 0/1 มา thr=0.5 ก็ได้ผลเดียวกัน)
def report(name, y, p, thr=0.5):
    tp, fp, fn, tn = confusion(y, np.asarray(p) >= thr)
    acc = (tp + tn) / max(len(y), 1)
    prec = tp / max(tp + fp, 1); rec = tp / max(tp + fn, 1); spec = tn / max(tn + fp, 1)
    f1 = 2 * prec * rec / max(prec + rec, 1e-9)
    print(f"  {name:<34} acc={acc:.3f}  P={prec:.3f}  R={rec:.3f}  F1={f1:.3f}  bal.acc={(rec + spec) / 2:.3f}"
          f"  ยกป้าย={(tp + fp) / max(len(y), 1):.0%}   [TP={tp} FP={fp} FN={fn} TN={tn}]")
    return acc


def pick_threshold(y, p):
    """threshold ที่ balanced accuracy สูงสุด — ต้องเรียกกับข้อมูล train/validation เท่านั้น ห้ามใช้ชุด test"""
    best_t, best_s = 0.5, -1.0
    for t in np.round(np.arange(0.05, 0.951, 0.01), 2):
        s = balanced_acc(y, p >= t)
        if s > best_s + 1e-9:
            best_t, best_s = float(t), s
    return best_t, best_s


def load_header_model(path):
    """อ่านโมเดลที่ใช้อยู่ใน gateway/ai_model.h (ไว้เทียบเป็น baseline) + AI_P_UP จาก gateway.ino"""
    import re
    txt = open(path, encoding="utf-8").read()
    arr = lambda name: np.array([float(v) for v in re.search(name + r"\[AI_N_FEATURES\]\s*=\s*\{([^}]*)\}", txt)
                                 .group(1).replace("f", "").split(",")])
    b = float(re.search(r"AI_B\s*=\s*([-0-9.e]+)f", txt).group(1))
    up = 0.70
    ino = os.path.join(os.path.dirname(path), "gateway.ino")
    if os.path.exists(ino):
        m = re.search(r"AI_P_UP\s*=\s*([0-9.]+)f", open(ino, encoding="utf-8").read())
        if m: up = float(m.group(1))
    return (arr("AI_MEAN"), arr("AI_STD"), arr("AI_W"), b), up


def clamp_like_gateway(model, X):
    """computeFeaturesLocked() ตัด feature 1..6 ไว้ที่ mean ± 3 SD ของโมเดล"""
    mean, std = model[0], model[1]
    Xc = X.copy()
    Xc[:, 1:] = np.clip(X[:, 1:], (mean - 3 * std)[1:], (mean + 3 * std)[1:])
    return Xc


def eval_real(X, y, D, test_from, out_path, write, feats):
    """ข้อมูลจริง: แบ่งตามวัน (test = วันที่ ≥ test_from), เลือก threshold ด้วย leave-one-day-out บนวัน train เท่านั้น"""
    idx = [FEATURES.index(f) for f in feats]
    tr, te = D < test_from, D >= test_from
    if tr.sum() < 20 or te.sum() < 5:
        sys.exit(f"แบ่งไม่ได้: train {tr.sum()} / test {te.sum()} แถว (ลองเปลี่ยน --test-from)")
    Xtr, ytr, Dtr, Xte, yte = X[tr], y[tr], D[tr], X[te], y[te]
    print(f"\ntrain = {', '.join(sorted(set(Dtr)))} ({len(ytr)} แถว, 'ไม่เสี่ยง' {int((ytr == 0).sum())})")
    print(f"test  = {', '.join(sorted(set(D[te])))} ({len(yte)} แถว, 'ไม่เสี่ยง' {int((yte == 0).sum())})")
    print(f"feature: {', '.join(feats)}")
    # threshold: ทำนายแต่ละวัน train ด้วยโมเดลที่เทรนจากวัน train อื่น (out-of-fold) แล้วเลือกจากตรงนั้น
    oof = np.full(len(ytr), np.nan)
    for d in sorted(set(Dtr)):
        k = Dtr == d
        if (~k).sum() == 0 or len(set(ytr[~k])) < 2:
            continue
        oof[k] = predict(fit_logreg(Xtr[~k][:, idx], ytr[~k], epochs=1500, balance=True), Xtr[k][:, idx])
    ok = ~np.isnan(oof)
    thr, s = pick_threshold(ytr[ok], oof[ok]) if ok.any() else (0.5, float("nan"))
    print(f"threshold (เลือกจาก train แบบ leave-one-day-out) = {thr:.2f}  (balanced acc บน train = {s:.3f})")
    model = fit_logreg(Xtr[:, idx], ytr, epochs=1500, balance=True)
    print("\nผลบนชุด test (วันที่โมเดลไม่เคยเห็น):")
    acc = report("AI เทรนใหม่ (ข้อมูลจริง)", yte, predict(model, Xte[:, idx]), thr)
    hdr = os.path.normpath(out_path)
    if os.path.exists(hdr):
        old, up = load_header_model(hdr)
        report(f"AI ที่ใช้อยู่ (ai_model.h, p ≥ {up:.2f})", yte, predict(old, clamp_like_gateway(old, Xte)), up)
    report("กฎ: ไม่ดื่ม > 45 นาที", yte, (Xte[:, 0] > 45).astype(float))
    report("ยกป้ายตลอด (เสี่ยงเสมอ)", yte, np.ones(len(yte)))
    print("\nน้ำหนัก (หลัง standardize, + = เพิ่มความเสี่ยง):")
    for n, wi in sorted(zip(feats, model[2]), key=lambda t: -abs(t[1])):
        print(f"  {n:<18} {wi:+.3f}")
    if not write:
        print("\nไม่ได้เขียน ai_model.h (ข้อมูลจริงเขียนเฉพาะเมื่อใส่ --write และควรชนะ baseline บน test ก่อน)")
        return
    # ขยายกลับเป็น 7 feature ตามลำดับที่ gateway ใช้ (feature ที่ไม่ได้เลือก น้ำหนัก = 0)
    mean, std, w, b = model
    M, S, W = np.zeros(len(FEATURES)), np.ones(len(FEATURES)), np.zeros(len(FEATURES))
    M[:] = X.mean(0); S[:] = np.where(X.std(0) < 1e-6, 1, X.std(0))
    for j, i in enumerate(idx):
        M[i], S[i], W[i] = mean[j], std[j], w[j]
    write_header((M, S, W, b), hdr, f"firebase real data (train < {test_from})", len(ytr), acc)
    print(f"ตั้ง AI_P_UP ใน gateway.ino = {thr:.2f}")


def write_header(model, path, source, n_train, test_acc):
    mean, std, w, b = model
    def lit(v):  # "0f" ไม่ใช่ float literal ใน C ต้องเป็น "0.0f"
        t = f"{v:.6g}"
        return (t if any(c in t for c in ".en") else t + ".0") + "f"
    arr = lambda a: ", ".join(lit(v) for v in a)
    names = ", ".join(f'"{n}"' for n in FEATURES)
    src = f"""// gateway/ai_model.h — สร้างอัตโนมัติโดย ai/train.py (อย่าแก้มือ ให้รัน train.py ใหม่)
// โมเดล: logistic regression ทำนายความเสี่ยงว่า {HORIZON_MIN} นาทีข้างหน้าจะดื่มน้ำไม่พอ
// ข้อมูลที่ใช้เทรน: {source}  ({n_train} ตัวอย่าง, test accuracy = {test_acc:.3f})
#pragma once
#include <math.h>

// จำนวนและชื่อ feature ที่โมเดลใช้ (ลำดับต้องตรงกับตอนเทรน)
#define AI_N_FEATURES {len(FEATURES)}
static const char *const AI_FEATURE_NAMES[AI_N_FEATURES] = {{{names}}};
// ค่าเฉลี่ยและส่วนเบี่ยงเบนมาตรฐาน ใช้ปรับ feature ให้เป็นสเกลเดียวกัน (x - mean) / std
static const float AI_MEAN[AI_N_FEATURES] = {{{arr(mean)}}};
static const float AI_STD[AI_N_FEATURES]  = {{{arr(std)}}};
// น้ำหนักและ bias ของ logistic regression: p = sigmoid(Σ w·x + b)
static const float AI_W[AI_N_FEATURES]    = {{{arr(w)}}};
static const float AI_B = {lit(b)};
// ชื่อชุดข้อมูลที่ใช้เทรน
static const char *const AI_TRAINED_ON = "{source}";

// คืนค่าความเสี่ยง 0..1 (x ต้องเรียงตาม AI_FEATURE_NAMES)
static inline float aiPredict(const float *x) {{
  float z = AI_B;
  for (int i = 0; i < AI_N_FEATURES; i++) z += AI_W[i] * (x[i] - AI_MEAN[i]) / AI_STD[i];
  return 1.0f / (1.0f + expf(-z));
}}
"""
    with open(path, "w", encoding="utf-8") as f:
        f.write(src)
    print(f"\nเขียน {path} แล้ว → อัปโหลด gateway ใหม่")


# อ่านตัวเลือก: แหล่งข้อมูล (--csv / --firebase / --synthetic), จำนวนวัน, ไฟล์ปลายทาง
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--synthetic", action="store_true", help="ใช้ข้อมูลจำลอง")
    ap.add_argument("--firebase", metavar="EXPORT_JSON", help="ไฟล์ Export JSON จาก Firebase RTDB")
    ap.add_argument("--csv", metavar="CSV", help="dataset จาก ai/make_dataset.py เช่น ai/data/office_hydration_v1.csv")
    ap.add_argument("--with-imputed", metavar="JSON|export", help="รวมแถวที่เติมช่วงข้อมูลหาย (tools/impute_gaps.py) เข้าการเทรน")
    ap.add_argument("--mix-synthetic", action="store_true", help="ผสมข้อมูลจำลองเข้ากับข้อมูลจริง")
    ap.add_argument("--days", type=int, default=60, help="จำนวนวันที่จำลอง (default 60)")
    ap.add_argument("--label", choices=["need60", "nodrink30"], default="need60",
                    help="(ข้อมูลจริง) need60 = 60 นาทีหน้าดื่ม < need_ml (เดิม), nodrink30 = 30 นาทีหน้าไม่ดื่มเลย")
    ap.add_argument("--since", default="2026-12-04", help="(ข้อมูลจริง) ใช้เฉพาะวันที่ ≥ นี้ (เวลาไทย)")
    ap.add_argument("--test-from", default="2026-12-06", help="(ข้อมูลจริง) วันที่ ≥ นี้เป็นชุด test")
    ap.add_argument("--features", default=",".join(FEATURES), help="(ข้อมูลจริง) feature ที่ใช้ คั่นด้วย ,")
    ap.add_argument("--write", action="store_true", help="(ข้อมูลจริง) เขียน gateway/ai_model.h ด้วย")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "..", "gateway", "ai_model.h"))
    a = ap.parse_args()
    if not a.synthetic and not a.firebase and not a.csv:
        ap.error("เลือก --csv <dataset.csv>, --synthetic หรือ --firebase <export.json>")

    # ข้อมูลจริงล้วน: แบ่งตามวัน + class weight + เลือก threshold จาก train (ดู docs/ai-real-data-eval.md)
    if a.firebase and not a.csv and not a.synthetic and not a.mix_synthetic:
        X, y, T, D = load_firebase(a.firebase, a.with_imputed, a.label, a.since)
        eval_real(X, y, D, a.test_from, a.out, a.write, [f.strip() for f in a.features.split(",")])
        return

    # รวมข้อมูลจากทุกแหล่งที่เลือกเป็นชุดเดียว
    parts, source = [], []
    if a.csv:
        parts.append(load_csv(a.csv)); source.append(os.path.basename(a.csv))
    if a.firebase:
        parts.append(load_firebase(a.firebase, a.with_imputed, a.label, a.since)[:3]); source.append("firebase")
    if a.synthetic or a.mix_synthetic:
        parts.append(simulate(a.days)); source.append(f"synthetic {a.days} days")
    X = np.vstack([p[0] for p in parts]); y = np.concatenate([p[1] for p in parts])
    T = np.concatenate([p[2] for p in parts])

    # แบ่ง train/test ตามเวลา (80% แรก = train) กันข้อมูลอนาคตรั่วเข้า train
    # (ถ้าใช้ --csv ลำดับคือ คน→วัน→เวลา test จึงเป็นคนที่ไม่เคยเห็นตอนเทรน)
    order = np.argsort(T, kind="stable"); X, y = X[order], y[order]
    cut = int(len(y) * 0.8)
    if cut < 20 or len(y) - cut < 5:
        sys.exit(f"ข้อมูลน้อยเกินไป ({len(y)} ตัวอย่าง) เก็บเพิ่มหรือใช้ --mix-synthetic")
    Xtr, ytr, Xte, yte = X[:cut], y[:cut], X[cut:], y[cut:]
    print(f"ตัวอย่างทั้งหมด {len(y)} (train {len(ytr)} / test {len(yte)}), สัดส่วน 'ดื่มไม่พอ' = {y.mean():.2f}")

    # เทรนแล้ววัดผลบนชุด test เทียบกับวิธีง่ายๆ 2 แบบ (baseline)
    model = fit_logreg(Xtr, ytr)
    print("\nผลบนชุด test:")
    acc = report("logistic regression (AI)", yte, predict(model, Xte))
    report("เดาค่าที่พบบ่อยสุดเสมอ", yte, np.full(len(yte), float(ytr.mean() >= 0.5)))
    report("กฎเดิม: ไม่ดื่ม > 45 นาที", yte, (Xte[:, 0] > 45).astype(float))

    # พิมพ์น้ำหนักของแต่ละ feature (เรียงจากผลมากไปน้อย) แล้วเขียน gateway/ai_model.h
    print("\nน้ำหนักของแต่ละ feature (หลัง standardize, + = เพิ่มความเสี่ยง):")
    for n, wi in sorted(zip(FEATURES, model[2]), key=lambda t: -abs(t[1])):
        print(f"  {n:<18} {wi:+.3f}")
    write_header(model, os.path.normpath(a.out), " + ".join(source), len(ytr), acc)


# รันเมื่อเรียกไฟล์นี้โดยตรง
if __name__ == "__main__":
    main()
