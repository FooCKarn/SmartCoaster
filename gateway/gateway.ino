// gateway/gateway.ino — FreeRTOS (E1) + ACK/offline queue (E4) + TLS root CA / Firebase Auth (E5) + OTA (E6)
//
//  ESP-NOW callback ──rxQueue──▶ nodeTask ──uploadQueue──▶ netTask ──HTTPS──▶ Firebase
//        ▲  ACK ◀──────────────────┘   │ ตรวจการดื่ม                   │ เน็ตล่ม → flash (LittleFS)
//  sensorTask (DHT11, KY-038) ─┐       │                               └── lineQueue → LINE
//  PIR / e-stop ISR ───────────┼─▶ state (mutex) ◀── aiTask ──servoQueue──▶ servoTask ──▶ SG90
//
// ===== โหมดอัดคลิป =====
// VIDEO_MODE 1 = ตั้งค่าสำหรับอัดคลิป checkpoint/demo (เปลี่ยนเลขนี้ตัวเดียวแล้วอัปโหลด)
//   - เวลาเป็นเวลาจริงเสมอ แต่ลดเกณฑ์ให้สั้นลง: ไม่ได้ดื่ม 1 นาที → ยกธง, LINE เตือนหลังยกค้าง 10 วินาที (ข้อความบอกเวลาจริง ไม่ใช่เวลาเร่ง)
//   - LINE ทุกข้อความขึ้นต้นด้วย [โหมดทดสอบ] กันลืมปิดโหมดนี้หลังอัดคลิป
//   - อุ่นเครื่อง 30 วิ, ป้ายกันกระพือ 15 วิ, ยกแก้วค้างไม่เกิน 30 วิ (แทน 60 วิ / 60 วิ / 3 นาที)
//   - LINE ได้ 50 ข้อความ/วัน (ซ้อมหลายรอบไม่ติดเพดาน)
//   - ธงที่ยกแล้วจะลดเฉพาะตอนดื่ม / ยกแก้ววางกลับ / สั่ง n ใน Serial เท่านั้น AI ลดธงเองไม่ได้
//     (กันธงลงเองก่อนดื่ม: AI ยกธงก่อนครบ 1 นาที แล้วพอ p ลด ≤ 0.62 ก็ลดธงทั้งที่ยังไม่ได้ดื่ม)
//   - Serial พิมพ์ [CLOUD] OK ทุกครั้งที่ส่งขึ้น Firebase สำเร็จ และ [STATUS] ทุก 30 วิ
// อัดเสร็จแล้วเปลี่ยนกลับเป็น 0 แล้วอัปโหลดใหม่
#ifndef VIDEO_MODE
#define VIDEO_MODE 0
#endif
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <time.h>
#include <Preferences.h>
#include "msg.h"
#include "secrets.h"
#include "root_ca.h"        // ต้องมาก่อน line_push.h / cloud.h (E5)
#include "health.h"         // 5 ธ.ค.: log ออนไลน์ /logs + /status, RTC tail, netTask watchdog
#include "line_push.h"
#include "cloud.h"
#include "drink_detect.h"
#include "sim_nodes.h"      // จำลอง node 2, 3 (Scalability)
#include "ai_model.h"
#include "line_notify.h"   // ตัดสินใจเวลา/ระดับ/ข้อความ LINE ตามค่า AI
#include "ota.h"           // E6: อัปเดต firmware ผ่าน WiFi (otaTask)

// Arduino IDE สร้าง prototype ของฟังก์ชันไว้บนสุดของไฟล์อัตโนมัติ
// ต้องประกาศชื่อ struct ไว้ก่อน ไม่งั้น linkStatFor() จะ error ว่า LinkStat does not name a type
struct LinkStat;
struct ExtraNode;   // extraFor() คืนพอยน์เตอร์ชนิดนี้ ต้องประกาศไว้ก่อนด้วยเหตุผลเดียวกัน
void printStatus();
void printStatusAndLatency();

// ขาเซนเซอร์ฝั่ง gateway: DHT11, PIR, เสียง (analog/digital)
const int DHT_PIN = 14, PIR_PIN = 27, SND_AO = 35, SND_DO = 32;
// ขาเซอร์โวยกป้าย, ปุ่มหยุดฉุกเฉิน และ LED บนบอร์ด
const int SERVO_PIN = 18, STOP_BTN = 33, LED = 2;

// ===== ตั้งค่า AI / ป้าย / LINE =====
// เวลาทุกอย่างในระบบเป็นเวลาจริง (ไม่มีการเร่งเวลา) โหมดอัดคลิป (VIDEO_MODE) แค่ลดเกณฑ์ให้สั้นลง
// ตอน VIDEO_MODE ข้อมูลที่ส่งขึ้น Firebase จะติด demo:true และ ai/train.py จะไม่เอาไปเทรน
const float    AI_P_UP        = 0.70f;  // ความเสี่ยง ≥ นี้ → ยกป้าย (บนชุด test: ป้ายยก ~27 % ของเวลา, ถูก 72 %)
const float    AI_P_DOWN      = 0.62f;  // ความเสี่ยง ≤ นี้ → ลดป้าย (ห่างกันไว้กันป้ายกระพือ)
const float    HOLD_DOWN_MIN  = VIDEO_MODE ? 0.25f : 15;     // ดื่มแล้ว ป้ายลงค้างอย่างน้อยกี่นาที (นาทีจริง)
// LINE: ปรับละเอียดได้ใน LineNotifyConfig (line_notify.h) ค่าด้านล่างถูกนำไปใส่ใน setup()
const float    LINE_AFTER_MIN   = 0;    // 0 = ส่ง LINE พร้อมยกธง (ทั้งสองโหมด) ถ้าข้อความยกธงถูกข้าม/ส่งพลาด จะส่งแทนในรอบถัดไป
const float    LINE_REPEAT_MIN  = VIDEO_MODE ? 30.0f / 60 : 30;   // ยังไม่ดื่ม → เตือนซ้ำห่างกันกี่นาที
const float    LINE_MIN_GAP_MIN = VIDEO_MODE ? 20.0f / 60 : 5;    // ทุกข้อความห่างกันอย่างน้อย (กันโควตาหมด)
const int      LINE_MAX_PER_DAY = VIDEO_MODE ? 50 : 12;   // เพดานข้อความอัตโนมัติต่อวัน
// ส่งหาใคร: ตั้ง LINE_USER_ID ใน secrets.h (LINE Developers → Messaging API → "Your user ID") = ส่งเฉพาะเจ้าของ (push)
// ถ้าไม่ตั้ง จะ broadcast หาเพื่อนทุกคนของ Official Account เหมือนเดิม
#ifndef LINE_USER_ID
#define LINE_USER_ID ""
#endif
const float    PRESENCE_CM    = 80;     // ultrasonic < นี้ = มีคนนั่งหน้าแก้ว
const uint32_t PIR_WINDOW_MS  = 5UL * 60UL * 1000UL;     // PIR ขยับภายใน 5 นาที = มีคน
const int      SIGN_UP_DEG = 90, SIGN_DOWN_DEG = 0;
// SERVO_MODE: เลือกตามรุ่นเซอร์โวที่ใช้
//   0 = ไม่ส่งพัลส์เลย เซอร์โวหยุดนิ่ง (AI ยังสั่งยก/ลดป้ายใน Serial และ dashboard ตามปกติ)
//   1 = รุ่น 180° สั่งเป็นมุม SIGN_UP_DEG / SIGN_DOWN_DEG
//   2 = รุ่น 360° (ตัวที่ใช้อยู่) พัลส์คุมความเร็ว ไม่ได้คุมมุม เลยหมุนตามเวลา SERVO_MOVE_MS แล้วหยุด
#ifndef SERVO_MODE
#define SERVO_MODE 2
#endif
// ใช้เฉพาะ SERVO_MODE 2
const int      SERVO_STOP_US  = 1500;  // พัลส์ที่เซอร์โวหยุด ใช้คำนวณทิศและความเร็ว
const int      SERVO_SPEED_US = 250;   // ห่างจากจุดหยุดเท่านี้ = ความเร็ว (มาก = เร็ว ไม่เกินราว 900)
const uint32_t SERVO_MOVE_MS  = 500;   // หมุนนานเท่านี้แล้วหยุด ปรับจนป้ายยกได้มุมที่ต้องการ
// แยกเวลาขาขึ้น / ขาลง ได้ ถ้าตอนธงลงแล้วเซอร์โวมีเสียงหึ่ง ให้ปรับ SERVO_DOWN_MS ทีละ 20–50 ms
// (เพิ่มหรือลด) จนธงไปหยุดตรงจุดที่เงียบ
const uint32_t SERVO_UP_MS    = SERVO_MOVE_MS;
const uint32_t SERVO_DOWN_MS  = SERVO_MOVE_MS;
const int      SERVO_UP_DIR   = -1;    // ทิศตอนยกป้าย (หันหน้าเข้าด้านที่มีธง) 1 = ธงพักด้านขวา -1 = ธงพักด้านซ้าย
const uint32_t AI_EVERY_MS = 10000;     // คำนวณ AI ทุก 10 วินาที
// อุ่นเครื่องหลังบูต: ช่วงนี้ AI คำนวณได้แต่ห้ามยกป้าย
// เพราะยังไม่มีข้อมูลจาก node / PIR ยังไม่นิ่ง → AI จะเข้าใจว่า "ไม่มีคน" (present=0) แล้วยกป้ายทันทีหลังอัปโค้ด
// (PIR ส่วนใหญ่ต้องอุ่นเครื่อง ~30–60 วินาที)
const uint32_t AI_WARMUP_MS = VIDEO_MODE ? 30000 : 60000;

// ===== กติกาสำหรับใช้งานจริง (ดู docs/real-world-cases.md) =====
// ทุกค่าเป็นเวลาจริง
const bool     REQUIRE_PRESENT   = true;    // ยกป้ายเฉพาะตอนมีคนอยู่หน้าแก้ว (ไม่มีคนเห็น ยกไปก็เปล่า)
const float    MAX_NO_DRINK_MIN  = VIDEO_MODE ? 1 : 90;       // นาทีจริง ไม่ได้ดื่มนานเท่านี้ ยกป้ายเลยไม่ต้องรอ AI
const uint32_t NODE_STALE_MS     = 60000;   // node เงียบเกินนี้ = ออฟไลน์/แบตหมด → ไม่รู้ว่าดื่มหรือยัง ห้ามยกป้ายใหม่
const uint32_t CUP_AWAY_GRACE_MS = VIDEO_MODE ? 30000 : 180000;  // ยกแก้วออกไม่เกิน 3 นาที = น่าจะกำลังดื่ม ห้ามยกป้าย
const uint32_t MIN_DWELL_MS      = VIDEO_MODE ? 15000 : 60000;   // ป้ายต้องค้างอย่างน้อย 1 นาทีก่อน AI จะเปลี่ยนอีก (กันกระพือ) การดื่มไม่ต้องรอ
// AI ลดธงเองได้ไหม (p ≤ AI_P_DOWN)  ตอนอัดคลิปปิดไว้: ธงยกแล้วต้องดื่มถึงจะลง เรื่องในคลิปจะตรง "ไม่ดื่ม → ธงขึ้น → ดื่ม → ธงลง"
const bool     AI_CAN_LOWER      = !VIDEO_MODE;
// ช่วงเวลาเงียบ (ชั่วโมงไทย): ไม่ยกป้าย ไม่ส่ง LINE และลดป้ายลง  ตั้ง START == END เพื่อปิด
// ตอน VIDEO_MODE (ถ่ายวิดีโอ) จะไม่ใช้ช่วงเวลาเงียบ
const int      QUIET_START_H     = 22;
const int      QUIET_END_H       = 7;
const uint32_t SENSE_EVERY_MS = 5000;   // อ่าน DHT11 / เสียง ทุก 5 วินาที
const uint32_t RETRY_AGE_MS = 200;

// ===== 5 ธ.ค.: กันล่มตอนรันยาวบน powerbank (ไม่มีคอมเสียบ) =====
const uint32_t STATUS_EVERY_MS   = 60000;              // เขียน /status/gw ทุก 1 นาที (dashboard: system.html)
const uint32_t NET_STUCK_MS      = 3UL * 60 * 1000;    // netTask ไม่ขยับเกินนี้ = ค้าง → รีสตาร์ต
const uint32_t HEAP_LOW_B        = 24 * 1024;          // heap ว่างรวมต่ำกว่านี้ ...
const uint32_t HEAP_LOW_MS       = 5UL * 60 * 1000;    // ... ติดกันนานเท่านี้ = รั่ว/แตก → รีสตาร์ต
const uint32_t HEAP_WARN_B       = 40 * 1024;          // ต่ำกว่านี้ log เตือน (ไม่เกิน 1 ครั้ง/ชม.)
const uint32_t NTP_RETRY_MS      = 5UL * 60 * 1000;    // ยังไม่ได้เวลา → เริ่ม SNTP ใหม่ทุก 5 นาที
const uint32_t NODE_SILENT_LOG_MS = 2UL * 60 * 1000;   // node เงียบเกินนี้ → log เตือน
// node เงียบเกินนี้ → ส่ง LINE 1 ครั้งต่อเหตุการณ์ (แบต/powerbank ของแท่นอาจดับ)  0 = ไม่ส่ง
const float    NODE_SILENT_LINE_MIN = VIDEO_MODE ? 0 : 10;
const int      NODE_LINE_MAX_PER_DAY = 3;

