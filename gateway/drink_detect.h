// gateway/drink_detect.h — ตรวจจับการดื่มจากน้ำหนักแก้ว (ไม่ใช้ไลบรารี Arduino ทดสอบบนคอมได้)
//
// หลักการ: จำ "น้ำหนักตอนนิ่ง" ล่าสุดของแก้วไว้ (ref)
//   - น้ำหนักนิ่งใหม่ น้อยกว่า ref ≥ drinkMinG  → ดื่มไป (ref - ใหม่) ml   (น้ำ 1 g ≈ 1 ml)
//   - น้ำหนักนิ่งใหม่ มากกว่า ref ≥ refillMinG → เติมน้ำ
//   - ยกแก้วขึ้น (น้ำหนัก < cupMinG) ไม่นับเป็นการดื่ม แค่รอจนวางกลับแล้วนิ่ง ค่อยเทียบ
//   - จิบเล็ก ๆ หลายครั้งที่แต่ละครั้ง < drinkMinG จะถูกรวมจนถึงเกณฑ์แล้วนับทีเดียว
//   - ถ้า "เห็นการยกแก้วขึ้นแล้ววางกลับ" (น้ำหนักตก < cupMinG แล้วกลับมา) ถือเป็นหลักฐานว่าดื่ม:
//       น้ำลด ≥ sipMinG → นับเป็นการดื่ม (แม้ < drinkMinG)
//       น้ำไม่ลดเลย (< sipMinG) → EV_CUP_BACK (ไม่มีปริมาณ) gateway ใช้ลดธงที่ยกค้างอยู่
//   - 7 ธ.ค.: "เติมน้ำ" แล้วไม่กี่นาทีน้ำหนักกลับลงไปเท่าเดิมเป๊ะ โดยไม่เห็นการยกแก้ว = มีของ/มือวางทับแล้วเอาออก
//       → EV_REFILL_UNDO ไม่นับเป็นการดื่ม (ข้อมูลจริง 6 ธ.ค. ตี 2–3 นับดื่มปลอม 168 + 271 ml)
#pragma once
#include <math.h>

struct DrinkConfig {
  float cupMinG     = 10;    // ต่ำกว่านี้ = ไม่มีแก้วบนแท่น (แท่นว่างแกว่ง ~±2 g; เดิม 40 แก้วเบาที่น้ำเหลือน้อยหลุดเกณฑ์ → ดื่มไม่ถูกนับ)
  float stableG     = 5;     // สองค่าติดกันห่างไม่เกินนี้ = นิ่ง
  int   stableCount = 2;     // ต้องนิ่งกี่คู่ติดกัน (node ส่งทุก 5 วิ → ~10 วิ)
  float drinkMinG   = 15;    // ลดลงอย่างน้อยเท่านี้ = ดื่ม
  float drinkMaxG   = 600;   // ลดลงเกินนี้ = เปลี่ยนแก้ว ไม่นับ
  float refillMinG  = 30;    // เพิ่มขึ้นอย่างน้อยเท่านี้ = เติมน้ำ
  float sipMinG     = 5;     // เห็นการยกแก้วแล้ววางกลับ + ลดอย่างน้อยเท่านี้ = จิบหนึ่งครั้ง (แม้ < drinkMinG)
  int   undoReadings = 36;   // เติมน้ำแล้วภายในกี่ค่า (node ส่งทุก 5 วิ → 3 นาที) ถ้าน้ำหนักกลับไปเท่าเดิม = ของวางทับ ไม่ใช่ดื่ม
  float undoTolG    = 10;    // "เท่าเดิม" = ห่างจากน้ำหนักก่อนเติมไม่เกินนี้
};

// เหตุการณ์ที่ตัวตรวจจับการดื่มส่งออกมา
enum DrinkEvent { EV_NONE = 0, EV_DRINK, EV_REFILL, EV_CUP_LIFTED, EV_CUP_PLACED, EV_CUP_CHANGED, EV_CUP_BACK, EV_REFILL_UNDO };

// แปลงเหตุการณ์เป็นชื่อสั้นสำหรับ log / Firebase
static inline const char *drinkEventName(DrinkEvent e) {
  switch (e) {
    case EV_DRINK:       return "drink";
    case EV_REFILL:      return "refill";
    case EV_CUP_LIFTED:  return "lifted";
    case EV_CUP_PLACED:  return "placed";
    case EV_CUP_CHANGED: return "cup_changed";
    case EV_CUP_BACK:    return "cup_back";
    case EV_REFILL_UNDO: return "refill_undo";
    default:             return "none";
  }
}

