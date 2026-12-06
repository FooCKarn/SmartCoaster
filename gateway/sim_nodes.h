// gateway/sim_nodes.h — จำลอง node เพิ่ม (id 2, 3, ...) สร้าง NodeMsg ปลอมที่หน้าตาเหมือน node จริง
// ไม่ใช้ไลบรารี Arduino (ทดสอบบนคอมได้ เหมือน drink_detect.h)
//
// แต่ละ node วนรอบเดิมไปเรื่อย ๆ (เรียก next() ทุก 5 วินาที เท่า node จริง):
//   วางแก้วนิ่ง → ยกแก้ว 2 ค่า (10 วิ) → วางกลับ น้ำลดไป sipG → ... → น้ำเหลือน้อยกว่า refillBelowG ตอนวางกลับ = เติมน้ำเต็ม
// DrinkDetector ของ gateway จึงนับเป็นการดื่ม/เติมน้ำได้เหมือนข้อมูลจริง
//   node 2: รอบ 4 นาที ดื่มครั้งละ ~30 ml     node 3: รอบ 8 นาที ดื่มครั้งละ ~40 ml   (node n: รอบยาวขึ้น ดื่มมากขึ้น)
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>
#include "msg.h"

class SimNode {
 public:
  float startG       = 330;   // น้ำหนักแก้ว+น้ำตอนเต็ม (g)
  float refillBelowG = 100;   // วางกลับแล้วเหลือต่ำกว่านี้ → เติมน้ำเต็ม

  // id >= 2 ; boot ใช้เลขสุ่มใหม่ทุกครั้งที่เริ่ม (เหมือน boot_id ของ node จริง)
  void begin(uint8_t id, uint16_t boot) {
    id_ = id; boot_ = boot; seq_ = 0; tick_ = 0; level_ = startG;
    int k = id >= 2 ? id - 2 : 0;
    cycle_ = 48 + 48 * k;                 // ticks (5 วิ) ต่อ 1 รอบ: 4 นาที, 8 นาที, 12 นาที ...
    sipG_  = 30.0f + 10.0f * k;
    rng_ = 2463534242u ^ ((uint32_t)id * 2654435761u) ^ boot;
    if (!rng_) rng_ = 1;
  }

  // เลข node ของตัวจำลองนี้
  uint8_t id() const { return id_; }

  // สร้างแพ็กเก็ตถัดไปรูปแบบเดียวกับ node จริง (seq เพิ่มทีละ 1)
  NodeMsg next() {
    NodeMsg m;
    memset(&m, 0, sizeof(m));
    m.version = MSG_VERSION; m.type = MSG_DATA; m.node_id = id_; m.boot_id = boot_;
    m.seq = ++seq_; m.age_ms = 0; m.queued = 0;

    bool lifted = tick_ >= cycle_ - 2;      // 2 ค่าสุดท้ายของรอบ = ยกแก้วขึ้นดื่ม
    if (lifted) {
      m.weight_g = 0;                       // ไม่มีแก้วบนแท่น (< cupMinG)
      m.dist_cm  = 18 + noise(2);           // มือ/ตัวคนอยู่ใกล้
    } else {
      m.weight_g = level_ + noise(1.0f);
      m.dist_cm  = 35 + noise(3);
    }
    int mv = 4150 - (int)(seq_ / 6);        // แบตลด ~1 mV ต่อ 30 วิ
    m.batt_mv = mv < 3300 ? 3300 : mv;

    if (++tick_ >= cycle_) {                // จบรอบ: วางกลับ น้ำลดลง (หรือเติมน้ำถ้าเหลือน้อย)
      tick_ = 0;
      level_ -= sipG_ + noise(10);
      if (level_ < refillBelowG) level_ = startG;
    }
    return m;
  }

 private:
  // ค่าสุ่ม -amp..+amp (LCG เล็ก ๆ ไม่ต้องพึ่ง esp_random)
  float noise(float amp) {
    rng_ = rng_ * 1664525u + 1013904223u;
    return ((int)((rng_ >> 16) & 0x7FFF) / 16383.5f - 1.0f) * amp;
  }
  uint8_t  id_ = 2;
  uint16_t boot_ = 0, tick_ = 0, cycle_ = 48;
  uint32_t seq_ = 0, rng_ = 1;
  float    level_ = 330, sipG_ = 30;
};