// ===== หลาย node (Scalability) =====
// node 1 (PRIMARY_NODE_ID) = coaster จริงที่ต่อเซอร์โว/AI/LINE กับ gateway ตัวนี้
// node อื่น (จริงหรือจำลอง) แยกสถานะการดื่มต่อ node แล้วอัปขึ้น /latest/<node_id> + /readings /drinks /refills ที่มี node_id
// SIM_NODES = จำนวน node จำลอง (id 2, 3, ...) 0 = ปิด  หรือพิมพ์ f ใน Serial เพื่อเปิด/ปิดตอนรัน (ไม่ต้องอัปโหลดใหม่)
#ifndef SIM_NODES
#define SIM_NODES 0
#endif
const uint8_t  PRIMARY_NODE_ID = 1;
const int      MAX_EXTRA_NODES = 6;     // node อื่นที่จำสถานะได้พร้อมกัน
const int      SIM_MAX_NODES   = 4;
const int      SIM_ON_COUNT    = 2;     // กด f แล้วเปิดกี่ node (id 2, 3)
const uint32_t SIM_EVERY_MS    = 5000;  // ส่งค่าจำลองทุก 5 วิ เท่า node จริง
// =====================================

// ตัวอ่าน DHT11 (อุณหภูมิ/ความชื้นห้อง)
DHT dht(DHT_PIN, DHT11);

// ---------------- FreeRTOS objects (E1) ----------------
// sim = ข้อมูลจำลองจาก simTask (ไม่ต้องตอบ ACK)  rxMs = millis() ตอนรับ (T08 latency, 0 = ไม่วัด)
struct RxItem { NodeMsg m; int rssi; uint8_t mac[6]; bool sim; uint32_t rxMs; };
QueueHandle_t rxQueue;       // ESP-NOW callback → nodeTask
struct DiagItem { NodeDiag d; int rssi; };
QueueHandle_t diagQueue;     // ESP-NOW callback → netTask (5 ธ.ค.: สุขภาพ node → /status/node<id> + /logs)
QueueHandle_t uploadQueue;   // nodeTask → netTask  (UpItem)
QueueHandle_t servoQueue;    // ใครก็ได้ → servoTask (มุมล่าสุด, ยาว 1 ใช้ xQueueOverwrite)
QueueHandle_t lineQueue;     // aiTask / Serial → netTask (ข้อความ LINE)
SemaphoreHandle_t stateMutex;
struct LineMsg { char text[480]; bool autoAlert; uint32_t drinkStamp; };   // ไทย 3 ไบต์/ตัว จึงต้องใหญ่ ; drinkStamp = lastDrinkMs ตอนสร้าง ไว้เช็คว่าดื่มไปแล้วหรือยัง

// ---------------- interrupt (E2) ----------------
volatile uint32_t motionCount = 0, lastMotionMs = 0;
volatile bool estop = false;
void IRAM_ATTR onMotion() { motionCount = motionCount + 1; lastMotionMs = millis(); }
void IRAM_ATTR onStop()   { estop = true; }

// ---------------- state ที่หลาย task ใช้ร่วมกัน (ล็อกด้วย stateMutex) ----------------
struct State {
  float roomT = NAN, roomRH = NAN;
  int   soundP2P = 0;
  float lastDistCm = -1;
  uint32_t lastNodeMs = 0;          // เวลาที่ได้ข้อมูลสด (ไม่ใช่ข้อมูลค้างคิว) จาก node ล่าสุด
  uint32_t cupAwaySinceMs = 0;      // 0 = แก้ววางอยู่
  bool present = false;
  bool quiet = false;
  uint32_t signChangedMs = 0;
  // การดื่ม
  DrinkDetector drink;
  struct { uint32_t ms; float ml; } hist[32];
  int histHead = 0, histCount = 0;
  uint32_t lastDrinkMs = 0;
  float mlToday = 0;
  int todayYday = -1;               // -1 = ยังไม่ได้เวลา NTP → ยังไม่ได้คืนยอดดื่มจาก flash (ml_today / นาทีที่ไม่ได้ดื่ม ยังไม่จริง)
  // AI + ป้าย
  float aiX[AI_N_FEATURES] = {0};
  float aiP = NAN;
  bool signUp = false;
  uint32_t signUpSinceMs = 0, holdUntilMs = 0;
  LineNotifier ln;                  // ตัวตัดสินใจส่ง LINE (line_notify.h)
  bool lineSent = false;
  // สถิติ
  uint32_t rxCount = 0, dupCount = 0, uploadDrop = 0;
} S;

// ล็อก mutex ของสถานะ S อัตโนมัติ: ล็อกตอนสร้าง ปลดตอนออกจาก scope
struct Lock {
  Lock()  { xSemaphoreTake(stateMutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(stateMutex); }
};

// นาทีจริงที่ผ่านไป
float minsSince(uint32_t ms) { return (millis() - ms) / 60000.0f; }
// นาทีที่ไม่ได้ดื่ม สำหรับแสดงผล / ส่งขึ้น cloud / LINE: ตัดไว้ไม่เกิน 1 วัน กันตัวเลขหลุดโลก (เช่น 2,600 นาที)
const float MINS_DISPLAY_CAP = 24 * 60;
float minsSinceDrinkCapped(uint32_t lastDrinkMs) { return min(minsSince(lastDrinkMs), MINS_DISPLAY_CAP); }

// ===== guard rail ค่าเซนเซอร์ =====
// ค่าที่เป็นไปไม่ได้ทางกายภาพ = ทิ้ง (NaN / ใช้ค่าเดิม) ไม่ส่งเข้า drink detector / AI
const float W_MIN_G = -100, W_MAX_G = 3000;      // load cell: แก้ว+น้ำไม่เกิน 3 kg, ติดลบเกิน -100 g = จุดศูนย์เพี้ยน
const float DIST_MIN_CM = 2, DIST_MAX_CM = 400;  // HC-SR04 วัดได้จริง
const float T_MIN = 0, T_MAX = 50, RH_MIN = 5, RH_MAX = 95;   // ช่วงที่ DHT11 วัดได้
const float T_JUMP = 5, RH_JUMP = 20;            // เปลี่ยนเกินนี้ใน 5 วิ = ค่ากระตุก ต้องเห็นซ้ำ 3 ครั้งถึงเชื่อ
const float ML_TODAY_MAX = 10000;                // ดื่มเกิน 10 ลิตร/วัน = ผิดแน่
uint32_t badWeightCount = 0;

float guardWeight(float w) { return (isfinite(w) && w >= W_MIN_G && w <= W_MAX_G) ? w : NAN; }
float guardDist(float d)   { return (isfinite(d) && d >= DIST_MIN_CM && d <= DIST_MAX_CM) ? d : -1; }
// รับค่าใหม่ถ้าอยู่ในช่วง และไม่กระโดดจากค่าเดิมเกิน jump (ถ้ากระโดดแต่เห็นซ้ำ 3 ครั้ง = เปลี่ยนจริง ยอมรับ)
float guardSlow(float v, float cur, float lo, float hi, float jump, int &strikes) {
  if (!isfinite(v) || v < lo || v > hi) return cur;
  if (isnan(cur) || fabsf(v - cur) <= jump) { strikes = 0; return v; }
  if (++strikes >= 3) { strikes = 0; return v; }
  return cur;
}
float nowMin() { return millis() / 60000.0f; }       // นาทีนับจากบูต (เวลาจริง) ให้ LineNotifier
uint32_t minToMs(float m) { return (uint32_t)(m * 60000.0f); }

// ---------------- servo ----------------
void servoWrite(int deg) {
  if (SERVO_MODE != 1) { ledcWrite(SERVO_PIN, 0); return; }
  uint32_t us = map(constrain(deg, 0, 180), 0, 180, 500, 2400);
  ledcWrite(SERVO_PIN, us * 65535UL / 20000UL);
}

// เรียกตอนถือ Lock อยู่
void setSignLocked(bool up, const char *why) {
  if (estop || up == S.signUp) return;
  S.signUp = up;
  S.lineSent = false;
  if (up) S.signUpSinceMs = millis();
  S.signChangedMs = millis();
  int deg = up ? SIGN_UP_DEG : SIGN_DOWN_DEG;
  xQueueOverwrite(servoQueue, &deg);
  Serial.printf("[SIGN] %s (%s)  p=%.2f\n", up ? "UP" : "DOWN", why, S.aiP);
}

#if SERVO_MODE == 2
// Serial v/V: หมุนเซอร์โวตรง ๆ 1 วิ (ไม่ผ่านสถานะป้าย) ไว้เช็กว่าพัลส์ถึงเซอร์โวไหม
volatile int8_t servoRaw = 0;   // 1 = ทิศยก, -1 = ทิศลด
uint32_t servoDuty(uint32_t us) { return us * 65535UL / 20000UL; }

// ตอนเปิดเครื่องถือว่าป้ายลงอยู่ ถ้าไม่ใช่ ให้หมุนป้ายลงด้วยมือก่อนเปิด
void servoTask(void *) {
  int target = SIGN_DOWN_DEG;
  int current = SIGN_DOWN_DEG;   // ตำแหน่งที่ป้ายอยู่ตอนนี้
  int movingTo = SIGN_DOWN_DEG;
  bool moving = false;
  uint32_t moveStartMs = 0;
  bool stopped = false;
  ledcWrite(SERVO_PIN, 0);
  for (;;) {
    int deg;
    if (xQueueReceive(servoQueue, &deg, pdMS_TO_TICKS(20)) == pdTRUE) target = deg;
    if (otaActive) { ledcWrite(SERVO_PIN, 0); moving = false; continue; }   // E6: กำลังอัป firmware
    if (estop) {
      if (!stopped) { ledcWrite(SERVO_PIN, 0); stopped = true; moving = false; Serial.println("[ESTOP] หยุดเซอร์โวแล้ว (พิมพ์ c เพื่อปลด)"); }
      continue;
    }
    if (stopped) stopped = false;
    if (!moving && servoRaw) {
      int dir = servoRaw > 0 ? SERVO_UP_DIR : -SERVO_UP_DIR;
      uint32_t us = SERVO_STOP_US + dir * SERVO_SPEED_US;
      bool ok = ledcWrite(SERVO_PIN, servoDuty(us));
      Serial.printf("[SERVO] ทดสอบตรง: %s us=%lu duty=%lu ledcWrite=%s หมุน 1 วิ\n", servoRaw > 0 ? "ทิศยก" : "ทิศลด",
                    (unsigned long)us, (unsigned long)servoDuty(us), ok ? "OK" : "FAIL");
      vTaskDelay(pdMS_TO_TICKS(1000));
      ledcWrite(SERVO_PIN, 0);
      servoRaw = 0;
      Serial.println("[SERVO] ทดสอบตรง: หยุดแล้ว");
    }
    if (!moving && target != current) {
      int dir = (target == SIGN_UP_DEG) ? SERVO_UP_DIR : -SERVO_UP_DIR;
      uint32_t us = SERVO_STOP_US + dir * SERVO_SPEED_US;
      bool ok = ledcWrite(SERVO_PIN, servoDuty(us));
      Serial.printf("[SERVO] เริ่มหมุน%s us=%lu นาน %lu ms ledcWrite=%s\n", target == SIGN_UP_DEG ? "ยก" : "ลด",
                    (unsigned long)us, (unsigned long)(target == SIGN_UP_DEG ? SERVO_UP_MS : SERVO_DOWN_MS), ok ? "OK" : "FAIL");
      movingTo = target;
      moveStartMs = millis();
      moving = true;
    }
    if (moving && millis() - moveStartMs >= (movingTo == SIGN_UP_DEG ? SERVO_UP_MS : SERVO_DOWN_MS)) {
      ledcWrite(SERVO_PIN, 0);
      current = movingTo;
      moving = false;
      Serial.println("[SERVO] หยุดหมุน (ตัดพัลส์)");
    }
  }
}
#else
void servoTask(void *) {
  int target = SIGN_DOWN_DEG;
  bool stopped = false;
  servoWrite(target);
  for (;;) {
    int deg;
    if (xQueueReceive(servoQueue, &deg, pdMS_TO_TICKS(50)) == pdTRUE) target = deg;
    if (otaActive) { ledcWrite(SERVO_PIN, 0); continue; }   // E6: กำลังอัป firmware
    if (estop) {
      if (!stopped) { ledcWrite(SERVO_PIN, 0); stopped = true; Serial.println("[ESTOP] หยุดเซอร์โวแล้ว (พิมพ์ c เพื่อปลด)"); }
      continue;
    }
    if (stopped) stopped = false;
    servoWrite(target);
  }
}
#endif

// ---------------- ESP-NOW ----------------
void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len == sizeof(NodeDiag)) {         // 5 ธ.ค.: แพ็กเก็ตสุขภาพ node (ทุก 5 นาที) ไม่ต้อง ACK
    DiagItem di;
    memcpy(&di.d, data, sizeof(NodeDiag));
    if (di.d.version != MSG_VERSION || di.d.type != MSG_DIAG) return;
    di.rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
    xQueueSend(diagQueue, &di, 0);
    return;
  }
  if (len != sizeof(NodeMsg)) return;
  RxItem it;
  it.sim = false;
  memcpy(&it.m, data, sizeof(NodeMsg));
  if (it.m.version != MSG_VERSION || it.m.type != MSG_DATA) return;
  it.rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
  memcpy(it.mac, info->src_addr, 6);
  it.rxMs = millis();
  xQueueSend(rxQueue, &it, 0);           // callback ห้ามรอ เต็มก็ทิ้ง (node จะส่งซ้ำเพราะไม่ได้ ACK)
}