// ตัวตรวจจับการดื่มจากน้ำหนักแก้วที่อ่านได้ต่อเนื่อง
class DrinkDetector {
 public:
  DrinkConfig cfg;

  // ใส่น้ำหนักทีละค่า (ตามลำดับเวลา) คืนเหตุการณ์ และปริมาณ (g) ใน *amountG
  DrinkEvent update(float w, float *amountG) {
    if (amountG) *amountG = 0;
    if (isnan(w)) return EV_NONE;                 // HX711 ไม่ตอบ ข้ามไป
    if (sinceRefill_ < 100000) sinceRefill_++;

    if (w < cfg.cupMinG) {                        // ไม่มีแก้ว
      bool was = present_;
      present_ = false; run_ = 0; last_ = w;
      if (was) lifted_ = true;                    // จำไว้ว่ายกแก้วขึ้นแล้ว (รอวางกลับ)
      return was ? EV_CUP_LIFTED : EV_NONE;
    }

    // ถ้าเดิมไม่มีแก้ว แปลว่าเพิ่งวางแก้ว → เริ่มนับค่าที่นิ่งใหม่
    DrinkEvent ev = EV_NONE;
    if (!present_) { present_ = true; run_ = 0; last_ = NAN; ev = EV_CUP_PLACED; }

    if (!isnan(last_) && fabsf(w - last_) <= cfg.stableG) run_++;
    else run_ = 0;
    float prev = last_;
    last_ = w;
    if (run_ < cfg.stableCount) return ev;        // ยังไม่นิ่ง

    float level = (w + prev) / 2;
    if (isnan(ref_)) { ref_ = level; lifted_ = false; return ev; } // แก้วแรก

    float d = ref_ - level;                       // + = ลดลง
    if (d >= cfg.drinkMinG && !lifted_ && !isnan(refillFrom_) && sinceRefill_ <= cfg.undoReadings &&
        fabsf(level - refillFrom_) <= cfg.undoTolG && fabsf(d - refillAmt_) <= cfg.undoTolG + 0.1f * refillAmt_) {
      ref_ = level; refillFrom_ = NAN;            // ของที่วางทับถูกเอาออก กลับไปน้ำหนักเดิม ไม่ใช่การดื่ม
      if (amountG) *amountG = d;
      return EV_REFILL_UNDO;
    }
    if (d >= cfg.drinkMinG && d <= cfg.drinkMaxG) {
      ref_ = level; lifted_ = false;
      if (amountG) *amountG = d;
      return EV_DRINK;
    }
    if (d > cfg.drinkMaxG) {
      ref_ = level; lifted_ = false;
      return EV_CUP_CHANGED;
    }
    if (-d >= cfg.refillMinG) {
      refillFrom_ = ref_; refillAmt_ = -d; sinceRefill_ = 0;
      ref_ = level; lifted_ = false;
      if (amountG) *amountG = -d;
      return EV_REFILL;
    }
    if (lifted_) {                                // ยกแก้วขึ้นแล้ววางกลับ แต่น้ำลดไม่ถึง drinkMinG
      lifted_ = false;
      if (d >= cfg.sipMinG) {                     // จิบเล็ก มีหลักฐานการยกแก้ว นับเลย
        ref_ = level;
        if (amountG) *amountG = d;
        return EV_DRINK;
      }
      if (d <= 0) ref_ = level;                   // น้ำหนักไม่ลด/เพิ่มนิดหน่อย ตั้งฐานใหม่ ส่วนที่ลดนิดเดียวเก็บฐานเดิมไว้สะสม
      return EV_CUP_BACK;
    }
    if (fabsf(d) < cfg.stableG) ref_ = level;     // ตามค่าเลื่อนช้า ๆ ของ load cell
    return ev;
  }

  // ดูสถานะ: มีแก้วอยู่ไหม และน้ำหนักอ้างอิงล่าสุด
  bool  cupPresent() const { return present_; }
  float refWeight()  const { return ref_; }

 private:
  bool  present_ = false;
  bool  lifted_ = false;     // เห็นแก้วถูกยกออกตั้งแต่การเทียบครั้งล่าสุด
  int   run_ = 0;
  float last_ = NAN;
  float ref_ = NAN;
  float refillFrom_ = NAN;   // น้ำหนักก่อนเติมครั้งล่าสุด (ไว้จับ EV_REFILL_UNDO)
  float refillAmt_ = 0;
  int   sinceRefill_ = 100000;
};
