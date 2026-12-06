// common/msg.h  — ใช้ไฟล์เดียวกันทั้ง node และ gateway
// แก้ที่นี่แล้วคัดลอกไปทับ node/msg.h และ gateway/msg.h (Arduino IDE ไม่ include ไฟล์นอกโฟลเดอร์ sketch)
#pragma once
#include <stdint.h>

// เวอร์ชันรูปแบบข้อความ ต้องตรงกันทั้ง node และ gateway
#define MSG_VERSION 2

enum : uint8_t {
  MSG_DATA = 1,   // node → gateway: ค่าที่วัดได้
  MSG_ACK  = 2,   // gateway → node: "ได้รับ seq นี้แล้ว" (E4 ACK ระดับแอป)
  MSG_DIAG = 3,   // node → gateway: สุขภาพ node ทุก 5 นาที (5 ธ.ค.) ไม่ต้อง ACK  gateway เก่าไม่รู้จัก = ทิ้งเฉย ๆ
};

typedef struct __attribute__((packed)) {
  uint8_t  version;     // = MSG_VERSION
  uint8_t  type;        // = MSG_DATA
  uint8_t  node_id;     // 1, 2, ... (คะแนน Scalability ต้องมี node ID)
  uint16_t boot_id;     // สุ่มใหม่ทุกครั้งที่ node เปิด ใช้กับ seq กันข้อมูลซ้ำ
  uint32_t seq;         // เลขลำดับ ใช้วัด packet delivery rate
  uint32_t age_ms;      // ค่านี้วัดมาแล้วกี่ ms (> 0 เมื่อเป็นค่าที่ค้างในคิวแล้วส่งซ้ำ)
  uint8_t  queued;      // node ยังมีค่าค้างในคิวรอส่งอีกกี่ค่า
  float    weight_g;    // น้ำหนักบนแท่น (g), NaN = HX711 ไม่ตอบ
  float    dist_cm;     // ระยะจาก ultrasonic (-1 = ไม่มี echo)
  uint16_t batt_mv;     // แรงดันแบต (0 = ยังไม่วัด)
} NodeMsg;              // 25 ไบต์

typedef struct __attribute__((packed)) {
  uint8_t  version;     // = MSG_VERSION
  uint8_t  type;        // = MSG_ACK
  uint8_t  node_id;
  uint16_t boot_id;
  uint32_t seq;         // seq ที่ได้รับแล้ว
} AckMsg;               // 9 ไบต์

// 5 ธ.ค.: สุขภาพ node → gateway เขียน /status/node<id> (ดูได้ใน dashboard ไม่ต้องเสียบ Serial)
typedef struct __attribute__((packed)) {
  uint8_t  version;       // = MSG_VERSION
  uint8_t  type;          // = MSG_DIAG
  uint8_t  node_id;
  uint16_t boot_id;
  uint32_t up_s;          // รอบนี้รันมากี่วินาที
  uint32_t prev_up_s;     // รอบก่อนรันได้กี่วินาที (ก่อนดับ/รีเซ็ต)
  uint32_t boots;         // สะสม (NVS) ล้างด้วย Serial c
  uint16_t brownouts, wdts, panics, noack_rsts;
  uint8_t  reset_reason;  // esp_reset_reason_t ของบูตนี้
  uint8_t  self_rst;      // 1 = รอบก่อนรีบูตตัวเองเพราะไม่ได้ ACK นาน
  uint8_t  prev_stage;    // รอบก่อนไปถึงขั้นไหน (0..3 ดู node.ino)
  uint8_t  channel;       // ช่อง ESP-NOW ที่ใช้
  uint8_t  wifi_ok;       // 1 = ต่อ Wi-Fi อยู่ (OTA)
  uint8_t  queued;        // ค่าค้างในคิว RAM
  uint32_t acked, retried, dropped, mac_fail, noack_rounds;
  uint32_t since_ack_s;   // ได้ ACK ล่าสุดกี่วินาทีก่อน
  uint32_t heap;
} NodeDiag;               // 59 ไบต์ (ต้องไม่เท่ากับ NodeMsg 24 / AckMsg 9 เพราะ gateway แยกด้วยความยาว)