void sendAck(const RxItem &it) {
  if (it.sim) return;                    // node จำลองไม่มีวิทยุจริง ไม่ต้องตอบ
  if (!esp_now_is_peer_exist(it.mac)) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, it.mac, 6);
    peer.channel = 0;                    // 0 = ช่องเดียวกับ Wi-Fi ปัจจุบัน
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    esp_now_add_peer(&peer);
  }
  AckMsg a = {MSG_VERSION, MSG_ACK, it.m.node_id, it.m.boot_id, it.m.seq};
  esp_now_send(it.mac, (uint8_t *)&a, sizeof(a));
}

// กันข้อมูลซ้ำ (node ส่งซ้ำเมื่อ ACK หาย) จำ (boot_id, seq) ล่าสุด 32 ค่าต่อ node
bool isDuplicate(const NodeMsg &m, bool *firstDup) {
  static struct { uint8_t node; uint16_t boot; uint32_t seq; bool retried; } seen[32];
  static int head = 0;
  for (auto &s : seen)
    if (s.seq == m.seq && s.boot == m.boot_id && s.node == m.node_id) {
      *firstDup = !s.retried;
      s.retried = true;
      return true;
    }
  seen[head] = {m.node_id, m.boot_id, m.seq, m.age_ms >= RETRY_AGE_MS};
  head = (head + 1) % 32;
  return false;
}

struct LinkStat { bool used; uint8_t node; uint16_t boot; uint32_t retried; };
LinkStat linkStat[8];
LinkStat &linkStatFor(const NodeMsg &m);  // ประกาศเอง IDE จะได้ไม่สร้าง prototype ซ้ำ

// หาช่องสถิติลิงก์ของ node นี้ ถ้า node รีบูต (boot_id เปลี่ยน) ให้เริ่มนับใหม่
LinkStat &linkStatFor(const NodeMsg &m) {
  static int next = 0;
  for (auto &l : linkStat)
    if (l.used && l.node == m.node_id) {
      if (l.boot != m.boot_id) { l.boot = m.boot_id; l.retried = 0; }
      return l;
    }
  // ยังไม่มีช่องของ node นี้ → ใช้ช่องถัดไปแบบวนทับ (เก็บได้ 8 node)
  LinkStat &l = linkStat[next];
  next = (next + 1) % 8;
  l = {true, m.node_id, m.boot_id, 0};
  return l;
}

// ---------------- 5 ธ.ค.: เฝ้า node จริงว่ายังส่งมาไหม (ล็อกด้วย stateMutex) ----------------
struct NodeSeen {
  bool used = false;
  uint8_t id = 0;
  uint16_t boot = 0;
  uint32_t lastRxMs = 0;        // ได้แพ็กเก็ตล่าสุด (รวมค่าซ้ำ) = node ยังมีชีวิต
  uint32_t lastSeq = 0;
  int rssi = 0;
  uint8_t queued = 0;
  bool silentLogged = false, silentLined = false;
  bool haveDiag = false;
  NodeDiag diag = {};
  uint32_t diagRxMs = 0;
  int diagRssi = 0;
};
NodeSeen nodeSeen[4];
NodeSeen *nodeSeenFor(uint8_t id);   // ประกาศเอง กัน Arduino IDE สร้าง prototype ก่อน struct

NodeSeen *nodeSeenFor(uint8_t id) {  // เรียกตอนถือ Lock
  for (auto &n : nodeSeen) if (n.used && n.id == id) return &n;
  for (auto &n : nodeSeen) if (!n.used) { n = NodeSeen(); n.used = true; n.id = id; return &n; }
  return nullptr;
}

// เรียกจาก nodeTask ทุกแพ็กเก็ตจาก node จริง
void nodeSeenUpdate(const RxItem &it) {
  if (it.sim) return;
  uint32_t silentMs = 0;
  bool wasSilent = false, newBoot = false, first = false;
  uint16_t oldBoot = 0;
  {
    Lock l;
    NodeSeen *n = nodeSeenFor(it.m.node_id);
    if (!n) return;
    first = n->lastRxMs == 0;
    wasSilent = n->silentLogged;
    silentMs = millis() - n->lastRxMs;
    newBoot = !first && n->boot != it.m.boot_id;
    oldBoot = n->boot;
    n->boot = it.m.boot_id;
    n->lastRxMs = millis();
    n->lastSeq = it.m.seq;
    n->rssi = it.rssi;
    n->queued = it.m.queued;
    n->silentLogged = n->silentLined = false;
  }
  if (first) gwLog('I', "node%u เริ่มส่ง (boot_id %u, rssi %d)", it.m.node_id, it.m.boot_id, it.rssi);
  if (wasSilent) gwLog('I', "node%u กลับมาแล้ว หลังเงียบ %lu นาที (queued %u)", it.m.node_id,
                       (unsigned long)(silentMs / 60000), it.m.queued);
  if (newBoot) gwLog('W', "node%u บูตใหม่ (boot_id %u → %u) ดูสาเหตุใน /status/node%u", it.m.node_id, oldBoot,
                     it.m.boot_id, it.m.node_id);
}

// ---------------- การดื่ม ----------------
float mlLastHourLocked() {
  float sum = 0;
  for (int i = 0; i < S.histCount; i++) {
    int idx = (S.histHead - 1 - i + 32) % 32;
    if (minsSince(S.hist[idx].ms) < 60) sum += S.hist[idx].ml;
  }
  return sum;
}

// ใส่เวลา ts (ms) และ key ให้ UpItem  sampleAgeMs = ค่านี้วัดมาแล้วนานเท่าไร
void stampItem(UpItem &it, JsonDocument &doc, uint32_t sampleAgeMs, const char *suffix) {
  if (timeValid()) {
    char ts[24];
    snprintf(ts, sizeof(ts), "%llu", (unsigned long long)(epochMs() - sampleAgeMs));
    doc["ts"] = serialized(String(ts));
    snprintf(it.key, sizeof(it.key), "%s-%s", ts, suffix);
  } else {
    // ยังไม่ได้เวลา NTP: จำ millis ตอนวัดไว้ใน key แล้วค่อยแปลงเป็นเวลาจริงตอนส่ง (fixUnsynced ใน cloud.h)
    doc["ts"][".sv"] = "timestamp";
    snprintf(it.key, sizeof(it.key), "u%04x-%lu-%s", gwBootNonce, (unsigned long)(millis() - sampleAgeMs), suffix);
  }
  if (VIDEO_MODE) doc["demo"] = true;
}

// แปลง JSON เป็นข้อความแล้วใส่คิวอัปโหลด (คิวเต็มนับเป็น uploadDrop)
void queueUpload(UpItem &it, JsonDocument &doc) {
  if (measureJson(doc) >= sizeof(it.body)) { Serial.println("[UP] JSON ยาวเกิน ทิ้ง"); return; }
  serializeJson(doc, it.body, sizeof(it.body));
  if (xQueueSend(uploadQueue, &it, pdMS_TO_TICKS(200)) != pdTRUE) { Lock l; S.uploadDrop++; }
}

// ---------------- 5 ธ.ค.: บันทึกสาเหตุ + กู้ตัวเองเมื่อส่ง Firebase ไม่ได้นาน ----------------
// รอบทดสอบ 24 ชม. แรก gateway ส่งไม่ได้ 12 ชม. โดยไม่มีใครเห็น Serial → ไม่รู้สาเหตุ
//  - gw_rst (10 นาทีแรกหลังบูต): บูตเพราะอะไร + ถ้ารีสตาร์ตตัวเอง บอกว่า error ล่าสุดคืออะไร
//  - gw_err (เฉพาะตอนมีปัญหา): error ล่าสุดของ auth/RTDB เช่น "auth 400 QUOTA_EXCEEDED"
//  ทั้งสองช่องอยู่ใน /readings แถวที่ค้างใน flash ก็มี → ส่งขึ้นทีหลังก็ยังเห็นว่าตอนนั้นเกิดอะไร
const uint32_t HEAL_RECONNECT_MS = 10UL * 60 * 1000;   // ส่งไม่ได้ 10 นาที → ต่อ Wi-Fi ใหม่ (ทุก 10 นาที)
const uint32_t HEAL_RESTART_MS   = 30UL * 60 * 1000;   // ส่งไม่ได้ 30 นาที → รีสตาร์ต gateway (คิวใน flash ไม่หาย)
char gwBootNote[64] = "";
uint32_t gwHeals = 0;

// ชื่อย่อสาเหตุการรีเซ็ต สำหรับใส่ใน log / Firebase
const char *resetShort(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "POWERON";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_EXT:      return "EXT";
    case ESP_RST_SW:       return "SW";
    case ESP_RST_PANIC:    return "PANIC";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "WDT";
    default:               return "OTHER";
  }
}

void gwDiagInit() {
  Preferences d;
  d.begin("gwdiag", false);
  String heal = d.getString("heal", "");
  gwHeals = d.getUInt("heals", 0);
  if (heal.length()) d.remove("heal");
  d.end();
  snprintf(gwBootNote, sizeof(gwBootNote), "%s%s%s", resetShort(esp_reset_reason()),
           heal.length() ? " " : "", heal.c_str());
  Serial.printf("[DIAG] boot=%s  รีสตาร์ตตัวเองไปแล้ว %lu ครั้ง\n", gwBootNote, (unsigned long)gwHeals);
  rtcTailReport(6);            // บรรทัดท้าย ๆ ก่อนรีเซ็ตรอบก่อน (ถ้าไม่ใช่ไฟดับ) → /logs
  gwLog(esp_reset_reason() == ESP_RST_POWERON || esp_reset_reason() == ESP_RST_SW ? 'I' : 'W',
        "gateway boot: %s | fw %s | heap %lu | รีสตาร์ตตัวเองรวม %lu", gwBootNote, GW_FW_TAG,
        (unsigned long)ESP.getFreeHeap(), (unsigned long)gwHeals);
}

// แนบข้อมูลวินิจฉัย gateway ลง record: สาเหตุบูต (10 นาทีแรก) และ error ล่าสุด (ภายใน 5 นาที)
void addGwDiag(JsonDocument &rec) {
  if (millis() < 10UL * 60 * 1000) rec["gw_rst"] = String(gwBootNote);
  uint32_t errAt = gwLastErrMs;
  if (errAt && millis() - errAt < 5UL * 60 * 1000 && gwLastErr[0]) rec["gw_err"] = String(gwLastErr);
}

// รีสตาร์ตแบบมีบันทึก: เหตุผลเข้า NVS (บูตรอบหน้าขึ้นใน gw_rst + /logs) และ RTC tail
void healRestart(const char *note) {
  Preferences d;
  d.begin("gwdiag", false);
  d.putString("heal", note);
  d.putUInt("heals", d.getUInt("heals", 0) + 1);
  d.end();
  rtcTailAdd(note);
  Serial.printf("[HEAL] รีสตาร์ต gateway: %s\n", note);
  delay(300);
  ESP.restart();
}

// ซ่อมตัวเองเมื่อส่ง Firebase ไม่ได้นาน: นานถึง HEAL_RESTART_MS → รีสตาร์ต, นานถึง HEAL_RECONNECT_MS → ต่อ Wi-Fi ใหม่
void selfHeal(bool online) {
  static uint32_t lastReconnectMs = 0;
  uint32_t bad = millis() - netHealthyMs;
  if (bad >= HEAL_RESTART_MS) {
    char note[60];
    snprintf(note, sizeof(note), "heal %s %s", online ? "wifi-ok" : "wifi-down", gwLastErr);
    healRestart(note);
  }
  // ต่อ Wi-Fi ใหม่ไม่ถี่กว่า HEAL_RECONNECT_MS ต่อครั้ง (ปิด TLS ก่อนเพื่อคืน heap)
  if (bad >= HEAL_RECONNECT_MS && millis() - lastReconnectMs >= HEAL_RECONNECT_MS) {
    lastReconnectMs = millis();
    gwLog('W', "heal: ส่ง Firebase ไม่ได้ %lu นาที (%s) → ต่อ Wi-Fi ใหม่",
          (unsigned long)(bad / 60000), gwLastErr[0] ? gwLastErr : "-");
    cloudReleaseTls();
    WiFi.disconnect();
    vTaskDelay(pdMS_TO_TICKS(500));
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
}


// ---------------- จำยอดดื่มข้ามรีบูต (NVS) ----------------
// gateway ไฟดับ/อัปโค้ดใหม่ ยอดวันนี้กับเวลาดื่มล่าสุดไม่หาย (คืนค่าตอนได้เวลา NTP แล้ว)
Preferences prefs;
void saveDrinkStateLocked() {
  struct tm now;
  if (!timeValid() || !getLocalTime(&now, 0)) return;
  prefs.putInt("yday", now.tm_yday);
  prefs.putFloat("ml", S.mlToday);
  prefs.putULong64("lastDrink", (uint64_t)(epochMs() - (millis() - S.lastDrinkMs)));
}

// 7 ธ.ค.: ถ้าดื่มไปแล้วก่อนได้เวลา NTP (หลังบูต) ห้ามทับเวลาดื่มล่าสุดด้วยค่าเก่าใน flash และบวกยอดที่ดื่มไปแล้วเข้าไป
// (เดิมทับทั้งคู่ → นาทีที่ไม่ได้ดื่มเด้งกลับเป็นค่าเก่า ป้ายอาจยกทั้งที่เพิ่งดื่ม และยอดที่ดื่มก่อน NTP หาย)
void restoreDrinkStateLocked(const struct tm &now) {
  uint64_t last = prefs.getULong64("lastDrink", 0);
  if (S.lastDrinkMs == 0 && last && epochMs() > last && epochMs() - last < 7ULL * 86400000ULL) {
    // ลบแบบ unsigned: millis() - อายุ จะวนค่า แต่ minsSince() ลบกลับได้อายุจริง
    S.lastDrinkMs = millis() - (uint32_t)(epochMs() - last);
    Serial.printf("[DRINK] คืนค่าจาก flash: ดื่มล่าสุด %.0f นาทีที่แล้ว\n", (epochMs() - last) / 60000.0);
  }
  if (prefs.getInt("yday", -1) == now.tm_yday) {
    float sinceBoot = S.mlToday;                   // ดื่มไปแล้วหลังบูต ก่อนได้เวลา
    S.mlToday = min(prefs.getFloat("ml", 0) + sinceBoot, ML_TODAY_MAX);
    Serial.printf("[DRINK] คืนค่าจาก flash: วันนี้ดื่มไป %.0f ml (หลังบูต %.0f)\n", S.mlToday, sinceBoot);
  }
  if (S.mlToday > 0 || S.lastDrinkMs != 0) saveDrinkStateLocked();
}

void handleDrinkLocked(const NodeMsg &m, DrinkEvent ev, float amount) {
  const bool signWasUp = S.signUp;
  if (ev == EV_DRINK) {
    S.hist[S.histHead].ms = millis();
    S.hist[S.histHead].ml = amount;
    S.histHead = (S.histHead + 1) % 32;
    if (S.histCount < 32) S.histCount++;
    S.lastDrinkMs = millis();
    S.mlToday = min(S.mlToday + amount, ML_TODAY_MAX);
    S.holdUntilMs = millis() + minToMs(HOLD_DOWN_MIN);
    setSignLocked(false, "ดื่มแล้ว");
    saveDrinkStateLocked();
  }
  if (ev == EV_CUP_BACK && S.signUp) {
    // ยกแก้วขึ้นแล้ววางกลับขณะธงยกอยู่ (น้ำลดไม่ถึงเกณฑ์) ถือว่าดื่มแล้ว: ลดธง นับเวลาดื่มล่าสุดใหม่ และพักธง (ไม่มียอด ml)
    S.lastDrinkMs = millis();
    S.holdUntilMs = millis() + minToMs(HOLD_DOWN_MIN);
    setSignLocked(false, "ยกแก้ววางกลับ");
    saveDrinkStateLocked();
  }
  if (ev == EV_CUP_LIFTED) S.cupAwaySinceMs = millis() | 1;
  if (ev == EV_CUP_PLACED) S.cupAwaySinceMs = 0;
  switch (ev) {
    case EV_DRINK:       Serial.printf("[DRINK] ดื่ม %.0f ml  (วันนี้ %.0f ml)\n", amount, S.mlToday); break;
    case EV_REFILL:      Serial.printf("[DRINK] เติมน้ำ +%.0f g\n", amount); break;
    case EV_CUP_PLACED:  Serial.printf("[DRINK] วางแก้ว w=%.0f g (รอนิ่ง ~10 วิ แล้วค่อยเทียบ)\n", m.weight_g); break;
    case EV_CUP_LIFTED:  Serial.println("[DRINK] ยกแก้วขึ้น (ยังไม่นับ รอวางกลับ)"); break;
    case EV_CUP_BACK:    Serial.printf("[DRINK] ยกแก้ววางกลับ น้ำลดไม่ถึงเกณฑ์ (%s)\n", signWasUp ? "ลดธงแล้ว" : "ธงไม่ได้ยกอยู่ ไม่ทำอะไร"); break;
    case EV_CUP_CHANGED: Serial.printf("[DRINK] เปลี่ยนแก้ว จำน้ำหนักใหม่ %.0f g\n", S.drink.refWeight()); break;
    case EV_REFILL_UNDO: Serial.printf("[DRINK] น้ำหนักกลับเท่าก่อน 'เติมน้ำ' (-%.0f g ไม่เห็นยกแก้ว) = ของ/มือวางทับแล้วเอาออก ไม่นับดื่ม\n", amount); break;
    default: break;
  }
}

// สร้างเอกสาร /drinks หรือ /refills ของ node ใดก็ได้ (node 1 และ node อื่นใช้ร่วมกัน)
void queueDrinkDoc(const NodeMsg &m, DrinkEvent ev, float amount, float refBefore, float mlToday,
                   bool sim, const char *suffix) {
  UpItem d = {};
  JsonDocument doc;
  doc["node_id"] = m.node_id;
  doc["type"]    = drinkEventName(ev);
  doc["ml"]      = amount;                       // = น้ำหนักที่หายไป (g) ≈ ml
  if (!isnan(refBefore)) {
    doc["w_from"] = roundf(refBefore * 10) / 10;                                   // น้ำหนักก่อนดื่ม
    doc["w_to"]   = roundf((ev == EV_DRINK ? refBefore - amount : refBefore + amount) * 10) / 10;  // หลังดื่ม
  }
  doc["ml_today"] = mlToday;
  if (sim) doc["sim"] = true;                      // ข้อมูลจำลอง ai/train.py ไม่เอาไปเทรน
  strlcpy(d.path, ev == EV_DRINK ? "drinks" : "refills", sizeof(d.path));
  d.node = m.node_id;
  stampItem(d, doc, m.age_ms, suffix);
  queueUpload(d, doc);
}

// ---------------- node อื่นที่ไม่ใช่ node 1 (จริงหรือจำลอง) ----------------
// ไม่ต่อกับ AI / ป้าย / LINE / เซอร์โว (ผูกกับ coaster บนโต๊ะของ gateway) แค่นับการดื่มแยกต่อ node แล้วอัปขึ้น Firebase พร้อม node_id
// ค่าห้อง (DHT / เสียง / PIR) ใช้ของ gateway เพราะมีเซนเซอร์สภาพแวดล้อมชุดเดียว  สถานะอยู่ใน RAM รีบูตแล้วเริ่มนับใหม่
struct ExtraNode {
  bool used = false, sim = false;
  uint8_t id = 0;
  DrinkDetector drink;
  uint32_t lastDrinkMs = 0;
  float mlToday = 0;
  int yday = -1;
};
ExtraNode extraNodes[MAX_EXTRA_NODES];

ExtraNode *extraFor(uint8_t id) {                  // เรียกตอนถือ Lock
  for (auto &e : extraNodes) if (e.used && e.id == id) return &e;
  for (auto &e : extraNodes) if (!e.used) {
    e = ExtraNode();
    e.used = true; e.id = id; e.lastDrinkMs = millis(); e.yday = S.todayYday;
    return &e;
  }
  return nullptr;
}

void handleExtraNode(const RxItem &it, const LinkStat &linkSt) {
  const NodeMsg &m = it.m;
  DrinkEvent ev = EV_NONE;
  float amount = 0, refBefore = NAN, mlToday = 0;
  UpItem up = {};
  JsonDocument rec;
  {
    Lock l;
    ExtraNode *e = extraFor(m.node_id);
    if (!e) { Serial.printf("[NODE] node %u เกิน %d node ที่รองรับ ไม่นับ\n", m.node_id, MAX_EXTRA_NODES); return; }
    if (it.sim) e->sim = true;
    if (S.todayYday != -1) {                       // ขึ้นวันใหม่ → รีเซ็ตยอดวันนี้ของ node นี้
      if (e->yday != -1 && e->yday != S.todayYday) e->mlToday = 0;
      e->yday = S.todayYday;
    }
    refBefore = e->drink.refWeight();
    ev = e->drink.update(guardWeight(m.weight_g), &amount);
    if (ev == EV_DRINK) { e->lastDrinkMs = millis(); e->mlToday = min(e->mlToday + amount, ML_TODAY_MAX); }
    else if (ev == EV_CUP_BACK) e->lastDrinkMs = millis();
    mlToday = e->mlToday;

    float dist = guardDist(m.dist_cm);
    rec["node_id"]   = m.node_id;
    rec["boot_id"]   = m.boot_id;                  // T08: แยกรอบบูตตอนคำนวณ PDR
    rec["seq"]       = m.seq;
    rec["weight_g"]  = m.weight_g;
    rec["dist_cm"]   = m.dist_cm;
    rec["batt_mv"]   = m.batt_mv;
    rec["rssi"]      = it.rssi;
    if (m.age_ms) rec["age_ms"] = m.age_ms;
    rec["pkts_retried"] = linkSt.retried;
    rec["room_t"]    = S.roomT;
    rec["room_rh"]   = S.roomRH;
    rec["sound_p2p"] = S.soundP2P;
    rec["motion_count"] = (uint32_t)motionCount;
    rec["cup"]       = e->drink.cupPresent();
    rec["ml_today"]  = e->mlToday;
    rec["mins_since_drink"] = minsSinceDrinkCapped(e->lastDrinkMs);
    rec["sign_up"]   = false;                      // ป้าย/เซอร์โวมีแค่ node 1
    rec["present"]   = dist >= 5 && dist < PRESENCE_CM;
    rec["estop"]     = (bool)estop;
    rec["line_sent"] = false;
    rec["gw_up_s"]   = millis() / 1000;            // T08: ค่าลดลง = gateway รีบูต
    addGwDiag(rec);
    if (it.sim) rec["sim"] = true;
  }
  rec["srv_ts"][".sv"] = "timestamp";              // T08: เวลาที่ Firebase บันทึก (latency)
  if (ev == EV_DRINK)  Serial.printf("[NODE %u%s] ดื่ม %.0f ml (วันนี้ %.0f ml)\n", m.node_id, it.sim ? " sim" : "", amount, mlToday);
  if (ev == EV_REFILL) Serial.printf("[NODE %u%s] เติมน้ำ +%.0f g\n", m.node_id, it.sim ? " sim" : "", amount);
  if (!it.sim)
    Serial.printf("RX node=%d seq=%lu w=%.1f d=%.1f rssi=%d age=%lums queued=%u\n",
                  m.node_id, (unsigned long)m.seq, m.weight_g, m.dist_cm, it.rssi,
                  (unsigned long)m.age_ms, m.queued);

  char suffix[16];
  snprintf(suffix, sizeof(suffix), "%u-%lu", m.node_id, (unsigned long)m.seq);
  strlcpy(up.path, "readings", sizeof(up.path));
  up.latest = (m.queued == 0 || m.age_ms < 15000);
  up.node = m.node_id;
  up.rxMs  = it.sim ? 0 : (it.rxMs | 1);           // T08: node จำลองไม่นับใน [LAT]
  up.ageMs = m.age_ms;
  stampItem(up, rec, m.age_ms, suffix);
  queueUpload(up, rec);
  if (ev == EV_DRINK || ev == EV_REFILL) queueDrinkDoc(m, ev, amount, refBefore, mlToday, it.sim, suffix);
}

void nodeTask(void *) {
  RxItem it;
  for (;;) {
    if (xQueueReceive(rxQueue, &it, portMAX_DELAY) != pdTRUE) continue;
    sendAck(it);                          // E4: ตอบรับก่อน แม้จะเป็นค่าซ้ำ
    nodeSeenUpdate(it);                   // 5 ธ.ค.: node ยังมีชีวิต / บูตใหม่ / กลับมาหลังเงียบ
    const NodeMsg &m = it.m;
    bool firstDup = false;
    if (isDuplicate(m, &firstDup)) {
      if (firstDup) linkStatFor(m).retried++;
      if (firstDup) Serial.printf("[E4] ค่าซ้ำ node%u seq=%lu (ACK รอบก่อนหาย node เลยส่งซ้ำ) → ตอบ ACK แต่ไม่บันทึกซ้ำ\n",
                                  m.node_id, (unsigned long)m.seq);
      Lock l; S.dupCount++; continue;
    }
    LinkStat &linkSt = linkStatFor(m);
    if (m.age_ms >= RETRY_AGE_MS) linkSt.retried++;
    if (m.node_id != PRIMARY_NODE_ID) { handleExtraNode(it, linkSt); continue; }   // node อื่น: แยกสถานะ ไม่เกี่ยวกับ AI/ป้าย

    UpItem up = {};
    JsonDocument rec;
    DrinkEvent ev;
    float amount = 0;
    float refBefore = NAN;                 // น้ำหนักนิ่งก่อนหน้า (ก่อนดื่ม/เติม) ไว้โชว์บน dashboard
    bool drinkReady = true;
    {
      Lock l;
      S.rxCount++;
      if (m.queued == 0 && m.age_ms < 2000) {        // ข้อมูลค้างคิวเป็นค่าเก่า ไม่ใช้บอกว่าตอนนี้มีคนไหม
        S.lastDistCm = guardDist(m.dist_cm);
        S.lastNodeMs = millis();
      }
      refBefore = S.drink.refWeight();
      float wIn = guardWeight(m.weight_g);
      if (isnan(wIn) && !isnan(m.weight_g) && (++badWeightCount % 12) == 1)
        Serial.printf("[GUARD] น้ำหนัก %.0f g ผิดช่วง (%.0f..%.0f) ไม่นับ — ถ้าติดลบตลอด ยกแก้วออกแล้วรีสตาร์ต node\n",
                      m.weight_g, W_MIN_G, W_MAX_G);
      ev = S.drink.update(wIn, &amount);
      if (ev != EV_NONE) handleDrinkLocked(m, ev, amount);
      if (isnan(refBefore) && !isnan(S.drink.refWeight()))
        Serial.printf("[DRINK] จำน้ำหนักแก้วแรก %.0f g (ดื่มแล้ววางกลับ ลดลง ≥ 15 g จะนับ)\n", S.drink.refWeight());

      rec["node_id"]   = m.node_id;
      rec["boot_id"]   = m.boot_id;                    // T08: แยกรอบบูตของ node ตอนคำนวณ packet delivery rate
      rec["seq"]       = m.seq;
      rec["weight_g"]  = m.weight_g;
      rec["dist_cm"]   = m.dist_cm;
      rec["batt_mv"]   = m.batt_mv;
      rec["rssi"]      = it.rssi;
      if (m.age_ms) rec["age_ms"] = m.age_ms;          // มาช้าเพราะค้างในคิว node
      rec["pkts_retried"] = linkSt.retried;
      rec["room_t"]    = S.roomT;
      rec["room_rh"]   = S.roomRH;
      rec["sound_p2p"] = S.soundP2P;
      rec["motion_count"] = (uint32_t)motionCount;
      rec["cup"]       = S.drink.cupPresent();
      // ยังไม่ได้คืนยอดดื่มจาก flash (เพิ่งบูต ยังไม่ได้เวลา) → ไม่ส่งยอด/นาที/AI ที่ยังไม่จริง (เดิมส่ง ml_today 0 ขึ้นไป)
      drinkReady = S.todayYday != -1;
      if (!drinkReady) rec["drink_state"] = "pending";
      if (drinkReady) rec["ml_today"]  = S.mlToday;
      if (drinkReady) rec["mins_since_drink"] = minsSinceDrinkCapped(S.lastDrinkMs);
      if (drinkReady && !isnan(S.aiP)) {
        rec["ai_p"] = S.aiP;
        JsonArray x = rec["ai_x"].to<JsonArray>();     // feature ที่ AI ใช้ เก็บไว้เทรนใหม่ (ai/train.py)
        for (int i = 0; i < AI_N_FEATURES; i++) x.add(S.aiX[i]);
      }
      rec["sign_up"]   = S.signUp;
      rec["present"]   = S.present;
      rec["estop"]     = (bool)estop;
      rec["line_sent"] = S.lineSent;
      rec["gw_up_s"]   = millis() / 1000;              // T08: gateway เปิดมากี่วินาที (ค่าลดลง = gateway รีบูต)
      addGwDiag(rec);
    }
    // T08: เวลาที่ Firebase บันทึกจริง (server ใส่เอง) ใช้คู่กับ ts คำนวณ latency node → cloud ใน tools/metrics.py
    rec["srv_ts"][".sv"] = "timestamp";
    Serial.printf("RX node=%d seq=%lu w=%.1f d=%.1f rssi=%d age=%lums queued=%u\n",
                  m.node_id, (unsigned long)m.seq, m.weight_g, m.dist_cm, it.rssi,
                  (unsigned long)m.age_ms, m.queued);

    char suffix[16];
    snprintf(suffix, sizeof(suffix), "%u-%lu", m.node_id, (unsigned long)m.seq);
    strlcpy(up.path, "readings", sizeof(up.path));
    // ทับ /latest เมื่อเป็นค่าสด: คิว node ว่าง หรือค่านี้วัดมาไม่เกิน 15 วิ
    // (เดิมเช็กแค่ queued==0 ถ้า node มีค่าค้างคิวตลอด /latest จะไม่ขยับ → dashboard ขึ้น Offline)
    up.latest = (m.queued == 0 || m.age_ms < 15000);
    // 7 ธ.ค.: 2 นาทีแรกหลังบูตที่ยังไม่ได้เวลา ไม่ทับ /latest (dashboard จะได้ไม่โชว์ "วันนี้ 0 ml" แวบหนึ่ง)
    if (!drinkReady && millis() < 120000) up.latest = false;
    up.node = m.node_id;
    up.rxMs  = it.sim ? 0 : (it.rxMs | 1); // T08: | 1 กันค่า 0 (0 = ไม่วัด)
    up.ageMs = m.age_ms;
    stampItem(up, rec, m.age_ms, suffix);
    queueUpload(up, rec);

    // ถ้าเป็นการดื่มหรือเติมน้ำ ส่ง record การดื่มพร้อมยอดวันนี้ขึ้น Firebase
    if (ev == EV_DRINK || ev == EV_REFILL) {
      float mlToday;
      { Lock l; mlToday = S.mlToday; }
      queueDrinkDoc(m, ev, amount, refBefore, mlToday, false, suffix);
    }
  }
}

// ---------------- เซนเซอร์ gateway ----------------
int readSound() {
  int lo = 4095, hi = 0; uint32_t t0 = millis();
  while (millis() - t0 < 50) { int v = analogRead(SND_AO); lo = min(lo, v); hi = max(hi, v); vTaskDelay(1); }
  return hi - lo;
}

void sensorTask(void *) {
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    float t = dht.readTemperature(), h = dht.readHumidity();
    // เสียง: อ่าน 3 ครั้งเอาค่ากลาง (median) ตัดเสียงกระแทกครั้งเดียว
    int a = readSound(), b = readSound(), c = readSound();
    int snd = max(min(a, b), min(max(a, b), c));
    static int tStrikes = 0, hStrikes = 0;
    struct tm now;
    bool haveTime = getLocalTime(&now, 0);
    {
      Lock l;
      S.roomT  = guardSlow(t, S.roomT,  T_MIN,  T_MAX,  T_JUMP,  tStrikes);
      S.roomRH = guardSlow(h, S.roomRH, RH_MIN, RH_MAX, RH_JUMP, hStrikes);
      S.soundP2P = constrain(snd, 0, 4095);
      if (haveTime && S.todayYday == -1) {               // เพิ่งได้เวลาหลังบูต → คืนค่าที่จำไว้
        S.todayYday = now.tm_yday;
        restoreDrinkStateLocked(now);
      } else if (haveTime && S.todayYday != now.tm_yday) {  // วันใหม่ → รีเซ็ตยอดวันนี้
        Serial.println("[DRINK] วันใหม่ รีเซ็ตยอดวันนี้");
        S.todayYday = now.tm_yday;
        S.mlToday = 0;
        saveDrinkStateLocked();
      }
      S.quiet = false;
      if (haveTime && !VIDEO_MODE && QUIET_START_H != QUIET_END_H) {
        int h = now.tm_hour;
        S.quiet = QUIET_START_H < QUIET_END_H ? (h >= QUIET_START_H && h < QUIET_END_H)
                                              : (h >= QUIET_START_H || h < QUIET_END_H);
      }
    }
    // E2 หลักฐานใน Serial: ISR (onMotion) แค่นับ ห้าม Serial ใน ISR → task นี้มาอ่านทีหลังแล้วพิมพ์ให้
    static uint32_t seenMotion = 0;
    uint32_t mc = motionCount;
    if (mc != seenMotion) {
      Serial.printf("[E2] PIR interrupt +%lu (รวม %lu ครั้ง) ISR นับไว้ → sensorTask อ่านทีหลัง\n",
                    (unsigned long)(mc - seenMotion), (unsigned long)mc);
      seenMotion = mc;
    }
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(SENSE_EVERY_MS));
  }
}

// ---------------- AI ----------------
// ลำดับต้องตรงกับ FEATURES ใน ai/train.py
void computeFeaturesLocked(float *x) {
  bool pir  = lastMotionMs != 0 && millis() - lastMotionMs < PIR_WINDOW_MS;
  // < 5 cm = ค่าผิด (HC-SR04 วัดใกล้กว่า ~2–4 cm ไม่ได้ มักเป็นเสียงสะท้อนผนังกล่อง) ไม่นับว่ามีคน
  bool nodeFresh = S.lastNodeMs != 0 && millis() - S.lastNodeMs < NODE_STALE_MS;
  bool near = nodeFresh && S.lastDistCm >= 5 && S.lastDistCm < PRESENCE_CM;   // ค่าเก่าจาก node ที่ดับไปแล้ว ไม่นับ
  S.present = pir || near;
  x[0] = min(minsSince(S.lastDrinkMs), 240.0f);
  x[1] = mlLastHourLocked();
  x[2] = S.mlToday;
  x[3] = isnan(S.roomT)  ? AI_MEAN[3] : S.roomT;    // DHT ยังไม่มีค่า ใช้ค่าเฉลี่ยแทน
  x[4] = isnan(S.roomRH) ? AI_MEAN[4] : S.roomRH;
  x[5] = (pir || near) ? 1 : 0;
  x[6] = S.soundP2P;
  // ค่าเพี้ยน (DHT11 อ่านผิด, เสียงดังกระแทก) ห้ามดัน AI เกินช่วงที่เคยเห็นตอนเทรน: ตัดไว้ที่ เฉลี่ย ± 3 SD
  for (int i = 1; i < AI_N_FEATURES; i++)
    x[i] = constrain(x[i], AI_MEAN[i] - 3 * AI_STD[i], AI_MEAN[i] + 3 * AI_STD[i]);
  x[1] = max(x[1], 0.0f); x[2] = max(x[2], 0.0f); x[6] = max(x[6], 0.0f);
}

// พิมพ์ผล AI: ความน่าจะเป็น p, สถานะป้าย, เหตุที่ห้ามยก และค่า feature ทั้งหมด (ต้องถือ Lock อยู่แล้ว)
void printAILocked() {
  const char *blk = raiseBlockedLocked();
  Serial.printf("[AI] p=%.2f sign=%s%s%s |", S.aiP, S.signUp ? "UP" : "DOWN",
                blk ? " (ห้ามยก: " : "", blk ? blk : "");
  if (blk) Serial.print(")");
  for (int i = 0; i < AI_N_FEATURES; i++) Serial.printf(" %s=%.1f", AI_FEATURE_NAMES[i], S.aiX[i]);
  Serial.println();
}

// ยังห้ามยกป้ายอยู่ไหม คืนเหตุผล (nullptr = ยกได้)
const char *raiseBlockedLocked() {
  if (estop)                   return "e-stop";
  if (millis() < AI_WARMUP_MS) return "อุ่นเครื่องหลังบูต";
  if (S.rxCount == 0)          return "ยังไม่ได้ข้อมูลจาก node";
  if (millis() - S.lastNodeMs >= NODE_STALE_MS) return "node เงียบ (ดับ/แบตหมด/อยู่ไกล)";
  if (S.quiet)                 return "ช่วงเวลาเงียบ (กลางคืน)";
  if ((int32_t)(S.holdUntilMs - millis()) > 0) return "เพิ่งดื่ม (พักป้าย)";
  if (S.cupAwaySinceMs && millis() - S.cupAwaySinceMs < CUP_AWAY_GRACE_MS) return "ยกแก้วอยู่ (น่าจะกำลังดื่ม)";
  if (REQUIRE_PRESENT && !S.present) return "ไม่มีคนหน้าโต๊ะ";
  if (S.signChangedMs && millis() - S.signChangedMs < MIN_DWELL_MS) return "ป้ายเพิ่งเปลี่ยน (กันกระพือ)";
  return nullptr;
}

// อธิบายว่าทำไม AI ได้ค่านี้ (พิมพ์ w ใน Serial หรือพิมพ์เองตอน AI ยก/ลดป้าย)
// แต่ละ feature: ค่าที่วัดได้, ค่าเฉลี่ยตอนเทรน, และ "แรงดัน" (+ = ดันให้ยกป้าย, - = ดันให้ลด)
void printExplainLocked() {
  float z = AI_B;
  Serial.println("----- [WHY] AI อธิบายตัวเอง -----");
  Serial.println("  feature              now     mean   push   (push + = ดันให้ยกป้าย, - = ดันให้ลด)");
  for (int i = 0; i < AI_N_FEATURES; i++) {
    float c = AI_W[i] * (S.aiX[i] - AI_MEAN[i]) / AI_STD[i];
    z += c;
    Serial.printf("  %-17s %7.1f %7.1f %+6.2f %s\n", AI_FEATURE_NAMES[i], S.aiX[i], AI_MEAN[i], c,
                  c > 0.1f ? "<- ดันขึ้น" : (c < -0.1f ? "<- ดันลง" : ""));
  }
  Serial.printf("  ค่าตั้งต้น %+.2f  รวม z=%.2f  -> p=%.2f  (ยกเมื่อ p>=%.2f, ลดเมื่อ p<=%.2f)\n",
                AI_B, z, S.aiP, AI_P_UP, AI_P_DOWN);
  bool pir = lastMotionMs != 0 && millis() - lastMotionMs < PIR_WINDOW_MS;
  long motionAgoS = lastMotionMs ? (long)((millis() - lastMotionMs) / 1000) : -1;   // -1 = ยังไม่เคยขยับ
  Serial.printf("  present: PIR=%s (ขยับล่าสุด %ld วิที่แล้ว, -1=ยังไม่เคย) ultrasonic=%.0f cm (นับว่ามีคนถ้า 5-%.0f)\n",
                pir ? "มีคน" : "ไม่มี", motionAgoS, S.lastDistCm, PRESENCE_CM);
  Serial.printf("  ไม่ได้ดื่ม %.0f นาที (ยกเลยถ้า >= %.0f)  node ล่าสุด %lds ก่อน  แก้ว=%s  quiet=%s\n",
                minsSince(S.lastDrinkMs), MAX_NO_DRINK_MIN,
                S.lastNodeMs ? (long)((millis() - S.lastNodeMs) / 1000) : -1L,
                S.drink.cupPresent() ? "วางอยู่" : "ไม่อยู่บนแท่น", S.quiet ? "ใช่" : "ไม่");
  const char *blk = raiseBlockedLocked();
  Serial.printf("  ป้าย=%s  node rx=%lu  uptime=%lus  %s%s\n", S.signUp ? "UP" : "DOWN",
                (unsigned long)S.rxCount, (unsigned long)(millis() / 1000),
                blk ? "ห้ามยกตอนนี้: " : "AI ยกป้ายได้", blk ? blk : "");
  Serial.println("---------------------------------");
}

void runAIOnce(bool print) {
  LineMsg lm = {};
  bool sendLine = false;
  {
    Lock l;
    computeFeaturesLocked(S.aiX);
    S.aiP = aiPredict(S.aiX);
    bool wasUp = S.signUp;
    bool overdue = minsSince(S.lastDrinkMs) >= MAX_NO_DRINK_MIN;     // กฎตายตัว ไม่ต้องรอ AI
    bool dwellOk = millis() - S.signChangedMs >= MIN_DWELL_MS;
    if (!S.signUp && !raiseBlockedLocked()) {
      if (overdue)                setSignLocked(true, "ไม่ได้ดื่มนานเกิน MAX_NO_DRINK_MIN");
      else if (S.aiP >= AI_P_UP)  setSignLocked(true, "AI: เสี่ยงดื่มน้อย");
    } else if (S.signUp) {
      if (S.quiet)                                  setSignLocked(false, "ช่วงเวลาเงียบ");
      else if (AI_CAN_LOWER && dwellOk && !overdue && S.aiP <= AI_P_DOWN) setSignLocked(false, "AI: ความเสี่ยงลดลง");
    }
    if (S.signUp != wasUp) printExplainLocked();     // AI เปลี่ยนป้าย → บอกเหตุผลทุกครั้ง

    // ป้ายยกค้างนานแล้วยังไม่ดื่ม → LINE  ระดับ (สุภาพ/ด่วน) และข้อความขึ้นกับ p ของ AI (ดู line_notify.h)
    LineNotifyInput ni;
    ni.signUp = S.signUp;  ni.quiet = S.quiet;  ni.p = S.aiP;
    ni.minsSinceDrink = minsSinceDrinkCapped(S.lastDrinkMs);
    ni.minsSignUp = S.signUp ? minsSince(S.signUpSinceMs) : 0;
    ni.mlLastHour = S.aiX[1];  ni.mlToday = S.mlToday;  ni.roomT = S.roomT;
    ni.dayId = S.todayYday;
    // แจ้ง LINE ทันทีตอนที่ AI/กฎตายตัวเพิ่งยกธง (ข้อความสั้น 1-2 บรรทัด บอกเหตุผลของ AI)
    // ยกด้วยมือ (Serial 'u') ไม่แจ้ง เพราะ wasUp จะเป็น true ในรอบถัดไป ไม่ใช่การยกในรอบนี้
    LineLevel lv = LN_NONE;
    if (S.signUp && !wasUp && S.ln.decideRaise(ni, nowMin())) {
      float c[AI_N_FEATURES];
      for (int i = 0; i < AI_N_FEATURES; i++) c[i] = AI_W[i] * (S.aiX[i] - AI_MEAN[i]) / AI_STD[i];
      LineRaiseInput ri;
      ri.p = S.aiP;  ri.minsSinceDrink = ni.minsSinceDrink;
      ri.overdue = overdue;  ri.overdueMin = MAX_NO_DRINK_MIN;
      ri.x = S.aiX;  ri.c = c;
      lineBuildRaiseText(lm.text, sizeof(lm.text), ri);
      lm.autoAlert = true;
      lm.drinkStamp = S.lastDrinkMs;
      S.ln.markRaiseQueued(nowMin());
      sendLine = true;
      Serial.printf("[LINE] สร้างข้อความ RAISE (ยกธง)  p=%.2f\n", S.aiP);
    } else {
      lv = S.ln.decide(ni, nowMin());
    }
    if (lv != LN_NONE) {
      lineBuildText(lm.text, sizeof(lm.text), lv, ni, S.ln.sentInEpisode());
      lm.autoAlert = true;
      lm.drinkStamp = S.lastDrinkMs;
      S.ln.markQueued(nowMin());
      sendLine = true;
      Serial.printf("[LINE] สร้างข้อความ %s  p=%.2f\n", lv == LN_URGENT ? "URGENT" : "GENTLE", S.aiP);
    }
    if (print) printAILocked();
  }
  if (sendLine && xQueueSend(lineQueue, &lm, 0) != pdTRUE) {   // คิวเต็ม → ยกเลิก ไม่ให้ค้างสถานะ pending
    Lock l; S.ln.onCancel();
  }
}

void aiTask(void *) {
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    runAIOnce(true);
#if VIDEO_MODE
    static uint8_t n = 0;
    if (++n % 3 == 0) printStatus();   // [STATUS] ทุก 30 วิ ให้เห็น rx / fbOk เพิ่มบนจอโดยไม่ต้องพิมพ์ s
#endif
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(AI_EVERY_MS));
  }
}

// ---------------- เน็ต: Wi-Fi + Firebase + flash queue + LINE ----------------
// ทุกการเชื่อมต่อ HTTPS (Firebase, Auth, LINE) อยู่ใน task นี้ task เดียว → ไม่มี TLS 2 ตัวเปิดซ้อนกัน
volatile bool lineQuotaReq = false;   // Serial 'q' → netTask เช็คโควตา LINE

// ---------------- 5 ธ.ค.: งานดูแลระบบใน netTask (log / status / NTP / node เงียบ) ----------------
uint32_t logSeq = 0;

// ส่ง log ที่ค้างในคิวขึ้น /logs (เน็ตล่ม/มีของค้าง → ต่อท้ายคิว flash ไม่หาย)
void drainLogs(bool online) {
  LogItem li;
  for (int i = 0; i < 4 && xQueueReceive(logQueue, &li, 0) == pdTRUE; i++) {
    UpItem up = {};
    JsonDocument doc;
    char lvl[2] = {li.lvl, 0};
    doc["lvl"]  = lvl;
    doc["msg"]  = li.msg;
    doc["up_s"] = li.ms / 1000;
    doc["boot"] = gwBootNonce;
    char suffix[16];
    snprintf(suffix, sizeof(suffix), "g%lu", (unsigned long)++logSeq);
    strlcpy(up.path, "logs", sizeof(up.path));
    stampItem(up, doc, millis() - li.ms, suffix);
    if (measureJson(doc) >= sizeof(up.body)) continue;
    serializeJson(doc, up.body, sizeof(up.body));
    bool ok = online && storeCount == 0 && fbUpload(up);
    if (!ok) storeAppend(up);
  }
}

// Wi-Fi หลุด/กลับ/เปลี่ยนช่อง + NTP ลองใหม่จนได้เวลา
void watchWifiAndTime(bool online) {
  static bool first = true, wasOnline = false;
  static uint32_t downSince = 0;
  static int lastCh = -1;
  if (first || online != wasOnline) {
    if (online) {
      int ch = WiFi.channel();
      gwLog('I', "Wi-Fi ต่อแล้ว rssi %d ch %d%s%lu", WiFi.RSSI(), ch, downSince ? " หลุดไป(วิ) " : " หลังบูต(วิ) ",
            (unsigned long)((millis() - downSince) / 1000));
      if (lastCh > 0 && ch != lastCh)
        gwLog('E', "ช่อง Wi-Fi เปลี่ยน %d → %d node ที่ไม่ได้ต่อ Wi-Fi จะส่งไม่ถึง (node รีบูตหาช่องเองใน 10 นาที)", lastCh, ch);
      lastCh = ch;
    } else if (!first) {
      downSince = millis();
      gwLog('W', "Wi-Fi หลุด (ข้อมูลเก็บลง flash ระหว่างนี้)");
    }
    wasOnline = online;
    first = false;
  }

  static bool timeOk = false, warned = false;
  static uint32_t lastTry = 0;
  if (!timeOk && timeValid()) {
    timeOk = true;
    gwLog('I', "NTP ได้เวลาแล้ว หลังบูต %lu วิ", (unsigned long)(millis() / 1000));
  }
  if (!timeOk && online && millis() > NTP_RETRY_MS && millis() - lastTry > NTP_RETRY_MS) {
    lastTry = millis();
    configTzTime("ICT-7", "pool.ntp.org", "time.google.com", "time.cloudflare.com");   // เริ่ม SNTP ใหม่
    if (!warned) {
      warned = true;
      gwLog('W', "ยังไม่ได้เวลา NTP หลังบูต %lu นาที → ลองใหม่ทุก 5 นาที (แถวที่เก็บไว้จะแก้เวลาให้ตอนส่ง)",
            (unsigned long)(millis() / 60000));
    }
  }
}

// node ส่งแพ็กเก็ตสุขภาพมา → /status/node<id> + log ตอนเห็นบูตใหม่
void drainDiag(bool online) {
  DiagItem di;
  while (xQueueReceive(diagQueue, &di, 0) == pdTRUE) {
    const NodeDiag &d = di.d;
    bool newBoot;
    {
      Lock l;
      NodeSeen *n = nodeSeenFor(d.node_id);
      if (!n) continue;
      newBoot = !n->haveDiag || n->diag.boot_id != d.boot_id;
      n->haveDiag = true;
      n->diag = d;
      n->diagRxMs = millis();
      n->diagRssi = di.rssi;
    }
    const char *why = resetShort((esp_reset_reason_t)d.reset_reason);
    if (newBoot)
      gwLog(d.reset_reason == ESP_RST_POWERON ? 'I' : 'W',
            "node%u diag: บูตเพราะ %s%s รอบก่อนรัน %lu วิ | บูต %lu brown %u wdt %u panic %u",
            d.node_id, why, d.self_rst ? " (รีบูตเองเพราะไม่ได้ ACK)" : "", (unsigned long)d.prev_up_s,
            (unsigned long)d.boots, d.brownouts, d.wdts, d.panics);
    if (!online) continue;
    JsonDocument doc;
    doc["ts"][".sv"]   = "timestamp";
    doc["boot_id"]     = d.boot_id;
    doc["up_s"]        = d.up_s;
    doc["reset"]       = why;
    doc["self_rst"]    = d.self_rst;
    doc["prev_up_s"]   = d.prev_up_s;
    doc["prev_stage"]  = d.prev_stage;
    doc["boots"]       = d.boots;
    doc["brownouts"]   = d.brownouts;
    doc["wdts"]        = d.wdts;
    doc["panics"]      = d.panics;
    doc["noack_rsts"]  = d.noack_rsts;
    doc["acked"]       = d.acked;
    doc["retried"]     = d.retried;
    doc["dropped"]     = d.dropped;
    doc["mac_fail"]    = d.mac_fail;
    doc["noack_rounds"] = d.noack_rounds;
    doc["queued"]      = d.queued;
    doc["ch"]          = d.channel;
    doc["wifi"]        = d.wifi_ok;
    doc["heap"]        = d.heap;
    doc["rssi_at_gw"]  = di.rssi;
    doc["since_ack_s"] = d.since_ack_s;
    String body;
    serializeJson(doc, body);
    uint32_t h = netHealthyMs;
    netBeat("diag");
    fbRequest("PUT", String("/status/node") + String((int)d.node_id), body);
    netHealthyMs = h;                        // status ขึ้นได้ ไม่ได้แปลว่าข้อมูลขึ้นได้ (ไม่ให้บัง selfHeal)
  }
}

// node จริงเงียบ → log (2 นาที) และ LINE 1 ครั้งต่อเหตุการณ์ (10 นาที, ไม่เกิน 3 ครั้ง/วัน)
void checkNodesSilent() {
  static int lineCount = 0;
  static uint32_t lineWindowMs = 0;
  static bool noneWarned = false;
  if (!noneWarned && millis() > NODE_SILENT_LOG_MS) {
    bool any = false;
    { Lock l; for (auto &n : nodeSeen) if (n.used && n.lastRxMs) any = true; }
    noneWarned = true;
    if (!any) gwLog('W', "บูตมา 2 นาทียังไม่ได้รับข้อมูลจาก node เลย (node ดับ? MAC/ช่อง Wi-Fi ไม่ตรง?)");
  }
  for (auto &n : nodeSeen) {
    uint8_t id;
    uint32_t silent;
    bool doLog = false, doLine = false;
    {
      Lock l;
      if (!n.used || !n.lastRxMs) continue;
      id = n.id;
      silent = millis() - n.lastRxMs;
      if (silent > NODE_SILENT_LOG_MS && !n.silentLogged) { n.silentLogged = true; doLog = true; }
      if (NODE_SILENT_LINE_MIN > 0 && silent > minToMs(NODE_SILENT_LINE_MIN) && !n.silentLined) { n.silentLined = true; doLine = true; }
    }
    if (doLog) gwLog('W', "node%u เงียบ %lu วิ (แบต/powerbank ดับ? ไกลไป? ช่อง Wi-Fi เปลี่ยน?)", id, (unsigned long)(silent / 1000));
    if (doLine) {
      if (millis() - lineWindowMs > 24UL * 3600 * 1000) { lineWindowMs = millis(); lineCount = 0; }
      if (lineCount >= NODE_LINE_MAX_PER_DAY) { gwLog('W', "node%u เงียบ แต่ LINE แจ้งเตือน node ครบ %d ครั้ง/วันแล้ว", id, NODE_LINE_MAX_PER_DAY); continue; }
      lineCount++;
      LineMsg lm = {};
      snprintf(lm.text, sizeof(lm.text),
               "⚠️ SmartCoaster: แท่นรองแก้ว (node %u) ไม่ส่งข้อมูลมา %lu นาทีแล้ว อาจแบต/powerbank ดับ หรืออยู่ไกล gateway เกินไป",
               id, (unsigned long)(silent / 60000));
      if (xQueueSend(lineQueue, &lm, 0) == pdTRUE) gwLog('W', "node%u เงียบ %lu นาที → ส่ง LINE เตือน", id, (unsigned long)(silent / 60000));
    }
  }
}

// /status/gw ทุก 1 นาที: dashboard (system.html) ดูได้ว่า gateway ยังอยู่ไหม และสุขภาพเป็นยังไง
void pushStatus(bool online) {
  static uint32_t last = 0;
  if (!online || (last && millis() - last < STATUS_EVERY_MS)) return;
  last = millis() | 1;
  JsonDocument doc;
  doc["ts"][".sv"]  = "timestamp";
  doc["fw"]         = GW_FW_TAG;
  doc["up_s"]       = millis() / 1000;
  doc["boot"]       = gwBootNote;
  doc["heals"]      = gwHeals;
  doc["heap"]       = ESP.getFreeHeap();
  doc["heap_min"]   = ESP.getMinFreeHeap();
  doc["largest"]    = heapLargest();
  doc["rssi"]       = WiFi.RSSI();
  doc["ch"]         = WiFi.channel();
  doc["fb_ok"]      = fbOk;
  doc["fb_fail"]    = fbFail;
  doc["auth_fails"] = fbAuth.fails;
  doc["healthy_s"]  = (millis() - netHealthyMs) / 1000;
  doc["time_ok"]    = timeValid();
  doc["q_rows"]     = storeCount;
  doc["q_drop"]     = storeDropped;
  doc["q_thin"]     = storeThinned;
  doc["q_bad"]      = storePoison;
  doc["q_every"]    = storeThinLevel;
  doc["fs_kb"]      = fsOk ? (int)(LittleFS.usedBytes() / 1024) : -1;
  doc["log_drop"]   = logDropped;
  if (gwLastErr[0]) {
    doc["err"]       = String(gwLastErr);
    doc["err_age_s"] = (millis() - gwLastErrMs) / 1000;
  }
  {
    Lock l;
    doc["rx"]       = S.rxCount;
    doc["dup"]      = S.dupCount;
    doc["up_drop"]  = S.uploadDrop;
    doc["sign_up"]  = S.signUp;
    doc["ml_today"] = S.mlToday;
    JsonObject nodes = doc["nodes"].to<JsonObject>();
    for (auto &n : nodeSeen) {
      if (!n.used) continue;
      JsonObject o = nodes[String("n") + String((int)n.id)].to<JsonObject>();   // "n1" (key เป็นเลขล้วน Firebase จะแปลงเป็น array)
      o["age_s"]   = (millis() - n.lastRxMs) / 1000;
      o["seq"]     = n.lastSeq;
      o["rssi"]    = n.rssi;
      o["queued"]  = n.queued;
      o["boot_id"] = n.boot;
    }
  }
  String body;
  serializeJson(doc, body);
  uint32_t h = netHealthyMs;
  netBeat("status");
  fbRequest("PUT", "/status/gw", body);
  netHealthyMs = h;
}

// 5 ธ.ค.: เหตุที่ Wi-Fi หลุด/ต่อไม่ติด (จาก driver) ไว้ดูใน log ว่าเป็นรหัสผ่านผิด / หา AP ไม่เจอ / สัญญาณ
volatile uint16_t wifiLastReason = 0;
uint32_t wifiDownSinceMs = 0;
const uint32_t WIFI_KICK_MS = 300000;   // หลุดเกิน 30 วิ → ต่อใหม่ทั้งหมด ทุก 30 วิ (นานพอให้ hotspot ช้า ๆ ต่อเสร็จ)
void onWifiDisconnected(arduino_event_id_t, arduino_event_info_t info) {
  uint16_t r = info.wifi_sta_disconnected.reason;
  static uint16_t lastLogged = 0;
  static uint32_t lastLoggedMs = 0;
  wifiLastReason = r;
  if (r != lastLogged || millis() - lastLoggedMs > 5UL * 60 * 1000) {   // เหตุเดิมซ้ำไม่เกิน 1 ครั้ง/5 นาที
    lastLogged = r;
    lastLoggedMs = millis();
    gwLog('W', "Wi-Fi หลุด/ต่อไม่ได้ เหตุ %u %s", r, WiFi.disconnectReasonName((wifi_err_reason_t)r));
  }
}

void netTask(void *) {
  netBeat("begin");
  cloudBegin();
  storeBegin();
  netHealthyMs = millis();
  uint32_t lastWifiTry = 0;
  for (;;) {
    netBeat("loop");
    if (otaActive) { vTaskDelay(pdMS_TO_TICKS(200)); netHealthyMs = millis(); continue; }   // E6: พัก HTTPS ระหว่างอัป firmware
    bool online = WiFi.status() == WL_CONNECTED;
    if (online && storeCount == 0) netHealthyMs = millis();   // ออนไลน์และไม่มีของค้าง = ปกติ
    selfHeal(online);
    watchWifiAndTime(online);
    // 5 ธ.ค.: เดิมสั่ง WiFi.reconnect() ทุก 10 วิ ซ้อนกับ autoReconnect ของ driver
    // → ตัดการเชื่อมต่อที่กำลังทำอยู่ทุกรอบ ("sta is connecting, return error") hotspot ที่ต่อช้ากว่า 10 วิ เลยไม่มีวันติด
    // ตอนนี้ปล่อยให้ autoReconnect ทำ ถ้าหลุดเกิน WIFI_KICK_MS ค่อย disconnect + begin ใหม่ทั้งหมด (ทุก WIFI_KICK_MS)
    if (online) wifiDownSinceMs = 0;
    else if (!wifiDownSinceMs) wifiDownSinceMs = millis() | 1;
    if (!online && millis() - wifiDownSinceMs > WIFI_KICK_MS && millis() - lastWifiTry > WIFI_KICK_MS) {
      lastWifiTry = millis();
      Serial.printf("[NET] Wi-Fi ยังไม่ติด %lu วิ (status %d, เหตุล่าสุด %u %s) → เริ่มต่อใหม่\n",
                    (unsigned long)((millis() - wifiDownSinceMs) / 1000), (int)WiFi.status(), wifiLastReason,
                    WiFi.disconnectReasonName((wifi_err_reason_t)wifiLastReason));
      WiFi.disconnect(false, false);
      vTaskDelay(pdMS_TO_TICKS(300));
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }

    UpItem it;
    if (xQueueReceive(uploadQueue, &it, pdMS_TO_TICKS(500)) == pdTRUE) {
      netBeat("upload");
      digitalWrite(LED, HIGH);
      bool ok = false;
      if (online && storeCount == 0) {
        uint32_t t0 = millis();
        ok = fbUpload(it);
        if (ok) latRecord(it, millis() - t0);   // T08: log latency node → gateway → Firebase
      }
      if (!ok) {
        // เน็ตล่ม / ส่งไม่สำเร็จ / มีของค้างใน flash อยู่แล้ว (ต่อท้ายไว้ รักษาลำดับเวลา)
        if (online && it.latest) fbRequest("PUT", String("/latest/") + String((int)it.node), it.body);   // ให้ dashboard เห็นค่าล่าสุดไว้ก่อน
        storeAppend(it);
      }
      digitalWrite(LED, LOW);
    } else if (online && storeCount > 0) {
      netBeat("flush");
      storeFlush(10);                                       // ว่าง → ไล่ส่งของค้าง
    }

    // 5 ธ.ค.: log / สุขภาพ node / node เงียบ / status
    netBeat("logs");
    drainLogs(online);
    drainDiag(online);
    checkNodesSilent();
    pushStatus(online);

    // มีคำขอเช็กโควตา LINE (จากคำสั่ง Serial) → ถามจำนวนข้อความที่ใช้เดือนนี้
    if (lineQuotaReq) {
      netBeat("line-quota");
      lineQuotaReq = false;
      cloudReleaseTls();
      int usage = lineConsumption(LINE_TOKEN);
      if (usage >= 0) Serial.printf("LINE messages used this month: %d\n", usage);
      else { Serial.println("Failed to read LINE message usage"); heapLog("LINE quota"); }
    }

    LineMsg lm;
    if (xQueueReceive(lineQueue, &lm, 0) == pdTRUE) {
      bool stale = false;
      if (lm.autoAlert) {                // ระหว่างรอส่ง ผู้ใช้ดื่มไปแล้ว / ป้ายลงแล้ว → ไม่ส่งข้อความเตือนที่ล้าสมัย
        Lock l;
        stale = !S.signUp || S.quiet || S.lastDrinkMs != lm.drinkStamp;
        if (stale) S.ln.onCancel();
      }
      if (stale) {
        Serial.println("[LINE] ยกเลิก: ดื่มแล้ว/ป้ายลงระหว่างรอส่ง");
      } else {
        String resp;
        const bool toUser = strlen(LINE_USER_ID) > 0;
        const char *txt = lm.text;
        char tagged[520];
        if (VIDEO_MODE) {                // กันลืมปิดโหมดอัดคลิป: ทุกข้อความขึ้นต้น [โหมดทดสอบ]
          int k = snprintf(tagged, sizeof(tagged), "[โหมดทดสอบ] %s", lm.text);
          if (k > 0 && (size_t)k < sizeof(tagged)) txt = tagged;
        }
        // ปิด TLS ของ Firebase ก่อน: heap ไม่พอให้ 2 session พร้อมกัน (เคยได้ -32512 Memory allocation failed)
        netBeat("line");
        cloudReleaseTls();
        heapLog("LINE ก่อนส่ง (ปิด Firebase แล้ว)");
        int code = toUser ? linePush(LINE_TOKEN, LINE_USER_ID, txt, &resp)
                          : lineBroadcast(LINE_TOKEN, txt, &resp);
        Serial.printf("[LINE] %s -> %d\n", toUser ? "push" : "broadcast", code);
        if (code != 200 && resp.length()) Serial.println(resp);
        if (code == 200) gwLog('I', "LINE ส่งแล้ว: %.60s", lm.text);
        else gwLog('W', "LINE ส่งไม่ได้ %d largest=%lu", code, (unsigned long)heapLargest());
        if (lm.autoAlert) {
          Lock l;
          S.ln.onResult(code == 200, nowMin());
          if (code == 200 && S.signUp) S.lineSent = true;
        }
      }
    }
  }
}

// ---------------- node จำลอง (id 2, 3, ...) ----------------
// สร้างแพ็กเก็ตปลอมแล้วใส่คิว rxQueue เหมือนมาจาก ESP-NOW จึงผ่าน nodeTask → Firebase เส้นทางเดียวกับ node จริงทุกอย่าง
volatile uint8_t simNodes = SIM_NODES;   // จำนวน node จำลองที่เปิดอยู่ (0 = ปิด)

// task สร้าง node จำลอง: ทุก SIM_EVERY_MS ส่งแพ็กเก็ตปลอมของแต่ละ node เข้า rxQueue
void simTask(void *) {
  SimNode nodes[SIM_MAX_NODES];
  uint8_t active = 0;
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    // ปรับจำนวน node จำลองให้ตรงกับ simNodes (เพิ่ม/ลดได้ระหว่างรัน)
    uint8_t want = simNodes > SIM_MAX_NODES ? SIM_MAX_NODES : simNodes;
    while (active < want) { nodes[active].begin(PRIMARY_NODE_ID + 1 + active, (uint16_t)esp_random()); active++; }
    if (active > want) active = want;
    for (uint8_t i = 0; i < active; i++) {
      // สร้างแพ็กเก็ต ใส่ RSSI ปลอม และติดธง sim ไว้
      RxItem it = {};
      it.m = nodes[i].next();
      it.rssi = -50 - 6 * i;
      it.sim = true;
      xQueueSend(rxQueue, &it, 0);
    }
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(SIM_EVERY_MS));
  }
}

// ---------------- Serial (loop) ----------------
void printStatus() {
  Lock l;
  Serial.printf("[STATUS] rx=%lu dup=%lu upDrop=%lu fbOk=%lu fbFail=%lu flash=%lu(drop %lu thin %lu) wifi=%s heap=%lu largest=%lu\n",
                (unsigned long)S.rxCount, (unsigned long)S.dupCount, (unsigned long)S.uploadDrop,
                (unsigned long)fbOk, (unsigned long)fbFail, (unsigned long)storeCount,
                (unsigned long)storeDropped, (unsigned long)storeThinned, WiFi.status() == WL_CONNECTED ? "ok" : "DOWN",
                (unsigned long)ESP.getFreeHeap(), (unsigned long)heapLargest());
  Serial.printf("[STATUS] ปกติล่าสุด %lu วิก่อน  auth พลาด %lu ครั้ง (รอ %lu วิ)  error ล่าสุด: %s  boot=%s  รีสตาร์ตตัวเอง %lu ครั้ง\n",
                (unsigned long)((millis() - netHealthyMs) / 1000), (unsigned long)fbAuth.fails,
                (unsigned long)(fbAuth.backoffMs / 1000), gwLastErr[0] ? gwLastErr : "-", gwBootNote,
                (unsigned long)gwHeals);
  for (auto &e : extraNodes)
    if (e.used)
      Serial.printf("  node %u%s: วันนี้ %.0f ml  ดื่มล่าสุด %.0f นาทีก่อน  แก้ว=%s\n", e.id, e.sim ? " (จำลอง)" : "",
                    e.mlToday, minsSince(e.lastDrinkMs), e.drink.cupPresent() ? "วางอยู่" : "ไม่อยู่บนแท่น");
}

// พิมพ์สถานะรวมและสรุป latency
void printStatusAndLatency() {
  printStatus();
  latPrint();
}

void handleSerialCommands() {
  while (Serial.available()) {
    const char c = Serial.read();
    if (c == 'm') {
      LineMsg lm = {};
      strlcpy(lm.text, "ถึงเวลาดื่มน้ำแล้ว 💧 (ทดสอบ)", sizeof(lm.text));
      xQueueSend(lineQueue, &lm, 0);
    } else if (c == 'q') {
      lineQuotaReq = true;               // ให้ netTask ทำ (TLS ทุกตัวต้องอยู่ task เดียวกัน ไม่งั้นแย่ง RAM กับ Firebase)
      Serial.println("[LINE] กำลังเช็คโควตา...");
    } else if (c == 'l') {
      Lock l;
      Serial.printf("[LINE] วันนี้ส่งแล้ว %d/%d  รอบนี้ %d ข้อความ  pending=%s  ปลายทาง=%s\n",
                    S.ln.sentToday(), S.ln.cfg.maxPerDay, S.ln.sentInEpisode(),
                    S.ln.pending() ? "ใช่" : "ไม่", strlen(LINE_USER_ID) ? "push เจ้าของ" : "broadcast");
    } else if (c == 'a') { runAIOnce(true); }
    else if (c == 'w') { runAIOnce(false); Lock l; printExplainLocked(); }
    else if (c == 'u') { Lock l; setSignLocked(true, "สั่งจาก Serial"); }
    else if (c == 'n') { Lock l; setSignLocked(false, "สั่งจาก Serial"); }
#if SERVO_MODE == 2
    else if (c == 'v') { servoRaw = 1; }    // หมุนตรง ๆ ทิศยก 1 วิ (ไม่เปลี่ยนสถานะป้าย)
    else if (c == 'V') { servoRaw = -1; }   // หมุนตรง ๆ ทิศลด 1 วิ
#endif
    else if (c == 'c') {
      estop = false;
      int deg; { Lock l; deg = S.signUp ? SIGN_UP_DEG : SIGN_DOWN_DEG; }
      xQueueOverwrite(servoQueue, &deg);
      Serial.println("[ESTOP] ปลดหยุดฉุกเฉินแล้ว");
    }
    else if (c == 'f') {
      simNodes = simNodes ? 0 : SIM_ON_COUNT;
      Serial.printf("[SIM] node จำลอง %s\n", simNodes ? "เปิด (node 2, 3)" : "ปิด");
    }
    else if (c == 's') { printStatusAndLatency(); }
    else otaDbgSerialCommand(c, OTA_HOSTNAME);   // o = สถานะ OTA, P<ip>:<port> = ทดสอบต่อเข้าคอม
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  otaDbgBootInfo("gateway");   // บูตเพราะอะไร + partition มีที่ให้ OTA ไหม
  pinMode(LED, OUTPUT);
  pinMode(PIR_PIN, INPUT);
  pinMode(SND_DO, INPUT);
  pinMode(STOP_BTN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIR_PIN), onMotion, RISING);
  attachInterrupt(digitalPinToInterrupt(STOP_BTN), onStop, FALLING);
  bool servoOk = ledcAttach(SERVO_PIN, 50, 16);
  Serial.printf("[SERVO] ledcAttach GPIO%d 50Hz -> %s  (SERVO_MODE=%d speed=%d up=%lums down=%lums)\n", SERVO_PIN,
                servoOk ? "OK" : "FAIL", SERVO_MODE, SERVO_SPEED_US, (unsigned long)SERVO_UP_MS, (unsigned long)SERVO_DOWN_MS);
  dht.begin();
  prefs.begin("coaster", false);
  gwBootNonce = (uint16_t)(esp_random() ^ micros());
  logQueue  = xQueueCreate(16, sizeof(LogItem));   // 5 ธ.ค.: gwLog → netTask → /logs
  diagQueue = xQueueCreate(4, sizeof(DiagItem));
  gwDiagInit();                // 5 ธ.ค.: บูตเพราะอะไร / รีสตาร์ตตัวเองเพราะ error อะไร → ใส่ใน readings (gw_rst)

  rxQueue     = xQueueCreate(10, sizeof(RxItem));
  uploadQueue = xQueueCreate(6, sizeof(UpItem));
  servoQueue  = xQueueCreate(1, sizeof(int));
  lineQueue   = xQueueCreate(2, sizeof(LineMsg));
  S.ln.cfg.firstAfterMin  = LINE_AFTER_MIN;
  S.ln.cfg.repeatAfterMin = LINE_REPEAT_MIN;
  S.ln.cfg.minGapMin      = LINE_MIN_GAP_MIN;
  S.ln.cfg.urgentNoDrinkMin = MAX_NO_DRINK_MIN;   // ตรงกับกฎตายตัวที่ยกป้ายเลย
  S.ln.cfg.maxPerDay      = LINE_MAX_PER_DAY;
  S.ln.cfg.retryAfterMin  = VIDEO_MODE ? 10.0f / 60 : 1;
  stateMutex  = xSemaphoreCreateMutex();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);   // ปิดโหมดประหยัดไฟ Wi-Fi ไม่งั้นวิทยุหลับเป็นช่วง ๆ แล้วพลาดแพ็กเก็ต ESP-NOW จาก node (macFail)
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(onWifiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);   // 5 ธ.ค.: เหตุที่หลุด → /logs
  Serial.printf("Gateway MAC = %s  <- ต้องตรงกับ GATEWAY_MAC ใน node.ino\n", WiFi.macAddress().c_str());
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi connecting");
  // รอ Wi-Fi สูงสุด 20 วิ ไม่ได้ก็ทำงานต่อ (ข้อมูลเก็บลง flash ไว้ก่อน)
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) { delay(500); Serial.print('.'); }
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf("\nWiFi OK  IP=%s  WiFi channel = %ld  <- ใส่เลขนี้ใน node\n",
                  WiFi.localIP().toString().c_str(), (long)WiFi.channel());
  else
    Serial.println("\nWiFi ยังไม่ติด ทำงานต่อแบบ offline (node ต้องตั้ง channel ตรงกับ router)");
  configTzTime("ICT-7", "pool.ntp.org", "time.google.com");   // เวลาไทย ใช้รีเซ็ตยอดดื่ม + timestamp

  // เริ่ม ESP-NOW (ไม่สำเร็จให้ค้างไว้) แล้วผูก callback รับข้อมูลจาก node
  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init FAILED"); while (true) delay(1000); }
  esp_now_register_recv_cb(onRecv);

  //                       ฟังก์ชัน     ชื่อ        stack   param prio handle
  xTaskCreate(servoTask,  "servo",  2048,  nullptr, 4, nullptr);
  xTaskCreate(nodeTask,   "node",   6144,  nullptr, 3, nullptr);
  xTaskCreate(sensorTask, "sensor", 3072,  nullptr, 2, nullptr);
  xTaskCreate(aiTask,     "ai",     6144,  nullptr, 2, nullptr);
  xTaskCreate(netTask,    "net",    12288, nullptr, 1, nullptr);   // HTTPS/TLS ใช้ stack เยอะ
  xTaskCreate(otaTask,    "ota",    8192,  nullptr, 1, nullptr);   // E6: ArduinoOTA.handle()
  xTaskCreate(simTask,    "sim",    4096,  nullptr, 2, nullptr);   // node จำลอง (ว่างเฉย ๆ ถ้า simNodes = 0)

  enableLoopWDT();             // 5 ธ.ค.: loop() (ตัวเฝ้า netTask) ค้างเกิน 5 วิ → watchdog รีเซ็ต
  Serial.printf("Gateway ready  (AI model: %s, VIDEO_MODE=%d)\n", AI_TRAINED_ON, VIDEO_MODE);
  if (VIDEO_MODE) Serial.println("!!! VIDEO_MODE=1 เกณฑ์เวลาสั้นมาก (ไม่ดื่ม 1 นาทีก็ยกธง) ใช้อัดคลิปเท่านั้น อัดเสร็จตั้งเป็น 0 แล้วอัปโหลดใหม่ !!!");
  Serial.println("Serial: a=ดูค่า AI  w=AI อธิบายว่าทำไมยก/ไม่ยก  s=สถานะ+latency  u/n=ยก/ลดป้าย  v/V=หมุนเซอร์โวตรง 1 วิ  c=ปลด e-stop  m=ส่ง LINE ทดสอบ  l=สถานะ LINE  q=โควตา LINE  f=เปิด/ปิด node จำลอง 2,3  o=สถานะ OTA  P<ip>:<port>=ทดสอบบอร์ดต่อเข้าคอม");
  if (SIM_NODES) Serial.printf("[SIM] เปิด node จำลอง %d ตัว (id 2..%d) ข้อมูลติด sim:true\n", SIM_NODES, 1 + SIM_NODES);
}

// 5 ธ.ค.: ตัวเฝ้าจากนอก netTask (รันใน loop ทุก 1 วิ)
//  - netTask ไม่ขยับเกิน 3 นาที (TLS/HTTP ค้าง) → รีสตาร์ต   (selfHeal อยู่ใน netTask เลยช่วยไม่ได้)
//  - heap ว่าง < 24 KB ติดกัน 5 นาที และส่ง Firebase ไม่ได้ ≥ 5 นาที (รั่ว/แตกจนเปิด TLS ไม่ได้) → รีสตาร์ต
//    < 40 KB → log เตือน (ไม่เกิน 1 ครั้ง/ชม.) ดูค่าจริงได้ใน /status/gw heap, largest, heap_min
// คิวใน flash ไม่หายตอนรีสตาร์ต และเหตุผลขึ้น /logs หลังบูต
void guardTick() {
  static uint32_t last = 0, lowSince = 0;
  static LogLimiter heapWarn;
  if (millis() - last < 1000) return;
  last = millis();
  char note[60];
  uint32_t beat = netBeatMs;
  if (!otaActive && beat && millis() - beat > NET_STUCK_MS) {
    snprintf(note, sizeof(note), "net-stuck at %s %lus", (const char *)netStage, (unsigned long)((millis() - beat) / 1000));
    healRestart(note);
  }
  uint32_t fh = ESP.getFreeHeap();
  if (fh < HEAP_WARN_B && heapWarn.allow(3600UL * 1000))
    gwLog('W', "heap ต่ำ free=%lu largest=%lu min=%lu", (unsigned long)fh, (unsigned long)heapLargest(),
          (unsigned long)ESP.getMinFreeHeap());
  // รีสตาร์ตเฉพาะตอน heap ต่ำ "และ" ส่ง Firebase ไม่ได้ด้วย (ถ้ายังส่งได้ปกติ heap ต่ำเพราะ TLS เปิดอยู่ก็ไม่เป็นไร)
  if (fh >= HEAP_LOW_B || millis() - netHealthyMs < HEAP_LOW_MS) lowSince = 0;
  else if (!lowSince) lowSince = millis() | 1;
  else if (millis() - lowSince > HEAP_LOW_MS) {
    snprintf(note, sizeof(note), "heap-low free=%lu largest=%lu", (unsigned long)fh, (unsigned long)heapLargest());
    healRestart(note);
  }
}

// loop หลักทำแค่ตัวเฝ้าระบบกับรับคำสั่ง Serial (งานหลักอยู่ใน FreeRTOS tasks)
void loop() {
  guardTick();
  handleSerialCommands();
  vTaskDelay(pdMS_TO_TICKS(20));
}